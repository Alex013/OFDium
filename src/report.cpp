#include "model.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <sstream>

namespace ofdium::report {

namespace {

std::string json_escape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (const unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                }
                else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

const char* error_name(ofdium_error_code code)
{
    switch (code) {
        case OFDIUM_OK: return "OK";
        case OFDIUM_ERR_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case OFDIUM_ERR_IO: return "IO";
        case OFDIUM_ERR_OPEN_PDF: return "OPEN_PDF";
        case OFDIUM_ERR_PASSWORD_REQUIRED: return "PASSWORD_REQUIRED";
        case OFDIUM_ERR_WRONG_PASSWORD: return "WRONG_PASSWORD";
        case OFDIUM_ERR_UNSUPPORTED_INPUT: return "UNSUPPORTED_INPUT";
        case OFDIUM_ERR_UNSUPPORTED_FEATURE: return "UNSUPPORTED_FEATURE";
        case OFDIUM_ERR_CANCELLED: return "CANCELLED";
        case OFDIUM_ERR_BUDGET_EXCEEDED: return "BUDGET_EXCEEDED";
        case OFDIUM_ERR_OUT_OF_MEMORY: return "OUT_OF_MEMORY";
        case OFDIUM_ERR_INTERNAL: return "INTERNAL";
        default: return "INTERNAL";
    }
}

// 转换器侧的结构预判等级（A/B/C/D）；外部视觉/XSD 度量可在其基础上追加最终等级。
// A：矢量页且仅含信息级记录（允许 FONT_SYSTEM_REFERENCE、IMAGE_REENCODED）；
// B：矢量页但存在降级类告警（如 COLOR_CONVERTED 等）；C：整页光栅化；
// D：未产出矢量/光栅页，或 VECTOR_ONLY 失败页。
std::string page_grade(const model::ReportPage& p)
{
    if (p.mode == "vector") {
        if (!p.fallback_reasons.empty()) return "D";
        for (const model::ReportWarning& w : p.warnings) {
            if (w.code == "FONT_SYSTEM_REFERENCE" || w.code == "IMAGE_REENCODED" ||
                w.code == "RASTER_DPI_CLAMPED") {
                continue;
            }
            return "B";
        }
        return "A";
    }
    if (p.mode == "raster_fallback" || p.mode == "raster_forced") return "C";
    return "D";
}

}  // namespace

std::string to_json(const model::Report& r)
{
    uint32_t pages_vector = 0;
    uint32_t pages_fallback = 0;
    uint32_t pages_forced = 0;
    uint32_t scan_pages = 0;
    std::map<std::string, uint32_t> reason_counts;
    uint32_t grade_a = 0;
    uint32_t grade_b = 0;
    uint32_t grade_c = 0;
    uint32_t grade_d = 0;
    for (const model::ReportPage& p : r.pages) {
        const std::string grade = page_grade(p);
        // D-52：D 级（失败/未产出页，如 VECTOR_ONLY 触发页）只计入 pages_total、
        // grade_counts 与 fallback_reason_counts，不计入三种产出模式计数。
        if (grade != "D") {
            if (p.mode == "vector") pages_vector++;
            else if (p.mode == "raster_fallback") pages_fallback++;
            else if (p.mode == "raster_forced") pages_forced++;
        }
        if (p.scan_page) scan_pages++;
        if (grade == "A") grade_a++;
        else if (grade == "B") grade_b++;
        else if (grade == "C") grade_c++;
        else grade_d++;
        // 每页同一原因码只计一次（按页去重）。
        std::vector<std::string> unique;
        for (const std::string& reason : p.fallback_reasons) {
            if (std::find(unique.begin(), unique.end(), reason) == unique.end()) {
                unique.push_back(reason);
            }
        }
        for (const std::string& reason : unique) {
            reason_counts[reason]++;
        }
    }

    std::ostringstream os;
    os << "{\n";
    os << "  \"schema\": \"" << json_escape(r.schema) << "\",\n";
    os << "  \"tool\": { \"name\": \"" << json_escape(r.tool_name) << "\", \"version\": \""
       << json_escape(r.tool_version) << "\", \"mupdf_version\": \"" << json_escape(r.mupdf_version) << "\" },\n";
    os << "  \"result\": { \"error\": \"" << error_name(r.error_code) << "\", \"error_code\": "
       << static_cast<int>(r.error_code) << ", \"message\": \"" << json_escape(r.error_message) << "\" },\n";
    os << "  \"input\": { \"page_count\": " << r.page_count << ", \"selected_pages\": " << r.selected_pages
       << ", \"first_page\": " << r.first_page << ", \"last_page\": " << r.last_page << ", \"encrypted\": "
       << (r.encrypted ? "true" : "false") << " },\n";
    os << "  \"output\": { \"pages_written\": " << r.pages_written << ", \"byte_size\": " << r.byte_size << " },\n";
    os << "  \"options\": {\n";
    os << "    \"mode\": \"" << json_escape(r.options.mode) << "\",\n";
    os << "    \"font_policy\": \"" << json_escape(r.options.font_policy) << "\",\n";
    os << "    \"fallback_dpi\": " << r.options.fallback_dpi << ",\n";
    os << "    \"fallback_format\": \"" << json_escape(r.options.fallback_format) << "\",\n";
    os << "    \"jpeg_quality\": " << r.options.jpeg_quality << ",\n";
    os << "    \"max_raster_pixels\": " << r.options.max_raster_pixels << ",\n";
    os << "    \"max_ops_per_page\": " << r.options.max_ops_per_page << "\n";
    os << "  },\n";
    os << "  \"summary\": { \"pages_total\": " << r.pages.size() << ", \"pages_vector\": " << pages_vector
       << ", \"pages_raster_fallback\": " << pages_fallback << ", \"pages_raster_forced\": " << pages_forced
       << ", \"scan_pages\": " << scan_pages << ", \"warning_count\": " << r.warnings.size()
       << ", \"fallback_reason_counts\": {";
    bool first_reason = true;
    for (const auto& [reason, count] : reason_counts) {
        if (!first_reason) os << ", ";
        first_reason = false;
        os << "\"" << json_escape(reason) << "\": " << count;
    }
    os << "}, \"grade_counts\": { \"A\": " << grade_a << ", \"B\": " << grade_b << ", \"C\": " << grade_c
       << ", \"D\": " << grade_d << " } },\n";

    os << "  \"pages\": [";
    for (size_t i = 0; i < r.pages.size(); ++i) {
        const model::ReportPage& p = r.pages[i];
        os << (i == 0 ? "\n" : ",\n");
        os << "    {\n";
        os << "      \"index\": " << p.index << ", \"source_page\": " << p.source_page << ", \"mode\": \""
           << json_escape(p.mode) << "\", \"grade\": \"" << page_grade(p) << "\", \"scan_page\": "
           << (p.scan_page ? "true" : "false") << ", \"fallback_reasons\": [";
        for (size_t j = 0; j < p.fallback_reasons.size(); ++j) {
            if (j > 0) os << ", ";
            os << "\"" << json_escape(p.fallback_reasons[j]) << "\"";
        }
        os << "], \"raster_dpi\": " << p.raster_dpi << ",\n";
        os << "      \"objects\": { \"text\": " << p.objects.text << ", \"paths\": " << p.objects.paths
           << ", \"images\": " << p.objects.images << ", \"shadings\": " << p.objects.shadings
           << ", \"clips\": " << p.objects.clips << " },\n";
        os << "      \"fonts\": [";
        for (size_t j = 0; j < p.fonts.size(); ++j) {
            if (j > 0) os << ", ";
            os << "{ \"name\": \"" << json_escape(p.fonts[j].name) << "\", \"strategy\": \""
               << json_escape(p.fonts[j].strategy) << "\", \"subset\": " << (p.fonts[j].subset ? "true" : "false")
               << " }";
        }
        os << "],\n";
        os << "      \"warnings\": [";
        for (size_t j = 0; j < p.warnings.size(); ++j) {
            if (j > 0) os << ", ";
            os << "{ \"code\": \"" << json_escape(p.warnings[j].code) << "\", \"message\": \""
               << json_escape(p.warnings[j].message) << "\" }";
        }
        os << "]\n    }";
    }
    os << (r.pages.empty() ? "],\n" : "\n  ],\n");

    os << "  \"warnings\": [";
    for (size_t i = 0; i < r.warnings.size(); ++i) {
        const model::ReportWarning& w = r.warnings[i];
        os << (i == 0 ? "\n" : ",\n");
        os << "    { \"code\": \"" << json_escape(w.code) << "\", \"page\": ";
        if (w.has_page) os << w.page;
        else os << "null";
        os << ", \"message\": \"" << json_escape(w.message) << "\" }";
    }
    os << (r.warnings.empty() ? "]\n" : "\n  ]\n");
    os << "}\n";
    return os.str();
}

}  // namespace ofdium::report
