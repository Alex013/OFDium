// OFDium 视觉度量工具：独立的 MuPDF PDF 页面渲染器。
//
// 职责：按给定 DPI 把 PDF 的全部页面渲染为白底 RGB PNG，并写出逐页清单 JSON，
// 供视觉门禁与 OFD 侧参考渲染结果逐页比对。本工具不链接 OFDium 任何内部代码，
// 只使用 MuPDF 公开 C API；与转换器实现解耦，避免“自证”。
//
// 用法：
//   ofdium-pdf-render <input.pdf> <outDir> [--dpi N] [--password P] [--manifest PATH]
//
// 输出：
//   <outDir>/page_1.png ... page_N.png
//   <outDir>/manifest.json（或 --manifest 指定路径）
//
// 失败语义：输入无法打开、需要/错误口令、页数为 0、任一页加载或渲染失败、
// 输出文件或清单写入失败，均返回非 0，并且不写出最终清单（不留下“看似成功”的清单）。

#include <mupdf/fitz.h>

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct PageInfo {
    int page = 0;
    int width_px = 0;
    int height_px = 0;
    double width_pt = 0.0;
    double height_pt = 0.0;
    std::string file;
};

void copy_caught(fz_context* ctx, char* out, size_t out_size) noexcept
{
    if (out == nullptr || out_size == 0) return;
    out[0] = '\0';
    const char* msg = fz_caught_message(ctx);
    if (msg == nullptr || msg[0] == '\0') return;
    std::snprintf(out, out_size, "%s", msg);
}

std::string wide_to_utf8(const std::wstring& text)
{
    if (text.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                           nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

// 打开文档：全部 MuPDF 调用收敛在 fz_try/fz_catch 内，失败写入 caught 并返回 nullptr。
fz_document* open_document(fz_context* ctx, const std::wstring& path, char* caught, size_t caught_size)
{
    fz_stream* stream = nullptr;
    fz_document* doc = nullptr;
    fz_var(stream);
    fz_var(doc);
    caught[0] = '\0';
    fz_try(ctx) {
        stream = fz_open_file_w(ctx, path.c_str());
        if (stream == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot open input file");
        doc = fz_open_document_with_stream(ctx, "application/pdf", stream);
    }
    fz_always(ctx) {
        if (stream != nullptr) {
            fz_drop_stream(ctx, stream);
            stream = nullptr;
        }
    }
    fz_catch(ctx) {
        copy_caught(ctx, caught, caught_size);
        doc = nullptr;
    }
    return doc;
}

int authenticate_document(fz_context* ctx, fz_document* doc, const std::wstring& password, bool has_password,
                          char* caught, size_t caught_size, bool& needs_password)
{
    int needs = 0;
    fz_var(needs);
    caught[0] = '\0';
    fz_try(ctx) {
        needs = fz_needs_password(ctx, doc);
    }
    fz_catch(ctx) {
        copy_caught(ctx, caught, caught_size);
        return -1;
    }
    needs_password = (needs != 0);
    if (needs == 0) return 1;
    if (!has_password) {
        std::snprintf(caught, caught_size, "PDF is encrypted and requires a password");
        return 0;
    }
    int auth_ok = 0;
    const std::string password_utf8 = wide_to_utf8(password);
    fz_var(auth_ok);
    caught[0] = '\0';
    fz_try(ctx) {
        auth_ok = fz_authenticate_password(ctx, doc, password_utf8.c_str());
    }
    fz_catch(ctx) {
        copy_caught(ctx, caught, caught_size);
        auth_ok = 0;
    }
    if (auth_ok == 0) {
        if (caught[0] == '\0') std::snprintf(caught, caught_size, "PDF password is incorrect");
        return 0;
    }
    return 1;
}

int count_pages(fz_context* ctx, fz_document* doc, char* caught, size_t caught_size)
{
    int pages = 0;
    fz_var(pages);
    caught[0] = '\0';
    fz_try(ctx) {
        pages = fz_count_pages(ctx, doc);
    }
    fz_catch(ctx) {
        copy_caught(ctx, caught, caught_size);
        pages = -1;
    }
    return pages;
}

fz_page* load_page(fz_context* ctx, fz_document* doc, int index, char* caught, size_t caught_size)
{
    fz_page* page = nullptr;
    fz_var(page);
    caught[0] = '\0';
    fz_try(ctx) {
        page = fz_load_page(ctx, doc, index);
    }
    fz_catch(ctx) {
        copy_caught(ctx, caught, caught_size);
        page = nullptr;
    }
    return page;
}

// 单页渲染：与基线（150 DPI、白底不透明 RGB）口径一致；PNG 字节写文件在 MuPDF setjmp 之外完成。
bool render_page_png(fz_context* ctx, fz_page* page, int dpi, const std::filesystem::path& output_path,
                     PageInfo& info, char* caught, size_t caught_size)
{
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_buffer* buf = nullptr;
    unsigned char* data = nullptr;
    size_t len = 0;
    int width_px = 0;
    int height_px = 0;
    int failed = 0;
    double width_pt = 0.0;
    double height_pt = 0.0;

    caught[0] = '\0';
    fz_var(pix);
    fz_var(dev);
    fz_var(buf);
    fz_var(data);
    fz_var(len);
    fz_var(width_px);
    fz_var(height_px);
    fz_var(failed);
    fz_var(width_pt);
    fz_var(height_pt);

    fz_try(ctx) {
        const fz_rect bounds = fz_bound_page(ctx, page);
        width_pt = static_cast<double>(bounds.x1 - bounds.x0);
        height_pt = static_cast<double>(bounds.y1 - bounds.y0);
        const float zoom = static_cast<float>(dpi) / 72.0f;
        const fz_matrix ctm = fz_scale(zoom, zoom);
        const fz_irect bbox = fz_round_rect(fz_transform_rect(bounds, ctm));
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), bbox, nullptr, 0);
        if (pix == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot allocate pixmap");
        fz_clear_pixmap_with_value(ctx, pix, 255);
        dev = fz_new_draw_device(ctx, ctm, pix);
        if (dev == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot create draw device");
        fz_run_page(ctx, page, dev, fz_identity, nullptr);
        fz_close_device(ctx, dev);
        fz_drop_device(ctx, dev);
        dev = nullptr;
        width_px = pix->w;
        height_px = pix->h;
        buf = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        if (buf == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot encode PNG");
        len = fz_buffer_storage(ctx, buf, &data);
        if (data == nullptr || len == 0) fz_throw(ctx, FZ_ERROR_GENERIC, "empty PNG buffer");
    }
    fz_always(ctx) {
        if (dev != nullptr) {
            fz_drop_device(ctx, dev);
            dev = nullptr;
        }
        if (pix != nullptr) {
            fz_drop_pixmap(ctx, pix);
            pix = nullptr;
        }
    }
    fz_catch(ctx) {
        copy_caught(ctx, caught, caught_size);
        failed = 1;
    }

    if (failed != 0 || buf == nullptr || data == nullptr || len == 0) {
        if (buf != nullptr) fz_drop_buffer(ctx, buf);
        if (caught[0] == '\0') std::snprintf(caught, caught_size, "render failed");
        return false;
    }

    bool write_ok = false;
    {
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
            write_ok = static_cast<bool>(out);
        }
    }
    fz_drop_buffer(ctx, buf);
    if (!write_ok) {
        std::snprintf(caught, caught_size, "cannot write output PNG");
        return false;
    }

    info.width_px = width_px;
    info.height_px = height_px;
    info.width_pt = width_pt;
    info.height_pt = height_pt;
    return true;
}

void print_usage()
{
    std::fprintf(stderr,
                 "usage: ofdium-pdf-render <input.pdf> <outDir> [--dpi N] [--password P] [--manifest PATH]\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    const std::wstring input_path = argv[1];
    const std::wstring out_dir = argv[2];
    int dpi = 150;
    std::wstring password;
    bool has_password = false;
    std::filesystem::path manifest_path;

    for (int i = 3; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--help" || arg == L"-h") {
            print_usage();
            return 0;
        }
        if (arg == L"--dpi" && i + 1 < argc) {
            dpi = std::wcstol(argv[++i], nullptr, 10);
            continue;
        }
        if (arg == L"--password" && i + 1 < argc) {
            password = argv[++i];
            has_password = true;
            continue;
        }
        if (arg == L"--manifest" && i + 1 < argc) {
            manifest_path = std::filesystem::path(argv[++i]);
            continue;
        }
        std::fprintf(stderr, "error: unknown or incomplete option\n");
        print_usage();
        return 2;
    }
    if (dpi <= 0 || dpi > 2400) {
        std::fprintf(stderr, "error: dpi must be in range 1..2400\n");
        return 2;
    }

    const std::filesystem::path out_path = std::filesystem::path(out_dir);
    if (manifest_path.empty()) manifest_path = out_path / "manifest.json";
    std::error_code ec;
    std::filesystem::create_directories(out_path, ec);
    if (ec) {
        std::fprintf(stderr, "error: cannot create output directory: %s\n", ec.message().c_str());
        return 1;
    }
    // 清除旧清单，避免失败时留下上次成功的结果被误判为本次通过。
    std::filesystem::remove(manifest_path, ec);

    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_UNLIMITED);
    if (ctx == nullptr) {
        std::fprintf(stderr, "error: cannot create MuPDF context\n");
        return 1;
    }
    fz_register_document_handlers(ctx);

    char caught[512] = {};
    fz_document* doc = open_document(ctx, input_path, caught, sizeof(caught));
    if (doc == nullptr) {
        std::fprintf(stderr, "error: cannot open PDF: %s\n", caught[0] != '\0' ? caught : "unknown error");
        fz_drop_context(ctx);
        return 1;
    }

    bool needs_password = false;
    const int auth = authenticate_document(ctx, doc, password, has_password, caught, sizeof(caught), needs_password);
    if (auth != 1) {
        std::fprintf(stderr, "error: %s\n", caught[0] != '\0' ? caught : "authentication failed");
        fz_drop_document(ctx, doc);
        fz_drop_context(ctx);
        return 1;
    }

    const int pages = count_pages(ctx, doc, caught, sizeof(caught));
    if (pages <= 0) {
        std::fprintf(stderr, "error: %s\n", caught[0] != '\0' ? caught : "PDF has no pages");
        fz_drop_document(ctx, doc);
        fz_drop_context(ctx);
        return 1;
    }

    std::vector<PageInfo> infos;
    infos.reserve(static_cast<size_t>(pages));
    int exit_code = 0;
    for (int index = 0; index < pages; ++index) {
        fz_page* page = load_page(ctx, doc, index, caught, sizeof(caught));
        if (page == nullptr) {
            std::fprintf(stderr, "error: page %d load failed: %s\n", index + 1,
                         caught[0] != '\0' ? caught : "unknown error");
            exit_code = 1;
            break;
        }
        PageInfo info;
        info.page = index + 1;
        info.file = "page_" + std::to_string(index + 1) + ".png";
        const std::filesystem::path png_path = out_path / info.file;
        const bool ok = render_page_png(ctx, page, dpi, png_path, info, caught, sizeof(caught));
        fz_drop_page(ctx, page);
        if (!ok) {
            std::fprintf(stderr, "error: page %d render failed: %s\n", index + 1,
                         caught[0] != '\0' ? caught : "unknown error");
            exit_code = 1;
            break;
        }
        infos.push_back(info);
    }
    fz_drop_document(ctx, doc);
    fz_drop_context(ctx);

    if (exit_code != 0) {
        std::filesystem::remove(manifest_path, ec);
        return 1;
    }

    {
        std::ofstream manifest(manifest_path, std::ios::binary | std::ios::trunc);
        if (!manifest) {
            std::fprintf(stderr, "error: cannot write manifest\n");
            return 1;
        }
        manifest << "{\n";
        manifest << "  \"schema\": \"ofdium.pdf-render/1\",\n";
        manifest << "  \"dpi\": " << dpi << ",\n";
        manifest << "  \"page_count\": " << infos.size() << ",\n";
        manifest << "  \"pages\": [\n";
        for (size_t i = 0; i < infos.size(); ++i) {
            const PageInfo& info = infos[i];
            manifest << "    {\"page\": " << info.page << ", \"width_pt\": " << info.width_pt
                     << ", \"height_pt\": " << info.height_pt << ", \"width_px\": " << info.width_px
                     << ", \"height_px\": " << info.height_px << ", \"file\": \"" << info.file << "\"}"
                     << (i + 1 < infos.size() ? "," : "") << "\n";
        }
        manifest << "  ]\n";
        manifest << "}\n";
        if (!manifest) {
            std::fprintf(stderr, "error: failed writing manifest\n");
            std::filesystem::remove(manifest_path, ec);
            return 1;
        }
    }

    std::printf("rendered %d pages at %d dpi -> %s\n", pages, dpi, manifest_path.string().c_str());
    return 0;
}
