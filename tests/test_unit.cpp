#include "model.h"

#include <cstdio>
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
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d unit check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("unit tests passed\n");
    return 0;
}
