// MuPDF 自定义设备：把页面绘制事件归一化为与引擎无关的 model::PageIR。
#include "capture_internal.h"

#include "capture_clip.h"
#include "capture_png.h"
#include "capture_safe.h"
#include "fz_owner.h"
#include "model.h"
#include "p0_fault.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ofdium::engine::detail {

namespace {

using namespace ofdium::model;

// 字体资源映射键后缀：同名 PDF 字体可能同时存在“嵌入程序”和“系统引用”两种资源，
// 用 MuPDF fz_font 的 ft_substitute 标志区分，避免家族别名互相劫持。
const char kFontVariantEmbedded[] = "\x01" "E";
const char kFontVariantSystem[] = "\x01" "S";

struct SoftMask {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> alpha;
    // 蒙版图像单位正方形 -> 页面毫米（与 ImageOp::matrix 同一约定）；跨不同 CTM/旋转/偏移正确映射。
    double matrix[6] = {0, 0, 0, 0, 0, 0};
    bool has_scissor = false;
    double scissor[4] = {0, 0, 0, 0};  // 页面毫米裁剪框（clip_image_mask 的 scissor）
};

enum class FailureKind { None, MuPdf, BadAlloc, StdException, Unknown };

// 捕获失败状态：固定缓冲，错误路径不做堆分配，避免二次异常。
struct CaptureFailure {
    bool failed = false;
    FailureKind kind = FailureKind::None;
    char message[256] = {};
};

// 裁剪栈帧：对应 MuPDF 的一次 clip 压栈；prev_node 记录压栈前共享节点索引用于 O(1) 弹栈恢复。
// 软图片蒙版仅由当前栈帧持有，出栈即释放 shared_ptr 并归还累计字节。
struct ClipFrame {
    int prev_node = -1;
    bool supported = false;
    std::shared_ptr<SoftMask> mask;
};

// 非平凡 C++ 状态放在独立对象里，不放进由 MuPDF calloc 分配的 CaptureDevice。
struct CaptureState {
    std::vector<ClipFrame> clip_stack;
    ClipBudget clip_budget;
    std::map<std::string, CapturedFontInfo> fonts;
    CaptureFailure failure;
};

struct CaptureDevice {
    fz_device super;
    PageIR* page = nullptr;
    double origin_x = 0.0;  // 页面 bound.x0（pt）
    double origin_y = 0.0;  // 页面 bound.y0（pt）
    int clip_depth = 0;
    int mask_depth = 0;
    int group_depth = 0;
    int tile_depth = 0;
    int layer_depth = 0;
    int current_clip_set = -1;
    ofdium_font_policy font_policy = OFDIUM_FONT_POLICY_AUTO;
    fz_colorspace* rgb = nullptr;   // 设备 RGB 色彩空间（捕获入口一次性安全获取）
    fz_colorspace* gray = nullptr;  // 设备灰度色彩空间
    CaptureState* state = nullptr;
    CaptureCache* cache = nullptr;  // 文档级缓存（字体程序/替换字体），跨页共享
};

void set_failure_kind(CaptureDevice* dev, FailureKind kind, const char* msg) noexcept
{
    if (dev == nullptr || dev->state == nullptr) return;
    CaptureFailure& f = dev->state->failure;
    if (f.failed) return;
    f.failed = true;
    f.kind = kind;
    copy_error_text(f.message, sizeof(f.message), msg != nullptr ? msg : "capture failure");
}

void set_failure(CaptureDevice* dev, const char* msg) noexcept
{
    set_failure_kind(dev, FailureKind::MuPdf, msg);
}

// 顶层路径（不在 MuPDF 回调/fz_try 内）遇到真实 MuPDF OOM 时统一抛 std::bad_alloc，
// 由 engine 映射为 OFDIUM_ERR_OUT_OF_MEMORY；普通错误保持原有返回/降级语义。
inline bool failed_or_oom(SafeCall r)
{
    if (r.oom) throw std::bad_alloc{};
    return !r.ok;
}

// 回调用包装：失败时记录结构化失败原因；OOM 记为 BadAlloc，由捕获入口在安全退出
// fz_run_page 后统一抛 bad_alloc，绝不在 MuPDF C 栈帧内抛 C++ 异常。
inline void record_safe_failure(CaptureDevice* dev, SafeCall r, const char* err, const char* fallback) noexcept
{
    const char* msg = (err != nullptr && err[0] != '\0') ? err : fallback;
    set_failure_kind(dev, r.oom ? FailureKind::BadAlloc : FailureKind::MuPdf, msg);
}

// 仅为真实 MuPDF OOM 记录 BadAlloc；普通错误保留调用方原有的显式回退逻辑。
inline void note_safe_oom(CaptureDevice* dev, SafeCall r, const char* fallback) noexcept
{
    if (!r.oom) return;
    set_failure_kind(dev, FailureKind::BadAlloc, fallback);
}

// 设备回调统一隔离 C++ 异常：异常不得跨越 MuPDF C 栈帧；失败记录后由捕获入口传播。
template <typename Fn>
void run_device_callback(CaptureDevice* dev, const char* op, Fn&& fn) noexcept
{
    if (dev == nullptr || dev->state == nullptr || dev->state->failure.failed) return;
    try {
        ::ofdium::testing::fault_point("capture.callback");
        fn();
    }
    catch (const std::bad_alloc&) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "out of memory in device callback: %s", op != nullptr ? op : "?");
        set_failure_kind(dev, FailureKind::BadAlloc, buf);
    }
    catch (const std::exception& e) {
        char buf[224];
        std::snprintf(buf, sizeof(buf), "%s: %s", op != nullptr ? op : "device callback",
                      e.what() != nullptr ? e.what() : "std::exception");
        set_failure_kind(dev, FailureKind::StdException, buf);
    }
    catch (...) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "unknown C++ exception in device callback: %s",
                      op != nullptr ? op : "?");
        set_failure_kind(dev, FailureKind::Unknown, buf);
    }
}

double mm_x(const CaptureDevice* dev, double x)
{
    return (x - dev->origin_x) * kMmPerPt;
}

double mm_y(const CaptureDevice* dev, double y)
{
    return (y - dev->origin_y) * kMmPerPt;
}

// 裁剪预算超限：沿用 PageIR::budget_exceeded 与稳定回退码 PAGE_BUDGET_EXCEEDED，
// 并附可诊断 warning。此函数不加 noexcept：诊断写入的分配失败应作为真实 OOM
// 由 run_device_callback 记录为 BadAlloc 并最终抛 bad_alloc，不得降级为普通错误。
void mark_clip_budget_exceeded(CaptureDevice* dev, const char* detail)
{
    if (dev == nullptr || dev->page == nullptr) return;
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    page.budget_exceeded = true;
    page.add_fallback(reason::kPageBudgetExceeded);
    page.add_warning(reason::kPageBudgetExceeded, detail != nullptr ? detail : "clip budget exceeded");
}

// 计算当前有效裁剪链（从根到 clip_set）的路径命令总数；饱和到上限，防止中间值溢出。
// 节点约定 parent < 当前索引；遇到损坏/成环链立即停止，避免无限循环。
size_t clip_chain_cmds(const PageIR& page, int clip_set) noexcept
{
    size_t total = 0;
    int cur = clip_set;
    size_t steps = 0;
    while (cur >= 0 && static_cast<size_t>(cur) < page.clip_sets.size() && steps < kMaxClipNodesPerPage) {
        const ClipNode& node = page.clip_sets[static_cast<size_t>(cur)];
        const size_t n = node.path.cmds.size();
        if (total >= kMaxClipEffectiveCmdsPerPage || n > kMaxClipEffectiveCmdsPerPage - total) {
            return kMaxClipEffectiveCmdsPerPage;
        }
        total += n;
        if (node.parent >= cur) break;
        cur = node.parent;
        ++steps;
    }
    return total;
}

// 逐图元记账：每个写出图元按当前有效裁剪链命令总数累计，限制单页 XML 的 Clips 展开规模。
// 未处于裁剪中时不计费；返回 false 表示已标记预算超限回退，调用方不得继续记录该图元。
bool account_clip_reference(CaptureDevice* dev)
{
    if (dev == nullptr || dev->page == nullptr) return false;
    if (dev->page->budget_exceeded) return false;
    if (dev->current_clip_set < 0) return true;
    const size_t chain = clip_chain_cmds(*dev->page, dev->current_clip_set);
    if (!dev->state->clip_budget.consume_clip_reference(chain)) {
        mark_clip_budget_exceeded(dev, "effective clip chain command budget exceeded");
        return false;
    }
    return true;
}

// 偶奇裁剪归一化实现位于 capture_geometry.h（纯几何、可单元测试）。

void push_supported_clip(CaptureDevice* dev, std::vector<PathCmd>&& cmds, const double bbox[4], bool even_odd)
{
    CaptureState& st = *dev->state;
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    if (!st.clip_budget.check_depth(st.clip_stack.size())) {
        mark_clip_budget_exceeded(dev, "clip stack depth limit 256 exceeded");
        return;
    }
    // 仅登记共享节点（命令数已在遍历时统一计费一次，避免成功路径双扣）；
    // 父索引共享避免深层/重复压栈的平方复制。
    if (!st.clip_budget.try_count_node()) {
        mark_clip_budget_exceeded(dev, "clip node budget exceeded");
        return;
    }
    ClipPath cp;
    cp.cmds = std::move(cmds);
    cp.even_odd = even_odd;
    cp.bbox[0] = bbox[0];
    cp.bbox[1] = bbox[1];
    cp.bbox[2] = bbox[2];
    cp.bbox[3] = bbox[3];
    ClipNode node;
    node.parent = dev->current_clip_set;
    node.path = std::move(cp);
    page.clip_sets.push_back(std::move(node));
    const int index = static_cast<int>(page.clip_sets.size()) - 1;
    ClipFrame frame;
    frame.prev_node = dev->current_clip_set;
    frame.supported = true;
    st.clip_stack.push_back(std::move(frame));
    dev->current_clip_set = index;
    page.counts.clips++;
}

void push_unsupported_clip(CaptureDevice* dev, const char* reason, bool stroke, bool text, bool image)
{
    CaptureState& st = *dev->state;
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    if (!st.clip_budget.check_depth(st.clip_stack.size())) {
        mark_clip_budget_exceeded(dev, "clip stack depth limit 256 exceeded");
        return;
    }
    ClipFrame frame;
    frame.prev_node = dev->current_clip_set;
    frame.supported = false;
    st.clip_stack.push_back(std::move(frame));
    page.counts.clips++;
    if (stroke) page.counts.stroke_clips++;
    if (text) page.counts.text_clips++;
    if (image) page.counts.image_clips++;
    page.add_fallback(reason);
}

// 软图片蒙版裁剪：登记一个不改变共享裁剪节点的栈帧，并持有蒙版直至弹栈归还。
void push_mask_clip(CaptureDevice* dev, std::shared_ptr<SoftMask> mask)
{
    CaptureState& st = *dev->state;
    PageIR& page = *dev->page;
    ClipFrame frame;
    frame.prev_node = dev->current_clip_set;
    frame.supported = false;
    frame.mask = std::move(mask);
    st.clip_stack.push_back(std::move(frame));
    page.counts.clips++;
    page.counts.image_clips++;
}

// D-57：按当前裁剪栈一次性准备活跃软蒙版采样器（完成矩阵求逆/尺寸校验），
// 像素循环内只做映射与查表。蒙版对象由 clip_stack 帧保证生命周期覆盖本次回调。
std::vector<SoftMaskSampler> prepare_active_soft_masks(const CaptureDevice* dev, bool& all_valid)
{
    all_valid = true;
    std::vector<SoftMaskSampler> out;
    for (const ClipFrame& frame : dev->state->clip_stack) {
        if (frame.mask == nullptr) continue;
        const SoftMask& mask = *frame.mask;
        SoftMaskSampler sampler;
        if (!init_soft_mask_sampler(mask.matrix, mask.has_scissor, mask.scissor, mask.w, mask.h, mask.alpha,
                                    sampler)) {
            all_valid = false;
            return {};
        }
        out.push_back(sampler);
    }
    return out;
}

bool has_active_soft_mask(const CaptureDevice* dev) noexcept
{
    for (const ClipFrame& frame : dev->state->clip_stack) {
        if (frame.mask != nullptr) return true;
    }
    return false;
}

void union_bbox(double dst[4], bool& have, const double src[4])
{
    if (!have) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = src[3];
        have = true;
        return;
    }
    dst[0] = std::min(dst[0], src[0]);
    dst[1] = std::min(dst[1], src[1]);
    dst[2] = std::max(dst[2], src[2]);
    dst[3] = std::max(dst[3], src[3]);
}

bool colorspace_is_direct(const CaptureDevice* dev, fz_colorspace* cs)
{
    return cs == nullptr || cs == dev->rgb || cs == dev->gray;
}

// 颜色转换失败记录页面失败，不静默输出黑色。
bool to_rgb(fz_context* ctx, const CaptureDevice* dev, fz_colorspace* cs, const float* color, Rgb& out)
{
    float rgb[3] = {0, 0, 0};
    if (cs != nullptr && color != nullptr) {
        char err[192] = {};
        const SafeCall call = safe_convert_color(ctx, cs, color, dev->rgb, rgb, err, sizeof(err));
        if (!call) {
            record_safe_failure(const_cast<CaptureDevice*>(dev), call, err, "color conversion failed");
            out = Rgb{};
            return false;
        }
    }
    const auto to_byte = [](float v) -> uint8_t {
        if (!std::isfinite(v)) return 0;
        long n = std::lround(static_cast<double>(v) * 255.0);
        if (n < 0) n = 0;
        if (n > 255) n = 255;
        return static_cast<uint8_t>(n);
    };
    out = Rgb{to_byte(rgb[0]), to_byte(rgb[1]), to_byte(rgb[2])};
    return true;
}

bool rect_valid(const fz_rect& r)
{
    return std::isfinite(r.x0) && std::isfinite(r.y0) && std::isfinite(r.x1) && std::isfinite(r.y1) &&
           r.x1 > r.x0 && r.y1 > r.y0;
}

void rect_to_mm(const CaptureDevice* dev, const fz_rect& r, double bbox[4])
{
    bbox[0] = mm_x(dev, r.x0);
    bbox[1] = mm_y(dev, r.y0);
    bbox[2] = mm_x(dev, r.x1);
    bbox[3] = mm_y(dev, r.y1);
}

int map_cap(int mu_cap)
{
    if (mu_cap == FZ_LINECAP_ROUND) return 1;
    if (mu_cap == FZ_LINECAP_SQUARE) return 2;
    return 0;
}

int map_join(int mu_join)
{
    if (mu_join == FZ_LINEJOIN_ROUND) return 1;
    if (mu_join == FZ_LINEJOIN_BEVEL) return 2;
    return 0;
}

void fill_stroke_style(StrokeStyle& style, const fz_stroke_state* stroke_state, fz_matrix ctm)
{
    float scale = fz_matrix_expansion(ctm);
    if (!(scale > 0.0f)) scale = 1.0f;
    const float lw = stroke_state != nullptr ? stroke_state->linewidth : 1.0f;
    style.line_width = static_cast<double>(lw * scale) * kMmPerPt;
    if (stroke_state != nullptr) {
        style.cap = map_cap(stroke_state->start_cap);
        style.join = map_join(stroke_state->linejoin);
        style.miter = static_cast<double>(stroke_state->miterlimit);
        style.dash_phase = static_cast<double>(stroke_state->dash_phase * scale) * kMmPerPt;
        for (int i = 0; i < stroke_state->dash_len; ++i) {
            style.dashes.push_back(static_cast<double>(stroke_state->dash_list[i] * scale) * kMmPerPt);
        }
    }
}

// ---------- 路径遍历 ----------

struct PathWalkCtx {
    fz_matrix ctm;
    const CaptureDevice* dev;
    std::vector<PathCmd>* cmds;
    size_t max_cmds = 0;  // 0 不限制；裁剪路径用剩余预算限制累计命令分配
    bool limit_exceeded = false;
    bool failed = false;
    char error[192] = {};
};

fz_point page_point(float x, float y, fz_matrix ctm)
{
    return fz_transform_point(fz_point{x, y}, ctm);
}

void push_cmd(PathWalkCtx* w, char op, int n, const fz_point* pts, int npts)
{
    if (w->max_cmds != 0 && w->cmds->size() >= w->max_cmds) {
        w->limit_exceeded = true;
        return;
    }
    PathCmd c;
    c.op = op;
    c.n = n;
    for (int i = 0; i < npts; ++i) {
        c.p[i * 2] = mm_x(w->dev, pts[i].x);
        c.p[i * 2 + 1] = mm_y(w->dev, pts[i].y);
    }
    w->cmds->push_back(c);
}

// 路径 walker 由 MuPDF C 代码回调：C++ 异常必须在此截断并记录，不能穿过 fz_walk_path。
template <typename Fn>
void run_walk_callback(PathWalkCtx* w, Fn&& fn) noexcept
{
    if (w == nullptr || w->cmds == nullptr || w->failed || w->limit_exceeded) return;
    try {
        fn();
    }
    catch (const std::bad_alloc&) {
        w->failed = true;
        copy_error_text(w->error, sizeof(w->error), "out of memory while walking path");
        set_failure_kind(const_cast<CaptureDevice*>(w->dev), FailureKind::BadAlloc, w->error);
    }
    catch (const std::exception& e) {
        w->failed = true;
        copy_error_text(w->error, sizeof(w->error), e.what());
        set_failure_kind(const_cast<CaptureDevice*>(w->dev), FailureKind::StdException, w->error);
    }
    catch (...) {
        w->failed = true;
        copy_error_text(w->error, sizeof(w->error), "unknown C++ exception while walking path");
        set_failure_kind(const_cast<CaptureDevice*>(w->dev), FailureKind::Unknown, w->error);
    }
}

void walk_moveto(fz_context*, void* arg, float x, float y) noexcept
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    run_walk_callback(w, [w, x, y]() {
        const fz_point p = page_point(x, y, w->ctm);
        push_cmd(w, 'M', 2, &p, 1);
    });
}

void walk_lineto(fz_context*, void* arg, float x, float y) noexcept
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    run_walk_callback(w, [w, x, y]() {
        const fz_point p = page_point(x, y, w->ctm);
        push_cmd(w, 'L', 2, &p, 1);
    });
}

void walk_curveto(fz_context*, void* arg, float x1, float y1, float x2, float y2, float x3, float y3) noexcept
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    run_walk_callback(w, [w, x1, y1, x2, y2, x3, y3]() {
        const fz_point pts[3] = {page_point(x1, y1, w->ctm), page_point(x2, y2, w->ctm),
                                 page_point(x3, y3, w->ctm)};
        push_cmd(w, 'B', 6, pts, 3);
    });
}

void walk_closepath(fz_context*, void* arg) noexcept
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    run_walk_callback(w, [w]() { push_cmd(w, 'C', 0, nullptr, 0); });
}

// 失败时 error 写入 MuPDF 错误或 walker C++ 异常消息；返回 false 由调用方显式传播。
bool walk_path_to_mm(fz_context* ctx, const CaptureDevice* dev, const fz_path* path, fz_matrix ctm,
                     std::vector<PathCmd>& out, char* error, size_t error_cap, size_t max_cmds = 0,
                     bool* limit_exceeded = nullptr)
{
    PathWalkCtx wc{};
    wc.ctm = ctm;
    wc.dev = dev;
    wc.cmds = &out;
    wc.max_cmds = max_cmds;
    fz_path_walker walker{};
    walker.moveto = walk_moveto;
    walker.lineto = walk_lineto;
    walker.curveto = walk_curveto;
    walker.closepath = walk_closepath;
    const SafeCall call = safe_walk_path(ctx, path, &walker, &wc, error, error_cap);
    if (!call) {
        record_safe_failure(const_cast<CaptureDevice*>(wc.dev), call, error, "failed to walk path");
        return false;
    }
    if (wc.failed) {
        copy_error_text(error, error_cap, wc.error);
        return false;
    }
    if (limit_exceeded != nullptr) *limit_exceeded = wc.limit_exceeded;
    return true;
}

void record_path(fz_context* ctx, CaptureDevice* dev, const fz_path* path, bool fill, bool stroke,
                 const fz_stroke_state* stroke_state, bool even_odd, fz_matrix ctm, fz_colorspace* cs,
                 const float* color, float alpha)
{
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    // 描边路径在非相似 CTM（非等比缩放/斜切）下，MuPDF 先在路径空间以圆笔展开再经 CTM 变换，
    // 页面中呈椭圆笔；OFD PathObject 仅支持单一标量 LineWidth，无法等价表达，必须显式回退，
    // 禁止用几何平均线宽静默输出变形描边。均匀缩放/旋转/反射（相似变换）保持原生描边。
    if (stroke && !affine_is_similarity(static_cast<double>(ctm.a), static_cast<double>(ctm.b),
                                        static_cast<double>(ctm.c), static_cast<double>(ctm.d))) {
        page.add_fallback(reason::kUnsupportedEvent);
        page.add_warning(reason::kUnsupportedEvent,
                         "non-similarity stroke transform cannot be represented by scalar LineWidth");
        return;
    }
    if (has_active_soft_mask(dev)) {
        page.add_fallback(reason::kImageClip);
    }
    if (!account_clip_reference(dev)) return;
    PathOp item;
    item.clip_set = dev->current_clip_set;
    item.fill = fill;
    item.stroke = stroke;
    item.even_odd = even_odd;
    if (!to_rgb(ctx, dev, cs, color, item.color)) return;
    if (!colorspace_is_direct(dev, cs)) {
        page.add_warning(reason::kColorConverted, "path color space converted to RGB");
    }
    item.alpha = alpha;
    if (stroke) {
        fill_stroke_style(item.stroke_style, stroke_state, ctm);
    }

    char err[256] = {};
    if (!walk_path_to_mm(ctx, dev, path, ctm, item.cmds, err, sizeof(err))) {
        set_failure(dev, err[0] != '\0' ? err : "failed to walk path");
        return;
    }
    if (item.cmds.empty()) {
        return;
    }
    fz_rect r{};
    const SafeCall bound_call = safe_bound_path(ctx, path, stroke ? stroke_state : nullptr, ctm, r, err, sizeof(err));
    if (!bound_call) {
        record_safe_failure(dev, bound_call, err, "failed to bound path");
        return;
    }
    if (!rect_valid(r)) {
        return;
    }
    rect_to_mm(dev, r, item.bbox);
    page.push_path(std::move(item));
}

// ---------- 文字 ----------

bool sfnt_names_from_name_table(const unsigned char* data, size_t len, std::string& family, std::string& ps_name);
uint16_t be16(const unsigned char* p);
uint32_t be32(const unsigned char* p);

std::string font_usage_name(const TextOp& item)
{
    std::string name = item.font_name;
    bool bold = item.bold;
    bool italic = item.italic;
    canonicalize_font(name, bold, italic);
    if (name.empty()) name = "Unknown";
    return name;
}

enum class OutlineResult { Ok, Empty, Failed };

OutlineResult outline_text_span(fz_context* ctx, CaptureDevice* dev, fz_text_span* span, fz_matrix ctm,
                               const Rgb& color, float alpha, bool fill, bool stroke,
                               const fz_stroke_state* stroke_state)
{
    PageIR& page = *dev->page;
    std::vector<PathCmd> cmds;
    double bbox[4] = {0, 0, 0, 0};
    bool have_bbox = false;
    for (int i = 0; i < span->len; ++i) {
        const fz_text_item& gi = span->items[i];
        if (gi.gid < 0) continue;
        fz_matrix tm = span->trm;
        tm.e = gi.x;
        tm.f = gi.y;
        const fz_matrix gm = fz_concat(tm, ctm);
        fz_path* glyph_path = nullptr;
        char outline_err[192] = {};
        const SafeCall outline_call =
            safe_outline_glyph(ctx, span->font, gi.gid, gm, &glyph_path, outline_err, sizeof(outline_err));
        if (!outline_call) {
            // MuPDF 取轮廓异常（区别于正常空格等无轮廓）：中止本次轮廓化，由调用方按既有原因码整页回退。
            record_safe_failure(dev, outline_call, outline_err, "cannot outline glyph");
            return OutlineResult::Failed;
        }
        if (glyph_path == nullptr) continue;  // 正常无轮廓（无 ft_face/加载失败等）沿用基线跳过
        FzOwner<const fz_path, fz_drop_path> glyph_guard(ctx, glyph_path);
        fz_rect r{};
        const SafeCall glyph_bound_call = safe_bound_path(ctx, glyph_path, nullptr, fz_identity, r);
        if (!glyph_bound_call) {
            // 轮廓包围盒异常同样触发整段回退，不能静默缺字。
            record_safe_failure(dev, glyph_bound_call, nullptr, "cannot bound glyph outline");
            return OutlineResult::Failed;
        }
        if (!rect_valid(r)) {
            continue;
        }
        double gb[4];
        rect_to_mm(dev, r, gb);
        union_bbox(bbox, have_bbox, gb);
        const size_t before = cmds.size();
        char walk_err[192] = {};
        if (!walk_path_to_mm(ctx, dev, glyph_path, fz_identity, cmds, walk_err, sizeof(walk_err))) {
            set_failure(dev, walk_err[0] != '\0' ? walk_err : "failed to walk glyph outline");
            return OutlineResult::Failed;
        }
        if (cmds.size() == before) {
            continue;
        }
    }
    if (!have_bbox || cmds.empty()) return OutlineResult::Empty;

    PathOp op;
    op.cmds = std::move(cmds);
    op.clip_set = dev->current_clip_set;
    op.fill = fill;
    op.stroke = stroke;
    op.color = color;
    op.alpha = alpha;
    if (stroke) {
        fill_stroke_style(op.stroke_style, stroke_state, ctm);
        const double margin = op.stroke_style.line_width * std::max(1.0, op.stroke_style.miter);
        bbox[0] -= margin;
        bbox[1] -= margin;
        bbox[2] += margin;
        bbox[3] += margin;
    }
    for (int i = 0; i < 4; ++i) op.bbox[i] = bbox[i];
    page.push_path(std::move(op));
    return OutlineResult::Ok;
}

uint32_t sfnt_checksum(const unsigned char* data, size_t len)
{
    uint32_t sum = 0;
    size_t words = (len + 3) / 4;
    for (size_t i = 0; i < words; ++i) {
        uint32_t word = 0;
        for (size_t k = 0; k < 4; ++k) {
            const size_t pos = i * 4 + k;
            word = (word << 8) | (pos < len ? data[pos] : 0);
        }
        sum += word;
    }
    return sum;
}

void put_be16(std::vector<uint8_t>& out, size_t pos, uint16_t v)
{
    out[pos] = static_cast<uint8_t>((v >> 8) & 0xFF);
    out[pos + 1] = static_cast<uint8_t>(v & 0xFF);
}

void put_be32(std::vector<uint8_t>& out, size_t pos, uint32_t v)
{
    out[pos] = static_cast<uint8_t>((v >> 24) & 0xFF);
    out[pos + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    out[pos + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    out[pos + 3] = static_cast<uint8_t>(v & 0xFF);
}

bool extract_ttc_subfont(const unsigned char* data, size_t len, int index, std::vector<uint8_t>& out,
                         std::string& format)
{
    out.clear();
    if (data == nullptr || len < 16 || std::memcmp(data, "ttcf", 4) != 0) return false;
    const uint32_t num_fonts = be32(data + 8);
    if (index < 0 || static_cast<uint32_t>(index) >= num_fonts || 12 + 4 * static_cast<size_t>(num_fonts) > len) {
        return false;
    }
    const size_t font_off = be32(data + 12 + 4 * static_cast<size_t>(index));
    if (font_off + 12 > len) return false;
    const uint32_t sfnt = be32(data + font_off);
    if (sfnt != 0x00010000U && sfnt != 0x4F54544FU && sfnt != 0x74727565U) return false;
    const uint16_t num_tables = be16(data + font_off + 4);
    if (num_tables == 0 || font_off + 12 + static_cast<size_t>(num_tables) * 16 > len) return false;

    struct Table {
        const unsigned char* tag;
        uint32_t checksum;
        uint32_t offset;
        uint32_t length;
    };
    std::vector<Table> tables;
    tables.reserve(num_tables);
    size_t out_size = 12 + static_cast<size_t>(num_tables) * 16;
    for (uint16_t i = 0; i < num_tables; ++i) {
        const unsigned char* rec = data + font_off + 12 + static_cast<size_t>(i) * 16;
        const uint32_t off = be32(rec + 8);
        const uint32_t ln = be32(rec + 12);
        if (off > len || ln > len - off) return false;
        tables.push_back(Table{rec, be32(rec + 4), off, ln});
        out_size = (out_size + 3) & ~static_cast<size_t>(3);
        out_size += (static_cast<size_t>(ln) + 3) & ~static_cast<size_t>(3);
    }
    out.assign(out_size, 0);
    put_be32(out, 0, sfnt);
    put_be16(out, 4, num_tables);
    uint16_t entry_selector = 0;
    while ((1u << (entry_selector + 1)) <= num_tables) ++entry_selector;
    const uint16_t search_range = static_cast<uint16_t>((1u << entry_selector) * 16u);
    put_be16(out, 6, search_range);
    put_be16(out, 8, entry_selector);
    put_be16(out, 10, static_cast<uint16_t>(num_tables * 16u - search_range));

    size_t head_off = 0;
    size_t data_pos = 12 + static_cast<size_t>(num_tables) * 16;
    for (size_t i = 0; i < tables.size(); ++i) {
        data_pos = (data_pos + 3) & ~static_cast<size_t>(3);
        const Table& t = tables[i];
        std::memcpy(out.data() + data_pos, data + t.offset, t.length);
        if (std::memcmp(t.tag, "head", 4) == 0 && t.length >= 12) {
            // 独立字体的 head.checkSumAdjustment 需重算。
            std::memset(out.data() + data_pos + 8, 0, 4);
            head_off = data_pos;
        }
        const uint32_t checksum = sfnt_checksum(out.data() + data_pos, t.length);
        const size_t rec_pos = 12 + i * 16;
        std::memcpy(out.data() + rec_pos, t.tag, 4);
        put_be32(out, rec_pos + 4, checksum);
        put_be32(out, rec_pos + 8, static_cast<uint32_t>(data_pos));
        put_be32(out, rec_pos + 12, t.length);
        data_pos += (static_cast<size_t>(t.length) + 3) & ~static_cast<size_t>(3);
    }
    if (head_off != 0) {
        const uint32_t total_checksum = sfnt_checksum(out.data(), out.size());
        put_be32(out, head_off + 8, 0xB1B0AFBAU - total_checksum);
    }
    format = (sfnt == 0x4F54544FU) ? "otf" : "ttf";
    return true;
}

bool span_needs_cjk(const fz_text_span* span)
{
    for (int i = 0; i < span->len; ++i) {
        const int ucs = span->items[i].ucs;
        if (ucs >= 0x2E80 && ucs <= 0x10FFFF) return true;
    }
    return false;
}

SubstituteSlot& substitute_slot(CaptureCache& cache, bool cjk)
{
    return cjk ? cache.substitute_cjk : cache.substitute_latin;
}

std::shared_ptr<const EmbeddedFont> ensure_substitute_font(fz_context* ctx, CaptureDevice* dev,
                                                           CaptureCache& cache, bool cjk)
{
    SubstituteSlot& slot = substitute_slot(cache, cjk);
    if (!slot.font) {
        const unsigned char* data = nullptr;
        int size = 0;
        std::vector<uint8_t> bytes;
        std::string format;
        char look_err[192] = {};
        if (cjk) {
            int subfont = 0;
            const SafeCall lookup_call =
                safe_lookup_cjk_font(ctx, FZ_ADOBE_GB, &data, size, subfont, look_err, sizeof(look_err));
            if (!lookup_call) {
                // 替换字库查找失败：维持基线可恢复性，退回系统字体引用；真实 OOM 需向上传播。
                record_safe_failure(dev, lookup_call, look_err, "cannot lookup CJK substitute font");
                return {};
            }
            if (data != nullptr && size > 0) {
                if (size >= 4 && std::memcmp(data, "ttcf", 4) == 0) {
                    std::string extracted_format;
                    if (extract_ttc_subfont(data, static_cast<size_t>(size), subfont, bytes, extracted_format)) {
                        format = extracted_format;
                    }
                    else {
                        bytes.clear();
                    }
                }
                else {
                    const uint32_t magic = be32(data);
                    const bool sfnt = magic == 0x00010000U || magic == 0x4F54544FU ||
                                      std::memcmp(data, "true", 4) == 0 || std::memcmp(data, "typ1", 4) == 0;
                    if (sfnt) {
                        bytes.assign(data, data + static_cast<size_t>(size));
                        format = (magic == 0x4F54544FU) ? "otf" : "ttf";
                    }
                }
            }
        }
        else {
            const SafeCall lookup_call =
                safe_lookup_builtin_font(ctx, "Noto Serif", &data, size, look_err, sizeof(look_err));
            if (!lookup_call) {
                // 替换字库查找失败：维持基线可恢复性，退回系统字体引用；真实 OOM 需向上传播。
                record_safe_failure(dev, lookup_call, look_err, "cannot lookup Latin substitute font");
                return {};
            }
            if (data != nullptr && size > 0) {
                const uint32_t magic = be32(data);
                bytes.assign(data, data + static_cast<size_t>(size));
                format = (magic == 0x4F54544FU) ? "otf" : "ttf";
            }
        }
        if (!bytes.empty()) {
            std::string family;
            std::string ps_name;
            if (sfnt_names_from_name_table(bytes.data(), bytes.size(), family, ps_name)) {
                if (ps_name.empty()) ps_name = family;
                if (family.empty()) family = ps_name;
                auto font = std::make_shared<EmbeddedFont>();
                font->bytes = std::move(bytes);
                font->format = format.empty() ? "ttf" : format;
                font->postscript_name = ps_name;
                font->family = family;
                slot.font = std::move(font);
            }
        }
    }
    if (slot.font && slot.fz == nullptr) {
        if (slot.font->bytes.empty() || slot.font->bytes.size() > static_cast<size_t>(INT_MAX)) {
            return slot.font;
        }
        char font_err[192] = {};
        fz_font* created = nullptr;
        const SafeCall font_call = safe_new_font_from_memory(ctx, slot.font->bytes.data(),
                                                             static_cast<int>(slot.font->bytes.size()), &created,
                                                             font_err, sizeof(font_err));
        if (!font_call) {
            // 保留基线行为：替换字体未创建时 slot.fz 保持空，调用方按缺字轮廓化回退。
            record_safe_failure(dev, font_call, font_err, "cannot create substitute font");
            return slot.font;
        }
        FzOwner<fz_font, fz_drop_font> font_guard(ctx, created);
        // 字体对象成功获取并受守卫保护后再注入故障（用于验证异常路径上的即时释放）。
        ::ofdium::testing::fault_point("capture.font");
        slot.fz = font_guard.release();
    }
    return slot.font;
}

int substitute_gid_for_ucs(fz_context* ctx, CaptureDevice* dev, fz_font* substitute, int ucs)
{
    if (substitute == nullptr || ucs <= 0 || ucs == 0xFFFD || ucs > 0x10FFFF) return -1;
    int gid = -1;
    char err[192] = {};
    const SafeCall call = safe_encode_character(ctx, substitute, ucs, gid, err, sizeof(err));
    if (!call) {
        // 保留基线行为：编码失败按缺字处理，调用方退回字形轮廓化；真实 OOM 向上传播。
        record_safe_failure(dev, call, err, "cannot encode substitute glyph");
        return -1;
    }
    return gid > 0 ? gid : -1;
}

bool needs_forced_cgtransform(fz_context* ctx, CaptureDevice* dev, fz_font* font, const TextOp& item)
{
    if (font == nullptr) return false;
    for (const Glyph& g : item.glyphs) {
        if (g.gid < 0 || g.ucs <= 0 || g.ucs == 0xFFFD || g.ucs > 0x10FFFF) continue;
        int mapped = -1;
        char err[192] = {};
        const SafeCall call = safe_encode_character(ctx, font, g.ucs, mapped, err, sizeof(err));
        if (!call) {
            // 保留基线行为：编码失败按 GID 不一致处理，强制 CGTransform；真实 OOM 向上传播。
            record_safe_failure(dev, call, err, "cannot encode glyph");
            mapped = -1;
        }
        if (mapped != g.gid) return true;
    }
    return false;
}

bool remap_glyphs_for_substitute(fz_context* ctx, CaptureDevice* dev, fz_font* substitute, TextOp& item,
                                 const char*& reason)
{
    reason = nullptr;
    if (substitute == nullptr) {
        reason = "replacement font unavailable";
        return false;
    }
    // 替换字体没有原 PDF 的连字映射，按字符逐个映射（CGTransform 转为 1:1）。
    std::vector<TextCluster> remapped;
    remapped.reserve(item.glyphs.size());
    for (size_t i = 0; i < item.glyphs.size(); ++i) {
        Glyph& g = item.glyphs[i];
        const int gid = substitute_gid_for_ucs(ctx, dev, substitute, g.ucs);
        if (gid < 0) {
            reason = "glyph missing in replacement font";
            return false;
        }
        g.gid = gid;
        remapped.push_back(TextCluster{gid, static_cast<int>(i), 1});
    }
    item.clusters = std::move(remapped);
    return true;
}

std::string embedded_font_name(const EmbeddedFont& font)
{
    if (!font.postscript_name.empty()) return font.postscript_name;
    if (!font.family.empty()) return font.family;
    return "Unknown";
}

// 判断当前 fz_font 的字体程序是否就是 PDF 资源里的嵌入字体（用于同名嵌入/系统字体歧义时判定）。
bool font_buffer_matches(fz_font* fz, const EmbeddedFont& ef)
{
    if (fz == nullptr || fz->buffer == nullptr || ef.bytes.empty()) return false;
    unsigned char* data = nullptr;
    const size_t len = fz->buffer->len;
    if (len == 0) return false;
    // fz_buffer 数据指针可能尚未物化；fz_font->buffer 是内部 buffer，直接从结构读取。
    data = fz->buffer->data;
    if (data == nullptr) return false;
    if (len == ef.bytes.size() && std::memcmp(data, ef.bytes.data(), len) == 0) return true;
    // MuPDF 对 OpenType/CFF 嵌入字体会在加载时抽取 CFF 表；比较 CFF 子表。
    if (ef.bytes.size() >= 12 && std::memcmp(ef.bytes.data(), "OTTO", 4) == 0) {
        const uint16_t num_tables = be16(ef.bytes.data() + 4);
        if (12 + static_cast<size_t>(num_tables) * 16 <= ef.bytes.size()) {
            for (uint16_t i = 0; i < num_tables; ++i) {
                const unsigned char* rec = ef.bytes.data() + 12 + static_cast<size_t>(i) * 16;
                if (std::memcmp(rec, "CFF ", 4) != 0) continue;
                const uint32_t off = be32(rec + 8);
                const uint32_t tlen = be32(rec + 12);
                if (off <= ef.bytes.size() && tlen <= ef.bytes.size() - off && len == tlen &&
                    std::memcmp(data, ef.bytes.data() + off, len) == 0) {
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

void record_text(fz_context* ctx, CaptureDevice* dev, const fz_text* text, fz_matrix ctm, fz_colorspace* cs,
                 const float* color, float alpha, bool stroke, const fz_stroke_state* stroke_state)
{
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    if (has_active_soft_mask(dev)) {
        page.add_fallback(reason::kImageClip);
    }
    Rgb rgb;
    if (!to_rgb(ctx, dev, cs, color, rgb)) return;
    if (!colorspace_is_direct(dev, cs)) {
        page.add_warning(reason::kColorConverted, "text color space converted to RGB");
    }

    for (fz_text_span* span = text->head; span != nullptr; span = span->next) {
        if (span->len <= 0 || span->font == nullptr) {
            continue;
        }
        // 每个 span 至多产生一个 TextOp（或轮廓化 PathOp），先按有效裁剪链命令数记账。
        if (!account_clip_reference(dev)) return;
        const char* fz_name = nullptr;
        char name_err[192] = {};
        const SafeCall name_call = safe_font_name(ctx, span->font, &fz_name, name_err, sizeof(name_err));
        if (!name_call) {
            record_safe_failure(dev, name_call, name_err, "cannot read font name");
            return;
        }
        const std::string raw_name = fz_name != nullptr ? fz_name : "";
        const fz_font_flags_t* flags = fz_font_flags(span->font);
        const CapturedFontInfo* info = nullptr;
        if (dev->state != nullptr) {
            const auto it_emb = dev->state->fonts.find(raw_name + kFontVariantEmbedded);
            const auto it_sys = dev->state->fonts.find(raw_name + kFontVariantSystem);
            const CapturedFontInfo* embedded_info =
                it_emb != dev->state->fonts.end() ? &it_emb->second : nullptr;
            const CapturedFontInfo* system_info = it_sys != dev->state->fonts.end() ? &it_sys->second : nullptr;
            if (embedded_info != nullptr && embedded_info->embedded != nullptr &&
                font_buffer_matches(span->font, *embedded_info->embedded)) {
                info = embedded_info;
            }
            else if (system_info != nullptr) {
                info = system_info;
            }
            else if (embedded_info != nullptr) {
                // 无系统候选且字体字节无法比对（极少见），保留嵌入程序以免丢失嵌入能力。
                info = embedded_info;
            }
            else {
                const bool prefer_system = flags != nullptr && flags->ft_substitute != 0;
                const char* first = prefer_system ? kFontVariantSystem : kFontVariantEmbedded;
                const char* second = prefer_system ? kFontVariantEmbedded : kFontVariantSystem;
                auto it = dev->state->fonts.find(raw_name + first);
                if (it == dev->state->fonts.end()) it = dev->state->fonts.find(raw_name + second);
                if (it != dev->state->fonts.end()) info = &it->second;
            }
        }
        TextOp item;
        item.glyphs.reserve(static_cast<size_t>(span->len));
        item.clusters.reserve(static_cast<size_t>(span->len));
        item.clip_set = dev->current_clip_set;
        item.fill = !stroke;
        item.stroke = stroke;
        if (stroke) {
            fill_stroke_style(item.stroke_style, stroke_state, ctm);
        }
        item.font_name = raw_name;
        if (info != nullptr) {
            if (!info->family.empty()) item.font_name = info->family;
            item.embedded = info->embedded;
            if (info->has_program && info->embedded == nullptr) {
                page.add_warning(reason::kFontProgramUnusable,
                                 "font '" + raw_name + "' program unusable: " + info->program_issue);
            }
        }
        if (flags != nullptr) {
            item.bold = flags->is_bold != 0;
            item.italic = flags->is_italic != 0;
            item.serif = flags->is_serif != 0;
            item.mono = flags->is_mono != 0;
        }
        bool is_type3 = false;
        char t3_err[192] = {};
        const SafeCall t3_call = safe_font_has_t3_procs(ctx, span->font, is_type3, t3_err, sizeof(t3_err));
        if (!t3_call) {
            record_safe_failure(dev, t3_call, t3_err, "cannot inspect Type3 font");
            return;
        }
        item.type3 = is_type3;
        if (is_type3) {
            page.counts.type3_texts++;
        }
        item.color = rgb;
        item.alpha = alpha;
        item.vertical = span->wmode != 0;

        // 文本渲染矩阵的线性部分决定字形是否可被 OFD TextObject 精确表达：
        // 只有相似变换（正交等长列，允许旋转/均匀缩放/反射）能由“单位方向 + 字号”重建；
        // 非等比缩放或斜切必须轮廓化，否则会静默变形（V-04）。
        const fz_matrix span_matrix = fz_concat(span->trm, ctm);
        const double m_a = static_cast<double>(span_matrix.a);
        const double m_b = static_cast<double>(span_matrix.b);
        const double m_c = static_cast<double>(span_matrix.c);
        const double m_d = static_cast<double>(span_matrix.d);
        const double x_len = std::hypot(m_a, m_b);
        const bool similarity = affine_is_similarity(m_a, m_b, m_c, m_d);
        if (x_len > 1e-9) {
            item.dir_x = m_a / x_len;
            item.dir_y = m_b / x_len;
        }
        else {
            item.dir_x = 1.0;
            item.dir_y = 0.0;
        }
        // MuPDF 字形空间 y 向上、页面 y 向下，正常文字行列式为负；正行列式为镜像/反射。
        item.mirrored = similarity && (m_a * m_d - m_b * m_c) > 0.0;
        if (item.dir_y != 0.0 || item.dir_x < 0.0 || span_matrix.a <= 0.0f ||
            std::fabs(span_matrix.b) > 1e-3f * static_cast<float>(std::max(1.0, x_len))) {
            item.rotated = true;
        }
        const double span_size_pt = x_len > 1e-9 ? x_len : 0.0;
        // 非相似变换下的描边文字同样无法用标量线宽表达椭圆笔（轮廓化也会退化为等宽描边），
        // 必须显式回退；填充文字仍可精确轮廓化。
        if (stroke && !similarity) {
            page.add_fallback(reason::kUnsupportedEvent);
            page.add_warning(reason::kUnsupportedEvent,
                             "non-similarity stroke text transform cannot be represented by scalar LineWidth");
            continue;
        }

        bool have_bbox = false;
        bool unmapped = false;
        fz_rect union_rect{1e30f, 1e30f, -1e30f, -1e30f};

        for (int i = 0; i < span->len; ++i) {
            const fz_text_item& gi = span->items[i];
            fz_matrix tm = span->trm;
            tm.e = gi.x;
            tm.f = gi.y;
            const fz_matrix gm = fz_concat(tm, ctm);
            const fz_point origin = page_point(0.0f, 0.0f, gm);
            const int glyph_index = static_cast<int>(item.glyphs.size());

            // MuPDF 对“一个字形映射为多个 Unicode 字符”（连字）会在真实字形后追加
            // gid=-1 的占位字符项，它们共享同一个绘制原点；归并为一个字形簇。
            if (gi.gid < 0 && gi.ucs >= 0) {
                item.glyphs.push_back(Glyph{gi.gid, gi.ucs, mm_x(dev, origin.x), mm_y(dev, origin.y)});
                if (!item.clusters.empty()) {
                    item.clusters.back().char_count++;
                }
                else {
                    item.clusters.push_back(TextCluster{-1, glyph_index, 1});
                }
                continue;
            }

            item.glyphs.push_back(Glyph{gi.gid, gi.ucs, mm_x(dev, origin.x), mm_y(dev, origin.y)});
            item.clusters.push_back(TextCluster{gi.gid, glyph_index, 1});

            const int ucs = gi.ucs;
            if (ucs <= 0 || ucs == 0xFFFD || ucs > 0x10FFFF) {
                unmapped = true;
                page.counts.unmapped_unicode++;
            }
            if (gi.gid >= 0) {
                fz_rect gr{};
                char bound_err[192] = {};
                const SafeCall glyph_bound_call =
                    safe_bound_glyph(ctx, span->font, gi.gid, gm, gr, bound_err, sizeof(bound_err));
                if (!glyph_bound_call) {
                    record_safe_failure(dev, glyph_bound_call, bound_err, "cannot bound glyph");
                    return;
                }
                if (rect_valid(gr)) {
                    if (!have_bbox) {
                        union_rect = gr;
                        have_bbox = true;
                    }
                    else {
                        union_rect.x0 = std::min(union_rect.x0, gr.x0);
                        union_rect.y0 = std::min(union_rect.y0, gr.y0);
                        union_rect.x1 = std::max(union_rect.x1, gr.x1);
                        union_rect.y1 = std::max(union_rect.y1, gr.y1);
                    }
                }
            }
        }

        if (item.rotated) {
            page.counts.rotated_texts++;
        }
        if (unmapped) {
            page.add_warning(reason::kUnmappedUnicode,
                             "font '" + raw_name + "' has glyphs without reliable Unicode mapping");
        }
        if (item.glyphs.empty()) {
            continue;
        }
        const double size_mm = (span_size_pt > 0.0 ? span_size_pt : 1.0) * kMmPerPt;
        item.size = size_mm;

        if (!have_bbox) {
            double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
            for (const Glyph& g : item.glyphs) {
                minx = std::min(minx, g.ox);
                maxx = std::max(maxx, g.ox + size_mm);
                miny = std::min(miny, g.oy - size_mm);
                maxy = std::max(maxy, g.oy + size_mm * 0.3);
            }
            item.bbox[0] = minx;
            item.bbox[1] = miny;
            item.bbox[2] = maxx;
            item.bbox[3] = maxy;
        }
        else {
            rect_to_mm(dev, union_rect, item.bbox);
        }
        if (!(item.bbox[2] > item.bbox[0] && item.bbox[3] > item.bbox[1])) {
            continue;
        }

        bool has_ligature_cluster = false;
        for (const TextCluster& cluster : item.clusters) {
            if (cluster.char_count > 1) {
                has_ligature_cluster = true;
                break;
            }
        }
        enum class FontAction { Embed, System, Substitute, Outline };
        FontAction action = FontAction::System;
        if (!similarity) {
            // 非等比/斜切文字用 OFD TextObject 重建会变形，优先精确轮廓化（矢量、保真）。
            action = FontAction::Outline;
        }
        else if (unmapped || is_type3) {
            action = FontAction::Outline;
        }
        else if (has_ligature_cluster && item.embedded == nullptr &&
                 dev->font_policy != OFDIUM_FONT_POLICY_PREFER_TEXT) {
            // 非内嵌字体无法保证 GID 与阅读环境一致：多字符连字直接轮廓化以保持视觉一致。
            action = FontAction::Outline;
        }
        else if (item.embedded != nullptr) {
            action = FontAction::Embed;
        }
        else if (dev->font_policy == OFDIUM_FONT_POLICY_PREFER_VISUAL) {
            action = FontAction::Outline;
        }
        else if (dev->font_policy == OFDIUM_FONT_POLICY_PREFER_TEXT) {
            action = FontAction::Substitute;
        }

        if (action == FontAction::Outline) {
            const OutlineResult outlined =
                outline_text_span(ctx, dev, span, ctm, rgb, alpha, !stroke, stroke, stroke_state);
            if (outlined == OutlineResult::Ok) {
                page.add_font_usage(font_usage_name(item), "outlined");
                if (!similarity) {
                    page.add_warning(reason::kFontOutlined,
                                     "non-similarity text transform outlined to preserve glyph geometry");
                }
                continue;
            }
            if (outlined == OutlineResult::Empty && !similarity && !is_type3 && !unmapped) {
                // 非相似变换下无轮廓字形（例如空格）本就不产生可见像素，直接跳过。
                continue;
            }
            if (is_type3) {
                page.add_fallback(reason::kType3Font);
            }
            else if (unmapped) {
                page.add_fallback(reason::kUnmappedUnicode);
            }
            else {
                page.add_fallback(reason::kFontOutlined);
            }
            continue;
        }

        if (action == FontAction::Substitute) {
            const bool needs_cjk = span_needs_cjk(span);
            auto substitute = ensure_substitute_font(ctx, dev, *dev->cache, needs_cjk);
            if (substitute != nullptr) {
                const char* why = nullptr;
                fz_font* substitute_fz = substitute_slot(*dev->cache, needs_cjk).fz;
                if (remap_glyphs_for_substitute(ctx, dev, substitute_fz, item, why)) {
                    item.embedded = substitute;
                    item.substituted = true;
                    item.font_name = substitute->family;
                    page.add_font_usage(embedded_font_name(*substitute), "substituted");
                    page.push_text(std::move(item));
                    continue;
                }
                // 替换字库缺字时保留原字形轮廓，禁止输出错误字符或缺字。
                if (outline_text_span(ctx, dev, span, ctm, rgb, alpha, !stroke, stroke, stroke_state) ==
                    OutlineResult::Ok) {
                    page.add_font_usage(font_usage_name(item), "outlined");
                    continue;
                }
                page.add_fallback(reason::kFontOutlined);
                continue;
            }
            // 没有可用替换字库时退回系统字体引用，由阅读器匹配本机字体。
        }

        if (item.embedded != nullptr) {
            if (!item.substituted) {
                item.force_cgtransform = needs_forced_cgtransform(ctx, dev, span->font, item);
            }
            page.add_font_usage(embedded_font_name(*item.embedded), "embedded");
        }
        else {
            page.add_font_usage(font_usage_name(item), "system_reference");
        }
        page.push_text(std::move(item));
    }
}

// ---------- 图像 ----------

bool palette_entry_is(const unsigned char* entry, int n, unsigned char value) noexcept
{
    for (int i = 0; i < n; ++i) {
        if (entry[i] != value) return false;
    }
    return true;
}

// 1-bit 黑白扫描图快路径准入（D-56/D-57）：接受 Flate/RAW 的 2 色黑白 Indexed
// （base 为 DeviceRGB/DeviceGray）或 DeviceGray，以及 CCITTFaxDecode 的 DeviceGray
// （无蒙版/Decode/色键）。返回 true 时 invert 表示调色板 index 0 为白、index 1 为黑，
// 需对打包位取反才能符合 PNG 灰度 1=白 的约定。
bool classify_bilevel_image(const fz_image* img, const fz_compressed_buffer* cb, bool& invert) noexcept
{
    invert = false;
    if (img == nullptr || cb == nullptr || cb->buffer == nullptr) return false;
    const int image_type = cb->params.type;
    const bool is_fax = image_type == FZ_IMAGE_FAX;
    if (!is_fax && image_type != FZ_IMAGE_FLATE && image_type != FZ_IMAGE_RAW) return false;
    if (img->w <= 0 || img->h <= 0 || img->bpc != 1) return false;
    if (img->imagemask || img->use_decode || img->use_colorkey || img->mask != nullptr) return false;
    const fz_colorspace* cs = img->colorspace;
    if (cs == nullptr) return false;
    if (cs->type == FZ_COLORSPACE_GRAY && (cs->flags & FZ_COLORSPACE_IS_DEVICE) != 0) {
        if (is_fax) {
            // Fax 解码流以 Columns 决定行打包宽度；必须与图像宽度一致，否则尺寸校验会拒绝。
            if (cb->params.u.fax.columns != img->w) return false;
        }
        // MuPDF fax 过滤器的输出位与通用路径解包后的 0=黑/1=白一致，直接作为 PNG 灰度位。
        return true;
    }
    if (is_fax) return false;
    if (cs->type == FZ_COLORSPACE_INDEXED) {
        if (cs->u.indexed.high != 1) return false;
        const fz_colorspace* base = cs->u.indexed.base;
        const unsigned char* lookup = cs->u.indexed.lookup;
        if (base == nullptr || lookup == nullptr) return false;
        const bool base_is_rgb =
            base->type == FZ_COLORSPACE_RGB && (base->flags & FZ_COLORSPACE_IS_DEVICE) != 0 && base->n == 3;
        const bool base_is_gray =
            base->type == FZ_COLORSPACE_GRAY && (base->flags & FZ_COLORSPACE_IS_DEVICE) != 0 && base->n == 1;
        if (!base_is_rgb && !base_is_gray) return false;
        const int n = base->n;
        const bool e0_black = palette_entry_is(lookup, n, 0x00);
        const bool e0_white = palette_entry_is(lookup, n, 0xFF);
        const bool e1_black = palette_entry_is(lookup + n, n, 0x00);
        const bool e1_white = palette_entry_is(lookup + n, n, 0xFF);
        if (e0_black && e1_white) return true;
        if (e0_white && e1_black) {
            invert = true;
            return true;
        }
        return false;
    }
    return false;
}

// D-58：Flate + Predictor 15 的 1-bit 图像且无蒙版/Decode/色键时，原始 Flate 压缩流
// 本身就是含逐行 PNG filter 字节的 zlib 数据，可直接作为 PNG IDAT 复用，无需解压再压缩。
// 反色调色板（index 0=白、1=黑）通过 1-bit 索引 PNG + PLTE 保持像素语义，避免重排位流。
bool classify_flate_passthrough(const fz_image* img, const fz_compressed_buffer* cb, int& color_type,
                                uint8_t palette[6], size_t& palette_len) noexcept
{
    color_type = 0;
    palette_len = 0;
    if (img == nullptr || cb == nullptr || cb->buffer == nullptr) return false;
    if (cb->params.type != FZ_IMAGE_FLATE) return false;
    if (cb->params.u.flate.predictor != 15 || cb->params.u.flate.colors != 1 ||
        cb->params.u.flate.bpc != 1 || cb->params.u.flate.columns != img->w) {
        return false;
    }
    if (img->w <= 0 || img->h <= 0 || img->bpc != 1) return false;
    if (img->imagemask || img->use_decode || img->use_colorkey || img->mask != nullptr) return false;
    const fz_colorspace* cs = img->colorspace;
    if (cs == nullptr) return false;
    if (cs->type == FZ_COLORSPACE_GRAY && (cs->flags & FZ_COLORSPACE_IS_DEVICE) != 0) return true;
    if (cs->type != FZ_COLORSPACE_INDEXED || cs->u.indexed.high != 1) return false;
    const fz_colorspace* base = cs->u.indexed.base;
    const unsigned char* lookup = cs->u.indexed.lookup;
    if (base == nullptr || lookup == nullptr) return false;
    const bool base_is_rgb =
        base->type == FZ_COLORSPACE_RGB && (base->flags & FZ_COLORSPACE_IS_DEVICE) != 0 && base->n == 3;
    const bool base_is_gray =
        base->type == FZ_COLORSPACE_GRAY && (base->flags & FZ_COLORSPACE_IS_DEVICE) != 0 && base->n == 1;
    if (!base_is_rgb && !base_is_gray) return false;
    const int n = base->n;
    const bool e0_black = palette_entry_is(lookup, n, 0x00);
    const bool e0_white = palette_entry_is(lookup, n, 0xFF);
    const bool e1_black = palette_entry_is(lookup + n, n, 0x00);
    const bool e1_white = palette_entry_is(lookup + n, n, 0xFF);
    if (e0_black && e1_white) return true;  // 与 PNG 灰度 0=黑/1=白一致
    if (e0_white && e1_black) {
        color_type = 3;
        palette[0] = 0xFF;
        palette[1] = 0xFF;
        palette[2] = 0xFF;
        palette[3] = 0x00;
        palette[4] = 0x00;
        palette[5] = 0x00;
        palette_len = 6;
        return true;
    }
    return false;
}

enum class BilevelStatus { Ok, Fallback, Oom };

// 读取 1-bit 打包行并编码为 1-bit 灰度 PNG；任何非 OOM 异常/截断/编码失败均回退通用路径，
// 真实 OOM 通过 note_safe_oom 记录后由捕获入口统一抛 bad_alloc（不降级为普通回退）。
BilevelStatus try_bilevel_image(fz_context* ctx, CaptureDevice* dev, fz_image* img, fz_compressed_buffer* cb,
                                bool invert, std::vector<uint8_t>& png_out)
{
    const size_t row_stride = (static_cast<size_t>(img->w) + 7u) / 8u;
    if (static_cast<size_t>(img->h) > std::numeric_limits<size_t>::max() / row_stride) {
        return BilevelStatus::Fallback;
    }
    const size_t packed_size = row_stride * static_cast<size_t>(img->h);
    if (packed_size == 0) return BilevelStatus::Fallback;
    std::vector<uint8_t> packed(packed_size);
    char err[192] = {};
    fz_stream* stream_raw = nullptr;
    const SafeCall open_call = safe_open_image_decomp_stream(ctx, cb, &stream_raw, err, sizeof(err));
    if (!open_call) {
        if (open_call.oom) {
            note_safe_oom(dev, open_call, "out of memory opening bilevel image stream");
            return BilevelStatus::Oom;
        }
        return BilevelStatus::Fallback;
    }
    FzOwner<fz_stream, fz_drop_stream> stream_guard(ctx, stream_raw);
    size_t got = 0;
    const SafeCall read_call =
        safe_read_stream(ctx, stream_guard.get(), packed.data(), packed_size, got, err, sizeof(err));
    if (!read_call) {
        if (read_call.oom) {
            note_safe_oom(dev, read_call, "out of memory decoding bilevel image");
            return BilevelStatus::Oom;
        }
        return BilevelStatus::Fallback;
    }
    if (got != packed_size) return BilevelStatus::Fallback;
    if (!encode_gray1_png(img->w, img->h, packed.data(), row_stride, invert, png_out)) {
        return BilevelStatus::Fallback;
    }
    return BilevelStatus::Ok;
}

void record_image(fz_context* ctx, CaptureDevice* dev, fz_image* img, fz_matrix ctm, float alpha)
{
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    if (dev->state->failure.failed) return;
    ImageOp item;
    item.alpha = alpha;
    item.clip_set = dev->current_clip_set;

    const fz_point p00 = page_point(0, 0, ctm);
    const fz_point p10 = page_point(1, 0, ctm);
    const fz_point p01 = page_point(0, 1, ctm);
    const fz_point p11 = page_point(1, 1, ctm);
    const double x00 = mm_x(dev, p00.x);
    const double y00 = mm_y(dev, p00.y);
    const double x10 = mm_x(dev, p10.x);
    const double y10 = mm_y(dev, p10.y);
    const double x01 = mm_x(dev, p01.x);
    const double y01 = mm_y(dev, p01.y);
    const double x11 = mm_x(dev, p11.x);
    const double y11 = mm_y(dev, p11.y);
    const double det = (x10 - x00) * (y01 - y00) - (y10 - y00) * (x01 - x00);
    if (!std::isfinite(det) || std::fabs(det) < 1e-9) {
        page.add_fallback(reason::kImageDecodeFallback);
        return;
    }
    const bool axis_aligned = std::fabs(y10 - y00) < 1e-4 && std::fabs(x01 - x00) < 1e-4 &&
                              (x10 - x00) > 0.0 && (y01 - y00) > 0.0;
    if (!axis_aligned) {
        item.rotated = true;
        page.counts.rotated_images++;
    }
    item.rect[0] = std::min({x00, x10, x01, x11});
    item.rect[1] = std::min({y00, y10, y01, y11});
    item.rect[2] = std::max({x00, x10, x01, x11});
    item.rect[3] = std::max({y00, y10, y01, y11});
    item.matrix[0] = x10 - x00;
    item.matrix[1] = y10 - y00;
    item.matrix[2] = x01 - x00;
    item.matrix[3] = y01 - y00;
    item.matrix[4] = x00;
    item.matrix[5] = y00;
    item.width = img->w;
    item.height = img->h;

    bool soft_masks_valid = true;
    const auto soft_masks = prepare_active_soft_masks(dev, soft_masks_valid);
    if (!soft_masks_valid) {
        // 防御损坏蒙版：尺寸必须为正且 alpha 缓冲区覆盖全部采样；CTM 矩阵必须可逆。
        set_failure(dev, "invalid soft mask buffer");
        return;
    }

    // 图像解码/分配前先按有效裁剪链命令数记账，避免大裁剪被大量图像重复展开。
    if (!account_clip_reference(dev)) return;
    bool passthrough = false;
    char err[256] = {};
    fz_compressed_buffer* cb = nullptr;
    const SafeCall cb_call = safe_compressed_image_buffer(ctx, img, &cb, err, sizeof(err));
    if (!cb_call) {
        record_safe_failure(dev, cb_call, err, "cannot query compressed image buffer");
        return;
    }
    if (soft_masks.empty() && cb != nullptr && cb->params.type == FZ_IMAGE_JPEG && img->mask == nullptr &&
        !img->imagemask && !img->use_decode && !img->use_colorkey &&
        (img->colorspace == dev->rgb || img->colorspace == dev->gray)) {
        unsigned char* data = nullptr;
        size_t len = 0;
        const SafeCall storage_call = safe_buffer_storage(ctx, cb->buffer, &data, len, err, sizeof(err));
        if (!storage_call) {
            record_safe_failure(dev, storage_call, err, "cannot read compressed image buffer");
            return;
        }
        if (data != nullptr && len > 16) {
            // 原始压缩流直通路径：数据校验完成后注入图像故障点。
            ::ofdium::testing::fault_point("capture.image");
            item.format = "jpg";
            item.bytes.assign(data, data + len);
            item.codec = "jpeg-passthrough";
            passthrough = true;
        }
    }

    // D-56/D-58：1-bit 黑白/Indexed 扫描图直接输出 1-bit PNG；优先复用 Flate Predictor 15
    // 原始压缩流作为 IDAT（免解压/重压缩），不可复用时再走打包位重编码路径。
    bool bilevel_done = false;
    if (!passthrough && soft_masks.empty() && cb != nullptr) {
        int pass_color_type = 0;
        uint8_t pass_palette[6] = {};
        size_t pass_palette_len = 0;
        if (classify_flate_passthrough(img, cb, pass_color_type, pass_palette, pass_palette_len)) {
            unsigned char* raw_data = nullptr;
            size_t raw_len = 0;
            const SafeCall storage_call = safe_buffer_storage(ctx, cb->buffer, &raw_data, raw_len, err, sizeof(err));
            if (!storage_call) {
                if (storage_call.oom) {
                    note_safe_oom(dev, storage_call, "out of memory reading bilevel compressed stream");
                    return;
                }
            }
            else if (raw_data != nullptr && raw_len > 0 &&
                     validate_flate_as_png_idat(raw_data, raw_len, img->w, img->h) &&
                     encode_png_from_idat(img->w, img->h, pass_color_type, pass_palette, pass_palette_len,
                                          raw_data, raw_len, item.bytes)) {
                item.format = "png";
                item.codec = "png-bilevel";
                item.width = img->w;
                item.height = img->h;
                bilevel_done = true;
            }
        }
        if (!bilevel_done) {
            bool invert = false;
            if (classify_bilevel_image(img, cb, invert)) {
                const BilevelStatus status = try_bilevel_image(ctx, dev, img, cb, invert, item.bytes);
                if (status == BilevelStatus::Oom) return;
                if (status == BilevelStatus::Ok) {
                    item.format = "png";
                    item.codec = "png-bilevel";
                    item.width = img->w;
                    item.height = img->h;
                    bilevel_done = true;
                }
            }
        }
    }

    if (!passthrough && !bilevel_done) {
        int w = 0;
        int h = 0;
        fz_pixmap* pix_raw = nullptr;
        const SafeCall pix_call = safe_get_pixmap_from_image(ctx, img, &w, &h, &pix_raw, err, sizeof(err));
        if (!pix_call) {
            note_safe_oom(dev, pix_call, "out of memory decoding image");
            pix_raw = nullptr;
        }
        FzOwner<fz_pixmap, fz_drop_pixmap> pix_guard(ctx, pix_raw);
        if (pix_guard.get() != nullptr) {
            // 图像像素缓冲已获取并受守卫保护后再注入故障点。
            ::ofdium::testing::fault_point("capture.image");
            fz_pixmap* pix = pix_guard.get();
            FzOwner<fz_pixmap, fz_drop_pixmap> rgb_guard(ctx, nullptr);
            FzOwner<fz_pixmap, fz_drop_pixmap> scaled_guard(ctx, nullptr);
            FzOwner<fz_buffer, fz_drop_buffer> png_guard(ctx, nullptr);
            bool ok = true;
            int out_w = 0;
            int out_h = 0;

            if (!soft_masks.empty()) {
                // D-57/D-58：主图已为 DeviceRGB/DeviceGray 且无 alpha 时直接复用解码 pixmap；
                // 烘焙结果按 MuPDF 反预乘公式直接写入 RGBA 扫描线，并用自有 zlib 编码 PNG。
                fz_pixmap* rgb = nullptr;
                const bool direct_rgb = pix->colorspace == dev->rgb && pix->alpha == 0 && pix->n == 3;
                const bool direct_gray = pix->colorspace == dev->gray && pix->alpha == 0 && pix->n == 1;
                if (direct_rgb || direct_gray) {
                    rgb = pix;
                }
                else {
                    fz_pixmap* rgb_raw = nullptr;
                    const SafeCall rgb_convert =
                        safe_convert_pixmap(ctx, pix, dev->rgb, 0, &rgb_raw, err, sizeof(err));
                    note_safe_oom(dev, rgb_convert, "out of memory converting image for soft mask");
                    if (!rgb_convert || rgb_raw == nullptr) {
                        ok = false;
                    }
                    else {
                        rgb_guard.reset(rgb_raw);
                        rgb = rgb_guard.get();
                    }
                }
                if (ok && rgb != nullptr) {
                    const int rw = rgb->w;
                    const int rh = rgb->h;
                    const int rn = rgb->n;
                    if (rw <= 0 || rh <= 0 || rn <= 0 || rn > 4 ||
                        rgb->stride < static_cast<int>(static_cast<int64_t>(rw) * rn)) {
                        ok = false;
                    }
                    unsigned char* rp = nullptr;
                    const SafeCall rp_call =
                        ok ? safe_pixmap_samples(ctx, rgb, &rp, err, sizeof(err)) : SafeCall{true, false};
                    note_safe_oom(dev, rp_call, "out of memory accessing soft mask pixmap samples");
                    if (ok && (!rp_call || rp == nullptr)) ok = false;
                    const size_t rgba_row_bytes = 1u + static_cast<size_t>(rw) * 4u;
                    std::vector<uint8_t> rgba_rows;
                    if (ok) {
                        if (static_cast<size_t>(rh) > std::numeric_limits<size_t>::max() / rgba_row_bytes) {
                            ok = false;
                        }
                        else {
                            rgba_rows.assign(rgba_row_bytes * static_cast<size_t>(rh), 0);
                        }
                    }
                    if (ok) {
                        for (int y = 0; y < rh && ok; ++y) {
                            const unsigned char* rrow =
                                rp + static_cast<size_t>(y) * static_cast<size_t>(rgb->stride);
                            unsigned char* out_row = rgba_rows.data() + static_cast<size_t>(y) * rgba_row_bytes;
                            for (int x = 0; x < rw; ++x) {
                                const unsigned char* sp =
                                    rrow + static_cast<size_t>(x) * static_cast<size_t>(rn);
                                uint32_t opacity = 255;
                                const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(rw);
                                const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(rh);
                                double px = 0.0;
                                double py = 0.0;
                                affine_apply(item.matrix, u, v, px, py);
                                for (const SoftMaskSampler& mask : soft_masks) {
                                    uint8_t mv = 0;
                                    if (!soft_mask_sample(mask, px, py, mv)) {
                                        ok = false;
                                        break;
                                    }
                                    opacity = static_cast<uint32_t>((static_cast<uint64_t>(opacity) *
                                                                     static_cast<uint64_t>(mv)) /
                                                                    255u);
                                }
                                if (!ok) break;
                                const uint32_t cr = sp[0];
                                const uint32_t cg = rn >= 3 ? sp[1] : sp[0];
                                const uint32_t cblue = rn >= 3 ? sp[2] : sp[0];
                                const uint32_t pr =
                                    static_cast<uint32_t>((static_cast<uint64_t>(cr) * opacity) / 255u);
                                const uint32_t pg =
                                    static_cast<uint32_t>((static_cast<uint64_t>(cg) * opacity) / 255u);
                                const uint32_t pb =
                                    static_cast<uint32_t>((static_cast<uint64_t>(cblue) * opacity) / 255u);
                                // 与 MuPDF output-png.c 的反预乘公式逐位一致：
                                // inva = a ? 256*255/a : 0; out = (pre * inva + 128) >> 8。
                                const uint32_t inva = opacity != 0u ? (256u * 255u) / opacity : 0u;
                                unsigned char* dp = out_row + 1u + static_cast<size_t>(x) * 4u;
                                dp[0] = static_cast<unsigned char>((pr * inva + 128u) >> 8);
                                dp[1] = static_cast<unsigned char>((pg * inva + 128u) >> 8);
                                dp[2] = static_cast<unsigned char>((pb * inva + 128u) >> 8);
                                dp[3] = static_cast<unsigned char>(opacity);
                            }
                        }
                    }
                    if (ok) {
                        std::vector<uint8_t> encoded;
                        if (!encode_png_rgba8_raw(rw, rh, rgba_rows.data(), rgba_rows.size(), encoded)) {
                            ok = false;
                        }
                        else {
                            item.width = rw;
                            item.height = rh;
                            item.format = "png";
                            item.bytes = std::move(encoded);
                            item.codec = "png-reencoded";
                        }
                    }
                }
            }
            else {
                // 长尾图像（CMYK/ICC/Indexed/CCITT/JBIG2/JPX 等）统一解码后重编码为 PNG；
                // 非 RGB/灰度像素先显式转换到 RGB，避免把 CMYK 等多通道样本直接交给 PNG。
                fz_pixmap* encode_pix = pix;
                if (pix->colorspace != dev->rgb && pix->colorspace != dev->gray) {
                    fz_pixmap* rgb_raw = nullptr;
                    const SafeCall rgb_convert =
                        safe_convert_pixmap(ctx, pix, dev->rgb, pix->alpha ? 1 : 0, &rgb_raw, err, sizeof(err));
                    note_safe_oom(dev, rgb_convert, "out of memory converting image color space");
                    if (!rgb_convert || rgb_raw == nullptr) {
                        ok = false;
                    }
                    else {
                        rgb_guard.reset(rgb_raw);
                        encode_pix = rgb_guard.get();
                    }
                }
                int pw = 0;
                int ph = 0;
                int pn = 0;
                if (ok) {
                    pw = encode_pix->w;
                    ph = encode_pix->h;
                    pn = encode_pix->n;
                    if (pw <= 0 || ph <= 0 || pn <= 0 || pn > 8 ||
                        encode_pix->stride < static_cast<int>(static_cast<int64_t>(pw) * pn)) {
                        ok = false;
                    }
                }
                // OFDRW 对极小图像做双线性放大；对 <=16px 的像素图做最近邻整数放大，
                // 保持视觉比例不变并避免高对比小图被模糊（zc310 仍按最近邻匹配）。
                const int max_dim = std::max(pw, ph);
                if (ok && max_dim > 0 && max_dim <= 16) {
                    const int factor = (256 + max_dim - 1) / max_dim;
                    if (factor <= 0 || pw > INT_MAX / factor || ph > INT_MAX / factor) {
                        ok = false;
                    }
                    fz_pixmap* scaled_raw = nullptr;
                    const SafeCall scaled_call =
                        ok ? safe_new_pixmap(ctx, encode_pix->colorspace, pw * factor, ph * factor,
                                             encode_pix->alpha, &scaled_raw, err, sizeof(err))
                           : SafeCall{true, false};
                    note_safe_oom(dev, scaled_call, "out of memory scaling small image");
                    if (ok && (!scaled_call || scaled_raw == nullptr)) {
                        ok = false;
                    }
                    if (ok) {
                        scaled_guard.reset(scaled_raw);
                        fz_pixmap* scaled = scaled_guard.get();
                        if (scaled->n != pn ||
                            scaled->stride < static_cast<int>(static_cast<int64_t>(scaled->w) * pn)) {
                            ok = false;
                        }
                        unsigned char* ps = nullptr;
                        unsigned char* ds = nullptr;
                        const SafeCall ps_call =
                            ok ? safe_pixmap_samples(ctx, encode_pix, &ps, err, sizeof(err))
                               : SafeCall{true, false};
                        const SafeCall ds_call =
                            ok && ps_call ? safe_pixmap_samples(ctx, scaled, &ds, err, sizeof(err))
                                          : SafeCall{true, false};
                        note_safe_oom(dev, ps_call, "out of memory accessing scaled image samples");
                        note_safe_oom(dev, ds_call, "out of memory accessing scaled output samples");
                        if (ok && (!ps_call || !ds_call || ps == nullptr || ds == nullptr)) {
                            ok = false;
                        }
                        if (ok) {
                            for (int y = 0; y < ph; ++y) {
                                for (int x = 0; x < pw; ++x) {
                                    const unsigned char* sp =
                                        ps + static_cast<size_t>(y) * static_cast<size_t>(encode_pix->stride) +
                                        static_cast<size_t>(x) * static_cast<size_t>(pn);
                                    for (int dy = 0; dy < factor; ++dy) {
                                        unsigned char* drow =
                                            ds + static_cast<size_t>(y * factor + dy) *
                                                     static_cast<size_t>(scaled->stride);
                                        for (int dx = 0; dx < factor; ++dx) {
                                            std::memcpy(drow + static_cast<size_t>(x * factor + dx) *
                                                                  static_cast<size_t>(pn),
                                                        sp, static_cast<size_t>(pn));
                                        }
                                    }
                                }
                            }
                            encode_pix = scaled;
                            pw = scaled->w;
                            ph = scaled->h;
                        }
                    }
                }
                if (ok) {
                    fz_buffer* png_raw = nullptr;
                    const SafeCall png_call = safe_pixmap_as_png(ctx, encode_pix, &png_raw, err, sizeof(err));
                    note_safe_oom(dev, png_call, "out of memory encoding image PNG");
                    if (!png_call || png_raw == nullptr) {
                        ok = false;
                    }
                    else {
                        png_guard.reset(png_raw);
                        out_w = pw;
                        out_h = ph;
                    }
                }
            }

            if (ok && png_guard.get() != nullptr) {
                unsigned char* data = nullptr;
                size_t len = 0;
                const SafeCall storage_call =
                    safe_buffer_storage(ctx, png_guard.get(), &data, len, err, sizeof(err));
                note_safe_oom(dev, storage_call, "out of memory reading encoded image buffer");
                if (storage_call && data != nullptr && len > 16) {
                    item.width = out_w > 0 ? out_w : img->w;
                    item.height = out_h > 0 ? out_h : img->h;
                    item.format = "png";
                    item.bytes.assign(data, data + len);
                    item.codec = "png-reencoded";
                }
            }
        }
    }

    if (item.bytes.empty()) {
        page.add_fallback(reason::kImageDecodeFallback);
        return;
    }
    if (item.codec == "png-reencoded") {
        page.add_warning(reason::kImageReencoded, "image re-encoded as PNG");
    }
    else if (item.codec == "png-bilevel") {
        page.add_warning(reason::kImageReencoded, "bilevel image re-encoded as 1-bit PNG");
    }
    // 1-bit 灰度快路径保持原始黑白像素语义，不涉及色彩空间转换，不记录 COLOR_CONVERTED。
    if (!bilevel_done && img->colorspace != nullptr && img->colorspace != dev->rgb && img->colorspace != dev->gray) {
        page.add_warning(reason::kColorConverted, "image color space converted to RGB");
    }
    page.push_image(std::move(item));
}

// ---------- 设备回调 ----------

void cb_fill_path(fz_context* ctx, fz_device* dev_, const fz_path* path, int even_odd, fz_matrix ctm,
                  fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "fill_path", [&]() {
        record_path(ctx, dev, path, true, false, nullptr, even_odd != 0, ctm, cs, color, alpha);
    });
}

void cb_stroke_path(fz_context* ctx, fz_device* dev_, const fz_path* path, const fz_stroke_state* stroke,
                    fz_matrix ctm, fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "stroke_path", [&]() {
        record_path(ctx, dev, path, false, true, stroke, false, ctm, cs, color, alpha);
    });
}

void cb_clip_path(fz_context* ctx, fz_device* dev_, const fz_path* path, int even_odd_in, fz_matrix ctm, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "clip_path", [&]() {
        PageIR& page = *dev->page;
        // 预算超限后忽略所有裁剪事件，不触碰栈；后续 pop 也不会误弹有效外层栈帧。
        if (page.budget_exceeded) return;
        dev->clip_depth++;
        CaptureState& st = *dev->state;
        if (!st.clip_budget.try_count_clip_attempt()) {
            mark_clip_budget_exceeded(dev, "clip event budget exceeded");
            return;
        }
        // 在路径遍历与归一化前先检查深度、节点数和命令预算，避免超限后继续昂贵工作。
        if (!st.clip_budget.check_depth(st.clip_stack.size())) {
            mark_clip_budget_exceeded(dev, "clip stack depth limit 256 exceeded");
            return;
        }
        if (st.clip_budget.nodes >= kMaxClipNodesPerPage) {
            st.clip_budget.exceeded = true;
            mark_clip_budget_exceeded(dev, "clip node budget exceeded");
            return;
        }
        const size_t remaining_cmds = st.clip_budget.remaining_path_cmds();
        if (remaining_cmds == 0) {
            st.clip_budget.exceeded = true;
            mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
            return;
        }

        std::vector<PathCmd> cmds;
        char err[256] = {};
        bool walk_limit = false;
        if (!walk_path_to_mm(ctx, dev, path, ctm, cmds, err, sizeof(err), remaining_cmds, &walk_limit)) {
            // 失败也计费：遍历已产出的命令仍计入页累计路径预算。
            st.clip_budget.consume_path_cmds(cmds.size());
            set_failure(dev, err[0] != '\0' ? err : "failed to walk clip path");
            push_unsupported_clip(dev, reason::kComplexClip, false, false, false);
            return;
        }
        if (walk_limit) {
            // 触达剩余命令预算：已产出部分照常计费后停止记录，显式整页预算回退（不输出截断裁剪区）。
            st.clip_budget.consume_path_cmds(cmds.size());
            st.clip_budget.exceeded = true;
            mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
            return;
        }
        // 路径命令无论后续合法、几何非法或失败都统一在此计费一次；成功节点不重复计费。
        if (!st.clip_budget.consume_path_cmds(cmds.size())) {
            mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
            return;
        }
        fz_rect r{};
        const SafeCall bound_call = safe_bound_path(ctx, path, nullptr, ctm, r, err, sizeof(err));
        if (!bound_call) {
            record_safe_failure(dev, bound_call, err, "failed to bound clip path");
            push_unsupported_clip(dev, reason::kComplexClip, false, false, false);
            return;
        }
        bool normalized = true;
        const bool even_odd = even_odd_in != 0;
        if (even_odd) {
            size_t remaining_work = st.clip_budget.remaining_expand_work();
            const ClipNormalizeStatus status = normalize_even_odd_clip_checked(cmds, remaining_work);
            st.clip_budget.expand_work_used = kMaxClipExpandWorkPerPage - remaining_work;
            if (status == ClipNormalizeStatus::BudgetExceeded) {
                st.clip_budget.exceeded = true;
                mark_clip_budget_exceeded(dev, "clip expansion work budget exceeded");
                return;
            }
            normalized = status == ClipNormalizeStatus::Ok;
        }
        if (normalized && !cmds.empty() && rect_valid(r)) {
            double bbox[4];
            rect_to_mm(dev, r, bbox);
            push_supported_clip(dev, std::move(cmds), bbox, false);
        }
        else {
            // 空路径、零面积裁剪或无法归一化的偶奇轮廓：显式回退，避免静默放大显示区域。
            push_unsupported_clip(dev, reason::kComplexClip, false, false, false);
        }
    });
}

void cb_clip_stroke_path(fz_context* ctx, fz_device* dev_, const fz_path*, const fz_stroke_state*, fz_matrix,
                         fz_rect)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "clip_stroke_path", [&]() {
        if (dev->page->budget_exceeded) return;
        dev->clip_depth++;
        if (!dev->state->clip_budget.try_count_clip_attempt()) {
            mark_clip_budget_exceeded(dev, "clip event budget exceeded");
            return;
        }
        push_unsupported_clip(dev, reason::kStrokeClip, true, false, false);
    });
}

void cb_fill_text(fz_context* ctx, fz_device* dev_, const fz_text* text, fz_matrix ctm, fz_colorspace* cs,
                  const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "fill_text", [&]() {
        record_text(ctx, dev, text, ctm, cs, color, alpha, false, nullptr);
    });
}

void cb_stroke_text(fz_context* ctx, fz_device* dev_, const fz_text* text, const fz_stroke_state* stroke,
                    fz_matrix ctm, fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "stroke_text", [&]() {
        record_text(ctx, dev, text, ctm, cs, color, alpha, true, stroke);
    });
}

// 文字裁剪：把每个字形轮廓转换为 Path 子路径，合并为一个逐路径裁剪区。
void clip_text_to_path(fz_context* ctx, CaptureDevice* dev, const fz_text* text, fz_matrix ctm, bool stroke_clip)
{
    PageIR& page = *dev->page;
    if (page.budget_exceeded) return;
    CaptureState& st = *dev->state;
    if (st.clip_budget.nodes >= kMaxClipNodesPerPage) {
        st.clip_budget.exceeded = true;
        mark_clip_budget_exceeded(dev, "clip node budget exceeded");
        return;
    }
    const size_t remaining_cmds = st.clip_budget.remaining_path_cmds();
    if (remaining_cmds == 0) {
        st.clip_budget.exceeded = true;
        mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
        return;
    }
    std::vector<PathCmd> cmds;
    // 文字裁剪的路径命令在离开本函数时统一计费一次（成功/几何无效/失败均计费）。
    auto charge_cmds = [&]() -> bool {
        if (st.clip_budget.consume_path_cmds(cmds.size())) return true;
        mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
        return false;
    };
    double bbox[4] = {0, 0, 0, 0};
    bool have_bbox = false;
    bool outline_error = false;
    for (fz_text_span* span = text->head; span != nullptr && !outline_error; span = span->next) {
        if (span->font == nullptr) continue;
        for (int i = 0; i < span->len; ++i) {
            const fz_text_item& gi = span->items[i];
            if (gi.gid < 0) continue;
            if (cmds.size() >= remaining_cmds) {
                // 字符轮廓展开前先检查命令预算，避免超长文字裁剪无界累加；已达上限也计费。
                charge_cmds();
                st.clip_budget.exceeded = true;
                mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
                return;
            }
            fz_matrix tm = span->trm;
            tm.e = gi.x;
            tm.f = gi.y;
            const fz_matrix gm = fz_concat(tm, ctm);
            fz_path* glyph_path = nullptr;
            char outline_err[192] = {};
            const SafeCall outline_call =
                safe_outline_glyph(ctx, span->font, gi.gid, gm, &glyph_path, outline_err, sizeof(outline_err));
            if (!outline_call) {
                // MuPDF 取轮廓异常：中止并显式回退整段文字裁剪，不能静默留下错误裁剪区。
                record_safe_failure(dev, outline_call, outline_err, "cannot outline glyph for clip");
                outline_error = true;
                break;
            }
            // 正常无轮廓（空格/Type3/位图字体等）按基线跳过，最终无有效轮廓时再记录显式回退。
            if (glyph_path == nullptr) continue;
            FzOwner<const fz_path, fz_drop_path> glyph_guard(ctx, glyph_path);
            fz_rect r{};
            const SafeCall bound_call = safe_bound_path(ctx, glyph_path, nullptr, fz_identity, r);
            if (!bound_call) {
                record_safe_failure(dev, bound_call, nullptr, "cannot bound glyph outline for clip");
                outline_error = true;
                break;
            }
            if (!rect_valid(r)) {
                continue;
            }
            double gb[4];
            rect_to_mm(dev, r, gb);
            union_bbox(bbox, have_bbox, gb);
            const size_t before = cmds.size();
            char walk_err[192] = {};
            bool glyph_walk_limit = false;
            if (!walk_path_to_mm(ctx, dev, glyph_path, fz_identity, cmds, walk_err, sizeof(walk_err), remaining_cmds,
                                 &glyph_walk_limit)) {
                charge_cmds();
                set_failure(dev, walk_err[0] != '\0' ? walk_err : "failed to walk glyph clip path");
                return;
            }
            if (glyph_walk_limit) {
                charge_cmds();
                st.clip_budget.exceeded = true;
                mark_clip_budget_exceeded(dev, "clip path command budget exceeded");
                return;
            }
            if (cmds.size() == before) {
                continue;
            }
        }
    }
    if (outline_error) {
        if (!charge_cmds()) return;
        if (stroke_clip) {
            push_unsupported_clip(dev, reason::kStrokeClip, true, true, false);
        }
        else {
            push_unsupported_clip(dev, reason::kTextClip, false, true, false);
        }
        return;
    }
    if (!charge_cmds()) return;
    if (!stroke_clip && have_bbox && !cmds.empty()) {
        push_supported_clip(dev, std::move(cmds), bbox, false);
    }
    else if (stroke_clip) {
        push_unsupported_clip(dev, reason::kStrokeClip, true, true, false);
    }
    else {
        push_unsupported_clip(dev, reason::kTextClip, false, true, false);
    }
}

void cb_clip_text(fz_context* ctx, fz_device* dev_, const fz_text* text, fz_matrix ctm, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "clip_text", [&]() {
        if (dev->page->budget_exceeded) return;
        dev->clip_depth++;
        if (!dev->state->clip_budget.try_count_clip_attempt()) {
            mark_clip_budget_exceeded(dev, "clip event budget exceeded");
            return;
        }
        // 深度超限时不再展开字形轮廓，且不压入栈帧；后续 pop 因 budget_exceeded 被忽略。
        if (!dev->state->clip_budget.check_depth(dev->state->clip_stack.size())) {
            mark_clip_budget_exceeded(dev, "clip stack depth limit 256 exceeded");
            return;
        }
        clip_text_to_path(ctx, dev, text, ctm, false);
    });
}

void cb_clip_stroke_text(fz_context* ctx, fz_device* dev_, const fz_text* text, const fz_stroke_state*, fz_matrix ctm,
                         fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "clip_stroke_text", [&]() {
        if (dev->page->budget_exceeded) return;
        dev->clip_depth++;
        if (!dev->state->clip_budget.try_count_clip_attempt()) {
            mark_clip_budget_exceeded(dev, "clip event budget exceeded");
            return;
        }
        if (!dev->state->clip_budget.check_depth(dev->state->clip_stack.size())) {
            mark_clip_budget_exceeded(dev, "clip stack depth limit 256 exceeded");
            return;
        }
        clip_text_to_path(ctx, dev, text, ctm, true);
    });
}

void cb_ignore_text(fz_context* ctx, fz_device* dev_, const fz_text*, fz_matrix)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "ignore_text", [&]() { dev->page->counts.ignore_texts++; });
}

void cb_fill_shade(fz_context* ctx, fz_device* dev_, fz_shade* shade, fz_matrix ctm, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "fill_shade", [&]() {
        if (dev->page->budget_exceeded) return;
        dev->page->counts.shadings++;
        if (has_active_soft_mask(dev)) {
            // 图片/模板蒙版裁剪下的渐变填充无法用 OFD Clips 表达透明度（渐变蒙版），显式整页回退。
            dev->page->add_fallback(reason::kImageClip);
            return;
        }
        if (shade == nullptr || (shade->type != FZ_LINEAR && shade->type != FZ_RADIAL)) {
            dev->page->add_fallback(reason::kMeshShading);
            return;
        }
        if (shade->function_stride <= 0 || shade->function == nullptr) {
            dev->page->add_fallback(reason::kShading);
            return;
        }

        fz_colorspace* cs = shade->colorspace != nullptr ? shade->colorspace : dev->rgb;
        char err[192] = {};
        int ncomp = 0;
        const SafeCall cs_call = safe_colorspace_n(ctx, cs, ncomp, err, sizeof(err));
        if (!cs_call) {
            record_safe_failure(dev, cs_call, err, "cannot inspect shading color space");
            return;
        }
        if (ncomp <= 0 || ncomp > FZ_MAX_COLORS || shade->function_stride < ncomp + 1) {
            dev->page->add_fallback(reason::kShading);
            return;
        }

        Gradient grad;
        grad.radial = (shade->type == FZ_RADIAL);
        const double scale = static_cast<double>(fz_matrix_expansion(ctm)) * kMmPerPt;
        if (!(scale > 0.0) || !std::isfinite(scale)) {
            dev->page->add_fallback(reason::kShading);
            return;
        }
        if (!grad.radial) {
            // 轴向渐变的等色线在 PDF 中垂直于渐变轴；经过 CTM 后，OFD AxialShd 的等色线仍垂直于
            // 变换后的端点连线。只有页面法向量 (A^{-T} v) 与变换后轴 (A v) 平行（例如相似变换，
            // 或非等比缩放但轴沿奇异方向）时两者几何等价；一般斜切/非等比斜轴必须显式回退 SHADING。
            const double vx = static_cast<double>(shade->u.l_or_r.coords[1][0]) -
                              static_cast<double>(shade->u.l_or_r.coords[0][0]);
            const double vy = static_cast<double>(shade->u.l_or_r.coords[1][1]) -
                              static_cast<double>(shade->u.l_or_r.coords[0][1]);
            const double vlen = std::hypot(vx, vy);
            const double a = static_cast<double>(ctm.a);
            const double b = static_cast<double>(ctm.b);
            const double c = static_cast<double>(ctm.c);
            const double d = static_cast<double>(ctm.d);
            const double wx = a * vx + c * vy;
            const double wy = b * vx + d * vy;
            const double nx = d * vx - b * vy;
            const double ny = -c * vx + a * vy;
            const double wlen = std::hypot(wx, wy);
            const double nlen = std::hypot(nx, ny);
            if (!(vlen > 1e-12) || !(wlen > 1e-15) || !(nlen > 1e-15) ||
                !std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(nx) || !std::isfinite(ny)) {
                dev->page->add_fallback(reason::kShading);
                return;
            }
            const double cross = std::fabs(wx * ny - wy * nx);
            if (cross > 1e-6 * wlen * nlen) {
                dev->page->add_fallback(reason::kShading);
                return;
            }
        }
        double radial_major_scale = scale;
        if (grad.radial) {
            // PDF 径向渐变由圆定义，经任意仿射 CTM 后为同离心率/同倾角的椭圆；
            // 用 OFD RadialShd 的 Eccentricity/Angle 原生表达（不再因非均匀缩放/切变回退）。
            // A = kMm * [[a, c], [b, d]] 的奇异值给出椭圆半长轴缩放与离心率；
            // 长轴方向取最大奇异值对应的右奇异向量经 A 映射后的页面方向。
            const double a = static_cast<double>(ctm.a);
            const double b = static_cast<double>(ctm.b);
            const double c = static_cast<double>(ctm.c);
            const double d = static_cast<double>(ctm.d);
            const double qxx = a * a + b * b;
            const double qyy = c * c + d * d;
            const double qxy = a * c + b * d;
            const double half_diff = 0.5 * (qxx - qyy);
            const double disc = std::sqrt(std::max(0.0, half_diff * half_diff + qxy * qxy));
            const double trace_half = 0.5 * (qxx + qyy);
            const double lmax = trace_half + disc;
            const double lmin = trace_half - disc;
            if (!(lmax > 1e-18) || !(lmin > 0.0) || !std::isfinite(lmax) || !std::isfinite(lmin)) {
                dev->page->add_fallback(reason::kShading);
                return;
            }
            const double ratio = std::clamp(lmin / lmax, 0.0, 1.0);
            if (ratio < 1.0 - 1e-12) {
                grad.eccentricity = std::sqrt(std::max(0.0, 1.0 - ratio));
                if (grad.eccentricity >= 1.0) grad.eccentricity = 0.999999;
                double vx = 0.0;
                double vy = 0.0;
                if (std::fabs(qxy) > 1e-18 || std::fabs(qxx - qyy) > 1e-18) {
                    vx = lmax - qyy;
                    vy = qxy;
                    if (std::fabs(vx) + std::fabs(vy) < 1e-18) {
                        vx = qxy;
                        vy = lmax - qxx;
                    }
                }
                const double dx = a * vx + c * vy;
                const double dy = b * vx + d * vy;
                if (std::hypot(dx, dy) > 1e-15) {
                    double ang = std::atan2(dy, dx) * 180.0 / 3.14159265358979323846;
                    if (ang < 0.0) ang += 180.0;
                    if (ang >= 180.0) ang -= 180.0;
                    grad.angle = ang;
                }
            }
            radial_major_scale = std::sqrt(lmax) * kMmPerPt;
        }
        if (cs != dev->rgb && cs != dev->gray) {
            dev->page->add_warning(reason::kColorConverted, "shading color space converted to RGB");
        }
        if (grad.radial) {
            const fz_point p0 = page_point(shade->u.l_or_r.coords[0][0], shade->u.l_or_r.coords[0][1], ctm);
            const fz_point p1 = page_point(shade->u.l_or_r.coords[1][0], shade->u.l_or_r.coords[1][1], ctm);
            grad.start[0] = mm_x(dev, p0.x);
            grad.start[1] = mm_y(dev, p0.y);
            grad.end[0] = mm_x(dev, p1.x);
            grad.end[1] = mm_y(dev, p1.y);
            grad.start_radius = static_cast<double>(shade->u.l_or_r.coords[0][2]) * radial_major_scale;
            grad.end_radius = static_cast<double>(shade->u.l_or_r.coords[1][2]) * radial_major_scale;
            if (grad.start_radius < 0.0) grad.start_radius = -grad.start_radius;
            if (grad.end_radius < 0.0) grad.end_radius = -grad.end_radius;
        }
        else {
            const fz_point p0 = page_point(shade->u.l_or_r.coords[0][0], shade->u.l_or_r.coords[0][1], ctm);
            const fz_point p1 = page_point(shade->u.l_or_r.coords[1][0], shade->u.l_or_r.coords[1][1], ctm);
            grad.start[0] = mm_x(dev, p0.x);
            grad.start[1] = mm_y(dev, p0.y);
            grad.end[0] = mm_x(dev, p1.x);
            grad.end[1] = mm_y(dev, p1.y);
        }
        grad.extend = (shade->u.l_or_r.extend[0] ? 1 : 0) | (shade->u.l_or_r.extend[1] ? 2 : 0);

        if (!account_clip_reference(dev)) return;
        // 从 MuPDF 的 256 级函数采样表取若干色标（17 个足够平滑，避免 XML 过大）。
        const int stops = 17;
        fz_colorspace* rgb_cs = dev->rgb;
        for (int i = 0; i < stops; ++i) {
            const int sample = static_cast<int>(std::lround(i * 255.0 / (stops - 1)));
            const float* src =
                shade->function + static_cast<size_t>(sample) * static_cast<size_t>(shade->function_stride);
            float rgb[3] = {0, 0, 0};
            char cerr[192] = {};
            const SafeCall color_call = safe_convert_color(ctx, cs, src, rgb_cs, rgb, cerr, sizeof(cerr));
            if (!color_call) {
                record_safe_failure(dev, color_call, cerr, "shading color conversion failed");
                return;
            }
            const auto to_byte = [](float v) -> uint8_t {
                if (!std::isfinite(v)) return 0;
                return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
            };
            ColorStop stop;
            stop.position = static_cast<double>(i) / (stops - 1);
            stop.color = Rgb{to_byte(rgb[0]), to_byte(rgb[1]), to_byte(rgb[2])};
            grad.stops.push_back(stop);
        }
        ShadingOp op;
        op.gradient = std::move(grad);
        op.clip_set = dev->current_clip_set;
        op.alpha = static_cast<double>(alpha);
        dev->page->push_shading(std::move(op));
    });
}

void cb_fill_image(fz_context* ctx, fz_device* dev_, fz_image* img, fz_matrix ctm, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "fill_image", [&]() { record_image(ctx, dev, img, ctm, alpha); });
}

void cb_fill_image_mask(fz_context* ctx, fz_device* dev_, fz_image* img, fz_matrix ctm, fz_colorspace* cs,
                        const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "fill_image_mask", [&]() {
        PageIR& page = *dev->page;
        if (page.budget_exceeded) return;
        page.counts.image_masks++;
        if (has_active_soft_mask(dev)) {
            // 模板图自身作为颜色蒙版叠加在软图片蒙版之上，无法烘焙为单一 PNG，显式回退。
            page.add_fallback(reason::kImageClip);
            return;
        }
        if (img == nullptr) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        Rgb rgb;
        if (!to_rgb(ctx, dev, cs, color, rgb)) return;
        if (!colorspace_is_direct(dev, cs)) {
            page.add_warning(reason::kColorConverted, "stencil mask color space converted to RGB");
        }
        if (!account_clip_reference(dev)) return;

        char err[256] = {};
        fz_pixmap* mask_raw = nullptr;
        const SafeCall mask_call = safe_get_pixmap_from_image(ctx, img, nullptr, nullptr, &mask_raw, err, sizeof(err));
        if (!mask_call) {
            note_safe_oom(dev, mask_call, "out of memory decoding stencil mask");
            mask_raw = nullptr;
        }
        FzOwner<fz_pixmap, fz_drop_pixmap> mask_guard(ctx, mask_raw);
        fz_pixmap* mask = mask_guard.get();
        if (mask == nullptr || mask->w <= 0 || mask->h <= 0) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        // 蒙版像素图已获取并受守卫保护后再注入图像故障点。
        ::ofdium::testing::fault_point("capture.image");

        const int w = mask->w;
        const int h = mask->h;
        const int max_dim = std::max(w, h);
        // 参考渲染器 OFDRW 对极小图像使用双线性重采样，8×8 二值模板会被严重模糊；
        // 对极小模板做最近邻整数放大，保持几何比例不变并减少渲染器重采样伪影。
        int scale = 1;
        if (max_dim > 0 && max_dim <= 16) {
            scale = (256 + max_dim - 1) / max_dim;
        }
        if (scale <= 0 || w > INT_MAX / scale || h > INT_MAX / scale) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        const int out_w = w * scale;
        const int out_h = h * scale;
        const int n = mask->n;
        if (n <= 0 || mask->stride < static_cast<int>(static_cast<int64_t>(w) * n)) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        const bool has_alpha = mask->alpha != 0;
        if (!has_alpha && n != 1 && n < 3) {
            page.add_fallback(reason::kSoftMask);
            return;
        }

        fz_pixmap* out_raw = nullptr;
        const SafeCall out_call = safe_new_pixmap(ctx, dev->rgb, out_w, out_h, 1, &out_raw, err, sizeof(err));
        note_safe_oom(dev, out_call, "out of memory allocating stencil image pixmap");
        if (!out_call || out_raw == nullptr) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        FzOwner<fz_pixmap, fz_drop_pixmap> out_guard(ctx, out_raw);
        fz_pixmap* out = out_guard.get();
        if (out->n != 4 || out->stride < static_cast<int>(static_cast<int64_t>(out_w) * 4)) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        unsigned char* src = nullptr;
        unsigned char* dst = nullptr;
        const SafeCall src_call = safe_pixmap_samples(ctx, mask, &src, err, sizeof(err));
        const SafeCall dst_call = safe_pixmap_samples(ctx, out, &dst, err, sizeof(err));
        note_safe_oom(dev, src_call, "out of memory accessing stencil mask samples");
        note_safe_oom(dev, dst_call, "out of memory accessing stencil output samples");
        if (!src_call || !dst_call || src == nullptr || dst == nullptr) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        const float global_alpha = std::clamp(alpha, 0.0f, 1.0f);
        for (int y = 0; y < out_h; ++y) {
            const unsigned char* srow = src + static_cast<size_t>(y / scale) * static_cast<size_t>(mask->stride);
            unsigned char* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(out->stride);
            for (int x = 0; x < out_w; ++x) {
                const unsigned char* sp = srow + static_cast<size_t>(x / scale) * static_cast<size_t>(n);
                uint32_t opacity = 0;
                if (has_alpha) {
                    opacity = sp[n - 1];
                }
                else if (n == 1) {
                    opacity = sp[0];
                }
                else {
                    opacity = (static_cast<uint32_t>(sp[0]) + static_cast<uint32_t>(sp[1]) +
                               static_cast<uint32_t>(sp[2])) /
                              3u;
                }
                const uint32_t a = static_cast<uint32_t>(
                    std::lround(static_cast<double>(opacity) * static_cast<double>(global_alpha)));
                const uint32_t aa = std::min<uint32_t>(a, 255u);
                unsigned char* dp = drow + static_cast<size_t>(x) * 4u;
                dp[0] = static_cast<unsigned char>((static_cast<uint64_t>(rgb.r) * aa) / 255u);
                dp[1] = static_cast<unsigned char>((static_cast<uint64_t>(rgb.g) * aa) / 255u);
                dp[2] = static_cast<unsigned char>((static_cast<uint64_t>(rgb.b) * aa) / 255u);
                dp[3] = static_cast<unsigned char>(aa);
            }
        }
        fz_buffer* png_raw = nullptr;
        const SafeCall png_call = safe_pixmap_as_png(ctx, out, &png_raw, err, sizeof(err));
        if (!png_call) {
            note_safe_oom(dev, png_call, "out of memory encoding stencil PNG");
            png_raw = nullptr;
        }
        FzOwner<fz_buffer, fz_drop_buffer> png_guard(ctx, png_raw);

        ImageOp item;
        item.alpha = 1.0;
        item.clip_set = dev->current_clip_set;
        if (png_guard.get() != nullptr) {
            unsigned char* data = nullptr;
            size_t len = 0;
            const SafeCall storage_call =
                safe_buffer_storage(ctx, png_guard.get(), &data, len, err, sizeof(err));
            note_safe_oom(dev, storage_call, "out of memory reading stencil PNG buffer");
            if (storage_call && data != nullptr && len > 16) {
                const fz_point p00 = page_point(0, 0, ctm);
                const fz_point p10 = page_point(1, 0, ctm);
                const fz_point p01 = page_point(0, 1, ctm);
                const fz_point p11 = page_point(1, 1, ctm);
                const double x00 = mm_x(dev, p00.x);
                const double y00 = mm_y(dev, p00.y);
                const double x10 = mm_x(dev, p10.x);
                const double y10 = mm_y(dev, p10.y);
                const double x01 = mm_x(dev, p01.x);
                const double y01 = mm_y(dev, p01.y);
                const double x11 = mm_x(dev, p11.x);
                const double y11 = mm_y(dev, p11.y);
                const double det = (x10 - x00) * (y01 - y00) - (y10 - y00) * (x01 - x00);
                if (std::isfinite(det) && std::fabs(det) >= 1e-9) {
                    item.format = "png";
                    item.codec = "png-reencoded";
                    item.width = out->w;
                    item.height = out->h;
                    item.bytes.assign(data, data + len);
                    item.rect[0] = std::min({x00, x10, x01, x11});
                    item.rect[1] = std::min({y00, y10, y01, y11});
                    item.rect[2] = std::max({x00, x10, x01, x11});
                    item.rect[3] = std::max({y00, y10, y01, y11});
                    item.matrix[0] = x10 - x00;
                    item.matrix[1] = y10 - y00;
                    item.matrix[2] = x01 - x00;
                    item.matrix[3] = y01 - y00;
                    item.matrix[4] = x00;
                    item.matrix[5] = y00;
                    item.rotated = !(std::fabs(y10 - y00) < 1e-4 && std::fabs(x01 - x00) < 1e-4 &&
                                     (x10 - x00) > 0.0 && (y01 - y00) > 0.0);
                    if (item.rotated) page.counts.rotated_images++;
                }
            }
        }
        if (item.bytes.empty()) {
            page.add_fallback(reason::kSoftMask);
            return;
        }
        page.add_warning(reason::kImageReencoded, "stencil mask rasterized as RGBA PNG");
        page.push_image(std::move(item));
    });
}

void cb_clip_image_mask(fz_context* ctx, fz_device* dev_, fz_image* img, fz_matrix ctm, fz_rect scissor)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "clip_image_mask", [&]() {
        // 软图片掩码（如 PDF 图像 SMask）不能直接写为 OFD Clips：把透明度烘焙进后续图片 PNG。
        // 若后续出现路径/文字图元，则无法逐像素裁剪，整页回退 IMAGE_CLIP。
        PageIR& page = *dev->page;
        if (page.budget_exceeded) return;
        dev->clip_depth++;
        CaptureState& st = *dev->state;
        if (!st.clip_budget.try_count_clip_attempt()) {
            mark_clip_budget_exceeded(dev, "clip event budget exceeded");
            return;
        }
        if (!st.clip_budget.check_depth(st.clip_stack.size())) {
            mark_clip_budget_exceeded(dev, "clip stack depth limit 256 exceeded");
            return;
        }
        if (img == nullptr) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }
        // 昂贵解码/分配前先校验尺寸、w*h 溢出与活跃蒙版累计字节预算。
        uint64_t need_bytes = 0;
        if (!soft_mask_dimensions_valid(img->w, img->h, need_bytes)) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }
        if (!st.clip_budget.mask_fits(need_bytes)) {
            mark_clip_budget_exceeded(dev, "active soft mask byte budget exceeded");
            return;
        }
        // 记录蒙版自身 CTM（单位正方形 -> 页面毫米）与 scissor；后续图片按页面坐标逆映射采样，
        // 不再假设蒙版与目标图像共享同一像素网格/CTM。
        const fz_point m00 = page_point(0.0f, 0.0f, ctm);
        const fz_point m10 = page_point(1.0f, 0.0f, ctm);
        const fz_point m01 = page_point(0.0f, 1.0f, ctm);
        const double mx00 = mm_x(dev, m00.x);
        const double my00 = mm_y(dev, m00.y);
        const double mask_matrix[6] = {
            mm_x(dev, m10.x) - mx00, mm_y(dev, m10.y) - my00,
            mm_x(dev, m01.x) - mx00, mm_y(dev, m01.y) - my00,
            mx00, my00};
        double mask_inv[6] = {};
        if (!affine_invert(mask_matrix, mask_inv)) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }
        char err[256] = {};
        fz_pixmap* pix_raw = nullptr;
        const SafeCall pix_call = safe_get_pixmap_from_image(ctx, img, nullptr, nullptr, &pix_raw, err, sizeof(err));
        if (!pix_call) {
            note_safe_oom(dev, pix_call, "out of memory decoding image mask");
            pix_raw = nullptr;
        }
        FzOwner<fz_pixmap, fz_drop_pixmap> pix_guard(ctx, pix_raw);
        fz_pixmap* pix = pix_guard.get();
        if (pix == nullptr) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }
        uint64_t actual_bytes = 0;
        if (!soft_mask_dimensions_valid(pix->w, pix->h, actual_bytes)) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }
        // 解码后按实际尺寸登记活跃字节；后续任何失败/异常由此 RAII 归还，成功压栈后 commit。
        if (!st.clip_budget.reserve_mask(actual_bytes)) {
            mark_clip_budget_exceeded(dev, "active soft mask byte budget exceeded");
            return;
        }
        struct MaskByteReservation {
            ClipBudget* budget = nullptr;
            size_t bytes = 0;
            ~MaskByteReservation()
            {
                if (budget != nullptr && bytes != 0) budget->release_mask(bytes);
            }
            void commit() noexcept { bytes = 0; }
        } reservation{&st.clip_budget, static_cast<size_t>(actual_bytes)};

        // 蒙版像素图已获取并受守卫保护后再注入图像故障点。
        ::ofdium::testing::fault_point("capture.image");
        const int n = pix->n;
        const bool has_alpha = pix->alpha != 0;
        if (n <= 0 || pix->stride < static_cast<int>(static_cast<int64_t>(pix->w) * n) ||
            (!has_alpha && n != 1 && n < 3)) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }
        unsigned char* samples = nullptr;
        const SafeCall samples_call = safe_pixmap_samples(ctx, pix, &samples, err, sizeof(err));
        note_safe_oom(dev, samples_call, "out of memory accessing image mask samples");
        if (!samples_call || samples == nullptr) {
            push_unsupported_clip(dev, reason::kImageClip, false, false, true);
            return;
        }

        auto mask = std::make_shared<SoftMask>();
        mask->w = pix->w;
        mask->h = pix->h;
        for (int i = 0; i < 6; ++i) mask->matrix[i] = mask_matrix[i];
        if (!fz_is_infinite_rect(scissor) && std::isfinite(scissor.x0) && std::isfinite(scissor.y0) &&
            std::isfinite(scissor.x1) && std::isfinite(scissor.y1)) {
            const double sx0 = mm_x(dev, scissor.x0);
            const double sx1 = mm_x(dev, scissor.x1);
            const double sy0 = mm_y(dev, scissor.y0);
            const double sy1 = mm_y(dev, scissor.y1);
            mask->scissor[0] = std::min(sx0, sx1);
            mask->scissor[1] = std::min(sy0, sy1);
            mask->scissor[2] = std::max(sx0, sx1);
            mask->scissor[3] = std::max(sy0, sy1);
            mask->has_scissor = true;
        }
        // 尺寸已在 soft_mask_dimensions_valid 中校验且字节已登记，此处 w*h 不会溢出。
        mask->alpha.resize(static_cast<size_t>(actual_bytes));
        for (int y = 0; y < pix->h; ++y) {
            const unsigned char* row = samples + static_cast<size_t>(y) * static_cast<size_t>(pix->stride);
            for (int x = 0; x < pix->w; ++x) {
                const unsigned char* p = row + static_cast<size_t>(x) * static_cast<size_t>(n);
                uint32_t v = 0;
                if (has_alpha) {
                    v = p[n - 1];
                }
                else if (n == 1) {
                    v = p[0];
                }
                else {
                    v = (static_cast<uint32_t>(p[0]) + static_cast<uint32_t>(p[1]) + static_cast<uint32_t>(p[2])) /
                        3u;
                }
                mask->alpha[static_cast<size_t>(y) * static_cast<size_t>(mask->w) + static_cast<size_t>(x)] =
                    static_cast<uint8_t>(v);
            }
        }
        pix_guard.reset();

        push_mask_clip(dev, std::move(mask));
        reservation.commit();
    });
}

void cb_pop_clip(fz_context* ctx, fz_device* dev_)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "pop_clip", [&]() {
        // 预算超限（含超深栈拒绝压栈）后 pop 直接忽略：不弹出任何已压入的有效栈帧，
        // 避免把外层有效裁剪误退掉；页面已按 PAGE_BUDGET_EXCEEDED 整页回退。
        if (dev->page->budget_exceeded) return;
        if (dev->clip_depth > 0) dev->clip_depth--;
        CaptureState& st = *dev->state;
        if (st.clip_stack.empty()) {
            dev->current_clip_set = -1;
            return;
        }
        ClipFrame frame = std::move(st.clip_stack.back());
        st.clip_stack.pop_back();
        if (frame.mask != nullptr) {
            // 出栈归还：释放本层蒙版 shared_ptr 并归还活跃字节预算。
            const size_t bytes = static_cast<size_t>(frame.mask->w) * static_cast<size_t>(frame.mask->h);
            st.clip_budget.release_mask(bytes);
            frame.mask.reset();
        }
        // O(1) 恢复到压栈前节点（支持裁剪帧为外层节点；不支持的裁剪/蒙版帧保持同一节点）。
        dev->current_clip_set = frame.prev_node;
    });
}

void cb_begin_mask(fz_context* ctx, fz_device* dev_, fz_rect, int, fz_colorspace*, const float*, fz_color_params)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "begin_mask", [&]() {
        dev->mask_depth++;
        dev->page->counts.masks++;
        dev->page->add_fallback(reason::kSoftMask);
    });
}

void cb_end_mask(fz_context* ctx, fz_device* dev_, fz_function*)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "end_mask", [&]() {
        if (dev->mask_depth > 0) dev->mask_depth--;
    });
}

void cb_begin_group(fz_context* ctx, fz_device* dev_, fz_rect, fz_colorspace* cs, int, int knockout,
                    int blendmode, float alpha)
{
    (void)ctx;
    (void)cs;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "begin_group", [&]() {
        dev->group_depth++;
        dev->page->counts.groups++;
        // 结论（D-40）：normal 混合、组 alpha=1、非挖空的透明组（含隔离组/只声明混合色彩空间的组）
        // 直接展平与 PDF 组语义等价：source-over 合成满足结合律（(A over B) over C = A over (B over C)），
        // 隔离组在透明底上合成后再以 alpha=1 覆盖父级与逐个直接绘制结果一致；无混合时组色彩空间
        // 不参与运算。只有非 Normal 混合、组 alpha<1 或挖空组需要显式回退。
        // cs/isolated 参数仅为兼容设备回调签名，不触发回退。
        const bool blend_alpha_knockout = (blendmode != FZ_BLEND_NORMAL) || alpha < 0.999f || knockout != 0;
        if (blend_alpha_knockout) {
            dev->page->counts.nondefault_groups++;
            if (blendmode != FZ_BLEND_NORMAL) {
                dev->page->add_fallback(reason::kBlendMode);
            }
            else {
                dev->page->add_fallback(reason::kGroupTransparency);
            }
        }
    });
}

void cb_end_group(fz_context* ctx, fz_device* dev_)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "end_group", [&]() {
        if (dev->group_depth > 0) dev->group_depth--;
    });
}

int cb_begin_tile(fz_context* ctx, fz_device* dev_, fz_rect, fz_rect, float, float, fz_matrix, int, int)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    int result = 1;
    if (dev == nullptr || dev->state == nullptr || dev->state->failure.failed) return 0;
    try {
        ::ofdium::testing::fault_point("capture.callback");
        dev->tile_depth++;
        dev->page->counts.tiles++;
        dev->page->add_fallback(reason::kPattern);
        result = 1;
    }
    catch (const std::bad_alloc&) {
        set_failure_kind(dev, FailureKind::BadAlloc, "out of memory in device callback: begin_tile");
        result = 0;
    }
    catch (const std::exception& e) {
        set_failure_kind(dev, FailureKind::StdException, e.what());
        result = 0;
    }
    catch (...) {
        set_failure_kind(dev, FailureKind::Unknown, "unknown C++ exception in device callback: begin_tile");
        result = 0;
    }
    return result;
}

void cb_end_tile(fz_context* ctx, fz_device* dev_)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "end_tile", [&]() {
        if (dev->tile_depth > 0) dev->tile_depth--;
    });
}

void cb_begin_layer(fz_context* ctx, fz_device* dev_, const char*)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "begin_layer", [&]() {
        dev->layer_depth++;
        dev->page->counts.layers++;
    });
}

void cb_end_layer(fz_context* ctx, fz_device* dev_)
{
    (void)ctx;
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    run_device_callback(dev, "end_layer", [&]() {
        if (dev->layer_depth > 0) dev->layer_depth--;
    });
}

// ---------- 内嵌 TrueType 族名解析（匿名 BaseFont 支持） ----------

uint16_t be16(const unsigned char* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t be32(const unsigned char* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void append_utf16be(std::string& out, const unsigned char* p, size_t bytes)
{
    size_t i = 0;
    while (i + 2 <= bytes) {
        uint32_t cp = be16(p + i);
        i += 2;
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 2 <= bytes) {
            const uint32_t lo = be16(p + i);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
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
        else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
}

bool sfnt_names_from_name_table(const unsigned char* data, size_t len, std::string& family, std::string& ps_name)
{
    family.clear();
    ps_name.clear();
    if (data == nullptr || len < 12) return false;
    const uint32_t magic = be32(data);
    const bool sfnt = magic == 0x00010000U || magic == 0x4F54544FU /* OTTO */ ||
                      std::memcmp(data, "true", 4) == 0 || std::memcmp(data, "typ1", 4) == 0;
    if (!sfnt) return false;
    const size_t num_tables = be16(data + 4);
    if (12 + num_tables * 16 > len) return false;
    size_t name_off = 0;
    size_t name_len = 0;
    for (size_t i = 0; i < num_tables; ++i) {
        const unsigned char* rec = data + 12 + i * 16;
        if (std::memcmp(rec, "name", 4) == 0) {
            name_off = be32(rec + 8);
            name_len = be32(rec + 12);
            break;
        }
    }
    if (name_off == 0 || name_len < 6 || name_off + name_len > len) return false;
    const unsigned char* nt = data + name_off;
    const uint16_t count = be16(nt + 2);
    const uint16_t str_off = be16(nt + 4);
    if (6 + static_cast<size_t>(count) * 12 > name_len) return false;

    std::string best_family;
    std::string best_ps;
    int best_family_score = -1;
    int best_ps_score = -1;
    for (uint16_t i = 0; i < count; ++i) {
        const unsigned char* rec = nt + 6 + i * 12;
        const uint16_t platform = be16(rec + 0);
        const uint16_t language = be16(rec + 4);
        const uint16_t name_id = be16(rec + 6);
        const uint16_t length = be16(rec + 8);
        const uint16_t offset = be16(rec + 10);
        if (name_id != 1 && name_id != 6) continue;
        if (static_cast<size_t>(str_off) + offset + length > name_len) continue;
        const unsigned char* raw = nt + str_off + offset;
        std::string value;
        int score = 0;
        if (platform == 3 || platform == 0) {
            append_utf16be(value, raw, length);
            score = platform == 3 ? 30 : 20;
            if (language == 0x0409) score += 5;
        }
        else if (platform == 1) {
            value.assign(reinterpret_cast<const char*>(raw), length);
            score = 10;
        }
        else {
            continue;
        }
        if (value.empty()) continue;
        if (name_id == 1 && score > best_family_score) {
            best_family_score = score;
            best_family = value;
        }
        else if (name_id == 6 && score > best_ps_score) {
            best_ps_score = score;
            best_ps = value;
        }
    }
    family = best_family;
    ps_name = best_ps;
    return !family.empty() || !ps_name.empty();
}

bool read_font_program(fz_context* ctx, pdf_obj* stream, std::vector<uint8_t>& bytes, std::string& family,
                       std::string& ps_name, std::string& format, std::string& issue)
{
    bytes.clear();
    family.clear();
    ps_name.clear();
    format.clear();
    issue.clear();
    char err[192] = {};
    fz_buffer* buf_raw = nullptr;
    if (failed_or_oom(safe_pdf_load_stream(ctx, stream, &buf_raw, err, sizeof(err))) || buf_raw == nullptr) {
        issue = "cannot load font stream";
        return false;
    }
    FzOwner<fz_buffer, fz_drop_buffer> buf_guard(ctx, buf_raw);
    // 字体流缓冲已获取并受守卫保护后再注入字体故障点。
    ::ofdium::testing::fault_point("capture.font");
    unsigned char* data = nullptr;
    size_t len = 0;
    if (failed_or_oom(safe_buffer_storage(ctx, buf_raw, &data, len, err, sizeof(err)))) {
        issue = "cannot read font stream";
        return false;
    }
    if (data != nullptr && len > 0) {
        bytes.assign(data, data + len);
    }
    buf_guard.reset();
    if (bytes.size() < 12) {
        issue = "font stream too small";
        return false;
    }
    const uint32_t magic = be32(bytes.data());
    const bool sfnt = magic == 0x00010000U || magic == 0x4F54544FU /* OTTO */ ||
                      std::memcmp(bytes.data(), "true", 4) == 0 || std::memcmp(bytes.data(), "typ1", 4) == 0;
    if (!sfnt) {
        issue = "font program is not TrueType/OpenType (raw CFF/Type1 unsupported)";
        return false;
    }
    format = (magic == 0x4F54544FU) ? "otf" : "ttf";
    if (!sfnt_names_from_name_table(bytes.data(), bytes.size(), family, ps_name)) {
        issue = "font name table unavailable";
        return false;
    }
    if (ps_name.empty()) ps_name = family;
    if (family.empty()) family = ps_name;
    return true;
}

std::map<std::string, CapturedFontInfo> build_font_map(fz_context* ctx, fz_page* page, CaptureCache& cache)
{
    std::map<std::string, CapturedFontInfo> out;
    if (page == nullptr || page->doc == nullptr) return out;

    pdf_document* pdf_doc = nullptr;
    char err[192] = {};
    if (failed_or_oom(safe_pdf_specifics(ctx, page->doc, &pdf_doc, err, sizeof(err))) || pdf_doc == nullptr) {
        return out;
    }

    struct FontAliasEntry {
        CapturedFontInfo info;
        std::string suffix;
        std::vector<std::string> explicit_names;
        std::string family;
    };
    std::vector<FontAliasEntry> entries;

    // 字体资源遍历全部改为逐调用安全包装：任何 fz_try 都不跨 C++ 对象。
    // 与既有语义一致：资源解析失败只中止增强扫描，已收集条目仍参与别名注册。
    pdf_obj* res = nullptr;
    if (failed_or_oom(safe_pdf_page_resources(ctx, page, &res, err, sizeof(err)))) {
        return out;
    }
    pdf_obj* fonts = nullptr;
    if (res != nullptr && failed_or_oom(safe_pdf_dict_gets(ctx, res, "Font", &fonts, err, sizeof(err)))) {
        return out;
    }
    int n = 0;
    bool traversal_ok = true;
    if (fonts != nullptr) {
        bool fonts_is_dict = false;
        if (failed_or_oom(safe_pdf_is_dict(ctx, fonts, fonts_is_dict, err, sizeof(err)))) {
            traversal_ok = false;
        }
        else if (fonts_is_dict && failed_or_oom(safe_pdf_dict_len(ctx, fonts, n, err, sizeof(err)))) {
            traversal_ok = false;
        }
    }

    for (int i = 0; traversal_ok && i < n; ++i) {
        pdf_obj* raw_font = nullptr;
        if (failed_or_oom(safe_pdf_dict_get_val(ctx, fonts, i, &raw_font, err, sizeof(err)))) {
            traversal_ok = false;
            break;
        }
        pdf_obj* font = nullptr;
        if (failed_or_oom(safe_pdf_resolve_indirect(ctx, raw_font, &font, err, sizeof(err)))) {
            traversal_ok = false;
            break;
        }
        bool font_is_dict = false;
        if (failed_or_oom(safe_pdf_is_dict(ctx, font, font_is_dict, err, sizeof(err)))) {
            traversal_ok = false;
            break;
        }
        if (!font_is_dict) continue;
        pdf_obj* base_obj = nullptr;
        if (failed_or_oom(safe_pdf_dict_gets(ctx, font, "BaseFont", &base_obj, err, sizeof(err)))) {
            traversal_ok = false;
            break;
        }
        const char* base = nullptr;
        if (base_obj != nullptr && failed_or_oom(safe_pdf_to_name(ctx, base_obj, &base, err, sizeof(err)))) {
            traversal_ok = false;
            break;
        }
        if (base == nullptr || *base == '\0') continue;
        pdf_obj* desc = nullptr;
        if (failed_or_oom(safe_pdf_dict_gets(ctx, font, "FontDescriptor", &desc, err, sizeof(err)))) {
            traversal_ok = false;
            break;
        }
        std::string cid_base;
        if (desc == nullptr) {
            pdf_obj* subtype_obj = nullptr;
            if (failed_or_oom(safe_pdf_dict_gets(ctx, font, "Subtype", &subtype_obj, err, sizeof(err)))) {
                traversal_ok = false;
                break;
            }
            const char* subtype = nullptr;
            if (subtype_obj != nullptr && failed_or_oom(safe_pdf_to_name(ctx, subtype_obj, &subtype, err, sizeof(err)))) {
                traversal_ok = false;
                break;
            }
            if (subtype != nullptr && std::strcmp(subtype, "Type0") == 0) {
                pdf_obj* df = nullptr;
                if (failed_or_oom(safe_pdf_dict_gets(ctx, font, "DescendantFonts", &df, err, sizeof(err)))) {
                    traversal_ok = false;
                    break;
                }
                bool df_is_array = false;
                if (df != nullptr && failed_or_oom(safe_pdf_is_array(ctx, df, df_is_array, err, sizeof(err)))) {
                    traversal_ok = false;
                    break;
                }
                if (df_is_array) {
                    int df_len = 0;
                    if (failed_or_oom(safe_pdf_array_len(ctx, df, df_len, err, sizeof(err)))) {
                        traversal_ok = false;
                        break;
                    }
                    if (df_len > 0) {
                        pdf_obj* d0_raw = nullptr;
                        if (failed_or_oom(safe_pdf_array_get(ctx, df, 0, &d0_raw, err, sizeof(err)))) {
                            traversal_ok = false;
                            break;
                        }
                        pdf_obj* d0 = nullptr;
                        if (failed_or_oom(safe_pdf_resolve_indirect(ctx, d0_raw, &d0, err, sizeof(err)))) {
                            traversal_ok = false;
                            break;
                        }
                        if (failed_or_oom(safe_pdf_dict_gets(ctx, d0, "FontDescriptor", &desc, err, sizeof(err)))) {
                            traversal_ok = false;
                            break;
                        }
                        pdf_obj* cid_obj = nullptr;
                        if (failed_or_oom(safe_pdf_dict_gets(ctx, d0, "BaseFont", &cid_obj, err, sizeof(err)))) {
                            traversal_ok = false;
                            break;
                        }
                        const char* cid_name = nullptr;
                        if (cid_obj != nullptr && failed_or_oom(safe_pdf_to_name(ctx, cid_obj, &cid_name, err, sizeof(err)))) {
                            traversal_ok = false;
                            break;
                        }
                        if (cid_name != nullptr && *cid_name != '\0') cid_base = cid_name;
                    }
                }
            }
        }
        CapturedFontInfo info;
        if (desc != nullptr) {
            pdf_obj* desc_resolved = nullptr;
            if (failed_or_oom(safe_pdf_resolve_indirect(ctx, desc, &desc_resolved, err, sizeof(err)))) {
                traversal_ok = false;
                break;
            }
            desc = desc_resolved;
            pdf_obj* stream = nullptr;
            for (const char* key : {"FontFile2", "FontFile3", "FontFile"}) {
                pdf_obj* cand = nullptr;
                if (failed_or_oom(safe_pdf_dict_gets(ctx, desc, key, &cand, err, sizeof(err)))) {
                    traversal_ok = false;
                    break;
                }
                if (cand != nullptr) {
                    bool cand_is_stream = false;
                    if (failed_or_oom(safe_pdf_is_stream(ctx, cand, cand_is_stream, err, sizeof(err)))) {
                        traversal_ok = false;
                        break;
                    }
                    if (cand_is_stream) {
                        stream = cand;
                        break;
                    }
                }
            }
            if (!traversal_ok) break;
            if (stream != nullptr) {
                info.has_program = true;
                int program_num = 0;
                if (failed_or_oom(safe_pdf_to_num(ctx, stream, program_num, err, sizeof(err)))) {
                    traversal_ok = false;
                    break;
                }
                CachedFontProgram cached;
                bool have_cached = false;
                if (program_num > 0) {
                    const auto found = cache.font_programs.find(program_num);
                    if (found != cache.font_programs.end()) {
                        cached = found->second;
                        have_cached = true;
                    }
                }
                if (!have_cached) {
                    cached.parsed = true;
                    std::vector<uint8_t> bytes;
                    std::string family;
                    std::string ps_name;
                    std::string format;
                    std::string issue;
                    if (read_font_program(ctx, stream, bytes, family, ps_name, format, issue)) {
                        auto embedded = std::make_shared<EmbeddedFont>();
                        embedded->bytes = std::move(bytes);
                        embedded->format = format.empty() ? "ttf" : format;
                        embedded->postscript_name = ps_name;
                        embedded->family = family;
                        cached.ok = true;
                        cached.embedded = std::move(embedded);
                        cached.family = family;
                        cached.ps_name = ps_name;
                    }
                    else {
                        cached.ok = false;
                        cached.issue = issue.empty() ? "unusable font program" : issue;
                    }
                    if (program_num > 0) cache.font_programs.emplace(program_num, cached);
                }
                if (cached.ok && cached.embedded != nullptr) {
                    info.family = cached.family;
                    info.ps_name = cached.ps_name;
                    info.embedded = cached.embedded;  // 跨页共享同一字体程序字节
                    info.has_program = false;
                }
                else {
                    info.program_issue = cached.issue.empty() ? "unusable font program" : cached.issue;
                }
            }
        }

        FontAliasEntry entry;
        entry.suffix = info.embedded != nullptr ? kFontVariantEmbedded : kFontVariantSystem;
        entry.family = info.family;
        auto push_explicit = [&entry](const std::string& alias) {
            if (!alias.empty()) entry.explicit_names.push_back(alias);
        };
        push_explicit(base);
        push_explicit(cid_base);
        auto push_stripped = [&push_explicit](const std::string& name) {
            if (name.size() > 7 && name[6] == '+') {
                bool prefix_ok = true;
                for (size_t k = 0; k < 6; ++k) {
                    prefix_ok = prefix_ok && name[k] >= 'A' && name[k] <= 'Z';
                }
                if (prefix_ok) push_explicit(name.substr(7));
            }
        };
        push_stripped(base);
        push_stripped(cid_base);
        push_explicit(info.ps_name);
        entry.info = std::move(info);
        entries.push_back(std::move(entry));
    }

    // 两遍注册：先显式 BaseFont/内部名（精确名优先），再注册通用家族别名；
    // 嵌入/系统两种变体使用不同后缀，互不覆盖。
    for (const FontAliasEntry& entry : entries) {
        for (const std::string& alias : entry.explicit_names) {
            const std::string key = alias + entry.suffix;
            if (out.find(key) == out.end()) out.emplace(key, entry.info);
        }
    }
    for (const FontAliasEntry& entry : entries) {
        if (entry.family.empty()) continue;
        const std::string key = entry.family + entry.suffix;
        if (out.find(key) == out.end()) out.emplace(key, entry.info);
    }
    return out;
}

SafeCall new_capture_device(fz_context* ctx, CaptureDevice** out, char* err, size_t cap) noexcept
{
    CaptureDevice* d = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(d);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        d = fz_new_derived_device(ctx, CaptureDevice);
    }
    fz_catch(ctx) {
        failed = true;
        d = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed || d == nullptr) return SafeCall{false, failed && oom};
    *out = d;
    return SafeCall{true, false};
}

}  // namespace

void capture_links_impl(fz_context* ctx, fz_page* page, model::PageIR& out)
{
    out.links.clear();
    if (ctx == nullptr || page == nullptr || page->doc == nullptr) return;
    const double origin_x = out.box_pt[0];
    const double origin_y = out.box_pt[1];
    char link_err[256] = {};
    fz_link* links_raw = nullptr;
    const SafeCall load_call = safe_load_links(ctx, page, &links_raw, link_err, sizeof(link_err));
    if (!load_call) {
        // 非 OOM（MuPDF 链接加载异常）：与基线一致跳过坏链接并记录诊断，不使整页转换失败；
        // 真实 OOM 必须向上传播，禁止被降级为普通告警。
        if (load_call.oom) throw std::bad_alloc{};
        out.add_warning(reason::kMupdfWarning,
                        std::string("cannot load page links: ") +
                            (link_err[0] != '\0' ? link_err : "unknown error"));
        links_raw = nullptr;
    }
    FzOwner<fz_link, fz_drop_link> links_guard(ctx, links_raw);
    // 链接列表已获取并受守卫保护后再注入链接故障点；bad_alloc 经 RAII 释放链接后向上传播。
    ::ofdium::testing::fault_point("capture.links");
    for (fz_link* l = links_guard.get(); l != nullptr; l = l->next) {
        if (l->uri == nullptr || l->uri[0] == '\0') continue;
        double x0 = (static_cast<double>(l->rect.x0) - origin_x) * kMmPerPt;
        double x1 = (static_cast<double>(l->rect.x1) - origin_x) * kMmPerPt;
        double y0 = (static_cast<double>(l->rect.y0) - origin_y) * kMmPerPt;
        double y1 = (static_cast<double>(l->rect.y1) - origin_y) * kMmPerPt;
        if (x1 < x0) std::swap(x0, x1);
        if (y1 < y0) std::swap(y0, y1);
        x0 = std::clamp(x0, 0.0, out.width_mm);
        x1 = std::clamp(x1, 0.0, out.width_mm);
        y0 = std::clamp(y0, 0.0, out.height_mm);
        y1 = std::clamp(y1, 0.0, out.height_mm);
        if (!(x1 > x0) || !(y1 > y0)) continue;
        LinkAnnot annot;
        annot.rect[0] = x0;
        annot.rect[1] = y0;
        annot.rect[2] = x1;
        annot.rect[3] = y1;
        if (l->uri[0] == '#') {
            fz_location loc{-1, -1};
            char resolve_err[256] = {};
            const SafeCall resolve_call = safe_resolve_link(ctx, page->doc, l->uri, loc, resolve_err,
                                                            sizeof(resolve_err));
            if (!resolve_call) {
                if (resolve_call.oom) throw std::bad_alloc{};
                // 非 OOM：与基线一致跳过无法解析的内部跳转并记录诊断，继续转换其余链接。
                out.add_warning(reason::kMupdfWarning,
                                std::string("cannot resolve internal link: ") +
                                    (resolve_err[0] != '\0' ? resolve_err : "unknown error"));
                loc.page = -1;
            }
            if (loc.page >= 0) {
                annot.has_goto = true;
                annot.target_page = loc.page;
            }
        }
        else {
            annot.has_uri = true;
            annot.uri = l->uri;
        }
        if (annot.has_goto || annot.has_uri) out.links.push_back(std::move(annot));
    }
    links_guard.reset();
}

CaptureCache* create_capture_cache()
{
    return new CaptureCache();
}

void destroy_capture_cache(fz_context* ctx, CaptureCache* cache)
{
    if (cache == nullptr) return;
    if (cache->substitute_latin.fz != nullptr) {
        fz_drop_font(ctx, cache->substitute_latin.fz);
        cache->substitute_latin.fz = nullptr;
    }
    if (cache->substitute_cjk.fz != nullptr) {
        fz_drop_font(ctx, cache->substitute_cjk.fz);
        cache->substitute_cjk.fz = nullptr;
    }
    delete cache;
}

namespace {

void set_capture_error(std::string& error, const char* msg) noexcept
{
    try {
        error = "capture_page: ";
        error += (msg != nullptr ? msg : "capture failed");
    }
    catch (...) {
        try {
            error = "capture_page: capture failed";
        }
        catch (...) {
        }
    }
}

}  // namespace

bool capture_page_impl(fz_context* ctx, fz_page* page, model::PageIR& out, std::string& error,
                       ofdium_font_policy font_policy, uint32_t max_ops_per_page, CaptureCache* cache)
{
    // 所有 MuPDF 调用均经 capture_safe.h 包装，longjmp 不会跨越本函数的 C++ 对象。
    // C++ 异常不在此吞掉：RAII 守卫完成释放后向上传播，由 ABI 统一映射错误码。
    {
        out = model::PageIR{};
        out.op_limit = max_ops_per_page;
        if (page == nullptr) {
            set_capture_error(error, "null page");
            return false;
        }

        struct CacheDeleter {
            fz_context* ctx = nullptr;
            void operator()(CaptureCache* ptr) const noexcept
            {
                if (ptr != nullptr) destroy_capture_cache(ctx, ptr);
            }
        };
        CaptureCache* active_cache = cache;
        std::unique_ptr<CaptureCache, CacheDeleter> temporary_cache(nullptr, CacheDeleter{ctx});
        if (active_cache == nullptr) {
            temporary_cache.reset(create_capture_cache());
            active_cache = temporary_cache.get();
        }

        char errbuf[256] = {};
        fz_rect bound{};
        if (failed_or_oom(safe_bound_page(ctx, page, bound, errbuf, sizeof(errbuf)))) {
            set_capture_error(error, errbuf[0] != '\0' ? errbuf : "cannot bound page");
            return false;
        }
        out.box_pt[0] = bound.x0;
        out.box_pt[1] = bound.y0;
        out.box_pt[2] = bound.x1;
        out.box_pt[3] = bound.y1;
        out.width_mm = (static_cast<double>(bound.x1) - static_cast<double>(bound.x0)) * kMmPerPt;
        out.height_mm = (static_cast<double>(bound.y1) - static_cast<double>(bound.y0)) * kMmPerPt;

        fz_colorspace* rgb = nullptr;
        fz_colorspace* gray = nullptr;
        if (failed_or_oom(safe_device_rgb(ctx, &rgb, errbuf, sizeof(errbuf))) || rgb == nullptr) {
            set_capture_error(error, errbuf[0] != '\0' ? errbuf : "cannot acquire RGB colorspace");
            return false;
        }
        if (failed_or_oom(safe_device_gray(ctx, &gray, errbuf, sizeof(errbuf))) || gray == nullptr) {
            set_capture_error(error, errbuf[0] != '\0' ? errbuf : "cannot acquire gray colorspace");
            return false;
        }

        CaptureState capture_state;
        capture_state.fonts = build_font_map(ctx, page, *active_cache);

        CaptureDevice* raw_dev = nullptr;
        if (failed_or_oom(new_capture_device(ctx, &raw_dev, errbuf, sizeof(errbuf))) || raw_dev == nullptr) {
            set_capture_error(error, errbuf[0] != '\0' ? errbuf : "cannot create capture device");
            return false;
        }
        CaptureDevice* dev = raw_dev;
        // 设备获取后立即交给守卫，后续任何异常/失败路径都按时释放。
        FzOwner<fz_device, fz_drop_device> dev_guard(ctx, &dev->super);
        dev->page = &out;
        dev->origin_x = bound.x0;
        dev->origin_y = bound.y0;
        dev->clip_depth = 0;
        dev->mask_depth = 0;
        dev->group_depth = 0;
        dev->tile_depth = 0;
        dev->layer_depth = 0;
        dev->current_clip_set = -1;
        dev->font_policy = font_policy;
        dev->rgb = rgb;
        dev->gray = gray;
        dev->state = &capture_state;
        dev->cache = active_cache;

        dev->super.fill_path = cb_fill_path;
        dev->super.stroke_path = cb_stroke_path;
        dev->super.clip_path = cb_clip_path;
        dev->super.clip_stroke_path = cb_clip_stroke_path;
        dev->super.fill_text = cb_fill_text;
        dev->super.stroke_text = cb_stroke_text;
        dev->super.clip_text = cb_clip_text;
        dev->super.clip_stroke_text = cb_clip_stroke_text;
        dev->super.ignore_text = cb_ignore_text;
        dev->super.fill_shade = cb_fill_shade;
        dev->super.fill_image = cb_fill_image;
        dev->super.fill_image_mask = cb_fill_image_mask;
        dev->super.clip_image_mask = cb_clip_image_mask;
        dev->super.pop_clip = cb_pop_clip;
        dev->super.begin_mask = cb_begin_mask;
        dev->super.end_mask = cb_end_mask;
        dev->super.begin_group = cb_begin_group;
        dev->super.end_group = cb_end_group;
        dev->super.begin_tile = cb_begin_tile;
        dev->super.end_tile = cb_end_tile;
        dev->super.begin_layer = cb_begin_layer;
        dev->super.end_layer = cb_end_layer;

        // 设备已受守卫保护：此处故障注入异常会经 RAII 释放设备并返回失败。
        ::ofdium::testing::fault_point("capture.device");

        char run_msg[256] = {};
        bool run_failed = false;
        bool run_oom = false;
        fz_var(run_failed);
        fz_var(run_oom);
        fz_var(run_msg);
        fz_try(ctx) {
            fz_run_page(ctx, page, &dev->super, fz_identity, nullptr);
            fz_close_device(ctx, &dev->super);
        }
        fz_catch(ctx) {
            run_failed = true;
            copy_error_text(run_msg, sizeof(run_msg), fz_caught_message(ctx));
            run_oom = caught_is_oom(ctx);
            fz_ignore_error(ctx);
        }
        // MuPDF 错误已弹出错误栈后再释放设备；释放失败不覆盖原始错误。
        // 真实 MuPDF OOM（FZ_ERROR_SYSTEM + ENOMEM）不得降级为一般页面错误：
        // 在退出 fz_try/fz_catch 且释放设备后再以 C++ bad_alloc 传播。
        dev_guard.reset();
        if (run_failed) {
            if (run_oom) throw std::bad_alloc{};
            set_capture_error(error, run_msg[0] != '\0' ? run_msg : "page run failed");
            return false;
        }
        if (capture_state.failure.failed) {
            // 回调内保存的异常必须在安全边界向上传播，不能吞错。
            if (capture_state.failure.kind == FailureKind::BadAlloc) {
                throw std::bad_alloc{};
            }
            if (capture_state.failure.kind == FailureKind::StdException ||
                capture_state.failure.kind == FailureKind::Unknown) {
                throw std::runtime_error(capture_state.failure.message[0] != '\0'
                                             ? capture_state.failure.message
                                             : "capture callback failed");
            }
            set_capture_error(error, capture_state.failure.message[0] != '\0' ? capture_state.failure.message
                                                                                : "capture callback failed");
            return false;
        }

        // P5：页面链接注释（URI / 内部跳转），与管线独立获取链接共用同一实现。
        capture_links_impl(ctx, page, out);

        // 扫描件判定：单张图片覆盖近整页，且无矢量路径/文字。
        if (out.paths.empty() && out.texts.empty() && out.images.size() == 1) {
            const ImageOp& img = out.images.front();
            const double page_area = out.width_mm * out.height_mm;
            const double image_area = std::fabs(img.matrix[0] * img.matrix[3] - img.matrix[1] * img.matrix[2]);
            if (page_area > 0.0 && image_area > 0.0) {
                const double coverage = image_area / page_area;
                if (coverage >= 0.97) {
                    out.scan_page = true;
                }
            }
        }
        return true;
    }
}

}  // namespace ofdium::engine::detail
