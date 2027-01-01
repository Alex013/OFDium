#include "ofd_writer.h"

#include "model.h"
#include "p0_fault.h"
#include "platform.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ofdium::ofd {

namespace {

using namespace ofdium::model;

std::string fmt_num(double v, int decimals = 4)
{
    if (!std::isfinite(v)) {
        throw std::runtime_error("non-finite geometry value in OFD output");
    }
    if (std::fabs(v) < 5e-7) v = 0.0;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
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

// 去掉 XML 1.0 不允许的控制字符后转义，用于 PDF 元数据/标题/URI。
std::string xml_safe(const std::string& s)
{
    std::string clean;
    clean.reserve(s.size());
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') continue;
        clean.push_back(ch);
    }
    return xml_escape(clean);
}

std::string normalize_ofd_date(const std::string& raw)
{
    // PDF 日期形如 D:20240101120000+08'00'；OFD xs:date 需要 YYYY-MM-DD。
    size_t pos = 0;
    if (raw.size() >= 2 && (raw[0] == 'D' || raw[0] == 'd') && raw[1] == ':') pos = 2;
    if (raw.size() >= pos + 10 && raw[pos + 4] == '-' && raw[pos + 7] == '-') {
        const std::string candidate = raw.substr(pos, 10);
        for (size_t i = 0; i < 10; ++i) {
            if (i == 4 || i == 7) continue;
            if (candidate[i] < '0' || candidate[i] > '9') return {};
        }
        return candidate;
    }
    if (raw.size() >= pos + 8) {
        for (size_t i = 0; i < 8; ++i) {
            if (raw[pos + i] < '0' || raw[pos + i] > '9') return {};
        }
        return raw.substr(pos, 4) + "-" + raw.substr(pos + 4, 2) + "-" + raw.substr(pos + 6, 2);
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
    for (const Glyph& g : item.glyphs) {
        const int cp = g.ucs;
        if (cp <= 0 || cp == 0xFFFD || cp > 0x10FFFF) {
            out += '?';
            continue;
        }
        if (cp == '&') out += "&amp;";
        else if (cp == '<') out += "&lt;";
        else if (cp == '>') out += "&gt;";
        else if (cp < 0x20 && cp != '\t' && cp != '\n' && cp != '\r') {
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

std::string rgb_value(const Rgb& c)
{
    return std::to_string(static_cast<int>(c.r)) + " " + std::to_string(static_cast<int>(c.g)) + " " +
           std::to_string(static_cast<int>(c.b));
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
    std::string out;
    for (const DrawGlyph& d : draws) {
        if (d.gid < 0) return {};  // 不可靠 GID 时不写变换，交由字体 cmap 回退
    }
    size_t i = 0;
    while (i < draws.size()) {
        if (draws[i].char_count != 1) {
            // 多字符 -> 单字形（连字）。
            out += "<ofd:CGTransform CodePosition=\"" + std::to_string(draws[i].char_index) +
                   "\" CodeCount=\"" + std::to_string(draws[i].char_count) + "\" GlyphCount=\"1\"><ofd:Glyphs>" +
                   std::to_string(draws[i].gid) + "</ofd:Glyphs></ofd:CGTransform>";
            ++i;
            continue;
        }
        // 合并连续的一对一映射，减少 XML 体积并兼容只按整段映射解析的阅读器。
        const int start = draws[i].char_index;
        std::string gids;
        int codes = 0;
        int glyphs = 0;
        int expect = start;
        while (i < draws.size() && draws[i].char_count == 1 && draws[i].char_index == expect) {
            if (glyphs > 0) gids += ' ';
            gids += std::to_string(draws[i].gid);
            codes++;
            glyphs++;
            expect++;
            ++i;
        }
        out += "<ofd:CGTransform CodePosition=\"" + std::to_string(start) + "\" CodeCount=\"" +
               std::to_string(codes) + "\" GlyphCount=\"" + std::to_string(glyphs) + "\"><ofd:Glyphs>" + gids +
               "</ofd:Glyphs></ofd:CGTransform>";
    }
    return out;
}

std::string alpha_value(double alpha)
{
    long n = std::lround(alpha * 255.0);
    if (n < 0) n = 0;
    if (n > 255) n = 255;
    return std::to_string(n);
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

std::string box_string(const BoxMm& b)
{
    return fmt_num(b.x) + " " + fmt_num(b.y) + " " + fmt_num(b.w) + " " + fmt_num(b.h);
}

std::string abbreviated_commands(const std::vector<PathCmd>& cmds, double origin_x_mm, double origin_y_mm)
{
    std::string out;
    for (const PathCmd& c : cmds) {
        if (!out.empty()) out += ' ';
        out += c.op;
        for (int i = 0; i < c.n; ++i) {
            out += ' ';
            out += fmt_num(c.p[i] - ((i % 2) == 1 ? origin_y_mm : origin_x_mm));
        }
    }
    return out;
}

std::string stroke_style_attrs(const StrokeStyle& style)
{
    std::string attrs;
    attrs += " LineWidth=\"" + fmt_num(style.line_width) + "\"";
    attrs += " Cap=\"" + std::string(cap_string(style.cap)) + "\"";
    attrs += " Join=\"" + std::string(join_string(style.join)) + "\"";
    attrs += " MiterLimit=\"" + fmt_num(style.miter) + "\"";
    if (!style.dashes.empty()) {
        std::string dashes;
        for (size_t i = 0; i < style.dashes.size(); ++i) {
            if (i > 0) dashes += ' ';
            dashes += fmt_num(style.dashes[i]);
        }
        attrs += " DashPattern=\"" + dashes + "\"";
        attrs += " DashOffset=\"" + fmt_num(style.dash_phase) + "\"";
    }
    return attrs;
}

std::string clips_xml(const PageIR& page, int clip_set, const BoxMm& obj_box)
{
    if (clip_set < 0 || static_cast<size_t>(clip_set) >= page.clip_sets.size()) {
        return {};
    }
    const std::vector<ClipPath>& clips = page.clip_sets[static_cast<size_t>(clip_set)];
    if (clips.empty()) {
        return {};
    }
    std::string out;
    for (const ClipPath& cp : clips) {
        if (cp.cmds.empty()) continue;
        const double cx0 = cp.bbox[0];
        const double cy0 = cp.bbox[1];
        const double cx1 = cp.bbox[2];
        const double cy1 = cp.bbox[3];
        if (!(cx1 > cx0) || !(cy1 > cy0)) continue;
        if (out.empty()) out = "<ofd:Clips TransFlag=\"false\">";
        const double pbx = cx0 - obj_box.x;
        const double pby = cy0 - obj_box.y;
        const std::string ad = abbreviated_commands(cp.cmds, cx0, cy0);
        // OFDRW 对 Area/Path 的 Boundary 偏移处理有偏差；改用规范允许的 Area@CTM 做平移，
        // Path 自身 Boundary 归零，zc310 与 OFDRW 均可正确渲染。
        out += "<ofd:Clip><ofd:Area CTM=\"1 0 0 1 " + fmt_num(pbx) + " " + fmt_num(pby) +
               "\"><ofd:Path Boundary=\"0 0 " + fmt_num(cx1 - cx0) + " " + fmt_num(cy1 - cy0) +
               "\" Stroke=\"false\" Fill=\"true\" Rule=\"" + (cp.even_odd ? "Even-Odd" : "NonZero") +
               "\"><ofd:AbbreviatedData>" + ad + "</ofd:AbbreviatedData></ofd:Path></ofd:Area></ofd:Clip>";
    }
    if (!out.empty()) out += "</ofd:Clips>";
    return out;
}

// ---------- zlib raw DEFLATE 与 ZIP ----------

std::vector<uint8_t> raw_deflate(const uint8_t* data, size_t size)
{
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("zlib deflateInit2 failed");
    }
    // M06：初始化成功后立即由 RAII 守卫接管 z_stream。后续输出缓冲分配、
    // 压缩失败或注入的 bad_alloc 都会调用 deflateEnd，避免 zlib 内部状态泄漏。
    struct DeflateGuard {
        z_stream* stream;
        ~DeflateGuard() { deflateEnd(stream); }
    } guard{&zs};
    ::ofdium::testing::fault_point("writer.deflate");
    std::vector<uint8_t> out;
    out.resize(deflateBound(&zs, static_cast<uLong>(size)) + 16);
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(size);
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    const int rc = deflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        throw std::runtime_error("zlib deflate failed");
    }
    out.resize(zs.total_out);
    return out;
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

std::vector<uint8_t> build_zip(const std::vector<ZipEntry>& entries)
{
    std::vector<uint8_t> out;
    struct Central {
        std::string name;
        uint16_t method = 0;
        uint32_t crc = 0;
        uint32_t csize = 0;
        uint32_t uncompressed_size = 0;
        uint32_t offset = 0;
    };
    std::vector<Central> centrals;
    const uint16_t dos_date = 0x0021;  // 1980-01-01
    const uint16_t flags = 0x0800;     // UTF-8 文件名

    for (const ZipEntry& e : entries) {
        Central c;
        c.name = e.name;
        std::vector<uint8_t> compressed;
        const uint8_t* payload = e.data.data();
        size_t payload_size = e.data.size();
        c.uncompressed_size = static_cast<uint32_t>(e.data.size());
        c.crc = crc32_bytes(e.data.data(), e.data.size());
        if (e.compress && e.data.size() > 64) {
            compressed = raw_deflate(e.data.data(), e.data.size());
            if (compressed.size() < e.data.size()) {
                c.method = 8;
                payload = compressed.data();
                payload_size = compressed.size();
            }
        }
        c.csize = static_cast<uint32_t>(payload_size);
        c.offset = static_cast<uint32_t>(out.size());
        put32(out, 0x04034b50U);
        put16(out, 20);
        put16(out, flags);
        put16(out, c.method);
        put16(out, 0);
        put16(out, dos_date);
        put32(out, c.crc);
        put32(out, c.csize);
        put32(out, c.uncompressed_size);
        put16(out, static_cast<uint16_t>(e.name.size()));
        put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), payload, payload + payload_size);
        centrals.push_back(std::move(c));
    }

    const uint32_t cd_offset = static_cast<uint32_t>(out.size());
    for (const Central& c : centrals) {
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
    const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;
    put32(out, 0x06054b50U);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<uint16_t>(centrals.size()));
    put16(out, static_cast<uint16_t>(centrals.size()));
    put32(out, cd_size);
    put32(out, cd_offset);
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
};

struct ImageRes {
    int id = 0;
    std::string format;
    std::string filename;
};

enum class EntryKind { FrontPre, AnnotationFile, FrontPost, Page, Image, Font };

// Builder 的出口：内存构建（build_ofd/测试）直接收集 ZipEntry；流式构建写到临时 spool。
class BuildSink {
public:
    virtual ~BuildSink() = default;
    virtual void add(EntryKind kind, std::string name, const void* data, size_t size, bool compress) = 0;
};

class MemorySink : public BuildSink {
public:
    void add(EntryKind, std::string name, const void* data, size_t size, bool compress) override
    {
        ZipEntry e;
        e.name = std::move(name);
        const uint8_t* p = static_cast<const uint8_t*>(data);
        e.data.assign(p, p + size);
        e.compress = compress;
        entries.push_back(std::move(e));
    }
    std::vector<ZipEntry> entries;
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

private:
    int alloc_id() { return next_id_++; }
    int intern_font(const TextOp& text);
    int intern_image(const ImageOp& image);
    void note_font_gids(int font_id, const TextOp& text);
    void emit(EntryKind kind, const std::string& name, const std::string& data, bool compress);
    void emit(EntryKind kind, const std::string& name, const std::vector<uint8_t>& data, bool compress);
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
    std::vector<std::vector<LinkAnnot>> page_links_;
    std::vector<int> annotation_page_indices_;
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
    for (size_t i = 0; i < annotation_page_indices_.size(); ++i) {
        const int page_index = annotation_page_indices_[i];
        xml += "<ofd:Page PageID=\"" + std::to_string(page_ids_[static_cast<size_t>(page_index)]) +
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
    out += "<ofd:Creator>OFDium</ofd:Creator><ofd:CreatorVersion>0.1.0</ofd:CreatorVersion></ofd:DocInfo>";
    return out;
}

void Builder::emit(EntryKind kind, const std::string& name, const std::string& data, bool compress)
{
    if (sink_ != nullptr) sink_->add(kind, name, data.data(), data.size(), compress);
}

void Builder::emit(EntryKind kind, const std::string& name, const std::vector<uint8_t>& data, bool compress)
{
    if (sink_ != nullptr) sink_->add(kind, name, data.data(), data.size(), compress);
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
    ir.filename = "image_" + std::to_string(image_counter_++) + (ir.format == "jpg" ? ".jpg" : ".png");
    // 图片资源首次出现即流式写出（不保留字节），DocumentRes 只记录资源元数据。
    emit(EntryKind::Image, "Doc_0/Res/" + ir.filename, image.bytes, false);
    images_.push_back(std::move(ir));
    image_index_[key] = images_.back().id;
    return images_.back().id;
}

std::string Builder::page_xml(const PageIR& page)
{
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
            std::string obj = "<ofd:PathObject ID=\"" + std::to_string(id) + "\" Boundary=\"" + box_string(box) +
                              "\" Stroke=\"" + (p.stroke ? "true" : "false") + "\" Fill=\"" +
                              (p.fill ? "true" : "false") + "\"";
            if (p.fill) {
                obj += " Rule=\"" + std::string(p.even_odd ? "Even-Odd" : "NonZero") + "\"";
            }
            if (p.stroke) {
                obj += stroke_style_attrs(p.stroke_style);
            }
            obj += " Alpha=\"" + alpha_value(p.alpha) + "\">";
            obj += clips_xml(page, p.clip_set, box);
            if (p.stroke) obj += "<ofd:StrokeColor Value=\"" + rgb_value(p.color) + "\"/>";
            if (p.fill) obj += "<ofd:FillColor Value=\"" + rgb_value(p.color) + "\"/>";
            obj += "<ofd:AbbreviatedData>" + abbreviated_commands(p.cmds, box.x, box.y) +
                   "</ofd:AbbreviatedData></ofd:PathObject>";
            objects += obj;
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
            // 镜像/反射文字：字形垂直方向（局部 y 轴）与正常相反，用 CTM 表达反射。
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
                ctm_attr = " CTM=\"" + fmt_num(ux) + " " + fmt_num(uy) + " " + fmt_num(ycol_x) + " " +
                           fmt_num(ycol_y) + " " + fmt_num(tx) + " " + fmt_num(ty) + "\"";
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
                    dx += fmt_num(dxi);
                    dy += fmt_num(dyi);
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
                    dx += fmt_num(dxi);
                    dy += fmt_num(dyi);
                    if (std::fabs(dyi) > 0.001) any_dy = true;
                }
            }
            std::string obj = "<ofd:TextObject ID=\"" + std::to_string(id) + "\" Boundary=\"" + box_string(box) +
                              "\"" + ctm_attr + " Font=\"" + std::to_string(font_id) + "\" Size=\"" +
                              fmt_num(t.size) + "\" Stroke=\"" + (t.stroke ? "true" : "false") + "\" Fill=\"" +
                              (t.fill ? "true" : "false") + "\"";
            if (t.vertical) {
                obj += " ReadDirection=\"90\"";
            }
            if (t.stroke) {
                obj += stroke_style_attrs(t.stroke_style);
            }
            obj += " Alpha=\"" + alpha_value(t.alpha) + "\">";
            obj += clips_xml(page, t.clip_set, box);
            if (t.fill) obj += "<ofd:FillColor Value=\"" + rgb_value(t.color) + "\"/>";
            if (t.stroke) obj += "<ofd:StrokeColor Value=\"" + rgb_value(t.color) + "\"/>";
            // 只有内嵌/替换字体才写 CGTransform（GID 来自字体程序本身，系统引用不保证一致）。
            if (t.embedded != nullptr) obj += cg_transform_xml(draws, t.force_cgtransform);
            obj += "<ofd:TextCode X=\"" + fmt_num(first_x) + "\" Y=\"" + fmt_num(first_y) + "\"";
            if (draws.size() > 1) {
                if (!t.vertical) obj += " DeltaX=\"" + dx + "\"";
                if (any_dy) obj += " DeltaY=\"" + dy + "\"";
            }
            obj += ">" + make_text_code(t) + "</ofd:TextCode></ofd:TextObject>";
            objects += obj;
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
                // 未显式提供 matrix 的简单图片（例如整页 raster）：等价于轴对齐放置。
                a = w;
                d = h;
                e = x0;
                f = y0;
            }
            const std::string ctm = fmt_num(a) + " " + fmt_num(b) + " " + fmt_num(c) + " " + fmt_num(d) + " " +
                                    fmt_num(e - x0) + " " + fmt_num(f - y0);
            const BoxMm ibox{x0, y0, w, h};
            const std::string img_clips = clips_xml(page, img.clip_set, ibox);
            std::string obj = "<ofd:ImageObject ID=\"" + std::to_string(id) + "\" Boundary=\"" + fmt_num(x0) +
                              " " + fmt_num(y0) + " " + fmt_num(w) + " " + fmt_num(h) + "\" CTM=\"" + ctm +
                              "\" ResourceID=\"" + std::to_string(img_id) + "\" Alpha=\"" + alpha_value(img.alpha) +
                              "\"";
            if (img_clips.empty()) {
                obj += "/>";
            }
            else {
                obj += ">" + img_clips + "</ofd:ImageObject>";
            }
            objects += obj;
        }
        else if (ref.kind == OpKind::Shading) {
            if (ref.index >= page.shadings.size()) continue;
            const ShadingOp& sh = page.shadings[ref.index];
            const int id = alloc_id();
            const BoxMm page_box{0.0, 0.0, pw, ph};
            std::string shd;
            if (sh.gradient.radial) {
                shd = "<ofd:RadialShd StartPoint=\"" + fmt_num(sh.gradient.start[0]) + " " +
                      fmt_num(sh.gradient.start[1]) + "\" StartRadius=\"" + fmt_num(sh.gradient.start_radius);
                if (sh.gradient.eccentricity > 1e-9) {
                    shd += "\" Eccentricity=\"" + fmt_num(sh.gradient.eccentricity, 6) + "\" Angle=\"" +
                           fmt_num(sh.gradient.angle, 4);
                }
                shd += "\" EndPoint=\"" + fmt_num(sh.gradient.end[0]) + " " + fmt_num(sh.gradient.end[1]) +
                       "\" EndRadius=\"" + fmt_num(sh.gradient.end_radius) + "\" Extend=\"" +
                       std::to_string(sh.gradient.extend) + "\">";
            }
            else {
                shd = "<ofd:AxialShd StartPoint=\"" + fmt_num(sh.gradient.start[0]) + " " +
                      fmt_num(sh.gradient.start[1]) + "\" EndPoint=\"" + fmt_num(sh.gradient.end[0]) + " " +
                      fmt_num(sh.gradient.end[1]) + "\" Extend=\"" + std::to_string(sh.gradient.extend) + "\">";
            }
            for (const ColorStop& stop : sh.gradient.stops) {
                shd += "<ofd:Segment Position=\"" + fmt_num(stop.position) + "\"><ofd:Color Value=\"" +
                       rgb_value(stop.color) + "\"/></ofd:Segment>";
            }
            shd += sh.gradient.radial ? "</ofd:RadialShd>" : "</ofd:AxialShd>";
            std::string obj = "<ofd:PathObject ID=\"" + std::to_string(id) + "\" Boundary=\"0 0 " +
                              fmt_num(pw) + " " + fmt_num(ph) + "\" Stroke=\"false\" Fill=\"true\" Rule=\"NonZero\" Alpha=\"" +
                              alpha_value(sh.alpha) + "\">";
            obj += clips_xml(page, sh.clip_set, page_box);
            obj += "<ofd:FillColor>" + shd + "</ofd:FillColor>";
            obj += "<ofd:AbbreviatedData>M 0 0 L " + fmt_num(pw) + " 0 L " + fmt_num(pw) + " " + fmt_num(ph) +
                   " L 0 " + fmt_num(ph) + " C</ofd:AbbreviatedData></ofd:PathObject>";
            objects += obj;
        }
    }

    return std::string(kXmlHead) + "<ofd:Page " + kOfdNs + "><ofd:Area><ofd:PhysicalBox>0 0 " + fmt_num(pw) +
           " " + fmt_num(ph) + "</ofd:PhysicalBox></ofd:Area><ofd:Content><ofd:Layer ID=\"" +
           std::to_string(layer_id) + "\" Type=\"Body\">" + objects + "</ofd:Layer></ofd:Content></ofd:Page>";
}

void Builder::add_page(const PageIR& page)
{
    const size_t page_index = page_ids_.size();
    std::string xml = page_xml(page);
    emit(EntryKind::Page, "Doc_0/Pages/Page_" + std::to_string(page_index) + "/Content.xml", xml, true);
    page_links_.push_back(page.links);
}

void Builder::finish(const std::string& doc_id_hex, const DocumentExtras& extras)
{
    // 注释在全部页面之后分配 ID，保持与旧版确定性 ID 分配顺序一致。
    for (size_t i = 0; i < page_links_.size(); ++i) {
        if (page_links_[i].empty()) continue;
        std::string axml = page_annot_xml(page_links_[i]);
        if (axml.empty()) continue;
        annotation_page_indices_.push_back(static_cast<int>(i));
        emit(EntryKind::AnnotationFile, "Doc_0/Annotations/Page_" + std::to_string(i) + ".xml", axml, true);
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
    if (!annotation_page_indices_.empty()) document_xml += "<ofd:Annotations>Annotations.xml</ofd:Annotations>";
    document_xml += "</ofd:Document>";
    emit(EntryKind::FrontPre, "Doc_0/Document.xml", document_xml, true);

    if (!annotation_page_indices_.empty()) {
        const std::string axml = annotations_index_xml();
        emit(EntryKind::FrontPre, "Doc_0/Annotations.xml", axml, true);
    }

    if (!fonts_.empty()) {
        std::string xml = std::string(kXmlHead) + "<ofd:Res " + kOfdNs + " BaseLoc=\"Res\"><ofd:Fonts>";
        for (const FontRes& f : fonts_) {
            xml += "<ofd:Font ID=\"" + std::to_string(f.id) + "\" FontName=\"" + xml_escape(f.name) +
                   "\" FamilyName=\"" + xml_escape(f.family) + "\" Charset=\"unicode\" Serif=\"" +
                   (f.serif ? "true" : "false") + "\" Bold=\"" + (f.bold ? "true" : "false") + "\" Italic=\"" +
                   (f.italic ? "true" : "false") + "\" FixedWidth=\"" + (f.mono ? "true" : "false") + "\"";
            if (f.embedded && !f.filename.empty()) {
                xml += "><ofd:FontFile>" + xml_escape(f.filename) + "</ofd:FontFile></ofd:Font>";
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
                   (img.format == "jpg" ? "JPEG" : "PNG") + "\"><ofd:MediaFile>" + xml_escape(img.filename) +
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
            try {
                subset_ok = subset_fn_(*font.source, gids, program, error) && !program.empty();
            }
            catch (...) {
                subset_ok = false;
            }
            if (subset_ok && subset_names_ != nullptr) {
                const std::string name =
                    font.source->postscript_name.empty() ? font.source->family : font.source->postscript_name;
                if (!name.empty()) subset_names_->push_back(name);
            }
        }
        if (!subset_ok) program = font.source->bytes;
        if (!program.empty()) emit(EntryKind::Font, "Doc_0/Res/" + font.filename, program, true);
    }
}

// 流式 BuildSink：所有条目负载先压缩/写入临时 spool（磁盘），只在内存保留小元数据；
// finish 时按旧版 ZIP 条目顺序拷贝到原子输出文件，保证包结构与旧版一致。
class StreamSink : public BuildSink {
public:
    ~StreamSink() override { close_spool(); }

    void attach(platform::AtomicFileWriter* writer)
    {
        writer_ = writer;
        close_spool();
        FILE* spool = nullptr;
#ifdef _MSC_VER
        if (tmpfile_s(&spool) != 0) spool = nullptr;
#else
        spool = std::tmpfile();
#endif
        if (spool == nullptr) throw std::runtime_error("cannot create temporary spool file");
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
        if (spool_ == nullptr || writer_ == nullptr) throw std::runtime_error("stream spool is not open");
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        EntryMeta meta;
        meta.kind = kind;
        meta.name = std::move(name);
        meta.uncompressed_size = static_cast<uint32_t>(size);
        meta.crc = crc32_bytes(bytes, size);
        std::vector<uint8_t> compressed;
        if (compress && size > 64) {
            compressed = raw_deflate(bytes, size);
            if (compressed.size() < size) {
                meta.method = 8;
                meta.payload = compressed.data();
                meta.payload_size = compressed.size();
            }
        }
        if (meta.method == 0) {
            meta.payload = bytes;
            meta.payload_size = size;
        }
        meta.csize = static_cast<uint32_t>(meta.payload_size);
        meta.spool_offset = spool_pos_;
        if (meta.payload_size > 0) {
            // spool 实际写入前注入点：异常由 StreamWriter::add_page/finish 清理 spool 与输出临时文件。
            ::ofdium::testing::fault_point("writer.write");
            if (std::fwrite(meta.payload, 1, meta.payload_size, spool_) != meta.payload_size) {
                throw std::runtime_error("write temporary spool file failed");
            }
            spool_pos_ += meta.payload_size;
        }
        if (meta.payload != bytes && meta.payload != compressed.data()) {
            // 仅防御：payload 必为 bytes 或 compressed.data()。
        }
        entries_.push_back(std::move(meta));
    }

    bool finalize(uint64_t& byte_size, std::string& error)
    {
        if (spool_ == nullptr || writer_ == nullptr) {
            error = "stream sink is not initialized";
            return false;
        }
        std::vector<const EntryMeta*> ordered;
        ordered.reserve(entries_.size());
        static const EntryKind kOrder[] = {EntryKind::FrontPre, EntryKind::AnnotationFile, EntryKind::FrontPost,
                                           EntryKind::Page,     EntryKind::Image,          EntryKind::Font};
        for (EntryKind kind : kOrder) {
            for (const EntryMeta& e : entries_) {
                if (e.kind == kind) ordered.push_back(&e);
            }
        }
        std::vector<uint8_t> header;
        const uint16_t dos_date = 0x0021;
        const uint16_t flags = 0x0800;
        uint64_t out_size = 0;
        std::vector<Central> centrals;
        centrals.reserve(ordered.size());
        for (const EntryMeta* e : ordered) {
            Central c;
            c.name = e->name;
            c.method = e->method;
            c.crc = e->crc;
            c.csize = e->csize;
            c.uncompressed_size = e->uncompressed_size;
            c.offset = static_cast<uint32_t>(out_size);
            header.clear();
            put32(header, 0x04034b50U);
            put16(header, 20);
            put16(header, flags);
            put16(header, e->method);
            put16(header, 0);
            put16(header, dos_date);
            put32(header, e->crc);
            put32(header, e->csize);
            put32(header, e->uncompressed_size);
            put16(header, static_cast<uint16_t>(e->name.size()));
            put16(header, 0);
            header.insert(header.end(), e->name.begin(), e->name.end());
            if (!writer_->write(header.data(), header.size(), error)) return false;
            out_size += header.size();
            if (e->payload_size > 0) {
                if (!copy_spool(e->spool_offset, e->payload_size, *writer_, out_size, error)) return false;
            }
            centrals.push_back(std::move(c));
        }
        const uint32_t cd_offset = static_cast<uint32_t>(out_size);
        std::vector<uint8_t> cd;
        for (const Central& c : centrals) {
            put32(cd, 0x02014b50U);
            put16(cd, 20);
            put16(cd, 20);
            put16(cd, flags);
            put16(cd, c.method);
            put16(cd, 0);
            put16(cd, dos_date);
            put32(cd, c.crc);
            put32(cd, c.csize);
            put32(cd, c.uncompressed_size);
            put16(cd, static_cast<uint16_t>(c.name.size()));
            put16(cd, 0);
            put16(cd, 0);
            put16(cd, 0);
            put16(cd, 0);
            put32(cd, 0);
            put32(cd, c.offset);
            cd.insert(cd.end(), c.name.begin(), c.name.end());
        }
        const uint32_t cd_size = static_cast<uint32_t>(cd.size());
        put32(cd, 0x06054b50U);
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, static_cast<uint16_t>(centrals.size()));
        put16(cd, static_cast<uint16_t>(centrals.size()));
        put32(cd, cd_size);
        put32(cd, cd_offset);
        put16(cd, 0);
        if (!writer_->write(cd.data(), cd.size(), error)) return false;
        out_size += cd.size();
        byte_size = out_size;
        return true;
    }

    void close_spool()
    {
        if (spool_ != nullptr) {
            std::fclose(spool_);
            spool_ = nullptr;
        }
    }

private:
    struct EntryMeta {
        EntryKind kind = EntryKind::FrontPre;
        std::string name;
        uint16_t method = 0;
        uint32_t crc = 0;
        uint32_t csize = 0;
        uint32_t uncompressed_size = 0;
        uint64_t spool_offset = 0;
        size_t payload_size = 0;
        const uint8_t* payload = nullptr;
    };
    struct Central {
        std::string name;
        uint16_t method = 0;
        uint32_t crc = 0;
        uint32_t csize = 0;
        uint32_t uncompressed_size = 0;
        uint32_t offset = 0;
    };

    bool copy_spool(uint64_t offset, size_t size, platform::AtomicFileWriter& writer, uint64_t& out_size,
                    std::string& error)
    {
        if (_fseeki64(spool_, static_cast<__int64>(offset), SEEK_SET) != 0) {
            error = "seek temporary spool file failed";
            return false;
        }
        std::vector<uint8_t> buf(std::min<size_t>(size, 256 * 1024));
        size_t remaining = size;
        while (remaining > 0) {
            const size_t chunk = std::min(remaining, buf.size());
            if (std::fread(buf.data(), 1, chunk, spool_) != chunk) {
                error = "read temporary spool file failed";
                return false;
            }
            if (!writer.write(buf.data(), chunk, error)) return false;
            out_size += chunk;
            remaining -= chunk;
        }
        return true;
    }

    platform::AtomicFileWriter* writer_ = nullptr;
    FILE* spool_ = nullptr;
    uint64_t spool_pos_ = 0;
    std::vector<EntryMeta> entries_;
};

}  // namespace

WriteResult build_ofd(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                      const model::DocumentExtras& extras)
{
    WriteResult result;
    try {
        MemorySink sink;
        Builder builder(&sink, {}, nullptr);
        for (const PageIR& page : pages) builder.add_page(page);
        builder.finish(doc_id_hex, extras);
        result.bytes = build_zip(sink.entries);
        result.ok = true;
    }
    catch (const std::exception& e) {
        result.error = e.what();
    }
    return result;
}

bool preflight_page(const model::PageIR& page, std::string& error)
{
    try {
        Builder builder(nullptr, {}, nullptr);
        builder.check_page(page);
        return true;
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
    abort();
    if (!impl_->file.open(output_path, error)) return false;
    try {
        impl_->sink.attach(&impl_->file);
        impl_->owned_builder = std::make_unique<Builder>(&impl_->sink, std::move(subset_fn), &impl_->subset_names);
        impl_->builder = impl_->owned_builder.get();
        impl_->doc_id = doc_id_hex;
        impl_->extras = extras;
        impl_->active = true;
        return true;
    }
    catch (const std::bad_alloc&) {
        // 清理 spool 与输出临时文件后向上传播，由 ABI 映射为 OUT_OF_MEMORY。
        impl_->sink.close_spool();
        impl_->file.abort();
        impl_->builder = nullptr;
        impl_->owned_builder.reset();
        impl_->active = false;
        throw;
    }
    catch (const std::exception& e) {
        const char* what = e.what();
        impl_->sink.close_spool();
        impl_->file.abort();
        impl_->builder = nullptr;
        impl_->owned_builder.reset();
        impl_->active = false;
        error = what;
        return false;
    }
}

bool StreamWriter::add_page(const model::PageIR& page, std::string& error)
{
    if (!impl_->active || impl_->builder == nullptr) {
        error = "stream writer is not active";
        return false;
    }
    try {
        impl_->builder->add_page(page);
        return true;
    }
    catch (const std::bad_alloc&) {
        abort();
        throw;
    }
    catch (const std::exception& e) {
        const char* what = e.what();
        abort();
        error = what;
        return false;
    }
}

bool StreamWriter::finish(std::vector<std::string>& subset_font_names, uint64_t& byte_size, std::string& error)
{
    if (!impl_->active || impl_->builder == nullptr) {
        error = "stream writer is not active";
        return false;
    }
    try {
        impl_->builder->finish(impl_->doc_id, impl_->extras);
        if (!impl_->sink.finalize(byte_size, error)) {
            abort();
            return false;
        }
    }
    catch (const std::bad_alloc&) {
        abort();
        throw;
    }
    catch (const std::exception& e) {
        const char* what = e.what();
        abort();
        error = what;
        return false;
    }
    try {
        if (!impl_->file.commit(error)) {
            abort();
            return false;
        }
    }
    catch (...) {
        abort();
        throw;
    }
    impl_->active = false;
    // swap 不分配、不抛：避免提交成功后因复制字体名列表 OOM 而误报失败。
    subset_font_names.swap(impl_->subset_names);
    impl_->sink.close_spool();
    return true;
}

void StreamWriter::abort()
{
    if (impl_ == nullptr) return;
    impl_->sink.close_spool();
    if (impl_->file.is_open()) impl_->file.abort();
    impl_->active = false;
    impl_->builder = nullptr;
    impl_->owned_builder.reset();
}

}  // namespace ofdium::ofd
