// 捕获层安全回归：覆盖路径/文字/图像/蒙版/渐变/字体/链接/裁剪的正常捕获与重复捕获，
// 验证资源守卫与文档级字体缓存复用不会破坏既有可视化 IR 行为。
// 故障注入由独立 ofdium_test_faults 目标覆盖；本文件仅无条件包含 p0_fault.h 并确认生产路径无副作用。
#include "capture_safe.h"
#include "engine.h"
#include "model.h"
#include "p0_fault.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <string>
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
CaptureResult capture_fixture(const char* fixture, ofdium::ofdium_font_policy policy = ofdium::OFDIUM_FONT_POLICY_AUTO,
                              int repeat = 1)
{
    CaptureResult result;
    const std::wstring path = (data_dir() / fixture).wstring();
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

}  // namespace

int main()
{
    test_basic_and_repeat();
    test_mask_coordinate_mapping_and_bounds();
    test_images_and_masks();
    test_fonts();
    test_shadings_and_clips();
    test_links_and_structure();
    test_rotated_and_remaining_fixtures();

    if (g_failures == 0) {
        std::fprintf(stderr, "capture_safety: %d checks passed\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "capture_safety: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
