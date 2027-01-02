#include "ofd_writer.h"
#include "ofd_writer_internal.h"

#include "model.h"
#include "p0_fault.h"
#include "platform.h"

#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ofdium::ofd {

namespace {

using namespace ofdium::model;

// 写出器内部异常类型：把 ZIP32 上限、I/O 与内部数据错误映射为稳定错误码。
// std::bad_alloc 不做包装，始终以原类型传播（OOM 不得被误报为 I/O 或内部错误）。
class WriterLimitError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class WriterIoError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class WriterInvalidDataError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline void append_int(std::string& out, int v)
{
    char buf[24];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, static_cast<size_t>(res.ptr - buf));
}

inline void append_uint(std::string& out, unsigned int v)
{
    char buf[24];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, static_cast<size_t>(res.ptr - buf));
}

inline void append_num(std::string& out, double v, int decimals = 4)
{
    if (!std::isfinite(v)) {
        throw WriterInvalidDataError("non-finite geometry value in OFD output");
    }
    if (std::fabs(v) < 5e-7) v = 0.0;
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    if (n < 0 || static_cast<size_t>(n) >= sizeof(buf)) {
        throw WriterInvalidDataError("geometry value out of range for OFD output");
    }
    size_t len = static_cast<size_t>(n);
    bool has_dot = false;
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] == '.') {
            has_dot = true;
            break;
        }
    }
    if (has_dot) {
        while (len > 0 && buf[len - 1] == '0') --len;
        if (len > 0 && buf[len - 1] == '.') --len;
    }
    if (len == 2 && buf[0] == '-' && buf[1] == '0') {
        out.push_back('0');
        return;
    }
    out.append(buf, len);
}

std::string fmt_num(double v, int decimals = 4)
{
    std::string s;
    append_num(s, v, decimals);
    return s;
}

inline void append_alpha(std::string& out, double alpha)
{
    long n = std::lround(alpha * 255.0);
    if (n < 0) n = 0;
    if (n > 255) n = 255;
    char buf[16];
    const int len = std::snprintf(buf, sizeof(buf), "%ld", n);
    if (len > 0) out.append(buf, static_cast<size_t>(len));
}

inline void append_rgb(std::string& out, const Rgb& c)
{
    append_uint(out, c.r);
    out.push_back(' ');
    append_uint(out, c.g);
    out.push_back(' ');
    append_uint(out, c.b);
}

std::string xml_escape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 16);
    for (const char ch : s) {
        switch (ch) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out += ch; break;
        }
    }
    return out;
}

void append_utf8(std::string& out, uint32_t cp);

// 严格解码一个 UTF-8 码点：结构非法按单字节失败推进；标量非法（过长编码、代理项、越界）跳过整个序列。
bool decode_utf8(const std::string& s, size_t& i, uint32_t& cp)
{
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
        cp = b0;
        ++i;
        return true;
    }
    size_t len = 0;
    uint32_t min_cp = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        len = 2;
        cp = b0 & 0x1Fu;
        min_cp = 0x80;
    }
    else if (b0 >= 0xE0 && b0 <= 0xEF) {
        len = 3;
        cp = b0 & 0x0Fu;
        min_cp = 0x800;
    }
    else if (b0 >= 0xF0 && b0 <= 0xF4) {
        len = 4;
        cp = b0 & 0x07u;
        min_cp = 0x10000;
    }
    else {
        ++i;
        return false;
    }
    if (i + len > s.size()) {
        ++i;
        return false;
    }
    for (size_t k = 1; k < len; ++k) {
        const unsigned char bk = static_cast<unsigned char>(s[i + k]);
        if ((bk & 0xC0u) != 0x80u) {
            ++i;
            return false;
        }
        cp = (cp << 6) | (bk & 0x3Fu);
    }
    if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        i += len;
        return false;
    }
    i += len;
    return true;
}

// XML 1.0 Char 产生式：允许 #x9/#xA/#xD、#x20-#xD7FF、#xE000-#xFFFD、#x10000-#x10FFFF。
bool is_xml_char(uint32_t cp)
{
    return cp == 0x9u || cp == 0xAu || cp == 0xDu || (cp >= 0x20u && cp <= 0xD7FFu) ||
           (cp >= 0xE000u && cp <= 0xFFFDu) || (cp >= 0x10000u && cp <= 0x10FFFFu);
}

// 清理并转义用于 XML 文本/属性的任意 UTF-8 字节串：
// - 非法 UTF-8 字节/代理项以 '?' 替换；
// - XML 1.0 不允许的控制字符/非字符（如 U+FFFE/U+FFFF）丢弃；
// - XML 特殊字符只转义一次（& < > " '）。
std::string xml_safe(const std::string& s)
{
    std::string clean;
    clean.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = 0;
        if (!decode_utf8(s, i, cp)) {
            clean.push_back('?');
            continue;
        }
        if (!is_xml_char(cp)) continue;
        append_utf8(clean, cp);
    }
    return xml_escape(clean);
}

bool is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

int month_days(int year, int month)
{
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    if (month == 2 && is_leap_year(year)) return 29;
    return kDays[month - 1];
}

bool all_digits(const std::string& s, size_t pos, size_t count)
{
    if (s.size() < pos + count) return false;
    for (size_t i = pos; i < pos + count; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

int parse_digits(const std::string& s, size_t pos, size_t count)
{
    int v = 0;
    for (size_t i = 0; i < count; ++i) v = v * 10 + (s[pos + i] - '0');
    return v;
}

// 校验公历日期并格式化为 xs:date 的 YYYY-MM-DD；非法返回空串。
std::string format_valid_date(int year, int month, int day)
{
    if (year < 1 || year > 9999 || month < 1 || month > 12) return {};
    if (day < 1 || day > month_days(year, month)) return {};
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
    return std::string(buf);
}

std::string normalize_ofd_date(const std::string& raw)
{
    // PDF 日期形如 D:20240101120000+08'00'；OFD xs:date 需要 YYYY-MM-DD。
    size_t pos = 0;
    if (raw.size() >= 2 && (raw[0] == 'D' || raw[0] == 'd') && raw[1] == ':') pos = 2;
    // 带连字符形式：YYYY-MM-DD（可带 D: 前缀；裸字符串仅允许 ISO 时间/空格后缀）。
    if (raw.size() >= pos + 10 && raw[pos + 4] == '-' && raw[pos + 7] == '-') {
        if (!all_digits(raw, pos, 4) || !all_digits(raw, pos + 5, 2) || !all_digits(raw, pos + 8, 2)) return {};
        if (pos == 0 && raw.size() > 10) {
            const char next = raw[10];
            if (next != 'T' && next != 't' && next != ' ') return {};
        }
        return format_valid_date(parse_digits(raw, pos, 4), parse_digits(raw, pos + 5, 2),
                                 parse_digits(raw, pos + 8, 2));
    }
    // 紧凑形式：YYYYMMDD（可带 D: 前缀，后可跟时间/时区）。
    if (raw.size() >= pos + 8 && all_digits(raw, pos, 8)) {
        return format_valid_date(parse_digits(raw, pos, 4), parse_digits(raw, pos + 4, 2),
                                 parse_digits(raw, pos + 6, 2));
    }
    return {};
}

std::vector<std::string> split_keywords(const std::string& raw)
{
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        size_t a = 0;
        size_t b = cur.size();
        while (a < b && (cur[a] == ' ' || cur[a] == '\t' || cur[a] == '\r' || cur[a] == '\n')) ++a;
        while (b > a && (cur[b - 1] == ' ' || cur[b - 1] == '\t' || cur[b - 1] == '\r' || cur[b - 1] == '\n')) --b;
        if (b > a) out.push_back(cur.substr(a, b - a));
        cur.clear();
    };
    for (const char ch : raw) {
        if (ch == ',' || ch == ';' || ch == '；' || ch == '，') flush();
        else cur.push_back(ch);
    }
    flush();
    return out;
}

void append_utf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string make_text_code(const TextOp& item)
{
    std::string out;
    out.reserve(item.glyphs.size());
    for (const Glyph& g : item.glyphs) {
        const int cp = g.ucs;
        // 无效 Unicode 码点（负值、代理项、超出范围）与旧行为一致替换为 '?'。
        if (cp <= 0 || cp == 0xFFFD || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.push_back('?');
            continue;
        }
        // XML 特殊字符只做一次实体转义（本函数输出直接拼入 <ofd:TextCode> 文本）。
        if (cp == '&') {
            out += "&amp;";
        }
        else if (cp == '<') {
            out += "&lt;";
        }
        else if (cp == '>') {
            out += "&gt;";
        }
        else if (cp == 0x20) {
            // 规范表 45 要求空格转义；空格属于 XML 字符范围，采用 XML 数字字符引用 &#x20;：
            // XML 解析后仍是单个空格，与 TextCode 字符数/DeltaX 序列一一对应，且不会被
            // 不理解 "\XXXX" 的阅读器显示成字面反斜杠序列。
            out += "&#x20;";
        }
        else if (cp == '\\' || (cp < 0x20 && cp != '\t' && cp != '\n') ||
                 cp == 0xFFFE || cp == 0xFFFF) {
            // 规范表 45：不在 XML 编码字符范围内的字符采用 "\" 加四位十六进制数转义。
            // - 字面反斜杠转义为 \005C：否则源文本 "\0020" 会被阅读器误解码为空格；
            // - CR（U+000D）转义为 \000D：XML 1.0 换行归一化会把字面 CR 变成 LF；
            // - TAB/LF 在 XML 文本内容中保持不变，直接写出。
            char esc[8];
            std::snprintf(esc, sizeof(esc), "\\%04X", cp);
            out += esc;
        }
        else {
            append_utf8(out, static_cast<uint32_t>(cp));
        }
    }
    return out;
}

// 实际绘制的字形引用（每项一个字形，可能覆盖多个 TextCode 字符）。
struct DrawGlyph {
    const Glyph* glyph = nullptr;
    int gid = -1;
    int char_index = 0;
    int char_count = 1;
};

std::vector<DrawGlyph> collect_draw_glyphs(const TextOp& t)
{
    std::vector<DrawGlyph> out;
    if (!t.clusters.empty()) {
        out.reserve(t.clusters.size());
        for (const TextCluster& c : t.clusters) {
            if (c.char_index < 0 || static_cast<size_t>(c.char_index) >= t.glyphs.size()) continue;
            out.push_back(DrawGlyph{&t.glyphs[static_cast<size_t>(c.char_index)], c.gid,
                                    c.char_index, c.char_count > 0 ? c.char_count : 1});
        }
        return out;
    }
    // 兼容未填充 clusters 的旧 IR：按 1:1 逐字符绘制。
    if (t.glyphs.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        throw WriterLimitError("OFD glyph count limit exceeded");
    }
    out.reserve(t.glyphs.size());
    for (size_t i = 0; i < t.glyphs.size(); ++i) {
        out.push_back(DrawGlyph{&t.glyphs[i], t.glyphs[i].gid, static_cast<int>(i), 1});
    }
    return out;
}

// 需要 CGTransform 的条件：存在多字符对应单字形的连字簇（仅内嵌/替换字体写 GID）。
bool needs_cg_transform(const std::vector<DrawGlyph>& draws)
{
    for (const DrawGlyph& d : draws) {
        if (d.char_count != 1) return true;
    }
    return false;
}

std::string cg_transform_xml(const std::vector<DrawGlyph>& draws, bool force)
{
    if (!force && !needs_cg_transform(draws)) return {};
    for (const DrawGlyph& d : draws) {
        if (d.gid < 0) return {};  // 不可信 GID 时不写变换，交由字体 cmap 回退
    }
    std::string out;
    size_t i = 0;
    while (i < draws.size()) {
        if (draws[i].char_count != 1) {
            out += "<ofd:CGTransform CodePosition=\"";
            append_int(out, draws[i].char_index);
            out += "\" CodeCount=\"";
            append_int(out, draws[i].char_count);
            out += "\" GlyphCount=\"1\"><ofd:Glyphs>";
            append_int(out, draws[i].gid);
            out += "</ofd:Glyphs></ofd:CGTransform>";
            ++i;
            continue;
        }
        const int start = draws[i].char_index;
        std::string gids;
        int codes = 0;
        int glyphs = 0;
        int expect = start;
        while (i < draws.size() && draws[i].char_count == 1 && draws[i].char_index == expect) {
            if (glyphs > 0) gids += ' ';
            append_int(gids, draws[i].gid);
            codes++;
            glyphs++;
            expect++;
            ++i;
        }
        out += "<ofd:CGTransform CodePosition=\"";
        append_int(out, start);
        out += "\" CodeCount=\"";
        append_int(out, codes);
        out += "\" GlyphCount=\"";
        append_int(out, glyphs);
        out += "\"><ofd:Glyphs>" + gids + "</ofd:Glyphs></ofd:CGTransform>";
    }
    return out;
}

const char* cap_string(int cap)
{
    switch (cap) {
        case 1: return "Round";
        case 2: return "Square";
        default: return "Butt";
    }
}

const char* join_string(int join)
{
    switch (join) {
        case 1: return "Round";
        case 2: return "Bevel";
        default: return "Miter";
    }
}

uint64_t fnv1a64(const uint8_t* data, size_t len, uint64_t seed)
{
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex64(uint64_t v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

struct BoxMm {
    double x = 0;
    double y = 0;
    double w = 0;
    double h = 0;
};

BoxMm box_from_bbox(const double bbox[4], double pad_mm)
{
    BoxMm b;
    double x0 = bbox[0];
    double y0 = bbox[1];
    double x1 = bbox[2];
    double y1 = bbox[3];
    if (x1 < x0) std::swap(x0, x1);
    if (y1 < y0) std::swap(y0, y1);
    b.x = x0 - pad_mm;
    b.y = y0 - pad_mm;
    b.w = std::max(x1 - x0 + 2.0 * pad_mm, 0.02);
    b.h = std::max(y1 - y0 + 2.0 * pad_mm, 0.02);
    return b;
}

void append_box(std::string& out, const BoxMm& b)
{
    append_num(out, b.x);
    out.push_back(' ');
    append_num(out, b.y);
    out.push_back(' ');
    append_num(out, b.w);
    out.push_back(' ');
    append_num(out, b.h);
}

void append_abbreviated(std::string& out, const std::vector<PathCmd>& cmds, double origin_x_mm,
                        double origin_y_mm)
{
    bool first = true;
    for (const PathCmd& c : cmds) {
        if (!first) out.push_back(' ');
        first = false;
        out.push_back(c.op);
        for (int i = 0; i < c.n; ++i) {
            out.push_back(' ');
            append_num(out, c.p[i] - ((i % 2) == 1 ? origin_y_mm : origin_x_mm));
        }
    }
}

void append_stroke_style(std::string& out, const StrokeStyle& style)
{
    out += " LineWidth=\"";
    append_num(out, style.line_width);
    out += "\" Cap=\"";
    out += cap_string(style.cap);
    out += "\" Join=\"";
    out += join_string(style.join);
    out += "\" MiterLimit=\"";
    append_num(out, style.miter);
    out.push_back('"');
    if (!style.dashes.empty()) {
        out += " DashPattern=\"";
        for (size_t i = 0; i < style.dashes.size(); ++i) {
            if (i > 0) out.push_back(' ');
            append_num(out, style.dashes[i]);
        }
        out += "\" DashOffset=\"";
        append_num(out, style.dash_phase);
        out.push_back('"');
    }
}

// 裁剪节点合法性：空路径、退化/非有限包围盒、非有限或非法路径命令一律显式拒绝。
bool valid_clip_path(const ClipPath& cp) noexcept
{
    if (cp.cmds.empty()) return false;
    if (!std::isfinite(cp.bbox[0]) || !std::isfinite(cp.bbox[1]) || !std::isfinite(cp.bbox[2]) ||
        !std::isfinite(cp.bbox[3])) {
        return false;
    }
    if (!(cp.bbox[2] > cp.bbox[0]) || !(cp.bbox[3] > cp.bbox[1])) return false;
    for (const PathCmd& cmd : cp.cmds) {
        if (cmd.op != 'M' && cmd.op != 'L' && cmd.op != 'B' && cmd.op != 'C') return false;
        if (cmd.n < 0 || cmd.n > 6) return false;
        for (int i = 0; i < cmd.n; ++i) {
            if (!std::isfinite(cmd.p[i])) return false;
        }
    }
    return true;
}

// 页面级裁剪节点校验：父索引必须为 -1 或严格小于当前节点索引，保证链终止且可迭代展开。
void validate_clip_nodes(const PageIR& page)
{
    for (size_t i = 0; i < page.clip_sets.size(); ++i) {
        const ClipNode& node = page.clip_sets[i];
        if (node.parent < -1 || (node.parent >= 0 && static_cast<size_t>(node.parent) >= i)) {
            throw WriterInvalidDataError("invalid clip parent index in page clip nodes");
        }
        if (!valid_clip_path(node.path)) {
            throw WriterInvalidDataError("invalid clip path in page clip nodes");
        }
    }
}

void append_clip_xml(std::string& out, const ClipPath& cp, const BoxMm& obj_box)
{
    const double cx0 = cp.bbox[0];
    const double cy0 = cp.bbox[1];
    const double cx1 = cp.bbox[2];
    const double cy1 = cp.bbox[3];
    const double pbx = cx0 - obj_box.x;
    const double pby = cy0 - obj_box.y;
    out += "<ofd:Clip><ofd:Area CTM=\"1 0 0 1 ";
    append_num(out, pbx);
    out.push_back(' ');
    append_num(out, pby);
    out += "\"><ofd:Path Boundary=\"0 0 ";
    append_num(out, cx1 - cx0);
    out.push_back(' ');
    append_num(out, cy1 - cy0);
    out += "\" Stroke=\"false\" Fill=\"true\" Rule=\"";
    out += cp.even_odd ? "Even-Odd" : "NonZero";
    out += "\"><ofd:AbbreviatedData>";
    append_abbreviated(out, cp.cmds, cx0, cy0);
    out += "</ofd:AbbreviatedData></ofd:Path></ofd:Area></ofd:Clip>";
}

void append_clips_xml(std::string& out, const PageIR& page, int clip_set, const BoxMm& obj_box)
{
    if (clip_set == -1) return;
    if (clip_set < -1 || static_cast<size_t>(clip_set) >= page.clip_sets.size()) {
        throw WriterInvalidDataError("invalid clip set index");
    }
    std::vector<const ClipNode*> chain;
    int index = clip_set;
    while (index >= 0) {
        if (static_cast<size_t>(index) >= page.clip_sets.size()) {
            throw WriterInvalidDataError("invalid clip parent index");
        }
        const ClipNode& node = page.clip_sets[static_cast<size_t>(index)];
        if (node.parent < -1 || (node.parent >= 0 && node.parent >= index)) {
            throw WriterInvalidDataError("invalid clip parent index");
        }
        chain.push_back(&node);
        if (chain.size() > page.clip_sets.size()) {
            throw WriterInvalidDataError("invalid clip parent chain");
        }
        index = node.parent;
    }
    out += "<ofd:Clips TransFlag=\"false\">";
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const ClipPath& cp = (*it)->path;
        if (!valid_clip_path(cp)) throw WriterInvalidDataError("invalid clip path");
        append_clip_xml(out, cp, obj_box);
    }
    out += "</ofd:Clips>";
}

// ---------- 页面写出预检（D-57） ----------
// 仅做与 page_xml 等价的数值/裁剪/结构校验，不构造 XML/不哈希资源/不分配输出字符串；
// 用于 pipeline AUTO 回退前确认本页可写出，避免预检阶段完整序列化一遍再在 add_page 重复序列化。
inline void validate_output_number(double v, int decimals = 4)
{
    if (!std::isfinite(v)) {
        throw WriterInvalidDataError("non-finite geometry value in OFD output");
    }
    if (std::fabs(v) < 5e-7) v = 0.0;
    // 常规坐标远小于该阈值；仅在极端有限值可能触及 fmt_num 的 64 字节缓冲上限时才精确格式化。
    if (std::fabs(v) < 1e40) return;
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    if (n < 0 || static_cast<size_t>(n) >= sizeof(buf)) {
        throw WriterInvalidDataError("geometry value out of range for OFD output");
    }
}

void validate_clip_reference(const PageIR& page, int clip_set)
{
    if (clip_set == -1) return;
    if (clip_set < -1 || static_cast<size_t>(clip_set) >= page.clip_sets.size()) {
        throw WriterInvalidDataError("invalid clip set index");
    }
    // validate_clip_nodes 已确保所有节点父链合法；此处仍确认引用节点有效，与 clips_xml 一致。
    const ClipNode& node = page.clip_sets[static_cast<size_t>(clip_set)];
    if (node.parent < -1 || (node.parent >= 0 && node.parent >= clip_set)) {
        throw WriterInvalidDataError("invalid clip parent index");
    }
    if (!valid_clip_path(node.path)) throw WriterInvalidDataError("invalid clip path");
}

void validate_stroke_style(const StrokeStyle& style)
{
    validate_output_number(style.line_width);
    validate_output_number(style.miter);
    validate_output_number(style.dash_phase);
    for (double dash : style.dashes) validate_output_number(dash);
}

void validate_path_commands(const std::vector<PathCmd>& cmds, double origin_x, double origin_y)
{
    for (const PathCmd& c : cmds) {
        if (c.op != 'M' && c.op != 'L' && c.op != 'B' && c.op != 'C') {
            throw WriterInvalidDataError("invalid path command in OFD output");
        }
        if (c.n < 0 || c.n > 6) {
            throw WriterInvalidDataError("invalid path command in OFD output");
        }
        for (int i = 0; i < c.n; ++i) {
            validate_output_number(c.p[i] - ((i % 2) == 1 ? origin_y : origin_x));
        }
    }
}

void validate_page_for_write(const PageIR& page)
{
    validate_clip_nodes(page);
    const double pw = page.width_mm > 0.0 ? page.width_mm : 210.0;
    const double ph = page.height_mm > 0.0 ? page.height_mm : 297.0;
    validate_output_number(pw);
    validate_output_number(ph);

    for (const OpRef& ref : page.z_order) {
        if (ref.kind == OpKind::Path) {
            if (ref.index >= page.paths.size()) continue;
            const PathOp& p = page.paths[ref.index];
            if (p.cmds.empty()) continue;
            const BoxMm box = box_from_bbox(p.bbox, 0.2);
            validate_output_number(box.x);
            validate_output_number(box.y);
            validate_output_number(box.w);
            validate_output_number(box.h);
            if (p.stroke) validate_stroke_style(p.stroke_style);
            validate_clip_reference(page, p.clip_set);
            validate_path_commands(p.cmds, box.x, box.y);
        }
        else if (ref.kind == OpKind::Text) {
            if (ref.index >= page.texts.size()) continue;
            const TextOp& t = page.texts[ref.index];
            if (t.glyphs.empty()) continue;
            const std::vector<DrawGlyph> draws = collect_draw_glyphs(t);
            if (draws.empty()) continue;
            const BoxMm box = box_from_bbox(t.bbox, 0.25);
            validate_output_number(box.x);
            validate_output_number(box.y);
            validate_output_number(box.w);
            validate_output_number(box.h);
            validate_output_number(t.size);
            validate_output_number(t.dir_x);
            validate_output_number(t.dir_y);
            if (t.stroke) validate_stroke_style(t.stroke_style);
            validate_clip_reference(page, t.clip_set);
            const bool rotated = !(t.dir_x > 0.9999 && std::fabs(t.dir_y) < 0.0001);
            const bool use_ctm = rotated || t.mirrored;
            const double ux = t.dir_x;
            const double uy = t.dir_y;
            const double vx = -uy;
            const double vy = ux;
            const double ycol_x = t.mirrored ? -vx : vx;
            const double ycol_y = t.mirrored ? -vy : vy;
            const double g0x = draws[0].glyph->ox;
            const double g0y = draws[0].glyph->oy;
            if (use_ctm) {
                const double y0_local = t.size > 0.0 ? t.size : 1.0;
                const double p0x = g0x - box.x;
                const double p0y = g0y - box.y;
                validate_output_number(ux);
                validate_output_number(uy);
                validate_output_number(ycol_x);
                validate_output_number(ycol_y);
                validate_output_number(p0x - y0_local * ycol_x);
                validate_output_number(p0y - y0_local * ycol_y);
                validate_output_number(y0_local);
                for (size_t i = 1; i < draws.size(); ++i) {
                    const double rx = draws[i].glyph->ox - draws[i - 1].glyph->ox;
                    const double ry = draws[i].glyph->oy - draws[i - 1].glyph->oy;
                    validate_output_number(rx * ux + ry * uy);
                    validate_output_number(rx * ycol_x + ry * ycol_y);
                }
            }
            else {
                validate_output_number(g0x - box.x);
                validate_output_number(g0y - box.y);
                for (size_t i = 1; i < draws.size(); ++i) {
                    validate_output_number(draws[i].glyph->ox - draws[i - 1].glyph->ox);
                    validate_output_number(draws[i].glyph->oy - draws[i - 1].glyph->oy);
                }
            }
        }
        else if (ref.kind == OpKind::Image) {
            if (ref.index >= page.images.size()) continue;
            const ImageOp& img = page.images[ref.index];
            const double x0 = img.rect[0];
            const double y0 = img.rect[1];
            const double w = std::max(img.rect[2] - img.rect[0], 0.02);
            const double h = std::max(img.rect[3] - img.rect[1], 0.02);
            double a = img.matrix[0];
            double b = img.matrix[1];
            double c = img.matrix[2];
            double d = img.matrix[3];
            double e = img.matrix[4];
            double f = img.matrix[5];
            if (a == 0.0 && b == 0.0 && c == 0.0 && d == 0.0 && e == 0.0 && f == 0.0) {
                a = w;
                d = h;
                e = x0;
                f = y0;
            }
            validate_output_number(x0);
            validate_output_number(y0);
            validate_output_number(w);
            validate_output_number(h);
            validate_output_number(a);
            validate_output_number(b);
            validate_output_number(c);
            validate_output_number(d);
            validate_output_number(e - x0);
            validate_output_number(f - y0);
            validate_clip_reference(page, img.clip_set);
        }
        else if (ref.kind == OpKind::Shading) {
            if (ref.index >= page.shadings.size()) continue;
            const ShadingOp& sh = page.shadings[ref.index];
            const Gradient& g = sh.gradient;
            if (g.radial) {
                validate_output_number(g.start[0]);
                validate_output_number(g.start[1]);
                validate_output_number(g.start_radius);
                if (g.eccentricity > 1e-9) {
                    validate_output_number(g.eccentricity, 6);
                    validate_output_number(g.angle, 4);
                }
                validate_output_number(g.end[0]);
                validate_output_number(g.end[1]);
                validate_output_number(g.end_radius);
            }
            else {
                validate_output_number(g.start[0]);
                validate_output_number(g.start[1]);
                validate_output_number(g.end[0]);
                validate_output_number(g.end[1]);
            }
            for (const ColorStop& stop : g.stops) validate_output_number(stop.position);
            validate_clip_reference(page, sh.clip_set);
        }
    }
}

// ---------- zlib raw DEFLATE 与 ZIP ----------

// 仅在压缩结果严格小于输入时返回 true 并写出 out；否则返回 false（调用方改用 stored）。
// 输出缓冲上限取输入大小，避免 deflateBound 在 32 位 uLong 上溢出，也避免压缩无收益时分配更大缓冲。
bool raw_deflate_if_smaller(const uint8_t* data, size_t size, uint64_t max_entry_size, std::vector<uint8_t>& out)
{
    out.clear();
    if (size > max_entry_size) {
        throw WriterLimitError("ZIP32 limit exceeded: entry uncompressed size");
    }
    if (size == 0) return false;
    if (size > static_cast<size_t>(std::numeric_limits<uInt>::max())) {
        throw WriterLimitError("ZIP32 limit exceeded: deflate input size");
    }
    z_stream zs{};
    const int init_rc =
        deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    if (init_rc == Z_MEM_ERROR) throw std::bad_alloc{};
    if (init_rc != Z_OK) throw std::runtime_error("zlib deflateInit2 failed");
    // M06：初始化成功后立即由 RAII 守卫接管 z_stream。后续输出缓冲分配、
    // 压缩失败或注入的 bad_alloc 都会调用 deflateEnd，避免 zlib 内部状态泄漏。
    struct DeflateGuard {
        z_stream* stream;
        ~DeflateGuard() { deflateEnd(stream); }
    } guard{&zs};
    ::ofdium::testing::fault_point("writer.deflate");
    std::vector<uint8_t> buf(size);
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(size);
    zs.next_out = buf.data();
    zs.avail_out = static_cast<uInt>(buf.size());
    for (;;) {
        const int rc = deflate(&zs, Z_FINISH);
        if (rc == Z_MEM_ERROR) throw std::bad_alloc{};
        if (rc == Z_STREAM_END) {
            if (zs.total_out < size) {
                buf.resize(static_cast<size_t>(zs.total_out));
                out.swap(buf);
                return true;
            }
            return false;
        }
        if (rc == Z_OK || rc == Z_BUF_ERROR) {
            if (zs.avail_out == 0) return false;  // 输出已达到输入大小，压缩无收益
            if (rc == Z_OK) continue;
        }
        throw std::runtime_error("zlib deflate failed");
    }
}

uint32_t crc32_bytes(const uint8_t* data, size_t size)
{
    uLong crc = crc32(0L, Z_NULL, 0);
    size_t offset = 0;
    while (offset < size) {
        const size_t chunk = std::min<size_t>(size - offset, 0x40000000u);
        crc = crc32(crc, data + offset, static_cast<uInt>(chunk));
        offset += chunk;
    }
    return static_cast<uint32_t>(crc);
}

void put16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void put32(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

struct ZipEntry {
    std::string name;
    std::vector<uint8_t> data;
    bool compress = true;
};

// 将上限夹到 ZIP32（无 ZIP64 标记冲突）的硬上限，避免调用方传入更大值绕过检查。
detail::Zip32Limits effective_zip_limits(const detail::Zip32Limits& in)
{
    detail::Zip32Limits l = in;
    if (l.max_archive_size > 0xFFFFFFFFull) l.max_archive_size = 0xFFFFFFFFull;
    if (l.max_entry_size > 0xFFFFFFFEull) l.max_entry_size = 0xFFFFFFFEull;
    if (l.max_offset > 0xFFFFFFFEull) l.max_offset = 0xFFFFFFFEull;
    if (l.max_entries > 0xFFFEu) l.max_entries = 0xFFFEu;
    if (l.max_name_length > 0xFFFFu) l.max_name_length = 0xFFFFu;
    return l;
}

void require_zip_limit(bool ok, const char* what)
{
    if (!ok) throw WriterLimitError(std::string("ZIP32 limit exceeded: ") + what);
}

void require_zip_add(uint64_t& acc, uint64_t amount, uint64_t limit, const char* what)
{
    if (amount > std::numeric_limits<uint64_t>::max() - acc || acc + amount > limit) {
        throw WriterLimitError(std::string("ZIP32 limit exceeded: ") + what);
    }
    acc += amount;
}

std::vector<uint8_t> build_zip(const std::vector<ZipEntry>& entries, const detail::Zip32Limits& raw_limits)
{
    const detail::Zip32Limits limits = effective_zip_limits(raw_limits);
    require_zip_limit(entries.size() <= limits.max_entries, "entry count");
    const uint16_t dos_date = 0x0021;  // 1980-01-01
    const uint16_t flags = 0x0800;     // UTF-8 文件名
    struct Central {
        std::string name;
        uint16_t method = 0;
        uint32_t crc = 0;
        uint32_t csize = 0;
        uint32_t uncompressed_size = 0;
        uint32_t offset = 0;
    };
    struct Prepared {
        const ZipEntry* entry = nullptr;
        std::vector<uint8_t> compressed;
        const uint8_t* payload = nullptr;
        size_t payload_size = 0;
        Central central;
    };
    std::vector<Prepared> prepared;
    prepared.reserve(entries.size());
    uint64_t local_total = 0;
    for (const ZipEntry& e : entries) {
        require_zip_limit(!e.name.empty(), "entry name");
        require_zip_limit(e.name.size() <= limits.max_name_length, "entry name length");
        require_zip_limit(e.data.size() <= limits.max_entry_size, "entry uncompressed size");
        Prepared p;
        p.entry = &e;
        p.central.name = e.name;
        p.central.crc = crc32_bytes(e.data.data(), e.data.size());
        p.central.uncompressed_size = static_cast<uint32_t>(e.data.size());  // 已验证 <= 0xFFFFFFFE
        p.payload = e.data.data();
        p.payload_size = e.data.size();
        if (e.compress && e.data.size() > 64) {
            if (raw_deflate_if_smaller(e.data.data(), e.data.size(), limits.max_entry_size, p.compressed)) {
                p.central.method = 8;
                p.payload = p.compressed.data();
                p.payload_size = p.compressed.size();
            }
        }
        require_zip_limit(p.payload_size <= limits.max_entry_size, "entry compressed size");
        require_zip_limit(p.payload_size <= 0xFFFFFFFEull, "entry compressed size");
        const uint64_t offset = local_total;
        require_zip_limit(offset <= limits.max_offset, "entry local header offset");
        const uint64_t record = 30ull + e.name.size() + p.payload_size;
        require_zip_add(local_total, record, limits.max_archive_size, "archive size");
        p.central.csize = static_cast<uint32_t>(p.payload_size);
        p.central.offset = static_cast<uint32_t>(offset);
        prepared.push_back(std::move(p));
    }
    const uint64_t cd_offset = local_total;
    require_zip_limit(cd_offset <= limits.max_offset, "central directory offset");
    uint64_t cd_size = 0;
    for (const Prepared& p : prepared) {
        const uint64_t record = 46ull + p.central.name.size();
        require_zip_add(cd_size, record, limits.max_offset, "central directory size");
    }
    uint64_t total = cd_offset;
    require_zip_add(total, cd_size, limits.max_archive_size, "archive size");
    require_zip_add(total, 22ull, limits.max_archive_size, "archive size");
    require_zip_limit(cd_size <= 0xFFFFFFFEull && cd_offset <= 0xFFFFFFFEull, "central directory field");

    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(total));
    for (const Prepared& p : prepared) {
        const ZipEntry& e = *p.entry;
        put32(out, 0x04034b50U);
        put16(out, 20);
        put16(out, flags);
        put16(out, p.central.method);
        put16(out, 0);
        put16(out, dos_date);
        put32(out, p.central.crc);
        put32(out, p.central.csize);
        put32(out, p.central.uncompressed_size);
        put16(out, static_cast<uint16_t>(p.central.name.size()));
        put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        if (p.payload_size > 0) out.insert(out.end(), p.payload, p.payload + p.payload_size);
    }
    for (const Prepared& p : prepared) {
        const Central& c = p.central;
        put32(out, 0x02014b50U);
        put16(out, 20);
        put16(out, 20);
        put16(out, flags);
        put16(out, c.method);
        put16(out, 0);
        put16(out, dos_date);
        put32(out, c.crc);
        put32(out, c.csize);
        put32(out, c.uncompressed_size);
        put16(out, static_cast<uint16_t>(c.name.size()));
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put32(out, 0);
        put32(out, c.offset);
        out.insert(out.end(), c.name.begin(), c.name.end());
    }
    put32(out, 0x06054b50U);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<uint16_t>(prepared.size()));
    put16(out, static_cast<uint16_t>(prepared.size()));
    put32(out, static_cast<uint32_t>(cd_size));
    put32(out, static_cast<uint32_t>(cd_offset));
    put16(out, 0);
    return out;
}

const char* kXmlHead = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
const char* kOfdNs = "xmlns:ofd=\"http://www.ofdspec.org/2016\"";

struct FontRes {
    int id = 0;
    std::string name;    // FontName（逻辑字体族名 / 嵌入字体 PostScript 名）
    std::string family;  // FamilyName
    bool bold = false;
    bool italic = false;
    bool serif = false;
    bool mono = false;
    bool embedded = false;
    std::string filename;
    std::shared_ptr<const EmbeddedFont> source;  // 嵌入字体源程序（子集化前；跨页共享）
    std::set<int> used_gids;                     // 文档内使用到的 GID（供收尾统一子集化）
    bool subset_applied = false;                 // 收尾实际写出的字体程序是否为子集化结果
};

struct ImageRes {
    int id = 0;
    std::string format;
    std::string filename;
};

enum class EntryKind { FrontPre, AnnotationFile, FrontPost, Page, Image, Font };

// D-54：内存与流式写出共用唯一的确定性条目次序（同类内保持生成顺序）。
constexpr EntryKind kEntryKindOrder[] = {EntryKind::FrontPre, EntryKind::AnnotationFile, EntryKind::FrontPost,
                                         EntryKind::Page,     EntryKind::Image,          EntryKind::Font};

// Builder 的出口：内存构建（build_ofd/测试）直接收集 ZipEntry；流式构建写到临时 spool。
class BuildSink {
public:
    virtual ~BuildSink() = default;
    virtual void add(EntryKind kind, std::string name, const void* data, size_t size, bool compress) = 0;
};

class MemorySink : public BuildSink {
public:
    void add(EntryKind kind, std::string name, const void* data, size_t size, bool compress) override
    {
        ZipEntry e;
        e.name = std::move(name);
        const uint8_t* p = static_cast<const uint8_t*>(data);
        if (size > 0) e.data.assign(p, p + size);
        e.compress = compress;
        pending.push_back(Pending{kind, std::move(e)});
    }
    // 与 StreamSink 完全相同的按类稳定排序；移动 ZipEntry，不复制负载与名称。
    std::vector<ZipEntry> take_ordered()
    {
        std::vector<ZipEntry> ordered;
        ordered.reserve(pending.size());
        for (EntryKind kind : kEntryKindOrder) {
            for (Pending& p : pending) {
                if (p.kind == kind) ordered.push_back(std::move(p.entry));
            }
        }
        if (ordered.size() != pending.size()) throw WriterInvalidDataError("unknown OFD entry kind");
        pending.clear();
        return ordered;
    }

private:
    struct Pending {
        EntryKind kind = EntryKind::FrontPre;
        ZipEntry entry;
    };
    std::vector<Pending> pending;
};

class Builder {
public:
    Builder(BuildSink* sink, FontSubsetFn subset_fn, std::vector<std::string>* subset_names)
        : sink_(sink), subset_fn_(std::move(subset_fn)), subset_names_(subset_names)
    {
    }
    void add_page(const PageIR& page);
    void finish(const std::string& doc_id_hex, const DocumentExtras& extras);
    void check_page(const PageIR& page) { (void)page_xml(page); }
    // 按实际字体资源查询是否以子集写出；无分配、不抛。
    bool font_was_subset(const EmbeddedFont& font) const noexcept;

private:
    int alloc_id()
    {
        // OFD ID 为 xs:unsignedInt；内部以 int 保存，达到 INT_MAX 前拒绝，避免有符号溢出/非法 ID。
        if (next_id_ <= 0 || next_id_ >= std::numeric_limits<int>::max()) {
            throw WriterLimitError("OFD object ID limit exceeded");
        }
        return next_id_++;
    }
    int intern_font(const TextOp& text);
    int intern_image(const ImageOp& image);
    void note_font_gids(int font_id, const TextOp& text);
    void emit(EntryKind kind, std::string name, const std::string& data, bool compress);
    void emit(EntryKind kind, std::string name, const std::vector<uint8_t>& data, bool compress);
    std::string page_xml(const PageIR& page);
    std::string action_xml(bool has_uri, const std::string& uri, bool has_goto, int target_page) const;
    void append_outline_xml(std::string& out, const std::vector<OutlineNode>& nodes) const;
    std::string page_annot_xml(const std::vector<LinkAnnot>& links);
    std::string annotations_index_xml() const;
    std::string doc_info_xml(const std::string& doc_id, const DocumentMetadata& md) const;

    BuildSink* sink_ = nullptr;
    FontSubsetFn subset_fn_;
    std::vector<std::string>* subset_names_ = nullptr;
    int next_id_ = 1;
    std::vector<int> page_ids_;
    // 仅保存含链接的页，避免为无注释页长期保留空 links 向量（精简流式元数据）。
    struct AnnotationSource {
        size_t page_index = 0;
        std::vector<LinkAnnot> links;
    };
    std::vector<AnnotationSource> annotation_sources_;
    std::vector<size_t> annotation_pages_;  // finish 实际写出注释文件的页序号（保持页序）
    std::vector<FontRes> fonts_;
    std::map<int, size_t> font_positions_;
    std::map<std::string, int> font_index_;
    std::map<const EmbeddedFont*, std::string> font_ptr_keys_;
    std::vector<ImageRes> images_;
    std::map<std::string, int> image_index_;
    int image_counter_ = 0;
    int font_counter_ = 0;
    double doc_w_ = 0.0;
    double doc_h_ = 0.0;
};

std::string Builder::action_xml(bool has_uri, const std::string& uri, bool has_goto, int target_page) const
{
    if (has_uri && !uri.empty()) {
        return "<ofd:Action Event=\"CLICK\"><ofd:URI URI=\"" + xml_safe(uri) + "\"/></ofd:Action>";
    }
    if (has_goto && target_page >= 0 && static_cast<size_t>(target_page) < page_ids_.size()) {
        return "<ofd:Action Event=\"CLICK\"><ofd:Goto><ofd:Dest Type=\"Fit\" PageID=\"" +
               std::to_string(page_ids_[static_cast<size_t>(target_page)]) +
               "\"/></ofd:Goto></ofd:Action>";
    }
    return {};
}

void Builder::append_outline_xml(std::string& out, const std::vector<OutlineNode>& nodes) const
{
    for (const OutlineNode& node : nodes) {
        const std::string action = action_xml(node.has_uri, node.uri, node.has_goto, node.target_page);
        if (action.empty() && node.children.empty()) continue;
        std::string child;
        append_outline_xml(child, node.children);
        const std::string title = node.title.empty() ? std::string("Untitled") : node.title;
        out += "<ofd:OutlineElem Title=\"" + xml_safe(title) + "\">";
        if (!action.empty()) out += "<ofd:Actions>" + action + "</ofd:Actions>";
        out += child;
        out += "</ofd:OutlineElem>";
    }
}

std::string Builder::page_annot_xml(const std::vector<LinkAnnot>& links)
{
    std::string body;
    for (const LinkAnnot& link : links) {
        double x0 = link.rect[0];
        double y0 = link.rect[1];
        double x1 = link.rect[2];
        double y1 = link.rect[3];
        if (x1 < x0) std::swap(x0, x1);
        if (y1 < y0) std::swap(y0, y1);
        const double w = x1 - x0;
        const double h = y1 - y0;
        if (!(w > 0.0) || !(h > 0.0)) continue;
        const std::string action = action_xml(link.has_uri, link.uri, link.has_goto, link.target_page);
        if (action.empty()) continue;
        const int annot_id = alloc_id();
        const int path_id = alloc_id();
        body += "<ofd:Annot ID=\"" + std::to_string(annot_id) +
                "\" Type=\"Link\" Creator=\"OFDium\" LastModDate=\"1980-01-01\"><ofd:Appearance>" +
                "<ofd:PathObject ID=\"" + std::to_string(path_id) + "\" Boundary=\"" + fmt_num(x0) + " " +
                fmt_num(y0) + " " + fmt_num(w) + " " + fmt_num(h) +
                "\" Stroke=\"false\" Fill=\"false\"><ofd:Actions>" + action + "</ofd:Actions>" +
                "<ofd:AbbreviatedData>M 0 0 L " + fmt_num(w) + " 0 L " + fmt_num(w) + " " + fmt_num(h) +
                " L 0 " + fmt_num(h) +
                " C</ofd:AbbreviatedData></ofd:PathObject></ofd:Appearance></ofd:Annot>";
    }
    if (body.empty()) return {};
    return std::string(kXmlHead) + "<ofd:PageAnnot " + kOfdNs + ">" + body + "</ofd:PageAnnot>";
}

std::string Builder::annotations_index_xml() const
{
    std::string xml = std::string(kXmlHead) + "<ofd:Annotations " + kOfdNs + ">";
    for (size_t page_index : annotation_pages_) {
        xml += "<ofd:Page PageID=\"" + std::to_string(page_ids_[page_index]) +
               "\"><ofd:FileLoc>Annotations/Page_" + std::to_string(page_index) + ".xml</ofd:FileLoc></ofd:Page>";
    }
    xml += "</ofd:Annotations>";
    return xml;
}

std::string Builder::doc_info_xml(const std::string& doc_id, const DocumentMetadata& md) const
{
    std::string out = "<ofd:DocInfo><ofd:DocID>" + doc_id + "</ofd:DocID>";
    if (!md.title.empty()) out += "<ofd:Title>" + xml_safe(md.title) + "</ofd:Title>";
    if (!md.author.empty()) out += "<ofd:Author>" + xml_safe(md.author) + "</ofd:Author>";
    if (!md.subject.empty()) out += "<ofd:Subject>" + xml_safe(md.subject) + "</ofd:Subject>";
    const std::string cdate = normalize_ofd_date(md.creation_date);
    if (!cdate.empty()) out += "<ofd:CreationDate>" + cdate + "</ofd:CreationDate>";
    const std::string mdate = normalize_ofd_date(md.mod_date);
    if (!mdate.empty()) out += "<ofd:ModDate>" + mdate + "</ofd:ModDate>";
    const std::vector<std::string> keywords = split_keywords(md.keywords);
    if (!keywords.empty()) {
        out += "<ofd:Keywords>";
        for (const std::string& k : keywords) out += "<ofd:Keyword>" + xml_safe(k) + "</ofd:Keyword>";
        out += "</ofd:Keywords>";
    }
    // D-55：版本号唯一来源为公开头 OFDIUM_VERSION_STRING，避免 OFD 元数据与产品版本漂移。
    out += "<ofd:Creator>OFDium</ofd:Creator><ofd:CreatorVersion>";
    out += OFDIUM_VERSION_STRING;
    out += "</ofd:CreatorVersion></ofd:DocInfo>";
    return out;
}

void Builder::emit(EntryKind kind, std::string name, const std::string& data, bool compress)
{
    if (sink_ != nullptr) sink_->add(kind, std::move(name), data.data(), data.size(), compress);
}

void Builder::emit(EntryKind kind, std::string name, const std::vector<uint8_t>& data, bool compress)
{
    if (sink_ != nullptr) sink_->add(kind, std::move(name), data.data(), data.size(), compress);
}

int Builder::intern_font(const TextOp& text)
{
    if (text.embedded != nullptr && !text.embedded->bytes.empty()) {
        const EmbeddedFont& ef = *text.embedded;
        const std::string format = ef.format == "otf" ? "otf" : "ttf";
        const std::string ps = ef.postscript_name.empty() ? ef.family : ef.postscript_name;
        std::string key;
        const auto cached_key = font_ptr_keys_.find(&ef);
        if (cached_key != font_ptr_keys_.end()) {
            key = cached_key->second;
        }
        else {
            const uint64_t h1 = fnv1a64(ef.bytes.data(), ef.bytes.size(), 1469598103934665603ULL);
            const uint64_t h2 = fnv1a64(ef.bytes.data(), ef.bytes.size(), 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL);
            key = "E|" + format + "|" + ps + "|" + hex64(h1) + ":" + hex64(h2);
            font_ptr_keys_.emplace(&ef, key);
        }
        const auto found = font_index_.find(key);
        if (found != font_index_.end()) {
            return found->second;
        }
        FontRes fr;
        fr.id = alloc_id();
        fr.name = ps.empty() ? "Unknown" : ps;
        fr.family = ef.family.empty() ? fr.name : ef.family;
        fr.bold = ef.bold || text.bold;
        fr.italic = ef.italic || text.italic;
        fr.serif = text.serif;
        fr.mono = text.mono;
        fr.embedded = true;
        if (font_counter_ < 0 || font_counter_ >= std::numeric_limits<int>::max()) {
            throw WriterLimitError("OFD font resource count limit exceeded");
        }
        fr.filename = "font_" + std::to_string(font_counter_++) + (format == "otf" ? ".otf" : ".ttf");
        fr.source = text.embedded;
        fonts_.push_back(std::move(fr));
        font_positions_[fonts_.back().id] = fonts_.size() - 1;
        font_index_[key] = fonts_.back().id;
        return fonts_.back().id;
    }

    std::string name = text.font_name;
    bool bold = text.bold;
    bool italic = text.italic;
    canonicalize_font(name, bold, italic);
    if (name.empty()) name = "Unknown";
    const std::string key = name + "|" + (bold ? "b" : "-") + (italic ? "i" : "-") +
                            (text.serif ? "s" : "-") + (text.mono ? "m" : "-");
    const auto it = font_index_.find(key);
    if (it != font_index_.end()) {
        return it->second;
    }
    FontRes fr;
    fr.id = alloc_id();
    fr.name = name;
    fr.family = name;
    fr.bold = bold;
    fr.italic = italic;
    fr.serif = text.serif;
    fr.mono = text.mono;
    fonts_.push_back(std::move(fr));
    font_positions_[fonts_.back().id] = fonts_.size() - 1;
    font_index_[key] = fonts_.back().id;
    return fonts_.back().id;
}

void Builder::note_font_gids(int font_id, const TextOp& text)
{
    const auto pos = font_positions_.find(font_id);
    if (pos == font_positions_.end()) return;
    FontRes& fr = fonts_[pos->second];
    if (!fr.embedded) return;
    if (!text.clusters.empty()) {
        for (const TextCluster& cluster : text.clusters) {
            if (cluster.gid >= 0) fr.used_gids.insert(cluster.gid);
        }
    }
    else {
        for (const Glyph& glyph : text.glyphs) {
            if (glyph.gid >= 0) fr.used_gids.insert(glyph.gid);
        }
    }
}

// 按实际字体资源查询子集结果：优先指针 -> 内容键 -> 资源 ID -> 字体记录；
// 未登记指针时按去重键（format + PostScript/族名 + 字节）线性匹配，可处理同内容的不同对象。
// 全程只读查找，无内存分配、不抛异常；同名不同字节的字体仍是不同资源。
bool Builder::font_was_subset(const EmbeddedFont& font) const noexcept
{
    const auto key_it = font_ptr_keys_.find(&font);
    if (key_it != font_ptr_keys_.end()) {
        const auto id_it = font_index_.find(key_it->second);
        if (id_it == font_index_.end()) return false;
        const auto pos_it = font_positions_.find(id_it->second);
        if (pos_it == font_positions_.end() || pos_it->second >= fonts_.size()) return false;
        return fonts_[pos_it->second].subset_applied;
    }
    if (font.bytes.empty()) return false;
    const std::string_view format = font.format == "otf" ? "otf" : "ttf";
    const std::string_view ps = font.postscript_name.empty() ? std::string_view(font.family)
                                                              : std::string_view(font.postscript_name);
    for (const FontRes& fr : fonts_) {
        if (!fr.embedded || !fr.source) continue;
        const EmbeddedFont& src = *fr.source;
        if (src.bytes.size() != font.bytes.size()) continue;
        const std::string_view src_format = src.format == "otf" ? "otf" : "ttf";
        const std::string_view src_ps = src.postscript_name.empty() ? std::string_view(src.family)
                                                                     : std::string_view(src.postscript_name);
        if (src_format != format || src_ps != ps) continue;
        if (src.bytes != font.bytes) continue;
        return fr.subset_applied;
    }
    return false;
}

int Builder::intern_image(const ImageOp& image)
{
    const uint64_t h1 = fnv1a64(image.bytes.data(), image.bytes.size(), 1469598103934665603ULL);
    const uint64_t h2 = fnv1a64(image.bytes.data(), image.bytes.size(), 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL);
    const std::string key = image.format + ":" + hex64(h1) + ":" + hex64(h2);
    const auto it = image_index_.find(key);
    if (it != image_index_.end()) {
        return it->second;
    }
    ImageRes ir;
    ir.id = alloc_id();
    ir.format = image.format == "jpg" ? "jpg" : "png";
    if (image_counter_ < 0 || image_counter_ >= std::numeric_limits<int>::max()) {
        throw WriterLimitError("OFD image resource count limit exceeded");
    }
    ir.filename = "image_" + std::to_string(image_counter_++) + (ir.format == "jpg" ? ".jpg" : ".png");
    // 图片资源首次出现即流式写出（不保留字节），DocumentRes 只记录资源元数据。
    emit(EntryKind::Image, "Doc_0/Res/" + ir.filename, image.bytes, false);
    images_.push_back(std::move(ir));
    image_index_[key] = images_.back().id;
    return images_.back().id;
}

std::string Builder::page_xml(const PageIR& page)
{
    validate_clip_nodes(page);
    const double pw = page.width_mm > 0.0 ? page.width_mm : 210.0;
    const double ph = page.height_mm > 0.0 ? page.height_mm : 297.0;
    if (doc_w_ == 0.0) {
        doc_w_ = pw;
        doc_h_ = ph;
    }
    const int page_id = alloc_id();
    const int layer_id = alloc_id();
    page_ids_.push_back(page_id);

    std::string objects;
    for (const OpRef& ref : page.z_order) {
        if (ref.kind == OpKind::Path) {
            if (ref.index >= page.paths.size()) continue;
            const PathOp& p = page.paths[ref.index];
            if (p.cmds.empty()) continue;
            const BoxMm box = box_from_bbox(p.bbox, 0.2);
            const int id = alloc_id();
            objects += "<ofd:PathObject ID=\"";
            append_int(objects, id);
            objects += "\" Boundary=\"";
            append_box(objects, box);
            objects += "\" Stroke=\"";
            objects += p.stroke ? "true" : "false";
            objects += "\" Fill=\"";
            objects += p.fill ? "true" : "false";
            objects.push_back('"');
            if (p.fill) {
                objects += " Rule=\"";
                objects += p.even_odd ? "Even-Odd" : "NonZero";
                objects.push_back('"');
            }
            if (p.stroke) append_stroke_style(objects, p.stroke_style);
            objects += " Alpha=\"";
            append_alpha(objects, p.alpha);
            objects += "\">";
            append_clips_xml(objects, page, p.clip_set, box);
            if (p.stroke) {
                objects += "<ofd:StrokeColor Value=\"";
                append_rgb(objects, p.color);
                objects += "\"/>";
            }
            if (p.fill) {
                objects += "<ofd:FillColor Value=\"";
                append_rgb(objects, p.color);
                objects += "\"/>";
            }
            objects += "<ofd:AbbreviatedData>";
            append_abbreviated(objects, p.cmds, box.x, box.y);
            objects += "</ofd:AbbreviatedData></ofd:PathObject>";
        }
        else if (ref.kind == OpKind::Text) {
            if (ref.index >= page.texts.size()) continue;
            const TextOp& t = page.texts[ref.index];
            if (t.glyphs.empty()) continue;
            const std::vector<DrawGlyph> draws = collect_draw_glyphs(t);
            if (draws.empty()) continue;
            const int font_id = intern_font(t);
            note_font_gids(font_id, t);
            const int id = alloc_id();
            const BoxMm box = box_from_bbox(t.bbox, 0.25);
            const bool rotated = !(t.dir_x > 0.9999 && std::fabs(t.dir_y) < 0.0001);
            const bool use_ctm = rotated || t.mirrored;
            double first_x = 0.0;
            double first_y = 0.0;
            std::string ctm_attr;
            std::string dx;
            std::string dy;
            bool any_dy = false;
            const double ux = t.dir_x;
            const double uy = t.dir_y;
            const double vx = -uy;
            const double vy = ux;
            const double ycol_x = t.mirrored ? -vx : vx;
            const double ycol_y = t.mirrored ? -vy : vy;
            const double g0x = draws[0].glyph->ox;
            const double g0y = draws[0].glyph->oy;
            if (use_ctm) {
                const double y0_local = t.size > 0.0 ? t.size : 1.0;
                const double p0x = g0x - box.x;
                const double p0y = g0y - box.y;
                const double tx = p0x - y0_local * ycol_x;
                const double ty = p0y - y0_local * ycol_y;
                ctm_attr = " CTM=\"";
                append_num(ctm_attr, ux);
                ctm_attr.push_back(' ');
                append_num(ctm_attr, uy);
                ctm_attr.push_back(' ');
                append_num(ctm_attr, ycol_x);
                ctm_attr.push_back(' ');
                append_num(ctm_attr, ycol_y);
                ctm_attr.push_back(' ');
                append_num(ctm_attr, tx);
                ctm_attr.push_back(' ');
                append_num(ctm_attr, ty);
                ctm_attr.push_back('"');
                first_x = 0.0;
                first_y = y0_local;
                for (size_t i = 1; i < draws.size(); ++i) {
                    const double rx = draws[i].glyph->ox - draws[i - 1].glyph->ox;
                    const double ry = draws[i].glyph->oy - draws[i - 1].glyph->oy;
                    const double dxi = rx * ux + ry * uy;
                    const double dyi = rx * ycol_x + ry * ycol_y;
                    if (i > 1) {
                        dx += ' ';
                        dy += ' ';
                    }
                    append_num(dx, dxi);
                    append_num(dy, dyi);
                    if (std::fabs(dyi) > 0.001) any_dy = true;
                }
            }
            else {
                first_x = g0x - box.x;
                first_y = g0y - box.y;
                for (size_t i = 1; i < draws.size(); ++i) {
                    const double dxi = draws[i].glyph->ox - draws[i - 1].glyph->ox;
                    const double dyi = draws[i].glyph->oy - draws[i - 1].glyph->oy;
                    if (i > 1) {
                        dx += ' ';
                        dy += ' ';
                    }
                    append_num(dx, dxi);
                    append_num(dy, dyi);
                    if (std::fabs(dyi) > 0.001) any_dy = true;
                }
            }
            objects += "<ofd:TextObject ID=\"";
            append_int(objects, id);
            objects += "\" Boundary=\"";
            append_box(objects, box);
            objects += "\"";
            objects += ctm_attr;
            objects += " Font=\"";
            append_int(objects, font_id);
            objects += "\" Size=\"";
            append_num(objects, t.size);
            objects += "\" Stroke=\"";
            objects += t.stroke ? "true" : "false";
            objects += "\" Fill=\"";
            objects += t.fill ? "true" : "false";
            objects.push_back('"');
            if (t.vertical) objects += " ReadDirection=\"90\"";
            if (t.stroke) append_stroke_style(objects, t.stroke_style);
            objects += " Alpha=\"";
            append_alpha(objects, t.alpha);
            objects += "\">";
            append_clips_xml(objects, page, t.clip_set, box);
            if (t.fill) {
                objects += "<ofd:FillColor Value=\"";
                append_rgb(objects, t.color);
                objects += "\"/>";
            }
            if (t.stroke) {
                objects += "<ofd:StrokeColor Value=\"";
                append_rgb(objects, t.color);
                objects += "\"/>";
            }
            if (t.embedded != nullptr) objects += cg_transform_xml(draws, t.force_cgtransform);
            objects += "<ofd:TextCode X=\"";
            append_num(objects, first_x);
            objects += "\" Y=\"";
            append_num(objects, first_y);
            objects.push_back('"');
            if (draws.size() > 1) {
                if (!t.vertical) {
                    objects += " DeltaX=\"";
                    objects += dx;
                    objects.push_back('"');
                }
                if (any_dy) {
                    objects += " DeltaY=\"";
                    objects += dy;
                    objects.push_back('"');
                }
            }
            objects.push_back('>');
            objects += make_text_code(t);
            objects += "</ofd:TextCode></ofd:TextObject>";
        }
        else if (ref.kind == OpKind::Image) {
            if (ref.index >= page.images.size()) continue;
            const ImageOp& img = page.images[ref.index];
            const int img_id = intern_image(img);
            const int id = alloc_id();
            const double x0 = img.rect[0];
            const double y0 = img.rect[1];
            const double w = std::max(img.rect[2] - img.rect[0], 0.02);
            const double h = std::max(img.rect[3] - img.rect[1], 0.02);
            double a = img.matrix[0];
            double b = img.matrix[1];
            double c = img.matrix[2];
            double d = img.matrix[3];
            double e = img.matrix[4];
            double f = img.matrix[5];
            if (a == 0.0 && b == 0.0 && c == 0.0 && d == 0.0 && e == 0.0 && f == 0.0) {
                a = w;
                d = h;
                e = x0;
                f = y0;
            }
            const BoxMm ibox{x0, y0, w, h};
            objects += "<ofd:ImageObject ID=\"";
            append_int(objects, id);
            objects += "\" Boundary=\"";
            append_num(objects, x0);
            objects.push_back(' ');
            append_num(objects, y0);
            objects.push_back(' ');
            append_num(objects, w);
            objects.push_back(' ');
            append_num(objects, h);
            objects += "\" CTM=\"";
            append_num(objects, a);
            objects.push_back(' ');
            append_num(objects, b);
            objects.push_back(' ');
            append_num(objects, c);
            objects.push_back(' ');
            append_num(objects, d);
            objects.push_back(' ');
            append_num(objects, e - x0);
            objects.push_back(' ');
            append_num(objects, f - y0);
            objects += "\" ResourceID=\"";
            append_int(objects, img_id);
            objects += "\" Alpha=\"";
            append_alpha(objects, img.alpha);
            objects.push_back('"');
            if (img.clip_set == -1) {
                objects += "/>";
            }
            else {
                objects.push_back('>');
                append_clips_xml(objects, page, img.clip_set, ibox);
                objects += "</ofd:ImageObject>";
            }
        }
        else if (ref.kind == OpKind::Shading) {
            if (ref.index >= page.shadings.size()) continue;
            const ShadingOp& sh = page.shadings[ref.index];
            const int id = alloc_id();
            const BoxMm page_box{0.0, 0.0, pw, ph};
            objects += "<ofd:PathObject ID=\"";
            append_int(objects, id);
            objects += "\" Boundary=\"0 0 ";
            append_num(objects, pw);
            objects.push_back(' ');
            append_num(objects, ph);
            objects += "\" Stroke=\"false\" Fill=\"true\" Rule=\"NonZero\" Alpha=\"";
            append_alpha(objects, sh.alpha);
            objects += "\">";
            append_clips_xml(objects, page, sh.clip_set, page_box);
            objects += "<ofd:FillColor>";
            const Gradient& g = sh.gradient;
            if (g.radial) {
                objects += "<ofd:RadialShd StartPoint=\"";
                append_num(objects, g.start[0]);
                objects.push_back(' ');
                append_num(objects, g.start[1]);
                objects += "\" StartRadius=\"";
                append_num(objects, g.start_radius);
                if (g.eccentricity > 1e-9) {
                    objects += "\" Eccentricity=\"";
                    append_num(objects, g.eccentricity, 6);
                    objects += "\" Angle=\"";
                    append_num(objects, g.angle, 4);
                }
                objects += "\" EndPoint=\"";
                append_num(objects, g.end[0]);
                objects.push_back(' ');
                append_num(objects, g.end[1]);
                objects += "\" EndRadius=\"";
                append_num(objects, g.end_radius);
                objects += "\" Extend=\"";
                append_int(objects, g.extend);
                objects += "\">";
            }
            else {
                objects += "<ofd:AxialShd StartPoint=\"";
                append_num(objects, g.start[0]);
                objects.push_back(' ');
                append_num(objects, g.start[1]);
                objects += "\" EndPoint=\"";
                append_num(objects, g.end[0]);
                objects.push_back(' ');
                append_num(objects, g.end[1]);
                objects += "\" Extend=\"";
                append_int(objects, g.extend);
                objects += "\">";
            }
            for (const ColorStop& stop : g.stops) {
                objects += "<ofd:Segment Position=\"";
                append_num(objects, stop.position);
                objects += "\"><ofd:Color Value=\"";
                append_rgb(objects, stop.color);
                objects += "\"/></ofd:Segment>";
            }
            objects += g.radial ? "</ofd:RadialShd>" : "</ofd:AxialShd>";
            objects += "</ofd:FillColor><ofd:AbbreviatedData>M 0 0 L ";
            append_num(objects, pw);
            objects += " 0 L ";
            append_num(objects, pw);
            objects.push_back(' ');
            append_num(objects, ph);
            objects += " L 0 ";
            append_num(objects, ph);
            objects += " C</ofd:AbbreviatedData></ofd:PathObject>";
        }
    }

    std::string out;
    out.reserve(objects.size() + 256u);
    out += kXmlHead;
    out += "<ofd:Page ";
    out += kOfdNs;
    out += "><ofd:Area><ofd:PhysicalBox>0 0 ";
    append_num(out, pw);
    out.push_back(' ');
    append_num(out, ph);
    out += "</ofd:PhysicalBox></ofd:Area><ofd:Content><ofd:Layer ID=\"";
    append_int(out, layer_id);
    out += "\" Type=\"Body\">";
    out += objects;
    out += "</ofd:Layer></ofd:Content></ofd:Page>";
    return out;
}

void Builder::add_page(const PageIR& page)
{
    const size_t page_index = page_ids_.size();
    std::string xml = page_xml(page);
    emit(EntryKind::Page, "Doc_0/Pages/Page_" + std::to_string(page_index) + "/Content.xml", xml, true);
    if (!page.links.empty()) annotation_sources_.push_back(AnnotationSource{page_index, page.links});
}

void Builder::finish(const std::string& doc_id_hex, const DocumentExtras& extras)
{
    // 注释在全部页面之后分配 ID，保持与旧版确定性 ID 分配顺序一致。
    for (const AnnotationSource& source : annotation_sources_) {
        std::string axml = page_annot_xml(source.links);
        if (axml.empty()) continue;
        if (source.page_index > static_cast<size_t>(std::numeric_limits<int>::max())) {
            throw WriterLimitError("OFD annotation page index overflow");
        }
        annotation_pages_.push_back(source.page_index);
        emit(EntryKind::AnnotationFile, "Doc_0/Annotations/Page_" + std::to_string(source.page_index) + ".xml",
             axml, true);
    }

    std::string doc_id = doc_id_hex;
    if (doc_id.size() != 32) {
        doc_id = "00000000000000000000000000000000";
    }
    for (char& c : doc_id) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) c = '0';
    }

    const int max_unit_id = next_id_ - 1;

    const std::string ofd_xml = std::string(kXmlHead) + "<ofd:OFD " + kOfdNs + " Version=\"1.0\" DocType=\"OFD\">" +
                                "<ofd:DocBody>" + doc_info_xml(doc_id, extras.metadata) +
                                "<ofd:DocRoot>Doc_0/Document.xml</ofd:DocRoot></ofd:DocBody></ofd:OFD>";
    emit(EntryKind::FrontPre, "OFD.xml", ofd_xml, true);

    std::string document_xml = std::string(kXmlHead) + "<ofd:Document " + kOfdNs +
                               "><ofd:CommonData><ofd:MaxUnitID>" + std::to_string(max_unit_id) +
                               "</ofd:MaxUnitID><ofd:PageArea><ofd:PhysicalBox>0 0 " + fmt_num(doc_w_) + " " +
                               fmt_num(doc_h_) + "</ofd:PhysicalBox></ofd:PageArea>";
    if (!fonts_.empty()) document_xml += "<ofd:PublicRes>PublicRes.xml</ofd:PublicRes>";
    if (!images_.empty()) document_xml += "<ofd:DocumentRes>DocumentRes.xml</ofd:DocumentRes>";
    document_xml += "</ofd:CommonData><ofd:Pages>";
    for (size_t i = 0; i < page_ids_.size(); ++i) {
        document_xml += "<ofd:Page ID=\"" + std::to_string(page_ids_[i]) + "\" BaseLoc=\"Pages/Page_" +
                        std::to_string(i) + "/Content.xml\"/>";
    }
    document_xml += "</ofd:Pages>";
    if (!extras.outline.empty()) {
        std::string outline;
        append_outline_xml(outline, extras.outline);
        if (!outline.empty()) document_xml += "<ofd:Outlines>" + outline + "</ofd:Outlines>";
    }
    if (!annotation_pages_.empty()) document_xml += "<ofd:Annotations>Annotations.xml</ofd:Annotations>";
    document_xml += "</ofd:Document>";
    emit(EntryKind::FrontPre, "Doc_0/Document.xml", document_xml, true);

    if (!annotation_pages_.empty()) {
        const std::string axml = annotations_index_xml();
        emit(EntryKind::FrontPre, "Doc_0/Annotations.xml", axml, true);
    }

    if (!fonts_.empty()) {
        std::string xml = std::string(kXmlHead) + "<ofd:Res " + kOfdNs + " BaseLoc=\"Res\"><ofd:Fonts>";
        for (const FontRes& f : fonts_) {
            xml += "<ofd:Font ID=\"" + std::to_string(f.id) + "\" FontName=\"" + xml_safe(f.name) +
                   "\" FamilyName=\"" + xml_safe(f.family) + "\" Charset=\"unicode\" Serif=\"" +
                   (f.serif ? "true" : "false") + "\" Bold=\"" + (f.bold ? "true" : "false") + "\" Italic=\"" +
                   (f.italic ? "true" : "false") + "\" FixedWidth=\"" + (f.mono ? "true" : "false") + "\"";
            if (f.embedded && !f.filename.empty()) {
                xml += "><ofd:FontFile>" + xml_safe(f.filename) + "</ofd:FontFile></ofd:Font>";
            }
            else {
                xml += "/>";
            }
        }
        xml += "</ofd:Fonts></ofd:Res>";
        emit(EntryKind::FrontPost, "Doc_0/PublicRes.xml", xml, true);
    }

    if (!images_.empty()) {
        std::string xml = std::string(kXmlHead) + "<ofd:Res " + kOfdNs +
                          " BaseLoc=\"Res\"><ofd:MultiMedias>";
        for (const ImageRes& img : images_) {
            xml += "<ofd:MultiMedia ID=\"" + std::to_string(img.id) + "\" Type=\"Image\" Format=\"" +
                   (img.format == "jpg" ? "JPEG" : "PNG") + "\"><ofd:MediaFile>" + xml_safe(img.filename) +
                   "</ofd:MediaFile></ofd:MultiMedia>";
        }
        xml += "</ofd:MultiMedias></ofd:Res>";
        emit(EntryKind::FrontPost, "Doc_0/DocumentRes.xml", xml, true);
    }

    for (FontRes& font : fonts_) {
        if (!font.embedded || font.filename.empty() || !font.source) continue;
        std::vector<uint8_t> program;
        bool subset_ok = false;
        if (subset_fn_ && !font.used_gids.empty()) {
            std::vector<int> gids(font.used_gids.begin(), font.used_gids.end());
            std::string error;
            // 不捕获子集回调的任何异常：bad_alloc 等 OOM 与意外异常必须向上传播，
            // 只有回调正常返回 false（或未产出任何字节）才退回整字体。
            subset_ok = subset_fn_(*font.source, gids, program, error) && !program.empty();
            if (subset_ok && subset_names_ != nullptr) {
                const std::string name =
                    font.source->postscript_name.empty() ? font.source->family : font.source->postscript_name;
                if (!name.empty()) subset_names_->push_back(name);
            }
        }
        font.subset_applied = subset_ok;
        if (!subset_ok) program = font.source->bytes;
        if (!program.empty()) emit(EntryKind::Font, "Doc_0/Res/" + font.filename, program, true);
    }
}

// 流式 BuildSink：所有条目负载先压缩/写入临时 spool（磁盘），只在内存保留小元数据；
// finish 时按旧版 ZIP 条目顺序拷贝到原子输出文件，保证包结构与旧版一致。
class StreamSink : public BuildSink {
public:
    ~StreamSink() override { close_spool(); }

    void set_limits(const detail::Zip32Limits& limits) { limits_ = effective_zip_limits(limits); }

    void attach(platform::AtomicFileWriter* writer)
    {
        reset();
        writer_ = writer;
        FILE* spool = nullptr;
#ifdef _MSC_VER
        if (tmpfile_s(&spool) != 0) spool = nullptr;
#else
        spool = std::tmpfile();
#endif
        if (spool == nullptr) throw WriterIoError("cannot create temporary spool file");
        // M07：spool 一取得就由局部守卫持有；注入点抛 bad_alloc 时关闭 spool 而不泄漏 FILE*。
        struct SpoolGuard {
            FILE* file;
            ~SpoolGuard()
            {
                if (file != nullptr) std::fclose(file);
            }
            FILE* release()
            {
                FILE* f = file;
                file = nullptr;
                return f;
            }
        } guard{spool};
        ::ofdium::testing::fault_point("writer.spool");
        spool_ = guard.release();
        spool_pos_ = 0;
    }

    void add(EntryKind kind, std::string name, const void* data, size_t size, bool compress) override
    {
        if (spool_ == nullptr || writer_ == nullptr) throw WriterIoError("stream spool is not open");
        // 所有窄化/累加边界在写入 spool 前检查，超限直接拒绝，绝不写出截断字段。
        require_zip_limit(entries_.size() < limits_.max_entries, "entry count");
        require_zip_limit(!name.empty() && name.size() <= limits_.max_name_length, "entry name length");
        require_zip_limit(size <= limits_.max_entry_size, "entry uncompressed size");
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        if (size > std::numeric_limits<uint64_t>::max() - spool_pos_) {
            throw WriterLimitError("ZIP32 limit exceeded: spool offset");
        }
        if (size > 0) {
            // spool 实际写入前注入点：异常由 StreamWriter::add_page/finish 清理 spool 与输出临时文件。
            ::ofdium::testing::fault_point("writer.write");
        }
        // 峰值优化：不再为整条负载分配临时压缩缓冲；压缩直接写 spool，无收益时回到条目起点改写 stored。
        uint16_t method = 0;
        uint32_t payload_size = static_cast<uint32_t>(size);  // 已验证 <= 0xFFFFFFFE
        if (compress && size > 64) {
            uint32_t compressed_size = 0;
            if (deflate_spool_if_smaller(bytes, size, compressed_size)) {
                method = 8;
                payload_size = compressed_size;
            }
        }
        if (method == 0 && size > 0) {
            if (std::fwrite(bytes, 1, size, spool_) != size) {
                throw WriterIoError("write temporary spool file failed");
            }
        }
        require_zip_limit(payload_size <= limits_.max_entry_size, "entry compressed size");
        EntryMeta meta;
        meta.kind = kind;
        meta.name = std::move(name);
        meta.method = method;
        meta.crc = crc32_bytes(bytes, size);
        meta.uncompressed_size = static_cast<uint32_t>(size);
        meta.payload_size = payload_size;
        meta.spool_offset = spool_pos_;
        // 归档总字节数预检查：EOCD + 每条本地记录(30+name+payload) + 中央目录记录(46+name)。
        // 该总和与条目最终排序无关，可在 add 阶段立即拒绝超限，避免继续写 spool。
        uint64_t projected = planned_archive_bytes_;
        require_zip_add(projected, 30ull + meta.name.size() + meta.payload_size, limits_.max_archive_size,
                        "archive size");
        require_zip_add(projected, 46ull + meta.name.size(), limits_.max_archive_size, "archive size");
        planned_archive_bytes_ = projected;
        spool_pos_ += payload_size;
        entries_.push_back(std::move(meta));
    }

    // 返回 false 仅表示实际 I/O 写入/读取失败（error 已填写）；
    // ZIP32 上限超限抛 WriterLimitError，由 StreamWriter::finish 映射为 UNSUPPORTED_FEATURE。
    bool finalize(uint64_t& byte_size, std::string& error)
    {
        if (spool_ == nullptr || writer_ == nullptr) {
            throw std::runtime_error("stream sink is not initialized");
        }
        require_zip_limit(entries_.size() <= limits_.max_entries, "entry count");
        std::vector<const EntryMeta*> ordered;
        ordered.reserve(entries_.size());
        for (EntryKind kind : kEntryKindOrder) {
            for (const EntryMeta& e : entries_) {
                if (e.kind == kind) ordered.push_back(&e);
            }
        }
        require_zip_limit(ordered.size() == entries_.size(), "entry order");

        // 先完整校验计划；不复制名称/元数据。偏移在写出时顺序累加，与内存路径一致。
        uint64_t local_bytes = 0;
        uint64_t cd_bytes = 0;
        for (const EntryMeta* e : ordered) {
            require_zip_limit(!e->name.empty() && e->name.size() <= limits_.max_name_length, "entry name length");
            require_zip_limit(e->payload_size <= limits_.max_entry_size, "entry compressed size");
            require_zip_limit(local_bytes <= limits_.max_offset, "entry local header offset");
            const uint64_t local_record = 30ull + e->name.size() + e->payload_size;
            require_zip_add(local_bytes, local_record, limits_.max_archive_size, "archive size");
            const uint64_t cd_record = 46ull + e->name.size();
            require_zip_add(cd_bytes, cd_record, limits_.max_offset, "central directory size");
        }
        require_zip_limit(local_bytes <= limits_.max_offset, "central directory offset");
        uint64_t total = local_bytes;
        require_zip_add(total, cd_bytes, limits_.max_archive_size, "archive size");
        require_zip_add(total, 22ull, limits_.max_archive_size, "archive size");
        require_zip_limit(cd_bytes <= 0xFFFFFFFEull && local_bytes <= 0xFFFFFFFEull, "central directory field");
        require_zip_limit(total == planned_archive_bytes_, "archive size");

        const uint16_t dos_date = 0x0021;
        const uint16_t flags = 0x0800;
        uint64_t out_size = 0;
        std::vector<uint8_t> header;
        header.reserve(30);
        std::vector<uint8_t> copy_buf;
        for (const EntryMeta* e : ordered) {
            const uint32_t local_offset = static_cast<uint32_t>(out_size);
            require_zip_limit(local_offset <= limits_.max_offset, "entry local header offset");
            header.clear();
            put32(header, 0x04034b50U);
            put16(header, 20);
            put16(header, flags);
            put16(header, e->method);
            put16(header, 0);
            put16(header, dos_date);
            put32(header, e->crc);
            put32(header, e->payload_size);
            put32(header, e->uncompressed_size);
            put16(header, static_cast<uint16_t>(e->name.size()));
            put16(header, 0);
            if (!writer_->write(header.data(), header.size(), error)) return false;
            if (!writer_->write(e->name.data(), e->name.size(), error)) return false;
            out_size += header.size() + e->name.size();
            if (e->payload_size > 0) {
                if (copy_buf.empty()) copy_buf.resize(256 * 1024);
                if (!copy_spool(e->spool_offset, e->payload_size, *writer_, out_size, error, copy_buf.data(),
                                copy_buf.size())) {
                    return false;
                }
            }
            require_zip_limit(out_size <= limits_.max_archive_size, "archive size");
        }
        const uint32_t cd_offset = static_cast<uint32_t>(local_bytes);
        require_zip_limit(out_size == local_bytes, "archive plan mismatch");

        // 中央目录按 64 KiB 小批写出：不再构造整份中央目录缓冲，也不复制条目名称。
        std::vector<uint8_t> cd_batch;
        cd_batch.reserve(64 * 1024);
        uint64_t cd_written = 0;
        auto flush_cd = [&]() -> bool {
            if (cd_batch.empty()) return true;
            if (!writer_->write(cd_batch.data(), cd_batch.size(), error)) return false;
            out_size += cd_batch.size();
            cd_batch.clear();
            return true;
        };
        uint64_t local_cursor = 0;
        for (const EntryMeta* e : ordered) {
            const uint32_t entry_offset = static_cast<uint32_t>(local_cursor);
            put32(cd_batch, 0x02014b50U);
            put16(cd_batch, 20);
            put16(cd_batch, 20);
            put16(cd_batch, flags);
            put16(cd_batch, e->method);
            put16(cd_batch, 0);
            put16(cd_batch, dos_date);
            put32(cd_batch, e->crc);
            put32(cd_batch, e->payload_size);
            put32(cd_batch, e->uncompressed_size);
            put16(cd_batch, static_cast<uint16_t>(e->name.size()));
            put16(cd_batch, 0);
            put16(cd_batch, 0);
            put16(cd_batch, 0);
            put16(cd_batch, 0);
            put32(cd_batch, 0);
            put32(cd_batch, entry_offset);
            cd_batch.insert(cd_batch.end(), e->name.begin(), e->name.end());
            cd_written += 46ull + e->name.size();
            local_cursor += 30ull + e->name.size() + e->payload_size;
            if (cd_batch.size() >= 64 * 1024) {
                if (!flush_cd()) return false;
            }
        }
        require_zip_limit(cd_written == cd_bytes, "central directory size");
        // EOCD 固定 22 字节（无注释），随最后一批中央目录写出。
        put32(cd_batch, 0x06054b50U);
        put16(cd_batch, 0);
        put16(cd_batch, 0);
        put16(cd_batch, static_cast<uint16_t>(ordered.size()));
        put16(cd_batch, static_cast<uint16_t>(ordered.size()));
        put32(cd_batch, static_cast<uint32_t>(cd_bytes));
        put32(cd_batch, cd_offset);
        put16(cd_batch, 0);
        if (!flush_cd()) return false;
        require_zip_limit(out_size == total, "archive plan mismatch");
        byte_size = out_size;
        return true;
    }

    void close_spool() noexcept
    {
        if (spool_ != nullptr) {
            std::fclose(spool_);
            spool_ = nullptr;
        }
    }

    // 释放本轮 spool/条目元数据/压缩缓冲；不改变 last_error_code（由 StreamWriter 持有）。
    void reset() noexcept
    {
        close_spool();
        std::vector<EntryMeta>().swap(entries_);
        std::vector<uint8_t>().swap(deflate_buf_);
        spool_pos_ = 0;
        planned_archive_bytes_ = 22;  // EOCD 固定 22 字节（无注释）
        writer_ = nullptr;
    }

private:
    // 精简条目元数据：不保存负载指针/重复的压缩大小，只保留写出与中央目录所需字段。
    struct EntryMeta {
        EntryKind kind = EntryKind::FrontPre;
        std::string name;
        uint64_t spool_offset = 0;
        uint32_t crc = 0;
        uint32_t payload_size = 0;
        uint32_t uncompressed_size = 0;
        uint16_t method = 0;
    };

    // 流式 raw DEFLATE：直接写入 spool 尾部，只有严格小于输入时才保留；无收益则回到条目起点，
    // 由调用方写入 stored 覆盖已写块。固定 64 KiB 输出缓冲，峰值内存与单条负载大小无关。
    bool deflate_spool_if_smaller(const uint8_t* data, size_t size, uint32_t& out_size)
    {
        if (size > static_cast<size_t>(std::numeric_limits<uInt>::max())) {
            throw WriterLimitError("ZIP32 limit exceeded: deflate input size");
        }
        const uint64_t start = spool_pos_;
        if (start > static_cast<uint64_t>(std::numeric_limits<__int64>::max())) {
            throw WriterLimitError("ZIP32 limit exceeded: spool offset");
        }
        z_stream zs{};
        const int init_rc =
            deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
        if (init_rc == Z_MEM_ERROR) throw std::bad_alloc{};
        if (init_rc != Z_OK) throw std::runtime_error("zlib deflateInit2 failed");
        struct DeflateGuard {
            z_stream* stream;
            ~DeflateGuard() { deflateEnd(stream); }
        } guard{&zs};
        if (deflate_buf_.empty()) deflate_buf_.resize(64 * 1024);
        ::ofdium::testing::fault_point("writer.deflate");
        zs.next_in = const_cast<Bytef*>(data);
        zs.avail_in = static_cast<uInt>(size);
        uint64_t produced_total = 0;
        for (;;) {
            zs.next_out = deflate_buf_.data();
            zs.avail_out = static_cast<uInt>(deflate_buf_.size());
            const int rc = deflate(&zs, Z_FINISH);
            if (rc == Z_MEM_ERROR) throw std::bad_alloc{};
            const size_t produced = deflate_buf_.size() - zs.avail_out;
            if (produced > 0) {
                if (produced_total + produced >= size) {
                    // 压缩结果不会更小：丢弃已写压缩块，让调用方从条目起点写 stored。
                    if (_fseeki64(spool_, static_cast<__int64>(start), SEEK_SET) != 0) {
                        throw WriterIoError("seek temporary spool file failed");
                    }
                    return false;
                }
                if (std::fwrite(deflate_buf_.data(), 1, produced, spool_) != produced) {
                    throw WriterIoError("write temporary spool file failed");
                }
                produced_total += produced;
            }
            if (rc == Z_STREAM_END) {
                if (produced_total == 0) {
                    if (_fseeki64(spool_, static_cast<__int64>(start), SEEK_SET) != 0) {
                        throw WriterIoError("seek temporary spool file failed");
                    }
                    return false;
                }
                out_size = static_cast<uint32_t>(produced_total);
                return true;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) throw std::runtime_error("zlib deflate failed");
            if (produced == 0 && rc == Z_BUF_ERROR) throw std::runtime_error("zlib deflate failed");
        }
    }

    bool copy_spool(uint64_t offset, uint32_t size, platform::AtomicFileWriter& writer, uint64_t& out_size,
                    std::string& error, uint8_t* buf, size_t buf_size)
    {
        if (offset > static_cast<uint64_t>(std::numeric_limits<__int64>::max())) {
            throw WriterLimitError("ZIP32 limit exceeded: spool offset");
        }
        if (_fseeki64(spool_, static_cast<__int64>(offset), SEEK_SET) != 0) {
            error = "seek temporary spool file failed";
            return false;
        }
        size_t remaining = size;
        while (remaining > 0) {
            const size_t chunk = std::min(remaining, buf_size);
            if (std::fread(buf, 1, chunk, spool_) != chunk) {
                error = "read temporary spool file failed";
                return false;
            }
            if (!writer.write(buf, chunk, error)) return false;
            if (out_size > std::numeric_limits<uint64_t>::max() - chunk) {
                throw WriterLimitError("ZIP32 limit exceeded: archive size");
            }
            out_size += chunk;
            remaining -= chunk;
        }
        return true;
    }

    platform::AtomicFileWriter* writer_ = nullptr;
    FILE* spool_ = nullptr;
    uint64_t spool_pos_ = 0;
    uint64_t planned_archive_bytes_ = 22;  // 已登记条目的最终归档字节数含 EOCD
    detail::Zip32Limits limits_ = detail::default_zip32_limits();
    std::vector<EntryMeta> entries_;
    std::vector<uint8_t> deflate_buf_;  // 复用 64 KiB 压缩输出缓冲
};

}  // namespace

namespace {

// 异常 -> ABI 错误码映射；bad_alloc 已在各 catch 前置分支重新抛出，不进入此函数。
ofdium_error_code classify_writer_exception(const std::exception& e) noexcept
{
    if (dynamic_cast<const WriterLimitError*>(&e) != nullptr) return OFDIUM_ERR_UNSUPPORTED_FEATURE;
    if (dynamic_cast<const WriterIoError*>(&e) != nullptr) return OFDIUM_ERR_IO;
    if (dynamic_cast<const std::length_error*>(&e) != nullptr) return OFDIUM_ERR_UNSUPPORTED_FEATURE;
    return OFDIUM_ERR_INTERNAL;
}

void set_write_failure(WriteResult& result, ofdium_error_code code, const char* message)
{
    result.bytes.clear();
    result.ok = false;
    result.error_code = code;
    result.error = message != nullptr ? message : "";
}

ofdium_error_code classify_build_exception(const std::exception& e) noexcept
{
    return classify_writer_exception(e);
}

}  // namespace

WriteResult build_ofd(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                      const model::DocumentExtras& extras)
{
    return detail::build_ofd_with_limits(pages, doc_id_hex, extras, detail::default_zip32_limits());
}

namespace detail {

WriteResult build_ofd_with_limits(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                                  const model::DocumentExtras& extras, const Zip32Limits& limits_in)
{
    WriteResult result;
    try {
        const Zip32Limits limits = effective_zip_limits(limits_in);
        MemorySink sink;
        Builder builder(&sink, {}, nullptr);
        for (const PageIR& page : pages) builder.add_page(page);
        builder.finish(doc_id_hex, extras);
        result.bytes = build_zip(sink.take_ordered(), limits);
        result.ok = true;
        result.error_code = OFDIUM_OK;
        result.error.clear();
    }
    catch (const std::bad_alloc&) {
        result.bytes.clear();
        result.ok = false;
        result.error_code = OFDIUM_ERR_OUT_OF_MEMORY;
        result.error = "out of memory";
    }
    catch (const std::exception& e) {
        set_write_failure(result, classify_build_exception(e), e.what());
    }
    return result;
}

WriteResult build_zip_for_testing(const std::vector<ZipInputEntry>& entries, const Zip32Limits& limits_in)
{
    WriteResult result;
    try {
        const Zip32Limits limits = effective_zip_limits(limits_in);
        require_zip_limit(entries.size() <= limits.max_entries, "entry count");
        std::vector<ZipEntry> zip_entries;
        zip_entries.reserve(entries.size());
        for (const ZipInputEntry& in : entries) {
            require_zip_limit(!in.name.empty() && in.name.size() <= limits.max_name_length, "entry name length");
            require_zip_limit(in.data.size() <= limits.max_entry_size, "entry uncompressed size");
            ZipEntry e;
            e.name = in.name;
            e.data = in.data;
            e.compress = in.compress;
            zip_entries.push_back(std::move(e));
        }
        result.bytes = build_zip(zip_entries, limits);
        result.ok = true;
        result.error_code = OFDIUM_OK;
        result.error.clear();
    }
    catch (const std::bad_alloc&) {
        result.bytes.clear();
        result.ok = false;
        result.error_code = OFDIUM_ERR_OUT_OF_MEMORY;
        result.error = "out of memory";
    }
    catch (const std::exception& e) {
        set_write_failure(result, classify_build_exception(e), e.what());
    }
    return result;
}

}  // namespace detail

bool preflight_page(const model::PageIR& page, std::string& error)
{
    try {
        validate_page_for_write(page);
        return true;
    }
    catch (const std::bad_alloc&) {
        // OOM 不得被吞成“页面写出失败”并误走回退；由管线/ABI 映射为 OUT_OF_MEMORY。
        throw;
    }
    catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

struct StreamWriter::Impl {
    StreamSink sink;
    platform::AtomicFileWriter file;
    Builder* builder = nullptr;
    std::unique_ptr<Builder> owned_builder;
    std::vector<std::string> subset_names;
    std::string doc_id;
    model::DocumentExtras extras;
    ofdium_error_code last_error_code = OFDIUM_OK;
    bool active = false;
};

StreamWriter::StreamWriter() : impl_(std::make_unique<Impl>()) {}

StreamWriter::~StreamWriter()
{
    abort();
}

bool StreamWriter::begin(const std::wstring& output_path, const std::string& doc_id_hex,
                         const model::DocumentExtras& extras, FontSubsetFn subset_fn, std::string& error)
{
    return detail::StreamWriterAccess::begin_with_limits(*this, output_path, doc_id_hex, extras, std::move(subset_fn),
                                                         detail::default_zip32_limits(), error);
}

bool StreamWriter::add_page(const model::PageIR& page, std::string& error)
{
    if (!impl_->active || impl_->builder == nullptr) {
        // 已有失败分类必须保留到下次 begin；仅在无失败记录的非法调用时记录 INTERNAL。
        if (impl_->last_error_code == OFDIUM_OK) impl_->last_error_code = OFDIUM_ERR_INTERNAL;
        error = "stream writer is not active";
        return false;
    }
    try {
        impl_->builder->add_page(page);
        impl_->last_error_code = OFDIUM_OK;
        return true;
    }
    catch (const std::bad_alloc&) {
        abort();
        throw;
    }
    catch (const std::exception& e) {
        const ofdium_error_code code = classify_writer_exception(e);
        const char* what = e.what();
        abort();
        impl_->last_error_code = code;
        error = what;
        return false;
    }
}

bool StreamWriter::finish(std::vector<std::string>& subset_font_names, uint64_t& byte_size, std::string& error)
{
    if (!impl_->active || impl_->builder == nullptr) {
        if (impl_->last_error_code == OFDIUM_OK) impl_->last_error_code = OFDIUM_ERR_INTERNAL;
        error = "stream writer is not active";
        return false;
    }
    byte_size = 0;
    try {
        impl_->builder->finish(impl_->doc_id, impl_->extras);
        if (!impl_->sink.finalize(byte_size, error)) {
            abort();
            impl_->last_error_code = OFDIUM_ERR_IO;
            return false;
        }
    }
    catch (const std::bad_alloc&) {
        abort();
        throw;
    }
    catch (const std::exception& e) {
        const ofdium_error_code code = classify_writer_exception(e);
        const char* what = e.what();
        abort();
        impl_->last_error_code = code;
        error = what;
        return false;
    }
    try {
        if (!impl_->file.commit(error)) {
            abort();
            impl_->last_error_code = OFDIUM_ERR_IO;
            return false;
        }
    }
    catch (...) {
        abort();
        throw;
    }
    // 以下步骤均不分配、不抛：提交成功后不得因任何异常把成功反转成失败。
    impl_->active = false;
    impl_->last_error_code = OFDIUM_OK;
    // swap 不分配、不抛：避免提交成功后因复制字体名列表 OOM 而误报失败。
    subset_font_names.swap(impl_->subset_names);
    // 提交成功后条目元数据与 spool 已无用；释放后仍保留 owned_builder 供 font_was_subset 查询。
    impl_->sink.reset();
    return true;
}

ofdium_error_code StreamWriter::last_error_code() const noexcept
{
    if (!impl_) return OFDIUM_ERR_INTERNAL;
    return impl_->last_error_code;
}

bool StreamWriter::font_was_subset(const model::EmbeddedFont& font) const noexcept
{
    if (!impl_ || impl_->builder == nullptr) return false;
    return impl_->builder->font_was_subset(font);
}

void StreamWriter::abort() noexcept
{
    if (impl_ == nullptr) return;
    impl_->sink.reset();
    if (impl_->file.is_open()) impl_->file.abort();
    impl_->active = false;
    impl_->builder = nullptr;
    impl_->owned_builder.reset();
    std::vector<std::string>().swap(impl_->subset_names);
    impl_->doc_id.clear();
    // 注意：不清空 last_error_code，失败分类须在 abort/析构后仍可读取。
}

namespace detail {

bool StreamWriterAccess::begin_with_limits(StreamWriter& writer, const std::wstring& output_path,
                                           const std::string& doc_id_hex, const model::DocumentExtras& extras,
                                           FontSubsetFn subset_fn, const Zip32Limits& limits, std::string& error)
{
    StreamWriter::Impl& impl = *writer.impl_;
    writer.abort();
    impl.subset_names.clear();
    impl.doc_id.clear();
    impl.extras = model::DocumentExtras{};
    impl.last_error_code = OFDIUM_OK;
    if (!impl.file.open(output_path, error)) {
        impl.last_error_code = OFDIUM_ERR_IO;
        return false;
    }
    try {
        impl.sink.set_limits(limits);
        impl.sink.attach(&impl.file);
        impl.owned_builder = std::make_unique<Builder>(&impl.sink, std::move(subset_fn), &impl.subset_names);
        impl.builder = impl.owned_builder.get();
        impl.doc_id = doc_id_hex;
        impl.extras = extras;
        impl.active = true;
        impl.last_error_code = OFDIUM_OK;
        return true;
    }
    catch (const std::bad_alloc&) {
        // 清理 spool 与输出临时文件后向上传播，由 ABI 映射为 OUT_OF_MEMORY。
        writer.abort();
        throw;
    }
    catch (const std::exception& e) {
        const ofdium_error_code code = classify_writer_exception(e);
        const char* what = e.what();
        writer.abort();
        impl.last_error_code = code;
        error = what;
        return false;
    }
}

}  // namespace detail

}  // namespace ofdium::ofd
