#include <ofdium/ofdium.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string_view>

using namespace ofdium;

namespace {

// CLI 层校验范围与库契约（docs/05-dll-api-design.md）保持一致：
// 0 在库里表示“默认/未指定”，CLI 只接受显式合法值，静默默认通过不传选项实现。
constexpr uint32_t kMinDpi = 72;
constexpr uint32_t kMaxDpi = 1200;
constexpr uint32_t kMinQuality = 1;
constexpr uint32_t kMaxQuality = 100;
constexpr uint32_t kMinPage = 1;
constexpr uint32_t kMaxPage = 0xFFFFFFFFu;
constexpr size_t kMaxEchoChars = 80;

// 限制回显长度，避免异常长参数淹没错误信息。
std::string_view clipped(std::string_view value)
{
    return value.size() > kMaxEchoChars ? value.substr(0, kMaxEchoChars) : value;
}

int echo_len(std::string_view value)
{
    return static_cast<int>(value.size());
}

void print_usage()
{
    std::fputs(
        "usage: ofdium-cli <input.pdf> <output.ofd> [options]\n"
        "       ofdium-cli --help | --version\n"
        "\n"
        "converts a PDF file to OFD and writes the sidecar report <output.ofd>.report.json\n"
        "\n"
        "options:\n"
        "  --mode auto|vector-only|raster              conversion mode (alias: vector_only; default: auto)\n"
        "  --font-policy auto|prefer-text|prefer-visual\n"
        "                                              font policy (aliases: prefer_text, prefer_visual; default: auto)\n"
        "  --dpi N               fallback/RASTER DPI, integer 72..1200 (default: 300)\n"
        "  --format png|jpeg     raster image format (alias: jpg; default: png)\n"
        "  --quality N           JPEG quality, integer 1..100 (default: 90; only used with jpeg)\n"
        "  --first N --last N    1-based inclusive page range, integer 1..4294967295 (default: all pages)\n"
        "  --password P          PDF password in the system ANSI code page (CP_ACP); value is taken literally\n"
        "                        and is never echoed\n"
        "  --version             print CLI version and ABI version\n"
        "  --help, -h            print this help\n"
        "  --                    end of options; following arguments are treated as paths\n"
        "\n"
        "each value option may be given at most once; numeric values must be plain decimal digits\n"
        "(no sign, whitespace or trailing characters); unknown options, missing values and\n"
        "out-of-range values are rejected before conversion\n"
        "\n"
        "exit codes:\n"
        "  0  success (conversion succeeded, or --help/--version)\n"
        "  1  conversion failed (stderr: \"conversion failed [ERROR_CODE]: message\")\n"
        "  2  command-line error (stderr: \"ofdium-cli: error: ...\")\n",
        stdout);
}

// 版本来源固定为公开头的数值宏与字符串宏（D-55/D-59：1.0.0，ABI v1）。
void print_version()
{
    std::printf("ofdium-cli %s (ABI v%u)\n", OFDIUM_VERSION_STRING,
                static_cast<unsigned>(OFDIUM_ABI_VERSION));
}

void report_unknown(std::string_view option)
{
    const std::string_view echo = clipped(option);
    std::fprintf(stderr, "ofdium-cli: error: unknown option '%.*s'\n", echo_len(echo), echo.data());
}

void report_missing_value(std::string_view option)
{
    std::fprintf(stderr, "ofdium-cli: error: missing value for option '%.*s'\n", echo_len(option),
                 option.data());
}

// 重复选项错误只输出选项名，不输出任何取值（尤其禁止回显 --password 的值）。
void report_duplicate(std::string_view option)
{
    std::fprintf(stderr, "ofdium-cli: error: duplicate option '%.*s'\n", echo_len(option), option.data());
}

void report_invalid_choice(std::string_view option, std::string_view value, const char* expected)
{
    const std::string_view echo = clipped(value);
    std::fprintf(stderr,
                 "ofdium-cli: error: invalid value for option '%.*s': '%.*s' (expected one of: %s)\n",
                 echo_len(option), option.data(), echo_len(echo), echo.data(), expected);
}

bool all_digits(std::string_view text, size_t start)
{
    if (start >= text.size()) return false;
    for (size_t i = start; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
    }
    return true;
}

struct UintParseResult {
    bool ok = false;
    uint32_t value = 0;
    const char* reason = "";
};

// 严格解析十进制 uint32：拒绝符号、空白、尾随字符与溢出，不依赖 strtoul 的宽松行为。
UintParseResult parse_uint(std::string_view text, uint32_t min_value, uint32_t max_value)
{
    if (text.empty()) return {false, 0, "empty value"};
    if (text.front() == '-') {
        if (all_digits(text, 1)) return {false, 0, "negative values are not allowed"};
        return {false, 0, "expected a plain decimal integer"};
    }
    if (text.front() == '+') return {false, 0, "leading '+' is not allowed"};
    if (!all_digits(text, 0)) {
        if (text.front() >= '0' && text.front() <= '9') {
            return {false, 0, "trailing characters are not allowed"};
        }
        return {false, 0, "expected a plain decimal integer"};
    }

    constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
    uint64_t value = 0;
    for (const char ch : text) {
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (value > (kMaxU64 - digit) / 10) return {false, 0, "out of range"};
        value = value * 10 + digit;
        // max_value 不超过 UINT32_MAX，一旦越界即可停止，避免长数字串继续累积。
        if (value > static_cast<uint64_t>(max_value)) return {false, 0, "out of range"};
    }
    if (value < static_cast<uint64_t>(min_value)) return {false, 0, "out of range"};
    return {true, static_cast<uint32_t>(value), ""};
}

bool apply_uint(std::string_view option, std::string_view value, uint32_t min_value, uint32_t max_value,
                const char* expected, uint32_t& out)
{
    const UintParseResult parsed = parse_uint(value, min_value, max_value);
    if (parsed.ok) {
        out = parsed.value;
        return true;
    }
    const std::string_view echo = clipped(value);
    const std::string_view reason(parsed.reason);
    if (reason == "out of range") {
        std::fprintf(stderr, "ofdium-cli: error: value out of range for option '%.*s': '%.*s' (expected %s)\n",
                     echo_len(option), option.data(), echo_len(echo), echo.data(), expected);
    }
    else {
        std::fprintf(stderr,
                     "ofdium-cli: error: invalid value for option '%.*s': '%.*s' (%.*s; expected %s)\n",
                     echo_len(option), option.data(), echo_len(echo), echo.data(), echo_len(reason),
                     reason.data(), expected);
    }
    return false;
}

}  // namespace

int main(int argc, char** argv)
{
    ofdium_options options;
    ofdium_options_init(&options);

    const char* positional[2] = {nullptr, nullptr};
    int positional_count = 0;
    const char* extra_positional = nullptr;
    bool options_ended = false;

    bool seen_mode = false;
    bool seen_font_policy = false;
    bool seen_dpi = false;
    bool seen_format = false;
    bool seen_quality = false;
    bool seen_first = false;
    bool seen_last = false;
    bool seen_password = false;

    auto mark_seen = [](bool& seen, std::string_view option) -> bool {
        if (seen) {
            report_duplicate(option);
            return false;
        }
        seen = true;
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (!options_ended && arg == "--") {
            options_ended = true;
            continue;
        }
        if (!options_ended && (arg == "--help" || arg == "-h")) {
            print_usage();
            return 0;
        }
        if (!options_ended && arg == "--version") {
            print_version();
            return 0;
        }

        if (!options_ended && arg.size() > 1 && arg.front() == '-') {
            // 不接受 '=' 赋值语法；对 --password=... 单独报错，避免把可能的口令回显到 stderr。
            if (arg.size() >= 11 && arg.substr(0, 11) == "--password=") {
                std::fputs("ofdium-cli: error: option '--password' does not accept '=' syntax; use "
                           "'--password VALUE'\n",
                           stderr);
                return 2;
            }

            // 取下一个参数作为选项值：
            // - 除 --password 外，若下一参数以 "--" 开头则视为缺参（负号单 '-' 仍交给数值校验，
            //   以便明确提示“不允许负值”）；
            // - --password 永远按字面取下一参数，允许口令以 '-' 或 '--' 开头。
            auto take_value = [&](std::string_view option, const char*& value) -> bool {
                if (i + 1 >= argc) {
                    report_missing_value(option);
                    return false;
                }
                const std::string_view next(argv[i + 1]);
                if (option != "--password" && next.size() >= 2 && next.front() == '-' &&
                    next[1] == '-') {
                    report_missing_value(option);
                    return false;
                }
                value = argv[++i];
                return true;
            };

            if (arg == "--mode") {
                if (!mark_seen(seen_mode, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                const std::string_view v(value);
                if (v == "auto") options.mode = OFDIUM_MODE_AUTO;
                else if (v == "vector-only" || v == "vector_only") options.mode = OFDIUM_MODE_VECTOR_ONLY;
                else if (v == "raster") options.mode = OFDIUM_MODE_RASTER;
                else {
                    report_invalid_choice(arg, v, "auto, vector-only, vector_only, raster");
                    return 2;
                }
            }
            else if (arg == "--font-policy") {
                if (!mark_seen(seen_font_policy, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                const std::string_view v(value);
                if (v == "auto") options.font_policy = OFDIUM_FONT_POLICY_AUTO;
                else if (v == "prefer-text" || v == "prefer_text") {
                    options.font_policy = OFDIUM_FONT_POLICY_PREFER_TEXT;
                }
                else if (v == "prefer-visual" || v == "prefer_visual") {
                    options.font_policy = OFDIUM_FONT_POLICY_PREFER_VISUAL;
                }
                else {
                    report_invalid_choice(arg, v,
                                          "auto, prefer-text, prefer_text, prefer-visual, prefer_visual");
                    return 2;
                }
            }
            else if (arg == "--dpi") {
                if (!mark_seen(seen_dpi, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                uint32_t parsed = 0;
                if (!apply_uint(arg, std::string_view(value), kMinDpi, kMaxDpi,
                                "an integer in 72..1200", parsed)) {
                    return 2;
                }
                options.fallback_dpi = parsed;
            }
            else if (arg == "--format") {
                if (!mark_seen(seen_format, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                const std::string_view v(value);
                if (v == "png") options.fallback_format = OFDIUM_RASTER_PNG;
                else if (v == "jpeg" || v == "jpg") options.fallback_format = OFDIUM_RASTER_JPEG;
                else {
                    report_invalid_choice(arg, v, "png, jpeg, jpg");
                    return 2;
                }
            }
            else if (arg == "--quality") {
                if (!mark_seen(seen_quality, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                uint32_t parsed = 0;
                if (!apply_uint(arg, std::string_view(value), kMinQuality, kMaxQuality,
                                "an integer in 1..100", parsed)) {
                    return 2;
                }
                options.jpeg_quality = parsed;
            }
            else if (arg == "--first") {
                if (!mark_seen(seen_first, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                uint32_t parsed = 0;
                if (!apply_uint(arg, std::string_view(value), kMinPage, kMaxPage,
                                "an integer in 1..4294967295", parsed)) {
                    return 2;
                }
                options.first_page = parsed;
            }
            else if (arg == "--last") {
                if (!mark_seen(seen_last, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                uint32_t parsed = 0;
                if (!apply_uint(arg, std::string_view(value), kMinPage, kMaxPage,
                                "an integer in 1..4294967295", parsed)) {
                    return 2;
                }
                options.last_page = parsed;
            }
            else if (arg == "--password") {
                if (!mark_seen(seen_password, arg)) return 2;
                const char* value = nullptr;
                if (!take_value(arg, value)) return 2;
                // argv 字节即系统 ANSI 代码页（CP_ACP），原样交给库转换，不做二次编码。
                options.password = value;
            }
            else {
                report_unknown(arg);
                return 2;
            }
        }
        else {
            if (positional_count < 2) {
                positional[positional_count] = argv[i];
            }
            else if (extra_positional == nullptr) {
                extra_positional = argv[i];
            }
            ++positional_count;
        }
    }

    // 显式给出的首页不得大于末页；仅给出一端时保持库的语义（另一端为默认值）。
    if (seen_first && seen_last && options.first_page > options.last_page) {
        std::fprintf(stderr, "ofdium-cli: error: invalid page range: '--first' (%u) exceeds '--last' (%u)\n",
                     static_cast<unsigned>(options.first_page), static_cast<unsigned>(options.last_page));
        return 2;
    }

    if (positional_count < 2) {
        if (positional_count == 0) {
            std::fputs("ofdium-cli: error: missing required arguments: <input.pdf> and <output.ofd>\n",
                       stderr);
        }
        else {
            std::fputs("ofdium-cli: error: missing required argument: <output.ofd>\n", stderr);
        }
        return 2;
    }
    if (positional_count > 2) {
        const std::string_view echo = clipped(std::string_view(extra_positional));
        std::fprintf(stderr, "ofdium-cli: error: unexpected extra argument: '%.*s'\n", echo_len(echo),
                     echo.data());
        return 2;
    }

    // 转换失败保留既有错误格式与退出码 1；库错误信息不包含口令，CLI 也不回显任何参数值。
    char err[1024] = {0};
    const ofdium_error_code rc =
        ofdium_convert_file(positional[0], positional[1], &options, nullptr, err, sizeof(err));
    if (rc != OFDIUM_OK) {
        std::fprintf(stderr, "conversion failed [%s]: %s\n", ofdium_error_string(rc),
                     err[0] != '\0' ? err : "(no error message)");
        return 1;
    }
    std::printf("wrote %s\n", positional[1]);
    return 0;
}
