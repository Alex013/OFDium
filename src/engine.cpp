#include "engine.h"
#include "capture_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace ofdium::engine {

struct Document::Impl {
    fz_context* ctx = nullptr;
    fz_document* doc = nullptr;
    DocumentInfo info;

    ~Impl()
    {
        if (ctx != nullptr) {
            if (doc != nullptr) {
                fz_drop_document(ctx, doc);
                doc = nullptr;
            }
            fz_drop_context(ctx);
            ctx = nullptr;
        }
    }
};

namespace {

// MuPDF 资源统一释放：调用方用 fz_try/fz_always 包裹。
struct PageGuard {
    fz_context* ctx;
    fz_page* page = nullptr;
    ~PageGuard() { fz_drop_page(ctx, page); }
};

bool load_page(fz_context* ctx, fz_document* doc, int page_index, PageGuard& guard, std::string& error)
{
    std::string caught;
    fz_try(ctx) {
        guard.page = fz_load_page(ctx, doc, page_index);
    }
    fz_catch(ctx) {
        caught = fz_caught_message(ctx);
    }
    if (guard.page == nullptr) {
        error = caught.empty() ? "failed to load PDF page" : caught;
        return false;
    }
    return true;
}

}  // namespace

Document::Document(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Document::~Document() = default;

const DocumentInfo& Document::info() const
{
    return impl_->info;
}

std::unique_ptr<Document> Document::open(const std::wstring& path, const std::string& password, bool has_password,
                                         EngineError& error)
{
    auto impl = std::make_unique<Impl>();
    impl->ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (impl->ctx == nullptr) {
        error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY, "cannot create MuPDF context"};
        return nullptr;
    }
    fz_register_document_handlers(impl->ctx);

    // 注意：fz_try 块内不能 return（会跳过 MuPDF 错误栈清理，Debug 库会断言）。
    std::string caught;
    fz_stream* stream = nullptr;
    fz_try(impl->ctx) {
        stream = fz_open_file_w(impl->ctx, path.c_str());
    }
    fz_catch(impl->ctx) {
        caught = fz_caught_message(impl->ctx);
    }
    if (stream == nullptr) {
        error = EngineError{OFDIUM_ERR_IO, "cannot open PDF file: " + caught};
        return nullptr;
    }

    fz_document* doc = nullptr;
    fz_try(impl->ctx) {
        doc = fz_open_document_with_stream(impl->ctx, "application/pdf", stream);
    }
    fz_always(impl->ctx) {
        fz_drop_stream(impl->ctx, stream);
    }
    fz_catch(impl->ctx) {
        caught = fz_caught_message(impl->ctx);
    }
    if (doc == nullptr) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot parse PDF document: " + caught};
        return nullptr;
    }
    impl->doc = doc;

    // 加密标志：只要 PDF trailer 有 /Encrypt 即为 true（owner 口令无密码打开也算）。
    bool encrypted = false;
    fz_try(impl->ctx) {
        pdf_document* pdf = pdf_specifics(impl->ctx, impl->doc);
        if (pdf != nullptr) {
            pdf_obj* trailer = pdf_trailer(impl->ctx, pdf);
            pdf_obj* enc = pdf_dict_gets(impl->ctx, trailer, "Encrypt");
            encrypted = (enc != nullptr);
        }
    }
    fz_catch(impl->ctx) {
        encrypted = false;
    }

    if (fz_needs_password(impl->ctx, impl->doc)) {
        if (!has_password) {
            error = EngineError{OFDIUM_ERR_PASSWORD_REQUIRED, "PDF is encrypted and requires a password"};
            return nullptr;
        }
        int ok = 0;
        fz_try(impl->ctx) {
            ok = fz_authenticate_password(impl->ctx, impl->doc, password.c_str());
        }
        fz_catch(impl->ctx) {
            caught = fz_caught_message(impl->ctx);
            ok = 0;
        }
        if (!ok) {
            error = EngineError{OFDIUM_ERR_WRONG_PASSWORD, "PDF password is incorrect"};
            return nullptr;
        }
    }

    int pages = 0;
    caught.clear();
    fz_try(impl->ctx) {
        pages = fz_count_pages(impl->ctx, impl->doc);
    }
    fz_catch(impl->ctx) {
        caught = fz_caught_message(impl->ctx);
    }
    if (pages <= 0) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF,
                            caught.empty() ? "PDF has no pages" : "cannot count PDF pages: " + caught};
        return nullptr;
    }
    impl->info.page_count = pages;
    impl->info.encrypted = encrypted;
    return std::unique_ptr<Document>(new Document(std::move(impl)));
}

bool Document::page_box_pt(int page_index, double box[4], EngineError& error) const
{
    PageGuard guard{impl_->ctx};
    std::string msg;
    if (!load_page(impl_->ctx, impl_->doc, page_index, guard, msg)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot load page: " + msg};
        return false;
    }
    fz_rect r{};
    std::string caught;
    fz_try(impl_->ctx) {
        r = fz_bound_page(impl_->ctx, guard.page);
    }
    fz_catch(impl_->ctx) {
        caught = fz_caught_message(impl_->ctx);
    }
    if (!caught.empty()) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot bound page: " + caught};
        return false;
    }
    const double w = static_cast<double>(r.x1) - static_cast<double>(r.x0);
    const double h = static_cast<double>(r.y1) - static_cast<double>(r.y0);
    if (!(w > 0.0) || !(h > 0.0) || !std::isfinite(w) || !std::isfinite(h)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "page has invalid dimensions"};
        return false;
    }
    box[0] = r.x0;
    box[1] = r.y0;
    box[2] = r.x1;
    box[3] = r.y1;
    return true;
}

bool Document::capture_page(int page_index, model::PageIR& out, EngineError& error,
                            ofdium_font_policy font_policy) const
{
    PageGuard guard{impl_->ctx};
    std::string msg;
    if (!load_page(impl_->ctx, impl_->doc, page_index, guard, msg)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot load page: " + msg};
        return false;
    }
    if (!detail::capture_page_impl(impl_->ctx, guard.page, out, msg, font_policy)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot capture page: " + msg};
        return false;
    }
    return true;
}

bool Document::render_page(int page_index, int dpi, ofdium_raster_format format, int jpeg_quality,
                           model::RenderedImage& out, EngineError& error) const
{
    PageGuard guard{impl_->ctx};
    std::string msg;
    if (!load_page(impl_->ctx, impl_->doc, page_index, guard, msg)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot load page: " + msg};
        return false;
    }
    fz_context* ctx = impl_->ctx;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_buffer* buf = nullptr;
    std::string caught;
    int w = 0;
    int h = 0;
    bool ok = false;
    fz_try(ctx) {
        const fz_rect bounds = fz_bound_page(ctx, guard.page);
        const float zoom = static_cast<float>(dpi) / 72.0f;
        const fz_matrix ctm = fz_scale(zoom, zoom);
        const fz_irect bbox = fz_round_rect(fz_transform_rect(bounds, ctm));
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), bbox, nullptr, 0);
        fz_clear_pixmap_with_value(ctx, pix, 255);
        dev = fz_new_draw_device(ctx, ctm, pix);
        fz_run_page(ctx, guard.page, dev, fz_identity, nullptr);
        fz_close_device(ctx, dev);
        fz_drop_device(ctx, dev);
        dev = nullptr;
        if (format == OFDIUM_RASTER_JPEG) {
            buf = fz_new_buffer_from_pixmap_as_jpeg(ctx, pix, fz_default_color_params, jpeg_quality, 0);
        }
        else {
            buf = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        }
        w = pix->w;
        h = pix->h;
        unsigned char* data = nullptr;
        const size_t len = fz_buffer_storage(ctx, buf, &data);
        if (data != nullptr && len > 0) {
            out.bytes.assign(data, data + len);
            out.format = (format == OFDIUM_RASTER_JPEG) ? "jpg" : "png";
            out.width = w;
            out.height = h;
            ok = true;
        }
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, buf);
        fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, pix);
    }
    fz_catch(ctx) {
        caught = fz_caught_message(ctx);
    }
    if (!ok) {
        error = EngineError{OFDIUM_ERR_INTERNAL,
                            caught.empty() ? "page render produced empty image" : "page render failed: " + caught};
        return false;
    }
    return true;
}

const char* mupdf_version()
{
    return FZ_VERSION;
}

}  // namespace ofdium::engine
