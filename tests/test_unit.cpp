#include "capture_png.h"
#include "model.h"
#include "ofd_writer.h"
#include "ofd_writer_internal.h"
#include "platform.h"

#include <zlib.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ofdium;

int g_failures = 0;

void check(bool ok, const char* expr, int line)
{
    if (!ok) {
        std::fprintf(stderr, "CHECK failed at line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

uint16_t le16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// 仅用于单元测试读取 OFD 内 XML：解析本 writer 生成的 stored/deflate ZIP 条目。
bool zip_entry(const std::vector<uint8_t>& zip, const std::string& want, std::string& out)
{
    size_t pos = 0;
    while (pos + 30 <= zip.size() && le32(zip.data() + pos) == 0x04034b50u) {
        const uint16_t method = le16(zip.data() + pos + 8);
        const uint32_t csize = le32(zip.data() + pos + 18);
        const uint32_t usize = le32(zip.data() + pos + 22);
        const uint16_t name_len = le16(zip.data() + pos + 26);
        const uint16_t extra_len = le16(zip.data() + pos + 28);
        const size_t header = pos + 30;
        if (header + name_len + extra_len > zip.size()) return false;
        const std::string name(reinterpret_cast<const char*>(zip.data() + header), name_len);
        const size_t data = header + name_len + extra_len;
        if (data + csize > zip.size()) return false;
        if (name == want) {
            out.assign(reinterpret_cast<const char*>(zip.data() + data), csize);
            if (method == 0) return true;
            if (method != 8) return false;
            std::string inflated;
            inflated.resize(usize);
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
            zs.next_in = const_cast<Bytef*>(zip.data() + data);
            zs.avail_in = csize;
            zs.next_out = reinterpret_cast<Bytef*>(inflated.data());
            zs.avail_out = usize;
            const int rc = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (rc != Z_STREAM_END) return false;
            out = std::move(inflated);
            return true;
        }
        pos = data + csize;
    }
    return false;
}

bool valid_utf8(const std::string& s)
{
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        size_t len = 0;
        if (b < 0x80) len = 1;
        else if ((b & 0xE0) == 0xC0) len = 2;
        else if ((b & 0xF0) == 0xE0) len = 3;
        else if ((b & 0xF8) == 0xF0) len = 4;
        else return false;
        if (i + len > s.size()) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

std::string read_file_text(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_file_text(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

int count_ofdium_temps(const std::filesystem::path& dir)
{
    int count = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().find(".ofdium.") != std::string::npos) ++count;
    }
    return count;
}

model::PageIR make_simple_page()
{
    model::PageIR page;
    page.width_mm = 100.0;
    page.height_mm = 100.0;
    model::PathOp p;
    p.fill = true;
    p.cmds.push_back(model::PathCmd{'M', 2, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
    p.cmds.push_back(model::PathCmd{'L', 2, {10.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
    p.cmds.push_back(model::PathCmd{'L', 2, {10.0, 10.0, 0.0, 0.0, 0.0, 0.0}});
    p.bbox[0] = 0.0;
    p.bbox[1] = 0.0;
    p.bbox[2] = 10.0;
    p.bbox[3] = 10.0;
    page.push_path(std::move(p));
    return page;
}

model::PageIR make_codepoint_page(const std::vector<int>& codepoints,
                                  std::shared_ptr<const model::EmbeddedFont> embedded = {})
{
    model::PageIR page;
    page.width_mm = 100.0;
    page.height_mm = 100.0;
    model::TextOp t;
    t.size = 5.0;
    t.fill = true;
    t.color = model::Rgb{0, 0, 0};
    t.embedded = std::move(embedded);
    double x = 10.0;
    for (size_t i = 0; i < codepoints.size(); ++i) {
        model::Glyph g;
        g.gid = static_cast<int>(i) + 1;
        g.ucs = codepoints[i];
        g.ox = x;
        g.oy = 20.0;
        t.glyphs.push_back(g);
        x += 5.0;
    }
    t.bbox[0] = 10.0;
    t.bbox[1] = 15.0;
    t.bbox[2] = x;
    t.bbox[3] = 25.0;
    page.push_text(std::move(t));
    return page;
}

std::vector<uint8_t> read_file_bytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct ZipSummary {
    uint32_t entries = 0;
    uint32_t max_name_len = 0;
    uint64_t max_entry_size = 0;
    uint32_t max_local_offset = 0;
    uint32_t cd_offset = 0;
    uint32_t cd_size = 0;
    uint64_t total_size = 0;
};

// 解析本 writer 生成的 ZIP 结构：校验中央目录/EOCD 计数与偏移一致并提取边界测试所需的上限值。
bool summarize_zip(const std::vector<uint8_t>& zip, ZipSummary& s)
{
    size_t pos = 0;
    while (pos + 30 <= zip.size() && le32(zip.data() + pos) == 0x04034b50u) {
        const uint32_t csize = le32(zip.data() + pos + 18);
        const uint32_t usize = le32(zip.data() + pos + 22);
        const uint16_t name_len = le16(zip.data() + pos + 26);
        const uint16_t extra_len = le16(zip.data() + pos + 28);
        const size_t data = pos + 30 + name_len + extra_len;
        if (data > zip.size() || csize > zip.size() - data) return false;
        if (name_len > s.max_name_len) s.max_name_len = name_len;
        if (usize > s.max_entry_size) s.max_entry_size = usize;
        if (pos > s.max_local_offset) s.max_local_offset = static_cast<uint32_t>(pos);
        ++s.entries;
        pos = data + csize;
    }
    const size_t cd_start = pos;
    uint32_t cd_entries = 0;
    while (pos + 46 <= zip.size() && le32(zip.data() + pos) == 0x02014b50u) {
        const uint16_t name_len = le16(zip.data() + pos + 28);
        const uint16_t extra_len = le16(zip.data() + pos + 30);
        const uint16_t comment_len = le16(zip.data() + pos + 32);
        const size_t record = 46 + static_cast<size_t>(name_len) + extra_len + comment_len;
        if (record > zip.size() - pos) return false;
        pos += record;
        ++cd_entries;
    }
    if (cd_entries != s.entries) return false;
    if (pos + 22 > zip.size() || le32(zip.data() + pos) != 0x06054b50u) return false;
    if (pos + 22 != zip.size()) return false;
    if (le16(zip.data() + pos + 10) != s.entries) return false;
    if (le16(zip.data() + pos + 8) != s.entries) return false;
    s.cd_size = le32(zip.data() + pos + 12);
    s.cd_offset = le32(zip.data() + pos + 16);
    if (s.cd_offset != cd_start || s.cd_size != pos - cd_start) return false;
    s.total_size = zip.size();
    return true;
}

// 按本地文件头顺序返回 ZIP 条目名，用于验证内存与流式写出的确定性次序。
std::vector<std::string> zip_entry_names(const std::vector<uint8_t>& zip)
{
    std::vector<std::string> names;
    size_t pos = 0;
    while (pos + 30 <= zip.size() && le32(zip.data() + pos) == 0x04034b50u) {
        const uint32_t csize = le32(zip.data() + pos + 18);
        const uint16_t name_len = le16(zip.data() + pos + 26);
        const uint16_t extra_len = le16(zip.data() + pos + 28);
        const size_t header = pos + 30;
        if (header + name_len + extra_len > zip.size() || name_len == 0) return {};
        names.emplace_back(reinterpret_cast<const char*>(zip.data() + header), name_len);
        const size_t data = header + name_len + extra_len;
        if (data > zip.size() || csize > zip.size() - data) return {};
        pos = data + csize;
    }
    return names;
}

// 读取指定条目的压缩方法/压缩后大小/原始大小，用于验证流式压缩回退路径。
bool zip_entry_meta(const std::vector<uint8_t>& zip, const std::string& want, uint16_t& method, uint32_t& csize,
                    uint32_t& usize)
{
    size_t pos = 0;
    while (pos + 30 <= zip.size() && le32(zip.data() + pos) == 0x04034b50u) {
        const uint16_t m = le16(zip.data() + pos + 8);
        const uint32_t cs = le32(zip.data() + pos + 18);
        const uint32_t us = le32(zip.data() + pos + 22);
        const uint16_t name_len = le16(zip.data() + pos + 26);
        const uint16_t extra_len = le16(zip.data() + pos + 28);
        const size_t header = pos + 30;
        if (header + name_len + extra_len > zip.size()) return false;
        const std::string name(reinterpret_cast<const char*>(zip.data() + header), name_len);
        const size_t data = header + name_len + extra_len;
        if (data > zip.size() || cs > zip.size() - data) return false;
        if (name == want) {
            method = m;
            csize = cs;
            usize = us;
            return true;
        }
        pos = data + cs;
    }
    return false;
}

model::ClipPath make_rect_clip(double x, double y, double w, double h, bool even_odd)
{
    model::ClipPath cp;
    cp.even_odd = even_odd;
    cp.bbox[0] = x;
    cp.bbox[1] = y;
    cp.bbox[2] = x + w;
    cp.bbox[3] = y + h;
    cp.cmds.push_back(model::PathCmd{'M', 2, {x, y, 0.0, 0.0, 0.0, 0.0}});
    cp.cmds.push_back(model::PathCmd{'L', 2, {x + w, y, 0.0, 0.0, 0.0, 0.0}});
    cp.cmds.push_back(model::PathCmd{'L', 2, {x + w, y + h, 0.0, 0.0, 0.0, 0.0}});
    cp.cmds.push_back(model::PathCmd{'L', 2, {x, y + h, 0.0, 0.0, 0.0, 0.0}});
    cp.cmds.push_back(model::PathCmd{'C', 0, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
    return cp;
}

// 12 页排序回归页：部分页含图片（内容按奇偶复用）、嵌入字体与链接注释。
model::PageIR make_resource_page(int index, const std::shared_ptr<const model::EmbeddedFont>& font,
                                 const std::string& base_uri)
{
    model::PageIR page = make_simple_page();
    if (index % 3 == 0) {
        model::ImageOp img;
        img.format = "png";
        img.width = 2;
        img.height = 2;
        img.bytes = (index % 2 == 0) ? std::vector<uint8_t>{0x89, 0x50, 0x4E, 0x47, 1, 2, 3, 4, 5}
                                     : std::vector<uint8_t>{0x89, 0x50, 0x4E, 0x47, 9, 8, 7, 6};
        img.rect[0] = 1.0;
        img.rect[1] = 1.0;
        img.rect[2] = 20.0;
        img.rect[3] = 20.0;
        page.push_image(std::move(img));
    }
    if (index % 4 == 0 && font != nullptr) {
        model::TextOp t;
        t.size = 5.0;
        t.fill = true;
        t.color = model::Rgb{0, 0, 0};
        t.embedded = font;
        t.glyphs = {model::Glyph{1, 'A', 10.0, 20.0}, model::Glyph{2, 'B', 15.0, 20.0}};
        t.bbox[0] = 10.0;
        t.bbox[1] = 15.0;
        t.bbox[2] = 20.0;
        t.bbox[3] = 25.0;
        page.push_text(std::move(t));
    }
    if (index == 0 || index == 2 || index == 11) {
        model::LinkAnnot link;
        link.rect[0] = 10.0;
        link.rect[1] = 20.0;
        link.rect[2] = 40.0;
        link.rect[3] = 30.0;
        link.has_uri = true;
        link.uri = base_uri + "/page/" + std::to_string(index);
        page.links.push_back(link);
    }
    return page;
}

}  // namespace

int main()
{
    using namespace ofdium;

    // 字体名规范化。
    {
        std::string name = "ABCDEF+Arial-BoldMT";
        bool bold = false;
        bool italic = false;
        model::canonicalize_font(name, bold, italic);
        CHECK(name == "Arial");
        CHECK(bold);
        CHECK(!italic);
    }
    {
        std::string name = "Calibri-Bold";
        bool bold = false;
        bool italic = false;
        model::canonicalize_font(name, bold, italic);
        CHECK(name == "Calibri");
        CHECK(bold);
    }
    {
        std::string name = "微软雅黑,Bold";
        bool bold = false;
        bool italic = false;
        model::canonicalize_font(name, bold, italic);
        CHECK(name == "Microsoft YaHei");
        CHECK(bold);
    }
    {
        std::string name = "SimSun";
        bool bold = false;
        bool italic = false;
        model::canonicalize_font(name, bold, italic);
        CHECK(name == "SimSun");
        CHECK(!bold);
    }
    {
        std::string name = "PingFangSC";
        bool bold = false;
        bool italic = false;
        model::canonicalize_font(name, bold, italic);
        CHECK(name == "PingFang SC");
        CHECK(!bold);
    }
    {
        std::string name = "STSong-Light";
        bool bold = false;
        bool italic = false;
        model::canonicalize_font(name, bold, italic);
        CHECK(name == "STSong");
        CHECK(!bold);
    }

    // PageIR 基本计数与绘制顺序。
    {
        model::PageIR page;
        model::PathOp p;
        p.cmds.push_back(model::PathCmd{'M', 2, {1, 1, 0, 0, 0, 0}});
        p.fill = true;
        p.bbox[0] = 1;
        p.bbox[1] = 1;
        p.bbox[2] = 5;
        p.bbox[3] = 5;
        page.push_path(std::move(p));
        model::ImageOp img;
        img.format = "png";
        img.bytes = {1, 2, 3, 4};
        img.rect[0] = 0;
        img.rect[1] = 0;
        img.rect[2] = 10;
        img.rect[3] = 10;
        page.push_image(std::move(img));
        CHECK(page.z_order.size() == 2);
        CHECK(page.z_order[0].kind == model::OpKind::Path);
        CHECK(page.z_order[1].kind == model::OpKind::Image);
        CHECK(page.counts.paths == 1);
        CHECK(page.counts.images == 1);
        page.add_fallback(model::reason::kShading);
        page.add_fallback(model::reason::kShading);
        CHECK(page.fallback_reasons.size() == 1);
    }

    // P4 预算：捕获阶段达到图元上限后停止追加并标记 budget_exceeded。
    {
        model::PageIR page;
        page.op_limit = 2;
        for (int i = 0; i < 4; ++i) {
            model::PathOp p;
            p.fill = true;
            p.cmds.push_back(model::PathCmd{'M', 2, {0.0, 0.0, 0, 0, 0, 0}});
            p.cmds.push_back(model::PathCmd{'L', 2, {1.0 + i, 0.0, 0, 0, 0, 0}});
            p.cmds.push_back(model::PathCmd{'L', 2, {1.0 + i, 1.0, 0, 0, 0, 0}});
            p.bbox[0] = 0.0;
            p.bbox[1] = 0.0;
            p.bbox[2] = 1.0 + i;
            p.bbox[3] = 1.0;
            page.push_path(std::move(p));
        }
        CHECK(page.budget_exceeded);
        CHECK(page.operation_count() == 2);
        CHECK(page.counts.paths == 2);
        std::string error;
        CHECK(ofd::preflight_page(page, error));
    }

    // 报告 JSON 契约关键字段与字符串转义。
    {
        model::Report report;
        report.error_code = OFDIUM_OK;
        report.page_count = 1;
        report.selected_pages = 1;
        report.first_page = 1;
        report.last_page = 1;
        model::ReportPage rp;
        rp.index = 0;
        rp.source_page = 1;
        rp.mode = "vector";
        rp.scan_page = false;
        rp.objects.text = 2;
        rp.objects.paths = 3;
        rp.fonts.push_back(model::ReportFont{"Arial", "system_reference", false});
        rp.warnings.push_back(model::ReportWarning{"FONT_SYSTEM_REFERENCE", false, 0, "quote \" test"});
        report.pages.push_back(rp);
        report.warnings.push_back(model::ReportWarning{"FONT_SYSTEM_REFERENCE", true, 1, "quote \" test"});
        const std::string json = report::to_json(report);
        CHECK(json.find("\"schema\": \"ofdium.report/1\"") != std::string::npos);
        CHECK(json.find("\"name\": \"OFDium\"") != std::string::npos);
        CHECK(json.find("\"error\": \"OK\"") != std::string::npos);
        CHECK(json.find("\"pages_written\": 0") != std::string::npos);
        CHECK(json.find("quote \\\" test") != std::string::npos);
        CHECK(json.find("\"grade\": \"A\"") != std::string::npos);
        CHECK(json.find("\"grade_counts\": { \"A\": 1, \"B\": 0, \"C\": 0, \"D\": 0 }") != std::string::npos);
    }

    // 报告结构分级：B（降级告警）、C（整页光栅）、D（VECTOR_ONLY 失败页）。
    {
        model::Report report;
        model::ReportPage a;
        a.index = 0;
        a.source_page = 1;
        a.mode = "vector";
        a.warnings.push_back(model::ReportWarning{"FONT_SYSTEM_REFERENCE", false, 0, ""});
        model::ReportPage b;
        b.index = 1;
        b.source_page = 2;
        b.mode = "vector";
        b.warnings.push_back(model::ReportWarning{"COLOR_CONVERTED", false, 0, ""});
        model::ReportPage c;
        c.index = 2;
        c.source_page = 3;
        c.mode = "raster_fallback";
        c.fallback_reasons.push_back("PATTERN");
        model::ReportPage d;
        d.index = 3;
        d.source_page = 4;
        d.mode = "vector";
        d.fallback_reasons.push_back("SOFT_MASK");
        report.pages = {a, b, c, d};
        const std::string json = report::to_json(report);
        CHECK(json.find("\"grade\": \"A\"") != std::string::npos);
        CHECK(json.find("\"grade\": \"B\"") != std::string::npos);
        CHECK(json.find("\"grade\": \"C\"") != std::string::npos);
        CHECK(json.find("\"grade\": \"D\"") != std::string::npos);
        CHECK(json.find("\"grade_counts\": { \"A\": 1, \"B\": 1, \"C\": 1, \"D\": 1 }") != std::string::npos);
    }

    // AUTO 页级写出预检：非有限几何必须被捕获，供 planner 回滚并转整页回退。
    {
        model::PageIR bad;
        bad.width_mm = 100.0;
        bad.height_mm = 100.0;
        model::PathOp p;
        p.fill = true;
        p.cmds.push_back(model::PathCmd{'M', 2,
                                        {std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0, 0.0, 0.0, 0.0}});
        p.cmds.push_back(model::PathCmd{'L', 2, {10.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
        p.bbox[0] = 0.0;
        p.bbox[1] = 0.0;
        p.bbox[2] = 10.0;
        p.bbox[3] = 10.0;
        bad.push_path(std::move(p));
        std::string error;
        CHECK(!ofd::preflight_page(bad, error));
        CHECK(error.find("non-finite") != std::string::npos);

        model::PageIR good;
        good.width_mm = 100.0;
        good.height_mm = 100.0;
        model::PathOp q;
        q.fill = true;
        q.cmds.push_back(model::PathCmd{'M', 2, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
        q.cmds.push_back(model::PathCmd{'L', 2, {10.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
        q.cmds.push_back(model::PathCmd{'L', 2, {10.0, 10.0, 0.0, 0.0, 0.0, 0.0}});
        q.bbox[0] = 0.0;
        q.bbox[1] = 0.0;
        q.bbox[2] = 10.0;
        q.bbox[3] = 10.0;
        good.push_path(std::move(q));
        error.clear();
        CHECK(ofd::preflight_page(good, error));
    }

    // P3：CGTransform 连字（多字符 -> 单字形）与按绘制字形序列的 DeltaX。
    {
        auto font = std::make_shared<model::EmbeddedFont>();
        font->bytes = {1, 2, 3, 4};
        font->format = "ttf";
        font->postscript_name = "UnitFont";
        font->family = "UnitFont";

        model::PageIR page;
        page.width_mm = 100.0;
        page.height_mm = 100.0;
        model::TextOp t;
        t.embedded = font;
        t.size = 5.0;
        t.fill = true;
        t.color = model::Rgb{0, 0, 0};
        t.glyphs = {model::Glyph{42, 'f', 10.0, 20.0}, model::Glyph{-1, 'i', 10.0, 20.0},
                    model::Glyph{43, 'x', 15.0, 20.0}};
        t.clusters = {model::TextCluster{42, 0, 2}, model::TextCluster{43, 2, 1}};
        t.bbox[0] = 10.0;
        t.bbox[1] = 15.0;
        t.bbox[2] = 20.0;
        t.bbox[3] = 25.0;
        page.push_text(std::move(t));

        const ofd::WriteResult r = ofd::build_ofd({page}, "0123456789abcdef0123456789abcdef");
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        CHECK(xml.find("<ofd:CGTransform CodePosition=\"0\" CodeCount=\"2\" GlyphCount=\"1\">"
                       "<ofd:Glyphs>42</ofd:Glyphs></ofd:CGTransform>") != std::string::npos);
        CHECK(xml.find("<ofd:CGTransform CodePosition=\"2\" CodeCount=\"1\" GlyphCount=\"1\">"
                       "<ofd:Glyphs>43</ofd:Glyphs></ofd:CGTransform>") != std::string::npos);
        CHECK(xml.find(">fix</ofd:TextCode>") != std::string::npos);
        CHECK(xml.find("DeltaX=\"5\"") != std::string::npos);
        CHECK(xml.find("DeltaX=\"0") == std::string::npos);
    }
    {
        model::PageIR page;
        page.width_mm = 100.0;
        page.height_mm = 100.0;
        model::TextOp t;
        t.size = 5.0;
        t.fill = true;
        t.color = model::Rgb{0, 0, 0};
        t.glyphs = {model::Glyph{10, 'a', 10.0, 20.0}, model::Glyph{-1, 'b', 10.0, 20.0},
                    model::Glyph{11, 'c', 15.0, 20.0}};
        t.clusters = {model::TextCluster{10, 0, 2}, model::TextCluster{11, 2, 1}};
        t.bbox[0] = 10.0;
        t.bbox[1] = 15.0;
        t.bbox[2] = 20.0;
        t.bbox[3] = 25.0;
        page.push_text(std::move(t));
        const ofd::WriteResult r = ofd::build_ofd({page}, "0123456789abcdef0123456789abcdef");
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        // 系统引用字体（未内嵌）不写 CGTransform，避免把源字体 GID 用于环境字体。
        CHECK(xml.find("CGTransform") == std::string::npos);
    }
    {
        model::PageIR page;
        page.width_mm = 100.0;
        page.height_mm = 100.0;
        model::TextOp t;
        t.size = 5.0;
        t.fill = true;
        t.color = model::Rgb{0, 0, 0};
        t.glyphs = {model::Glyph{1, 'a', 10.0, 20.0}, model::Glyph{2, 'b', 15.0, 20.0},
                    model::Glyph{3, 'c', 20.0, 20.0}};
        t.bbox[0] = 10.0;
        t.bbox[1] = 15.0;
        t.bbox[2] = 25.0;
        t.bbox[3] = 25.0;
        page.push_text(std::move(t));
        const ofd::WriteResult r = ofd::build_ofd({page}, "0123456789abcdef0123456789abcdef");
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        CHECK(xml.find("CGTransform") == std::string::npos);
        CHECK(xml.find("DeltaX=\"5 5\"") != std::string::npos);
    }
    {
        // 镜像/反射文字：通过 TextObject CTM 的负 y 方向表达，不整页回退。
        model::PageIR page;
        page.width_mm = 100.0;
        page.height_mm = 100.0;
        model::TextOp t;
        t.size = 5.0;
        t.fill = true;
        t.mirrored = true;
        t.color = model::Rgb{0, 0, 0};
        t.glyphs = {model::Glyph{1, 'a', 10.0, 20.0}, model::Glyph{2, 'b', 15.0, 20.0}};
        t.clusters = {model::TextCluster{1, 0, 1}, model::TextCluster{2, 1, 1}};
        t.bbox[0] = 10.0;
        t.bbox[1] = 15.0;
        t.bbox[2] = 20.0;
        t.bbox[3] = 25.0;
        page.push_text(std::move(t));
        const ofd::WriteResult r = ofd::build_ofd({page}, "0123456789abcdef0123456789abcdef");
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        CHECK(xml.find("CTM=\"1 0 0 -1 ") != std::string::npos);
        CHECK(xml.find("DeltaX=\"5\"") != std::string::npos);
    }
    {
        // P5：元数据、书签 Outlines、链接注释 Annotations 与独立分页注释文件。
        model::PageIR p0;
        p0.width_mm = 100.0;
        p0.height_mm = 100.0;
        model::LinkAnnot uri_link;
        uri_link.rect[0] = 10.0;
        uri_link.rect[1] = 20.0;
        uri_link.rect[2] = 40.0;
        uri_link.rect[3] = 30.0;
        uri_link.has_uri = true;
        uri_link.uri = "https://example.com/?a=1&b=2";
        p0.links.push_back(uri_link);
        model::PageIR p1 = p0;
        p1.links.clear();
        model::LinkAnnot goto_link;
        goto_link.rect[0] = 5.0;
        goto_link.rect[1] = 5.0;
        goto_link.rect[2] = 25.0;
        goto_link.rect[3] = 15.0;
        goto_link.has_goto = true;
        goto_link.target_page = 0;
        p1.links.push_back(goto_link);

        model::DocumentExtras extras;
        extras.metadata.title = "T & <doc>";
        extras.metadata.author = "Author";
        extras.metadata.keywords = "one, two; three";
        extras.metadata.creation_date = "D:20240102030405+08'00'";
        extras.metadata.mod_date = "2024-06-07";
        model::OutlineNode ch;
        ch.title = "Chapter 1";
        ch.has_goto = true;
        ch.target_page = 0;
        model::OutlineNode ext;
        ext.title = "External";
        ext.has_uri = true;
        ext.uri = "https://example.com/?a=1&b=2";
        ch.children.push_back(ext);
        extras.outline.push_back(ch);

        const ofd::WriteResult r = ofd::build_ofd({p0, p1}, "0123456789abcdef0123456789abcdef", extras);
        CHECK(r.ok);
        std::string ofd_xml;
        CHECK(zip_entry(r.bytes, "OFD.xml", ofd_xml));
        CHECK(ofd_xml.find("<ofd:Title>T &amp; &lt;doc&gt;</ofd:Title>") != std::string::npos);
        CHECK(ofd_xml.find("<ofd:CreationDate>2024-01-02</ofd:CreationDate>") != std::string::npos);
        CHECK(ofd_xml.find("<ofd:ModDate>2024-06-07</ofd:ModDate>") != std::string::npos);
        CHECK(ofd_xml.find("<ofd:Keyword>one</ofd:Keyword><ofd:Keyword>two</ofd:Keyword><ofd:Keyword>three</ofd:Keyword>") !=
              std::string::npos);
        std::string doc_xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Document.xml", doc_xml));
        CHECK(doc_xml.find("<ofd:Outlines><ofd:OutlineElem Title=\"Chapter 1\">") != std::string::npos);
        CHECK(doc_xml.find("<ofd:OutlineElem Title=\"External\">") != std::string::npos);
        CHECK(doc_xml.find("<ofd:Annotations>Annotations.xml</ofd:Annotations>") != std::string::npos);
        std::string annots_xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Annotations.xml", annots_xml));
        CHECK(annots_xml.find("<ofd:FileLoc>Annotations/Page_0.xml</ofd:FileLoc>") != std::string::npos);
        std::string annot0;
        CHECK(zip_entry(r.bytes, "Doc_0/Annotations/Page_0.xml", annot0));
        CHECK(annot0.find("Type=\"Link\"") != std::string::npos);
        CHECK(annot0.find("<ofd:URI URI=\"https://example.com/?a=1&amp;b=2\"/>") != std::string::npos);
        std::string annot1;
        CHECK(zip_entry(r.bytes, "Doc_0/Annotations/Page_1.xml", annot1));
        CHECK(annot1.find("<ofd:Goto><ofd:Dest Type=\"Fit\" PageID=") != std::string::npos);
    }

    // S08：UTF-8 安全截断（不分配、不抛、不拆码点、非法字节替换、NUL 结尾）。
    {
        char buf[16];
        platform::copy_utf8_truncated(nullptr, sizeof(buf), "x");
        platform::copy_utf8_truncated(buf, 0, "x");
        platform::copy_utf8_truncated(buf, sizeof(buf), nullptr);
        CHECK(buf[0] == '\0');
        platform::copy_utf8_truncated(buf, sizeof(buf), "abcdef");
        CHECK(std::strcmp(buf, "abcdef") == 0);
        char one[1] = {'X'};
        platform::copy_utf8_truncated(one, 1, "abcdef");
        CHECK(one[0] == '\0');

        // "错误" 每个汉字 3 字节：cap=5 可用 4 字节，只能放下一个完整汉字，不能拆第二个码点。
        char tiny[5];
        platform::copy_utf8_truncated(tiny, sizeof(tiny), "错误信息");
        CHECK(std::string(tiny) == "错");
        CHECK(valid_utf8(tiny));
        // cap=2 可用 1 字节，放不下任何汉字 → 空串。
        char tiny2[2] = {'X', 'Y'};
        platform::copy_utf8_truncated(tiny2, sizeof(tiny2), "错误");
        CHECK(tiny2[0] == '\0');
        // 2 字节 UTF-8（é = C3 A9）：cap=3 可用 2 字节恰好放下一个。
        char latin[3];
        platform::copy_utf8_truncated(latin, sizeof(latin), "\xC3\xA9\xC3\xA9");
        CHECK(std::string(latin) == "\xC3\xA9");
        CHECK(valid_utf8(latin));

        char prefixed[10];
        platform::copy_utf8_truncated(prefixed, sizeof(prefixed), "err: ", "错误");
        CHECK(std::string(prefixed) == "err: 错");
        char prefixed_full[12];
        platform::copy_utf8_truncated(prefixed_full, sizeof(prefixed_full), "err: ", "错误");
        CHECK(std::string(prefixed_full) == "err: 错误");
        CHECK(valid_utf8(prefixed));
        // 非法字节逐个替换为 '?'，结果仍是合法 UTF-8。
        char invalid[8];
        platform::copy_utf8_truncated(invalid, sizeof(invalid), "\xFF\xFE" "ok");
        CHECK(std::string(invalid) == "??ok");
    }

    // S01/M07：Windows 路径规范化、可识别文件别名，以及 hash/临时文件所有权。
    {
        namespace fs = std::filesystem;
        const fs::path work = fs::current_path() / (L"ofdium_unit_paths_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        CHECK(!ec);

        const fs::path original = work / L"CaseFile.TXT";
        write_file_text(original, "path-alias");

        // 大小写、正反斜杠、相对路径、尾部空格/点。
        CHECK(platform::paths_refer_to_same_file(original.wstring(), (work / L"casefile.txt").wstring()));
        std::wstring slash = original.wstring();
        for (wchar_t& ch : slash) {
            if (ch == L'\\') ch = L'/';
        }
        CHECK(platform::paths_refer_to_same_file(original.wstring(), slash));
        CHECK(platform::paths_refer_to_same_file(original.wstring(), original.wstring() + L" "));
        CHECK(platform::paths_refer_to_same_file(original.wstring(), original.wstring() + L"."));
        CHECK(platform::paths_refer_to_same_file(original.wstring(), original.wstring() + L" . "));
        const fs::path other = work / L"Other.TXT";
        write_file_text(other, "other");
        CHECK(!platform::paths_refer_to_same_file(original.wstring(), other.wstring()));
        CHECK(!platform::paths_refer_to_same_file(original.wstring(), (work / L"missing.ofd").wstring()));
        // 不存在的路径：相对/绝对与尾部空格视为相同，便于在写盘前拒绝冲突。
        CHECK(platform::paths_refer_to_same_file((work / L"nofile.ofd").wstring(),
                                                 (work / L"nofile.ofd").wstring() + L" "));
        const fs::path rel_work = fs::relative(work, fs::current_path(), ec);
        if (!ec && !rel_work.empty()) {
            CHECK(platform::paths_refer_to_same_file(original.wstring(), (rel_work / L"CaseFile.TXT").wstring()));
        }

        // 8.3 短名别名（卷启用短名生成时）。
        const fs::path long_name = work / L"long_alias_file_name_for_short_path_test.pdf";
        write_file_text(long_name, "short-alias");
        wchar_t short_buf[MAX_PATH] = {};
        const DWORD short_len = GetShortPathNameW(long_name.c_str(), short_buf, MAX_PATH);
        if (short_len > 0 && short_len < MAX_PATH && std::wstring(short_buf) != long_name.wstring()) {
            CHECK(platform::paths_refer_to_same_file(long_name.wstring(), short_buf));
        }

        // NTFS 硬链接别名（同一卷+文件索引）。
        const fs::path hardlink = work / L"hardlink_alias.txt";
        if (CreateHardLinkW(hardlink.c_str(), original.c_str(), nullptr)) {
            CHECK(platform::paths_refer_to_same_file(original.wstring(), hardlink.wstring()));
        }

        // 符号链接别名（无权限/开发者模式关闭时跳过）。
        const fs::path symlink = work / L"symlink_alias.txt";
        if (CreateSymbolicLinkW(symlink.c_str(), original.c_str(), 2) != 0) {
            CHECK(platform::paths_refer_to_same_file(original.wstring(), symlink.wstring()));
        }

        // M07：hash_file 正常返回、错误路径返回 false；句柄在返回前关闭（可立即删除）。
        uint64_t h1 = 0;
        uint64_t h2 = 0;
        std::string hash_error;
        CHECK(platform::hash_file(original.wstring(), h1, h2, hash_error));
        uint64_t h1b = 0;
        uint64_t h2b = 0;
        CHECK(platform::hash_file(original.wstring(), h1b, h2b, hash_error));
        CHECK(h1 == h1b && h2 == h2b && h1 != 0);
        CHECK(!platform::hash_file((work / L"missing.pdf").wstring(), h1, h2, hash_error));
        CHECK(!hash_error.empty());

        // M07：write_file_atomic 只跳过已存在的他人临时文件，绝不删除它。
        const fs::path target = work / L"atomic.ofd";
        const fs::path foreign = work / (L"atomic.ofd.ofdium." + std::to_wstring(GetCurrentProcessId()) + L".1.tmp");
        write_file_text(foreign, "FOREIGN-TEMP");
        std::string write_error;
        CHECK(platform::write_file_atomic(target.wstring(), "hello", 5, write_error));
        CHECK(read_file_text(target) == "hello");
        CHECK(read_file_text(foreign) == "FOREIGN-TEMP");
        CHECK(count_ofdium_temps(work) == 1);  // 仅剩我们预置的他人临时文件
        fs::remove(foreign, ec);
        CHECK(!ec);

        // M07：AtomicFileWriter 同样不得删除他人临时文件；commit 原子替换并清理自身临时文件。
        const fs::path target2 = work / L"stream.ofd";
        const fs::path foreign2 = work / (L"stream.ofd.ofdium." + std::to_wstring(GetCurrentProcessId()) + L".1.tmp");
        write_file_text(foreign2, "FOREIGN-STREAM-TEMP");
        {
            platform::AtomicFileWriter writer;
            CHECK(writer.open(target2.wstring(), write_error));
            CHECK(writer.write("abc", 3, write_error));
            CHECK(writer.write("def", 3, write_error));
            CHECK(writer.bytes_written() == 6);
            CHECK(writer.commit(write_error));
        }
        CHECK(read_file_text(target2) == "abcdef");
        CHECK(read_file_text(foreign2) == "FOREIGN-STREAM-TEMP");
        CHECK(count_ofdium_temps(work) == 1);
        fs::remove(foreign2, ec);
        CHECK(!ec);

        // abort 保留已有目标文件，且不留下自身临时文件。
        const fs::path target3 = work / L"keep.ofd";
        write_file_text(target3, "OLD");
        {
            platform::AtomicFileWriter writer;
            CHECK(writer.open(target3.wstring(), write_error));
            CHECK(writer.write("NEW", 3, write_error));
            writer.abort();
        }
        CHECK(read_file_text(target3) == "OLD");
        CHECK(count_ofdium_temps(work) == 0);

        // 目标为目录时原子替换失败：返回 false，目标目录保持，临时文件被清理。
        const fs::path dir_target = work / L"dir_target.ofd";
        fs::create_directories(dir_target, ec);
        CHECK(!ec);
        write_error.clear();
        CHECK(!platform::write_file_atomic(dir_target.wstring(), "x", 1, write_error));
        CHECK(!write_error.empty());
        CHECK(fs::is_directory(dir_target));
        CHECK(count_ofdium_temps(work) == 0);

        // 已打开后重复 open 必须失败且不破坏状态。
        {
            platform::AtomicFileWriter writer;
            CHECK(writer.open((work / L"dup.ofd").wstring(), write_error));
            CHECK(!writer.open((work / L"dup2.ofd").wstring(), write_error));
            writer.abort();
        }
        CHECK(count_ofdium_temps(work) == 0);

        fs::remove_all(work, ec);
        CHECK(!ec);
    }


    // R-06：TextCode 转义（单次转义、空格/控制字符规范转义、非法 Unicode/XML 码点不输出原始非法字节）。
    {
        const std::vector<int> codepoints = {'&', '<',  '>',  '"',  '\'', ' ',  'A',  0x01,
                                             0x0B, 0x09, 0x0A, 0x0D, 0x4E2D, 0xD800, 0xDFFF, 0xFFFE,
                                             0xFFFF, 0xFFFD, 0x10FFFF, 0x110000, -1, 0, '\\', '0', '0', '2', '0'};
        const ofd::WriteResult r =
            ofd::build_ofd({make_codepoint_page(codepoints)}, "0123456789abcdef0123456789abcdef");
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        // XML 范围内的空格使用字符引用 &#x20;（表 45 仅要求空格转义）；
        // 非 XML 字符使用反斜杠四位十六进制；
        // 字面反斜杠后接 0020 输出为 \\005C0020，不能被误解码为空格；
        // CR 输出 \\000D 避免 XML 换行归一化；TAB/LF 保持字面量。
        const std::string expected =
            "&amp;&lt;&gt;\"'&#x20;A\\0001\\000B\t\n\\000D\xE4\xB8\xAD??\\FFFE\\FFFF?\xF4\x8F\xBF\xBF???\\005C0020";
        CHECK(xml.find(">" + expected + "</ofd:TextCode>") != std::string::npos);
        CHECK(xml.find("&amp;amp;") == std::string::npos);      // 只转义一次
        CHECK(xml.find("&amp;#x20;") == std::string::npos);     // 空格字符引用不得被二次转义
        CHECK(xml.find("A\\0020") == std::string::npos);        // 空格不得写成反斜杠序列
        CHECK(xml.find("\\005C0020") != std::string::npos);     // 字面反斜杠序列保持字面量
        CHECK(xml.find("\xEF\xBF\xBE") == std::string::npos);   // U+FFFE 不得原样写出
        CHECK(xml.find("\xEF\xBF\xBF") == std::string::npos);   // U+FFFF 不得原样写出
        CHECK(valid_utf8(xml));
    }

    // R-06：空格使用 &#x20; 后经 XML 解码仍为单个空格，字符数与 DeltaX 序列对齐。
    {
        const ofd::WriteResult r =
            ofd::build_ofd({make_codepoint_page({'A', ' ', 'B'})}, "0123456789abcdef0123456789abcdef");
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        CHECK(xml.find(">A&#x20;B</ofd:TextCode>") != std::string::npos);
        CHECK(xml.find("A\\0020B") == std::string::npos);
        CHECK(xml.find("A&#x20;") != std::string::npos);
        CHECK(xml.find("DeltaX=\"5 5\"") != std::string::npos);
    }

    // R-06：日期合法性（公历闰年/月日范围/年份）与非法 UTF-8/XML 字符清理。
    {
        struct DateCase {
            const char* raw;
            const char* expected;
        };
        const DateCase kDates[] = {
            {"D:20240102030405+08'00'", "2024-01-02"},
            {"D:20240102", "2024-01-02"},
            {"2024-06-07", "2024-06-07"},
            {"2024-02-29", "2024-02-29"},
            {"2000-02-29", "2000-02-29"},
            {"2024-06-07T12:00:00Z", "2024-06-07"},
            {"2024-13-01", nullptr},
            {"2024-00-10", nullptr},
            {"2024-02-30", nullptr},
            {"2023-02-29", nullptr},
            {"1900-02-29", nullptr},
            {"2024-04-31", nullptr},
            {"2024-06-00", nullptr},
            {"2024-06-32", nullptr},
            {"0000-01-01", nullptr},
            {"D:20241301", nullptr},
            {"D:20240230", nullptr},
            {"2024-1-01", nullptr},
            {"2024-01-01xyz", nullptr},
            {"", nullptr},
        };
        for (const DateCase& c : kDates) {
            model::DocumentExtras extras;
            extras.metadata.creation_date = c.raw;
            extras.metadata.mod_date = c.raw;
            const ofd::WriteResult r =
                ofd::build_ofd({make_simple_page()}, "0123456789abcdef0123456789abcdef", extras);
            CHECK(r.ok);
            std::string ofd_xml;
            CHECK(zip_entry(r.bytes, "OFD.xml", ofd_xml));
            if (c.expected != nullptr) {
                CHECK(ofd_xml.find(std::string("<ofd:CreationDate>") + c.expected + "</ofd:CreationDate>") !=
                      std::string::npos);
                CHECK(ofd_xml.find(std::string("<ofd:ModDate>") + c.expected + "</ofd:ModDate>") !=
                      std::string::npos);
            }
            else {
                CHECK(ofd_xml.find("CreationDate") == std::string::npos);
                CHECK(ofd_xml.find("ModDate") == std::string::npos);
            }
        }

        model::DocumentExtras extras;
        extras.metadata.title =
            std::string("A\x01") + "B\xFF\xFE" + "C\xEF\xBF\xBE" + "D\xC3\xA9" + "&<>\"'";
        extras.metadata.author = std::string("X") + "\xED\xA0\x80" + "Y";
        const ofd::WriteResult r =
            ofd::build_ofd({make_simple_page()}, "0123456789abcdef0123456789abcdef", extras);
        CHECK(r.ok);
        std::string ofd_xml;
        CHECK(zip_entry(r.bytes, "OFD.xml", ofd_xml));
        CHECK(ofd_xml.find("<ofd:Title>AB??CD\xC3\xA9&amp;&lt;&gt;&quot;&apos;</ofd:Title>") !=
              std::string::npos);
        CHECK(ofd_xml.find("<ofd:Author>X?Y</ofd:Author>") != std::string::npos);
        CHECK(valid_utf8(ofd_xml));
        CHECK(ofd_xml.find('\x01') == std::string::npos);
        CHECK(ofd_xml.find("\xEF\xBF\xBE") == std::string::npos);
    }

    // R-02：ZIP32 上限（名称长度、条目数、大小、偏移、归档总大小）边界与拒绝语义。
    {
        const std::string doc_id = "0123456789abcdef0123456789abcdef";
        const model::PageIR page = make_simple_page();
        const ofd::WriteResult base = ofd::build_ofd({page}, doc_id);
        CHECK(base.ok);
        CHECK(base.error_code == OFDIUM_OK);
        ZipSummary sum;
        CHECK(summarize_zip(base.bytes, sum));
        CHECK(sum.entries >= 2);
        CHECK(sum.max_name_len > 0);

        ofd::detail::Zip32Limits exact;
        exact.max_archive_size = sum.total_size;
        exact.max_entry_size = sum.max_entry_size;
        exact.max_offset = std::max<uint64_t>(sum.max_local_offset,
                                              std::max<uint32_t>(sum.cd_offset, sum.cd_size));
        exact.max_entries = sum.entries;
        exact.max_name_length = sum.max_name_len;
        const ofd::WriteResult at_limit =
            ofd::detail::build_ofd_with_limits({page}, doc_id, model::DocumentExtras{}, exact);
        CHECK(at_limit.ok);
        CHECK(at_limit.error_code == OFDIUM_OK);
        CHECK(at_limit.bytes == base.bytes);

        auto expect_limit_fail = [&](ofd::detail::Zip32Limits limits) {
            const ofd::WriteResult r =
                ofd::detail::build_ofd_with_limits({page}, doc_id, model::DocumentExtras{}, limits);
            CHECK(!r.ok);
            CHECK(r.bytes.empty());
            CHECK(r.error_code == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(!r.error.empty());
        };
        {
            auto lim = exact;
            --lim.max_archive_size;
            expect_limit_fail(lim);
        }
        {
            auto lim = exact;
            --lim.max_entry_size;
            expect_limit_fail(lim);
        }
        {
            auto lim = exact;
            --lim.max_offset;
            expect_limit_fail(lim);
        }
        {
            auto lim = exact;
            --lim.max_entries;
            expect_limit_fail(lim);
        }
        {
            auto lim = exact;
            --lim.max_name_length;
            expect_limit_fail(lim);
        }

        const ofd::detail::Zip32Limits def = ofd::detail::default_zip32_limits();
        CHECK(def.max_entries == 0xFFFEu);
        CHECK(def.max_name_length == 0xFFFFu);
        CHECK(def.max_entry_size == 0xFFFFFFFEull);
        CHECK(def.max_offset == 0xFFFFFFFEull);
        CHECK(def.max_archive_size == 0xFFFFFFFFull);

        // 名称长度真实边界：65535 字节接受，65536 字节拒绝（不生成损坏包）。
        {
            ofd::detail::ZipInputEntry entry;
            entry.name.assign(0xFFFF, 'a');
            entry.data = {'x'};
            const ofd::WriteResult ok =
                ofd::detail::build_zip_for_testing({entry}, ofd::detail::default_zip32_limits());
            CHECK(ok.ok);
            CHECK(ok.bytes.size() > 0xFFFF);
            ZipSummary zs;
            CHECK(summarize_zip(ok.bytes, zs));
            CHECK(zs.entries == 1);
            CHECK(zs.max_name_len == 0xFFFF);
            entry.name.push_back('a');
            const ofd::WriteResult bad =
                ofd::detail::build_zip_for_testing({entry}, ofd::detail::default_zip32_limits());
            CHECK(!bad.ok);
            CHECK(bad.bytes.empty());
            CHECK(bad.error_code == OFDIUM_ERR_UNSUPPORTED_FEATURE);
        }
        // 条目数与单条目大小上限注入边界。
        {
            ofd::detail::Zip32Limits small = ofd::detail::default_zip32_limits();
            std::vector<ofd::detail::ZipInputEntry> two(2);
            two[0].name = "a";
            two[0].data = {1};
            two[1].name = "b";
            two[1].data = {2};
            small.max_entries = 1;
            ofd::WriteResult r = ofd::detail::build_zip_for_testing(two, small);
            CHECK(!r.ok && r.bytes.empty() && r.error_code == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            small.max_entries = 2;
            r = ofd::detail::build_zip_for_testing(two, small);
            CHECK(r.ok);
            small.max_entry_size = 0;
            r = ofd::detail::build_zip_for_testing(two, small);
            CHECK(!r.ok && r.bytes.empty() && r.error_code == OFDIUM_ERR_UNSUPPORTED_FEATURE);
        }

        // 非有限几何：结构/内部错误归为 INTERNAL，不产出字节。
        model::PageIR bad_geom = make_simple_page();
        bad_geom.paths[0].cmds[0].p[0] = std::numeric_limits<double>::quiet_NaN();
        const ofd::WriteResult bad_r = ofd::build_ofd({bad_geom}, doc_id);
        CHECK(!bad_r.ok);
        CHECK(bad_r.bytes.empty());
        CHECK(bad_r.error_code == OFDIUM_ERR_INTERNAL);
        CHECK(bad_r.error.find("non-finite") != std::string::npos);
    }

    // StreamWriter：错误分类（ZIP32 上限=UNSUPPORTED_FEATURE、I/O=IO、内部=INTERNAL）、失败不提交、清理临时文件。
    {
        namespace fs = std::filesystem;
        const fs::path work = fs::current_path() / (L"ofdium_unit_writer_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        CHECK(!ec);
        const std::string doc_id = "0123456789abcdef0123456789abcdef";
        const model::PageIR page = make_simple_page();
        const ofd::WriteResult base = ofd::build_ofd({page}, doc_id);
        CHECK(base.ok);
        ZipSummary sum;
        CHECK(summarize_zip(base.bytes, sum));

        const fs::path target = work / L"stream.ofd";
        write_file_text(target, "OLD");

        // 正常路径：StreamWriter 与内存 build_ofd 字节一致。
        {
            ofd::StreamWriter w;
            std::string error;
            CHECK(w.begin(target.wstring(), doc_id, model::DocumentExtras{}, {}, error));
            CHECK(w.last_error_code() == OFDIUM_OK);
            CHECK(w.add_page(page, error));
            CHECK(w.last_error_code() == OFDIUM_OK);
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_OK);
            CHECK(size == sum.total_size);
            // D-54：流式与内存写出共用同一条目顺序，单页包逐字节一致。
            const std::vector<uint8_t> stream_bytes = read_file_bytes(target);
            ZipSummary stream_sum;
            CHECK(summarize_zip(stream_bytes, stream_sum));
            CHECK(stream_sum.total_size == size);
            CHECK(stream_bytes == base.bytes);
            // 提交成功后再次 finish 不得重复提交或改动已提交文件。
            std::vector<std::string> names2;
            uint64_t size2 = 0;
            std::string error2;
            CHECK(!w.finish(names2, size2, error2));
            CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
            CHECK(read_file_bytes(target) == stream_bytes);
        }
        CHECK(count_ofdium_temps(work) == 0);
        write_file_text(target, "OLD");

        // ZIP32 名称长度超限在 add_page 阶段拒绝：旧目标保留、无临时文件。
        {
            ofd::detail::Zip32Limits lim = ofd::detail::default_zip32_limits();
            lim.max_name_length = 4;
            ofd::StreamWriter w;
            std::string error;
            CHECK(ofd::detail::StreamWriterAccess::begin_with_limits(
                w, target.wstring(), doc_id, model::DocumentExtras{}, {}, lim, error));
            CHECK(!w.add_page(page, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            // 失败后再调用 abort/析构不得清空失败分类。
            w.abort();
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(read_file_text(target) == "OLD");
        }
        CHECK(count_ofdium_temps(work) == 0);

        // ZIP32 条目数超限在 finish 收尾阶段拒绝：不提交、旧目标保留。
        {
            ofd::detail::Zip32Limits lim = ofd::detail::default_zip32_limits();
            lim.max_entries = 1;
            ofd::StreamWriter w;
            std::string error;
            CHECK(ofd::detail::StreamWriterAccess::begin_with_limits(
                w, target.wstring(), doc_id, model::DocumentExtras{}, {}, lim, error));
            CHECK(w.add_page(page, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(!w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(read_file_text(target) == "OLD");
        }
        CHECK(count_ofdium_temps(work) == 0);

        // ZIP32 归档总大小超限：add_page 即拒绝。
        {
            ofd::detail::Zip32Limits lim = ofd::detail::default_zip32_limits();
            lim.max_archive_size = 16;
            ofd::StreamWriter w;
            std::string error;
            CHECK(ofd::detail::StreamWriterAccess::begin_with_limits(
                w, target.wstring(), doc_id, model::DocumentExtras{}, {}, lim, error));
            CHECK(!w.add_page(page, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(read_file_text(target) == "OLD");
        }
        CHECK(count_ofdium_temps(work) == 0);

        // 实际 I/O 失败：目标为目录时提交失败，返回 IO 且目录保持。
        {
            const fs::path dir_target = work / L"dir_target.ofd";
            CHECK(fs::create_directories(dir_target, ec));
            CHECK(!ec);
            ofd::StreamWriter w;
            std::string error;
            CHECK(w.begin(dir_target.wstring(), doc_id, model::DocumentExtras{}, {}, error));
            CHECK(w.add_page(page, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(!w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_IO);
            CHECK(fs::is_directory(dir_target));
        }
        CHECK(count_ofdium_temps(work) == 0);

        // begin 打开输出失败归为 IO；非有限几何归为 INTERNAL。
        {
            ofd::StreamWriter w;
            std::string error;
            CHECK(!w.begin((work / L"missing_dir" / L"out.ofd").wstring(), doc_id, model::DocumentExtras{}, {},
                           error));
            CHECK(w.last_error_code() == OFDIUM_ERR_IO);
        }
        {
            model::PageIR bad = make_simple_page();
            bad.paths[0].cmds[0].p[0] = std::numeric_limits<double>::quiet_NaN();
            ofd::StreamWriter w;
            std::string error;
            CHECK(w.begin(target.wstring(), doc_id, model::DocumentExtras{}, {}, error));
            CHECK(!w.add_page(bad, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
            CHECK(read_file_text(target) == "OLD");
        }
        CHECK(count_ofdium_temps(work) == 0);

        fs::remove_all(work, ec);
        CHECK(!ec);
    }

    // R-05：按实际字体资源判定子集化（同名字体可区分），子集回调不吞异常（含 OOM）。
    {
        namespace fs = std::filesystem;
        const fs::path work = fs::current_path() / (L"ofdium_unit_font_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        CHECK(!ec);
        const std::string doc_id = "0123456789abcdef0123456789abcdef";

        auto font_a = std::make_shared<model::EmbeddedFont>();
        font_a->bytes = {1, 2, 3};
        font_a->format = "ttf";
        font_a->postscript_name = "SameName";
        font_a->family = "SameName";
        auto font_b = std::make_shared<model::EmbeddedFont>();
        font_b->bytes = {4, 5, 6, 7};
        font_b->format = "ttf";
        font_b->postscript_name = "SameName";
        font_b->family = "SameName";

        model::PageIR page;
        page.width_mm = 100.0;
        page.height_mm = 100.0;
        model::TextOp ta;
        ta.size = 5.0;
        ta.fill = true;
        ta.color = model::Rgb{0, 0, 0};
        ta.embedded = font_a;
        ta.glyphs = {model::Glyph{1, 'A', 10.0, 20.0}};
        ta.bbox[0] = 10.0;
        ta.bbox[1] = 15.0;
        ta.bbox[2] = 15.0;
        ta.bbox[3] = 25.0;
        page.push_text(std::move(ta));
        model::TextOp tb;
        tb.size = 5.0;
        tb.fill = true;
        tb.color = model::Rgb{0, 0, 0};
        tb.embedded = font_b;
        tb.glyphs = {model::Glyph{2, 'B', 20.0, 20.0}};
        tb.bbox[0] = 20.0;
        tb.bbox[1] = 15.0;
        tb.bbox[2] = 25.0;
        tb.bbox[3] = 25.0;
        page.push_text(std::move(tb));

        const fs::path target = work / L"fonts.ofd";
        write_file_text(target, "OLD");
        {
            ofd::StreamWriter w;
            std::string error;
            ofd::FontSubsetFn subset_fn = [](const model::EmbeddedFont& font, const std::vector<int>&,
                                             std::vector<uint8_t>& out, std::string&) {
                if (font.bytes == std::vector<uint8_t>{1, 2, 3}) {
                    out = {9, 9};
                    return true;
                }
                return false;  // 正常返回 false：退回整字体
            };
            CHECK(w.begin(target.wstring(), doc_id, model::DocumentExtras{}, subset_fn, error));
            CHECK(w.add_page(page, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_OK);
            CHECK(w.font_was_subset(*font_a));
            CHECK(!w.font_was_subset(*font_b));
            // 同内容的不同对象按实际资源匹配，不被同名不同字节字体干扰。
            const model::EmbeddedFont copy_a = *font_a;
            const model::EmbeddedFont copy_b = *font_b;
            CHECK(w.font_was_subset(copy_a));
            CHECK(!w.font_was_subset(copy_b));
            // 旧 finish 名称列表保持兼容：两个同名资源中仅子集化的进入列表。
            CHECK(names.size() == 1);
            CHECK(!names.empty() && names[0] == "SameName");
            const std::vector<uint8_t> out_bytes = read_file_bytes(target);
            std::string fa;
            std::string fb;
            CHECK(zip_entry(out_bytes, "Doc_0/Res/font_0.ttf", fa));
            CHECK(zip_entry(out_bytes, "Doc_0/Res/font_1.ttf", fb));
            CHECK(fa == std::string("\x09\x09", 2));
            CHECK(fb == std::string("\x04\x05\x06\x07", 4));
        }
        CHECK(count_ofdium_temps(work) == 0);

        // 相同内容的独立对象复用同一资源：子集标志按资源判定。
        {
            auto font_copy = std::make_shared<model::EmbeddedFont>(*font_a);
            model::PageIR p2 = make_codepoint_page({'A'}, font_copy);
            const fs::path t2 = work / L"same_content.ofd";
            ofd::StreamWriter w;
            std::string error;
            ofd::FontSubsetFn subset_fn = [](const model::EmbeddedFont&, const std::vector<int>&,
                                             std::vector<uint8_t>& out, std::string&) {
                out = {8, 8};
                return true;
            };
            CHECK(w.begin(t2.wstring(), doc_id, model::DocumentExtras{}, subset_fn, error));
            CHECK(w.add_page(p2, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(w.finish(names, size, error));
            CHECK(w.font_was_subset(*font_copy));
        }

        // 子集回调抛 bad_alloc：不得吞掉或退回整字体；finish 重新抛出，旧目标保留、临时文件清理。
        {
            write_file_text(target, "OLD");
            model::PageIR p = make_codepoint_page({'A'}, font_a);
            ofd::StreamWriter w;
            std::string error;
            ofd::FontSubsetFn subset_fn = [](const model::EmbeddedFont&, const std::vector<int>&,
                                             std::vector<uint8_t>&, std::string&) -> bool {
                throw std::bad_alloc{};
            };
            CHECK(w.begin(target.wstring(), doc_id, model::DocumentExtras{}, subset_fn, error));
            CHECK(w.add_page(p, error));
            bool threw = false;
            try {
                std::vector<std::string> names;
                uint64_t size = 0;
                (void)w.finish(names, size, error);
            }
            catch (const std::bad_alloc&) {
                threw = true;
            }
            CHECK(threw);
            CHECK(read_file_text(target) == "OLD");
            CHECK(count_ofdium_temps(work) == 0);
            CHECK(!w.font_was_subset(*font_a));
        }

        // 子集回调抛其它异常：不吞为“退回整字体”，finish 返回 INTERNAL、不提交。
        {
            write_file_text(target, "OLD");
            model::PageIR p = make_codepoint_page({'A'}, font_a);
            ofd::StreamWriter w;
            std::string error;
            ofd::FontSubsetFn subset_fn = [](const model::EmbeddedFont&, const std::vector<int>&,
                                             std::vector<uint8_t>&, std::string&) -> bool {
                throw std::runtime_error("subset boom");
            };
            CHECK(w.begin(target.wstring(), doc_id, model::DocumentExtras{}, subset_fn, error));
            CHECK(w.add_page(p, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(!w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
            CHECK(error.find("subset boom") != std::string::npos);
            CHECK(read_file_text(target) == "OLD");
            CHECK(count_ofdium_temps(work) == 0);
        }

        fs::remove_all(work, ec);
        CHECK(!ec);
    }

    // D-53：共享裁剪节点按父索引非递归外到内展开；非法结构显式失败，不静默跳过。
    {
        const std::string doc_id = "0123456789abcdef0123456789abcdef";
        auto count_of = [](const std::string& s, const std::string& t) {
            size_t n = 0;
            size_t pos = 0;
            while ((pos = s.find(t, pos)) != std::string::npos) {
                ++n;
                pos += t.size();
            }
            return n;
        };

        // 共享父节点：0 为外层，1 的父为 0，2 的父为 1，3 的父为 0（兄弟分支）。
        model::PageIR page = make_simple_page();
        page.clip_sets.push_back(model::ClipNode{-1, make_rect_clip(0.0, 0.0, 50.0, 50.0, false)});
        page.clip_sets.push_back(model::ClipNode{0, make_rect_clip(5.0, 5.0, 30.0, 30.0, true)});
        page.clip_sets.push_back(model::ClipNode{1, make_rect_clip(10.0, 10.0, 10.0, 10.0, false)});
        page.clip_sets.push_back(model::ClipNode{0, make_rect_clip(1.0, 1.0, 20.0, 20.0, false)});
        page.paths[0].clip_set = 2;
        model::PathOp second = page.paths[0];
        second.clip_set = 3;
        page.push_path(std::move(second));

        const ofd::WriteResult r = ofd::build_ofd({page}, doc_id);
        CHECK(r.ok);
        std::string xml;
        CHECK(zip_entry(r.bytes, "Doc_0/Pages/Page_0/Content.xml", xml));
        CHECK(xml.find("<ofd:Clips TransFlag=\"false\">") != std::string::npos);
        const size_t p50 = xml.find("Boundary=\"0 0 50 50\"");
        const size_t p30 = xml.find("Boundary=\"0 0 30 30\"");
        const size_t p10 = xml.find("Boundary=\"0 0 10 10\"");
        const size_t p20 = xml.find("Boundary=\"0 0 20 20\"");
        CHECK(p50 != std::string::npos && p30 != std::string::npos && p10 != std::string::npos &&
              p20 != std::string::npos);
        CHECK(p50 < p30 && p30 < p10);  // 外层 -> 内层
        CHECK(p50 < p20);               // 兄弟分支只展开 0 -> 3
        CHECK(count_of(xml, "<ofd:Clip>") == 5);
        CHECK(count_of(xml, "Boundary=\"0 0 50 50\"") == 2);
        CHECK(count_of(xml, "Boundary=\"0 0 30 30\"") == 1);
        CHECK(count_of(xml, "Boundary=\"0 0 10 10\"") == 1);
        CHECK(count_of(xml, "Boundary=\"0 0 20 20\"") == 1);
        CHECK(count_of(xml, "Rule=\"Even-Odd\"") == 1);

        // 深链必须迭代展开：12000 层父索引严格递减，不应触发递归栈溢出。
        {
            model::PageIR deep = make_simple_page();
            const int depth = 12000;
            deep.clip_sets.resize(static_cast<size_t>(depth));
            for (int i = 0; i < depth; ++i) {
                model::ClipNode& node = deep.clip_sets[static_cast<size_t>(i)];
                node.parent = (i == 0) ? -1 : i - 1;
                const double w = 20000.0 - static_cast<double>(i);
                node.path.bbox[0] = 0.0;
                node.path.bbox[1] = 0.0;
                node.path.bbox[2] = w;
                node.path.bbox[3] = 10.0;
                node.path.cmds.push_back(model::PathCmd{'M', 2, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0}});
            }
            deep.paths[0].clip_set = depth - 1;
            const ofd::WriteResult dr = ofd::build_ofd({deep}, doc_id);
            CHECK(dr.ok);
            std::string deep_xml;
            CHECK(zip_entry(dr.bytes, "Doc_0/Pages/Page_0/Content.xml", deep_xml));
            CHECK(count_of(deep_xml, "<ofd:Clip>") == static_cast<size_t>(depth));
            const size_t outer_pos = deep_xml.find("Boundary=\"0 0 20000 10\"");
            const size_t inner_pos = deep_xml.find("Boundary=\"0 0 8001 10\"");
            CHECK(outer_pos != std::string::npos && inner_pos != std::string::npos);
            CHECK(outer_pos < inner_pos);
        }

        // 非法裁剪索引/父索引/退化或非有限路径：预检与 build_ofd 都必须显式失败。
        auto expect_invalid_clip = [&](const model::PageIR& bad) {
            std::string err;
            CHECK(!ofd::preflight_page(bad, err));
            CHECK(!err.empty());
            CHECK(err.find("clip") != std::string::npos);
            const ofd::WriteResult br = ofd::build_ofd({bad}, doc_id);
            CHECK(!br.ok);
            CHECK(br.bytes.empty());
            CHECK(br.error_code == OFDIUM_ERR_INTERNAL);
            CHECK(br.error.find("clip") != std::string::npos);
        };
        {
            model::PageIR bad = make_simple_page();
            bad.paths[0].clip_set = -2;
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            bad.paths[0].clip_set = 0;  // 没有任何裁剪节点即越界
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            bad.clip_sets.push_back(model::ClipNode{-1, make_rect_clip(0.0, 0.0, 10.0, 10.0, false)});
            bad.paths[0].clip_set = 1;
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            bad.clip_sets.push_back(model::ClipNode{0, make_rect_clip(0.0, 0.0, 10.0, 10.0, false)});
            bad.paths[0].clip_set = 0;  // parent == 自身
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            bad.clip_sets.push_back(model::ClipNode{1, make_rect_clip(0.0, 0.0, 10.0, 10.0, false)});
            bad.clip_sets.push_back(model::ClipNode{-1, make_rect_clip(0.0, 0.0, 20.0, 20.0, false)});
            bad.paths[0].clip_set = 1;  // 未引用的非法节点也不得静默忽略
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            bad.clip_sets.push_back(model::ClipNode{-2, make_rect_clip(0.0, 0.0, 10.0, 10.0, false)});
            bad.paths[0].clip_set = 0;
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            model::ClipPath cp = make_rect_clip(0.0, 0.0, 10.0, 10.0, false);
            cp.cmds.clear();
            bad.clip_sets.push_back(model::ClipNode{-1, std::move(cp)});
            bad.paths[0].clip_set = 0;
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            model::ClipPath cp = make_rect_clip(0.0, 0.0, 10.0, 10.0, false);
            cp.bbox[2] = cp.bbox[0];  // 零面积退化
            bad.clip_sets.push_back(model::ClipNode{-1, std::move(cp)});
            bad.paths[0].clip_set = 0;
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            model::ClipPath cp = make_rect_clip(0.0, 0.0, 10.0, 10.0, false);
            cp.bbox[2] = std::numeric_limits<double>::quiet_NaN();
            bad.clip_sets.push_back(model::ClipNode{-1, std::move(cp)});
            bad.paths[0].clip_set = 0;
            expect_invalid_clip(bad);
        }
        {
            model::PageIR bad = make_simple_page();
            model::ClipPath cp = make_rect_clip(0.0, 0.0, 10.0, 10.0, false);
            cp.cmds[1].p[0] = std::numeric_limits<double>::infinity();
            bad.clip_sets.push_back(model::ClipNode{-1, std::move(cp)});
            bad.paths[0].clip_set = 0;
            expect_invalid_clip(bad);
        }
    }

    // D-54：内存与流式 ZIP 共用确定性条目次序；多页（12 页）含图片/字体/注释，逐字节一致。
    {
        namespace fs = std::filesystem;
        const fs::path work = fs::current_path() / (L"ofdium_unit_order_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        CHECK(!ec);
        const std::string doc_id = "0123456789abcdef0123456789abcdef";
        auto font = std::make_shared<model::EmbeddedFont>();
        font->bytes = {1, 2, 3, 4, 5, 6, 7, 8};
        font->format = "ttf";
        font->postscript_name = "OrderFont";
        font->family = "OrderFont";
        std::vector<model::PageIR> pages;
        for (int i = 0; i < 12; ++i) {
            pages.push_back(make_resource_page(i, font, "https://example.com"));
        }
        model::DocumentExtras extras;
        extras.metadata.title = "Order Test";
        model::OutlineNode node;
        node.title = "Start";
        node.has_goto = true;
        node.target_page = 0;
        extras.outline.push_back(node);

        const ofd::WriteResult memory = ofd::build_ofd(pages, doc_id, extras);
        CHECK(memory.ok);
        const std::vector<std::string> expected = {
            "OFD.xml",
            "Doc_0/Document.xml",
            "Doc_0/Annotations.xml",
            "Doc_0/Annotations/Page_0.xml",
            "Doc_0/Annotations/Page_2.xml",
            "Doc_0/Annotations/Page_11.xml",
            "Doc_0/PublicRes.xml",
            "Doc_0/DocumentRes.xml",
            "Doc_0/Pages/Page_0/Content.xml",
            "Doc_0/Pages/Page_1/Content.xml",
            "Doc_0/Pages/Page_2/Content.xml",
            "Doc_0/Pages/Page_3/Content.xml",
            "Doc_0/Pages/Page_4/Content.xml",
            "Doc_0/Pages/Page_5/Content.xml",
            "Doc_0/Pages/Page_6/Content.xml",
            "Doc_0/Pages/Page_7/Content.xml",
            "Doc_0/Pages/Page_8/Content.xml",
            "Doc_0/Pages/Page_9/Content.xml",
            "Doc_0/Pages/Page_10/Content.xml",
            "Doc_0/Pages/Page_11/Content.xml",
            "Doc_0/Res/image_0.png",
            "Doc_0/Res/image_1.png",
            "Doc_0/Res/font_0.ttf",
        };
        CHECK(zip_entry_names(memory.bytes) == expected);
        ZipSummary memory_sum;
        CHECK(summarize_zip(memory.bytes, memory_sum));

        const fs::path target = work / L"order.ofd";
        {
            ofd::StreamWriter w;
            std::string error;
            CHECK(w.begin(target.wstring(), doc_id, extras, {}, error));
            for (const model::PageIR& p : pages) CHECK(w.add_page(p, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_OK);
            CHECK(names.empty());
            const std::vector<uint8_t> stream_bytes = read_file_bytes(target);
            CHECK(stream_bytes.size() == size);
            CHECK(stream_bytes == memory.bytes);
            CHECK(zip_entry_names(stream_bytes) == expected);
        }
        CHECK(count_ofdium_temps(work) == 0);
        fs::remove_all(work, ec);
        CHECK(!ec);
    }

    // 流式压缩直接写 spool：不可压缩回退 stored、跨块压缩成功均与内存 ZIP 字节一致。
    {
        namespace fs = std::filesystem;
        const fs::path work = fs::current_path() / (L"ofdium_unit_deflate_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        CHECK(!ec);
        const std::string doc_id = "0123456789abcdef0123456789abcdef";

        std::vector<uint8_t> random_bytes(100000);
        uint32_t state = 0x12345678u;
        for (uint8_t& b : random_bytes) {
            state = state * 1664525u + 1013904223u;
            b = static_cast<uint8_t>(state >> 24);
        }
        std::vector<uint8_t> repeated(100000, static_cast<uint8_t>('A'));
        std::vector<uint8_t> mixed(400000, 0);
        for (size_t i = 0; i < random_bytes.size(); ++i) mixed[i] = random_bytes[i];

        auto make_font = [](const char* name, std::vector<uint8_t> bytes) {
            auto f = std::make_shared<model::EmbeddedFont>();
            f->bytes = std::move(bytes);
            f->format = "ttf";
            f->postscript_name = name;
            f->family = name;
            return f;
        };
        auto font_random = make_font("BigRandom", std::move(random_bytes));
        auto font_repeat = make_font("BigRepeat", std::move(repeated));
        auto font_mixed = make_font("BigMixed", std::move(mixed));

        model::PageIR page;
        page.width_mm = 100.0;
        page.height_mm = 100.0;
        const std::shared_ptr<const model::EmbeddedFont> fonts[3] = {font_random, font_repeat, font_mixed};
        for (int i = 0; i < 3; ++i) {
            model::TextOp t;
            t.size = 5.0;
            t.fill = true;
            t.color = model::Rgb{0, 0, 0};
            t.embedded = fonts[i];
            t.glyphs = {model::Glyph{1, 'A', 10.0 + 10.0 * i, 20.0}};
            t.bbox[0] = 10.0 + 10.0 * i;
            t.bbox[1] = 15.0;
            t.bbox[2] = 20.0 + 10.0 * i;
            t.bbox[3] = 25.0;
            page.push_text(std::move(t));
        }

        const ofd::WriteResult memory = ofd::build_ofd({page}, doc_id);
        CHECK(memory.ok);
        const fs::path target = work / L"deflate.ofd";
        {
            ofd::StreamWriter w;
            std::string error;
            CHECK(w.begin(target.wstring(), doc_id, model::DocumentExtras{}, {}, error));
            CHECK(w.add_page(page, error));
            std::vector<std::string> names;
            uint64_t size = 0;
            CHECK(w.finish(names, size, error));
            const std::vector<uint8_t> stream_bytes = read_file_bytes(target);
            CHECK(stream_bytes.size() == size);
            CHECK(stream_bytes == memory.bytes);
            uint16_t method = 0;
            uint32_t csize = 0;
            uint32_t usize = 0;
            CHECK(zip_entry_meta(stream_bytes, "Doc_0/Res/font_0.ttf", method, csize, usize));
            CHECK(method == 0 && csize == usize && usize == 100000);
            CHECK(zip_entry_meta(stream_bytes, "Doc_0/Res/font_1.ttf", method, csize, usize));
            CHECK(method == 8 && csize < usize && usize == 100000);
            CHECK(zip_entry_meta(stream_bytes, "Doc_0/Res/font_2.ttf", method, csize, usize));
            CHECK(method == 8 && csize < usize && csize > 65536 && usize == 400000);
        }
        CHECK(count_ofdium_temps(work) == 0);
        fs::remove_all(work, ec);
        CHECK(!ec);
    }

    // D-54：StreamWriter 复用彻底隔离资源/错误/临时文件；last_error_code 保留到下次 begin。
    {
        namespace fs = std::filesystem;
        const fs::path work = fs::current_path() / (L"ofdium_unit_reuse_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        CHECK(!ec);
        const std::string doc_id_a = "0123456789abcdef0123456789abcdef";
        const std::string doc_id_b = "fedcba9876543210fedcba9876543210";
        auto font = std::make_shared<model::EmbeddedFont>();
        font->bytes = {1, 2, 3, 4};
        font->format = "ttf";
        font->postscript_name = "ReuseFont";
        font->family = "ReuseFont";
        const model::PageIR rich = make_resource_page(0, font, "https://example.com");
        const model::PageIR simple = make_simple_page();
        const model::DocumentExtras empty_extras;
        const ofd::WriteResult simple_ref = ofd::build_ofd({simple}, doc_id_b, empty_extras);
        CHECK(simple_ref.ok);
        ofd::FontSubsetFn subset_ok = [](const model::EmbeddedFont&, const std::vector<int>&,
                                         std::vector<uint8_t>& out, std::string&) {
            out = {9, 9, 9};
            return true;
        };
        const fs::path target = work / L"reuse.ofd";
        const fs::path simple_target = work / L"simple.ofd";
        ofd::StreamWriter w;
        std::string error;

        // 1) 成功：子集化 + 图片 + 链接注释 + 字体。
        CHECK(w.begin(target.wstring(), doc_id_a, empty_extras, subset_ok, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(w.add_page(rich, error));
        std::vector<std::string> names;
        uint64_t size = 0;
        CHECK(w.finish(names, size, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(w.font_was_subset(*font));
        CHECK(names.size() == 1 && names[0] == "ReuseFont");
        const std::vector<uint8_t> first_bytes = read_file_bytes(target);
        CHECK(first_bytes.size() == size);

        // 2) 成功后直接重开：新文档不残留旧资源/注释/字体/子集回调结果。
        CHECK(w.begin(simple_target.wstring(), doc_id_b, empty_extras, {}, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(!w.font_was_subset(*font));
        CHECK(w.add_page(simple, error));
        names = {"stale-name"};
        size = 12345;
        CHECK(w.finish(names, size, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(names.empty());
        CHECK(size == simple_ref.bytes.size());
        CHECK(read_file_bytes(simple_target) == simple_ref.bytes);
        CHECK(read_file_bytes(target) == first_bytes);

        // 3) 活动期间 abort：旧目标保留、临时文件清理、无残留字体状态。
        write_file_text(simple_target, "OLD-SIMPLE");
        CHECK(w.begin(simple_target.wstring(), doc_id_a, empty_extras, subset_ok, error));
        CHECK(w.add_page(rich, error));
        w.abort();
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(read_file_text(simple_target) == "OLD-SIMPLE");
        CHECK(!w.font_was_subset(*font));
        CHECK(count_ofdium_temps(work) == 0);
        error.clear();
        CHECK(!w.add_page(simple, error));
        CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
        error.clear();
        CHECK(!w.finish(names, size, error));
        CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);  // 非活动调用不覆盖已有失败分类
        CHECK(w.begin(simple_target.wstring(), doc_id_b, empty_extras, {}, error));
        CHECK(w.last_error_code() == OFDIUM_OK);  // 重开清零
        CHECK(w.add_page(simple, error));
        names.clear();
        size = 0;
        CHECK(w.finish(names, size, error));
        CHECK(read_file_bytes(simple_target) == simple_ref.bytes);

        // 4) add_page 裁剪非法失败：分类保留到重开，旧目标不动、无临时文件。
        write_file_text(simple_target, "OLD-FAIL");
        model::PageIR bad_clip = make_simple_page();
        bad_clip.clip_sets.push_back(model::ClipNode{-1, make_rect_clip(0.0, 0.0, 10.0, 10.0, false)});
        bad_clip.clip_sets.push_back(model::ClipNode{1, make_rect_clip(0.0, 0.0, 5.0, 5.0, false)});
        bad_clip.paths[0].clip_set = 1;
        CHECK(w.begin(simple_target.wstring(), doc_id_a, empty_extras, subset_ok, error));
        CHECK(!w.add_page(bad_clip, error));
        CHECK(error.find("clip") != std::string::npos);
        CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
        w.abort();
        CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
        CHECK(!w.finish(names, size, error));
        CHECK(w.last_error_code() == OFDIUM_ERR_INTERNAL);
        CHECK(read_file_text(simple_target) == "OLD-FAIL");
        CHECK(count_ofdium_temps(work) == 0);
        CHECK(w.begin(simple_target.wstring(), doc_id_b, empty_extras, {}, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(w.add_page(simple, error));
        names.clear();
        size = 0;
        CHECK(w.finish(names, size, error));
        CHECK(read_file_bytes(simple_target) == simple_ref.bytes);

        // 5) ZIP32 上限失败后重开：分类保留、旧目标不动；新 begin 恢复默认上限并成功。
        {
            ofd::detail::Zip32Limits lim = ofd::detail::default_zip32_limits();
            lim.max_entries = 1;
            CHECK(ofd::detail::StreamWriterAccess::begin_with_limits(
                w, simple_target.wstring(), doc_id_a, empty_extras, {}, lim, error));
            CHECK(w.add_page(simple, error));
            names.clear();
            size = 0;
            CHECK(!w.finish(names, size, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            w.abort();
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(!w.add_page(simple, error));
            CHECK(w.last_error_code() == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(w.begin(simple_target.wstring(), doc_id_b, empty_extras, {}, error));
            CHECK(w.last_error_code() == OFDIUM_OK);
            CHECK(w.add_page(simple, error));
            names.clear();
            size = 0;
            CHECK(w.finish(names, size, error));
            CHECK(read_file_bytes(simple_target) == simple_ref.bytes);
        }

        // 6) begin 打开失败（IO）保留到重开；成功后恢复。
        error.clear();
        CHECK(!w.begin((work / L"missing_dir" / L"out.ofd").wstring(), doc_id_a, empty_extras, {}, error));
        CHECK(w.last_error_code() == OFDIUM_ERR_IO);
        w.abort();
        CHECK(w.last_error_code() == OFDIUM_ERR_IO);
        CHECK(w.begin(simple_target.wstring(), doc_id_b, empty_extras, {}, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(w.add_page(simple, error));
        names.clear();
        size = 0;
        CHECK(w.finish(names, size, error));
        CHECK(read_file_bytes(simple_target) == simple_ref.bytes);

        // 7) 活动期间再次 begin：放弃旧临时输出，旧目标保持原状，新输出只含新页。
        const fs::path abandoned = work / L"abandoned.ofd";
        write_file_text(abandoned, "KEEP-ABANDONED");
        CHECK(w.begin(abandoned.wstring(), doc_id_a, empty_extras, subset_ok, error));
        CHECK(w.add_page(rich, error));
        CHECK(w.begin(simple_target.wstring(), doc_id_b, empty_extras, {}, error));
        CHECK(w.last_error_code() == OFDIUM_OK);
        CHECK(read_file_text(abandoned) == "KEEP-ABANDONED");
        CHECK(w.add_page(simple, error));
        names.clear();
        size = 0;
        CHECK(w.finish(names, size, error));
        CHECK(read_file_bytes(simple_target) == simple_ref.bytes);
        CHECK(read_file_text(abandoned) == "KEEP-ABANDONED");
        CHECK(count_ofdium_temps(work) == 0);

        // 8) 析构等价于 abort：活动临时文件清理，已有目标保留。
        const fs::path dtor_target = work / L"dtor.ofd";
        write_file_text(dtor_target, "KEEP-DTOR");
        {
            ofd::StreamWriter temp_writer;
            std::string e2;
            CHECK(temp_writer.begin(dtor_target.wstring(), doc_id_a, empty_extras, {}, e2));
            CHECK(temp_writer.add_page(simple, e2));
            CHECK(count_ofdium_temps(work) >= 1);
        }
        CHECK(read_file_text(dtor_target) == "KEEP-DTOR");
        CHECK(count_ofdium_temps(work) == 0);

        fs::remove_all(work, ec);
        CHECK(!ec);
    }

    // D-56：1-bit 灰度 PNG 编码器（纯 C++/zlib，不依赖 MuPDF）。
    {
        using namespace ofdium::engine::detail;
        auto read_be32 = [](const uint8_t* p) -> uint32_t {
            return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                   (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
        };
        auto parse_png = [&](const std::vector<uint8_t>& png, uint32_t& w, uint32_t& h, std::vector<uint8_t>& idat) {
            static const uint8_t sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
            if (png.size() < 8 || std::memcmp(png.data(), sig, 8) != 0) return false;
            size_t pos = 8;
            bool saw_ihdr = false, saw_iend = false;
            while (pos + 12 <= png.size()) {
                const uint32_t len = read_be32(png.data() + pos);
                if (len > png.size() - pos - 12) return false;
                const uint8_t* type = png.data() + pos + 4;
                const uint8_t* data = png.data() + pos + 8;
                const uint32_t crc = read_be32(data + len);
                const uLong expect = ::crc32(::crc32(0L, Z_NULL, 0), type, 4u + len);
                if (crc != static_cast<uint32_t>(expect)) return false;
                if (std::memcmp(type, "IHDR", 4) == 0) {
                    if (len != 13) return false;
                    w = read_be32(data);
                    h = read_be32(data + 4);
                    if (data[8] != 1 || data[9] != 0 || data[10] != 0 || data[11] != 0 || data[12] != 0) return false;
                    saw_ihdr = true;
                }
                else if (std::memcmp(type, "IDAT", 4) == 0) {
                    idat.insert(idat.end(), data, data + len);
                }
                else if (std::memcmp(type, "IEND", 4) == 0) {
                    if (len != 0) return false;
                    saw_iend = true;
                }
                pos += 12 + len;
            }
            return saw_ihdr && saw_iend && pos == png.size() && !idat.empty();
        };
        auto decode_raw = [](const std::vector<uint8_t>& idat, size_t raw_size, std::vector<uint8_t>& raw) {
            raw.assign(raw_size, 0);
            uLongf dest_len = static_cast<uLongf>(raw.size());
            return ::uncompress(raw.data(), &dest_len, idat.data(), static_cast<uLong>(idat.size())) == Z_OK &&
                   static_cast<size_t>(dest_len) == raw_size;
        };

        // 宽度 9（非 8 倍数），末字节高 1 位有效、其余填充位必须清零。
        const uint8_t rows[4] = {0xAA, 0xFF, 0xD5, 0x80};
        std::vector<uint8_t> png;
        CHECK(encode_gray1_png(9, 2, rows, 2, false, png));
        uint32_t pw = 0, ph = 0;
        std::vector<uint8_t> idat;
        CHECK(parse_png(png, pw, ph, idat));
        CHECK(pw == 9 && ph == 2);
        std::vector<uint8_t> raw;
        CHECK(decode_raw(idat, 6, raw));
        const std::vector<uint8_t> expect_raw = {0, 0xAA, 0x80, 0, 0xD5, 0x80};
        CHECK(raw == expect_raw);

        // 反色（index 0=白、1=黑）并再次验证填充位清零。
        CHECK(encode_gray1_png(9, 2, rows, 2, true, png));
        idat.clear();
        CHECK(parse_png(png, pw, ph, idat));
        CHECK(pw == 9 && ph == 2);
        CHECK(decode_raw(idat, 6, raw));
        const std::vector<uint8_t> expect_inv = {0, 0x55, 0x00, 0, 0x2A, 0x00};
        CHECK(raw == expect_inv);

        // 宽度为 8 的整数倍：全部 8 位置均有效，反色逐位取反。
        const uint8_t row8[1] = {0xA5};
        CHECK(encode_gray1_png(8, 1, row8, 1, true, png));
        idat.clear();
        CHECK(parse_png(png, pw, ph, idat));
        CHECK(pw == 8 && ph == 1);
        CHECK(decode_raw(idat, 2, raw));
        CHECK(raw.size() == 2 && raw[0] == 0 && raw[1] == 0x5A);

        // 非法参数显式失败且不产出字节。
        CHECK(!encode_gray1_png(0, 1, row8, 1, false, png));
        CHECK(png.empty());
        CHECK(!encode_gray1_png(8, 0, row8, 1, false, png));
        CHECK(!encode_gray1_png(8, 1, nullptr, 1, false, png));
        CHECK(!encode_gray1_png(8, 1, row8, 2, false, png));
    }

    // D-55：OFD DocInfo CreatorVersion 使用公开头版本宏（单一来源，不硬编码版本号）。
    {
        model::DocumentExtras extras;
        extras.metadata.title = "version";
        const ofd::WriteResult r = ofd::build_ofd({make_simple_page()}, "0123456789abcdef0123456789abcdef", extras);
        CHECK(r.ok);
        std::string ofd_xml;
        CHECK(zip_entry(r.bytes, "OFD.xml", ofd_xml));
        CHECK(ofd_xml.find("<ofd:Creator>OFDium</ofd:Creator><ofd:CreatorVersion>" +
                           std::string(OFDIUM_VERSION_STRING) + "</ofd:CreatorVersion>") != std::string::npos);
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d unit check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("unit tests passed\n");
    return 0;
}
