// P5 健壮性/错误注入回归：畸形、截断、随机损坏输入不得崩溃或留下半成品输出。
#include <ofdium/ofdium.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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

std::vector<uint8_t> read_bytes(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool write_bytes(const std::filesystem::path& p, const std::vector<uint8_t>& data)
{
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return out.good();
}

bool starts_with_pk(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    char magic[4] = {0, 0, 0, 0};
    in.read(magic, 4);
    return in.gcount() == 4 && magic[0] == 'P' && magic[1] == 'K';
}

uint32_t xorshift(uint32_t& s)
{
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

}  // namespace

int main()
{
    const std::filesystem::path data_dir = OFDIUM_TEST_DATA_DIR;
    const std::filesystem::path work = std::filesystem::current_path() / "robustness_work";
    std::error_code ec;
    std::filesystem::remove_all(work, ec);
    std::filesystem::create_directories(work, ec);
    const std::vector<uint8_t> simple = read_bytes(data_dir / "simple.pdf");
    CHECK(simple.size() > 100);

    int case_index = 0;
    auto try_convert = [&](const std::vector<uint8_t>& bytes) -> ofdium_error_code {
        const std::string base = "case_" + std::to_string(case_index++);
        const std::filesystem::path in = work / (base + ".pdf");
        const std::filesystem::path out = work / (base + ".ofd");
        const std::filesystem::path report = work / (base + ".ofd.report.json");
        std::filesystem::remove(out);
        std::filesystem::remove(report);
        if (!write_bytes(in, bytes)) return OFDIUM_ERR_IO;
        char err[256] = {0};
        const ofdium_error_code rc =
            ofdium_convert_file(in.string().c_str(), out.string().c_str(), nullptr, nullptr, err, sizeof(err));
        if (rc == OFDIUM_OK) {
            CHECK(starts_with_pk(out));
        }
        else {
            CHECK(!std::filesystem::exists(out));
            CHECK(err[0] != '\0');
        }
        return rc;
    };

    // 空文件、纯文本、PDF 头截断、超大流长度声明。
    CHECK(try_convert({}) != OFDIUM_OK);
    CHECK(try_convert({'h', 'e', 'l', 'l', 'o'}) != OFDIUM_OK);
    {
        const std::string header = "%PDF-1.7\n";
        CHECK(try_convert(std::vector<uint8_t>(header.begin(), header.end())) != OFDIUM_OK);
    }
    {
        const std::string bomb = "%PDF-1.7\n1 0 obj\n<< /Length 999999999 >>\nstream\n";
        CHECK(try_convert(std::vector<uint8_t>(bomb.begin(), bomb.end())) != OFDIUM_OK);
    }

    // 多种截断长度。
    for (size_t cut : {size_t(10), simple.size() / 4, simple.size() / 2, simple.size() * 3 / 4, simple.size() - 1}) {
        std::vector<uint8_t> truncated(simple.begin(), simple.begin() + static_cast<std::ptrdiff_t>(cut));
        (void)try_convert(truncated);
    }

    // 确定性随机损坏：翻转/删除少量字节，不要求具体错误码，只要求不崩溃、不留半成品。
    uint32_t seed = 0x9E3779B9u;
    for (int i = 0; i < 120; ++i) {
        std::vector<uint8_t> mutated = simple;
        const int flips = 1 + static_cast<int>(xorshift(seed) % 8u);
        for (int k = 0; k < flips && !mutated.empty(); ++k) {
            const size_t pos = xorshift(seed) % mutated.size();
            mutated[pos] ^= static_cast<uint8_t>(1u + (xorshift(seed) % 255u));
        }
        if ((xorshift(seed) & 3u) == 0u && mutated.size() > 16) {
            mutated.resize(mutated.size() - (xorshift(seed) % 16u));
        }
        (void)try_convert(mutated);
    }

    for (int code = 0; code <= OFDIUM_ERR_INTERNAL; ++code) {
        const char* text = ofdium_error_string(static_cast<ofdium_error_code>(code));
        CHECK(text != nullptr && text[0] != '\0');
    }

    std::filesystem::remove_all(work, ec);
    if (g_failures != 0) {
        std::fprintf(stderr, "%d robustness check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("robustness tests passed\n");
    return 0;
}
