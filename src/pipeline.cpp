#include "pipeline.h"

#include "engine.h"
#include "model.h"
#include "ofd_writer.h"
#include "p0_fault.h"
#include "platform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <new>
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

// ---------- 异常安全的回调与日志 ----------
// 回调（on_log / on_progress）由调用方实现，可能抛 std / 非 std 异常，也可能耗尽内存。
// 这些异常一律不得穿越 ABI：日志失败只退化为字面量或静默，绝不改变转换结果或状态码。

void log_literal(const CallbackSink& cb, ofdium_log_level level, const char* message) noexcept
{
    if (cb.on_log == nullptr || message == nullptr) return;
    try {
        cb.on_log(level, message, cb.user_data);
    }
    catch (...) {
    }
}

void log_code_detail(const CallbackSink& cb, ofdium_log_level level, const char* code,
                     const std::string& detail) noexcept
{
    if (cb.on_log == nullptr) return;
    const char* fallback = (code != nullptr && *code != '\0') ? code : "warning";
    try {
        std::string msg(fallback);
        if (!detail.empty()) {
            msg += ": ";
            msg += detail;
        }
        cb.on_log(level, msg.c_str(), cb.user_data);
    }
    catch (...) {
        log_literal(cb, level, fallback);
    }
}

void log_page_code(const CallbackSink& cb, ofdium_log_level level, const char* code, uint32_t page,
                   const char* detail) noexcept
{
    if (cb.on_log == nullptr) return;
    const char* fallback = (code != nullptr && *code != '\0') ? code : "page event";
    try {
        std::string msg = "page " + std::to_string(page) + " " + fallback;
        if (detail != nullptr && *detail != '\0') {
            msg += ": ";
            msg += detail;
        }
        cb.on_log(level, msg.c_str(), cb.user_data);
    }
    catch (...) {
        log_literal(cb, level, fallback);
    }
}

class Progress {
public:
    Progress(const CallbackSink& cb, uint32_t page_count) : cb_(cb), page_count_(page_count) {}

    void set_page_count(uint32_t count) { page_count_ = count; }

    // 返回 false 表示调用方请求取消。进度回调异常不得穿越 ABI：
    // 提交前阶段视为取消；提交后的 WRITING_REPORT 返回值被忽略，因此不会反转成功状态。
    bool call(ofdium_stage stage, uint32_t page_index) const
    {
        if (cb_.on_progress == nullptr) {
            return true;
        }
        ofdium_progress p{};
        p.stage = stage;
        p.page_index = (stage == OFDIUM_STAGE_CONVERTING) ? page_index : UINT32_MAX;
        p.page_count = page_count_;
        try {
            return cb_.on_progress(&p, cb_.user_data) == 0;
        }
        catch (...) {
            return false;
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

// D-53：销毁容器元素并归还堆容量。clear() 只析构元素、保留缓冲，整页回退时仍会常驻。
template <typename T>
void release_vector(std::vector<T>& values) noexcept
{
    std::vector<T>().swap(values);
}

// 自动回退渲染前丢弃已失效的矢量绘制载荷：路径、文字、图片、渐变、绘制顺序与裁剪快照。
// 只释放绘图数据与容量；链接、告警、回退原因、扫描标记与计数仍留在 PageIR 供报告/写出。
// 不触碰文档级字体共享缓存：TextOp 中的 shared_ptr 只递减页面引用计数，缓存自身仍持有字体。
void release_vector_payload(PageIR& page) noexcept
{
    release_vector(page.paths);
    release_vector(page.texts);
    release_vector(page.images);
    release_vector(page.shadings);
    release_vector(page.z_order);
    release_vector(page.clip_sets);
}

// 预渲染观测值：矢量载荷容器的元素数与容量之和；全部释放后必须为 0。
uint64_t vector_payload_residue(const PageIR& page) noexcept
{
    return static_cast<uint64_t>(page.paths.size() + page.paths.capacity() + page.texts.size() +
                                 page.texts.capacity() + page.images.size() + page.images.capacity() +
                                 page.shadings.size() + page.shadings.capacity() + page.z_order.size() +
                                 page.z_order.capacity() + page.clip_sets.size() + page.clip_sets.capacity());
}

struct BudgetedRender {
    RenderedImage image;
    int dpi = 0;
    bool clamped = false;
};

// 返回 false 时填写准确的失败码（OOM / BUDGET_EXCEEDED / OPEN_PDF / INTERNAL 等）与诊断文本。
bool render_with_budget(const engine::Document& doc, int source_page_index, double w_pt, double h_pt,
                        int desired_dpi, ofdium_raster_format format, uint32_t jpeg_quality,
                        uint64_t max_pixels, BudgetedRender& result, ofdium_error_code& code,
                        std::string& message)
{
    code = OFDIUM_ERR_INTERNAL;
    int current = desired_dpi;
    for (int attempt = 0; attempt < 200; ++attempt) {
        int dpi = 0;
        if (!clamp_dpi_by_budget(w_pt, h_pt, current, max_pixels, dpi)) {
            code = OFDIUM_ERR_BUDGET_EXCEEDED;
            message = "raster pixel budget cannot be satisfied even at 72 DPI";
            return false;
        }
        engine::EngineError err;
        RenderedImage img;
        if (!doc.render_page(source_page_index, dpi, format, static_cast<int>(jpeg_quality), img, err)) {
            code = err.code == OFDIUM_OK ? OFDIUM_ERR_INTERNAL : err.code;
            message = err.message.empty() ? std::string("raster render failed") : err.message;
            return false;
        }
        const uint64_t actual_pixels = static_cast<uint64_t>(img.width) * static_cast<uint64_t>(img.height);
        if (max_pixels == 0 || actual_pixels <= max_pixels) {
            result.image = std::move(img);
            result.dpi = dpi;
            result.clamped = (dpi < desired_dpi);
            code = OFDIUM_OK;
            return true;
        }
        // 实际像素略高于预测（MuPDF 取整）：按比例降低 DPI 重试。
        const double scale = std::sqrt(static_cast<double>(max_pixels) / static_cast<double>(actual_pixels));
        int next_dpi = static_cast<int>(std::floor(static_cast<double>(dpi) * scale));
        if (next_dpi >= dpi) next_dpi = dpi - 1;
        if (next_dpi < 72) {
            code = OFDIUM_ERR_BUDGET_EXCEEDED;
            message = "raster pixel budget cannot be satisfied at 72 DPI";
            return false;
        }
        current = next_dpi;
    }
    code = OFDIUM_ERR_BUDGET_EXCEEDED;
    message = "raster pixel budget cannot be satisfied";
    return false;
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

// 文档 05 允许的 A 级信息记录（FONT_SYSTEM_REFERENCE / IMAGE_REENCODED / RASTER_DPI_CLAMPED）
// 属于正常信息，只以 INFO 级别通知日志；报告的 warnings 记录保持原样。
ofdium_log_level warning_log_level(const char* code) noexcept
{
    if (code != nullptr) {
        if (std::strcmp(code, reason::kFontSystemReference) == 0 ||
            std::strcmp(code, reason::kImageReencoded) == 0 ||
            std::strcmp(code, reason::kRasterDpiClamped) == 0) {
            return OFDIUM_LOG_INFO;
        }
    }
    return OFDIUM_LOG_WARNING;
}

// 记录页面/全局告警并输出日志：告警属于诊断，内存不足或回调异常都不得改变转换状态。
void record_warning(Report& report, ReportPage* rp, const CallbackSink& callbacks, const char* code,
                    bool has_page, uint32_t page_no, const std::string& message) noexcept
{
    const ofdium_log_level level = warning_log_level(code);
    if (has_page) {
        log_page_code(callbacks, level, code, page_no, message.c_str());
    }
    else {
        log_code_detail(callbacks, level, code, message);
    }
    try {
        if (rp != nullptr) rp->warnings.push_back(ReportWarning{code, false, 0, message});
        if (has_page || rp == nullptr) {
            report.warnings.push_back(ReportWarning{code, has_page, has_page ? page_no : 0, message});
        }
    }
    catch (...) {
    }
}

// 记录回退失败等页级致命诊断（顶层报告告警 + 错误日志）。
void record_page_failure(Report& report, const CallbackSink& callbacks, const char* code, uint32_t source_page,
                         const std::string& detail) noexcept
{
    log_page_code(callbacks, OFDIUM_LOG_ERROR, code, source_page, detail.c_str());
    try {
        report.warnings.push_back(ReportWarning{code, true, source_page, detail});
    }
    catch (...) {
    }
}

// 回退已经失败时把触发回退的原因码也补进报告告警（日志在尝试回退前已输出）。
void record_failure_reasons(Report& report, uint32_t source_page,
                            const std::vector<std::string>& reasons) noexcept
{
    for (const std::string& reason : reasons) {
        try {
            report.warnings.push_back(
                ReportWarning{reason, true, source_page, "page required raster fallback before failure"});
        }
        catch (...) {
        }
    }
}

void log_fallback_reasons(const CallbackSink& callbacks, uint32_t source_page,
                          const std::vector<std::string>& reasons, ofdium_log_level level, const char* detail,
                          const std::string& vector_write_detail) noexcept
{
    for (const std::string& reason : reasons) {
        const char* text = detail;
        if (reason == reason::kVectorWriteFailed && !vector_write_detail.empty()) {
            text = vector_write_detail.c_str();
        }
        log_page_code(callbacks, level, reason.c_str(), source_page, text);
    }
}

void append_page_warnings(const PageIR& page, ReportPage& rp, Report& report, const CallbackSink& callbacks)
{
    for (const PageWarning& pw : page.warnings) {
        record_warning(report, &rp, callbacks, pw.code.c_str(), true, rp.source_page, pw.message);
    }
}

void collect_font_reports(const PageIR& page, ReportPage& rp, Report& report, const CallbackSink& callbacks)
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
        record_warning(report, &rp, callbacks, warning_code, true, rp.source_page, message);
    }
}

std::string embedded_report_font_name(const EmbeddedFont& font)
{
    if (!font.postscript_name.empty()) return font.postscript_name;
    if (!font.family.empty()) return font.family;
    return "Unknown";
}

using PageFontRefs = std::vector<std::vector<std::shared_ptr<const EmbeddedFont>>>;

// 为每个 ReportFont 条目保存实际关联的嵌入/替换字体对象（只保留字体对象引用，不保留整页 IR），
// 供 finish 成功后用 writer.font_was_subset 按对象判定 subset，避免同名异体误报。
PageFontRefs collect_page_font_refs(const PageIR& page)
{
    PageFontRefs refs;
    refs.reserve(page.font_usages.size());
    for (const FontUsage& usage : page.font_usages) {
        refs.emplace_back();
        if (usage.strategy != "embedded" && usage.strategy != "substituted") continue;
        std::vector<std::shared_ptr<const EmbeddedFont>>& list = refs.back();
        for (const TextOp& text : page.texts) {
            if (text.embedded == nullptr) continue;
            if (usage.strategy == "substituted" && !text.substituted) continue;
            if (usage.strategy == "embedded" && text.substituted) continue;
            if (embedded_report_font_name(*text.embedded) != usage.name) continue;
            bool exists = false;
            for (const auto& item : list) {
                if (item.get() == text.embedded.get()) {
                    exists = true;
                    break;
                }
            }
            if (!exists) list.push_back(text.embedded);
        }
    }
    return refs;
}

// 自动回退/强制 RASTER 都保留页内链接；把源页跳转重映射到当前输出页范围，范围外的内部跳转丢弃。
void remap_page_links(PageIR& page, uint32_t first_page, uint32_t selected)
{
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

struct OutlineRemap {
    std::vector<OutlineNode> nodes;
    uint32_t dropped_targets = 0;
};

// 把源页序号过滤/重映射到当前输出页范围；范围外的内部跳转丢弃，URI 保留。
// dropped_targets 统计被过滤的目标页书签条目，供管线输出显式诊断。
OutlineRemap remap_outline(const std::vector<OutlineNode>& src, uint32_t first_page, uint32_t selected)
{
    OutlineRemap out;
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
            else {
                out.dropped_targets++;
            }
        }
        OutlineRemap child = remap_outline(node.children, first_page, selected);
        out.dropped_targets += child.dropped_targets;
        item.children = std::move(child.nodes);
        if (item.has_goto || item.has_uri || !item.children.empty()) out.nodes.push_back(std::move(item));
    }
    return out;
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

// T04：告警兜底只用静态字面量，不分配、不抛（含回调自身抛异常的防御）。
void log_report_literal(const CallbackSink& callbacks, const char* message) noexcept
{
    log_literal(callbacks, OFDIUM_LOG_WARNING, message);
}

void log_report_warning(const CallbackSink& callbacks, const char* prefix, const char* detail) noexcept
{
    if (callbacks.on_log == nullptr) return;
    const char* fallback = (prefix != nullptr && *prefix != '\0') ? prefix : "failed to write report";
    try {
        std::string msg(fallback);
        if (detail != nullptr && *detail != '\0') {
            msg += ": ";
            msg += detail;
        }
        callbacks.on_log(OFDIUM_LOG_WARNING, msg.c_str(), callbacks.user_data);
    }
    catch (...) {
        log_report_literal(callbacks, fallback);
    }
}

// 报告写失败不影响转换结果：整个函数 noexcept，任何异常（含 platform.report 注入的
// bad_alloc、JSON 序列化失败、错误文本分配失败）都只通过日志回调告警，最终兜底不再分配。
void write_report_if_requested(const ConvertOptions& options, const CallbackSink& callbacks,
                               const Report& report) noexcept
{
    if (!options.has_report_path) return;
    try {
        std::string json;
        std::string err;
        try {
            json = report::to_json(report);
        }
        catch (...) {
            log_report_literal(callbacks, "failed to serialize report");
            return;
        }
        if (!platform::write_file_atomic(options.report_path, json.data(), json.size(), err)) {
            log_report_warning(callbacks, "failed to write report", err.c_str());
        }
    }
    catch (...) {
        log_report_literal(callbacks, "failed to write report");
    }
}

// writer 的失败分类（ZIP32 超限 / I/O / INTERNAL）；OOM 以 bad_alloc 传播。
ofdium_error_code writer_error_code(const ofd::StreamWriter& writer, ofdium_error_code fallback) noexcept
{
    const ofdium_error_code code = writer.last_error_code();
    return code == OFDIUM_OK ? fallback : code;
}

// 未缩小仅表示优化跳过：只发 INFO 日志，不写告警、不影响结果。
void log_subset_skipped(const CallbackSink& callbacks, const EmbeddedFont& font) noexcept
{
    if (callbacks.on_log == nullptr) return;
    try {
        const std::string name = embedded_report_font_name(font);
        const std::string msg = "font '" + name + "' kept as full program: subset is not smaller than original font";
        callbacks.on_log(OFDIUM_LOG_INFO, msg.c_str(), callbacks.user_data);
    }
    catch (...) {
        // 优化跳过不是失败，日志/诊断内存不足不影响转换。
    }
}

// D-51：真实子集化失败仍保留可用的整字体程序。提交前写入顶层 FONT_SUBSET_FAILED 告警
// （不论 on_log 是否存在），并通知日志；OOM 由 writer 继续传播，不在此吞掉或降级为整字体。
void record_subset_failed(Report& report, const CallbackSink& callbacks, const EmbeddedFont& font,
                          const std::string& error_text)
{
    std::string msg = "font '" + embedded_report_font_name(font) + "' kept as full program: subset failed";
    if (!error_text.empty()) {
        msg += " (";
        msg += error_text;
        msg += ")";
    }
    // 顶层全局告警（文档级，无页号）；分配失败向上传播为 OUT_OF_MEMORY。
    report.warnings.push_back(ReportWarning{reason::kFontSubsetFailed, false, 0, msg});
    if (callbacks.on_log != nullptr) {
        // 日志消息必须带稳定原因码（与报告 code 一致）；文本构造分配失败向上传播，不吞 OOM。
        const std::string log_msg = std::string(reason::kFontSubsetFailed) + ": " + msg;
        // 仅隔离回调自身抛出的异常（含非 std）；回调抛 bad_alloc 也不得穿越 ABI。
        try {
            callbacks.on_log(OFDIUM_LOG_WARNING, log_msg.c_str(), callbacks.user_data);
        }
        catch (...) {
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
    const std::vector<std::string> mupdf_messages = doc->take_mupdf_messages();
    if (!mupdf_messages.empty()) {
        bool repaired = false;
        std::string joined;
        for (const std::string& msg : mupdf_messages) {
            if (!joined.empty()) joined += "; ";
            joined += msg;
            if (msg.find("repair") != std::string::npos || msg.find("xref") != std::string::npos) repaired = true;
        }
        record_warning(report, nullptr, callbacks, repaired ? reason::kPdfRepaired : reason::kMupdfWarning, false, 0,
                       joined);
    }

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

    // P6 阶段 B：页面级流式写出（临时文件 + 原子替换），内存只保留当前页与唯一资源元数据。
    DocumentExtras extras;
    extras.metadata = doc->metadata();
    std::vector<std::string> outline_warnings;
    const std::vector<OutlineNode> outline_src = doc->outline(&outline_warnings);
    for (const std::string& warning : outline_warnings) {
        record_warning(report, nullptr, callbacks, reason::kMupdfWarning, false, 0, warning);
    }
    OutlineRemap remapped_outline = remap_outline(outline_src, first_page, selected);
    extras.outline = std::move(remapped_outline.nodes);
    if (remapped_outline.dropped_targets > 0) {
        const std::string message = "outline truncated: " + std::to_string(remapped_outline.dropped_targets) +
                                    " bookmark target(s) outside selected page range " +
                                    std::to_string(first_page) + "-" + std::to_string(last_page) + " filtered";
        record_warning(report, nullptr, callbacks, reason::kMupdfWarning, false, 0, message);
    }

    ofd::StreamWriter writer;
    std::string writer_err;
    ofd::FontSubsetFn subset_fn = [&callbacks, &report](const EmbeddedFont& font, const std::vector<int>& gids,
                                                          std::vector<uint8_t>& out, std::string& error) {
        // 故障注入点：在调用子集器前命中，bad_alloc 经 writer 传播为 OUT_OF_MEMORY。
        ::ofdium::testing::fault_point("pipeline.subset");
        try {
            bool ok = false;
            if (::ofdium::testing::force_failure("pipeline.subset_failed")) {
                // 仅故障测试启用：构造普通子集失败，走统一的 false → FONT_SUBSET_FAILED 分支。
                error = "forced subset failure";
                ok = false;
            }
            else {
                ok = engine::subset_font_program(font, gids, out, error);
            }
            if (!ok) {
                if (error == "subset is not smaller than original font") {
                    log_subset_skipped(callbacks, font);
                }
                else {
                    // 真实失败：写顶层告警 + 日志；诊断构造分配失败向上传播为 OOM。
                    record_subset_failed(report, callbacks, font, error);
                }
            }
            return ok;
        }
        catch (const std::bad_alloc&) {
            // 内存不足由 writer 继续向上传播，最终映射 OUT_OF_MEMORY（不降级为整字体）。
            throw;
        }
        catch (const std::exception& e) {
            const char* what = e.what();
            std::string text = what != nullptr ? what : "unknown error";
            record_subset_failed(report, callbacks, font, text);
            error = text;
            return false;
        }
        catch (...) {
            const std::string text = "unknown error";
            record_subset_failed(report, callbacks, font, text);
            error = text;
            return false;
        }
    };
    if (!writer.begin(options.ofd_path, doc_id, extras, subset_fn, writer_err)) {
        throw Fatal{writer_error_code(writer, OFDIUM_ERR_IO), "failed to open output file: " + writer_err};
    }

    // 与 report.pages 一一对齐：记录每页每个报告字体条目关联的字体对象；提交后仅做无分配查询。
    std::vector<PageFontRefs> page_font_refs;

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
            PageIR page;
            page.box_pt[0] = box_pt[0];
            page.box_pt[1] = box_pt[1];
            page.box_pt[2] = box_pt[2];
            page.box_pt[3] = box_pt[3];
            page.width_mm = w_pt * kMmPerPt;
            page.height_mm = h_pt * kMmPerPt;
            // V-06：强制 RASTER 保留链接；链接告警写入 page.warnings，随后进入报告与日志。
            engine::EngineError link_err;
            if (!doc->capture_links(static_cast<int>(source_idx), page, link_err)) {
                throw Fatal{link_err.code, link_err.message};
            }

            BudgetedRender rendered;
            ofdium_error_code render_code = OFDIUM_ERR_INTERNAL;
            std::string render_msg;
            if (!render_with_budget(*doc, static_cast<int>(source_idx), w_pt, h_pt,
                                    static_cast<int>(options.fallback_dpi), options.fallback_format,
                                    options.jpeg_quality, options.max_raster_pixels, rendered, render_code,
                                    render_msg)) {
                record_page_failure(report, callbacks, reason::kRasterRenderFailed, source_page_no, render_msg);
                throw Fatal{render_code,
                            "page " + std::to_string(source_page_no) + " raster render failed: " + render_msg};
            }
            make_full_page_image(page, std::move(rendered.image));

            ReportPage rp = make_report_page(out_idx, source_page_no, "raster_forced", page.scan_page, {},
                                             static_cast<uint32_t>(rendered.dpi), ReportObjects{0, 0, 1, 0, 0});
            append_page_warnings(page, rp, report, callbacks);
            if (rendered.clamped) {
                record_warning(report, &rp, callbacks, reason::kRasterDpiClamped, true, source_page_no,
                               "raster DPI clamped by max_raster_pixels");
            }
            remap_page_links(page, first_page, selected);
            if (!writer.add_page(page, writer_err)) {
                throw Fatal{writer_error_code(writer, OFDIUM_ERR_IO), "failed to write OFD: " + writer_err};
            }
            report.pages.push_back(std::move(rp));
            page_font_refs.emplace_back();
            continue;
        }

        PageIR captured;
        engine::EngineError cap_err;
        if (!doc->capture_page(static_cast<int>(source_idx), captured, cap_err, options.font_policy,
                               options.max_ops_per_page)) {
            throw Fatal{cap_err.code, cap_err.message};
        }
        std::string vector_write_detail;
        if (captured.budget_exceeded || captured.operation_count() > options.max_ops_per_page) {
            captured.add_fallback(reason::kPageBudgetExceeded);
        }
        if (captured.fallback_reasons.empty()) {
            // 页级写出预检；失败时本页尚未进入最终资源池，等价于资源回滚后转整页回退。
            std::string preflight_error;
            if (!ofd::preflight_page(captured, preflight_error)) {
                captured.add_fallback(reason::kVectorWriteFailed);
                vector_write_detail = preflight_error;
            }
        }

        if (captured.fallback_reasons.empty()) {
            ReportPage rp = make_report_page(out_idx, source_page_no, "vector", captured.scan_page, {}, 0,
                                             ReportObjects{static_cast<uint32_t>(captured.texts.size()),
                                                           static_cast<uint32_t>(captured.paths.size()),
                                                           static_cast<uint32_t>(captured.images.size()),
                                                           static_cast<uint32_t>(captured.shadings.size()),
                                                           captured.counts.clips});
            collect_font_reports(captured, rp, report, callbacks);
            PageFontRefs refs = collect_page_font_refs(captured);
            append_page_warnings(captured, rp, report, callbacks);
            remap_page_links(captured, first_page, selected);
            if (!writer.add_page(captured, writer_err)) {
                throw Fatal{writer_error_code(writer, OFDIUM_ERR_IO), "failed to write OFD: " + writer_err};
            }
            report.pages.push_back(std::move(rp));
            page_font_refs.push_back(std::move(refs));
            continue;
        }

        if (options.mode == OFDIUM_MODE_VECTOR_ONLY) {
            std::vector<std::string> reasons = captured.fallback_reasons;
            std::sort(reasons.begin(), reasons.end());
            reasons.erase(std::unique(reasons.begin(), reasons.end()), reasons.end());
            log_fallback_reasons(callbacks, source_page_no, reasons, OFDIUM_LOG_ERROR,
                                 "vector-only mode cannot express this page", vector_write_detail);
            ReportPage rp = make_report_page(out_idx, source_page_no, "vector", captured.scan_page, reasons, 0,
                                             ReportObjects{static_cast<uint32_t>(captured.texts.size()),
                                                           static_cast<uint32_t>(captured.paths.size()),
                                                           static_cast<uint32_t>(captured.images.size()),
                                                           static_cast<uint32_t>(captured.shadings.size()),
                                                           captured.counts.clips});
            append_page_warnings(captured, rp, report, callbacks);
            // 保留既有行为：VECTOR_ONLY 失败页以 D 级触发页进入报告（失败页统计口径）。
            report.pages.push_back(std::move(rp));
            page_font_refs.emplace_back();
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
        // 所有回退先输出原因码日志，再尝试回退渲染。
        log_fallback_reasons(callbacks, source_page_no, captured.fallback_reasons, OFDIUM_LOG_WARNING,
                             "full-page raster fallback required", vector_write_detail);

        // D-53：渲染前释放失效矢量载荷（含容量），避免回退渲染期间整页路径/文字/图片/裁剪快照常驻。
        // desired_dpi、链接、诊断与扫描件参数已提取或保留在 captured 中；渲染失败仍可写回退诊断。
        // 链接随后整体移动到回退页，不复制整页 IR；文档字体缓存与提交后报告路径不受影响。
        release_vector_payload(captured);
        ::ofdium::testing::observe_point("pipeline.auto_pre_render_ir", vector_payload_residue(captured));
        ::ofdium::testing::fault_point("pipeline.auto_pre_render");

        BudgetedRender rendered;
        ofdium_error_code render_code = OFDIUM_ERR_INTERNAL;
        std::string render_msg;
        if (!render_with_budget(*doc, static_cast<int>(source_idx), w_pt, h_pt, desired_dpi,
                                options.fallback_format, options.jpeg_quality, options.max_raster_pixels, rendered,
                                render_code, render_msg)) {
            record_failure_reasons(report, source_page_no, captured.fallback_reasons);
            record_page_failure(report, callbacks, reason::kRasterRenderFailed, source_page_no, render_msg);
            throw Fatal{render_code,
                        "page " + std::to_string(source_page_no) + " raster fallback failed: " + render_msg};
        }

        PageIR fallback_page;
        fallback_page.box_pt[0] = box_pt[0];
        fallback_page.box_pt[1] = box_pt[1];
        fallback_page.box_pt[2] = box_pt[2];
        fallback_page.box_pt[3] = box_pt[3];
        fallback_page.width_mm = w_pt * kMmPerPt;
        fallback_page.height_mm = h_pt * kMmPerPt;
        fallback_page.links = std::move(captured.links);
        make_full_page_image(fallback_page, std::move(rendered.image));

        ReportPage rp = make_report_page(out_idx, source_page_no, "raster_fallback", captured.scan_page,
                                         captured.fallback_reasons, static_cast<uint32_t>(rendered.dpi),
                                         ReportObjects{0, 0, 1, 0, 0});
        append_page_warnings(captured, rp, report, callbacks);
        if (rendered.clamped) {
            record_warning(report, &rp, callbacks, reason::kRasterDpiClamped, true, source_page_no,
                           "raster DPI clamped by max_raster_pixels");
        }
        remap_page_links(fallback_page, first_page, selected);
        if (!writer.add_page(fallback_page, writer_err)) {
            throw Fatal{writer_error_code(writer, OFDIUM_ERR_IO), "failed to write OFD: " + writer_err};
        }
        report.pages.push_back(std::move(rp));
        page_font_refs.emplace_back();
    }

    if (!progress.call(OFDIUM_STAGE_FINALIZING, 0)) {
        throw Fatal{OFDIUM_ERR_CANCELLED, "conversion cancelled"};
    }

    std::vector<std::string> subset_names;
    uint64_t byte_size = 0;
    if (!writer.finish(subset_names, byte_size, writer_err)) {
        throw Fatal{writer_error_code(writer, OFDIUM_ERR_IO), "failed to build OFD: " + writer_err};
    }

    // writer.finish 已原子提交输出：以下代码必须全程不分配、不抛、不因回调异常或诊断失败反转成功。
    // 字体子集化状态按实际字体对象查询（同名异体不会误报）；页面与字体双指针只读。
    const size_t page_limit = std::min(report.pages.size(), page_font_refs.size());
    for (size_t pi = 0; pi < page_limit; ++pi) {
        ReportPage& rp = report.pages[pi];
        const PageFontRefs& refs = page_font_refs[pi];
        const size_t font_limit = std::min(rp.fonts.size(), refs.size());
        for (size_t fi = 0; fi < font_limit; ++fi) {
            if (refs[fi].empty()) continue;
            bool all_subset = true;
            for (const std::shared_ptr<const EmbeddedFont>& ref : refs[fi]) {
                if (ref == nullptr || !writer.font_was_subset(*ref)) {
                    all_subset = false;
                    break;
                }
            }
            if (all_subset) rp.fonts[fi].subset = true;
        }
    }
    report.pages_written = selected;
    report.byte_size = byte_size;
    report.error_code = OFDIUM_OK;
    report.error_message.clear();

    (void)progress.call(OFDIUM_STAGE_WRITING_REPORT, 0);
    error_message.clear();
}

// 失败收尾：错误码必须保持精确，报告/错误文本写入失败不得再抛异常或改变返回码。
ofdium_error_code finish_failure(Report& report, const ConvertOptions& options, const CallbackSink& callbacks,
                                 std::string& error_message, ofdium_error_code code, const char* fallback_text,
                                 const std::string& message) noexcept
{
    report.pages_written = 0;
    report.byte_size = 0;
    report.error_code = code;
    try {
        report.error_message = message.empty() ? std::string(fallback_text) : message;
    }
    catch (...) {
        try {
            report.error_message.clear();
        }
        catch (...) {
        }
    }
    try {
        error_message = message.empty() ? std::string(fallback_text) : message;
    }
    catch (...) {
        try {
            error_message.clear();
        }
        catch (...) {
        }
    }
    write_report_if_requested(options, callbacks, report);
    return code;
}

}  // namespace

ofdium_error_code convert_file(const ConvertOptions& options, const CallbackSink& callbacks,
                               std::string& error_message)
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
        return finish_failure(report, options, callbacks, error_message, f.code, "conversion failed", f.message);
    }
    catch (const std::bad_alloc&) {
        return finish_failure(report, options, callbacks, error_message, OFDIUM_ERR_OUT_OF_MEMORY, "out of memory",
                              std::string());
    }
    catch (const std::exception& e) {
        std::string msg;
        try {
            const char* what = e.what();
            msg = std::string("internal error: ") + (what != nullptr ? what : "");
        }
        catch (...) {
            msg.clear();
        }
        return finish_failure(report, options, callbacks, error_message, OFDIUM_ERR_INTERNAL, "internal error", msg);
    }
    catch (...) {
        return finish_failure(report, options, callbacks, error_message, OFDIUM_ERR_INTERNAL, "internal error",
                              std::string());
    }
}

}  // namespace ofdium::pipeline
