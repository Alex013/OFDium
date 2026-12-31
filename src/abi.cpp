#include <ofdium/ofdium.h>

#include "pipeline.h"
#include "platform.h"

#include <cstddef>
#include <cstring>
#include <exception>
#include <new>
#include <string>

// ABI v1 布局冻结断言（Windows x64 MSVC/Clang-cl；枚举按 4 字节）。
// MSVC 的 offsetof 宏展开含 reinterpret_cast，clang-cl 下需用内建形式。
#if defined(__clang__)
#    define OFDIUM_OFFSETOF(type, member) __builtin_offsetof(type, member)
#else
#    define OFDIUM_OFFSETOF(type, member) offsetof(type, member)
#endif
static_assert(sizeof(ofdium::ofdium_options) == 64, "ofdium_options size must be 64");
static_assert(sizeof(ofdium::ofdium_callbacks) == 32, "ofdium_callbacks size must be 32");
static_assert(sizeof(ofdium::ofdium_progress) == 12, "ofdium_progress size must be 12");
static_assert(sizeof(ofdium::ofdium_mode) == 4, "enum size must be 4");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, mode) == 4, "options.mode offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, font_policy) == 8, "options.font_policy offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, first_page) == 12, "options.first_page offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, last_page) == 16, "options.last_page offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, fallback_dpi) == 20, "options.fallback_dpi offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, fallback_format) == 24, "options.fallback_format offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, jpeg_quality) == 28, "options.jpeg_quality offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, max_ops_per_page) == 32, "options.max_ops_per_page offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, flags) == 36, "options.flags offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, max_raster_pixels) == 40, "options.max_raster_pixels offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, password) == 48, "options.password offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_options, report_path) == 56, "options.report_path offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_callbacks, on_progress) == 8, "callbacks.on_progress offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_callbacks, on_log) == 16, "callbacks.on_log offset");
static_assert(OFDIUM_OFFSETOF(ofdium::ofdium_callbacks, user_data) == 24, "callbacks.user_data offset");
#undef OFDIUM_OFFSETOF

namespace ofdium {

namespace {

void set_error(char* error_message, size_t error_message_size, const std::string& message)
{
    if (error_message == nullptr || error_message_size == 0) {
        return;
    }
    const size_t copy_len = message.size() < error_message_size - 1 ? message.size() : error_message_size - 1;
    if (copy_len > 0) {
        std::memcpy(error_message, message.data(), copy_len);
    }
    error_message[copy_len] = '\0';
}

bool is_valid_utf8(const std::string& s)
{
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        int n = 0;
        if (c >= 0xC2 && c <= 0xDF) n = 2;
        else if (c >= 0xE0 && c <= 0xEF) n = 3;
        else if (c >= 0xF0 && c <= 0xF4) n = 4;
        else return false;
        if (i + static_cast<size_t>(n) > s.size()) return false;
        for (int k = 1; k < n; ++k) {
            if ((static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) return false;
        }
        // 简单拒绝过长编码与非法代理项范围。
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        if (n == 3) {
            if (c == 0xE0 && c1 < 0xA0) return false;
            if (c == 0xED && c1 >= 0xA0) return false;
        }
        if (n == 4) {
            if (c == 0xF0 && c1 < 0x90) return false;
            if (c == 0xF4 && c1 >= 0x90) return false;
        }
        i += static_cast<size_t>(n);
    }
    return true;
}

const char* error_string_value(ofdium_error_code code)
{
    switch (code) {
        case OFDIUM_OK: return "OK";
        case OFDIUM_ERR_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case OFDIUM_ERR_IO: return "IO";
        case OFDIUM_ERR_OPEN_PDF: return "OPEN_PDF";
        case OFDIUM_ERR_PASSWORD_REQUIRED: return "PASSWORD_REQUIRED";
        case OFDIUM_ERR_WRONG_PASSWORD: return "WRONG_PASSWORD";
        case OFDIUM_ERR_UNSUPPORTED_INPUT: return "UNSUPPORTED_INPUT";
        case OFDIUM_ERR_UNSUPPORTED_FEATURE: return "UNSUPPORTED_FEATURE";
        case OFDIUM_ERR_CANCELLED: return "CANCELLED";
        case OFDIUM_ERR_BUDGET_EXCEEDED: return "BUDGET_EXCEEDED";
        case OFDIUM_ERR_OUT_OF_MEMORY: return "OUT_OF_MEMORY";
        case OFDIUM_ERR_INTERNAL: return "INTERNAL";
        default: return "UNKNOWN";
    }
}

}  // namespace

extern "C" {

OFDIUM_API void OFDIUM_CALL ofdium_options_init(ofdium_options* options)
{
    if (options == nullptr) return;
    std::memset(options, 0, sizeof(*options));
    options->struct_size = static_cast<uint32_t>(sizeof(ofdium_options));
    options->mode = OFDIUM_MODE_AUTO;
    options->font_policy = OFDIUM_FONT_POLICY_AUTO;
    options->fallback_format = OFDIUM_RASTER_PNG;
}

OFDIUM_API void OFDIUM_CALL ofdium_callbacks_init(ofdium_callbacks* callbacks)
{
    if (callbacks == nullptr) return;
    std::memset(callbacks, 0, sizeof(*callbacks));
    callbacks->struct_size = static_cast<uint32_t>(sizeof(ofdium_callbacks));
}

OFDIUM_API uint32_t OFDIUM_CALL ofdium_abi_version(void)
{
    return OFDIUM_ABI_VERSION;
}

OFDIUM_API const char* OFDIUM_CALL ofdium_version_string(void)
{
    return OFDIUM_VERSION_STRING;
}

OFDIUM_API const char* OFDIUM_CALL ofdium_error_string(ofdium_error_code error_code)
{
    return error_string_value(error_code);
}

OFDIUM_API ofdium_error_code OFDIUM_CALL ofdium_convert_file(const char* pdf_path, const char* ofd_path,
                                                             const ofdium_options* options,
                                                             const ofdium_callbacks* callbacks,
                                                             char* error_message, size_t error_message_size)
{
    try {
        // 1) error_message 参数一致性（无法安全写错误信息的场景直接返回）。
        if (error_message == nullptr && error_message_size != 0) {
            return OFDIUM_ERR_INVALID_ARGUMENT;
        }
        if (error_message != nullptr && error_message_size > 0) {
            error_message[0] = '\0';
        }
        const auto fail = [&](ofdium_error_code code, const std::string& msg) -> ofdium_error_code {
            set_error(error_message, error_message_size, msg);
            return code;
        };

        pipeline::ConvertOptions opts;

        // 2) options 校验与解析默认值。
        if (options != nullptr) {
            if (options->struct_size != sizeof(ofdium_options)) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT,
                            "options.struct_size must equal sizeof(ofdium_options)");
            }
            if (options->mode != OFDIUM_MODE_AUTO && options->mode != OFDIUM_MODE_VECTOR_ONLY &&
                options->mode != OFDIUM_MODE_RASTER) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.mode is invalid");
            }
            if (options->font_policy != OFDIUM_FONT_POLICY_AUTO &&
                options->font_policy != OFDIUM_FONT_POLICY_PREFER_TEXT &&
                options->font_policy != OFDIUM_FONT_POLICY_PREFER_VISUAL) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.font_policy is invalid");
            }
            if (options->first_page != 0 && options->last_page != 0 && options->first_page > options->last_page) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.first_page must not exceed options.last_page");
            }
            if (options->fallback_dpi != 0 && (options->fallback_dpi < 72 || options->fallback_dpi > 1200)) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.fallback_dpi must be 0 or in 72..1200");
            }
            if (options->fallback_format != OFDIUM_RASTER_PNG && options->fallback_format != OFDIUM_RASTER_JPEG) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.fallback_format is invalid");
            }
            if (options->jpeg_quality != 0 && (options->jpeg_quality < 1 || options->jpeg_quality > 100)) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.jpeg_quality must be 0 or in 1..100");
            }
            if (options->flags != 0) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.flags must be 0");
            }
            if (options->max_raster_pixels != 0 && options->max_raster_pixels < 1000000ULL) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.max_raster_pixels must be 0 or >= 1000000");
            }
            opts.mode = options->mode;
            opts.font_policy = options->font_policy;
            opts.first_page = options->first_page;
            opts.last_page = options->last_page;
            opts.fallback_dpi = options->fallback_dpi == 0 ? 300u : options->fallback_dpi;
            opts.fallback_format = options->fallback_format;
            opts.jpeg_quality = options->jpeg_quality == 0 ? 90u : options->jpeg_quality;
            opts.max_ops_per_page = options->max_ops_per_page == 0 ? 2000000u : options->max_ops_per_page;
            opts.max_raster_pixels = options->max_raster_pixels == 0 ? 64000000ULL : options->max_raster_pixels;

            if (options->password != nullptr) {
                opts.password = options->password;
                opts.has_password = true;
                if (!is_valid_utf8(opts.password)) {
                    return fail(OFDIUM_ERR_INVALID_ARGUMENT, "options.password is not valid UTF-8");
                }
            }
            if (options->report_path != nullptr) {
                if (!platform::acp_to_wide(options->report_path, opts.report_path)) {
                    return fail(OFDIUM_ERR_INVALID_ARGUMENT,
                                "options.report_path is empty or invalid in the system ANSI code page");
                }
                opts.has_report_path = true;
            }
        }
        else {
            opts.fallback_dpi = 300;
            opts.jpeg_quality = 90;
            opts.max_ops_per_page = 2000000;
            opts.max_raster_pixels = 64000000ULL;
        }

        // 3) callbacks 校验。
        pipeline::CallbackSink sink;
        if (callbacks != nullptr) {
            if (callbacks->struct_size != sizeof(ofdium_callbacks)) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT,
                            "callbacks.struct_size must equal sizeof(ofdium_callbacks)");
            }
            sink.on_progress = callbacks->on_progress;
            sink.on_log = callbacks->on_log;
            sink.user_data = callbacks->user_data;
        }

        // 4) 输入/输出路径与冲突检查。
        if (pdf_path == nullptr || *pdf_path == '\0') {
            return fail(OFDIUM_ERR_INVALID_ARGUMENT, "pdf_path must not be null or empty");
        }
        if (ofd_path == nullptr || *ofd_path == '\0') {
            return fail(OFDIUM_ERR_INVALID_ARGUMENT, "ofd_path must not be null or empty");
        }
        if (!platform::acp_to_wide(pdf_path, opts.pdf_path)) {
            return fail(OFDIUM_ERR_INVALID_ARGUMENT, "pdf_path is invalid in the system ANSI code page");
        }
        if (!platform::acp_to_wide(ofd_path, opts.ofd_path)) {
            return fail(OFDIUM_ERR_INVALID_ARGUMENT, "ofd_path is invalid in the system ANSI code page");
        }
        if (platform::same_lexical_path(opts.pdf_path, opts.ofd_path)) {
            return fail(OFDIUM_ERR_INVALID_ARGUMENT, "pdf_path and ofd_path must refer to different files");
        }
        if (opts.has_report_path) {
            if (platform::same_lexical_path(opts.report_path, opts.ofd_path)) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "report_path must differ from ofd_path");
            }
            if (platform::same_lexical_path(opts.report_path, opts.pdf_path)) {
                return fail(OFDIUM_ERR_INVALID_ARGUMENT, "report_path must differ from pdf_path");
            }
        }

        // 5) P1 尚未实现的可选策略（枚举已冻结，返回明确错误）。
        if (opts.font_policy != OFDIUM_FONT_POLICY_AUTO) {
            return fail(OFDIUM_ERR_UNSUPPORTED_FEATURE,
                        "font_policy PREFER_TEXT/PREFER_VISUAL is not implemented in this version");
        }

        std::string message;
        const ofdium_error_code rc = pipeline::convert_file(opts, sink, message);
        if (rc == OFDIUM_OK) {
            if (error_message != nullptr && error_message_size > 0) {
                error_message[0] = '\0';
            }
        }
        else {
            set_error(error_message, error_message_size, message.empty() ? "conversion failed" : message);
        }
        return rc;
    }
    catch (const std::bad_alloc&) {
        set_error(error_message, error_message_size, "out of memory");
        return OFDIUM_ERR_OUT_OF_MEMORY;
    }
    catch (const std::exception& e) {
        set_error(error_message, error_message_size, std::string("internal error: ") + e.what());
        return OFDIUM_ERR_INTERNAL;
    }
    catch (...) {
        set_error(error_message, error_message_size, "internal error");
        return OFDIUM_ERR_INTERNAL;
    }
}

}  // extern "C"

}  // namespace ofdium
