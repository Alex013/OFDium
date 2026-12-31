// P0 技术验证原型：最小 OFD 打包写出实现。
#include "ofd_writer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace p0 {

namespace {

std::string fmt_num(double v, int decimals = 4)
{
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
    for (char ch : s) {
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

// TextCode 文本：UTF-8，XML 特殊字符转义；XML 1.0 非法控制字符按 OFD 规则写为 \XXXX。
std::string make_text_code(const TextItem& item)
{
    std::string out;
    for (const GlyphItem& g : item.glyphs) {
        int cp = g.ucs;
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

std::string alpha_value(float alpha)
{
    double v = static_cast<double>(alpha) * 255.0;
    long n = std::lround(v);
    if (n < 0) n = 0;
    if (n > 255) n = 255;
    return std::to_string(n);
}

std::string cap_string(int cap)
{
    switch (cap) {
        case FZ_LINECAP_ROUND: return "Round";
        case FZ_LINECAP_SQUARE: return "Square";
        case FZ_LINECAP_BUTT:
        default: return "Butt";
    }
}

std::string join_string(int join)
{
    switch (join) {
        case FZ_LINEJOIN_ROUND: return "Round";
        case FZ_LINEJOIN_BEVEL: return "Bevel";
        case FZ_LINEJOIN_MITER:
        case FZ_LINEJOIN_MITER_XPS:
        default: return "Miter";
    }
}

std::string sanitize_utf8_lossy(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            i++;
            continue;
        }
        int n = 0;
        if (c >= 0xF0 && c <= 0xF4) n = 4;
        else if (c >= 0xE0 && c <= 0xEF) n = 3;
        else if (c >= 0xC2 && c <= 0xDF) n = 2;
        bool ok = n > 0 && i + static_cast<size_t>(n) <= s.size();
        if (ok) {
            for (int k = 1; k < n; ++k) {
                if ((static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) {
            out.append(s, i, static_cast<size_t>(n));
            i += static_cast<size_t>(n);
        }
        else {
            out += "\xEF\xBF\xBD";
            i++;
        }
    }
    return out;
}

void canonicalize_font(std::string& name, bool& bold, bool& italic)
{
    name = sanitize_utf8_lossy(name);
    // 去掉 PDF 子集前缀 "ABCDEF+"。
    if (name.size() > 7 && name[6] == '+') {
        bool prefix_ok = true;
        for (int i = 0; i < 6; ++i) {
            char c = name[static_cast<size_t>(i)];
            if (c < 'A' || c > 'Z') {
                prefix_ok = false;
                break;
            }
        }
        if (prefix_ok) name = name.substr(7);
    }

    // 去掉 ",Bold"/",Italic"/",BoldItalic" 一类后缀并转为样式标志。
    std::string base = name;
    size_t comma = base.rfind(',');
    if (comma != std::string::npos) {
        std::string tail = base.substr(comma + 1);
        std::string lower_tail;
        for (char c : tail) lower_tail.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (lower_tail == "bold" || lower_tail == "italic" || lower_tail == "bolditalic" || lower_tail == "bold italic" ||
            lower_tail == "regular") {
            base = base.substr(0, comma);
            if (lower_tail.find("bold") != std::string::npos) bold = true;
            if (lower_tail.find("italic") != std::string::npos) italic = true;
        }
    }

    std::string lower;
    for (char c : base) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

    struct Alias {
        const char* key;
        const char* family;
        bool bold;
        bool italic;
    };
    static const Alias kAliases[] = {
        {"arialmt", "Arial", false, false},
        {"arial", "Arial", false, false},
        {"arial-boldmt", "Arial", true, false},
        {"arial-bold", "Arial", true, false},
        {"arial-italicmt", "Arial", false, true},
        {"arial-italic", "Arial", false, true},
        {"arial-bolditalicmt", "Arial", true, true},
        {"arial-bolditalic", "Arial", true, true},
        {"calibri", "Calibri", false, false},
        {"calibri-bold", "Calibri", true, false},
        {"calibri-italic", "Calibri", false, true},
        {"calibri-bolditalic", "Calibri", true, true},
        {"calibri-light", "Calibri Light", false, false},
        {"timesnewromanpsmt", "Times New Roman", false, false},
        {"timesnewroman", "Times New Roman", false, false},
        {"timesnewromanps-boldmt", "Times New Roman", true, false},
        {"timesnewromanps-italicmt", "Times New Roman", false, true},
        {"timesnewromanps-bolditalicmt", "Times New Roman", true, true},
        {"couriernewpsmt", "Courier New", false, false},
        {"couriernew", "Courier New", false, false},
        {"couriernewps-boldmt", "Courier New", true, false},
        {"simsun", "SimSun", false, false},
        {"nsimsun", "NSimSun", false, false},
        {"宋体", "SimSun", false, false},
        {"simhei", "SimHei", false, false},
        {"黑体", "SimHei", false, false},
        {"kaiti", "KaiTi", false, false},
        {"simkai", "KaiTi", false, false},
        {"楷体", "KaiTi", false, false},
        {"fangsong", "FangSong", false, false},
        {"simfang", "FangSong", false, false},
        {"仿宋", "FangSong", false, false},
        {"microsoftyahei", "Microsoft YaHei", false, false},
        {"microsoftyahei-bold", "Microsoft YaHei", true, false},
        {"microsoftyaheiui", "Microsoft YaHei UI", false, false},
        {"microsoftyaheiui-bold", "Microsoft YaHei UI", true, false},
        {"微软雅黑", "Microsoft YaHei", false, false},
        {"微软雅黑,bold", "Microsoft YaHei", true, false},
        {"dengxian", "DengXian", false, false},
        {"等线", "DengXian", false, false},
    };
    for (const Alias& a : kAliases) {
        if (lower == a.key) {
            name = a.family;
            bold = bold || a.bold;
            italic = italic || a.italic;
            return;
        }
    }
    name = base;
}

struct BoxMm {
    double x = 0, y = 0, w = 0, h = 0;
};

BoxMm box_from_pts(const float bbox[4], const float page_bound[4], double pad_mm)
{
    BoxMm b;
    double x0 = (bbox[0] - page_bound[0]) * kMmPerPt;
    double y0 = (bbox[1] - page_bound[1]) * kMmPerPt;
    double x1 = (bbox[2] - page_bound[0]) * kMmPerPt;
    double y1 = (bbox[3] - page_bound[1]) * kMmPerPt;
    if (x1 < x0) std::swap(x0, x1);
    if (y1 < y0) std::swap(y0, y1);
    b.x = x0 - pad_mm;
    b.y = y0 - pad_mm;
    b.w = std::max(x1 - x0 + 2 * pad_mm, 0.02);
    b.h = std::max(y1 - y0 + 2 * pad_mm, 0.02);
    return b;
}

std::string box_string(const BoxMm& b)
{
    return fmt_num(b.x) + " " + fmt_num(b.y) + " " + fmt_num(b.w) + " " + fmt_num(b.h);
}

// 规范 8.1.4：路径/裁剪数据以各自外接矩形左上角为原点（毫米）。这里从页面坐标 pt 换算到毫米，
// 再减去指定原点（对象 Boundary 或裁剪 Path 自身的 Boundary）得到局部坐标。
std::string abbreviated_commands(const std::vector<PathCmd>& cmds, const float bound[4], double origin_x_mm,
                                 double origin_y_mm)
{
    std::string out;
    auto to_mm = [&](double v, bool is_y) {
        double page_mm = (is_y ? (v - bound[1]) : (v - bound[0])) * kMmPerPt;
        return page_mm - (is_y ? origin_y_mm : origin_x_mm);
    };
    for (const PathCmd& c : cmds) {
        if (!out.empty()) out += ' ';
        out += c.op;
        for (int i = 0; i < c.n; ++i) {
            out += ' ';
            out += fmt_num(to_mm(c.p[i], (i % 2) == 1));
        }
    }
    return out;
}

std::string abbreviated_data(const PathItem& p, const float bound[4], const BoxMm& box)
{
    return abbreviated_commands(p.cmds, bound, box.x, box.y);
}

// 生成图元的 <ofd:Clips TransFlag="false"> 片段（没有裁剪时返回空串）。
// 规范表 33 / 8.1.4：裁剪数据相对于被修饰图元的 Boundary；每个 Clip 取交集，Clip 内 Area 取并集。
// Area 内 Path 的 Boundary 同样以被修饰对象的 Boundary 为原点（可为负值），其 AbbreviatedData 相对于
// 该 Path 自己的 Boundary。TransFlag=false 表示裁剪坐标已经是图元局部毫米坐标，不再叠加图元 CTM
// （对带 CTM="w 0 0 h 0 0" 的 ImageObject 尤其重要）。
std::string clips_xml(const PageCapture& cap, int clip_set, const BoxMm& obj_box)
{
    if (clip_set < 0 || static_cast<size_t>(clip_set) >= cap.clip_sets.size()) {
        return {};
    }
    const std::vector<ClipPath>& clips = cap.clip_sets[static_cast<size_t>(clip_set)];
    if (clips.empty()) {
        return {};
    }
    const float* bound = cap.bound;
    std::string out;
    for (const ClipPath& cp : clips) {
        if (cp.cmds.empty()) continue;
        double cx0 = (cp.bbox[0] - bound[0]) * kMmPerPt;
        double cy0 = (cp.bbox[1] - bound[1]) * kMmPerPt;
        double cx1 = (cp.bbox[2] - bound[0]) * kMmPerPt;
        double cy1 = (cp.bbox[3] - bound[1]) * kMmPerPt;
        if (!(cx1 > cx0) || !(cy1 > cy0)) continue;
        if (out.empty()) out = "<ofd:Clips TransFlag=\"false\">";
        double pbx = cx0 - obj_box.x;
        double pby = cy0 - obj_box.y;
        std::string ad = abbreviated_commands(cp.cmds, bound, cx0, cy0);
        out += "<ofd:Clip><ofd:Area><ofd:Path Boundary=\"" + fmt_num(pbx) + " " + fmt_num(pby) + " " +
               fmt_num(cx1 - cx0) + " " + fmt_num(cy1 - cy0) + "\" Stroke=\"false\" Fill=\"true\" Rule=\"" +
               (cp.even_odd ? "Even-Odd" : "NonZero") + "\"><ofd:AbbreviatedData>" + ad +
               "</ofd:AbbreviatedData></ofd:Path></ofd:Area></ofd:Clip>";
    }
    if (!out.empty()) out += "</ofd:Clips>";
    return out;
}

// 描边样式属性片段（PathObject 与描边 TextObject 共用；单位从页面 pt 换算为毫米）。
std::string stroke_style_attrs(float line_width_pt, int cap, int join, float miter, float dash_phase_pt,
                               const std::vector<float>& dashes_pt)
{
    std::string attrs;
    attrs += " LineWidth=\"" + fmt_num(static_cast<double>(line_width_pt) * kMmPerPt) + "\"";
    attrs += " Cap=\"" + cap_string(cap) + "\"";
    attrs += " Join=\"" + join_string(join) + "\"";
    attrs += " MiterLimit=\"" + fmt_num(miter) + "\"";
    if (!dashes_pt.empty()) {
        std::string dashes;
        for (size_t i = 0; i < dashes_pt.size(); ++i) {
            if (i) dashes += ' ';
            dashes += fmt_num(static_cast<double>(dashes_pt[i]) * kMmPerPt);
        }
        attrs += " DashPattern=\"" + dashes + "\"";
        attrs += " DashOffset=\"" + fmt_num(static_cast<double>(dash_phase_pt) * kMmPerPt) + "\"";
    }
    return attrs;
}

uint64_t fnv1a64(const uint8_t* data, size_t len, uint64_t seed = 1469598103934665603ULL)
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

// ---------- ZIP（仅 stored，无压缩） ----------

uint32_t crc32_compute(const uint8_t* data, size_t len)
{
    static uint32_t table[256];
    static bool initialized = false;
    if (!initialized) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        initialized = true;
    }
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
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
};

std::vector<uint8_t> build_zip(const std::vector<ZipEntry>& entries)
{
    std::vector<uint8_t> out;
    struct Central {
        std::string name;
        uint32_t crc;
        uint32_t size;
        uint32_t offset;
    };
    std::vector<Central> centrals;
    const uint16_t dos_date = 0x0021;  // 1980-01-01
    const uint16_t flags = 0x0800;     // UTF-8 文件名

    for (const ZipEntry& e : entries) {
        Central c;
        c.name = e.name;
        c.crc = crc32_compute(e.data.data(), e.data.size());
        c.size = static_cast<uint32_t>(e.data.size());
        c.offset = static_cast<uint32_t>(out.size());
        put32(out, 0x04034b50U);
        put16(out, 20);
        put16(out, flags);
        put16(out, 0);  // stored
        put16(out, 0);
        put16(out, dos_date);
        put32(out, c.crc);
        put32(out, c.size);
        put32(out, c.size);
        put16(out, static_cast<uint16_t>(e.name.size()));
        put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.data.begin(), e.data.end());
        centrals.push_back(std::move(c));
    }

    uint32_t cd_offset = static_cast<uint32_t>(out.size());
    for (const Central& c : centrals) {
        put32(out, 0x02014b50U);
        put16(out, 20);
        put16(out, 20);
        put16(out, flags);
        put16(out, 0);
        put16(out, 0);
        put16(out, dos_date);
        put32(out, c.crc);
        put32(out, c.size);
        put32(out, c.size);
        put16(out, static_cast<uint16_t>(c.name.size()));
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put32(out, 0);
        put32(out, c.offset);
        out.insert(out.end(), c.name.begin(), c.name.end());
    }
    uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;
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

}  // namespace

int OfdBuilder::intern_font(const TextItem& text)
{
    std::string name = text.font_name;
    bool bold = text.bold;
    bool italic = text.italic;
    canonicalize_font(name, bold, italic);
    if (name.empty()) name = "Unknown";
    std::string key = name + "|" + (bold ? "b" : "-") + (italic ? "i" : "-") +
                      (text.serif ? "s" : "-") + (text.mono ? "m" : "-");
    auto it = font_index_.find(key);
    if (it != font_index_.end()) {
        return it->second;
    }
    FontRes fr;
    fr.id = alloc_id();
    fr.name = name;
    fr.bold = bold;
    fr.italic = italic;
    fr.serif = text.serif;
    fr.mono = text.mono;
    fonts_.push_back(fr);
    font_index_[key] = fr.id;
    return fr.id;
}

int OfdBuilder::intern_image(const std::string& format, const std::vector<uint8_t>& bytes)
{
    std::string key = format + ":" + hex64(static_cast<uint64_t>(bytes.size())) + ":" +
                      hex64(fnv1a64(bytes.data(), bytes.size())) + ":" +
                      hex64(fnv1a64(bytes.data(), bytes.size(), 0xCBF29CE484222325ULL));
    auto it = image_index_.find(key);
    if (it != image_index_.end()) {
        return it->second;
    }
    ImageRes ir;
    ir.id = alloc_id();
    ir.format = format;
    ir.filename = "image_" + std::to_string(image_counter_++) + (format == "jpg" ? ".jpg" : ".png");
    ir.bytes = bytes;
    images_.push_back(ir);
    image_index_[key] = ir.id;
    return ir.id;
}

void OfdBuilder::add_page(PageOut&& page)
{
    const PageCapture& cap = page.cap;
    const float* bound = cap.bound;
    double pw = (bound[2] - bound[0]) * kMmPerPt;
    double ph = (bound[3] - bound[1]) * kMmPerPt;
    if (!(pw > 0) || !(ph > 0)) {
        pw = 210.0;
        ph = 297.0;
    }
    if (doc_w_mm_ == 0.0) {
        doc_w_mm_ = pw;
        doc_h_mm_ = ph;
    }

    int page_id = alloc_id();
    int layer_id = alloc_id();
    page_ids_.push_back(page_id);

    std::string objects;

    if (page.raster) {
        int img_id = intern_image("png", page.raster_image.png);
        // 图像在对象空间按单位正方形描述，需要 CTM 把 [0,1]x[0,1] 映射到 Boundary 宽高；
        // 只写 Boundary 不写 CTM 时 OFDRW/zc310 能显示，但数科 OFD 阅读器不显示图像（空白页）。
        std::string ctm = fmt_num(pw) + " 0 0 " + fmt_num(ph) + " 0 0";
        objects += "<ofd:ImageObject ID=\"" + std::to_string(alloc_id()) + "\" Boundary=\"0 0 " +
                   fmt_num(pw) + " " + fmt_num(ph) + "\" CTM=\"" + ctm + "\" ResourceID=\"" +
                   std::to_string(img_id) + "\" Alpha=\"255\"/>";
    }
    else {
        for (const PathItem& p : cap.paths) {
            if (p.cmds.empty()) continue;
            BoxMm box = box_from_pts(p.bbox, bound, 0.2);
            int id = alloc_id();
            std::string obj = "<ofd:PathObject ID=\"" + std::to_string(id) + "\" Boundary=\"" + box_string(box) +
                              "\" Stroke=\"" + (p.stroke ? "true" : "false") + "\" Fill=\"" +
                              (p.fill ? "true" : "false") + "\"";
            if (p.fill) {
                obj += " Rule=\"" + std::string(p.even_odd ? "Even-Odd" : "NonZero") + "\"";
            }
            if (p.stroke) {
                obj += stroke_style_attrs(p.line_width, p.cap, p.join, p.miter, p.dash_phase, p.dashes);
            }
            obj += " Alpha=\"" + alpha_value(p.alpha) + "\">";
            obj += clips_xml(cap, p.clip_set, box);
            if (p.stroke) obj += "<ofd:StrokeColor Value=\"" + rgb_value(p.color) + "\"/>";
            if (p.fill) obj += "<ofd:FillColor Value=\"" + rgb_value(p.color) + "\"/>";
            obj += "<ofd:AbbreviatedData>" + abbreviated_data(p, bound, box) + "</ofd:AbbreviatedData>";
            obj += "</ofd:PathObject>";
            objects += obj;
        }

        for (const TextItem& t : cap.texts) {
            if (t.glyphs.empty()) continue;
            int font_id = intern_font(t);
            int id = alloc_id();
            BoxMm box = box_from_pts(t.bbox, bound, 0.25);
            double first_x = (t.glyphs[0].ox - bound[0]) * kMmPerPt - box.x;
            double first_y = (t.glyphs[0].oy - bound[1]) * kMmPerPt - box.y;

            std::string dx;
            std::string dy;
            bool any_dy = false;
            for (size_t i = 1; i < t.glyphs.size(); ++i) {
                double dxi = (t.glyphs[i].ox - t.glyphs[i - 1].ox) * kMmPerPt;
                double dyi = (t.glyphs[i].oy - t.glyphs[i - 1].oy) * kMmPerPt;
                if (i > 1) {
                    dx += ' ';
                    dy += ' ';
                }
                dx += fmt_num(dxi);
                dy += fmt_num(dyi);
                if (std::fabs(dyi) > 0.001) any_dy = true;
            }

            std::string obj = "<ofd:TextObject ID=\"" + std::to_string(id) + "\" Boundary=\"" + box_string(box) +
                              "\" Font=\"" + std::to_string(font_id) + "\" Size=\"" +
                              fmt_num(static_cast<double>(t.size_pt) * kMmPerPt) + "\" Stroke=\"" +
                              (t.stroke ? "true" : "false") + "\" Fill=\"" + (t.fill ? "true" : "false") + "\"";
            if (t.stroke) {
                obj += stroke_style_attrs(t.line_width, t.cap, t.join, t.miter, t.dash_phase, t.dashes);
            }
            obj += " Alpha=\"" + alpha_value(t.alpha) + "\">";
            obj += clips_xml(cap, t.clip_set, box);
            // CT_Text 子元素顺序：Clips? -> FillColor? -> StrokeColor? -> (CGTransform* TextCode)+
            if (t.fill) obj += "<ofd:FillColor Value=\"" + rgb_value(t.color) + "\"/>";
            if (t.stroke) obj += "<ofd:StrokeColor Value=\"" + rgb_value(t.color) + "\"/>";
            obj += "<ofd:TextCode X=\"" + fmt_num(first_x) + "\" Y=\"" + fmt_num(first_y) + "\"";
            if (t.glyphs.size() > 1) {
                obj += " DeltaX=\"" + dx + "\"";
                if (any_dy) obj += " DeltaY=\"" + dy + "\"";
            }
            obj += ">" + make_text_code(t) + "</ofd:TextCode>";
            obj += "</ofd:TextObject>";
            objects += obj;
        }

        for (const ImageItem& img : cap.images) {
            int img_id = intern_image(img.format, img.bytes);
            int id = alloc_id();
            double x0 = (img.rect[0] - bound[0]) * kMmPerPt;
            double y0 = (img.rect[1] - bound[1]) * kMmPerPt;
            double w = std::max((img.rect[2] - img.rect[0]) * kMmPerPt, 0.02);
            double h = std::max((img.rect[3] - img.rect[1]) * kMmPerPt, 0.02);
            std::string ctm = fmt_num(w) + " 0 0 " + fmt_num(h) + " 0 0";
            BoxMm ibox{x0, y0, w, h};
            std::string img_clips = clips_xml(cap, img.clip_set, ibox);
            std::string obj = "<ofd:ImageObject ID=\"" + std::to_string(id) + "\" Boundary=\"" + fmt_num(x0) + " " +
                              fmt_num(y0) + " " + fmt_num(w) + " " + fmt_num(h) + "\" CTM=\"" + ctm +
                              "\" ResourceID=\"" + std::to_string(img_id) + "\" Alpha=\"" +
                              alpha_value(img.alpha) + "\"";
            if (img_clips.empty()) {
                obj += "/>";
            }
            else {
                obj += ">" + img_clips + "</ofd:ImageObject>";
            }
            objects += obj;
        }
    }

    std::string xml = std::string(kXmlHead) + "<ofd:Page " + kOfdNs + "><ofd:Area><ofd:PhysicalBox>0 0 " +
                      fmt_num(pw) + " " + fmt_num(ph) + "</ofd:PhysicalBox></ofd:Area><ofd:Content><ofd:Layer ID=\"" +
                      std::to_string(layer_id) + "\" Type=\"Body\">" + objects +
                      "</ofd:Layer></ofd:Content></ofd:Page>";
    page_xmls_.push_back(std::move(xml));
}

std::vector<uint8_t> OfdBuilder::finish(const std::string& doc_id_hex)
{
    std::string doc_id = doc_id_hex;
    if (doc_id.size() != 32) doc_id = "00000000000000000000000000000000";
    // 保证是 32 位十六进制
    for (char& c : doc_id) {
        bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) c = '0';
    }

    int max_unit_id = next_id_ - 1;
    std::vector<ZipEntry> entries;

    // OFD.xml
    std::string ofd_xml = std::string(kXmlHead) + "<ofd:OFD " + kOfdNs + " Version=\"1.0\" DocType=\"OFD\">" +
                          "<ofd:DocBody><ofd:DocInfo><ofd:DocID>" + doc_id +
                          "</ofd:DocID><ofd:Creator>Pdf2Ofd P0 PoC</ofd:Creator></ofd:DocInfo>"
                          "<ofd:DocRoot>Doc_0/Document.xml</ofd:DocRoot></ofd:DocBody></ofd:OFD>";
    entries.push_back({"OFD.xml", std::vector<uint8_t>(ofd_xml.begin(), ofd_xml.end())});

    // Document.xml
    std::string document_xml = std::string(kXmlHead) + "<ofd:Document " + kOfdNs + "><ofd:CommonData><ofd:MaxUnitID>" +
                               std::to_string(max_unit_id) + "</ofd:MaxUnitID><ofd:PageArea><ofd:PhysicalBox>0 0 " +
                               fmt_num(doc_w_mm_) + " " + fmt_num(doc_h_mm_) + "</ofd:PhysicalBox></ofd:PageArea>";
    if (!fonts_.empty()) document_xml += "<ofd:PublicRes>PublicRes.xml</ofd:PublicRes>";
    if (!images_.empty()) document_xml += "<ofd:DocumentRes>DocumentRes.xml</ofd:DocumentRes>";
    document_xml += "</ofd:CommonData><ofd:Pages>";
    for (size_t i = 0; i < page_ids_.size(); ++i) {
        document_xml += "<ofd:Page ID=\"" + std::to_string(page_ids_[i]) + "\" BaseLoc=\"Pages/Page_" +
                        std::to_string(i) + "/Content.xml\"/>";
    }
    document_xml += "</ofd:Pages></ofd:Document>";
    entries.push_back({"Doc_0/Document.xml", std::vector<uint8_t>(document_xml.begin(), document_xml.end())});

    // PublicRes.xml
    if (!fonts_.empty()) {
        std::string xml = std::string(kXmlHead) + "<ofd:Res " + kOfdNs + " BaseLoc=\"Res\"><ofd:Fonts>";
        for (const FontRes& f : fonts_) {
            xml += "<ofd:Font ID=\"" + std::to_string(f.id) + "\" FontName=\"" + xml_escape(f.name) +
                   "\" FamilyName=\"" + xml_escape(f.name) + "\" Charset=\"unicode\" Serif=\"" +
                   (f.serif ? "true" : "false") + "\" Bold=\"" + (f.bold ? "true" : "false") + "\" Italic=\"" +
                   (f.italic ? "true" : "false") + "\" FixedWidth=\"" + (f.mono ? "true" : "false") + "\"/>";
        }
        xml += "</ofd:Fonts></ofd:Res>";
        entries.push_back({"Doc_0/PublicRes.xml", std::vector<uint8_t>(xml.begin(), xml.end())});
    }

    // DocumentRes.xml
    if (!images_.empty()) {
        std::string xml = std::string(kXmlHead) + "<ofd:Res " + kOfdNs + " BaseLoc=\"Res\"><ofd:MultiMedias>";
        for (const ImageRes& img : images_) {
            xml += "<ofd:MultiMedia ID=\"" + std::to_string(img.id) + "\" Type=\"Image\" Format=\"" +
                   (img.format == "jpg" ? "JPEG" : "PNG") + "\"><ofd:MediaFile>" + xml_escape(img.filename) +
                   "</ofd:MediaFile></ofd:MultiMedia>";
        }
        xml += "</ofd:MultiMedias></ofd:Res>";
        entries.push_back({"Doc_0/DocumentRes.xml", std::vector<uint8_t>(xml.begin(), xml.end())});
    }

    // 页面
    for (size_t i = 0; i < page_xmls_.size(); ++i) {
        std::string name = "Doc_0/Pages/Page_" + std::to_string(i) + "/Content.xml";
        entries.push_back({name, std::vector<uint8_t>(page_xmls_[i].begin(), page_xmls_[i].end())});
    }

    // 图片资源
    for (const ImageRes& img : images_) {
        entries.push_back({"Doc_0/Res/" + img.filename, img.bytes});
    }

    return build_zip(entries);
}

}  // namespace p0
