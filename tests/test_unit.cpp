#include "model.h"
#include "ofd_writer.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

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

    if (g_failures != 0) {
        std::fprintf(stderr, "%d unit check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("unit tests passed\n");
    return 0;
}
