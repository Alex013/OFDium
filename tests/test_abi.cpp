#include <ofdium/ofdium.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using namespace ofdium;

namespace {

int g_failures = 0;

void check(bool ok, const char* expr, int line)
{
    if (!ok) {
        std::fprintf(stderr, "CHECK failed at line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::string acp(const std::filesystem::path& path)
{
    const std::wstring w = path.wstring();
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::vector<char> buf(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, buf.data(), needed, nullptr, nullptr);
    return std::string(buf.data());
}

std::filesystem::path data_dir()
{
    return std::filesystem::path(std::string(OFDIUM_TEST_DATA_DIR));
}

std::string read_text(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> read_bytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

ofdium_error_code convert(const std::filesystem::path& in, const std::filesystem::path& out,
                          const ofdium_options* options = nullptr, const ofdium_callbacks* callbacks = nullptr,
                          char* error = nullptr, size_t error_size = 0)
{
    const std::string in_acp = acp(in);
    const std::string out_acp = acp(out);
    return ofdium_convert_file(in_acp.c_str(), out_acp.c_str(), options, callbacks, error, error_size);
}

bool starts_with_pk(const std::filesystem::path& path)
{
    const auto b = read_bytes(path);
    return b.size() > 4 && b[0] == 'P' && b[1] == 'K' && b[2] == 3 && b[3] == 4;
}

std::filesystem::path report_for(const std::filesystem::path& out)
{
    std::filesystem::path p = out;
    p += L".report.json";
    return p;
}

struct CancelState {
    int cancel_stage = -1;
    int progress_calls = 0;
    bool progress_after_cancel = false;
    bool cancelled = false;
    bool bad_progress = false;
    int log_warnings = 0;
    std::string last_warning;
};

int progress_cb(const ofdium_progress* p, void* user)
{
    auto* state = static_cast<CancelState*>(user);
    if (p == nullptr) {
        state->bad_progress = true;
        return 1;
    }
    if (p->stage == OFDIUM_STAGE_CONVERTING) {
        if (p->page_count == 0 || p->page_index >= p->page_count) state->bad_progress = true;
    }
    else if (p->page_index != std::numeric_limits<uint32_t>::max()) {
        state->bad_progress = true;
    }
    if (state->cancelled) {
        state->progress_after_cancel = true;
        return 1;
    }
    state->progress_calls++;
    if (static_cast<int>(p->stage) == state->cancel_stage) {
        state->cancelled = true;
        return 1;
    }
    return 0;
}

int g_null_progress_calls = 0;

int null_progress_cb(const ofdium_progress* p, void*)
{
    if (p == nullptr) return 1;
    ++g_null_progress_calls;
    return 0;
}

void null_log_cb(ofdium_log_level, const char*, void*) {}

bool is_valid_utf8(const std::string& s)
{
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        size_t len = 0;
        if (b < 0x80) len = 1;
        else if ((b & 0xE0) == 0xC0) len = 2;
        else if ((b & 0xF0) == 0xE0) len = 3;
        else if ((b & 0xF8) == 0xF0) len = 4;
        else return false;
        if (i + len > s.size()) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

}  // namespace

int main()
{
    const std::filesystem::path work = std::filesystem::current_path() / L"ofdium_abi_tmp";
    std::error_code ec;
    std::filesystem::remove_all(work, ec);
    std::filesystem::create_directories(work);

    // 1) 版本、默认值与错误字符串。
    CHECK(ofdium_abi_version() == 1u);
    CHECK(std::strcmp(ofdium_version_string(), "0.1.0") == 0);
    CHECK(std::strcmp(ofdium_error_string(OFDIUM_OK), "OK") == 0);
    CHECK(std::strcmp(ofdium_error_string(OFDIUM_ERR_UNSUPPORTED_FEATURE), "UNSUPPORTED_FEATURE") == 0);
    CHECK(std::strcmp(ofdium_error_string(static_cast<ofdium_error_code>(999)), "UNKNOWN") == 0);
    {
        const struct {
            ofdium_error_code code;
            const char* name;
        } kErrors[] = {
            {OFDIUM_OK, "OK"},
            {OFDIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT"},
            {OFDIUM_ERR_IO, "IO"},
            {OFDIUM_ERR_OPEN_PDF, "OPEN_PDF"},
            {OFDIUM_ERR_PASSWORD_REQUIRED, "PASSWORD_REQUIRED"},
            {OFDIUM_ERR_WRONG_PASSWORD, "WRONG_PASSWORD"},
            {OFDIUM_ERR_UNSUPPORTED_INPUT, "UNSUPPORTED_INPUT"},
            {OFDIUM_ERR_UNSUPPORTED_FEATURE, "UNSUPPORTED_FEATURE"},
            {OFDIUM_ERR_CANCELLED, "CANCELLED"},
            {OFDIUM_ERR_BUDGET_EXCEEDED, "BUDGET_EXCEEDED"},
            {OFDIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY"},
            {OFDIUM_ERR_INTERNAL, "INTERNAL"},
        };
        for (const auto& item : kErrors) {
            CHECK(std::strcmp(ofdium_error_string(item.code), item.name) == 0);
        }
    }
    CHECK(sizeof(ofdium_options) == 56);
    CHECK(sizeof(ofdium_callbacks) == 32);
    CHECK(sizeof(ofdium_progress) == 12);

    ofdium_options defaults;
    ofdium_options_init(&defaults);
    CHECK(defaults.struct_size == sizeof(ofdium_options));
    CHECK(defaults.mode == OFDIUM_MODE_AUTO);
    CHECK(defaults.font_policy == OFDIUM_FONT_POLICY_AUTO);
    CHECK(defaults.first_page == 0 && defaults.last_page == 0);
    CHECK(defaults.fallback_dpi == 0 && defaults.fallback_format == OFDIUM_RASTER_PNG);
    CHECK(defaults.jpeg_quality == 0 && defaults.max_ops_per_page == 0 && defaults.max_raster_pixels == 0);
    CHECK(defaults.flags == 0 && defaults.password == nullptr);
    ofdium_options_init(nullptr);
    ofdium_callbacks cb_init;
    ofdium_callbacks_init(&cb_init);
    CHECK(cb_init.struct_size == sizeof(ofdium_callbacks));
    CHECK(cb_init.on_progress == nullptr && cb_init.on_log == nullptr && cb_init.user_data == nullptr);
    ofdium_callbacks_init(nullptr);

    const std::filesystem::path simple = data_dir() / "simple.pdf";
    const std::filesystem::path scan_jpeg = data_dir() / "scan_jpeg.pdf";
    const std::filesystem::path scan_flate = data_dir() / "scan_flate.pdf";
    const std::filesystem::path shading = data_dir() / "shading.pdf";
    const std::filesystem::path encrypted = data_dir() / "encrypted_rc4.pdf";

    // 2) 参数校验。
    {
        const std::string in = acp(simple);
        const std::string out = acp(work / "x.ofd");
        char err[256] = {0};
        CHECK(ofdium_convert_file(nullptr, out.c_str(), nullptr, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_INVALID_ARGUMENT);
        err[0] = '\0';
        CHECK(ofdium_convert_file(in.c_str(), nullptr, nullptr, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(ofdium_convert_file(in.c_str(), out.c_str(), nullptr, nullptr, nullptr, 7) ==
              OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(ofdium_convert_file(in.c_str(), in.c_str(), nullptr, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_INVALID_ARGUMENT);

        ofdium_options opt;
        ofdium_options_init(&opt);
        opt.struct_size = 32;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.struct_size = sizeof(ofdium_options) + 4;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.struct_size = 0;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.mode = static_cast<ofdium_mode>(99);
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.flags = 1;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.fallback_dpi = 50;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.jpeg_quality = 101;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.max_raster_pixels = 999999;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.first_page = 2;
        opt.last_page = 1;
        CHECK(convert(simple, work / "x.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_options_init(&opt);
        opt.font_policy = OFDIUM_FONT_POLICY_PREFER_TEXT;
        const std::filesystem::path text_out = work / "prefer_text.ofd";
        CHECK(convert(simple, text_out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(starts_with_pk(text_out));
        const std::string tr = read_text(report_for(text_out));
        CHECK(tr.find("\"strategy\": \"substituted\"") != std::string::npos);
        CHECK(tr.find("\"FONT_SUBSTITUTED\"") != std::string::npos);

        ofdium_options_init(&opt);
        opt.font_policy = OFDIUM_FONT_POLICY_PREFER_VISUAL;
        const std::filesystem::path visual_out = work / "prefer_visual.ofd";
        CHECK(convert(simple, visual_out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(starts_with_pk(visual_out));
        const std::string vrep = read_text(report_for(visual_out));
        CHECK(vrep.find("\"strategy\": \"outlined\"") != std::string::npos);
        CHECK(vrep.find("\"FONT_OUTLINED\"") != std::string::npos);
        CHECK(vrep.find("\"text\": 0") != std::string::npos);
        ofdium_callbacks cb;
        ofdium_callbacks_init(&cb);
        cb.struct_size = 16;
        CHECK(convert(simple, work / "x.ofd", nullptr, &cb, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_callbacks_init(&cb);
        cb.struct_size = 0;
        CHECK(convert(simple, work / "x.ofd", nullptr, &cb, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        ofdium_callbacks_init(&cb);
        cb.struct_size = sizeof(ofdium_callbacks) + 4;
        CHECK(convert(simple, work / "x.ofd", nullptr, &cb, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);

        // error_message 边界：截断必须 NUL 结尾；size=0 不写入；输出/输入冲突拒绝。
        ofdium_options_init(&opt);
        opt.mode = static_cast<ofdium_mode>(99);
        char tiny_err[8];
        std::memset(tiny_err, 'X', sizeof(tiny_err));
        CHECK(ofdium_convert_file(in.c_str(), out.c_str(), &opt, nullptr, tiny_err, sizeof(tiny_err)) ==
              OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(tiny_err[7] == '\0');
        CHECK(std::strlen(tiny_err) == 7);
        char one_err[1] = {'X'};
        CHECK(ofdium_convert_file(in.c_str(), out.c_str(), &opt, nullptr, one_err, 1) == OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(one_err[0] == '\0');
        char sentinel = 'X';
        CHECK(ofdium_convert_file(in.c_str(), out.c_str(), &opt, nullptr, &sentinel, 0) ==
              OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(sentinel == 'X');
        CHECK(ofdium_convert_file(in.c_str(), out.c_str(), &opt, nullptr, nullptr, 0) == OFDIUM_ERR_INVALID_ARGUMENT);

        // 预算边界：VECTOR_ONLY 超 max_ops_per_page 返回 BUDGET_EXCEEDED，且不提交输出。
        ofdium_options_init(&opt);
        opt.mode = OFDIUM_MODE_VECTOR_ONLY;
        opt.max_ops_per_page = 1;
        const std::filesystem::path budget_out = work / "budget.ofd";
        const std::filesystem::path budget_report = report_for(budget_out);
        CHECK(convert(simple, budget_out, &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_BUDGET_EXCEEDED);
        CHECK(!std::filesystem::exists(budget_out));
        CHECK(read_text(budget_report).find("\"PAGE_BUDGET_EXCEEDED\"") != std::string::npos);

    }

    // 3) 简单矢量文档 AUTO（含报告）。
    {
        ofdium_options opt;
        ofdium_options_init(&opt);
        char err[512] = {0};
        const std::filesystem::path out = work / "simple.ofd";
        const std::filesystem::path report_path = report_for(out);
        CHECK(convert(simple, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(err[0] == '\0');
        CHECK(starts_with_pk(out));
        const std::string r = read_text(report_path);
        CHECK(r.find("\"schema\": \"ofdium.report/1\"") != std::string::npos);
        CHECK(r.find("\"error\": \"OK\"") != std::string::npos);
        CHECK(r.find("\"pages_written\": 2") != std::string::npos);
        CHECK(r.find("\"pages_vector\": 2") != std::string::npos);
        CHECK(r.find("FONT_SYSTEM_REFERENCE") != std::string::npos);
        CHECK(r.find("\"message\": \"\"") != std::string::npos);
    }

    // 4) 扫描件直通（JPEG/Flate）与 RASTER 模式。
    {
        char err[512] = {0};
        for (const auto& scan : {scan_jpeg, scan_flate}) {
            const std::filesystem::path out = work / (scan.stem().string() + ".ofd");
            const std::filesystem::path report = report_for(out);
            ofdium_options opt;
            ofdium_options_init(&opt);
            CHECK(convert(scan, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            CHECK(starts_with_pk(out));
            const std::string r = read_text(report);
            CHECK(r.find("\"scan_page\": true") != std::string::npos);
            CHECK(r.find("\"scan_pages\": 1") != std::string::npos);
        }
        ofdium_options opt;
        ofdium_options_init(&opt);
        opt.mode = OFDIUM_MODE_RASTER;
        opt.fallback_dpi = 100;
        opt.fallback_format = OFDIUM_RASTER_JPEG;
        opt.jpeg_quality = 85;
        const std::filesystem::path out = work / "raster.ofd";
        const std::filesystem::path report = report_for(out);
        CHECK(convert(simple, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        const std::string r = read_text(report);
        CHECK(r.find("\"pages_raster_forced\": 2") != std::string::npos);
        CHECK(r.find("\"mode\": \"raster_forced\"") != std::string::npos);
        CHECK(r.find("\"raster_dpi\": 100") != std::string::npos);

        // 像素预算钳制：300 DPI 超过 1,000,000 像素上限 -> 自动降 DPI 并记录 RASTER_DPI_CLAMPED。
        ofdium_options clamp_opt;
        ofdium_options_init(&clamp_opt);
        clamp_opt.mode = OFDIUM_MODE_RASTER;
        clamp_opt.fallback_dpi = 300;
        clamp_opt.max_raster_pixels = 1000000;
        const std::filesystem::path clamp_out = work / "clamp.ofd";
        const std::filesystem::path clamp_report = report_for(clamp_out);
        CHECK(convert(simple, clamp_out, &clamp_opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        const std::string cr = read_text(clamp_report);
        CHECK(cr.find("RASTER_DPI_CLAMPED") != std::string::npos);
        CHECK(cr.find("\"raster_dpi\": 300") == std::string::npos);
    }

    // 5) AUTO 回退（PATTERN）与 VECTOR_ONLY 报错。
    {
        char err[512] = {0};
        ofdium_options opt;
        ofdium_options_init(&opt);
        const std::filesystem::path out = work / "pattern_auto.ofd";
        const std::filesystem::path report = report_for(out);
        const std::filesystem::path pattern = data_dir() / "pattern_fill.pdf";
        CHECK(convert(pattern, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        const std::string r = read_text(report);
        CHECK(r.find("\"pages_raster_fallback\": 1") != std::string::npos);
        CHECK(r.find("\"mode\": \"raster_fallback\"") != std::string::npos);
        CHECK(r.find("\"PATTERN\": 1") != std::string::npos);
        CHECK(r.find("\"grade\": \"C\"") != std::string::npos);
        CHECK(r.find("\"grade_counts\": { \"A\": 0, \"B\": 0, \"C\": 1, \"D\": 0 }") != std::string::npos);

        ofdium_options vector_opt;
        ofdium_options_init(&vector_opt);
        vector_opt.mode = OFDIUM_MODE_VECTOR_ONLY;
        const std::filesystem::path vout = work / "pattern_vector.ofd";
        const std::filesystem::path vreport = report_for(vout);
        err[0] = '\0';
        CHECK(convert(pattern, vout, &vector_opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_UNSUPPORTED_FEATURE);
        CHECK(std::strstr(err, "PATTERN") != nullptr);
        CHECK(std::strstr(err, "page 1") != nullptr);
        CHECK(!std::filesystem::exists(vout));
        const std::string vr = read_text(vreport);
        CHECK(vr.find("\"error\": \"UNSUPPORTED_FEATURE\"") != std::string::npos);
        CHECK(vr.find("\"PATTERN\"") != std::string::npos);
        CHECK(vr.find("\"grade\": \"D\"") != std::string::npos);
        CHECK(vr.find("\"grade_counts\": { \"A\": 0, \"B\": 0, \"C\": 0, \"D\": 1 }") != std::string::npos);
    }

    // 5.1) 旋转页面/旋转文字/旋转图片走矢量（P2）。
    {
        char err[512] = {0};
        for (const char* name : {"rotated_crop", "rotated_text", "rotated_image"}) {
            const std::filesystem::path in = data_dir() / (std::string(name) + ".pdf");
            const std::filesystem::path out = work / (std::string(name) + ".ofd");
            const std::filesystem::path report = report_for(out);
            ofdium_options opt;
            ofdium_options_init(&opt);
            CHECK(convert(in, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            const std::string r = read_text(report);
            CHECK(r.find("\"pages_vector\": 1") != std::string::npos);
            CHECK(r.find("\"pages_raster_fallback\": 0") != std::string::npos);
            CHECK(r.find("ROTATED_TEXT") == std::string::npos);
            CHECK(r.find("ROTATED_IMAGE") == std::string::npos);
            CHECK(starts_with_pk(out));
        }
    }

    // 5.2) P2：渐变、裁剪、SMask/ImageMask、颜色转换、字体嵌入。
    {
        char err[512] = {0};
        auto convert_expect_vector = [&](const char* name, const std::string& expect_warning) {
            const std::filesystem::path in = data_dir() / (std::string(name) + ".pdf");
            const std::filesystem::path out = work / (std::string(name) + ".ofd");
            const std::filesystem::path report = report_for(out);
            ofdium_options opt;
            ofdium_options_init(&opt);
            CHECK(convert(in, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            const std::string r = read_text(report);
            CHECK(r.find("\"pages_vector\": 1") != std::string::npos);
            CHECK(r.find("\"pages_raster_fallback\": 0") != std::string::npos);
            if (!expect_warning.empty()) {
                CHECK(r.find("\"" + expect_warning + "\"") != std::string::npos);
            }
            CHECK(starts_with_pk(out));
            return r;
        };
        const std::string shade_report = convert_expect_vector("shading", "");
        CHECK(shade_report.find("\"shadings\": 1") != std::string::npos);
        CHECK(shade_report.find("\"grade\": \"A\"") != std::string::npos);
        const std::string radial_report = convert_expect_vector("radial_shading", "");
        CHECK(radial_report.find("\"shadings\": 1") != std::string::npos);
        const std::string radial_ecc_report = convert_expect_vector("radial_shading_eccentric", "");
        CHECK(radial_ecc_report.find("\"shadings\": 1") != std::string::npos);
        CHECK(radial_ecc_report.find("\"grade\": \"A\"") != std::string::npos);
        CHECK(radial_ecc_report.find("SHADING") == std::string::npos);
        const std::string text_clip_report = convert_expect_vector("text_clip", "");
        CHECK(text_clip_report.find("\"clips\": 1") != std::string::npos);
        const std::string stroke_clip_report = convert_expect_vector("stroke_clip", "");
        CHECK(stroke_clip_report.find("\"clips\": 1") != std::string::npos);
        const std::string complex_clip_report = convert_expect_vector("clip_complex", "");
        CHECK(complex_clip_report.find("\"clips\": 3") != std::string::npos);
        convert_expect_vector("image_smask", "IMAGE_REENCODED");
        const std::string stencil_report = convert_expect_vector("image_stencil", "IMAGE_REENCODED");
        CHECK(stencil_report.find("\"grade\": \"A\"") != std::string::npos);
        const std::string cmyk_report = convert_expect_vector("cmyk", "COLOR_CONVERTED");
        CHECK(cmyk_report.find("\"grade\": \"B\"") != std::string::npos);
        const std::string cmyk_image_report = convert_expect_vector("cmyk_image", "COLOR_CONVERTED");
        CHECK(cmyk_image_report.find("\"IMAGE_REENCODED\"") != std::string::npos);
        CHECK(cmyk_image_report.find("\"grade\": \"B\"") != std::string::npos);
        const std::string cmyk_jpeg_report = convert_expect_vector("cmyk_jpeg", "COLOR_CONVERTED");
        CHECK(cmyk_jpeg_report.find("\"IMAGE_REENCODED\"") != std::string::npos);
        CHECK(cmyk_jpeg_report.find("\"grade\": \"B\"") != std::string::npos);
        CHECK(cmyk_jpeg_report.find("IMAGE_DECODE_FALLBACK") == std::string::npos);
        const std::string indexed_report = convert_expect_vector("indexed_image", "COLOR_CONVERTED");
        CHECK(indexed_report.find("\"grade\": \"B\"") != std::string::npos);
        const std::string font_report = convert_expect_vector("embedded_font", "");
        CHECK(font_report.find("\"strategy\": \"embedded\"") != std::string::npos);
        CHECK(font_report.find("\"subset\": true") != std::string::npos);
        CHECK(font_report.find("\"FONT_SYSTEM_REFERENCE\"") == std::string::npos);
        CHECK(font_report.find("\"warnings\": []") != std::string::npos);
        CHECK(std::filesystem::file_size(work / "embedded_font.ofd") < 150000);

        // 显式回退夹具：AUTO 整页光栅回退（报告 C 级）与 VECTOR_ONLY 原因码/诊断（报告 D 级）。
        auto expect_auto_fallback = [&](const char* name, const char* reason) {
            const std::filesystem::path in = data_dir() / (std::string(name) + ".pdf");
            const std::filesystem::path out = work / (std::string(name) + "_auto.ofd");
            const std::filesystem::path report = report_for(out);
            ofdium_options opt;
            ofdium_options_init(&opt);
            CHECK(convert(in, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            const std::string r = read_text(report);
            CHECK(r.find("\"pages_raster_fallback\": 1") != std::string::npos);
            CHECK(r.find("\"mode\": \"raster_fallback\"") != std::string::npos);
            CHECK(r.find("\"grade\": \"C\"") != std::string::npos);
            CHECK(r.find("\"" + std::string(reason) + "\": 1") != std::string::npos);
            CHECK(starts_with_pk(out));

            ofdium_options vopt;
            ofdium_options_init(&vopt);
            vopt.mode = OFDIUM_MODE_VECTOR_ONLY;
            const std::filesystem::path vout = work / (std::string(name) + "_vector.ofd");
            const std::filesystem::path vreport = report_for(vout);
            err[0] = '\0';
            CHECK(convert(in, vout, &vopt, nullptr, err, sizeof(err)) == OFDIUM_ERR_UNSUPPORTED_FEATURE);
            CHECK(std::strstr(err, reason) != nullptr);
            CHECK(std::strstr(err, "page 1") != nullptr);
            CHECK(!std::filesystem::exists(vout));
            const std::string vr = read_text(vreport);
            CHECK(vr.find("\"error\": \"UNSUPPORTED_FEATURE\"") != std::string::npos);
            CHECK(vr.find("\"" + std::string(reason) + "\"") != std::string::npos);
            CHECK(vr.find("\"grade\": \"D\"") != std::string::npos);
        };
        expect_auto_fallback("clip_degenerate", "COMPLEX_CLIP");
        expect_auto_fallback("stroke_shading_clip", "STROKE_CLIP");
        expect_auto_fallback("group_softmask", "SOFT_MASK");
    }

    // 5.3) P3：OpenType/CFF 嵌入、字体策略、Type3、Unicode 映射与竖排。
    {
        char err[512] = {0};
        auto convert_font_case = [&](const char* name, ofdium_font_policy policy,
                                     const std::string& out_name) -> std::string {
            const std::filesystem::path in = data_dir() / (std::string(name) + ".pdf");
            const std::filesystem::path out = work / out_name;
            ofdium_options opt;
            ofdium_options_init(&opt);
            opt.font_policy = policy;
            CHECK(convert(in, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            CHECK(starts_with_pk(out));
            return read_text(report_for(out));
        };

        const std::string cff_otf = convert_font_case("cff_opentype", OFDIUM_FONT_POLICY_AUTO, "cff_otf.ofd");
        CHECK(cff_otf.find("\"strategy\": \"embedded\"") != std::string::npos);
        CHECK(cff_otf.find("\"subset\": true") != std::string::npos);
        CHECK(cff_otf.find("\"name\": \"NotoSans-Regular\"") != std::string::npos);
        CHECK(cff_otf.find("FONT_SYSTEM_REFERENCE") == std::string::npos);
        CHECK(std::filesystem::file_size(work / "cff_otf.ofd") < 120000);

        const std::string cff_raw_auto = convert_font_case("cff_raw", OFDIUM_FONT_POLICY_AUTO, "cff_raw_auto.ofd");
        CHECK(cff_raw_auto.find("\"strategy\": \"system_reference\"") != std::string::npos);
        CHECK(cff_raw_auto.find("FONT_PROGRAM_UNUSABLE") != std::string::npos);

        const std::string cff_raw_text =
            convert_font_case("cff_raw", OFDIUM_FONT_POLICY_PREFER_TEXT, "cff_raw_text.ofd");
        CHECK(cff_raw_text.find("\"strategy\": \"substituted\"") != std::string::npos);
        CHECK(cff_raw_text.find("FONT_SUBSTITUTED") != std::string::npos);

        const std::string cjk_text =
            convert_font_case("cjk_substitute", OFDIUM_FONT_POLICY_PREFER_TEXT, "cjk_text.ofd");
        CHECK(cjk_text.find("\"name\": \"SourceHanSerifSC-Regular\"") != std::string::npos);
        CHECK(cjk_text.find("\"strategy\": \"substituted\"") != std::string::npos);
        CHECK(cjk_text.find("\"subset\": true") != std::string::npos);
        CHECK(std::filesystem::file_size(work / "cjk_text.ofd") < 12000000);  // 整字体约 18 MB

        const std::string unmapped = convert_font_case("unmapped_unicode", OFDIUM_FONT_POLICY_AUTO, "unmapped.ofd");
        CHECK(unmapped.find("UNICODE_UNMAPPED") != std::string::npos);
        CHECK(unmapped.find("FONT_OUTLINED") != std::string::npos);
        CHECK(unmapped.find("\"strategy\": \"outlined\"") != std::string::npos);
        CHECK(unmapped.find("\"text\": 0") != std::string::npos);

        const std::string vertical = convert_font_case("vertical_text", OFDIUM_FONT_POLICY_AUTO, "vertical.ofd");
        CHECK(vertical.find("VERTICAL_TEXT") == std::string::npos);
        CHECK(vertical.find("\"text\": 1") != std::string::npos);

        ofdium_options topt;
        ofdium_options_init(&topt);
        const std::filesystem::path type3_in = data_dir() / "type3.pdf";
        const std::filesystem::path type3_out = work / "type3_auto.ofd";
        CHECK(convert(type3_in, type3_out, &topt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        const std::string type3_report = read_text(report_for(type3_out));
        CHECK(type3_report.find("TYPE3_FONT") != std::string::npos);
        CHECK(type3_report.find("\"mode\": \"raster_fallback\"") != std::string::npos);
    }

    // 5.4) P5：元数据、书签、链接注释与页范围重映射。
    {
        char err[512] = {0};
        const std::filesystem::path in = data_dir() / "structure.pdf";
        const std::filesystem::path out = work / "structure.ofd";
        ofdium_options opt;
        ofdium_options_init(&opt);
        CHECK(convert(in, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(starts_with_pk(out));
        CHECK(std::filesystem::exists(report_for(out)));
        const std::string report = read_text(report_for(out));
        CHECK(report.find("\"pages_total\": 2") != std::string::npos);
        CHECK(report.find("\"pages_vector\": 2") != std::string::npos);

        // 仅输出第 2 页：内部跳转到第 1 页的链接被丢弃，输出仍合法生成。
        ofdium_options_init(&opt);
        opt.first_page = 2;
        opt.last_page = 2;
        const std::filesystem::path range_out = work / "structure_p2.ofd";
        CHECK(convert(in, range_out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(read_text(report_for(range_out)).find("\"selected_pages\": 1") != std::string::npos);
    }

    // 6) 页范围、密码、IO/OPEN_PDF。
    {
        char err[512] = {0};
        ofdium_options opt;
        ofdium_options_init(&opt);
        opt.first_page = 2;
        opt.last_page = 2;
        const std::filesystem::path out = work / "range.ofd";
        const std::filesystem::path report = report_for(out);
        CHECK(convert(simple, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        const std::string r = read_text(report);
        CHECK(r.find("\"selected_pages\": 1") != std::string::npos);
        CHECK(r.find("\"source_page\": 2") != std::string::npos);
        CHECK(r.find("\"pages_written\": 1") != std::string::npos);

        ofdium_options_init(&opt);
        opt.first_page = 5;
        CHECK(convert(simple, work / "bad_range.ofd", &opt, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(!std::filesystem::exists(work / "bad_range.ofd"));

        ofdium_options_init(&opt);
        CHECK(convert(encrypted, work / "enc.ofd", &opt, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_PASSWORD_REQUIRED);
        std::string wrong = "bad";
        opt.password = wrong.c_str();
        CHECK(convert(encrypted, work / "enc.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_WRONG_PASSWORD);
        opt.password = "\xFF\xFE";
        CHECK(convert(encrypted, work / "enc.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        std::string good = "test123";
        opt.password = good.c_str();
        const std::filesystem::path enc_out = work / "enc.ofd";
        CHECK(convert(encrypted, enc_out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(read_text(report_for(enc_out)).find("\"encrypted\": true") != std::string::npos);

        CHECK(convert(work / "no_such_file.pdf", work / "no.out", nullptr, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_IO);
        const std::filesystem::path not_pdf = work / "not_pdf.bin";
        write_text(not_pdf, "this is not a pdf");
        CHECK(convert(not_pdf, work / "not_pdf.ofd", nullptr, nullptr, err, sizeof(err)) ==
              OFDIUM_ERR_OPEN_PDF);
    }

    // 7) 中文窄字符路径（CP_ACP）。
    {
        const std::filesystem::path dir = work / L"中文目錄";
        std::filesystem::create_directories(dir);
        const std::filesystem::path in = dir / L"輸入檔案.pdf";
        const std::filesystem::path out = dir / L"輸出檔案.ofd";
        const std::filesystem::path report = report_for(out);
        std::filesystem::copy_file(simple, in, std::filesystem::copy_options::overwrite_existing);
        ofdium_options opt;
        ofdium_options_init(&opt);
        char err[512] = {0};
        CHECK(convert(in, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(starts_with_pk(out));
        CHECK(std::filesystem::exists(report));
    }

    // 8) 报告固定写到输出 OFD 同目录（<ofd_path>.report.json）。
    {
        ofdium_options opt;
        ofdium_options_init(&opt);
        char err[512] = {0};
        const std::filesystem::path out = work / "auto_report.ofd";
        CHECK(convert(simple, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(starts_with_pk(out));
        const std::filesystem::path sidecar = report_for(out);
        CHECK(std::filesystem::exists(sidecar));
        CHECK(read_text(sidecar).find("\"schema\": \"ofdium.report/1\"") != std::string::npos);
    }

    // 9) 取消、原子性（已有目标文件不被破坏）与无临时残留。
    {
        const std::filesystem::path out = work / "cancel.ofd";
        write_text(out, "OLD-CONTENT");
        CancelState state;
        ofdium_callbacks cb;
        ofdium_callbacks_init(&cb);
        cb.on_progress = progress_cb;
        cb.user_data = &state;
        state.cancel_stage = static_cast<int>(OFDIUM_STAGE_CONVERTING);
        const std::filesystem::path report = report_for(out);
        ofdium_options opt;
        ofdium_options_init(&opt);
        char err[512] = {0};
        CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_ERR_CANCELLED);
        CHECK(!state.progress_after_cancel);
        CHECK(!state.bad_progress);
        CHECK(read_text(out) == "OLD-CONTENT");
        const std::string r = read_text(report);
        CHECK(r.find("\"error\": \"CANCELLED\"") != std::string::npos);

        // 每个阶段取消均不得提交输出。
        for (ofdium_stage stage : {OFDIUM_STAGE_OPENING, OFDIUM_STAGE_ANALYZING, OFDIUM_STAGE_FINALIZING}) {
            CancelState stage_state;
            stage_state.cancel_stage = static_cast<int>(stage);
            ofdium_callbacks scb;
            ofdium_callbacks_init(&scb);
            scb.on_progress = progress_cb;
            scb.user_data = &stage_state;
            const std::filesystem::path fresh = work / ("cancel_stage_" + std::to_string(static_cast<int>(stage)) + ".ofd");
            CHECK(convert(simple, fresh, nullptr, &scb, err, sizeof(err)) == OFDIUM_ERR_CANCELLED);
            CHECK(!std::filesystem::exists(fresh));
            CHECK(!stage_state.progress_after_cancel);
            CHECK(!stage_state.bad_progress);
        }

        // user_data 为 NULL、仅注册部分回调时也必须安全。
        g_null_progress_calls = 0;
        ofdium_callbacks null_cb;
        ofdium_callbacks_init(&null_cb);
        null_cb.on_progress = null_progress_cb;
        null_cb.on_log = null_log_cb;
        null_cb.user_data = nullptr;
        CHECK(convert(simple, work / "null_user.ofd", nullptr, &null_cb, err, sizeof(err)) == OFDIUM_OK);
        CHECK(g_null_progress_calls > 0);
        CHECK(starts_with_pk(work / "null_user.ofd"));

        // 目录中不存在 .tmp 残留。
        int tmp_count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(work)) {
            if (entry.path().extension() == ".tmp") tmp_count++;
        }
        CHECK(tmp_count == 0);
    }

    // 10) 确定性：同一输入与选项两次输出字节、报告一致；失败前已有目标文件保持原内容。
    {
        const std::filesystem::path det1 = work / "det1.ofd";
        const std::filesystem::path det2 = work / "det2.ofd";
        const std::filesystem::path r1 = report_for(det1);
        const std::filesystem::path r2 = report_for(det2);
        ofdium_options opt;
        ofdium_options_init(&opt);
        char err[512] = {0};
        CHECK(convert(simple, det1, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(convert(simple, det2, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(read_bytes(det1) == read_bytes(det2));
        CHECK(read_text(r1) == read_text(r2));

        // VECTOR_ONLY 失败时已有目标文件保持不变。
        const std::filesystem::path existing = work / "keep_existing.ofd";
        write_text(existing, "KEEP-ME");
        ofdium_options vopt;
        ofdium_options_init(&vopt);
        vopt.mode = OFDIUM_MODE_VECTOR_ONLY;
        const std::filesystem::path pattern = data_dir() / "pattern_fill.pdf";
        CHECK(convert(pattern, existing, &vopt, nullptr, err, sizeof(err)) == OFDIUM_ERR_UNSUPPORTED_FEATURE);
        CHECK(read_text(existing) == "KEEP-ME");
    }

    // 11) S01：输入/输出/报告路径冲突（Windows 规范化与文件别名），OPENING 取消不得覆盖输入。
    {
        const std::filesystem::path dir = work / "s01_alias";
        std::filesystem::create_directories(dir, ec);
        ofdium_options opt;
        ofdium_options_init(&opt);
        char err[512] = {0};
        auto expect_conflict = [&](const std::string& in_s, const std::string& out_s, const char* what) -> bool {
            err[0] = '\0';
            const ofdium_error_code rc = ofdium_convert_file(in_s.c_str(), out_s.c_str(), &opt, nullptr, err,
                                                             sizeof(err));
            if (rc != OFDIUM_ERR_INVALID_ARGUMENT) {
                std::fprintf(stderr, "S01 conflict case '%s' rc=%d\n", what, static_cast<int>(rc));
                return false;
            }
            return true;
        };

        const std::filesystem::path alias_in = dir / "alias_in.pdf";
        std::filesystem::copy_file(simple, alias_in, std::filesystem::copy_options::overwrite_existing);
        const std::string alias_in_acp = acp(alias_in);

        // 大小写、尾部空格/点、正反斜杠、含 .. 的相对写法都指向同一输入文件。
        CHECK(expect_conflict(alias_in_acp, acp(dir / "ALIAS_IN.PDF"), "case"));
        CHECK(expect_conflict(alias_in_acp, alias_in_acp + " ", "trailing-space"));
        CHECK(expect_conflict(alias_in_acp, alias_in_acp + ".", "trailing-dot"));
        std::string fwd = alias_in_acp;
        for (char& ch : fwd) {
            if (ch == '\\') ch = '/';
        }
        CHECK(expect_conflict(alias_in_acp, fwd, "forward-slash"));
        CHECK(expect_conflict(alias_in_acp, acp(dir) + "\\..\\s01_alias\\alias_in.pdf", "dotdot"));

        // 报告路径（<ofd_path>.report.json）与输入同一路径：参数期即拒绝，输入内容不被报告覆盖。
        const std::filesystem::path report_in = dir / "report_clash.ofd.report.json";
        const std::filesystem::path report_out = dir / "report_clash.ofd";
        std::filesystem::copy_file(simple, report_in, std::filesystem::copy_options::overwrite_existing);
        const std::vector<uint8_t> report_in_before = read_bytes(report_in);
        CHECK(expect_conflict(acp(report_in), acp(report_out), "report==input"));
        CHECK(read_bytes(report_in) == report_in_before);
        CHECK(!std::filesystem::exists(report_out));

        // OPENING 取消也必须先被冲突检查拒绝：不得回调 progress、不得写报告覆盖输入。
        CancelState opening_state;
        opening_state.cancel_stage = static_cast<int>(OFDIUM_STAGE_OPENING);
        ofdium_callbacks opening_cb;
        ofdium_callbacks_init(&opening_cb);
        opening_cb.on_progress = progress_cb;
        opening_cb.user_data = &opening_state;
        err[0] = '\0';
        CHECK(ofdium_convert_file(acp(report_in).c_str(), acp(report_out).c_str(), &opt, &opening_cb, err,
                                  sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
        CHECK(opening_state.progress_calls == 0);
        CHECK(!opening_state.cancelled);
        CHECK(read_bytes(report_in) == report_in_before);

        // NTFS 硬链接：输出是输入的另一个名字；OPENING 取消路径也不得覆盖输入。
        const std::filesystem::path hl_in = dir / "hl_in.pdf";
        const std::filesystem::path hl_out = dir / "hl_out.ofd";
        std::filesystem::copy_file(simple, hl_in, std::filesystem::copy_options::overwrite_existing);
        if (CreateHardLinkW(hl_out.c_str(), hl_in.c_str(), nullptr)) {
            const std::vector<uint8_t> hl_before = read_bytes(hl_in);
            CHECK(expect_conflict(acp(hl_in), acp(hl_out), "hardlink-io"));
            CHECK(read_bytes(hl_in) == hl_before);
            CHECK(!std::filesystem::exists(report_for(hl_out)));

            // 报告路径硬链接到输入：同样拒绝，且不写报告。
            const std::filesystem::path hr_in = dir / "hr_in.pdf";
            const std::filesystem::path hr_out = dir / "hr_out.ofd";
            std::filesystem::copy_file(simple, hr_in, std::filesystem::copy_options::overwrite_existing);
            if (CreateHardLinkW(report_for(hr_out).c_str(), hr_in.c_str(), nullptr)) {
                const std::vector<uint8_t> hr_before = read_bytes(hr_in);
                err[0] = '\0';
                CHECK(ofdium_convert_file(acp(hr_in).c_str(), acp(hr_out).c_str(), &opt, &opening_cb, err,
                                          sizeof(err)) == OFDIUM_ERR_INVALID_ARGUMENT);
                CHECK(opening_state.progress_calls == 0);
                CHECK(read_bytes(hr_in) == hr_before);
            }
        }

        // 报告路径硬链接到输出：拒绝且输出目标保持原内容。
        const std::filesystem::path out2 = dir / "out_report_link.ofd";
        write_text(out2, "OUT-KEEP");
        const std::filesystem::path out2_report = report_for(out2);
        if (CreateHardLinkW(out2_report.c_str(), out2.c_str(), nullptr)) {
            CHECK(ofdium_convert_file(acp(simple).c_str(), acp(out2).c_str(), &opt, nullptr, err, sizeof(err)) ==
                  OFDIUM_ERR_INVALID_ARGUMENT);
            CHECK(read_text(out2) == "OUT-KEEP");
            CHECK(read_text(out2_report) == "OUT-KEEP");
        }

        // 8.3 短名别名（卷启用短名生成时）。
        const std::filesystem::path long_in = dir / "long_input_file_name_alias_check.pdf";
        std::filesystem::copy_file(simple, long_in, std::filesystem::copy_options::overwrite_existing);
        wchar_t short_buf[MAX_PATH] = {};
        const DWORD short_len = GetShortPathNameW(long_in.c_str(), short_buf, MAX_PATH);
        if (short_len > 0 && short_len < MAX_PATH && std::wstring(short_buf) != long_in.wstring()) {
            CHECK(expect_conflict(acp(long_in), acp(std::filesystem::path(short_buf)), "short-name"));
        }

        // 真正不同的输出路径仍可正常转换（确保冲突检查未误报）。
        CHECK(convert(alias_in, dir / "ok_out.ofd", &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
        CHECK(starts_with_pk(dir / "ok_out.ofd"));
        CHECK(std::filesystem::exists(report_for(dir / "ok_out.ofd")));
    }

    // 12) S08：ABI 错误信息写入 NUL 结尾、按缓冲大小截断且保持合法 UTF-8。
    {
        ofdium_options bad;
        ofdium_options_init(&bad);
        bad.mode = static_cast<ofdium_mode>(99);
        const std::string in_s = acp(simple);
        const std::string out_s = acp(work / "s08_truncate.ofd");
        const std::string full = "options.mode is invalid";
        char buf[64];
        for (size_t cap = 1; cap <= 32; ++cap) {
            std::memset(buf, 'X', sizeof(buf));
            buf[cap] = 'Y';  // 哨兵：不得越界写
            CHECK(ofdium_convert_file(in_s.c_str(), out_s.c_str(), &bad, nullptr, buf, cap) ==
                  OFDIUM_ERR_INVALID_ARGUMENT);
            CHECK(buf[cap] == 'Y');
            CHECK(std::memchr(buf, '\0', cap) != nullptr);  // 保证在缓冲范围内 NUL 结尾
            const std::string text(buf);
            CHECK(text.size() <= cap - 1);
            CHECK(is_valid_utf8(text));
            if (cap - 1 >= full.size()) CHECK(text == full);
            else CHECK(text.size() <= cap - 1);
        }
        // 成功时清空调用方缓冲。
        ofdium_options good;
        ofdium_options_init(&good);
        char ok_buf[16];
        std::memset(ok_buf, 'Z', sizeof(ok_buf));
        CHECK(convert(simple, work / "s08_ok.ofd", &good, nullptr, ok_buf, sizeof(ok_buf)) == OFDIUM_OK);
        CHECK(ok_buf[0] == '\0');
    }

    std::filesystem::remove_all(work, ec);
    if (g_failures != 0) {
        std::fprintf(stderr, "%d ABI check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("ABI integration tests passed\n");
    return 0;
}
