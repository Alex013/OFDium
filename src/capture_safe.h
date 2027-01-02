// capture 层 MuPDF 调用安全包装：所有可能 fz_throw（setjmp/longjmp）的调用都在此处隔离。
//
// 约束：
// - 每个 fz_try 块内只允许 POD/平凡局部变量与纯 C 调用，禁止出现带析构的 C++ 对象；
//   跨 try/catch 存活的局部变量一律 fz_var，并在 catch 外再读取。
// - 包装函数均为 noexcept，返回 SafeCall{ok, oom} 结构化结果：真实 MuPDF OOM
//   （FZ_ERROR_SYSTEM + ENOMEM）单独标记，调用方按上下文转为失败状态/抛出 bad_alloc，
//   不得吞作可降级错误或一般异常；错误消息复制到调用方定长缓冲，错误路径不分配内存。
// - catch 内读取分类后调用 fz_ignore_error 清除错误状态，避免跨调用残留；无全局状态。
// - 仅在不会与本层 fz_try 相互嵌套跨越 C++ 对象的作用域调用这些包装（即调用方本身
//   不在 fz_try 块内）。
#pragma once

#include "capture_internal.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>

namespace ofdium::engine::detail {

inline void copy_error_text(char* dst, size_t cap, const char* msg) noexcept
{
    if (dst == nullptr || cap == 0) return;
    if (msg == nullptr) {
        dst[0] = '\0';
        return;
    }
    std::snprintf(dst, cap, "%s", msg);
}

// 结构化安全调用结果：区分成功 / 普通 MuPDF 错误 / 真实 OOM。
// 不含任何跨调用状态：每次包装调用独立返回，嵌套调用与跨调用均无残留。
struct SafeCall {
    bool ok = false;
    bool oom = false;
    explicit operator bool() const noexcept { return ok; }
};

// 仅在 fz_catch 块内（或刚刚完成 catch、错误状态仍有效时）读取：
// 真实 MuPDF OOM 为 FZ_ERROR_SYSTEM + errno == ENOMEM（见 MuPDF memory.c / error.c）。
// 该函数不分配内存、不抛异常，可在 no-throw 错误路径安全使用。
inline bool caught_is_oom(fz_context* ctx) noexcept
{
    if (ctx == nullptr) return false;
    if (fz_caught(ctx) != FZ_ERROR_SYSTEM) return false;
    return fz_caught_errno(ctx) == ENOMEM;
}

// ---------- 蒙版坐标换算与边界校验 ----------
// 生产实现与单元测试共用：以 64 位整数完成坐标比例换算，避免极宽图像的 int 乘法溢出；
// 结果夹取到 [0, mask_len - 1]，任何无效维度/越界索引都显式返回 false。

inline bool mask_buffer_valid(int w, int h, size_t alpha_size) noexcept
{
    if (w <= 0 || h <= 0) return false;
    const uint64_t need = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    return need <= static_cast<uint64_t>(alpha_size);
}

inline bool map_mask_coord(int idx, int out_len, int mask_len, int& out) noexcept
{
    if (idx < 0 || out_len <= 0 || mask_len <= 0 || idx >= out_len) return false;
    const int64_t mapped = (static_cast<int64_t>(idx) * static_cast<int64_t>(mask_len)) /
                           static_cast<int64_t>(out_len);
    if (mapped <= 0) {
        out = 0;
    }
    else if (mapped >= mask_len) {
        out = mask_len - 1;
    }
    else {
        out = static_cast<int>(mapped);
    }
    return true;
}

inline bool mask_sample_at(int x, int y, int out_w, int out_h, int mask_w, int mask_h,
                           const std::vector<uint8_t>& alpha, uint8_t& out) noexcept
{
    if (x < 0 || y < 0 || out_w <= 0 || out_h <= 0 || mask_w <= 0 || mask_h <= 0) return false;
    if (x >= out_w || y >= out_h) return false;
    if (!mask_buffer_valid(mask_w, mask_h, alpha.size())) return false;
    int mx = 0;
    int my = 0;
    if (!map_mask_coord(x, out_w, mask_w, mx)) return false;
    if (!map_mask_coord(y, out_h, mask_h, my)) return false;
    const size_t index = static_cast<size_t>(my) * static_cast<size_t>(mask_w) + static_cast<size_t>(mx);
    if (index >= alpha.size()) return false;
    out = alpha[index];
    return true;
}

// ---------- 颜色 / 几何 ----------

inline SafeCall safe_device_rgb(fz_context* ctx, fz_colorspace** out, char* err = nullptr, size_t cap = 0) noexcept
{
    fz_colorspace* p = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = fz_device_rgb(ctx);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed || p == nullptr) return SafeCall{false, failed && oom};
    *out = p;
    return SafeCall{true, false};
}

inline SafeCall safe_device_gray(fz_context* ctx, fz_colorspace** out, char* err = nullptr, size_t cap = 0) noexcept
{
    fz_colorspace* p = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = fz_device_gray(ctx);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed || p == nullptr) return SafeCall{false, failed && oom};
    *out = p;
    return SafeCall{true, false};
}

inline SafeCall safe_colorspace_n(fz_context* ctx, fz_colorspace* cs, int& out, char* err = nullptr,
                              size_t cap = 0) noexcept
{
    int n = 0;
    bool failed = false;
    bool oom = false;
    fz_var(n);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        n = fz_colorspace_n(ctx, cs);
    }
    fz_catch(ctx) {
        failed = true;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = n;
    return SafeCall{true, false};
}

inline SafeCall safe_convert_color(fz_context* ctx, fz_colorspace* ss, const float* sv, fz_colorspace* ds,
                               float* dv, char* err = nullptr, size_t cap = 0) noexcept
{
    float tmp[3] = {0.0f, 0.0f, 0.0f};
    bool failed = false;
    bool oom = false;
    fz_var(tmp);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        fz_convert_color(ctx, ss, sv, ds, tmp, nullptr, fz_default_color_params);
    }
    fz_catch(ctx) {
        failed = true;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    dv[0] = tmp[0];
    dv[1] = tmp[1];
    dv[2] = tmp[2];
    return SafeCall{true, false};
}

// ---------- 路径 ----------

inline SafeCall safe_walk_path(fz_context* ctx, const fz_path* path, const fz_path_walker* walker, void* arg,
                           char* err = nullptr, size_t cap = 0) noexcept
{
    bool failed = false;
    bool oom = false;
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        fz_walk_path(ctx, path, walker, arg);
    }
    fz_catch(ctx) {
        failed = true;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_bound_path(fz_context* ctx, const fz_path* path, const fz_stroke_state* stroke, fz_matrix ctm,
                            fz_rect& out, char* err = nullptr, size_t cap = 0) noexcept
{
    fz_rect r{};
    bool failed = false;
    bool oom = false;
    fz_var(r);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        r = fz_bound_path(ctx, path, stroke, ctm);
    }
    fz_catch(ctx) {
        failed = true;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = r;
    return SafeCall{true, false};
}

inline SafeCall safe_outline_glyph(fz_context* ctx, fz_font* font, int gid, fz_matrix ctm, fz_path** out,
                               char* err = nullptr, size_t cap = 0) noexcept
{
    fz_path* p = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = fz_outline_glyph(ctx, font, gid, ctm);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = p;
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_bound_glyph(fz_context* ctx, fz_font* font, int gid, fz_matrix trm, fz_rect& out,
                             char* err = nullptr, size_t cap = 0) noexcept
{
    fz_rect r{};
    bool failed = false;
    bool oom = false;
    fz_var(r);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        r = fz_bound_glyph(ctx, font, gid, trm);
    }
    fz_catch(ctx) {
        failed = true;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = r;
    return SafeCall{true, false};
}

// ---------- 字体 ----------

inline SafeCall safe_font_name(fz_context* ctx, fz_font* font, const char** out, char* err = nullptr,
                           size_t cap = 0) noexcept
{
    const char* name = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(name);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        name = fz_font_name(ctx, font);
    }
    fz_catch(ctx) {
        failed = true;
        name = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = name;
    return SafeCall{true, false};
}

inline SafeCall safe_font_has_t3_procs(fz_context* ctx, fz_font* font, bool& out, char* err = nullptr,
                                   size_t cap = 0) noexcept
{
    fz_buffer** procs = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(procs);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        procs = fz_font_t3_procs(ctx, font);
    }
    fz_catch(ctx) {
        failed = true;
        procs = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = (procs != nullptr);
    return SafeCall{true, false};
}

inline SafeCall safe_encode_character(fz_context* ctx, fz_font* font, int unicode, int& out, char* err = nullptr,
                                  size_t cap = 0) noexcept
{
    int gid = -1;
    bool failed = false;
    bool oom = false;
    fz_var(gid);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        gid = fz_encode_character(ctx, font, unicode);
    }
    fz_catch(ctx) {
        failed = true;
        gid = -1;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = gid;
    return SafeCall{true, false};
}

inline SafeCall safe_lookup_cjk_font(fz_context* ctx, int ordering, const unsigned char** data, int& size, int& index,
                                 char* err = nullptr, size_t cap = 0) noexcept
{
    const unsigned char* d = nullptr;
    int len = 0;
    int idx = 0;
    bool failed = false;
    bool oom = false;
    fz_var(d);
    fz_var(len);
    fz_var(idx);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        d = fz_lookup_cjk_font(ctx, ordering, &len, &idx);
    }
    fz_catch(ctx) {
        failed = true;
        d = nullptr;
        len = 0;
        idx = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *data = d;
    size = len;
    index = idx;
    return SafeCall{true, false};
}

inline SafeCall safe_lookup_builtin_font(fz_context* ctx, const char* name, const unsigned char** data, int& size,
                                     char* err = nullptr, size_t cap = 0) noexcept
{
    const unsigned char* d = nullptr;
    int len = 0;
    bool failed = false;
    bool oom = false;
    fz_var(d);
    fz_var(len);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        d = fz_lookup_builtin_font(ctx, name, 0, 0, &len);
    }
    fz_catch(ctx) {
        failed = true;
        d = nullptr;
        len = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *data = d;
    size = len;
    return SafeCall{true, false};
}

inline SafeCall safe_new_font_from_memory(fz_context* ctx, const unsigned char* data, int len, fz_font** out,
                                      char* err = nullptr, size_t cap = 0) noexcept
{
    fz_font* f = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(f);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        f = fz_new_font_from_memory(ctx, nullptr, data, len, 0, 0);
    }
    fz_catch(ctx) {
        failed = true;
        f = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = f;
    return SafeCall{!failed, failed && oom};
}

// ---------- 图像 ----------

inline SafeCall safe_compressed_image_buffer(fz_context* ctx, fz_image* image, fz_compressed_buffer** out,
                                         char* err = nullptr, size_t cap = 0) noexcept
{
    fz_compressed_buffer* cb = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(cb);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        cb = fz_compressed_image_buffer(ctx, image);
    }
    fz_catch(ctx) {
        failed = true;
        cb = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = cb;
    return SafeCall{true, false};
}

inline SafeCall safe_pixmap_samples(fz_context* ctx, const fz_pixmap* pix, unsigned char** out, char* err = nullptr,
                                size_t cap = 0) noexcept
{
    unsigned char* s = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(s);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        s = fz_pixmap_samples(ctx, pix);
    }
    fz_catch(ctx) {
        failed = true;
        s = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed || s == nullptr) return SafeCall{false, failed && oom};
    *out = s;
    return SafeCall{true, false};
}

inline SafeCall safe_buffer_storage(fz_context* ctx, fz_buffer* buf, unsigned char** data, size_t& len,
                                char* err = nullptr, size_t cap = 0) noexcept
{
    unsigned char* d = nullptr;
    size_t n = 0;
    bool failed = false;
    bool oom = false;
    fz_var(d);
    fz_var(n);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        n = fz_buffer_storage(ctx, buf, &d);
    }
    fz_catch(ctx) {
        failed = true;
        d = nullptr;
        n = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *data = d;
    len = n;
    return SafeCall{true, false};
}

inline SafeCall safe_open_image_decomp_stream(fz_context* ctx, fz_compressed_buffer* cb, fz_stream** out,
                                              char* err = nullptr, size_t cap = 0) noexcept
{
    fz_stream* stream = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(stream);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        stream = fz_open_image_decomp_stream_from_buffer(ctx, cb, nullptr);
    }
    fz_catch(ctx) {
        failed = true;
        stream = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = stream;
    return SafeCall{!failed && stream != nullptr, failed && oom};
}

inline SafeCall safe_read_stream(fz_context* ctx, fz_stream* stream, unsigned char* data, size_t len,
                                 size_t& out_read, char* err = nullptr, size_t cap = 0) noexcept
{
    size_t read = 0;
    bool failed = false;
    bool oom = false;
    fz_var(read);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        read = fz_read(ctx, stream, data, len);
    }
    fz_catch(ctx) {
        failed = true;
        read = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    out_read = read;
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_get_pixmap_from_image(fz_context* ctx, fz_image* image, int* w, int* h, fz_pixmap** out,
                                       char* err = nullptr, size_t cap = 0) noexcept
{
    fz_pixmap* p = nullptr;
    int rw = 0;
    int rh = 0;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(rw);
    fz_var(rh);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = fz_get_pixmap_from_image(ctx, image, nullptr, nullptr, &rw, &rh);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = p;
    if (w != nullptr) *w = rw;
    if (h != nullptr) *h = rh;
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_convert_pixmap(fz_context* ctx, const fz_pixmap* pix, fz_colorspace* cs_des,
                                int keep_alpha, fz_pixmap** out, char* err = nullptr,
                                size_t cap = 0) noexcept
{
    fz_pixmap* p = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = fz_convert_pixmap(ctx, pix, cs_des, nullptr, nullptr, fz_default_color_params, keep_alpha);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = p;
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_new_pixmap(fz_context* ctx, fz_colorspace* cs, int w, int h, int alpha, fz_pixmap** out,
                            char* err = nullptr, size_t cap = 0) noexcept
{
    fz_pixmap* p = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = fz_new_pixmap(ctx, cs, w, h, nullptr, alpha);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = p;
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_pixmap_as_png(fz_context* ctx, fz_pixmap* pix, fz_buffer** out, char* err = nullptr,
                               size_t cap = 0) noexcept
{
    fz_buffer* b = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(b);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        b = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
    }
    fz_catch(ctx) {
        failed = true;
        b = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = b;
    return SafeCall{!failed, failed && oom};
}

// ---------- 链接 / 页面 ----------

inline SafeCall safe_bound_page(fz_context* ctx, fz_page* page, fz_rect& out, char* err = nullptr,
                            size_t cap = 0) noexcept
{
    fz_rect r{};
    bool failed = false;
    bool oom = false;
    fz_var(r);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        r = fz_bound_page(ctx, page);
    }
    fz_catch(ctx) {
        failed = true;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = r;
    return SafeCall{true, false};
}

inline SafeCall safe_load_links(fz_context* ctx, fz_page* page, fz_link** out, char* err = nullptr,
                            size_t cap = 0) noexcept
{
    fz_link* links = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(links);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        links = fz_load_links(ctx, page);
    }
    fz_catch(ctx) {
        failed = true;
        links = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = links;
    return SafeCall{!failed, failed && oom};
}

inline SafeCall safe_resolve_link(fz_context* ctx, fz_document* doc, const char* uri, fz_location& out,
                              char* err = nullptr, size_t cap = 0) noexcept
{
    fz_location loc{-1, -1};
    float x = 0.0f;
    float y = 0.0f;
    bool failed = false;
    bool oom = false;
    fz_var(loc);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        loc = fz_resolve_link(ctx, doc, uri, &x, &y);
    }
    fz_catch(ctx) {
        failed = true;
        loc.page = -1;
        loc.chapter = -1;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    out = loc;
    return SafeCall{!failed, failed && oom};
}

// ---------- PDF 字体资源访问 ----------

inline SafeCall safe_pdf_specifics(fz_context* ctx, fz_document* doc, pdf_document** out, char* err = nullptr,
                               size_t cap = 0) noexcept
{
    pdf_document* p = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(p);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        p = pdf_specifics(ctx, doc);
    }
    fz_catch(ctx) {
        failed = true;
        p = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = p;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_page_resources(fz_context* ctx, fz_page* page, pdf_obj** out, char* err = nullptr,
                                    size_t cap = 0) noexcept
{
    pdf_obj* res = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(res);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        pdf_page* ppage = pdf_page_from_fz_page(ctx, page);
        if (ppage != nullptr) {
            res = pdf_page_resources(ctx, ppage);
        }
    }
    fz_catch(ctx) {
        failed = true;
        res = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = res;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_dict_gets(fz_context* ctx, pdf_obj* dict, const char* key, pdf_obj** out,
                               char* err = nullptr, size_t cap = 0) noexcept
{
    pdf_obj* v = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_dict_gets(ctx, dict, key);
    }
    fz_catch(ctx) {
        failed = true;
        v = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = v;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_is_dict(fz_context* ctx, pdf_obj* obj, bool& out, char* err = nullptr,
                             size_t cap = 0) noexcept
{
    int v = 0;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_is_dict(ctx, obj);
    }
    fz_catch(ctx) {
        failed = true;
        v = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = (v != 0);
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_is_array(fz_context* ctx, pdf_obj* obj, bool& out, char* err = nullptr,
                              size_t cap = 0) noexcept
{
    int v = 0;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_is_array(ctx, obj);
    }
    fz_catch(ctx) {
        failed = true;
        v = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = (v != 0);
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_is_stream(fz_context* ctx, pdf_obj* obj, bool& out, char* err = nullptr,
                               size_t cap = 0) noexcept
{
    int v = 0;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_is_stream(ctx, obj);
    }
    fz_catch(ctx) {
        failed = true;
        v = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = (v != 0);
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_dict_len(fz_context* ctx, pdf_obj* dict, int& out, char* err = nullptr,
                              size_t cap = 0) noexcept
{
    int n = 0;
    bool failed = false;
    bool oom = false;
    fz_var(n);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        n = pdf_dict_len(ctx, dict);
    }
    fz_catch(ctx) {
        failed = true;
        n = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = n;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_dict_get_val(fz_context* ctx, pdf_obj* dict, int idx, pdf_obj** out,
                                  char* err = nullptr, size_t cap = 0) noexcept
{
    pdf_obj* v = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_dict_get_val(ctx, dict, idx);
    }
    fz_catch(ctx) {
        failed = true;
        v = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = v;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_array_len(fz_context* ctx, pdf_obj* arr, int& out, char* err = nullptr,
                               size_t cap = 0) noexcept
{
    int n = 0;
    bool failed = false;
    bool oom = false;
    fz_var(n);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        n = pdf_array_len(ctx, arr);
    }
    fz_catch(ctx) {
        failed = true;
        n = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = n;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_array_get(fz_context* ctx, pdf_obj* arr, int idx, pdf_obj** out,
                               char* err = nullptr, size_t cap = 0) noexcept
{
    pdf_obj* v = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_array_get(ctx, arr, idx);
    }
    fz_catch(ctx) {
        failed = true;
        v = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = v;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_resolve_indirect(fz_context* ctx, pdf_obj* ref, pdf_obj** out,
                                      char* err = nullptr, size_t cap = 0) noexcept
{
    pdf_obj* v = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(v);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        v = pdf_resolve_indirect(ctx, ref);
    }
    fz_catch(ctx) {
        failed = true;
        v = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = v;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_to_name(fz_context* ctx, pdf_obj* obj, const char** out, char* err = nullptr,
                             size_t cap = 0) noexcept
{
    const char* name = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(name);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        name = pdf_to_name(ctx, obj);
    }
    fz_catch(ctx) {
        failed = true;
        name = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    *out = name;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_to_num(fz_context* ctx, pdf_obj* obj, int& out, char* err = nullptr,
                            size_t cap = 0) noexcept
{
    int n = 0;
    bool failed = false;
    bool oom = false;
    fz_var(n);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        n = pdf_to_num(ctx, obj);
    }
    fz_catch(ctx) {
        failed = true;
        n = 0;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    if (failed) return SafeCall{false, oom};
    out = n;
    return SafeCall{true, false};
}

inline SafeCall safe_pdf_load_stream(fz_context* ctx, pdf_obj* stream, fz_buffer** out, char* err = nullptr,
                                 size_t cap = 0) noexcept
{
    fz_buffer* b = nullptr;
    bool failed = false;
    bool oom = false;
    fz_var(b);
    fz_var(failed);
    fz_var(oom);
    fz_try(ctx) {
        b = pdf_load_stream(ctx, stream);
    }
    fz_catch(ctx) {
        failed = true;
        b = nullptr;
        copy_error_text(err, cap, fz_caught_message(ctx));
        oom = caught_is_oom(ctx);
        fz_ignore_error(ctx);
    }
    *out = b;
    return SafeCall{!failed, failed && oom};
}

}  // namespace ofdium::engine::detail
