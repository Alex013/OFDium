// P0 技术验证命令行原型：信息查看、事件探测、最小 PDF->OFD 转换、MuPDF 页面渲染。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "capture.h"
#include "ofd_writer.h"

namespace {

using p0::PageCapture;
using p0::PageOut;

std::string to_utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string utf8_lossy(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            i++;
            continue;
        }
        int n = 0;
        if (c >= 0xF0 && c <= 0xF4) n = 4;
        else if (c >= 0xE0 && c <= 0xEF) n = 3;
        else if (c >= 0xC2 && c <= 0xDF) n = 2;
        bool ok = n > 0 && i + static_cast<size_t>(n) <= s.size();
        if (ok) {
            for (int k = 1; k < n; ++k) {
                if ((static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) {
            out.append(s, i, static_cast<size_t>(n));
            i += static_cast<size_t>(n);
        }
        else {
            out += "\xEF\xBF\xBD";
            i++;
        }
    }
    return out;
}

std::string json_escape(const std::string& raw)
{
    const std::string s = utf8_lossy(raw);
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                }
                else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

void write_file(const std::filesystem::path& path, const void* data, size_t len)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) throw std::runtime_error("cannot open output file for writing");
    if (len > 0) f.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
    f.close();
    if (!f) throw std::runtime_error("failed writing output file");
}

std::vector<uint8_t> read_file(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open input file");
    f.seekg(0, std::ios::end);
    std::streamoff n = f.tellg();
    if (n < 0) throw std::runtime_error("cannot determine input size");
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(n));
    if (n > 0) f.read(reinterpret_cast<char*>(data.data()), n);
    if (!f) throw std::runtime_error("failed reading input file");
    return data;
}

struct CtxDoc {
    fz_context* ctx = nullptr;
    fz_document* doc = nullptr;
    ~CtxDoc()
    {
        if (ctx != nullptr) {
            fz_drop_document(ctx, doc);
            fz_drop_context(ctx);
        }
    }
};

void open_doc(CtxDoc& cd, const std::filesystem::path& pdf_path, const std::string& password, bool& needs_password)
{
    needs_password = false;
    cd.ctx = fz_new_context(nullptr, nullptr, FZ_STORE_UNLIMITED);
    if (!cd.ctx) throw std::runtime_error("fz_new_context failed");
    fz_register_document_handlers(cd.ctx);
    std::string err;
    std::string utf8_path = to_utf8(pdf_path.wstring());
    fz_try(cd.ctx) {
        cd.doc = fz_open_document(cd.ctx, utf8_path.c_str());
    }
    fz_catch(cd.ctx) {
        err = fz_caught_message(cd.ctx);
    }
    if (!cd.doc) throw std::runtime_error("open failed: " + err);
    if (fz_needs_password(cd.ctx, cd.doc)) {
        if (password.empty()) {
            needs_password = true;
            throw std::runtime_error("PDF is encrypted: password required (use --password)");
        }
        int ok = fz_authenticate_password(cd.ctx, cd.doc, password.c_str());
        if (!ok) throw std::runtime_error("wrong password");
    }
}

fz_page* load_page_checked(fz_context* ctx, fz_document* doc, int page_index)
{
    fz_page* page = nullptr;
    std::string err;
    fz_try(ctx) {
        page = fz_load_page(ctx, doc, page_index);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
    }
    if (!page) throw std::runtime_error("load page failed: " + err);
    return page;
}

void drop_page(fz_context* ctx, fz_page*& page)
{
    if (page) {
        fz_drop_page(ctx, page);
        page = nullptr;
    }
}

std::string doc_id_from_file(const std::filesystem::path& path, size_t page_count, int first_page, int last_page)
{
    uint64_t h1 = 1469598103934665603ULL;
    uint64_t h2 = 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL;
    try {
        auto data = read_file(path);
        for (uint8_t b : data) {
            h1 ^= b;
            h1 *= 1099511628211ULL;
            h2 = (h2 ^ (b + 0x9E)) * 0x100000001B3ULL;
            h2 ^= h2 >> 29;
        }
    }
    catch (...) {
    }
    h1 ^= static_cast<uint64_t>(page_count) * 0x9E3779B97F4A7C15ULL;
    h2 ^= static_cast<uint64_t>(first_page) * 0xBF58476D1CE4E5B9ULL;
    h2 ^= static_cast<uint64_t>(last_page) * 0x94D049BB133111EBULL;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return buf;
}

std::vector<int> parse_pages(const std::string& spec, int page_count)
{
    std::vector<int> out;
    std::stringstream ss(spec);
    std::string token;
    while (std::getline(ss, token, ',')) {
        if (token.empty()) continue;
        size_t dash = token.find('-');
        auto to_page = [&](const std::string& s) -> int {
            size_t pos = 0;
            int v = std::stoi(s, &pos);
            if (pos != s.size() || v < 1 || v > page_count) throw std::runtime_error("page out of range: " + s);
            return v - 1;
        };
        if (dash == std::string::npos) {
            out.push_back(to_page(token));
        }
        else {
            int a = to_page(token.substr(0, dash));
            int b = to_page(token.substr(dash + 1));
            if (a > b) std::swap(a, b);
            for (int p = a; p <= b; ++p) out.push_back(p);
        }
    }
    if (out.empty()) throw std::runtime_error("empty page selection");
    return out;
}

void print_bound_info(const char* label, const fz_rect& b)
{
    double w_mm = (b.x1 - b.x0) * p0::kMmPerPt;
    double h_mm = (b.y1 - b.y0) * p0::kMmPerPt;
    std::printf("%s bound=(%.3f %.3f %.3f %.3f)pt size=%.3f x %.3f mm\n", label, b.x0, b.y0, b.x1, b.y1, w_mm, h_mm);
}

void append_counts_json(std::ostringstream& os, const p0::Counts& c)
{
    os << "{\"paths\":" << c.paths << ",\"fills\":" << c.fills << ",\"strokes\":" << c.strokes
       << ",\"texts\":" << c.texts << ",\"glyphs\":" << c.glyphs << ",\"images\":" << c.images
       << ",\"clips\":" << c.clips << ",\"stroke_clips\":" << c.stroke_clips << ",\"text_clips\":" << c.text_clips
       << ",\"image_clips\":" << c.image_clips << ",\"shadings\":" << c.shadings << ",\"tiles\":" << c.tiles
       << ",\"groups\":" << c.groups << ",\"nondefault_groups\":" << c.nondefault_groups
       << ",\"masks\":" << c.masks << ",\"layers\":" << c.layers << ",\"image_masks\":" << c.image_masks
       << ",\"stroke_texts\":" << c.stroke_texts << ",\"ignore_texts\":" << c.ignore_texts
       << ",\"type3_texts\":" << c.type3_texts << ",\"rotated_texts\":" << c.rotated_texts
       << ",\"rotated_images\":" << c.rotated_images << ",\"unmapped_unicode\":" << c.unmapped_unicode << "}";
}

struct FontSummary {
    std::string name;
    bool bold = false, italic = false, serif = false, mono = false, type3 = false;
    int text_items = 0;
    int glyphs = 0;
    double size_pt = 0;
};
std::vector<FontSummary> summarize_fonts(const PageCapture& cap)
{
    std::map<std::string, FontSummary> m;
    for (const auto& t : cap.texts) {
        std::string key = t.font_name + "|" + (t.bold ? "b" : "-") + (t.italic ? "i" : "-") + (t.serif ? "s" : "-") +
                          (t.mono ? "m" : "-") + (t.type3 ? "3" : "-");
        FontSummary& f = m[key];
        f.name = t.font_name;
        f.bold = t.bold;
        f.italic = t.italic;
        f.serif = t.serif;
        f.mono = t.mono;
        f.type3 = t.type3;
        f.text_items++;
        f.glyphs += static_cast<int>(t.glyphs.size());
        f.size_pt = t.size_pt;
    }
    std::vector<FontSummary> out;
    for (auto& kv : m) out.push_back(kv.second);
    return out;
}

void append_fonts_json(std::ostringstream& os, const PageCapture& cap)
{
    os << "[";
    auto fonts = summarize_fonts(cap);
    for (size_t i = 0; i < fonts.size(); ++i) {
        const auto& f = fonts[i];
        if (i) os << ",";
        os << "{\"name\":\"" << json_escape(f.name) << "\",\"bold\":" << (f.bold ? "true" : "false")
           << ",\"italic\":" << (f.italic ? "true" : "false") << ",\"serif\":" << (f.serif ? "true" : "false")
           << ",\"mono\":" << (f.mono ? "true" : "false") << ",\"type3\":" << (f.type3 ? "true" : "false")
           << ",\"text_items\":" << f.text_items << ",\"glyphs\":" << f.glyphs << ",\"size_pt\":" << f.size_pt
           << "}";
    }
    os << "]";
}

void append_reasons_json(std::ostringstream& os, const std::vector<std::string>& reasons)
{
    os << "[";
    for (size_t i = 0; i < reasons.size(); ++i) {
        if (i) os << ",";
        os << "\"" << json_escape(reasons[i]) << "\"";
    }
    os << "]";
}

void append_images_json(std::ostringstream& os, const PageCapture& cap)
{
    os << "[";
    for (size_t i = 0; i < cap.images.size(); ++i) {
        const auto& im = cap.images[i];
        if (i) os << ",";
        os << "{\"format\":\"" << json_escape(im.format) << "\",\"codec\":\"" << json_escape(im.codec)
           << "\",\"width\":" << im.width << ",\"height\":" << im.height << ",\"bytes\":" << im.bytes.size()
           << ",\"rotated\":" << (im.rotated ? "true" : "false") << "}";
    }
    os << "]";
}

int cmd_info(const std::vector<std::wstring>& args)
{
    if (args.size() < 3) throw std::runtime_error("usage: info <pdf> [--password <pwd>]");
    std::string password;
    for (size_t i = 3; i < args.size(); ++i) {
        std::string a = to_utf8(args[i]);
        if (a == "--password" && i + 1 < args.size()) password = to_utf8(args[++i]);
    }
    CtxDoc cd;
    bool needs_pwd = false;
    open_doc(cd, args[2], password, needs_pwd);
    fz_context* ctx = cd.ctx;
    int pages = 0;
    std::string err;
    fz_try(ctx) {
        pages = fz_count_pages(ctx, cd.doc);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
    }
    if (pages <= 0 && !err.empty()) throw std::runtime_error("count pages failed: " + err);
    std::printf("mupdf %s, pages=%d\n", FZ_VERSION, pages);
    int show = std::min(pages, 12);
    for (int i = 0; i < show; ++i) {
        fz_page* page = load_page_checked(ctx, cd.doc, i);
        fz_rect b = fz_bound_page(ctx, page);
        char label[64];
        std::snprintf(label, sizeof(label), "page %d", i + 1);
        print_bound_info(label, b);
        drop_page(ctx, page);
    }
    return 0;
}

int cmd_probe(const std::vector<std::wstring>& args)
{
    if (args.size() < 3) throw std::runtime_error("usage: probe <pdf> [--page N] [--password pwd] [--json out.json]");
    int page_no = 1;
    std::string password;
    std::wstring json_path;
    for (size_t i = 3; i < args.size(); ++i) {
        std::string a = to_utf8(args[i]);
        if (a == "--page" && i + 1 < args.size()) page_no = std::stoi(to_utf8(args[++i]));
        else if (a == "--password" && i + 1 < args.size()) password = to_utf8(args[++i]);
        else if (a == "--json" && i + 1 < args.size()) json_path = args[++i];
    }
    CtxDoc cd;
    bool needs_pwd = false;
    open_doc(cd, args[2], password, needs_pwd);
    fz_context* ctx = cd.ctx;
    int pages = 0;
    fz_try(ctx) { pages = fz_count_pages(ctx, cd.doc); } fz_catch(ctx) {}
    if (page_no < 1 || page_no > pages) throw std::runtime_error("page out of range");
    fz_page* page = load_page_checked(ctx, cd.doc, page_no - 1);
    PageCapture cap = p0::capture_page(ctx, page);
    drop_page(ctx, page);

    std::printf("page %d/%d counts: paths=%u texts=%u glyphs=%u images=%u clips=%u shadings=%u tiles=%u groups=%u(nondefault %u) masks=%u layers=%u image_masks=%u stroke_texts=%u ignore_texts=%u type3=%u rotated_texts=%u rotated_images=%u unmapped_unicode=%u\n",
                page_no, pages, cap.counts.paths, cap.counts.texts, cap.counts.glyphs, cap.counts.images,
                cap.counts.clips, cap.counts.shadings, cap.counts.tiles, cap.counts.groups,
                cap.counts.nondefault_groups, cap.counts.masks, cap.counts.layers, cap.counts.image_masks,
                cap.counts.stroke_texts, cap.counts.ignore_texts, cap.counts.type3_texts,
                cap.counts.rotated_texts, cap.counts.rotated_images, cap.counts.unmapped_unicode);
    std::printf("fallback reasons (%zu):", cap.fallbacks.size());
    for (const auto& r : cap.fallbacks) std::printf(" %s", r.c_str());
    std::printf("\n");

    auto fonts = summarize_fonts(cap);
    std::printf("fonts (%zu):\n", fonts.size());
    for (const auto& f : fonts) {
        std::printf("  name=\"%s\" bold=%d italic=%d serif=%d mono=%d type3=%d items=%d glyphs=%d size=%.2fpt\n",
                    f.name.c_str(), f.bold ? 1 : 0, f.italic ? 1 : 0, f.serif ? 1 : 0, f.mono ? 1 : 0,
                    f.type3 ? 1 : 0, f.text_items, f.glyphs, f.size_pt);
    }
    std::printf("images (%zu):\n", cap.images.size());
    for (const auto& im : cap.images) {
        std::printf("  format=%s codec=%s %dx%d bytes=%zu rect=(%.1f %.1f %.1f %.1f)pt rotated=%d\n",
                    im.format.c_str(), im.codec.c_str(), im.width, im.height, im.bytes.size(), im.rect[0],
                    im.rect[1], im.rect[2], im.rect[3], im.rotated ? 1 : 0);
    }

    if (!json_path.empty()) {
        std::ostringstream os;
        os << "{\"tool\":\"p0_probe\",\"command\":\"probe\",\"mupdf_version\":\"" << FZ_VERSION
           << "\",\"page\":" << page_no << ",\"page_count\":" << pages << ",\"bound_pt\":[" << cap.bound[0] << ","
           << cap.bound[1] << "," << cap.bound[2] << "," << cap.bound[3] << "],\"counts\":";
        append_counts_json(os, cap.counts);
        os << ",\"fallback_reasons\":";
        append_reasons_json(os, cap.fallbacks);
        os << ",\"fonts\":";
        append_fonts_json(os, cap);
        os << ",\"images\":";
        append_images_json(os, cap);
        os << "}\n";
        std::string text = os.str();
        write_file(std::filesystem::path(json_path), text.data(), text.size());
    }
    return 0;
}

int cmd_render(const std::vector<std::wstring>& args)
{
    if (args.size() < 5) throw std::runtime_error("usage: render <pdf> <page> <out.png> [--dpi N] [--password pwd]");
    int page_no = std::stoi(to_utf8(args[3]));
    float dpi = 150.0f;
    std::string password;
    for (size_t i = 5; i < args.size(); ++i) {
        std::string a = to_utf8(args[i]);
        if (a == "--dpi" && i + 1 < args.size()) dpi = std::stof(to_utf8(args[++i]));
        else if (a == "--password" && i + 1 < args.size()) password = to_utf8(args[++i]);
    }
    CtxDoc cd;
    bool needs_pwd = false;
    open_doc(cd, args[2], password, needs_pwd);
    fz_context* ctx = cd.ctx;
    int pages = 0;
    fz_try(ctx) { pages = fz_count_pages(ctx, cd.doc); } fz_catch(ctx) {}
    if (page_no < 1 || page_no > pages) throw std::runtime_error("page out of range");
    fz_page* page = load_page_checked(ctx, cd.doc, page_no - 1);
    p0::RenderedImage img = p0::render_page_png(ctx, page, dpi);
    drop_page(ctx, page);
    write_file(std::filesystem::path(args[4]), img.png.data(), img.png.size());
    std::printf("rendered page %d at %.1f dpi -> %dx%d (%zu bytes)\n", page_no, dpi, img.width, img.height,
                img.png.size());
    return 0;
}

int cmd_convert(const std::vector<std::wstring>& args)
{
    if (args.size() < 4) {
        throw std::runtime_error(
            "usage: convert <pdf> <out.ofd> [--pages a-b] [--dpi N] [--raster] [--password pwd] [--report out.json]");
    }
    std::string page_spec = "1";
    float dpi = 150.0f;
    bool force_raster = false;
    std::string password;
    std::wstring report_path;
    for (size_t i = 4; i < args.size(); ++i) {
        std::string a = to_utf8(args[i]);
        if (a == "--pages" && i + 1 < args.size()) page_spec = to_utf8(args[++i]);
        else if (a == "--dpi" && i + 1 < args.size()) dpi = std::stof(to_utf8(args[++i]));
        else if (a == "--raster") force_raster = true;
        else if (a == "--password" && i + 1 < args.size()) password = to_utf8(args[++i]);
        else if (a == "--report" && i + 1 < args.size()) report_path = args[++i];
    }
    if (!(dpi >= 36.0f && dpi <= 1200.0f)) throw std::runtime_error("dpi out of range");

    CtxDoc cd;
    bool needs_pwd = false;
    open_doc(cd, args[2], password, needs_pwd);
    fz_context* ctx = cd.ctx;
    int pages = 0;
    fz_try(ctx) { pages = fz_count_pages(ctx, cd.doc); } fz_catch(ctx) {}
    std::vector<int> selected = parse_pages(page_spec, pages);

    p0::OfdBuilder builder;
    struct PageReport {
        int page_no = 0;
        std::string mode;
        std::vector<std::string> reasons;
        p0::Counts counts;
        std::vector<FontSummary> fonts;
        std::vector<p0::ImageItem> images;
        int raster_w = 0, raster_h = 0;
    };
    std::vector<PageReport> report;

    for (int page_index : selected) {
        fz_page* page = load_page_checked(ctx, cd.doc, page_index);
        PageReport pr;
        pr.page_no = page_index + 1;
        PageOut po;
        try {
            if (!force_raster) {
                po.cap = p0::capture_page(ctx, page);
                pr.counts = po.cap.counts;
                pr.fonts = summarize_fonts(po.cap);
                pr.images = po.cap.images;
                if (po.cap.fallbacks.empty()) {
                    po.raster = false;
                    pr.mode = "vector";
                }
                else {
                    po.raster = true;
                    pr.mode = "raster_fallback";
                    pr.reasons = po.cap.fallbacks;
                }
            }
            else {
                po.raster = true;
                pr.mode = "raster_forced";
                pr.reasons.push_back("RASTER_FORCED");
            }
            if (po.raster) {
                po.raster_image = p0::render_page_png(ctx, page, dpi);
                pr.raster_w = po.raster_image.width;
                pr.raster_h = po.raster_image.height;
            }
            builder.add_page(std::move(po));
        }
        catch (...) {
            drop_page(ctx, page);
            throw;
        }
        drop_page(ctx, page);
        report.push_back(std::move(pr));
    }

    std::string doc_id = doc_id_from_file(args[2], static_cast<size_t>(pages), selected.front(), selected.back());
    std::vector<uint8_t> ofd = builder.finish(doc_id);
    write_file(std::filesystem::path(args[3]), ofd.data(), ofd.size());

    // 汇总
    size_t vector_pages = 0, fallback_pages = 0, forced_pages = 0;
    std::map<std::string, int> reason_counts;
    for (const auto& pr : report) {
        if (pr.mode == "vector") vector_pages++;
        else if (pr.mode == "raster_fallback") fallback_pages++;
        else forced_pages++;
        for (const auto& r : pr.reasons) reason_counts[r]++;
    }
    std::printf("wrote %s (%zu bytes), pages=%zu vector=%zu raster_fallback=%zu raster_forced=%zu\n",
                to_utf8(args[3]).c_str(), ofd.size(), report.size(), vector_pages, fallback_pages, forced_pages);

    if (!report_path.empty()) {
        std::ostringstream os;
        os << "{\"tool\":\"p0_probe\",\"command\":\"convert\",\"mupdf_version\":\"" << FZ_VERSION
           << "\",\"page_count\":" << pages << ",\"selected_pages\":" << report.size()
           << ",\"summary\":{\"vector\":" << vector_pages << ",\"raster_fallback\":" << fallback_pages
           << ",\"raster_forced\":" << forced_pages << ",\"raster_dpi\":" << dpi << ",\"reason_counts\":{";
        bool first = true;
        for (const auto& kv : reason_counts) {
            if (!first) os << ",";
            first = false;
            os << "\"" << json_escape(kv.first) << "\":" << kv.second;
        }
        os << "}},\"pages\":[";
        for (size_t i = 0; i < report.size(); ++i) {
            const auto& pr = report[i];
            if (i) os << ",";
            os << "{\"page\":" << pr.page_no << ",\"mode\":\"" << pr.mode << "\",\"reasons\":";
            append_reasons_json(os, pr.reasons);
            os << ",\"counts\":";
            append_counts_json(os, pr.counts);
            os << ",\"fonts\":[";
            for (size_t j = 0; j < pr.fonts.size(); ++j) {
                const auto& f = pr.fonts[j];
                if (j) os << ",";
                os << "{\"name\":\"" << json_escape(f.name) << "\",\"bold\":" << (f.bold ? "true" : "false")
                   << ",\"italic\":" << (f.italic ? "true" : "false") << ",\"serif\":" << (f.serif ? "true" : "false")
                   << ",\"type3\":" << (f.type3 ? "true" : "false") << ",\"glyphs\":" << f.glyphs << "}";
            }
            os << "],\"images\":[";
            for (size_t j = 0; j < pr.images.size(); ++j) {
                const auto& im = pr.images[j];
                if (j) os << ",";
                os << "{\"format\":\"" << json_escape(im.format) << "\",\"codec\":\"" << json_escape(im.codec)
                   << "\",\"width\":" << im.width << ",\"height\":" << im.height << ",\"bytes\":" << im.bytes.size()
                   << "}";
            }
            os << "],\"raster\":{\"width\":" << pr.raster_w << ",\"height\":" << pr.raster_h << ",\"dpi\":" << dpi
               << "}}";
        }
        os << "]}\n";
        std::string text = os.str();
        write_file(std::filesystem::path(report_path), text.data(), text.size());
    }
    return 0;
}

struct FontProbeEntry {
    std::string resource;
    std::string base_font;
    std::string subtype;
    bool to_unicode = false;
    std::string stream_kind;
    int stream_bytes = 0;
    std::string head_hex;
    std::string identified;
};

int cmd_fonts(const std::vector<std::wstring>& args)
{
    if (args.size() < 3) throw std::runtime_error("usage: fonts <pdf> [--page N] [--password pwd] [--json out.json]");
    int page_no = 1;
    std::string password;
    std::wstring json_path;
    for (size_t i = 3; i < args.size(); ++i) {
        std::string a = to_utf8(args[i]);
        if (a == "--page" && i + 1 < args.size()) page_no = std::stoi(to_utf8(args[++i]));
        else if (a == "--password" && i + 1 < args.size()) password = to_utf8(args[++i]);
        else if (a == "--json" && i + 1 < args.size()) json_path = args[++i];
    }
    CtxDoc cd;
    bool needs_pwd = false;
    open_doc(cd, args[2], password, needs_pwd);
    fz_context* ctx = cd.ctx;
    int pages = 0;
    fz_try(ctx) { pages = fz_count_pages(ctx, cd.doc); } fz_catch(ctx) {}
    if (page_no < 1 || page_no > pages) throw std::runtime_error("page out of range");
    if (pdf_specifics(ctx, cd.doc) == nullptr) throw std::runtime_error("fonts command supports PDF input only");

    fz_page* page = load_page_checked(ctx, cd.doc, page_no - 1);
    std::vector<FontProbeEntry> entries;
    std::string err;
    fz_try(ctx) {
        pdf_page* ppage = pdf_page_from_fz_page(ctx, page);
        pdf_obj* res = pdf_page_resources(ctx, ppage);
        pdf_obj* fonts = pdf_dict_gets(ctx, res, "Font");
        int n = pdf_is_dict(ctx, fonts) ? pdf_dict_len(ctx, fonts) : 0;
        for (int i = 0; i < n; ++i) {
            FontProbeEntry e;
            pdf_obj* key = pdf_dict_get_key(ctx, fonts, i);
            const char* kname = pdf_to_name(ctx, key);
            e.resource = kname != nullptr ? kname : "";
            pdf_obj* font = pdf_resolve_indirect(ctx, pdf_dict_get_val(ctx, fonts, i));
            if (!pdf_is_dict(ctx, font)) continue;
            const char* base = pdf_to_name(ctx, pdf_dict_gets(ctx, font, "BaseFont"));
            const char* subtype = pdf_to_name(ctx, pdf_dict_gets(ctx, font, "Subtype"));
            e.base_font = base != nullptr ? base : "";
            e.subtype = subtype != nullptr ? subtype : "";
            e.to_unicode = pdf_dict_gets(ctx, font, "ToUnicode") != nullptr;
            pdf_obj* desc = pdf_dict_gets(ctx, font, "FontDescriptor");
            if (desc == nullptr && subtype != nullptr && std::strcmp(subtype, "Type0") == 0) {
                pdf_obj* df = pdf_dict_gets(ctx, font, "DescendantFonts");
                if (pdf_is_array(ctx, df) && pdf_array_len(ctx, df) > 0) {
                    pdf_obj* d0 = pdf_resolve_indirect(ctx, pdf_array_get(ctx, df, 0));
                    desc = pdf_dict_gets(ctx, d0, "FontDescriptor");
                }
            }
            if (desc != nullptr) {
                desc = pdf_resolve_indirect(ctx, desc);
                const char* kinds[3] = {"FontFile", "FontFile2", "FontFile3"};
                for (const char* kind : kinds) {
                    pdf_obj* stream = pdf_dict_gets(ctx, desc, kind);
                    if (stream == nullptr || !pdf_is_stream(ctx, stream)) continue;
                    fz_buffer* buf = nullptr;
                    fz_try(ctx) {
                        buf = pdf_load_stream(ctx, stream);
                    }
                    fz_catch(ctx) {
                        buf = nullptr;
                    }
                    if (buf != nullptr) {
                        unsigned char* data = nullptr;
                        size_t len = fz_buffer_storage(ctx, buf, &data);
                        e.stream_kind = kind;
                        e.stream_bytes = static_cast<int>(len);
                        char hexbuf[64] = {0};
                        for (size_t k = 0; k < len && k < 8; ++k) {
                            std::snprintf(hexbuf + k * 3, 4, "%02X ", data[k]);
                        }
                        e.head_hex = hexbuf;
                        if (len >= 4) {
                            if (data[0] == 0x00 && data[1] == 0x01 && data[2] == 0x00 && data[3] == 0x00) e.identified = "TrueType";
                            else if (data[0] == 'O' && data[1] == 'T' && data[2] == 'T' && data[3] == 'O') e.identified = "OpenType-CFF";
                            else if (data[0] == 't' && data[1] == 'r' && data[2] == 'u' && data[3] == 'e') e.identified = "TrueType(mac)";
                            else if (data[0] == 1 && data[1] == 0 && data[2] == 4) e.identified = "CFF(raw)";
                            else e.identified = "unknown";
                        }
                        fz_drop_buffer(ctx, buf);
                    }
                    if (!e.stream_kind.empty()) break;
                }
            }
            entries.push_back(std::move(e));
        }
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
    }
    drop_page(ctx, page);
    if (!err.empty()) throw std::runtime_error("fonts probe failed: " + err);

    std::printf("page %d/%d fonts=%zu\n", page_no, pages, entries.size());
    for (const auto& e : entries) {
        std::printf("  /%s BaseFont=\"%s\" Subtype=%s ToUnicode=%d embedded=%s %s bytes=%d head=[%s]\n",
                    e.resource.c_str(), e.base_font.c_str(), e.subtype.c_str(), e.to_unicode ? 1 : 0,
                    e.stream_kind.empty() ? "no" : e.stream_kind.c_str(), e.identified.c_str(), e.stream_bytes,
                    e.head_hex.c_str());
    }
    if (!json_path.empty()) {
        std::ostringstream os;
        os << "{\"tool\":\"p0_probe\",\"command\":\"fonts\",\"page\":" << page_no << ",\"fonts\":[";
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            if (i) os << ",";
            os << "{\"resource\":\"" << json_escape(e.resource) << "\",\"base_font\":\"" << json_escape(e.base_font)
               << "\",\"subtype\":\"" << json_escape(e.subtype) << "\",\"to_unicode\":" << (e.to_unicode ? "true" : "false")
               << ",\"stream_kind\":\"" << json_escape(e.stream_kind) << "\",\"stream_bytes\":" << e.stream_bytes
               << ",\"identified\":\"" << json_escape(e.identified) << "\",\"head\":\"" << json_escape(e.head_hex) << "\"}";
        }
        os << "]}\n";
        std::string text = os.str();
        write_file(std::filesystem::path(json_path), text.data(), text.size());
    }
    return 0;
}

void print_usage()
{
    std::printf("p0_probe - P0 feasibility prototype (MuPDF %s)\n", FZ_VERSION);
    std::printf("commands:\n");
    std::printf("  info    <pdf> [--password pwd]\n");
    std::printf("  probe   <pdf> [--page N] [--password pwd] [--json out.json]\n");
    std::printf("  fonts   <pdf> [--page N] [--password pwd] [--json out.json]\n");
    std::printf("  convert <pdf> <out.ofd> [--pages a-b] [--dpi N] [--raster] [--password pwd] [--report out.json]\n");
    std::printf("  render  <pdf> <page> <out.png> [--dpi N] [--password pwd]\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    try {
        std::vector<std::wstring> args;
        for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
        if (args.size() < 2) {
            print_usage();
            return 2;
        }
        std::string cmd = to_utf8(args[1]);
        if (cmd == "info") return cmd_info(args);
        if (cmd == "probe") return cmd_probe(args);
        if (cmd == "fonts") return cmd_fonts(args);
        if (cmd == "convert") return cmd_convert(args);
        if (cmd == "render") return cmd_render(args);
        print_usage();
        return 2;
    }
    catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
