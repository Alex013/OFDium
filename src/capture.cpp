// MuPDF 自定义设备：把页面绘制事件归一化为与引擎无关的 model::PageIR。
#include "capture_internal.h"

#include "model.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ofdium::engine::detail {

namespace {

using namespace ofdium::model;

// 非平凡 C++ 状态放在独立对象里，不放进由 MuPDF calloc 分配的 CaptureDevice。
struct CaptureState {
    std::vector<ClipPath> clip_stack;
    std::vector<bool> clip_supported;
    std::map<std::string, std::string> font_families;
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
    CaptureState* state = nullptr;
};

double mm_x(const CaptureDevice* dev, double x)
{
    return (x - dev->origin_x) * kMmPerPt;
}

double mm_y(const CaptureDevice* dev, double y)
{
    return (y - dev->origin_y) * kMmPerPt;
}

void update_clip_snapshot(CaptureDevice* dev)
{
    if (dev->state->clip_stack.empty()) {
        dev->current_clip_set = -1;
        return;
    }
    dev->page->clip_sets.push_back(dev->state->clip_stack);
    dev->current_clip_set = static_cast<int>(dev->page->clip_sets.size()) - 1;
}

Rgb to_rgb(fz_context* ctx, fz_colorspace* cs, const float* color)
{
    float rgb[3] = {0, 0, 0};
    if (cs != nullptr && color != nullptr) {
        fz_convert_color(ctx, cs, color, fz_device_rgb(ctx), rgb, nullptr, fz_default_color_params);
    }
    const auto to_byte = [](float v) -> uint8_t {
        long n = std::lround(static_cast<double>(v) * 255.0);
        if (n < 0) n = 0;
        if (n > 255) n = 255;
        return static_cast<uint8_t>(n);
    };
    return Rgb{to_byte(rgb[0]), to_byte(rgb[1]), to_byte(rgb[2])};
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
};

fz_point page_point(float x, float y, fz_matrix ctm)
{
    return fz_transform_point(fz_point{x, y}, ctm);
}

void push_cmd(PathWalkCtx* w, char op, int n, const fz_point* pts, int npts)
{
    PathCmd c;
    c.op = op;
    c.n = n;
    for (int i = 0; i < npts; ++i) {
        c.p[i * 2] = mm_x(w->dev, pts[i].x);
        c.p[i * 2 + 1] = mm_y(w->dev, pts[i].y);
    }
    w->cmds->push_back(c);
}

void walk_moveto(fz_context*, void* arg, float x, float y)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    const fz_point p = page_point(x, y, w->ctm);
    push_cmd(w, 'M', 2, &p, 1);
}

void walk_lineto(fz_context*, void* arg, float x, float y)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    const fz_point p = page_point(x, y, w->ctm);
    push_cmd(w, 'L', 2, &p, 1);
}

void walk_curveto(fz_context*, void* arg, float x1, float y1, float x2, float y2, float x3, float y3)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    const fz_point pts[3] = {page_point(x1, y1, w->ctm), page_point(x2, y2, w->ctm),
                             page_point(x3, y3, w->ctm)};
    push_cmd(w, 'B', 6, pts, 3);
}

void walk_closepath(fz_context*, void* arg)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    push_cmd(w, 'C', 0, nullptr, 0);
}

void walk_path_to_mm(fz_context* ctx, const CaptureDevice* dev, const fz_path* path, fz_matrix ctm,
                     std::vector<PathCmd>& out)
{
    PathWalkCtx wc{ctm, dev, &out};
    fz_path_walker walker{};
    walker.moveto = walk_moveto;
    walker.lineto = walk_lineto;
    walker.curveto = walk_curveto;
    walker.closepath = walk_closepath;
    fz_walk_path(ctx, path, &walker, &wc);
}

void record_path(fz_context* ctx, CaptureDevice* dev, const fz_path* path, bool fill, bool stroke,
                 const fz_stroke_state* stroke_state, bool even_odd, fz_matrix ctm, fz_colorspace* cs,
                 const float* color, float alpha)
{
    PageIR& page = *dev->page;
    PathOp item;
    item.clip_set = dev->current_clip_set;
    item.fill = fill;
    item.stroke = stroke;
    item.even_odd = even_odd;
    item.color = to_rgb(ctx, cs, color);
    item.alpha = alpha;
    if (stroke) {
        fill_stroke_style(item.stroke_style, stroke_state, ctm);
    }

    walk_path_to_mm(ctx, dev, path, ctm, item.cmds);
    if (item.cmds.empty()) {
        return;
    }
    const fz_rect r = fz_bound_path(ctx, path, stroke ? stroke_state : nullptr, ctm);
    if (!rect_valid(r)) {
        return;
    }
    rect_to_mm(dev, r, item.bbox);
    page.push_path(std::move(item));
}

// ---------- 文字 ----------

void record_text(fz_context* ctx, CaptureDevice* dev, const fz_text* text, fz_matrix ctm, fz_colorspace* cs,
                 const float* color, float alpha, bool stroke, const fz_stroke_state* stroke_state)
{
    PageIR& page = *dev->page;

    for (fz_text_span* span = text->head; span != nullptr; span = span->next) {
        if (span->len <= 0 || span->font == nullptr) {
            continue;
        }
        TextOp item;
        item.clip_set = dev->current_clip_set;
        item.fill = !stroke;
        item.stroke = stroke;
        if (stroke) {
            fill_stroke_style(item.stroke_style, stroke_state, ctm);
        }
        const char* font_name = fz_font_name(ctx, span->font);
        item.font_name = font_name != nullptr ? font_name : "";
        if (dev->state != nullptr) {
            const auto it = dev->state->font_families.find(item.font_name);
            if (it != dev->state->font_families.end()) {
                item.font_name = it->second;
            }
        }
        const fz_font_flags_t* flags = fz_font_flags(span->font);
        if (flags != nullptr) {
            item.bold = flags->is_bold != 0;
            item.italic = flags->is_italic != 0;
            item.serif = flags->is_serif != 0;
            item.mono = flags->is_mono != 0;
        }
        item.type3 = fz_font_t3_procs(ctx, span->font) != nullptr;
        if (item.type3) {
            page.counts.type3_texts++;
            page.add_fallback(reason::kType3Font);
        }
        item.color = to_rgb(ctx, cs, color);
        item.alpha = alpha;
        item.vertical = span->wmode != 0;
        if (item.vertical) {
            page.add_fallback(reason::kVerticalText);
        }

        bool have_bbox = false;
        bool mirrored = false;
        fz_rect union_rect{1e30f, 1e30f, -1e30f, -1e30f};
        float first_size = 0.0f;

        for (int i = 0; i < span->len; ++i) {
            const fz_text_item& gi = span->items[i];
            fz_matrix tm = span->trm;
            tm.e = gi.x;
            tm.f = gi.y;
            const fz_matrix gm = fz_concat(tm, ctm);
            const float size = fz_matrix_expansion(gm);
            if (i == 0) {
                first_size = size;
                const float xlen0 = std::sqrt(gm.a * gm.a + gm.b * gm.b);
                if (xlen0 > 1e-6f) {
                    item.dir_x = static_cast<double>(gm.a / xlen0);
                    item.dir_y = static_cast<double>(gm.b / xlen0);
                }
            }
            const float xlen = std::sqrt(gm.a * gm.a + gm.b * gm.b);
            if (item.dir_y != 0.0 || item.dir_x < 0.0 || gm.a <= 0.0f ||
                std::fabs(gm.b) > 1e-3f * std::max(1.0f, xlen)) {
                item.rotated = true;
            }
            // MuPDF 字形空间 y 向上、页面 y 向下，正常文字 gm 行列式为负；镜像/反射文字反而为正。
            if (gm.a * gm.d - gm.b * gm.c >= 0.0f) {
                mirrored = true;
            }
            const fz_point origin = page_point(0.0f, 0.0f, gm);
            item.glyphs.push_back(Glyph{gi.gid, gi.ucs, mm_x(dev, origin.x), mm_y(dev, origin.y)});

            const int ucs = gi.ucs;
            if (ucs <= 0 || ucs == 0xFFFD || ucs > 0x10FFFF) {
                page.counts.unmapped_unicode++;
                page.add_fallback(reason::kUnmappedUnicode);
            }
            if (gi.gid >= 0) {
                const fz_rect gr = fz_bound_glyph(ctx, span->font, gi.gid, gm);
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
        if (mirrored) {
            page.add_fallback(reason::kMirroredText);
        }
        if (item.glyphs.empty()) {
            continue;
        }
        const double size_mm = static_cast<double>(first_size > 0.0f ? first_size : 1.0f) * kMmPerPt;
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
        page.push_text(std::move(item));
    }
}

// ---------- 图像 ----------

void record_image(fz_context* ctx, CaptureDevice* dev, fz_image* img, fz_matrix ctm, float alpha)
{
    PageIR& page = *dev->page;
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

    bool passthrough = false;
    fz_compressed_buffer* cb = fz_compressed_image_buffer(ctx, img);
    if (cb != nullptr && cb->params.type == FZ_IMAGE_JPEG && img->mask == nullptr && !img->imagemask &&
        !img->use_decode && !img->use_colorkey &&
        (img->colorspace == fz_device_rgb(ctx) || img->colorspace == fz_device_gray(ctx))) {
        unsigned char* data = nullptr;
        const size_t len = fz_buffer_storage(ctx, cb->buffer, &data);
        if (data != nullptr && len > 16) {
            item.format = "jpg";
            item.bytes.assign(data, data + len);
            item.codec = "jpeg-passthrough";
            passthrough = true;
        }
    }

    if (!passthrough) {
        int w = 0;
        int h = 0;
        fz_pixmap* pix = nullptr;
        fz_buffer* png = nullptr;
        std::string err;
        fz_try(ctx) {
            pix = fz_get_pixmap_from_image(ctx, img, nullptr, nullptr, &w, &h);
        }
        fz_catch(ctx) {
            pix = nullptr;
            err = fz_caught_message(ctx);
        }
        if (pix != nullptr) {
            fz_try(ctx) {
                png = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
            }
            fz_catch(ctx) {
                png = nullptr;
            }
        }
        if (pix != nullptr && png != nullptr) {
            unsigned char* data = nullptr;
            const size_t len = fz_buffer_storage(ctx, png, &data);
            if (data != nullptr && len > 16) {
                item.width = w > 0 ? w : img->w;
                item.height = h > 0 ? h : img->h;
                item.format = "png";
                item.bytes.assign(data, data + len);
                item.codec = "png-reencoded";
            }
        }
        fz_drop_buffer(ctx, png);
        fz_drop_pixmap(ctx, pix);
    }

    if (item.bytes.empty()) {
        page.add_fallback(reason::kImageDecodeFallback);
        return;
    }
    page.push_image(std::move(item));
}

// ---------- 设备回调 ----------

void cb_fill_path(fz_context* ctx, fz_device* dev_, const fz_path* path, int even_odd, fz_matrix ctm,
                  fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_path(ctx, dev, path, true, false, nullptr, even_odd != 0, ctm, cs, color, alpha);
}

void cb_stroke_path(fz_context* ctx, fz_device* dev_, const fz_path* path, const fz_stroke_state* stroke,
                    fz_matrix ctm, fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_path(ctx, dev, path, false, true, stroke, false, ctm, cs, color, alpha);
}

void cb_clip_path(fz_context* ctx, fz_device* dev_, const fz_path* path, int even_odd, fz_matrix ctm, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    dev->clip_depth++;

    std::vector<PathCmd> cmds;
    walk_path_to_mm(ctx, dev, path, ctm, cmds);
    const fz_rect r = fz_bound_path(ctx, path, nullptr, ctm);
    if (!cmds.empty() && rect_valid(r)) {
        ClipPath cp;
        cp.cmds = std::move(cmds);
        cp.even_odd = even_odd != 0;
        rect_to_mm(dev, r, cp.bbox);
        dev->state->clip_stack.push_back(std::move(cp));
        dev->state->clip_supported.push_back(true);
        dev->page->counts.clips++;
        update_clip_snapshot(dev);
    }
    else {
        dev->state->clip_supported.push_back(false);
    }
}

void cb_clip_stroke_path(fz_context* ctx, fz_device* dev_, const fz_path*, const fz_stroke_state*, fz_matrix,
                         fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->state->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.stroke_clips++;
    dev->page->add_fallback(reason::kStrokeClip);
}

void cb_fill_text(fz_context* ctx, fz_device* dev_, const fz_text* text, fz_matrix ctm, fz_colorspace* cs,
                  const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_text(ctx, dev, text, ctm, cs, color, alpha, false, nullptr);
}

void cb_stroke_text(fz_context* ctx, fz_device* dev_, const fz_text* text, const fz_stroke_state* stroke,
                    fz_matrix ctm, fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_text(ctx, dev, text, ctm, cs, color, alpha, true, stroke);
}

void cb_clip_text(fz_context* ctx, fz_device* dev_, const fz_text*, fz_matrix, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->state->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.text_clips++;
    dev->page->add_fallback(reason::kTextClip);
}

void cb_clip_stroke_text(fz_context* ctx, fz_device* dev_, const fz_text*, const fz_stroke_state*, fz_matrix,
                         fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->state->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.text_clips++;
    dev->page->add_fallback(reason::kTextClip);
}

void cb_ignore_text(fz_context* ctx, fz_device* dev_, const fz_text*, fz_matrix)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->page->counts.ignore_texts++;
}

void cb_fill_shade(fz_context* ctx, fz_device* dev_, fz_shade*, fz_matrix, float, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->page->counts.shadings++;
    dev->page->add_fallback(reason::kShading);
}

void cb_fill_image(fz_context* ctx, fz_device* dev_, fz_image* img, fz_matrix ctm, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_image(ctx, dev, img, ctm, alpha);
}

void cb_fill_image_mask(fz_context* ctx, fz_device* dev_, fz_image*, fz_matrix, fz_colorspace*, const float*, float,
                        fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->page->counts.image_masks++;
    dev->page->add_fallback(reason::kSoftMask);
}

void cb_clip_image_mask(fz_context* ctx, fz_device* dev_, fz_image*, fz_matrix, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->state->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.image_clips++;
    dev->page->add_fallback(reason::kImageClip);
}

void cb_pop_clip(fz_context* ctx, fz_device* dev_)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    if (dev->clip_depth > 0) dev->clip_depth--;
    if (!dev->state->clip_supported.empty()) {
        const bool supported = dev->state->clip_supported.back();
        dev->state->clip_supported.pop_back();
        if (supported && !dev->state->clip_stack.empty()) {
            dev->state->clip_stack.pop_back();
            update_clip_snapshot(dev);
        }
    }
}

void cb_begin_mask(fz_context* ctx, fz_device* dev_, fz_rect, int, fz_colorspace*, const float*, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->mask_depth++;
    dev->page->counts.masks++;
    dev->page->add_fallback(reason::kSoftMask);
}

void cb_end_mask(fz_context* ctx, fz_device* dev_, fz_function*)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    if (dev->mask_depth > 0) dev->mask_depth--;
}

void cb_begin_group(fz_context* ctx, fz_device* dev_, fz_rect, fz_colorspace* cs, int isolated, int knockout,
                    int blendmode, float alpha)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->group_depth++;
    dev->page->counts.groups++;
    const bool nondefault = (blendmode != FZ_BLEND_NORMAL) || alpha < 0.999f || isolated != 0 || knockout != 0 ||
                            cs != nullptr;
    if (nondefault) {
        dev->page->counts.nondefault_groups++;
        if (blendmode != FZ_BLEND_NORMAL) {
            dev->page->add_fallback(reason::kBlendMode);
        }
        else {
            dev->page->add_fallback(reason::kGroupTransparency);
        }
    }
}

void cb_end_group(fz_context* ctx, fz_device* dev_)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    if (dev->group_depth > 0) dev->group_depth--;
}

int cb_begin_tile(fz_context* ctx, fz_device* dev_, fz_rect, fz_rect, float, float, fz_matrix, int, int)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->tile_depth++;
    dev->page->counts.tiles++;
    dev->page->add_fallback(reason::kPattern);
    return 1;
}

void cb_end_tile(fz_context* ctx, fz_device* dev_)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    if (dev->tile_depth > 0) dev->tile_depth--;
}

void cb_begin_layer(fz_context* ctx, fz_device* dev_, const char*)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->layer_depth++;
    dev->page->counts.layers++;
}

void cb_end_layer(fz_context* ctx, fz_device* dev_)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    if (dev->layer_depth > 0) dev->layer_depth--;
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

std::string ttf_family_from_name_table(const unsigned char* data, size_t len)
{
    if (data == nullptr || len < 12) return {};
    if (!(data[0] == 0x00 && data[1] == 0x01 && data[2] == 0x00 && data[3] == 0x00)) return {};
    const size_t num_tables = be16(data + 4);
    if (12 + num_tables * 16 > len) return {};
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
    if (name_off == 0 || name_len < 6 || name_off + name_len > len) return {};
    const unsigned char* nt = data + name_off;
    const uint16_t count = be16(nt + 2);
    const uint16_t str_off = be16(nt + 4);
    if (6 + static_cast<size_t>(count) * 12 > name_len) return {};

    std::string best;
    int best_score = -1;
    for (uint16_t i = 0; i < count; ++i) {
        const unsigned char* rec = nt + 6 + i * 12;
        const uint16_t platform = be16(rec + 0);
        const uint16_t language = be16(rec + 4);
        const uint16_t name_id = be16(rec + 6);
        const uint16_t length = be16(rec + 8);
        const uint16_t offset = be16(rec + 10);
        if (name_id != 1) continue;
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
        if (score > best_score) {
            best_score = score;
            best = value;
        }
    }
    return best;
}

std::map<std::string, std::string> build_font_family_map(fz_context* ctx, fz_page* page)
{
    std::map<std::string, std::string> out;
    if (page == nullptr || page->doc == nullptr || pdf_specifics(ctx, page->doc) == nullptr) return out;
    fz_try(ctx) {
        pdf_page* ppage = pdf_page_from_fz_page(ctx, page);
        pdf_obj* res = pdf_page_resources(ctx, ppage);
        pdf_obj* fonts = res != nullptr ? pdf_dict_gets(ctx, res, "Font") : nullptr;
        const int n = pdf_is_dict(ctx, fonts) ? pdf_dict_len(ctx, fonts) : 0;
        for (int i = 0; i < n; ++i) {
            pdf_obj* font = pdf_resolve_indirect(ctx, pdf_dict_get_val(ctx, fonts, i));
            if (!pdf_is_dict(ctx, font)) continue;
            const char* base = pdf_to_name(ctx, pdf_dict_gets(ctx, font, "BaseFont"));
            if (base == nullptr || *base == '\0') continue;
            pdf_obj* desc = pdf_dict_gets(ctx, font, "FontDescriptor");
            if (desc == nullptr) {
                const char* subtype = pdf_to_name(ctx, pdf_dict_gets(ctx, font, "Subtype"));
                if (subtype != nullptr && std::strcmp(subtype, "Type0") == 0) {
                    pdf_obj* df = pdf_dict_gets(ctx, font, "DescendantFonts");
                    if (pdf_is_array(ctx, df) && pdf_array_len(ctx, df) > 0) {
                        pdf_obj* d0 = pdf_resolve_indirect(ctx, pdf_array_get(ctx, df, 0));
                        desc = pdf_dict_gets(ctx, d0, "FontDescriptor");
                    }
                }
            }
            if (desc == nullptr) continue;
            desc = pdf_resolve_indirect(ctx, desc);
            pdf_obj* stream = pdf_dict_gets(ctx, desc, "FontFile2");
            if (stream == nullptr || !pdf_is_stream(ctx, stream)) continue;
            fz_buffer* buf = nullptr;
            fz_try(ctx) {
                buf = pdf_load_stream(ctx, stream);
            }
            fz_catch(ctx) {
                buf = nullptr;
            }
            if (buf == nullptr) continue;
            unsigned char* data = nullptr;
            const size_t len = fz_buffer_storage(ctx, buf, &data);
            std::string family = ttf_family_from_name_table(data, len);
            fz_drop_buffer(ctx, buf);
            if (!family.empty()) {
                out[base] = family;
            }
        }
    }
    fz_catch(ctx) {
        // 字体族名解析只是逻辑字体名优化；失败不阻断页面捕获。
    }
    return out;
}

}  // namespace

bool capture_page_impl(fz_context* ctx, fz_page* page, model::PageIR& out, std::string& error)
{
    out = model::PageIR{};
    const fz_rect bound = fz_bound_page(ctx, page);
    out.box_pt[0] = bound.x0;
    out.box_pt[1] = bound.y0;
    out.box_pt[2] = bound.x1;
    out.box_pt[3] = bound.y1;
    out.width_mm = (static_cast<double>(bound.x1) - static_cast<double>(bound.x0)) * kMmPerPt;
    out.height_mm = (static_cast<double>(bound.y1) - static_cast<double>(bound.y0)) * kMmPerPt;

    CaptureDevice* dev = fz_new_derived_device(ctx, CaptureDevice);
    dev->page = &out;
    dev->origin_x = bound.x0;
    dev->origin_y = bound.y0;
    dev->clip_depth = 0;
    dev->mask_depth = 0;
    dev->group_depth = 0;
    dev->tile_depth = 0;
    dev->layer_depth = 0;
    dev->current_clip_set = -1;
    CaptureState capture_state;
    capture_state.font_families = build_font_family_map(ctx, page);
    dev->state = &capture_state;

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

    std::string caught;
    fz_try(ctx) {
        fz_run_page(ctx, page, &dev->super, fz_identity, nullptr);
        fz_close_device(ctx, &dev->super);
    }
    fz_always(ctx) {
        fz_drop_device(ctx, &dev->super);
    }
    fz_catch(ctx) {
        caught = fz_caught_message(ctx);
    }
    if (!caught.empty()) {
        error = "capture_page: " + caught;
        return false;
    }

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

}  // namespace ofdium::engine::detail
