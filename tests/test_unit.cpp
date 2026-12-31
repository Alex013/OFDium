#include "model.h"
#include "ofd_writer.h"

#include <zlib.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace {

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

    if (g_failures != 0) {
        std::fprintf(stderr, "%d unit check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("unit tests passed\n");
    return 0;
}
