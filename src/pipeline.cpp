#include "pipeline.h"

#include "engine.h"
#include "model.h"
#include "ofd_writer.h"
#include "platform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ofdium::pipeline {

namespace {

using namespace ofdium::model;

struct Fatal {
    ofdium_error_code code = OFDIUM_ERR_INTERNAL;
    std::string message;
};

std::string mode_name(ofdium_mode mode)
{
    switch (mode) {
        case OFDIUM_MODE_VECTOR_ONLY: return "vector_only";
        case OFDIUM_MODE_RASTER: return "raster";
        case OFDIUM_MODE_AUTO:
        default: return "auto";
    }
}

std::string font_policy_name(ofdium_font_policy policy)
{
    switch (policy) {
        case OFDIUM_FONT_POLICY_PREFER_TEXT: return "prefer_text";
        case OFDIUM_FONT_POLICY_PREFER_VISUAL: return "prefer_visual";
        case OFDIUM_FONT_POLICY_AUTO:
        default: return "auto";
    }
}

std::string raster_format_name(ofdium_raster_format format)
{
    return format == OFDIUM_RASTER_JPEG ? "jpeg" : "png";
}

class Progress {
public:
    Progress(const CallbackSink& cb, uint32_t page_count) : cb_(cb), page_count_(page_count) {}

    void set_page_count(uint32_t count) { page_count_ = count; }

    // 返回 false 表示调用方请求取消。
    bool call(ofdium_stage stage, uint32_t page_index) const
    {
        if (cb_.on_progress == nullptr) {
            return true;
        }
        ofdium_progress p{};
        p.stage = stage;
        p.page_index = (stage == OFDIUM_STAGE_CONVERTING) ? page_index : UINT32_MAX;
        p.page_count = page_count_;
        return cb_.on_progress(&p, cb_.user_data) == 0;
    }

    void log(ofdium_log_level level, const std::string& message) const
    {
        if (cb_.on_log != nullptr) {
            cb_.on_log(level, message.c_str(), cb_.user_data);
        }
    }

private:
    const CallbackSink& cb_;
    uint32_t page_count_;
};

uint64_t predicted_pixels(double w_pt, double h_pt, int dpi)
{
    if (!(w_pt > 0.0) || !(h_pt > 0.0) || dpi <= 0) return std::numeric_limits<uint64_t>::max();
    const double w = std::ceil((w_pt * static_cast<double>(dpi) / 72.0) - 1e-9);
    const double h = std::ceil((h_pt * static_cast<double>(dpi) / 72.0) - 1e-9);
    if (!(w > 0.0) || !(h > 0.0) || w > 1e9 || h > 1e9) return std::numeric_limits<uint64_t>::max();
    return static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
}

// 根据像素预算选择实际 DPI。desired_dpi 为期望值（72..1200）；72 仍超预算返回 false。
bool clamp_dpi_by_budget(double w_pt, double h_pt, int desired_dpi, uint64_t max_pixels, int& actual_dpi)
{
    actual_dpi = desired_dpi;
    if (max_pixels == 0) return true;
    if (predicted_pixels(w_pt, h_pt, actual_dpi) <= max_pixels) return true;
    // 用面积公式估算上限，再逐级下降保证预测像素不超限。
    const double page_area_pt = w_pt * h_pt;
    if (!(page_area_pt > 0.0)) return false;
    double estimate = std::sqrt(static_cast<double>(max_pixels) * 72.0 * 72.0 / page_area_pt);
    int candidate = static_cast<int>(std::floor(estimate));
    if (candidate >= desired_dpi) candidate = desired_dpi - 1;
    if (candidate < 72) candidate = 72;
    while (candidate >= 72 && predicted_pixels(w_pt, h_pt, candidate) > max_pixels) {
        --candidate;
    }
    if (candidate < 72) return false;
    actual_dpi = candidate;
    return true;
}

int source_image_dpi_hint(const PageIR& page)
{
    const double page_area = page.width_mm * page.height_mm;
    if (!(page_area > 0.0)) return 0;
    double best_area = 0.0;
    double best_dpi = 0.0;
    for (const ImageOp& img : page.images) {
        const double w_mm = img.rect[2] - img.rect[0];
        const double h_mm = img.rect[3] - img.rect[1];
        if (!(w_mm > 0.0) || !(h_mm > 0.0) || img.width <= 0 || img.height <= 0) continue;
        const double area = w_mm * h_mm;
        if (area < 0.5 * page_area) continue;
        const double dpi_x = static_cast<double>(img.width) * 25.4 / w_mm;
        const double dpi_y = static_cast<double>(img.height) * 25.4 / h_mm;
        const double dpi = std::max(dpi_x, dpi_y);
        if (area > best_area && std::isfinite(dpi) && dpi > 0.0) {
            best_area = area;
            best_dpi = dpi;
        }
    }
    if (best_area <= 0.0) return 0;
    long rounded = std::lround(best_dpi);
    if (rounded > 1200) rounded = 1200;
    if (rounded < 1) rounded = 0;
    return static_cast<int>(rounded);
}

struct BudgetedRender {
    RenderedImage image;
    int dpi = 0;
    bool clamped = false;
};

BudgetedRender render_with_budget(const engine::Document& doc, int source_page_index, double w_pt, double h_pt,
                                  int desired_dpi, ofdium_raster_format format, uint32_t jpeg_quality,
                                  uint64_t max_pixels)
{
    BudgetedRender out;
    int current = desired_dpi;
    for (int attempt = 0; attempt < 200; ++attempt) {
        int dpi = 0;
        if (!clamp_dpi_by_budget(w_pt, h_pt, current, max_pixels, dpi)) {
            throw Fatal{OFDIUM_ERR_BUDGET_EXCEEDED, "raster pixel budget cannot be satisfied even at 72 DPI"};
        }
        engine::EngineError err;
        RenderedImage img;
        if (!doc.render_page(source_page_index, dpi, format, static_cast<int>(jpeg_quality), img, err)) {
            if (err.code == OFDIUM_ERR_OUT_OF_MEMORY) {
                throw Fatal{err.code, err.message};
            }
            throw Fatal{OFDIUM_ERR_INTERNAL, std::string("raster render failed: ") + err.message};
        }
        const uint64_t actual_pixels = static_cast<uint64_t>(img.width) * static_cast<uint64_t>(img.height);
        if (max_pixels == 0 || actual_pixels <= max_pixels) {
            out.image = std::move(img);
            out.dpi = dpi;
            out.clamped = (dpi < desired_dpi);
            return out;
        }
        // 实际像素略高于预测（MuPDF 取整）：按比例降低 DPI 重试。
        const double scale = std::sqrt(static_cast<double>(max_pixels) / static_cast<double>(actual_pixels));
        int next_dpi = static_cast<int>(std::floor(static_cast<double>(dpi) * scale));
        if (next_dpi >= dpi) next_dpi = dpi - 1;
        if (next_dpi < 72) {
            throw Fatal{OFDIUM_ERR_BUDGET_EXCEEDED, "raster pixel budget cannot be satisfied at 72 DPI"};
        }
        current = next_dpi;
    }
    throw Fatal{OFDIUM_ERR_BUDGET_EXCEEDED, "raster pixel budget cannot be satisfied"};
}

void make_full_page_image(PageIR& page, RenderedImage&& img)
{
    ImageOp op;
    op.format = std::move(img.format);
    op.codec = op.format == "jpg" ? "jpeg-encoded" : "png-encoded";
    op.bytes = std::move(img.bytes);
    op.width = img.width;
    op.height = img.height;
    op.alpha = 1.0;
    op.clip_set = -1;
    op.rect[0] = 0.0;
    op.rect[1] = 0.0;
    op.rect[2] = page.width_mm;
    op.rect[3] = page.height_mm;
    op.matrix[0] = page.width_mm;
    op.matrix[1] = 0.0;
    op.matrix[2] = 0.0;
    op.matrix[3] = page.height_mm;
    op.matrix[4] = 0.0;
    op.matrix[5] = 0.0;
    page.images.clear();
    page.paths.clear();
    page.texts.clear();
    page.shadings.clear();
    page.z_order.clear();
    page.clip_sets.clear();
    page.fallback_reasons.clear();
    page.counts = Counts{};
    page.push_image(std::move(op));
}

ReportPage make_report_page(uint32_t out_index, uint32_t source_page, const std::string& mode, bool scan_page,
                            std::vector<std::string> reasons, uint32_t raster_dpi, ReportObjects objects)
{
    ReportPage rp;
    rp.index = out_index;
    rp.source_page = source_page;
    rp.mode = mode;
    rp.scan_page = scan_page;
    std::sort(reasons.begin(), reasons.end());
    reasons.erase(std::unique(reasons.begin(), reasons.end()), reasons.end());
    rp.fallback_reasons = std::move(reasons);
    rp.raster_dpi = raster_dpi;
    rp.objects = objects;
    return rp;
}

void append_page_warnings(const PageIR& page, ReportPage& rp, Report& report)
{
    for (const PageWarning& pw : page.warnings) {
        ReportWarning rw;
        rw.code = pw.code;
        rw.has_page = false;
        rw.message = pw.message;
        rp.warnings.push_back(rw);
        ReportWarning gw = rw;
        gw.has_page = true;
        gw.page = rp.source_page;
        report.warnings.push_back(std::move(gw));
    }
}

void collect_font_reports(const PageIR& page, ReportPage& rp, Report& report)
{
    for (const FontUsage& usage : page.font_usages) {
        rp.fonts.push_back(ReportFont{usage.name, usage.strategy, false});
        const char* warning_code = nullptr;
        std::string message;
        if (usage.strategy == "system_reference") {
            warning_code = reason::kFontSystemReference;
            message = "font '" + usage.name + "' referenced from system fonts";
        }
        else if (usage.strategy == "substituted") {
            warning_code = reason::kFontSubstituted;
            message = "font '" + usage.name + "' substituted from built-in open-source font";
        }
        else if (usage.strategy == "outlined") {
            warning_code = reason::kFontOutlined;
            message = "font '" + usage.name + "' outlined as vector paths";
        }
        if (warning_code == nullptr) continue;
        ReportWarning w;
        w.code = warning_code;
        w.has_page = false;
        w.message = message;
        rp.warnings.push_back(w);
        ReportWarning gw = w;
        gw.has_page = true;
        gw.page = rp.source_page;
        report.warnings.push_back(std::move(gw));
    }
}

uint64_t fnv1a64_pipeline(const uint8_t* data, size_t len, uint64_t seed)
{
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string font_content_key(const EmbeddedFont& ef)
{
    const uint64_t h1 = fnv1a64_pipeline(ef.bytes.data(), ef.bytes.size(), 1469598103934665603ULL);
    const uint64_t h2 =
        fnv1a64_pipeline(ef.bytes.data(), ef.bytes.size(), 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx|%zu|%s", static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2), ef.bytes.size(), ef.postscript_name.c_str());
    return std::string(buf);
}

// 收集全部输出页使用的嵌入/替换字体并做保留 GID 的子集化；同一字体（按内容哈希合并）
// 只子集一次，所有使用它的 TextOp 共享新字体程序。子集失败时保留整字体（不静默改变语义）。
void optimize_embedded_fonts(std::vector<PageIR>& pages, std::set<std::string>& subset_names)
{
    struct FontGroup {
        std::shared_ptr<const EmbeddedFont> source;
        std::set<int> gids;
    };
    std::map<std::string, FontGroup> groups;
    std::map<const EmbeddedFont*, std::string> pointer_keys;
    for (const PageIR& page : pages) {
        for (const TextOp& text : page.texts) {
            if (text.embedded == nullptr || text.embedded->bytes.empty()) continue;
            const EmbeddedFont* raw = text.embedded.get();
            auto pk = pointer_keys.find(raw);
            std::string key;
            if (pk == pointer_keys.end()) {
                key = font_content_key(*text.embedded);
                pointer_keys.emplace(raw, key);
            }
            else {
                key = pk->second;
            }
            FontGroup& group = groups[key];
            if (!group.source) group.source = text.embedded;
            if (!text.clusters.empty()) {
                for (const TextCluster& cluster : text.clusters) {
                    if (cluster.gid >= 0) group.gids.insert(cluster.gid);
                }
            }
            else {
                for (const Glyph& glyph : text.glyphs) {
                    if (glyph.gid >= 0) group.gids.insert(glyph.gid);
                }
            }
        }
    }

    std::map<std::string, std::shared_ptr<const EmbeddedFont>> replacements;
    for (auto& [key, group] : groups) {
        if (!group.source || group.gids.empty()) continue;
        std::vector<int> gids(group.gids.begin(), group.gids.end());
        std::vector<uint8_t> subset_bytes;
        std::string error;
        if (!engine::subset_font_program(*group.source, gids, subset_bytes, error)) continue;
        auto font = std::make_shared<EmbeddedFont>(*group.source);
        font->bytes = std::move(subset_bytes);
        const std::string name = font->postscript_name.empty() ? font->family : font->postscript_name;
        if (!name.empty()) subset_names.insert(name);
        replacements.emplace(key, std::move(font));
    }
    if (replacements.empty()) return;
    for (PageIR& page : pages) {
        for (TextOp& text : page.texts) {
            if (text.embedded == nullptr) continue;
            const auto pk = pointer_keys.find(text.embedded.get());
            if (pk == pointer_keys.end()) continue;
            const auto it = replacements.find(pk->second);
            if (it != replacements.end()) text.embedded = it->second;
        }
    }
}

// 把源页序号过滤/重映射到当前输出页范围；范围外的内部跳转丢弃（外部 URI 保留）。
std::vector<OutlineNode> remap_outline(const std::vector<OutlineNode>& src, uint32_t first_page, uint32_t selected)
{
    std::vector<OutlineNode> out;
    for (const OutlineNode& node : src) {
        OutlineNode item;
        item.title = node.title;
        item.has_uri = node.has_uri;
        item.uri = node.uri;
        if (node.has_goto) {
            const long adjusted = static_cast<long>(node.target_page) - static_cast<long>(first_page - 1);
            if (adjusted >= 0 && adjusted < static_cast<long>(selected)) {
                item.has_goto = true;
                item.target_page = static_cast<int>(adjusted);
            }
        }
        item.children = remap_outline(node.children, first_page, selected);
        if (item.has_goto || item.has_uri || !item.children.empty()) out.push_back(std::move(item));
    }
    return out;
}

void remap_links(std::vector<PageIR>& pages, uint32_t first_page, uint32_t selected)
{
    for (PageIR& page : pages) {
        std::vector<LinkAnnot> kept;
        kept.reserve(page.links.size());
        for (LinkAnnot link : page.links) {
            if (link.has_goto) {
                const long adjusted = static_cast<long>(link.target_page) - static_cast<long>(first_page - 1);
                if (adjusted < 0 || adjusted >= static_cast<long>(selected)) continue;
                link.target_page = static_cast<int>(adjusted);
            }
            if (link.has_uri || link.has_goto) kept.push_back(std::move(link));
        }
        page.links = std::move(kept);
    }
}

std::string make_doc_id(uint64_t h1, uint64_t h2, uint32_t first_page, uint32_t last_page, ofdium_mode mode)
{
    h1 ^= static_cast<uint64_t>(first_page) * 0x9E3779B97F4A7C15ULL;
    h2 ^= static_cast<uint64_t>(last_page) * 0xBF58476D1CE4E5B9ULL;
    h2 ^= static_cast<uint64_t>(mode) * 0x94D049BB133111EBULL;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return std::string(buf);
}

void fill_report_options(Report& report, const ConvertOptions& options)
{
    report.options.mode = mode_name(options.mode);
    report.options.font_policy = font_policy_name(options.font_policy);
    report.options.fallback_dpi = options.fallback_dpi;
    report.options.fallback_format = raster_format_name(options.fallback_format);
    report.options.jpeg_quality = options.jpeg_quality;
    report.options.max_raster_pixels = options.max_raster_pixels;
    report.options.max_ops_per_page = options.max_ops_per_page;
}

void write_report_if_requested(const ConvertOptions& options, const CallbackSink& callbacks, const Report& report)
{
    if (!options.has_report_path) return;
    std::string json;
    std::string err;
    try {
        json = report::to_json(report);
    }
    catch (const std::exception& e) {
        if (callbacks.on_log != nullptr) {
            const std::string msg = std::string("failed to serialize report: ") + e.what();
            callbacks.on_log(OFDIUM_LOG_WARNING, msg.c_str(), callbacks.user_data);
        }
        return;
    }
    if (!platform::write_file_atomic(options.report_path, json.data(), json.size(), err)) {
        if (callbacks.on_log != nullptr) {
            const std::string msg = "failed to write report: " + err;
            callbacks.on_log(OFDIUM_LOG_WARNING, msg.c_str(), callbacks.user_data);
        }
    }
}

void run_conversion(const ConvertOptions& options, const CallbackSink& callbacks, Report& report,
                    std::string& error_message)
{
    Progress progress(callbacks, 0);
    if (!progress.call(OFDIUM_STAGE_OPENING, 0)) {
        throw Fatal{OFDIUM_ERR_CANCELLED, "conversion cancelled"};
    }

    engine::EngineError open_err;
    std::unique_ptr<engine::Document> doc =
        engine::Document::open(options.pdf_path, options.password, options.has_password, open_err);
    if (!doc) {
        throw Fatal{open_err.code, open_err.message};
    }
    const engine::DocumentInfo& info = doc->info();
    report.page_count = static_cast<uint32_t>(info.page_count);
    report.encrypted = info.encrypted;

    if (!progress.call(OFDIUM_STAGE_ANALYZING, 0)) {
        throw Fatal{OFDIUM_ERR_CANCELLED, "conversion cancelled"};
    }

    uint32_t first_page = options.first_page == 0 ? 1u : options.first_page;
    uint32_t last_page = options.last_page == 0 ? static_cast<uint32_t>(info.page_count) : options.last_page;
    report.first_page = first_page;
    report.last_page = last_page;
    if (first_page < 1 || last_page < 1 || first_page > last_page || last_page > report.page_count) {
        throw Fatal{OFDIUM_ERR_INVALID_ARGUMENT,
                    "page range " + std::to_string(first_page) + "-" + std::to_string(last_page) +
                        " is out of range (page_count=" + std::to_string(report.page_count) + ")"};
    }
    const uint32_t selected = last_page - first_page + 1;
    report.selected_pages = selected;
    progress.set_page_count(selected);

    uint64_t h1 = 0;
    uint64_t h2 = 0;
    std::string hash_err;
    if (!platform::hash_file(options.pdf_path, h1, h2, hash_err)) {
        throw Fatal{OFDIUM_ERR_IO, hash_err};
    }
    const std::string doc_id = make_doc_id(h1, h2, first_page, last_page, options.mode);

    std::vector<PageIR> output_pages;
    output_pages.reserve(selected);

    for (uint32_t out_idx = 0; out_idx < selected; ++out_idx) {
        const uint32_t source_idx = (first_page - 1) + out_idx;
        const uint32_t source_page_no = source_idx + 1;
        if (!progress.call(OFDIUM_STAGE_CONVERTING, out_idx)) {
            throw Fatal{OFDIUM_ERR_CANCELLED, "conversion cancelled"};
        }

        double box_pt[4] = {0, 0, 0, 0};
        engine::EngineError geo_err;
        if (!doc->page_box_pt(static_cast<int>(source_idx), box_pt, geo_err)) {
            throw Fatal{geo_err.code, geo_err.message};
        }
        const double w_pt = box_pt[2] - box_pt[0];
        const double h_pt = box_pt[3] - box_pt[1];

        if (options.mode == OFDIUM_MODE_RASTER) {
            BudgetedRender rendered = render_with_budget(*doc, static_cast<int>(source_idx), w_pt, h_pt,
                                                         static_cast<int>(options.fallback_dpi),
                                                         options.fallback_format, options.jpeg_quality,
                                                         options.max_raster_pixels);
            PageIR page;
            page.box_pt[0] = box_pt[0];
            page.box_pt[1] = box_pt[1];
            page.box_pt[2] = box_pt[2];
            page.box_pt[3] = box_pt[3];
            page.width_mm = w_pt * kMmPerPt;
            page.height_mm = h_pt * kMmPerPt;
            make_full_page_image(page, std::move(rendered.image));

            ReportPage rp = make_report_page(out_idx, source_page_no, "raster_forced", false, {},
                                             static_cast<uint32_t>(rendered.dpi), ReportObjects{0, 0, 1, 0, 0});
            if (rendered.clamped) {
                ReportWarning w;
                w.code = reason::kRasterDpiClamped;
                w.has_page = false;
                w.message = "raster DPI clamped by max_raster_pixels";
                rp.warnings.push_back(w);
                ReportWarning gw = w;
                gw.has_page = true;
                gw.page = source_page_no;
                report.warnings.push_back(std::move(gw));
            }
            report.pages.push_back(std::move(rp));
            output_pages.push_back(std::move(page));
            continue;
        }

        PageIR captured;
        engine::EngineError cap_err;
        if (!doc->capture_page(static_cast<int>(source_idx), captured, cap_err, options.font_policy,
                               options.max_ops_per_page)) {
            throw Fatal{cap_err.code, cap_err.message};
        }
        if (captured.budget_exceeded || captured.operation_count() > options.max_ops_per_page) {
            captured.add_fallback(reason::kPageBudgetExceeded);
        }
        if (captured.fallback_reasons.empty()) {
            // 页级写出预检；失败时本页尚未进入最终资源池，等价于资源回滚后转整页回退。
            std::string preflight_error;
            if (!ofd::preflight_page(captured, preflight_error)) {
                captured.add_fallback(reason::kVectorWriteFailed);
            }
        }

        if (captured.fallback_reasons.empty()) {
            ReportPage rp = make_report_page(out_idx, source_page_no, "vector", captured.scan_page, {}, 0,
                                             ReportObjects{static_cast<uint32_t>(captured.texts.size()),
                                                           static_cast<uint32_t>(captured.paths.size()),
                                                           static_cast<uint32_t>(captured.images.size()),
                                                           static_cast<uint32_t>(captured.shadings.size()),
                                                           captured.counts.clips});
            collect_font_reports(captured, rp, report);
            append_page_warnings(captured, rp, report);
            report.pages.push_back(std::move(rp));
            output_pages.push_back(std::move(captured));
            continue;
        }

        if (options.mode == OFDIUM_MODE_VECTOR_ONLY) {
            std::vector<std::string> reasons = captured.fallback_reasons;
            std::sort(reasons.begin(), reasons.end());
            ReportPage rp = make_report_page(out_idx, source_page_no, "vector", captured.scan_page, reasons, 0,
                                             ReportObjects{static_cast<uint32_t>(captured.texts.size()),
                                                           static_cast<uint32_t>(captured.paths.size()),
                                                           static_cast<uint32_t>(captured.images.size()),
                                                           static_cast<uint32_t>(captured.shadings.size()),
                                                           captured.counts.clips});
            append_page_warnings(captured, rp, report);
            report.pages.push_back(std::move(rp));
            bool budget = std::find(reasons.begin(), reasons.end(), reason::kPageBudgetExceeded) != reasons.end();
            std::string reason_list;
            for (size_t i = 0; i < reasons.size(); ++i) {
                if (i > 0) reason_list += ",";
                reason_list += reasons[i];
            }
            throw Fatal{budget ? OFDIUM_ERR_BUDGET_EXCEEDED : OFDIUM_ERR_UNSUPPORTED_FEATURE,
                        "page " + std::to_string(source_page_no) + " requires fallback: " + reason_list};
        }

        // AUTO 整页回退。
        int desired_dpi = static_cast<int>(options.fallback_dpi);
        const int hint = source_image_dpi_hint(captured);
        if (hint > desired_dpi) {
            desired_dpi = hint;
        }
        if (desired_dpi > 1200) desired_dpi = 1200;
        BudgetedRender rendered =
            render_with_budget(*doc, static_cast<int>(source_idx), w_pt, h_pt, desired_dpi, options.fallback_format,
                               options.jpeg_quality, options.max_raster_pixels);

        PageIR fallback_page;
        fallback_page.box_pt[0] = box_pt[0];
        fallback_page.box_pt[1] = box_pt[1];
        fallback_page.box_pt[2] = box_pt[2];
        fallback_page.box_pt[3] = box_pt[3];
        fallback_page.width_mm = w_pt * kMmPerPt;
        fallback_page.height_mm = h_pt * kMmPerPt;
        fallback_page.links = captured.links;
        make_full_page_image(fallback_page, std::move(rendered.image));

        ReportPage rp = make_report_page(out_idx, source_page_no, "raster_fallback", captured.scan_page,
                                         captured.fallback_reasons, static_cast<uint32_t>(rendered.dpi),
                                         ReportObjects{0, 0, 1, 0, 0});
        if (rendered.clamped) {
            ReportWarning w;
            w.code = reason::kRasterDpiClamped;
            w.has_page = false;
            w.message = "raster DPI clamped by max_raster_pixels";
            rp.warnings.push_back(w);
            ReportWarning gw = w;
            gw.has_page = true;
            gw.page = source_page_no;
            report.warnings.push_back(std::move(gw));
        }
        report.pages.push_back(std::move(rp));
        output_pages.push_back(std::move(fallback_page));
    }

    // 字体子集化在全部页捕获完成后统一做，跨页共享同一字体资源；失败则保留整字体。
    std::set<std::string> subset_font_names;
    optimize_embedded_fonts(output_pages, subset_font_names);
    // P5：链接目标重映射到输出页范围，书签/元数据装入文档结构。
    remap_links(output_pages, first_page, selected);
    DocumentExtras extras;
    extras.metadata = doc->metadata();
    extras.outline = remap_outline(doc->outline(), first_page, selected);
    if (!subset_font_names.empty()) {
        for (ReportPage& rp : report.pages) {
            for (ReportFont& rf : rp.fonts) {
                if ((rf.strategy == "embedded" || rf.strategy == "substituted") &&
                    subset_font_names.count(rf.name) != 0) {
                    rf.subset = true;
                }
            }
        }
    }

    if (!progress.call(OFDIUM_STAGE_FINALIZING, 0)) {
        throw Fatal{OFDIUM_ERR_CANCELLED, "conversion cancelled"};
    }

    const ofd::WriteResult ofd_result = ofd::build_ofd(output_pages, doc_id, extras);
    if (!ofd_result.ok) {
        throw Fatal{OFDIUM_ERR_INTERNAL, "failed to build OFD: " + ofd_result.error};
    }
    std::string io_err;
    if (!platform::write_file_atomic(options.ofd_path, ofd_result.bytes.data(), ofd_result.bytes.size(), io_err)) {
        throw Fatal{OFDIUM_ERR_IO, io_err};
    }
    report.pages_written = static_cast<uint32_t>(output_pages.size());
    report.byte_size = static_cast<uint64_t>(ofd_result.bytes.size());
    report.error_code = OFDIUM_OK;
    report.error_message.clear();

    (void)progress.call(OFDIUM_STAGE_WRITING_REPORT, 0);
    error_message.clear();
}

}  // namespace

ofdium_error_code convert_file(const ConvertOptions& options, const CallbackSink& callbacks, std::string& error_message)
{
    Report report;
    report.tool_version = OFDIUM_VERSION_STRING;
    report.mupdf_version = engine::mupdf_version();
    fill_report_options(report, options);

    try {
        run_conversion(options, callbacks, report, error_message);
        write_report_if_requested(options, callbacks, report);
        return OFDIUM_OK;
    }
    catch (const Fatal& f) {
        if (report.pages_written != 0) {
            report.pages_written = 0;
            report.byte_size = 0;
        }
        report.error_code = f.code;
        report.error_message = f.message;
        error_message = f.message;
        write_report_if_requested(options, callbacks, report);
        return f.code;
    }
    catch (const std::bad_alloc&) {
        const std::string msg = "out of memory";
        report.error_code = OFDIUM_ERR_OUT_OF_MEMORY;
        report.error_message = msg;
        error_message = msg;
        write_report_if_requested(options, callbacks, report);
        return OFDIUM_ERR_OUT_OF_MEMORY;
    }
    catch (const std::exception& e) {
        const std::string msg = std::string("internal error: ") + e.what();
        report.error_code = OFDIUM_ERR_INTERNAL;
        report.error_message = msg;
        error_message = msg;
        write_report_if_requested(options, callbacks, report);
        return OFDIUM_ERR_INTERNAL;
    }
}

}  // namespace ofdium::pipeline
