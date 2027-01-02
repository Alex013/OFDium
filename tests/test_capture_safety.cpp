// 捕获层安全回归：覆盖路径/文字/图像/蒙版/渐变/字体/链接/裁剪的正常捕获与重复捕获，
// 验证资源守卫与文档级字体缓存复用不会破坏既有可视化 IR 行为。
// 故障注入由独立 ofdium_test_faults 目标覆盖；本文件仅无条件包含 p0_fault.h 并确认生产路径无副作用。
#include "capture_clip.h"
#include "capture_safe.h"
#include "engine.h"
#include "model.h"
#include "p0_fault.h"

#include <zlib.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;

void check_impl(bool ok, const char* expr, const char* file, int line)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] %s:%d: %s\n", file, line, expr);
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

const fs::path& data_dir()
{
    static const fs::path dir = fs::path(std::string(OFDIUM_TEST_DATA_DIR));
    return dir;
}

bool has_fallback(const ofdium::model::PageIR& page, const char* reason)
{
    for (const std::string& r : page.fallback_reasons) {
        if (r == reason) return true;
    }
    return false;
}

bool has_warning(const ofdium::model::PageIR& page, const char* code)
{
    for (const ofdium::model::PageWarning& w : page.warnings) {
        if (w.code == code) return true;
    }
    return false;
}

bool starts_with(const std::vector<uint8_t>& bytes, const uint8_t* prefix, size_t len)
{
    return bytes.size() >= len && std::memcmp(bytes.data(), prefix, len) == 0;
}

bool is_png(const ofdium::model::ImageOp& img)
{
    static const uint8_t kPng[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    return starts_with(img.bytes, kPng, sizeof(kPng));
}

bool is_jpeg(const ofdium::model::ImageOp& img)
{
    static const uint8_t kJpeg[2] = {0xFF, 0xD8};
    return starts_with(img.bytes, kJpeg, sizeof(kJpeg));
}

struct CaptureResult {
    bool opened = false;
    bool ok = false;
    std::string error;
    ofdium::model::PageIR page;
};

// 单次打开并捕获首页；同一文档内再捕获一次以验证文档级缓存复用路径。
CaptureResult capture_path(const fs::path& file_path,
                           ofdium::ofdium_font_policy policy = ofdium::OFDIUM_FONT_POLICY_AUTO, int repeat = 1)
{
    CaptureResult result;
    const std::wstring path = file_path.wstring();
    ofdium::engine::EngineError open_err;
    auto doc = ofdium::engine::Document::open(path, std::string(), false, open_err);
    if (!doc) {
        result.error = "open failed: " + open_err.message;
        return result;
    }
    result.opened = true;
    ofdium::engine::EngineError cap_err;
    const int attempts = repeat < 1 ? 1 : repeat;
    for (int i = 0; i < attempts; ++i) {
        ofdium::model::PageIR page;
        if (!doc->capture_page(0, page, cap_err, policy, 0)) {
            result.error = cap_err.message;
            return result;
        }
        if (i == 0) result.page = std::move(page);
    }
    result.ok = true;
    return result;
}

CaptureResult capture_fixture(const char* fixture, ofdium::ofdium_font_policy policy = ofdium::OFDIUM_FONT_POLICY_AUTO,
                              int repeat = 1)
{
    return capture_path(data_dir() / fixture, policy, repeat);
}

void test_basic_and_repeat()
{
    ofdium::testing::fault_point("capture.device");  // 生产构建为 no-op
    const CaptureResult a = capture_fixture("simple.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 3);
    CHECK(a.ok);
    if (!a.ok) return;
    CHECK(!a.page.paths.empty() || a.page.counts.fills > 0 || a.page.counts.strokes > 0);
    CHECK(a.page.width_mm > 0.0 && a.page.height_mm > 0.0);

    const CaptureResult b = capture_fixture("simple.pdf");
    CHECK(b.ok);
    if (!b.ok) return;
    CHECK(b.page.paths.size() == a.page.paths.size());
    CHECK(b.page.counts.fills == a.page.counts.fills);
    CHECK(b.page.counts.strokes == a.page.counts.strokes);
    CHECK(b.page.texts.size() == a.page.texts.size());
}

void test_images_and_masks()
{
    {
        const CaptureResult r = capture_fixture("image_smask.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.images.empty());
            for (const auto& img : r.page.images) {
                CHECK(!img.bytes.empty());
                CHECK(img.bytes.size() > 16);
                CHECK(is_png(img));
                CHECK(img.width > 0 && img.height > 0);
            }
        }
    }
    {
        const CaptureResult r = capture_fixture("image_stencil.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.counts.image_masks >= 1);
            CHECK(!r.page.images.empty());
            for (const auto& img : r.page.images) {
                CHECK(is_png(img));
                CHECK(img.width > 0 && img.height > 0);
            }
        }
    }
    {
        const CaptureResult r = capture_fixture("group_softmask.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.counts.masks >= 1);
            CHECK(has_fallback(r.page, ofdium::model::reason::kSoftMask));
        }
    }
    {
        const CaptureResult r = capture_fixture("scan_jpeg.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.images.size() == 1);
            if (r.page.images.size() == 1) {
                const auto& img = r.page.images.front();
                CHECK(img.format == "jpg");
                CHECK(img.codec == "jpeg-passthrough");
                CHECK(is_jpeg(img));
            }
            CHECK(r.page.scan_page);
        }
    }
    {
        const CaptureResult r = capture_fixture("scan_flate.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.images.size() == 1);
            if (r.page.images.size() == 1) {
                const auto& img = r.page.images.front();
                CHECK(img.format == "png");
                CHECK(is_png(img));
                CHECK(img.width > 0 && img.height > 0);
            }
            CHECK(r.page.scan_page);
        }
    }
    {
        const CaptureResult r = capture_fixture("cmyk_image.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.images.empty());
            for (const auto& img : r.page.images) {
                CHECK(is_png(img));
                CHECK(img.bytes.size() > 16);
            }
        }
    }
    {
        const CaptureResult r = capture_fixture("cmyk_jpeg.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.images.empty());
            for (const auto& img : r.page.images) {
                CHECK(is_png(img));
            }
        }
    }
    {
        const CaptureResult r = capture_fixture("indexed_image.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.images.empty());
            for (const auto& img : r.page.images) {
                CHECK(is_png(img));
            }
        }
    }
}

void test_fonts()
{
    {
        const CaptureResult r = capture_fixture("embedded_font.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.texts.empty());
            bool has_embedded_text = false;
            for (const auto& text : r.page.texts) {
                if (text.embedded != nullptr) {
                    CHECK(!text.embedded->bytes.empty());
                    has_embedded_text = true;
                }
            }
            CHECK(has_embedded_text);
        }
    }
    {
        const CaptureResult r = capture_fixture("cff_opentype.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.texts.empty());
        }
    }
    {
        const CaptureResult r = capture_fixture("cff_raw.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_warning(r.page, ofdium::model::reason::kFontProgramUnusable));
        }
    }
    {
        const CaptureResult r = capture_fixture("cjk_substitute.pdf", ofdium::OFDIUM_FONT_POLICY_PREFER_TEXT, 3);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.texts.empty());
            bool substituted = false;
            for (const auto& text : r.page.texts) {
                if (text.substituted) {
                    substituted = true;
                    CHECK(text.embedded != nullptr);
                    CHECK(!text.embedded->bytes.empty());
                }
            }
            CHECK(substituted);
        }
    }
    {
        const CaptureResult r = capture_fixture("type3.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.counts.type3_texts >= 1 || !r.page.texts.empty());
        }
    }
    {
        const CaptureResult r = capture_fixture("unmapped_unicode.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_warning(r.page, ofdium::model::reason::kUnmappedUnicode) ||
                  has_fallback(r.page, ofdium::model::reason::kUnmappedUnicode));
        }
    }
}

void test_shadings_and_clips()
{
    {
        const CaptureResult r = capture_fixture("shading.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.shadings.empty());
            for (const auto& sh : r.page.shadings) {
                CHECK(sh.gradient.stops.size() == 17);
            }
        }
    }
    {
        const CaptureResult r = capture_fixture("radial_shading.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.shadings.empty());
            for (const auto& sh : r.page.shadings) {
                CHECK(sh.gradient.radial);
                CHECK(sh.gradient.end_radius >= sh.gradient.start_radius);
                CHECK(sh.gradient.stops.size() == 17);
            }
        }
    }
    {
        const CaptureResult r = capture_fixture("radial_shading_eccentric.pdf");
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.shadings.empty());
        }
    }
    const char* clip_fixtures[] = {
        "clip_complex.pdf", "clip_degenerate.pdf", "text_clip.pdf", "stroke_clip.pdf",
        "stroke_shading_clip.pdf", "pattern_fill.pdf",
    };
    for (const char* fixture : clip_fixtures) {
        const CaptureResult r = capture_fixture(fixture);
        CHECK(r.ok);
        if (!r.ok) {
            std::fprintf(stderr, "  fixture %s: %s\n", fixture, r.error.c_str());
        }
    }
}

void test_links_and_structure()
{
    const CaptureResult r = capture_fixture("structure.pdf", ofdium::OFDIUM_FONT_POLICY_AUTO, 2);
    CHECK(r.ok);
    if (!r.ok) return;
    CHECK(!r.page.links.empty());
    bool has_uri = false;
    for (const auto& link : r.page.links) {
        if (link.has_uri) {
            CHECK(!link.uri.empty());
            has_uri = true;
        }
        CHECK(link.has_uri || link.has_goto);
        CHECK(link.rect[2] > link.rect[0] && link.rect[3] > link.rect[1]);
    }
    CHECK(has_uri);
}

void test_rotated_and_remaining_fixtures()
{
    const char* fixtures[] = {
        "rotated_crop.pdf", "rotated_text.pdf", "rotated_image.pdf", "vertical_text.pdf",
        "cmyk.pdf",
    };
    for (const char* fixture : fixtures) {
        const CaptureResult r = capture_fixture(fixture);
        CHECK(r.ok);
        if (!r.ok) {
            std::fprintf(stderr, "  fixture %s: %s\n", fixture, r.error.c_str());
        }
    }
}

// S03：直接调用生产蒙版坐标换算与缓冲校验函数，不分配任何大型位图。
void test_mask_coordinate_mapping_and_bounds()
{
    using ofdium::engine::detail::map_mask_coord;
    using ofdium::engine::detail::mask_buffer_valid;
    using ofdium::engine::detail::mask_sample_at;

    int v = -123;
    // 普通尺寸：首像素、尾像素、中间像素。
    CHECK(map_mask_coord(0, 100, 10, v) && v == 0);
    CHECK(map_mask_coord(99, 100, 10, v) && v == 9);
    CHECK(map_mask_coord(50, 100, 10, v) && v == 5);
    CHECK(map_mask_coord(999, 1000, 3, v) && v == 2);

    // 极宽目标维度：x*mask_w 远超 32 位，必须用 64 位乘法且不溢出。
    CHECK(map_mask_coord(INT_MAX - 1, INT_MAX, 4096, v));
    CHECK(v == static_cast<int>((static_cast<int64_t>(INT_MAX - 1) * 4096) / INT_MAX));
    CHECK(map_mask_coord(INT_MAX - 1, INT_MAX, INT_MAX, v) && v == INT_MAX - 1);
    CHECK(map_mask_coord(1, INT_MAX, INT_MAX, v) && v == 1);
    // 1 像素蒙版映射结果恒为 0（首尾都夹取到唯一采样）。
    CHECK(map_mask_coord(0, INT_MAX, 1, v) && v == 0);
    CHECK(map_mask_coord(INT_MAX - 1, INT_MAX, 1, v) && v == 0);
    // 目标仅 1 像素时，任何合法索引（0）映射到蒙版起点。
    CHECK(map_mask_coord(0, 1, 4096, v) && v == 0);

    // 超边界与无效维度必须显式失败且不写入输出。
    int sentinel = 777;
    CHECK(!map_mask_coord(-1, 100, 10, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(100, 100, 10, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(101, 100, 10, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(0, 0, 10, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(0, -5, 10, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(0, 10, 0, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(0, 10, -1, sentinel) && sentinel == 777);
    CHECK(!map_mask_coord(INT_MAX, INT_MAX, 1, sentinel) && sentinel == 777);

    // 缓冲尺寸校验：正常 / 过小 / 零或负维度 / 极宽维度乘积溢出保护。
    CHECK(mask_buffer_valid(1, 1, 1));
    CHECK(mask_buffer_valid(2, 2, 4));
    CHECK(mask_buffer_valid(4096, 4096, 4096u * 4096u));
    CHECK(!mask_buffer_valid(2, 2, 3));
    CHECK(!mask_buffer_valid(1, 1, 0));
    CHECK(!mask_buffer_valid(0, 4, 16));
    CHECK(!mask_buffer_valid(4, -1, 16));
    CHECK(!mask_buffer_valid(100000, 100000, 16));
    CHECK(!mask_buffer_valid(65536, 65536, 16));  // 2^32 采样需求不得按 32 位回绕

    // 2x2 小缓冲覆盖采样首尾像素与越界。
    const std::vector<uint8_t> alpha = {10, 20, 30, 40};
    uint8_t sample = 0;
    CHECK(mask_sample_at(0, 0, 20, 20, 2, 2, alpha, sample) && sample == 10);
    CHECK(mask_sample_at(19, 0, 20, 20, 2, 2, alpha, sample) && sample == 20);
    CHECK(mask_sample_at(0, 19, 20, 20, 2, 2, alpha, sample) && sample == 30);
    CHECK(mask_sample_at(19, 19, 20, 20, 2, 2, alpha, sample) && sample == 40);
    CHECK(mask_sample_at(10, 10, 20, 20, 2, 2, alpha, sample) && sample == 40);

    sample = 55;
    CHECK(!mask_sample_at(-1, 0, 20, 20, 2, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(0, -1, 20, 20, 2, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(20, 0, 20, 20, 2, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(0, 20, 20, 20, 2, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(0, 0, 0, 20, 2, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(0, 0, 20, 0, 2, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(0, 0, 20, 20, 0, 2, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(0, 0, 20, 20, 2, -1, alpha, sample) && sample == 55);

    // 缓冲与维度不匹配：不得越界读取，也不得分配大缓冲。
    const std::vector<uint8_t> short_buf = {1, 2, 3};
    CHECK(!mask_sample_at(0, 0, 20, 20, 2, 2, short_buf, sample) && sample == 55);
    const std::vector<uint8_t> empty_buf;
    CHECK(!mask_sample_at(0, 0, 20, 20, 1, 1, empty_buf, sample) && sample == 55);
    CHECK(!mask_sample_at(0, 0, 20, 20, 100000, 100000, alpha, sample) && sample == 55);
    CHECK(!mask_sample_at(INT_MAX - 1, 0, INT_MAX, 1, 100000, 100000, alpha, sample) && sample == 55);

    // 极宽目标与 2 像素行蒙版只读取已有缓冲：首尾映射正确且越界拒绝。
    const std::vector<uint8_t> row = {111, 222};
    CHECK(mask_sample_at(0, 0, INT_MAX, 1, 2, 1, row, sample) && sample == 111);
    CHECK(mask_sample_at(INT_MAX - 1, 0, INT_MAX, 1, 2, 1, row, sample) && sample == 222);
    CHECK(!mask_sample_at(INT_MAX, 0, INT_MAX, 1, 2, 1, row, sample));
}

// ---------- V-03/V-04/V-05/R-03 生成型回归与纯几何测试 ----------

fs::path generated_dir()
{
    static const fs::path dir = fs::current_path() / "capture_safety_generated";
    return dir;
}

struct PdfBuilder {
    std::vector<std::string> objs;

    int add(std::string body)
    {
        objs.push_back(std::move(body));
        return static_cast<int>(objs.size());
    }

    std::string build() const
    {
        std::string out = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
        std::vector<size_t> offsets;
        offsets.reserve(objs.size());
        for (size_t i = 0; i < objs.size(); ++i) {
            offsets.push_back(out.size());
            out += std::to_string(i + 1);
            out += " 0 obj\n";
            out += objs[i];
            out += "\nendobj\n";
        }
        const size_t xref = out.size();
        out += "xref\n0 ";
        out += std::to_string(objs.size() + 1);
        out += "\n0000000000 65535 f \n";
        for (size_t off : offsets) {
            std::string s = std::to_string(off);
            if (s.size() < 10) s.insert(0, 10 - s.size(), '0');
            out += s + " 00000 n \n";
        }
        out += "trailer\n<< /Size ";
        out += std::to_string(objs.size() + 1);
        out += " /Root 1 0 R >>\nstartxref\n";
        out += std::to_string(xref);
        out += "\n%%EOF\n";
        return out;
    }
};

std::string pdf_stream(const std::string& dict, const std::string& data)
{
    std::string s = "<< /Length " + std::to_string(data.size());
    if (!dict.empty()) s += " " + dict;
    s += " >>\nstream\n";
    s += data;
    s += "\nendstream";
    return s;
}

std::string zlib_compress_string(const std::string& data)
{
    uLongf bound = ::compressBound(static_cast<uLong>(data.size()));
    std::string out(static_cast<size_t>(bound), '\0');
    const int rc = ::compress2(reinterpret_cast<Bytef*>(out.data()), &bound,
                               reinterpret_cast<const Bytef*>(data.data()), static_cast<uLong>(data.size()),
                               Z_DEFAULT_COMPRESSION);
    if (rc != Z_OK) return {};
    out.resize(static_cast<size_t>(bound));
    return out;
}

bool png_gray1_raw(const std::vector<uint8_t>& png, int& width, int& height, std::vector<uint8_t>& raw)
{
    static const uint8_t sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (png.size() < 8 || std::memcmp(png.data(), sig, 8) != 0) return false;
    auto be32 = [](const uint8_t* p) -> uint32_t {
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    };
    size_t pos = 8;
    std::vector<uint8_t> idat;
    bool ihdr_ok = false;
    bool iend_ok = false;
    while (pos + 12 <= png.size()) {
        const uint32_t len = be32(png.data() + pos);
        if (len > png.size() - pos - 12) return false;
        const uint8_t* type = png.data() + pos + 4;
        const uint8_t* data = png.data() + pos + 8;
        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len != 13) return false;
            width = static_cast<int>(be32(data));
            height = static_cast<int>(be32(data + 4));
            ihdr_ok = (data[8] == 1 && data[9] == 0 && data[10] == 0 && data[11] == 0 && data[12] == 0);
            if (!ihdr_ok) return false;
        }
        else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), data, data + len);
        }
        else if (std::memcmp(type, "IEND", 4) == 0) {
            iend_ok = len == 0;
        }
        pos += 12 + len;
    }
    if (!ihdr_ok || !iend_ok || pos != png.size() || idat.empty() || width <= 0 || height <= 0) return false;
    const size_t stride = (static_cast<size_t>(width) + 7u) / 8u;
    const size_t expect = (stride + 1u) * static_cast<size_t>(height);
    raw.assign(expect, 0);
    uLongf dest_len = static_cast<uLongf>(raw.size());
    if (::uncompress(raw.data(), &dest_len, idat.data(), static_cast<uLong>(idat.size())) != Z_OK) return false;
    return static_cast<size_t>(dest_len) == expect;
}

bool png_palette1_raw(const std::vector<uint8_t>& png, int& width, int& height, std::vector<uint8_t>& palette,
                      std::vector<uint8_t>& raw)
{
    static const uint8_t sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (png.size() < 8 || std::memcmp(png.data(), sig, 8) != 0) return false;
    auto be32 = [](const uint8_t* p) -> uint32_t {
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    };
    size_t pos = 8;
    std::vector<uint8_t> idat;
    bool ihdr_ok = false;
    bool plte_ok = false;
    bool iend_ok = false;
    palette.clear();
    while (pos + 12 <= png.size()) {
        const uint32_t len = be32(png.data() + pos);
        if (len > png.size() - pos - 12) return false;
        const uint8_t* type = png.data() + pos + 4;
        const uint8_t* data = png.data() + pos + 8;
        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len != 13) return false;
            width = static_cast<int>(be32(data));
            height = static_cast<int>(be32(data + 4));
            ihdr_ok = (data[8] == 1 && data[9] == 3 && data[10] == 0 && data[11] == 0 && data[12] == 0);
            if (!ihdr_ok) return false;
        }
        else if (std::memcmp(type, "PLTE", 4) == 0) {
            palette.assign(data, data + len);
            plte_ok = (len == 6);
        }
        else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), data, data + len);
        }
        else if (std::memcmp(type, "IEND", 4) == 0) {
            iend_ok = len == 0;
        }
        pos += 12 + len;
    }
    if (!ihdr_ok || !plte_ok || !iend_ok || pos != png.size() || idat.empty() || width <= 0 || height <= 0) {
        return false;
    }
    const size_t stride = (static_cast<size_t>(width) + 7u) / 8u;
    const size_t expect = (stride + 1u) * static_cast<size_t>(height);
    raw.assign(expect, 0);
    uLongf dest_len = static_cast<uLongf>(raw.size());
    if (::uncompress(raw.data(), &dest_len, idat.data(), static_cast<uLong>(idat.size())) != Z_OK) return false;
    return static_cast<size_t>(dest_len) == expect;
}

PdfBuilder make_page_pdf(const std::string& resources, const std::string& content,
                         const std::vector<std::string>& extras = {})
{
    PdfBuilder doc;
    doc.add("<< /Type /Catalog /Pages 2 0 R >>");
    doc.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    doc.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Resources << " + resources +
            " >> /Contents 4 0 R >>");
    doc.add(pdf_stream("", content));
    for (const std::string& extra : extras) doc.add(extra);
    return doc;
}

CaptureResult capture_pdf(const std::string& name, const std::string& bytes,
                          ofdium::ofdium_font_policy policy = ofdium::OFDIUM_FONT_POLICY_AUTO, int repeat = 1)
{
    std::error_code ec;
    fs::create_directories(generated_dir(), ec);
    const fs::path path = generated_dir() / name;
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    return capture_path(path, policy, repeat);
}

bool has_font_strategy(const ofdium::model::PageIR& page, const char* strategy)
{
    for (const auto& u : page.font_usages) {
        if (u.strategy == strategy) return true;
    }
    return false;
}

ofdium::model::PathCmd make_cmd(char op, std::initializer_list<double> vals)
{
    ofdium::model::PathCmd cmd;
    cmd.op = op;
    int i = 0;
    for (double v : vals) {
        if (i < 6) cmd.p[i++] = v;
    }
    cmd.n = i;
    return cmd;
}

std::vector<ofdium::model::PathCmd> rect_cmds(double x0, double y0, double x1, double y1)
{
    return {make_cmd('M', {x0, y0}), make_cmd('L', {x1, y0}), make_cmd('L', {x1, y1}),
            make_cmd('L', {x0, y1}), make_cmd('C', {})};
}

void test_clip_normalization_geometry()
{
    using namespace ofdium::engine::detail;
    // 正例 1：嵌套偶奇矩形（外正内负）。
    {
        std::vector<ofdium::model::PathCmd> cmds = rect_cmds(0, 0, 100, 100);
        const auto inner = rect_cmds(25, 25, 75, 75);
        cmds.insert(cmds.end(), inner.begin(), inner.end());
        CHECK(normalize_even_odd_clip(cmds));
        std::vector<ClipContour> contours;
        CHECK(parse_clip_contours(cmds, contours));
        CHECK(contours.size() == 2);
        if (contours.size() == 2) {
            CHECK(contours[0].area2 > 0.0);
            CHECK(contours[1].area2 < 0.0);
        }
    }
    // 正例 2：三层嵌套交替方向。
    {
        std::vector<ofdium::model::PathCmd> cmds = rect_cmds(0, 0, 100, 100);
        for (const auto& r : {rect_cmds(10, 10, 90, 90), rect_cmds(20, 20, 80, 80)}) {
            cmds.insert(cmds.end(), r.begin(), r.end());
        }
        CHECK(normalize_even_odd_clip(cmds));
        std::vector<ClipContour> contours;
        CHECK(parse_clip_contours(cmds, contours));
        CHECK(contours.size() == 3);
        if (contours.size() == 3) {
            CHECK(contours[0].area2 > 0.0);
            CHECK(contours[1].area2 < 0.0);
            CHECK(contours[2].area2 > 0.0);
        }
    }
    // 正例 3：分离的两个矩形（均保留正向）。
    {
        std::vector<ofdium::model::PathCmd> cmds = rect_cmds(0, 0, 30, 30);
        const auto second = rect_cmds(60, 60, 90, 90);
        cmds.insert(cmds.end(), second.begin(), second.end());
        CHECK(normalize_even_odd_clip(cmds));
        std::vector<ClipContour> contours;
        CHECK(parse_clip_contours(cmds, contours));
        CHECK(contours.size() == 2);
        if (contours.size() == 2) {
            CHECK(contours[0].area2 > 0.0 && contours[1].area2 > 0.0);
        }
    }
    // 正例 4：贝塞尔圆弧（外）与矩形（内）嵌套。
    {
        std::vector<ofdium::model::PathCmd> cmds = {
            make_cmd('M', {100, 0}),
            make_cmd('B', {155.2, 0, 200, 44.8, 200, 100}),
            make_cmd('B', {200, 155.2, 155.2, 200, 100, 200}),
            make_cmd('B', {44.8, 200, 0, 155.2, 0, 100}),
            make_cmd('B', {0, 44.8, 44.8, 0, 100, 0}),
            make_cmd('C', {})};
        const auto inner = rect_cmds(60, 60, 140, 140);
        cmds.insert(cmds.end(), inner.begin(), inner.end());
        CHECK(normalize_even_odd_clip(cmds));
        std::vector<ClipContour> contours;
        CHECK(parse_clip_contours(cmds, contours));
        CHECK(contours.size() == 2);
        if (contours.size() == 2) CHECK(contours[0].area2 * contours[1].area2 < 0.0);
    }
    // 反例 1：两个相交矩形（包含关系不恒定，必须显式失败）。
    {
        std::vector<ofdium::model::PathCmd> cmds = rect_cmds(0, 0, 60, 60);
        const auto b = rect_cmds(40, 0, 100, 60);
        cmds.insert(cmds.end(), b.begin(), b.end());
        CHECK(!normalize_even_odd_clip(cmds));
    }
    // 反例 2：自交蝴蝶结（总面积为 0 但确实有填充面积，不能当退化丢弃）。
    {
        std::vector<ofdium::model::PathCmd> cmds = {
            make_cmd('M', {0, 0}), make_cmd('L', {100, 100}), make_cmd('L', {100, 0}),
            make_cmd('L', {0, 100}), make_cmd('C', {})};
        CHECK(!normalize_even_odd_clip(cmds));
    }
    // 反例 3：五角星自交。
    {
        std::vector<ofdium::model::PathCmd> cmds = {
            make_cmd('M', {100, 10}), make_cmd('L', {40, 190}), make_cmd('L', {180, 70}),
            make_cmd('L', {20, 70}), make_cmd('L', {160, 190}), make_cmd('C', {})};
        CHECK(!normalize_even_odd_clip(cmds));
    }
    // 反例 4：退化共线裁剪。
    {
        std::vector<ofdium::model::PathCmd> cmds = {
            make_cmd('M', {0, 0}), make_cmd('L', {10, 0}), make_cmd('L', {20, 0}), make_cmd('C', {})};
        CHECK(!normalize_even_odd_clip(cmds));
    }
    // 反例 5：共享顶点/接触轮廓。
    {
        std::vector<ofdium::model::PathCmd> cmds = rect_cmds(0, 0, 50, 50);
        const auto b = rect_cmds(50, 0, 100, 50);
        cmds.insert(cmds.end(), b.begin(), b.end());
        CHECK(!normalize_even_odd_clip(cmds));
    }
    // 空路径显式失败。
    {
        const std::vector<ofdium::model::PathCmd> empty;
        std::vector<ofdium::model::PathCmd> copy = empty;
        CHECK(!normalize_even_odd_clip(copy));
    }
    // 反例：轮廓数超过上限，必须在计算前显式失败（不展开 P2 区域布尔）。
    {
        std::vector<ofdium::model::PathCmd> many;
        for (int i = 0; i < 300; ++i) {
            const auto r = rect_cmds(static_cast<double>(i * 2), 0.0, static_cast<double>(i * 2 + 1), 1.0);
            many.insert(many.end(), r.begin(), r.end());
        }
        CHECK(!normalize_even_odd_clip(many));
    }
    // 反例：总点数超过上限（轮廓数未超），同样显式失败。
    {
        std::vector<ofdium::model::PathCmd> many_points;
        for (int i = 0; i < 200; ++i) {
            const double cx = static_cast<double>(i * 4);
            many_points.push_back(make_cmd('M', {cx + 1.0, 0.0}));
            for (int k = 1; k < 25; ++k) {
                const double angle = 6.283185307179586 * static_cast<double>(k) / 25.0;
                many_points.push_back(make_cmd('L', {cx + std::cos(angle), std::sin(angle)}));
            }
            many_points.push_back(make_cmd('C', {}));
        }
        CHECK(!normalize_even_odd_clip(many_points));
    }
}

void test_affine_and_mask_mapping()
{
    using namespace ofdium::engine::detail;
    // 仿射逆变换往返。
    const double m[6] = {2.0, 0.5, -0.3, 3.0, 10.0, 20.0};
    double inv[6] = {};
    CHECK(affine_invert(m, inv));
    double x = 0.0;
    double y = 0.0;
    affine_apply(m, 1.5, -0.5, x, y);
    double u = 0.0;
    double v = 0.0;
    affine_apply(inv, x, y, u, v);
    CHECK(std::fabs(u - 1.5) < 1e-9 && std::fabs(v + 0.5) < 1e-9);
    const double singular[6] = {1.0, 0.0, 2.0, 0.0, 0.0, 0.0};
    CHECK(!affine_invert(singular, inv));

    // 相似变换判定：旋转/均匀缩放/反射为真，非等比与斜切为假。
    const double c = std::cos(0.5235987756);
    const double s = std::sin(0.5235987756);
    CHECK(affine_is_similarity(c, s, -s, c));
    CHECK(affine_is_similarity(2.0 * c, 2.0 * s, -2.0 * s, 2.0 * c));
    CHECK(affine_is_similarity(1.0, 0.0, 0.0, -1.0));
    CHECK(affine_is_similarity(-1.0, 0.0, 0.0, 1.0));
    CHECK(!affine_is_similarity(2.0, 0.0, 0.0, 1.0));
    CHECK(!affine_is_similarity(1.0, 0.0, 0.5, 1.0));
    CHECK(!affine_is_similarity(0.0, 0.0, 0.0, 0.0));

    // 相同网格恒等映射：像素中心精确对应。
    const std::vector<uint8_t> alpha4 = {0, 10, 20, 30, 40, 50, 60, 70,
                                         80, 90, 100, 110, 120, 130, 140, 150};
    const double ident[6] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    uint8_t sample = 0;
    for (int py = 0; py < 4; ++py) {
        for (int px = 0; px < 4; ++px) {
            const double page_x = (static_cast<double>(px) + 0.5) / 4.0;
            const double page_y = (static_cast<double>(py) + 0.5) / 4.0;
            CHECK(mask_sample_transformed(page_x, page_y, ident, nullptr, 4, 4, alpha4, sample));
            CHECK(sample == alpha4[static_cast<size_t>(py) * 4 + static_cast<size_t>(px)]);
        }
    }
    // 蒙版范围外透明（不是钳制到边缘）。
    CHECK(mask_sample_transformed(-0.001, 0.5, ident, nullptr, 4, 4, alpha4, sample));
    CHECK(sample == 0);
    CHECK(mask_sample_transformed(1.01, 0.5, ident, nullptr, 4, 4, alpha4, sample));
    CHECK(sample == 0);
    // 双线性插值：2x2 中心为四像素均值 138.75 -> 139。
    const std::vector<uint8_t> alpha2 = {0, 100, 200, 255};
    CHECK(mask_sample_transformed(0.5, 0.5, ident, nullptr, 2, 2, alpha2, sample));
    CHECK(sample == 139);
    // 旋转/翻转蒙版矩阵：同一页面坐标点逆映射回蒙版像素中心。
    const double rot[6] = {0.0, 1.0, -1.0, 0.0, 100.0, 0.0};
    for (int py = 0; py < 4; ++py) {
        for (int px = 0; px < 4; ++px) {
            const double uu = (static_cast<double>(px) + 0.5) / 4.0;
            const double vv = (static_cast<double>(py) + 0.5) / 4.0;
            double page_x = 0.0;
            double page_y = 0.0;
            affine_apply(rot, uu, vv, page_x, page_y);
            CHECK(mask_sample_transformed(page_x, page_y, rot, nullptr, 4, 4, alpha4, sample));
            CHECK(sample == alpha4[static_cast<size_t>(py) * 4 + static_cast<size_t>(px)]);
        }
    }
    // 偏移/缩放蒙版 + 局部 scissor：覆盖区外返回 0。
    const double offset[6] = {10.0, 0.0, 0.0, 10.0, 5.0, 5.0};
    CHECK(mask_sample_transformed(7.5, 7.5, offset, nullptr, 2, 2, alpha2, sample));
    CHECK(sample == 0);
    CHECK(mask_sample_transformed(12.5, 12.5, offset, nullptr, 2, 2, alpha2, sample));
    CHECK(sample == 255);
    CHECK(mask_sample_transformed(4.0, 4.0, offset, nullptr, 2, 2, alpha2, sample));
    CHECK(sample == 0);
    const double scissor[4] = {5.0, 5.0, 10.0, 15.0};
    CHECK(mask_sample_transformed(7.5, 12.5, offset, scissor, 2, 2, alpha2, sample));
    CHECK(sample == 200);
    CHECK(mask_sample_transformed(12.5, 12.5, offset, scissor, 2, 2, alpha2, sample));
    CHECK(sample == 0);
    // D-57：预计算 SoftMaskSampler 与逐像素包装结果一致，且无效矩阵/缓冲在初始化时拒绝。
    {
        ofdium::engine::detail::SoftMaskSampler sampler;
        CHECK(ofdium::engine::detail::init_soft_mask_sampler(offset, true, scissor, 2, 2, alpha2, sampler));
        uint8_t pre = 0;
        CHECK(ofdium::engine::detail::soft_mask_sample(sampler, 7.5, 12.5, pre));
        CHECK(pre == 200);
        CHECK(ofdium::engine::detail::soft_mask_sample(sampler, 12.5, 12.5, pre));
        CHECK(pre == 0);
        ofdium::engine::detail::SoftMaskSampler bad;
        CHECK(!ofdium::engine::detail::init_soft_mask_sampler(singular, false, nullptr, 2, 2, alpha2, bad));
        CHECK(!ofdium::engine::detail::init_soft_mask_sampler(ident, false, nullptr, 0, 2, alpha2, bad));
        const std::vector<uint8_t> short_alpha{1, 2, 3};
        CHECK(!ofdium::engine::detail::init_soft_mask_sampler(ident, false, nullptr, 2, 2, short_alpha, bad));
    }
    // 无效参数/缓冲/矩阵显式失败。
    CHECK(!mask_sample_transformed(0.5, 0.5, singular, nullptr, 2, 2, alpha2, sample));
    CHECK(!mask_sample_transformed(0.5, 0.5, ident, nullptr, 0, 2, alpha2, sample));
    CHECK(!mask_sample_transformed(0.5, 0.5, ident, nullptr, 2, 2, std::vector<uint8_t>{1, 2, 3}, sample));
}

struct ThrownProbe {
    bool caught = false;
    bool oom = false;
    int code = 0;
};

// 与生产包装相同模式：fz_try 内只使用平凡变量，catch 内读取结构化错误。
ThrownProbe probe_caught_error(fz_context* ctx, int code, int errnum)
{
    ThrownProbe out;
    bool caught = false;
    bool oom = false;
    int caught_code = FZ_ERROR_NONE;
    fz_var(caught);
    fz_var(oom);
    fz_var(caught_code);
    fz_try(ctx) {
        errno = errnum;
        fz_throw(ctx, code, "malloc (16 bytes) failed");
    }
    fz_catch(ctx) {
        caught = true;
        oom = ofdium::engine::detail::caught_is_oom(ctx);
        caught_code = fz_caught(ctx);
        fz_ignore_error(ctx);
    }
    out.caught = caught;
    out.oom = oom;
    out.code = caught_code;
    return out;
}

void test_safe_error_classification()
{
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    CHECK(ctx != nullptr);
    if (ctx == nullptr) return;
    // 真实 MuPDF OOM：FZ_ERROR_SYSTEM + ENOMEM 分类为 OOM。
    const ThrownProbe oom = probe_caught_error(ctx, FZ_ERROR_SYSTEM, ENOMEM);
    CHECK(oom.caught && oom.oom && oom.code == FZ_ERROR_SYSTEM);
    // SYSTEM 但 errno 非 ENOMEM，或非 SYSTEM 错误：不得误判为 OOM。
    const ThrownProbe sys_other = probe_caught_error(ctx, FZ_ERROR_SYSTEM, 0);
    CHECK(sys_other.caught && !sys_other.oom);
    const ThrownProbe fmt_oom = probe_caught_error(ctx, FZ_ERROR_FORMAT, ENOMEM);
    CHECK(fmt_oom.caught && !fmt_oom.oom);

    // 下一次包装成功不残留前一次 OOM 标志。
    fz_colorspace* rgb = nullptr;
    fz_colorspace* gray = nullptr;
    const ofdium::engine::detail::SafeCall ok_rgb =
        ofdium::engine::detail::safe_device_rgb(ctx, &rgb);
    CHECK(ok_rgb.ok && !ok_rgb.oom && rgb != nullptr);
    const ofdium::engine::detail::SafeCall ok_gray =
        ofdium::engine::detail::safe_device_gray(ctx, &gray);
    CHECK(ok_gray.ok && !ok_gray.oom && gray != nullptr);

    // 外层 RAII 守卫不被包装内部 longjmp 跳过；随后包装仍可正常调用。
    int guard_drops = 0;
    {
        struct Guard {
            int* drops;
            ~Guard() { ++(*drops); }
        } guard{&guard_drops};
        const ThrownProbe again = probe_caught_error(ctx, FZ_ERROR_SYSTEM, ENOMEM);
        CHECK(again.caught && again.oom);
    }
    CHECK(guard_drops == 1);
    const ofdium::engine::detail::SafeCall ok_after = ofdium::engine::detail::safe_device_rgb(ctx, &rgb);
    CHECK(ok_after.ok && !ok_after.oom);
    fz_drop_context(ctx);
}

void test_generated_clip_cases()
{
    const std::string nested =
        "q 20 20 160 160 re 60 60 80 80 re W* n 0 0 0 rg 0 0 200 200 re f Q\n";
    {
        const CaptureResult r = capture_pdf("v03_nested_evenodd.pdf", make_page_pdf("", nested).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!has_fallback(r.page, ofdium::model::reason::kComplexClip));
            CHECK(!r.page.clip_sets.empty());
            if (!r.page.clip_sets.empty()) {
                // P2/D-53：偶奇裁剪归一化后以单个共享节点保存，无外层父节点。
                const auto& clip = r.page.clip_sets.back();
                CHECK(clip.parent == -1);
                CHECK(!clip.path.even_odd);
                std::vector<ofdium::engine::detail::ClipContour> contours;
                CHECK(ofdium::engine::detail::parse_clip_contours(clip.path.cmds, contours));
                CHECK(contours.size() == 2);
                if (contours.size() == 2) CHECK(contours[0].area2 * contours[1].area2 < 0.0);
            }
            CHECK(!r.page.paths.empty());
        }
    }
    const std::string overlap =
        "q 20 20 100 100 re 80 20 100 100 re W* n 0 0 0 rg 0 0 200 200 re f Q\n";
    {
        const CaptureResult r = capture_pdf("v03_overlap_evenodd.pdf", make_page_pdf("", overlap).build());
        CHECK(r.ok);
        if (r.ok) CHECK(has_fallback(r.page, ofdium::model::reason::kComplexClip));
    }
    const std::string star =
        "q 100 10 m 40 190 l 180 70 l 20 70 l 160 190 l h W* n 0 0 0 rg 0 0 200 200 re f Q\n";
    {
        const CaptureResult r = capture_pdf("v03_self_evenodd.pdf", make_page_pdf("", star).build());
        CHECK(r.ok);
        if (r.ok) CHECK(has_fallback(r.page, ofdium::model::reason::kComplexClip));
    }
    {
        // 非偶奇自交裁剪由 OFD NonZero 原生支持，不应误报 COMPLEX_CLIP。
        const std::string star_nz =
            "q 100 10 m 40 190 l 180 70 l 20 70 l 160 190 l h W n 0 0 0 rg 0 0 200 200 re f Q\n";
        const CaptureResult r = capture_pdf("v03_self_nonzero.pdf", make_page_pdf("", star_nz).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!has_fallback(r.page, ofdium::model::reason::kComplexClip));
            CHECK(!r.page.clip_sets.empty());
        }
    }
}

// 沿 parent 链由内向外还原 ClipNode 索引序列（外层在前）。
std::vector<int> clip_chain(const ofdium::model::PageIR& page, int clip_set)
{
    std::vector<int> chain;
    int guard = 0;
    for (int i = clip_set; i >= 0 && guard < 100000; i = page.clip_sets[static_cast<size_t>(i)].parent) {
        chain.push_back(i);
        ++guard;
    }
    for (size_t i = 0, j = chain.size(); i + 1 < j; ++i, --j) {
        std::swap(chain[i], chain[j - 1]);
    }
    return chain;
}

void test_clip_sharing_and_limits()
{
    using namespace ofdium::engine::detail;

    // 模型契约：ClipNode 默认 parent=-1；Report.tool_version 不设默认版本号（生产由 pipeline 填）。
    {
        const ofdium::model::ClipNode node;
        CHECK(node.parent == -1);
        CHECK(node.path.cmds.empty());
        CHECK(!node.path.even_odd);
        CHECK(ofdium::model::Report{}.tool_version.empty());
    }

    // 正常嵌套与弹栈恢复：外层节点只保存一次，内层通过父索引共享；弹栈后恢复外层 clip_set。
    {
        const std::string content =
            "q 10 10 100 100 re W n "
            "0 0 0 rg 5 5 5 5 re f "
            "q 20 20 30 30 re W n 0 1 0 rg 6 6 6 6 re f Q "
            "0 0 1 rg 7 7 7 7 re f "
            "Q "
            "0 1 1 rg 8 8 8 8 re f\n";
        const CaptureResult r = capture_pdf("p2_clip_restore.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.budget_exceeded);
            CHECK(r.page.clip_sets.size() == 2);
            CHECK(r.page.paths.size() == 4);
            if (r.page.clip_sets.size() == 2 && r.page.paths.size() == 4) {
                const auto& outer = r.page.clip_sets[0];
                const auto& inner = r.page.clip_sets[1];
                CHECK(outer.parent == -1);
                CHECK(inner.parent == 0);
                CHECK(!outer.path.cmds.empty());
                CHECK(!inner.path.cmds.empty());
                // inner 只保存自身路径命令，不复制 outer 的路径（避免平方复制）。
                CHECK(outer.path.cmds.size() == 5);
                CHECK(inner.path.cmds.size() == 5);
                CHECK(r.page.paths[0].clip_set == 0);
                CHECK(r.page.paths[1].clip_set == 1);
                CHECK(r.page.paths[2].clip_set == 0);  // Q 后恢复外层
                CHECK(r.page.paths[3].clip_set == -1); // 外层 Q 后无裁剪
                const std::vector<int> chain = clip_chain(r.page, 1);
                CHECK(chain.size() == 2);
                if (chain.size() == 2) {
                    CHECK(chain[0] == 0);
                    CHECK(chain[1] == 1);
                }
            }
        }
    }

    // 重复压栈/弹栈：每次压栈只追加一个共享节点，弹栈不再生成快照或复制外层路径。
    {
        std::string content = "q 0 0 200 200 re W n 0 0 0 rg ";
        constexpr int kRepeats = 100;
        for (int i = 0; i < kRepeats; ++i) {
            content += "q " + std::to_string(10 + (i % 50)) + " 20 40 40 re W n "
                       "0 0 0 rg 30 30 10 10 re f Q ";
        }
        content += "0 0 0 rg 1 1 10 10 re f Q\n";
        const CaptureResult r = capture_pdf("p2_clip_repeat.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.budget_exceeded);
            CHECK(r.page.clip_sets.size() == static_cast<size_t>(kRepeats + 1));
            CHECK(r.page.paths.size() == static_cast<size_t>(kRepeats + 1));
            size_t total_cmds = 0;
            for (const auto& node : r.page.clip_sets) {
                CHECK(node.parent == -1 || node.parent == 0);
                CHECK(node.path.cmds.size() == 5);
                total_cmds += node.path.cmds.size();
            }
            CHECK(total_cmds == static_cast<size_t>((kRepeats + 1) * 5));
            for (int i = 0; i < kRepeats; ++i) {
                if (static_cast<size_t>(i) < r.page.paths.size()) {
                    CHECK(r.page.paths[static_cast<size_t>(i)].clip_set == i + 1);
                }
            }
            if (!r.page.paths.empty()) CHECK(r.page.paths.back().clip_set == 0);
        }
    }

    // 精确达到栈深上限：正常记录，不触发预算。
    {
        std::string content;
        for (size_t i = 0; i < kMaxClipStackDepth; ++i) content += "q 1 1 190 190 re W n ";
        content += "0 0 0 rg 0 0 200 200 re f ";
        for (size_t i = 0; i < kMaxClipStackDepth; ++i) content += "Q ";
        // 全部弹栈后新增图元必须恢复为无裁剪，验证逐层 pop 正确还原共享节点链。
        content += "0 0 1 rg 10 10 5 5 re f\n";
        const CaptureResult r = capture_pdf("p2_clip_max_depth.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.budget_exceeded);
            CHECK(r.page.clip_sets.size() == kMaxClipStackDepth);
            CHECK(r.page.paths.size() == 2);
            if (r.page.paths.size() == 2) {
                CHECK(r.page.paths[0].clip_set == static_cast<int>(kMaxClipStackDepth) - 1);
                CHECK(r.page.paths[1].clip_set == -1);
            }
            bool parents_ok = r.page.clip_sets.size() == kMaxClipStackDepth;
            for (size_t i = 0; parents_ok && i < r.page.clip_sets.size(); ++i) {
                const int expect = i == 0 ? -1 : static_cast<int>(i) - 1;
                if (r.page.clip_sets[i].parent != expect) parents_ok = false;
            }
            CHECK(parents_ok);
        }
    }

    // 反例：单个超大裁剪路径被大量图元复用。逐图元按有效裁剪链命令数累计，
    // 达到 kMaxClipEffectiveCmdsPerPage 后显式预算回退，阻止单页 XML 无界复制 Clips。
    {
        std::string clip_cmds = "0 0 m ";
        for (int i = 1; i <= 1000; ++i) {
            clip_cmds += std::to_string(200.0 * static_cast<double>(i) / 1000.0) + " 0 l ";
        }
        clip_cmds += "200 200 l 0 200 l h W n ";
        constexpr int kOpCount = 1500;
        std::string content = "q " + clip_cmds + "0 0 0 rg ";
        for (int i = 0; i < kOpCount; ++i) content += "0 0 200 200 re f ";
        content += "Q\n";
        const CaptureResult r = capture_pdf("p2_clip_long_chain_budget.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.budget_exceeded);
            CHECK(has_fallback(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_warning(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(r.page.clip_sets.size() == 1);
            if (r.page.clip_sets.size() == 1) {
                const size_t chain = r.page.clip_sets[0].path.cmds.size();
                CHECK(chain > 500);
                CHECK(r.page.paths.size() < static_cast<size_t>(kOpCount));
                if (chain > 0) {
                    const size_t expected = kMaxClipEffectiveCmdsPerPage / chain;
                    CHECK(r.page.paths.size() == expected);
                    CHECK(r.page.paths.size() * chain <= kMaxClipEffectiveCmdsPerPage);
                    for (const auto& p : r.page.paths) CHECK(p.clip_set == 0);
                }
            }
        }
    }

    // 超过栈深上限：显式预算回退，沿用 budget_exceeded + PAGE_BUDGET_EXCEEDED，停止追加图元。
    // 第 257 层拒绝压栈后 MuPDF 仍会发出对应 pop；cb_pop_clip 在 budget_exceeded 时直接返回，
    // 不弹出任何已压入的有效外层栈帧，后续图元也不再记录（paths 保持为空）。
    {
        constexpr size_t kDepth = kMaxClipStackDepth + 16;
        std::string content;
        for (size_t i = 0; i < kDepth; ++i) content += "q 1 1 190 190 re W n ";
        content += "0 0 0 rg 0 0 200 200 re f ";
        for (size_t i = 0; i < kDepth; ++i) content += "Q ";
        content += "\n";
        const CaptureResult r = capture_pdf("p2_clip_over_depth.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.budget_exceeded);
            CHECK(has_fallback(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_warning(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(r.page.clip_sets.size() == kMaxClipStackDepth);
            CHECK(r.page.paths.empty());
            if (!r.page.warnings.empty()) {
                bool found = false;
                for (const auto& w : r.page.warnings) {
                    if (w.code == ofdium::model::reason::kPageBudgetExceeded && !w.message.empty()) found = true;
                }
                CHECK(found);
            }
        }
    }
}

void test_clip_budget_accounting()
{
    using namespace ofdium::engine::detail;

    // 栈深检查：允许 [0, 上限-1] 的已有深度压栈，达到上限即拒绝并置位。
    {
        ClipBudget depth;
        CHECK(depth.check_depth(0));
        CHECK(depth.check_depth(kMaxClipStackDepth - 1));
        CHECK(!depth.check_depth(kMaxClipStackDepth));
        CHECK(depth.exceeded);
    }

    // 节点数：到上限允许，超一即拒绝；路径命令独立计费（无效/失败也计费）。
    {
        ClipBudget nodes;
        nodes.nodes = kMaxClipNodesPerPage - 1;
        CHECK(nodes.try_count_node());
        CHECK(nodes.nodes == kMaxClipNodesPerPage);
        CHECK(nodes.path_cmds == 0);  // 节点计数不得重复计入路径命令
        CHECK(!nodes.try_count_node());
        CHECK(nodes.exceeded);

        ClipBudget cmds;
        cmds.path_cmds = kMaxClipPathCmdsPerPage - 2;
        CHECK(cmds.consume_path_cmds(2));
        CHECK(cmds.path_cmds == kMaxClipPathCmdsPerPage);
        CHECK(!cmds.consume_path_cmds(1));  // 超限不改已用量
        CHECK(cmds.path_cmds == kMaxClipPathCmdsPerPage);
        CHECK(cmds.nodes == 0);
        CHECK(cmds.exceeded);

        // 成功裁剪：先按实际遍历命令计费一次，再只登记节点，不发生双扣。
        ClipBudget once;
        CHECK(once.consume_path_cmds(7));
        CHECK(once.try_count_node());
        CHECK(once.path_cmds == 7 && once.nodes == 1);

        ClipBudget overflow;
        overflow.path_cmds = kMaxClipPathCmdsPerPage;
        CHECK(!overflow.consume_path_cmds(1));
        CHECK(overflow.exceeded);
        CHECK(!overflow.consume_path_cmds(SIZE_MAX));
    }

    // 裁剪事件次数：无效/空路径反复 W* Q 也必须累计并最终触及上限。
    {
        ClipBudget attempts;
        attempts.clip_attempts = kMaxClipAttemptsPerPage - 1;
        CHECK(attempts.try_count_clip_attempt());
        CHECK(attempts.clip_attempts == kMaxClipAttemptsPerPage);
        CHECK(!attempts.try_count_clip_attempt());
        CHECK(attempts.exceeded);
    }

    // 展开工作量：按剩余预算扣减，超限拒绝且不溢出；之后可继续记录剩余用量。
    {
        ClipBudget work;
        CHECK(work.consume_expand_work(1));
        CHECK(work.expand_work_used == 1);
        CHECK(work.consume_expand_work(kMaxClipExpandWorkPerPage - 1));
        CHECK(work.remaining_expand_work() == 0);
        CHECK(!work.consume_expand_work(1));
        CHECK(work.exceeded);

        ClipBudget huge;
        CHECK(!huge.consume_expand_work(SIZE_MAX));
        CHECK(huge.exceeded);
        CHECK(huge.expand_work_used <= kMaxClipExpandWorkPerPage);
    }

    // 蒙版尺寸与溢出：解码前校验维度上限与 w*h 字节计算；负数/零/超大维度拒绝。
    {
        uint64_t bytes = 0;
        CHECK(!soft_mask_dimensions_valid(0, 10, bytes));
        CHECK(!soft_mask_dimensions_valid(10, 0, bytes));
        CHECK(!soft_mask_dimensions_valid(-1, 10, bytes));
        CHECK(!soft_mask_dimensions_valid(10, -1, bytes));
        CHECK(!soft_mask_dimensions_valid(kMaxSoftMaskDimension + 1, 1, bytes));
        CHECK(!soft_mask_dimensions_valid(1, kMaxSoftMaskDimension + 1, bytes));
        CHECK(soft_mask_dimensions_valid(1, 1, bytes) && bytes == 1);
        CHECK(soft_mask_dimensions_valid(kMaxSoftMaskDimension, kMaxSoftMaskDimension, bytes));
        CHECK(bytes == static_cast<uint64_t>(kMaxSoftMaskDimension) * kMaxSoftMaskDimension);
    }

    // 活跃蒙版累计字节与出栈归还：reserve 累计、release 归还后可继续申请；预检查不改变计数。
    {
        ClipBudget masks;
        constexpr uint64_t kHalf = kMaxActiveSoftMaskBytes / 2;
        CHECK(masks.mask_fits(kHalf));  // 解码前预检查
        CHECK(masks.active_mask_bytes == 0);
        CHECK(masks.reserve_mask(kHalf));
        CHECK(masks.reserve_mask(kHalf));
        CHECK(masks.active_mask_bytes == kMaxActiveSoftMaskBytes);
        CHECK(!masks.mask_fits(1));
        CHECK(!masks.reserve_mask(1));
        CHECK(masks.exceeded);
        CHECK(masks.active_mask_bytes == kMaxActiveSoftMaskBytes);

        ClipBudget reuse;
        CHECK(reuse.reserve_mask(kHalf));
        CHECK(reuse.reserve_mask(kHalf / 2));
        CHECK(reuse.active_mask_bytes == kHalf + kHalf / 2);
        reuse.release_mask(kHalf);
        CHECK(reuse.active_mask_bytes == kHalf / 2);
        CHECK(reuse.reserve_mask(kHalf));  // 释放后额度归还
        CHECK(reuse.active_mask_bytes == kHalf + kHalf / 2);
        CHECK(!reuse.exceeded);
        // 超大单次申请在溢出前被拒绝。
        ClipBudget oversize;
        CHECK(!oversize.reserve_mask(SIZE_MAX));
        CHECK(oversize.exceeded);
        CHECK(oversize.active_mask_bytes == 0);
    }

    // 逐图元有效裁剪链命令预算：按链命令累计，达到上限后拒绝且不改已用量。
    {
        ClipBudget refs;
        refs.effective_clip_cmds = kMaxClipEffectiveCmdsPerPage - 10;
        CHECK(refs.consume_clip_reference(4));
        CHECK(refs.consume_clip_reference(6));
        CHECK(refs.effective_clip_cmds == kMaxClipEffectiveCmdsPerPage);
        CHECK(!refs.consume_clip_reference(1));
        CHECK(refs.exceeded);
        CHECK(refs.effective_clip_cmds == kMaxClipEffectiveCmdsPerPage);

        ClipBudget ref_overflow;
        CHECK(!ref_overflow.consume_clip_reference(SIZE_MAX));
        CHECK(ref_overflow.exceeded);
        CHECK(ref_overflow.effective_clip_cmds == 0);
    }

    // 偶奇裁剪归一化展开工作量：预算不足必须在进入 O(n^2) 几何计算前返回 BudgetExceeded。
    {
        std::vector<ofdium::model::PathCmd> cmds = rect_cmds(0, 0, 100, 100);
        const auto inner = rect_cmds(25, 25, 75, 75);
        cmds.insert(cmds.end(), inner.begin(), inner.end());
        size_t remaining = 0;
        CHECK(normalize_even_odd_clip_checked(cmds, remaining) == ClipNormalizeStatus::BudgetExceeded);

        std::vector<ofdium::model::PathCmd> ok_cmds = rect_cmds(0, 0, 100, 100);
        const auto ok_inner = rect_cmds(25, 25, 75, 75);
        ok_cmds.insert(ok_cmds.end(), ok_inner.begin(), ok_inner.end());
        size_t plenty = kMaxClipExpandWorkPerPage;
        CHECK(normalize_even_odd_clip_checked(ok_cmds, plenty) == ClipNormalizeStatus::Ok);
        CHECK(plenty < kMaxClipExpandWorkPerPage);  // 实际消耗工作量

        std::vector<ofdium::model::PathCmd> bad = rect_cmds(0, 0, 60, 60);
        const auto other = rect_cmds(40, 0, 100, 60);
        bad.insert(bad.end(), other.begin(), other.end());
        size_t bad_budget = kMaxClipExpandWorkPerPage;
        CHECK(normalize_even_odd_clip_checked(bad, bad_budget) == ClipNormalizeStatus::InvalidGeometry);
        CHECK(bad_budget < kMaxClipExpandWorkPerPage);  // 几何失败也保留已计费工作
        // 兼容接口仍保持 bool 语义。
        std::vector<ofdium::model::PathCmd> compat = rect_cmds(0, 0, 100, 100);
        CHECK(normalize_even_odd_clip(compat));
    }

    // 内部上限（轮廓 >256、总点数 >4096、极端曲线触点数/深度耗尽）属于 BudgetExceeded，
    // 不再被当作几何失败或成功近似；失败时已执行展平/解析工作同样扣减。
    {
        std::vector<ofdium::model::PathCmd> many_contours;
        for (int i = 0; i < 257; ++i) {
            const auto r = rect_cmds(static_cast<double>((i % 32) * 6 + 1), static_cast<double>((i / 32) * 20 + 1),
                                     static_cast<double>((i % 32) * 6 + 5), static_cast<double>((i / 32) * 20 + 5));
            many_contours.insert(many_contours.end(), r.begin(), r.end());
        }
        size_t contours_work = kMaxClipExpandWorkPerPage;
        CHECK(normalize_even_odd_clip_checked(many_contours, contours_work) ==
              ClipNormalizeStatus::BudgetExceeded);
        CHECK(contours_work < kMaxClipExpandWorkPerPage);

        std::vector<ofdium::model::PathCmd> many_points;
        many_points.push_back(make_cmd('M', {0, 0}));
        for (int i = 1; i <= 4096; ++i) many_points.push_back(make_cmd('L', {static_cast<double>(i), 0.0}));
        size_t points_work = kMaxClipExpandWorkPerPage;
        CHECK(normalize_even_odd_clip_checked(many_points, points_work) == ClipNormalizeStatus::BudgetExceeded);
        CHECK(points_work < kMaxClipExpandWorkPerPage);

        std::vector<ofdium::model::PathCmd> extreme = {
            make_cmd('M', {0, 0}),
            make_cmd('B', {0, 1e7, 1e7, 1e7, 1e7, 0}),
            make_cmd('C', {}),
        };
        size_t extreme_work = kMaxClipExpandWorkPerPage;
        CHECK(normalize_even_odd_clip_checked(extreme, extreme_work) == ClipNormalizeStatus::BudgetExceeded);
        CHECK(extreme_work < kMaxClipExpandWorkPerPage);
    }
}

// 内部预算分类回归：轮廓数/点数/极端曲线触发的内部预算必须走 PAGE_BUDGET_EXCEEDED；
// 无效偶奇重叠仍为 COMPLEX_CLIP，但重复压栈同样累计命令与事件次数，不能逃过页预算。
void test_clip_internal_budget_classification()
{
    using namespace ofdium::engine::detail;

    // 257 个轮廓的偶奇裁剪：内部预算，不得当作 COMPLEX_CLIP 几何失败或成功输出。
    {
        std::string content = "q ";
        for (int i = 0; i < 257; ++i) {
            const int col = i % 32;
            const int row = i / 32;
            content += std::to_string(col * 6 + 1) + " " + std::to_string(row * 20 + 1) + " 4 4 re ";
        }
        content += "W* n 0 0 0 rg 0 0 200 200 re f Q\n";
        const CaptureResult r = capture_pdf("p2_clip_257_contours.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.budget_exceeded);
            CHECK(has_fallback(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_warning(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(!has_fallback(r.page, ofdium::model::reason::kComplexClip));
            CHECK(r.page.clip_sets.empty());
            CHECK(r.page.paths.empty());
        }
    }

    // 极端曲线（展开点数/递归深度耗尽未平坦）：内部预算，不得成功近似或 COMPLEX_CLIP。
    {
        const std::string content =
            "q 0 0 m 0 10000000 10000000 10000000 10000000 0 c h W* n "
            "0 0 0 rg 0 0 200 200 re f Q\n";
        const CaptureResult r = capture_pdf("p2_clip_extreme_curve.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.budget_exceeded);
            CHECK(has_fallback(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_warning(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(!has_fallback(r.page, ofdium::model::reason::kComplexClip));
            CHECK(r.page.clip_sets.empty());
            CHECK(r.page.paths.empty());
        }
    }

    // 无效偶奇重叠裁剪（真实几何相交 → COMPLEX_CLIP）反复 q W* Q：
    // 每次绕行的 10 条命令都累计进页命令预算，最终触发 PAGE_BUDGET_EXCEEDED。
    {
        constexpr size_t kCmdsPerInvalidClip = 10;
        constexpr int kRepeats = static_cast<int>(kMaxClipPathCmdsPerPage / kCmdsPerInvalidClip + 5);
        std::string content;
        for (int i = 0; i < kRepeats; ++i) {
            content += "q 20 20 100 100 re 80 20 100 100 re W* n Q ";
        }
        content += "\n";
        const CaptureResult r = capture_pdf("p2_clip_invalid_repeat_cmds.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.budget_exceeded);
            CHECK(has_fallback(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_warning(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_fallback(r.page, ofdium::model::reason::kComplexClip));
            CHECK(r.page.clip_sets.empty());
            CHECK(r.page.paths.empty());
            CHECK(r.page.counts.clips == kMaxClipPathCmdsPerPage / kCmdsPerInvalidClip);
        }
    }

    // 退化路径（零面积 → COMPLEX_CLIP）反复压栈：命令与事件次数均累计，触及事件次数上限。
    {
        constexpr int kRepeats = static_cast<int>(kMaxClipAttemptsPerPage + 8);
        std::string content;
        for (int i = 0; i < kRepeats; ++i) content += "q 0 0 m 10 0 l W n Q ";
        content += "\n";
        const CaptureResult r = capture_pdf("p2_clip_attempt_limit.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.budget_exceeded);
            CHECK(has_fallback(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_warning(r.page, ofdium::model::reason::kPageBudgetExceeded));
            CHECK(has_fallback(r.page, ofdium::model::reason::kComplexClip));
            CHECK(r.page.clip_sets.empty());
            CHECK(r.page.counts.clips == kMaxClipAttemptsPerPage);
        }
    }
}

void test_generated_text_cases()
{
    const std::string font_res = "/Font << /F1 5 0 R >>";
    const std::string font_obj = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    // 正例：普通水平文字保持 TextObject，不被误轮廓化。
    {
        const std::string content = "BT /F1 24 Tf 20 150 Td (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_normal.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.texts.empty());
            CHECK(r.page.paths.empty());
            CHECK(r.page.fallback_reasons.empty());
        }
    }
    // 正例：旋转相似变换文字保持原生 TextObject。
    {
        const std::string content =
            "BT /F1 24 Tf 0.8660254 0.5 -0.5 0.8660254 20 100 Tm (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_rotated.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.texts.empty());
            CHECK(r.page.paths.empty());
            CHECK(r.page.fallback_reasons.empty());
        }
    }
    // 反例/正例：非等比缩放文字必须轮廓化，几何不变形且不走整页回退。
    {
        const std::string content = "BT /F1 24 Tf 2 0 0 1 20 100 Tm (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_nonuniform.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.texts.empty());
            CHECK(!r.page.paths.empty());
            CHECK(r.page.fallback_reasons.empty());
            CHECK(has_warning(r.page, ofdium::model::reason::kFontOutlined));
            CHECK(has_font_strategy(r.page, "outlined"));
        }
    }
    // 斜切文字同样轮廓化，不失真。
    {
        const std::string content = "BT /F1 24 Tf 1 0 0.5 1 20 100 Tm (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_skew.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.texts.empty());
            CHECK(!r.page.paths.empty());
            CHECK(r.page.fallback_reasons.empty());
            CHECK(has_warning(r.page, ofdium::model::reason::kFontOutlined));
        }
    }
    // 反例：非等比变换下的描边文字（含填充+描边）不能用标量线宽等宽输出，必须显式回退。
    {
        const std::string content =
            "BT /F1 24 Tf 2 0 0 0.5 35 100 Tm 2 Tr 1 w 0 0 1 RG (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_stroke_nonuniform.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_fallback(r.page, ofdium::model::reason::kUnsupportedEvent));
            for (const auto& p : r.page.paths) {
                CHECK(!p.stroke);
            }
        }
    }
    // 反例：纯描边（Tr=1）非等比文字同样显式回退，不能借轮廓化绕过。
    {
        const std::string content =
            "BT /F1 24 Tf 2 0 0 0.5 35 100 Tm 1 Tr 1 w 0 0 1 RG (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_stroke_only_nonuniform.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_fallback(r.page, ofdium::model::reason::kUnsupportedEvent));
            CHECK(r.page.paths.empty());
        }
    }
    // 正例：相似变换下的描边文字仍保持原生描边 TextObject。
    {
        const std::string content = "BT /F1 24 Tf 20 100 Td 2 Tr 1 w 0 0 1 RG (A) Tj ET\n";
        const CaptureResult r =
            capture_pdf("v04_text_stroke_normal.pdf", make_page_pdf(font_res, content, {font_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.texts.empty());
            CHECK(r.page.fallback_reasons.empty());
        }
    }
}

void test_generated_axial_shading_cases()
{
    auto make_shading_pdf = [](const std::string& coords, const std::string& content) {
        const std::string shading =
            "<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [" + coords + "] "
            "/Function << /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >> "
            "/Extend [true true] >>";
        return make_page_pdf("/Shading << /Sh1 5 0 R >>", content, {shading}).build();
    };
    // 正例：恒等 CTM 轴向渐变保持矢量。
    {
        const CaptureResult r =
            capture_pdf("v04_axial_identity.pdf", make_shading_pdf("0 0 100 0", "q /Sh1 sh Q\n"));
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.fallback_reasons.empty());
            CHECK(r.page.shadings.size() == 1);
        }
    }
    // 正例：非等比缩放但轴沿缩放主轴（等色线仍垂直）几何等价，保持矢量。
    {
        const CaptureResult r = capture_pdf(
            "v04_axial_axis_aligned_nonuniform.pdf",
            make_shading_pdf("0 0 100 0", "q 2 0 0 0.5 0 0 cm /Sh1 sh Q\n"));
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.fallback_reasons.empty());
            CHECK(r.page.shadings.size() == 1);
        }
    }
    // 反例：斜切 CTM 下轴向渐变等色线不再垂直，必须显式回退 SHADING。
    {
        const CaptureResult r = capture_pdf(
            "v04_axial_shear.pdf", make_shading_pdf("0 0 100 0", "q 1 0 0.5 1 0 0 cm /Sh1 sh Q\n"));
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_fallback(r.page, ofdium::model::reason::kShading));
            CHECK(r.page.shadings.empty());
        }
    }
    // 反例：非等比缩放 + 斜轴（非主轴方向）同样显式回退 SHADING。
    {
        const CaptureResult r = capture_pdf(
            "v04_axial_nonuniform_diagonal.pdf",
            make_shading_pdf("0 0 100 60", "q 2 0 0 0.5 0 0 cm /Sh1 sh Q\n"));
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_fallback(r.page, ofdium::model::reason::kShading));
            CHECK(r.page.shadings.empty());
        }
    }
}

void test_generated_path_stroke_cases()
{
    // 正例：均匀缩放/旋转（相似 CTM）描边保持矢量路径。
    {
        const std::string content = "q 1 0 0 1 20 20 cm 0 0 1 RG 4 w 0 0 60 40 re S Q\n";
        const CaptureResult r = capture_pdf("v04_stroke_uniform.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.fallback_reasons.empty());
            CHECK(!r.page.paths.empty());
            if (!r.page.paths.empty()) CHECK(r.page.paths.front().stroke);
        }
    }
    // 反例：非等比缩放描边（MuPDF 椭圆笔，OFD 标量线宽无法表示）必须显式回退。
    {
        const std::string content = "q 2 0 0 0.5 30 30 cm 0 0 1 RG 4 w 0 0 60 40 re S Q\n";
        const CaptureResult r = capture_pdf("v04_stroke_nonuniform.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.page.fallback_reasons.empty());
            CHECK(has_fallback(r.page, ofdium::model::reason::kUnsupportedEvent));
            CHECK(r.page.paths.empty());
        }
    }
    // 反例：斜切 CTM 描边同样显式回退。
    {
        const std::string content = "q 1 0 0.4 1 20 20 cm 0 0 1 RG 4 w 0 0 60 40 re S Q\n";
        const CaptureResult r = capture_pdf("v04_stroke_skew.pdf", make_page_pdf("", content).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(has_fallback(r.page, ofdium::model::reason::kUnsupportedEvent));
            CHECK(r.page.paths.empty());
        }
    }
}

void test_generated_mask_cases()
{
    // 渐变蒙版：模板图掩码 + 渐变填充必须显式回退 IMAGE_CLIP，不能静默输出未裁剪渐变。
    {
        const std::string pattern = "<< /PatternType 2 /Shading 6 0 R >>";
        const std::string shading =
            "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 200 0] "
            "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> "
            "/Extend [true true] >>";
        const std::string mask_data(8, static_cast<char>(0xAA));
        const std::string mask_obj = pdf_stream(
            "/Type /XObject /Subtype /Image /Width 8 /Height 8 /ImageMask true /BitsPerComponent 1",
            mask_data);
        const std::string content = "/Pattern cs /Sh1 scn q 200 0 0 200 0 0 cm /Im1 Do Q\n";
        const std::string res = "/Pattern << /Sh1 5 0 R >> /XObject << /Im1 7 0 R >>";
        const CaptureResult r =
            capture_pdf("v05_gradient_mask.pdf", make_page_pdf(res, content, {pattern, shading, mask_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            if (!has_fallback(r.page, ofdium::model::reason::kImageClip)) {
                std::fprintf(stderr,
                             "gradient mask diagnostic: shadings=%zu images=%zu masks=%u image_clips=%u "
                             "image_masks=%u fallback_reasons=%zu\n",
                             r.page.shadings.size(), r.page.images.size(), r.page.counts.masks,
                             r.page.counts.image_clips, r.page.counts.image_masks,
                             r.page.fallback_reasons.size());
                for (const auto& reason : r.page.fallback_reasons) std::fprintf(stderr, "  reason=%s\n", reason.c_str());
                for (const auto& w : r.page.warnings) std::fprintf(stderr, "  warning=%s: %s\n", w.code.c_str(), w.message.c_str());
            }
            CHECK(has_fallback(r.page, ofdium::model::reason::kImageClip));
            CHECK(r.page.shadings.empty());
        }
    }
    // 正常图像 + 旋转 SMask 放置：继续烘焙 PNG，不因新映射逻辑误回退。
    {
        const std::string img_pixels(64 * 64 * 3, static_cast<char>(0x80));
        const std::string mask_pixels(64 * 64, static_cast<char>(0xFF));
        const std::string mask_obj =
            pdf_stream("/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray "
                       "/BitsPerComponent 8",
                       mask_pixels);
        const std::string img_obj = pdf_stream(
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB "
            "/BitsPerComponent 8 /SMask 6 0 R",
            img_pixels);
        const std::string content =
            "q 0.8660254 0.5 -0.5 0.8660254 100 30 cm 80 0 0 80 0 0 cm /Im0 Do Q\n";
        const std::string res = "/XObject << /Im0 5 0 R >>";
        const CaptureResult r =
            capture_pdf("v05_smask_rotated.pdf", make_page_pdf(res, content, {img_obj, mask_obj}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.fallback_reasons.empty());
            CHECK(!r.page.images.empty());
            for (const auto& img : r.page.images) {
                CHECK(is_png(img));
                CHECK(img.width == 64 && img.height == 64);
            }
        }
    }
}

void test_generated_bilevel_image_cases()
{
    const int w = 17;
    const int h = 5;
    const size_t stride = (static_cast<size_t>(w) + 7u) / 8u;
    std::vector<uint8_t> rows(stride * static_cast<size_t>(h), 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (((x + y) % 3) == 0) rows[static_cast<size_t>(y) * stride + static_cast<size_t>(x / 8)] |=
                static_cast<uint8_t>(0x80u >> (x % 8));
        }
    }
    auto image_pdf = [&](const std::string& color_space, bool predictor) {
        std::string raw;
        for (int y = 0; y < h; ++y) {
            if (predictor) raw.push_back('\0');  // PNG filter type 0，供 Predictor 15 还原
            raw.append(reinterpret_cast<const char*>(rows.data() + static_cast<size_t>(y) * stride), stride);
        }
        const std::string compressed = zlib_compress_string(raw);
        std::string dict = "/Type /XObject /Subtype /Image /Width " + std::to_string(w) + " /Height " +
                           std::to_string(h) + " /ColorSpace " + color_space +
                           " /BitsPerComponent 1 /Filter /FlateDecode";
        if (predictor) {
            dict += " /DecodeParms << /Predictor 15 /Columns " + std::to_string(w) +
                    " /Colors 1 /BitsPerComponent 1 >>";
        }
        return pdf_stream(dict, compressed);
    };
    auto expect_raw = [&](bool invert) {
        std::vector<uint8_t> out;
        for (int y = 0; y < h; ++y) {
            out.push_back(0);
            for (size_t i = 0; i < stride; ++i) {
                uint8_t v = rows[static_cast<size_t>(y) * stride + i];
                if (invert) v = static_cast<uint8_t>(~v);
                if (i + 1 == stride) v &= static_cast<uint8_t>(0xFFu << (8 - (w % 8 == 0 ? 8 : w % 8)));
                out.push_back(v);
            }
        }
        return out;
    };
    const std::string content = "q 200 0 0 200 0 0 cm /Im0 Do Q\n";
    // index 0=黑、1=白：打包位与 PNG 灰度位一致，不取反。
    {
        const std::string cs = "[/Indexed /DeviceRGB 1 <000000FFFFFF>]";
        const CaptureResult r = capture_pdf(
            "d56_bilevel_direct.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>", content, {image_pdf(cs, true)}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.images.size() == 1);
            if (r.page.images.size() == 1) {
                const auto& img = r.page.images.front();
                CHECK(img.format == "png");
                CHECK(img.codec == "png-bilevel");
                CHECK(is_png(img));
                CHECK(img.width == w && img.height == h);
                int pw = 0, ph = 0;
                std::vector<uint8_t> raw;
                CHECK(png_gray1_raw(img.bytes, pw, ph, raw));
                CHECK(pw == w && ph == h);
                CHECK(raw == expect_raw(false));
            }
            CHECK(has_warning(r.page, ofdium::model::reason::kImageReencoded));
            CHECK(!has_warning(r.page, ofdium::model::reason::kColorConverted));
            CHECK(r.page.fallback_reasons.empty());
        }
    }
    // index 0=白、1=黑：需对每个像素位取反后输出 PNG 灰度位。
    {
        const std::string cs = "[/Indexed /DeviceRGB 1 <FFFFFF000000>]";
        const CaptureResult r = capture_pdf(
            "d56_bilevel_invert.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>", content, {image_pdf(cs, false)}).build());
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.page.images.size() == 1);
            if (r.page.images.size() == 1) {
                const auto& img = r.page.images.front();
                CHECK(img.codec == "png-bilevel");
                int pw = 0, ph = 0;
                std::vector<uint8_t> raw;
                CHECK(png_gray1_raw(img.bytes, pw, ph, raw));
                CHECK(pw == w && ph == h);
                CHECK(raw == expect_raw(true));
            }
            CHECK(!has_warning(r.page, ofdium::model::reason::kColorConverted));
        }
    }
    // DeviceGray 1-bit 默认 Decode [0 1]：0=黑、1=白，直接映射。
    {
        const CaptureResult r = capture_pdf(
            "d56_bilevel_gray.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>", content, {image_pdf("/DeviceGray", false)}).build());
        CHECK(r.ok);
        if (r.ok && r.page.images.size() == 1) {
            const auto& img = r.page.images.front();
            CHECK(img.codec == "png-bilevel");
            int pw = 0, ph = 0;
            std::vector<uint8_t> raw;
            CHECK(png_gray1_raw(img.bytes, pw, ph, raw));
            CHECK(raw == expect_raw(false));
        }
    }
    // 非黑白调色板不满足准入条件，必须回退通用路径并保留 COLOR_CONVERTED 告警。
    {
        const std::string cs = "[/Indexed /DeviceRGB 1 <FF00000000FF>]";
        const CaptureResult r = capture_pdf(
            "d56_bilevel_not_eligible.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>", content, {image_pdf(cs, false)}).build());
        CHECK(r.ok);
        if (r.ok && r.page.images.size() == 1) {
            const auto& img = r.page.images.front();
            CHECK(img.codec == "png-reencoded");
            CHECK(has_warning(r.page, ofdium::model::reason::kColorConverted));
        }
    }
    // D-57：CCITTFaxDecode 1-bit DeviceGray 快路径（8x1 G4 半白半黑行）。
    {
        const std::string fax_data("\x36\xC0", 2);
        const std::string fax_obj = pdf_stream(
            "/Type /XObject /Subtype /Image /Width 8 /Height 1 /ColorSpace /DeviceGray "
            "/BitsPerComponent 1 /Filter /CCITTFaxDecode "
            "/DecodeParms << /K -1 /Columns 8 /Rows 1 >>",
            fax_data);
        const CaptureResult r = capture_pdf(
            "d57_ccitt_gray.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>",
                          "q 200 0 0 200 0 0 cm /Im0 Do Q\n", {fax_obj}).build());
        CHECK(r.ok);
        if (r.ok && r.page.images.size() == 1) {
            const auto& img = r.page.images.front();
            CHECK(img.format == "png");
            CHECK(img.codec == "png-bilevel");
            CHECK(is_png(img));
            CHECK(img.width == 8 && img.height == 1);
            int pw = 0, ph = 0;
            std::vector<uint8_t> raw;
            CHECK(png_gray1_raw(img.bytes, pw, ph, raw));
            CHECK(pw == 8 && ph == 1);
            CHECK(raw.size() == 2 && raw[0] == 0 && raw[1] == 0xF0);
        }
        CHECK(!has_warning(r.page, ofdium::model::reason::kColorConverted));
    }
    // D-58：Predictor 15 + 反色调色板复用原始 Flate 流为 PNG 索引色 IDAT（PLTE 白/黑）。
    {
        const std::string cs = "[/Indexed /DeviceRGB 1 <FFFFFF000000>]";
        const CaptureResult r = capture_pdf(
            "d58_flate_passthrough_indexed.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>", content, {image_pdf(cs, true)}).build());
        CHECK(r.ok);
        if (r.ok && r.page.images.size() == 1) {
            const auto& img = r.page.images.front();
            CHECK(img.codec == "png-bilevel");
            CHECK(is_png(img));
            int pw = 0, ph = 0;
            std::vector<uint8_t> palette;
            std::vector<uint8_t> raw;
            CHECK(png_palette1_raw(img.bytes, pw, ph, palette, raw));
            CHECK(pw == w && ph == h);
            const std::vector<uint8_t> expect_palette = {0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00};
            CHECK(palette == expect_palette);
            std::vector<uint8_t> expect_forward;
            for (int y = 0; y < h; ++y) {
                expect_forward.push_back(0);
                expect_forward.insert(expect_forward.end(), rows.data() + static_cast<size_t>(y) * stride,
                                      rows.data() + static_cast<size_t>(y + 1) * stride);
            }
            // 原始流中的填充位为 0；末字节高 (w % 8) 位有效，其余位保持 0。
            CHECK(raw == expect_forward);
        }
        CHECK(!has_warning(r.page, ofdium::model::reason::kColorConverted));
    }
    // D-57：BlackIs1 true 时 MuPDF fax 输出位取反，快路径保持与通用路径一致（直接映射输出位）。
    {
        const std::string fax_data("\x36\xC0", 2);
        const std::string fax_obj = pdf_stream(
            "/Type /XObject /Subtype /Image /Width 8 /Height 1 /ColorSpace /DeviceGray "
            "/BitsPerComponent 1 /Filter /CCITTFaxDecode "
            "/DecodeParms << /K -1 /Columns 8 /Rows 1 /BlackIs1 true >>",
            fax_data);
        const CaptureResult r = capture_pdf(
            "d57_ccitt_gray_black_is_1.pdf",
            make_page_pdf("/XObject << /Im0 5 0 R >>",
                          "q 200 0 0 200 0 0 cm /Im0 Do Q\n", {fax_obj}).build());
        CHECK(r.ok);
        if (r.ok && r.page.images.size() == 1) {
            const auto& img = r.page.images.front();
            CHECK(img.codec == "png-bilevel");
            int pw = 0, ph = 0;
            std::vector<uint8_t> raw;
            CHECK(png_gray1_raw(img.bytes, pw, ph, raw));
            CHECK(pw == 8 && ph == 1);
            CHECK(raw.size() == 2 && raw[0] == 0 && raw[1] == 0x0F);
        }
    }
}

void test_links_interface_reuse()
{
    ofdium::engine::EngineError err;
    auto doc = ofdium::engine::Document::open((data_dir() / "structure.pdf").wstring(), "", false, err);
    CHECK(doc != nullptr);
    if (!doc) return;
    double box[4] = {0, 0, 0, 0};
    CHECK(doc->page_box_pt(0, box, err));
    ofdium::model::PageIR link_page;
    link_page.box_pt[0] = box[0];
    link_page.box_pt[1] = box[1];
    link_page.box_pt[2] = box[2];
    link_page.box_pt[3] = box[3];
    link_page.width_mm = (box[2] - box[0]) * ofdium::model::kMmPerPt;
    link_page.height_mm = (box[3] - box[1]) * ofdium::model::kMmPerPt;
    CHECK(doc->capture_links(0, link_page, err));
    CHECK(!link_page.links.empty());
    const size_t link_count = link_page.links.size();
    // 重复调用必须幂等（内部清空后重新填充），不产生重复链接。
    CHECK(doc->capture_links(0, link_page, err));
    CHECK(link_page.links.size() == link_count);
    ofdium::model::PageIR captured;
    CHECK(doc->capture_page(0, captured, err));
    CHECK(captured.links.size() == link_count);
    bool saw_uri = false;
    for (const auto& l : link_page.links) {
        CHECK(l.has_uri || l.has_goto);
        CHECK(l.rect[2] > l.rect[0] && l.rect[3] > l.rect[1]);
        if (l.has_uri) saw_uri = true;
    }
    CHECK(saw_uri);
}

}  // namespace

int main()
{
    test_basic_and_repeat();
    test_mask_coordinate_mapping_and_bounds();
    test_clip_normalization_geometry();
    test_affine_and_mask_mapping();
    test_safe_error_classification();
    test_generated_clip_cases();
    test_clip_sharing_and_limits();
    test_clip_budget_accounting();
    test_clip_internal_budget_classification();
    test_generated_text_cases();
    test_generated_axial_shading_cases();
    test_generated_path_stroke_cases();
    test_generated_mask_cases();
    test_generated_bilevel_image_cases();
    test_links_interface_reuse();
    test_images_and_masks();
    test_fonts();
    test_shadings_and_clips();
    test_links_and_structure();
    test_rotated_and_remaining_fixtures();

    if (g_failures == 0) {
        std::error_code ec;
        fs::remove_all(generated_dir(), ec);
        std::fprintf(stderr, "capture_safety: %d checks passed\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "capture_safety: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
