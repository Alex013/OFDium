// P0 技术验证原型：自定义 fz_device 捕获页面事件并归一化为 PageCapture。
#include "capture.h"

#include <mupdf/pdf.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>

namespace p0 {

void PageCapture::add_fallback(const std::string& reason)
{
    if (std::find(fallbacks.begin(), fallbacks.end(), reason) == fallbacks.end()) {
        fallbacks.push_back(reason);
    }
}

namespace {

struct CaptureDevice {
    fz_device super;
    PageCapture* page = nullptr;
    int clip_depth = 0;
    int mask_depth = 0;
    int group_depth = 0;
    int tile_depth = 0;
    int layer_depth = 0;
    std::vector<ClipPath> clip_stack;      // 当前活动裁剪路径（页面坐标）
    std::vector<bool> clip_supported;      // 与 clip_depth 对应：该层裁剪是否被原生捕获
    int current_clip_set = -1;             // 当前对象应引用的裁剪快照索引
    const std::map<std::string, std::string>* font_families = nullptr;  // 匿名 BaseFont → 内嵌字体真实族名
};

// ---------- 内嵌 TrueType 字体的族名解析 ----------
// 某些 PDF（实测 03 Sifter）把 /BaseFont 匿名成 CIDFont+F1…F8，直接写进 OFD 逻辑字体
// 阅读器无法识别；这里从 FontFile2 的 TrueType name 表取真实族名，仅用于逻辑字体匹配。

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
            uint32_t lo = be16(p + i);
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
    size_t num_tables = be16(data + 4);
    if (12 + num_tables * 16 > len) return {};
    size_t name_off = 0, name_len = 0;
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
    uint16_t count = be16(nt + 2);
    uint16_t str_off = be16(nt + 4);
    if (6 + static_cast<size_t>(count) * 12 > name_len) return {};

    std::string best;
    int best_score = -1;
    for (uint16_t i = 0; i < count; ++i) {
        const unsigned char* rec = nt + 6 + i * 12;
        uint16_t platform = be16(rec + 0);
        uint16_t encoding = be16(rec + 2);
        uint16_t language = be16(rec + 4);
        uint16_t name_id = be16(rec + 6);
        uint16_t length = be16(rec + 8);
        uint16_t offset = be16(rec + 10);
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
    std::string err;
    fz_try(ctx) {
        pdf_page* ppage = pdf_page_from_fz_page(ctx, page);
        pdf_obj* res = pdf_page_resources(ctx, ppage);
        pdf_obj* fonts = res != nullptr ? pdf_dict_gets(ctx, res, "Font") : nullptr;
        int n = pdf_is_dict(ctx, fonts) ? pdf_dict_len(ctx, fonts) : 0;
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
            size_t len = fz_buffer_storage(ctx, buf, &data);
            std::string family = ttf_family_from_name_table(data, len);
            fz_drop_buffer(ctx, buf);
            if (!family.empty()) out[base] = family;
        }
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
    }
    (void)err;
    return out;
}

void update_clip_snapshot(CaptureDevice* dev)
{
    if (dev->clip_stack.empty()) {
        dev->current_clip_set = -1;
        return;
    }
    dev->page->clip_sets.push_back(dev->clip_stack);
    dev->current_clip_set = static_cast<int>(dev->page->clip_sets.size()) - 1;
}

Rgb to_rgb(fz_context* ctx, fz_colorspace* cs, const float* color)
{
    float rgb[3] = {0, 0, 0};
    if (cs != nullptr && color != nullptr) {
        fz_convert_color(ctx, cs, color, fz_device_rgb(ctx), rgb, nullptr, fz_default_color_params);
    }
    auto to_byte = [](float v) -> uint8_t {
        long n = std::lround(static_cast<double>(v) * 255.0);
        if (n < 0) n = 0;
        if (n > 255) n = 255;
        return static_cast<uint8_t>(n);
    };
    return Rgb{to_byte(rgb[0]), to_byte(rgb[1]), to_byte(rgb[2])};
}

// ---------- 路径 ----------

struct PathWalkCtx {
    fz_matrix ctm;
    PathItem* item;
};

fz_point page_point(float x, float y, fz_matrix ctm)
{
    return fz_transform_point(fz_point{x, y}, ctm);
}

void walk_moveto(fz_context*, void* arg, float x, float y)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    fz_point p = page_point(x, y, w->ctm);
    PathCmd c;
    c.op = 'M';
    c.n = 2;
    c.p[0] = p.x;
    c.p[1] = p.y;
    w->item->cmds.push_back(c);
}

void walk_lineto(fz_context*, void* arg, float x, float y)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    fz_point p = page_point(x, y, w->ctm);
    PathCmd c;
    c.op = 'L';
    c.n = 2;
    c.p[0] = p.x;
    c.p[1] = p.y;
    w->item->cmds.push_back(c);
}

void walk_curveto(fz_context*, void* arg, float x1, float y1, float x2, float y2, float x3, float y3)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    fz_point p1 = page_point(x1, y1, w->ctm);
    fz_point p2 = page_point(x2, y2, w->ctm);
    fz_point p3 = page_point(x3, y3, w->ctm);
    PathCmd c;
    c.op = 'B';
    c.n = 6;
    c.p[0] = p1.x;
    c.p[1] = p1.y;
    c.p[2] = p2.x;
    c.p[3] = p2.y;
    c.p[4] = p3.x;
    c.p[5] = p3.y;
    w->item->cmds.push_back(c);
}

void walk_closepath(fz_context*, void* arg)
{
    auto* w = static_cast<PathWalkCtx*>(arg);
    PathCmd c;
    c.op = 'C';
    c.n = 0;
    w->item->cmds.push_back(c);
}

void set_bbox_from_rect(float bbox[4], const fz_rect& r)
{
    bbox[0] = r.x0;
    bbox[1] = r.y0;
    bbox[2] = r.x1;
    bbox[3] = r.y1;
}

bool rect_valid(const fz_rect& r)
{
    return std::isfinite(r.x0) && std::isfinite(r.y0) && std::isfinite(r.x1) && std::isfinite(r.y1) &&
           r.x1 > r.x0 && r.y1 > r.y0;
}

void record_path(fz_context* ctx, CaptureDevice* dev, const fz_path* path, bool fill, bool stroke,
                 const fz_stroke_state* stroke_state, bool even_odd, fz_matrix ctm,
                 fz_colorspace* cs, const float* color, float alpha)
{
    PageCapture& page = *dev->page;
    PathItem item;
    item.clip_set = dev->current_clip_set;
    item.fill = fill;
    item.stroke = stroke;
    item.even_odd = even_odd;
    item.color = to_rgb(ctx, cs, color);
    item.alpha = alpha;

    if (stroke && stroke_state != nullptr) {
        float scale = fz_matrix_expansion(ctm);
        if (!(scale > 0)) scale = 1.0f;
        item.line_width = stroke_state->linewidth * scale;
        item.cap = stroke_state->start_cap;
        item.join = stroke_state->linejoin;
        item.miter = stroke_state->miterlimit;
        item.dash_phase = stroke_state->dash_phase * scale;
        for (int i = 0; i < stroke_state->dash_len; ++i) {
            item.dashes.push_back(stroke_state->dash_list[i] * scale);
        }
    }

    PathWalkCtx wc{ctm, &item};
    fz_path_walker walker{};
    walker.moveto = walk_moveto;
    walker.lineto = walk_lineto;
    walker.curveto = walk_curveto;
    walker.closepath = walk_closepath;
    fz_walk_path(ctx, path, &walker, &wc);

    if (item.cmds.empty()) {
        return;
    }

    fz_rect r = fz_bound_path(ctx, path, stroke ? stroke_state : nullptr, ctm);
    if (!rect_valid(r)) {
        return;
    }
    set_bbox_from_rect(item.bbox, r);

    page.paths.push_back(std::move(item));
    page.counts.paths++;
    if (fill) page.counts.fills++;
    if (stroke) page.counts.strokes++;
}

// ---------- 文字 ----------

void record_text(fz_context* ctx, CaptureDevice* dev, const fz_text* text, fz_matrix ctm,
                 fz_colorspace* cs, const float* color, float alpha, bool stroke,
                 const fz_stroke_state* stroke_state)
{
    PageCapture& page = *dev->page;
    page.counts.texts++;
    if (stroke) {
        page.counts.stroke_texts++;
    }

    for (fz_text_span* span = text->head; span != nullptr; span = span->next) {
        if (span->len <= 0 || span->font == nullptr) {
            continue;
        }
        TextItem item;
        item.clip_set = dev->current_clip_set;
        item.fill = !stroke;
        item.stroke = stroke;
        if (stroke) {
            // 与 PathObject 相同：stroke_state 的线宽/虚线在本地坐标，需乘 CTM 缩放换成页面 pt。
            float scale = fz_matrix_expansion(ctm);
            if (!(scale > 0)) scale = 1.0f;
            float lw = stroke_state != nullptr ? stroke_state->linewidth : 1.0f;
            item.line_width = lw * scale;
            if (stroke_state != nullptr) {
                item.cap = stroke_state->start_cap;
                item.join = stroke_state->linejoin;
                item.miter = stroke_state->miterlimit;
                item.dash_phase = stroke_state->dash_phase * scale;
                for (int i = 0; i < stroke_state->dash_len; ++i) {
                    item.dashes.push_back(stroke_state->dash_list[i] * scale);
                }
            }
        }
        const char* font_name = fz_font_name(ctx, span->font);
        item.font_name = font_name != nullptr ? font_name : "";
        if (dev->font_families != nullptr) {
            auto it = dev->font_families->find(item.font_name);
            if (it != dev->font_families->end()) item.font_name = it->second;
        }
        fz_font_flags_t* flags = fz_font_flags(span->font);
        if (flags != nullptr) {
            item.bold = flags->is_bold != 0;
            item.italic = flags->is_italic != 0;
            item.serif = flags->is_serif != 0;
            item.mono = flags->is_mono != 0;
        }
        item.type3 = fz_font_t3_procs(ctx, span->font) != nullptr;
        if (item.type3) {
            page.counts.type3_texts++;
            page.add_fallback("TYPE3_FONT");
        }
        item.color = to_rgb(ctx, cs, color);
        item.alpha = alpha;
        item.vertical = span->wmode != 0;
        if (item.vertical) {
            page.add_fallback("VERTICAL_TEXT");
        }

        bool have_bbox = false;
        fz_rect union_rect{1e30f, 1e30f, -1e30f, -1e30f};
        float first_size = 0.0f;

        for (int i = 0; i < span->len; ++i) {
            const fz_text_item& gi = span->items[i];
            fz_matrix tm = span->trm;
            tm.e = gi.x;
            tm.f = gi.y;
            fz_matrix gm = fz_concat(tm, ctm);
            float size = fz_matrix_expansion(gm);
            if (i == 0) {
                first_size = size;
            }
            // 基线方向取矩阵 (a,b)；a<=0 或 b 明显非零视为旋转/镜像文字。
            float xlen = std::sqrt(gm.a * gm.a + gm.b * gm.b);
            if (gm.a <= 0.0f || std::fabs(gm.b) > 1e-3f * std::max(1.0f, xlen)) {
                item.rotated = true;
            }

            fz_point origin = page_point(0.0f, 0.0f, gm);
            item.glyphs.push_back(GlyphItem{gi.gid, gi.ucs, origin.x, origin.y});

            int ucs = gi.ucs;
            if (ucs <= 0 || ucs == 0xFFFD || ucs > 0x10FFFF) {
                page.counts.unmapped_unicode++;
                page.add_fallback("UNMAPPED_UNICODE");
            }

            if (gi.gid >= 0) {
                fz_rect gr = fz_bound_glyph(ctx, span->font, gi.gid, gm);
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

        page.counts.glyphs += static_cast<uint32_t>(item.glyphs.size());
        if (item.rotated) {
            page.counts.rotated_texts++;
            page.add_fallback("ROTATED_TEXT");
        }
        if (item.glyphs.empty()) {
            continue;
        }
        item.size_pt = first_size > 0 ? first_size : 1.0f;

        if (!have_bbox) {
            // 所有字形都没有有效轮廓（如全空格）：构造一个保守的包围盒。
            float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
            for (const auto& g : item.glyphs) {
                minx = std::min(minx, g.ox);
                maxx = std::max(maxx, g.ox + item.size_pt);
                miny = std::min(miny, g.oy - item.size_pt);
                maxy = std::max(maxy, g.oy + item.size_pt * 0.3f);
            }
            union_rect = fz_rect{minx, miny, maxx, maxy};
        }
        if (!rect_valid(union_rect)) {
            continue;
        }
        set_bbox_from_rect(item.bbox, union_rect);
        page.texts.push_back(std::move(item));
    }
}

// ---------- 图像 ----------

void record_image(fz_context* ctx, CaptureDevice* dev, fz_image* img, fz_matrix ctm, float alpha)
{
    PageCapture& page = *dev->page;
    page.counts.images++;

    ImageItem item;
    item.alpha = alpha;
    item.clip_set = dev->current_clip_set;

    fz_point p00 = page_point(0, 0, ctm);
    fz_point p10 = page_point(1, 0, ctm);
    fz_point p01 = page_point(0, 1, ctm);
    fz_point p11 = page_point(1, 1, ctm);
    bool axis_aligned = std::fabs(p10.y - p00.y) < 1e-3f && std::fabs(p01.x - p00.x) < 1e-3f &&
                        (p10.x - p00.x) > 0.0f && (p11.y - p00.y) > 0.0f;
    if (!axis_aligned) {
        item.rotated = true;
        page.counts.rotated_images++;
        page.add_fallback("ROTATED_IMAGE");
    }
    item.rect[0] = p00.x;
    item.rect[1] = p00.y;
    item.rect[2] = p10.x;
    item.rect[3] = p11.y;
    item.width = img->w;
    item.height = img->h;

    // 1) 尝试 JPEG 直通：仅限设备 RGB/Gray、无蒙版、无 Decode 数组的压缩 JPEG。
    bool passthrough = false;
    fz_compressed_buffer* cb = fz_compressed_image_buffer(ctx, img);
    if (cb != nullptr && cb->params.type == FZ_IMAGE_JPEG && img->mask == nullptr && !img->imagemask &&
        !img->use_decode && !img->use_colorkey &&
        (img->colorspace == fz_device_rgb(ctx) || img->colorspace == fz_device_gray(ctx))) {
        unsigned char* data = nullptr;
        size_t len = fz_buffer_storage(ctx, cb->buffer, &data);
        if (data != nullptr && len > 16) {
            item.format = "jpg";
            item.bytes.assign(data, data + len);
            item.codec = "jpeg-passthrough";
            passthrough = true;
        }
    }

    // 2) 解码为 pixmap 再编码 PNG。
    if (!passthrough) {
        int w = 0, h = 0;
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
            size_t len = fz_buffer_storage(ctx, png, &data);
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
        page.add_fallback("IMAGE_DECODE_FAILED");
        return;
    }
    page.images.push_back(std::move(item));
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

    // 原生支持的裁剪：路径裁剪。捕获为页面坐标的 ClipPath，放入活动裁剪栈。
    PathItem tmp;
    PathWalkCtx wc{ctm, &tmp};
    fz_path_walker walker{};
    walker.moveto = walk_moveto;
    walker.lineto = walk_lineto;
    walker.curveto = walk_curveto;
    walker.closepath = walk_closepath;
    fz_walk_path(ctx, path, &walker, &wc);
    fz_rect r = fz_bound_path(ctx, path, nullptr, ctm);
    if (!tmp.cmds.empty() && rect_valid(r)) {
        ClipPath cp;
        cp.cmds = std::move(tmp.cmds);
        cp.even_odd = even_odd != 0;
        cp.bbox[0] = r.x0;
        cp.bbox[1] = r.y0;
        cp.bbox[2] = r.x1;
        cp.bbox[3] = r.y1;
        dev->clip_stack.push_back(std::move(cp));
        dev->clip_supported.push_back(true);
        dev->page->counts.clips++;
        update_clip_snapshot(dev);
    }
    else {
        dev->clip_supported.push_back(false);
    }
}

void cb_clip_stroke_path(fz_context* ctx, fz_device* dev_, const fz_path*, const fz_stroke_state*, fz_matrix, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.stroke_clips++;
    dev->page->add_fallback("STROKE_CLIP");
}

void cb_fill_text(fz_context* ctx, fz_device* dev_, const fz_text* text, fz_matrix ctm,
                  fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_text(ctx, dev, text, ctm, cs, color, alpha, false, nullptr);
}

void cb_stroke_text(fz_context* ctx, fz_device* dev_, const fz_text* text, const fz_stroke_state* stroke, fz_matrix ctm,
                    fz_colorspace* cs, const float* color, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_text(ctx, dev, text, ctm, cs, color, alpha, true, stroke);
}

void cb_clip_text(fz_context* ctx, fz_device* dev_, const fz_text*, fz_matrix, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.text_clips++;
    dev->page->add_fallback("TEXT_CLIP");
}

void cb_clip_stroke_text(fz_context* ctx, fz_device* dev_, const fz_text*, const fz_stroke_state*, fz_matrix, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.text_clips++;
    dev->page->add_fallback("TEXT_CLIP");
}

void cb_ignore_text(fz_context* ctx, fz_device* dev_, const fz_text* text, fz_matrix)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->page->counts.ignore_texts++;
    if (text != nullptr) {
        for (fz_text_span* s = text->head; s != nullptr; s = s->next) {
            dev->page->counts.ignore_texts += 0;
        }
    }
}

void cb_fill_shade(fz_context* ctx, fz_device* dev_, fz_shade*, fz_matrix, float, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->page->counts.shadings++;
    dev->page->add_fallback("SHADING");
}

void cb_fill_image(fz_context* ctx, fz_device* dev_, fz_image* img, fz_matrix ctm, float alpha, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    record_image(ctx, dev, img, ctm, alpha);
}

void cb_fill_image_mask(fz_context* ctx, fz_device* dev_, fz_image*, fz_matrix, fz_colorspace*, const float*, float, fz_color_params)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->page->counts.image_masks++;
    dev->page->add_fallback("IMAGE_MASK");
}

void cb_clip_image_mask(fz_context* ctx, fz_device* dev_, fz_image*, fz_matrix, fz_rect)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    dev->clip_depth++;
    dev->clip_supported.push_back(false);
    dev->page->counts.clips++;
    dev->page->counts.image_clips++;
    dev->page->add_fallback("IMAGE_CLIP");
}

void cb_pop_clip(fz_context* ctx, fz_device* dev_)
{
    auto* dev = reinterpret_cast<CaptureDevice*>(dev_);
    (void)ctx;
    if (dev->clip_depth > 0) dev->clip_depth--;
    if (!dev->clip_supported.empty()) {
        bool supported = dev->clip_supported.back();
        dev->clip_supported.pop_back();
        if (supported && !dev->clip_stack.empty()) {
            dev->clip_stack.pop_back();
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
    dev->page->add_fallback("SOFT_MASK");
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
    bool nondefault = (blendmode != FZ_BLEND_NORMAL) || alpha < 0.999f || isolated != 0 || knockout != 0 || cs != nullptr;
    if (nondefault) {
        dev->page->counts.nondefault_groups++;
        dev->page->add_fallback("TRANSPARENCY_GROUP");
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
    dev->page->add_fallback("PATTERN");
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

}  // namespace

PageCapture capture_page(fz_context* ctx, fz_page* page)
{
    PageCapture cap;
    fz_rect bound = fz_bound_page(ctx, page);
    cap.bound[0] = bound.x0;
    cap.bound[1] = bound.y0;
    cap.bound[2] = bound.x1;
    cap.bound[3] = bound.y1;

    CaptureDevice* dev = fz_new_derived_device(ctx, CaptureDevice);
    // 注意：fz_new_device_of_size 用 calloc 分配内存，不会执行 C++ 默认成员初始化；
    // 这里显式初始化状态，尤其 current_clip_set 必须为 -1，否则首批对象会被错误关联到
    // 之后才出现的 clip_sets[0]（实测导致 03 第 2 页文字被图片裁剪区截断）。
    dev->page = &cap;
    dev->clip_depth = 0;
    dev->mask_depth = 0;
    dev->group_depth = 0;
    dev->tile_depth = 0;
    dev->layer_depth = 0;
    dev->current_clip_set = -1;
    dev->clip_stack.clear();
    dev->clip_supported.clear();
    std::map<std::string, std::string> font_families = build_font_family_map(ctx, page);
    dev->font_families = &font_families;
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

    std::string err;
    fz_try(ctx) {
        fz_run_page(ctx, page, &dev->super, fz_identity, nullptr);
        fz_close_device(ctx, &dev->super);
    }
    fz_always(ctx) {
        fz_drop_device(ctx, &dev->super);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
    }
    if (!err.empty()) {
        throw std::runtime_error("capture_page failed: " + err);
    }
    return cap;
}

RenderedImage render_page_png(fz_context* ctx, fz_page* page, float dpi)
{
    RenderedImage out;
    fz_rect bounds = fz_bound_page(ctx, page);
    float zoom = dpi / 72.0f;
    fz_matrix ctm = fz_scale(zoom, zoom);
    fz_irect bbox = fz_round_rect(fz_transform_rect(bounds, ctm));

    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_buffer* buf = nullptr;
    std::string err;
    int w = 0, h = 0;

    fz_try(ctx) {
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), bbox, nullptr, 0);
        fz_clear_pixmap_with_value(ctx, pix, 255);
        dev = fz_new_draw_device(ctx, ctm, pix);
        fz_run_page(ctx, page, dev, fz_identity, nullptr);
        fz_close_device(ctx, dev);
        buf = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        w = pix->w;
        h = pix->h;
        unsigned char* data = nullptr;
        size_t len = fz_buffer_storage(ctx, buf, &data);
        if (data == nullptr || len == 0) {
            err = "empty PNG buffer";
        }
        else {
            out.png.assign(data, data + len);
        }
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, buf);
        fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, pix);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
    }
    if (!err.empty()) {
        throw std::runtime_error("render_page_png failed: " + err);
    }
    out.width = w;
    out.height = h;
    return out;
}

}  // namespace p0
