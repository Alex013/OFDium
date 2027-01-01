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
                const auto& clips = r.page.clip_sets.back();
                CHECK(clips.size() == 1);
                if (clips.size() == 1) {
                    CHECK(!clips[0].even_odd);
                    std::vector<ofdium::engine::detail::ClipContour> contours;
                    CHECK(ofdium::engine::detail::parse_clip_contours(clips[0].cmds, contours));
                    CHECK(contours.size() == 2);
                    if (contours.size() == 2) CHECK(contours[0].area2 * contours[1].area2 < 0.0);
                }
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
    test_generated_text_cases();
    test_generated_axial_shading_cases();
    test_generated_path_stroke_cases();
    test_generated_mask_cases();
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
