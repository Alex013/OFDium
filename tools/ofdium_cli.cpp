#include <ofdium/ofdium.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace ofdium;

namespace {

void print_usage()
{
    std::printf(
        "usage: ofdium-cli <input.pdf> <output.ofd> [options]\n"
        "  --mode auto|vector-only|raster\n"
        "  --font-policy auto|prefer-text|prefer-visual\n"
        "  --dpi N               fallback/RASTER DPI (72..1200)\n"
        "  --format png|jpeg     raster image format\n"
        "  --quality N           JPEG quality (1..100)\n"
        "  --first N --last N    1-based inclusive page range\n"
        "  --password P          PDF password (system ANSI code page / CP_ACP)\n"
        "  --help\n");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    std::string input;
    std::string output;
    std::vector<std::string> positional;
    ofdium_options options;
    ofdium_options_init(&options);

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            print_usage();
            return 0;
        }
        if (a == "--mode" && i + 1 < argc) {
            const std::string m = argv[++i];
            if (m == "auto") options.mode = OFDIUM_MODE_AUTO;
            else if (m == "vector-only" || m == "vector_only") options.mode = OFDIUM_MODE_VECTOR_ONLY;
            else if (m == "raster") options.mode = OFDIUM_MODE_RASTER;
            else {
                std::fprintf(stderr, "invalid --mode: %s\n", m.c_str());
                return 2;
            }
        }
        else if (a == "--dpi" && i + 1 < argc) {
            options.fallback_dpi = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (a == "--font-policy" && i + 1 < argc) {
            const std::string p = argv[++i];
            if (p == "auto") options.font_policy = OFDIUM_FONT_POLICY_AUTO;
            else if (p == "prefer-text" || p == "prefer_text") options.font_policy = OFDIUM_FONT_POLICY_PREFER_TEXT;
            else if (p == "prefer-visual" || p == "prefer_visual") options.font_policy = OFDIUM_FONT_POLICY_PREFER_VISUAL;
            else {
                std::fprintf(stderr, "invalid --font-policy: %s\n", p.c_str());
                return 2;
            }
        }
        else if (a == "--format" && i + 1 < argc) {
            const std::string f = argv[++i];
            if (f == "png") options.fallback_format = OFDIUM_RASTER_PNG;
            else if (f == "jpeg" || f == "jpg") options.fallback_format = OFDIUM_RASTER_JPEG;
            else {
                std::fprintf(stderr, "invalid --format: %s\n", f.c_str());
                return 2;
            }
        }
        else if (a == "--quality" && i + 1 < argc) {
            options.jpeg_quality = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (a == "--first" && i + 1 < argc) {
            options.first_page = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (a == "--last" && i + 1 < argc) {
            options.last_page = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (a == "--password" && i + 1 < argc) {
            options.password = argv[++i];
        }
        else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "unknown or incomplete option: %s\n", a.c_str());
            return 2;
        }
        else {
            positional.push_back(a);
        }
    }
    if (positional.size() != 2) {
        print_usage();
        return 2;
    }
    input = positional[0];
    output = positional[1];

    char err[1024] = {0};
    const ofdium_error_code rc =
        ofdium_convert_file(input.c_str(), output.c_str(), &options, nullptr, err, sizeof(err));
    if (rc != OFDIUM_OK) {
        std::fprintf(stderr, "conversion failed [%s]: %s\n", ofdium_error_string(rc),
                     err[0] != '\0' ? err : "(no error message)");
        return 1;
    }
    std::printf("wrote %s\n", output.c_str());
    return 0;
}
