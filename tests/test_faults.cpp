// 故障注入与异常清理测试。
// 本目标由 CMake 单独编译 src 源副本并定义 OFDIUM_ENABLE_FAULT_INJECTION；
// 生产 ofdium_core / OFDium.dll 不编译启用分支。
#include <ofdium/ofdium.h>

#include "p0_fault.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#if defined(_DEBUG) && defined(_MSC_VER)
#include <crtdbg.h>
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <algorithm>
#include <fstream>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

using namespace ofdium;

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
    static const fs::path dir = fs::path(OFDIUM_TEST_DATA_DIR);
    return dir;
}

// 把宽路径转换为 ABI 要求的普通窄字符（CP_ACP）；测试路径均为 ASCII。
std::string to_acp(const fs::path& path)
{
    const std::wstring wide = path.wstring();
    if (wide.empty()) return {};
    const int wide_len = static_cast<int>(wide.size());
    const int needed = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), wide_len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    const int written = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), wide_len, out.data(), needed, nullptr, nullptr);
    if (written != needed) return {};
    return out;
}

bool read_bytes(const fs::path& path, std::vector<unsigned char>& out)
{
    out.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0) {
        in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
        if (!in) return false;
    }
    return true;
}

bool write_text(const fs::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

uint16_t rd16(const unsigned char* p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t rd32_le(const unsigned char* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// 最小 ZIP 结构校验：EOCD、中央目录、OFD.xml 条目存在。
bool is_valid_ofd_zip(const fs::path& path)
{
    std::vector<unsigned char> b;
    if (!read_bytes(path, b) || b.size() < 22) return false;
    if (b[0] != 'P' || b[1] != 'K' || b[2] != 3 || b[3] != 4) return false;
    const size_t no_pos = static_cast<size_t>(-1);
    size_t eocd = no_pos;
    const size_t scan_min = b.size() > 22 + 65535 ? b.size() - 22 - 65535 : 0;
    for (size_t i = b.size() - 21; i-- > scan_min;) {
        if (b[i] == 0x50 && b[i + 1] == 0x4b && b[i + 2] == 0x05 && b[i + 3] == 0x06) {
            eocd = i;
            break;
        }
    }
    if (eocd == no_pos) return false;
    const uint16_t count = rd16(&b[eocd + 10]);
    const uint32_t cd_size = rd32_le(&b[eocd + 12]);
    const uint32_t cd_offset = rd32_le(&b[eocd + 16]);
    if (count == 0) return false;
    if (static_cast<uint64_t>(cd_offset) + static_cast<uint64_t>(cd_size) > b.size()) return false;
    size_t pos = cd_offset;
    bool has_ofd_xml = false;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 46 > b.size()) return false;
        if (rd32_le(&b[pos]) != 0x02014b50u) return false;
        const uint16_t name_len = rd16(&b[pos + 28]);
        const uint16_t extra_len = rd16(&b[pos + 30]);
        const uint16_t comment_len = rd16(&b[pos + 32]);
        if (pos + 46 + name_len + extra_len + comment_len > b.size()) return false;
        const char* name = reinterpret_cast<const char*>(&b[pos + 46]);
        if (name_len == 7 && std::memcmp(name, "OFD.xml", 7) == 0) has_ofd_xml = true;
        pos += 46 + name_len + extra_len + comment_len;
    }
    return has_ofd_xml;
}

bool report_exists_and_nonempty(const fs::path& ofd_path)
{
    fs::path report_path = ofd_path;
    report_path += ".report.json";
    std::vector<unsigned char> b;
    return read_bytes(report_path, b) && b.size() > 2 && b.front() == '{';
}

bool read_report_text(const fs::path& ofd_path, std::string& out)
{
    fs::path report_path = ofd_path;
    report_path += ".report.json";
    std::vector<unsigned char> b;
    if (!read_bytes(report_path, b) || b.empty()) return false;
    out.assign(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
}

// OFD 为 ZIP：条目名在本地文件头中明文出现，可直接确认链接注释等条目存在。
bool file_contains(const fs::path& path, const char* needle)
{
    if (needle == nullptr) return false;
    std::vector<unsigned char> bytes;
    if (!read_bytes(path, bytes)) return false;
    const char* begin = reinterpret_cast<const char*>(bytes.data());
    const size_t len = std::strlen(needle);
    return std::search(begin, begin + bytes.size(), needle, needle + len) != begin + bytes.size();
}

// 生成最小合法单页 PDF（可选 URI 链接与页面边长），用于在预算回退中验证链接保留与预渲染释放。
std::string build_rects_pdf(double page_size, bool with_link)
{
    struct Obj {
        int id;
        std::string body;
    };
    const std::string content = "0 0 20 20 re f\n30 30 20 20 re f\n";
    std::string page = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + std::to_string(static_cast<int>(page_size)) +
                       " " + std::to_string(static_cast<int>(page_size)) +
                       "] /Resources << >> /Contents 4 0 R";
    if (with_link) page += " /Annots [5 0 R]";
    page += " >>";
    std::vector<Obj> objs = {
        {1, "<< /Type /Catalog /Pages 2 0 R >>"},
        {2, "<< /Type /Pages /Count 1 /Kids [3 0 R] >>"},
        {3, page},
        {4, "<< /Length " + std::to_string(content.size() + 1) + " >>\nstream\n" + content + "\nendstream"},
        {5, "<< /Type /Annot /Subtype /Link /Rect [10 10 80 40] /Border [0 0 0] "
            "/A << /S /URI /URI (https://example.com/ofdium-link) >> >>"},
    };
    std::string out = "%PDF-1.7\n";
    std::vector<size_t> offsets(6, 0);
    for (const Obj& ob : objs) {
        offsets[static_cast<size_t>(ob.id)] = out.size();
        out += std::to_string(ob.id) + " 0 obj\n" + ob.body + "\nendobj\n";
    }
    const size_t xref_off = out.size();
    out += "xref\n0 6\n0000000000 65535 f \n";
    for (int id = 1; id < 6; ++id) {
        char line[32];
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[static_cast<size_t>(id)]);
        out += line;
    }
    out += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref_off) + "\n%%EOF\n";
    return out;
}

// 生成扫描件样式单页 PDF：100x100 灰度图铺满 50x50pt 页面（有效源图 DPI=144），
// 图像之后还有一条路径；max_ops_per_page=1 时图像先入 IR、路径触发预算回退，用于验证扫描标记与源 DPI 提示保留。
std::string build_scan_page_pdf()
{
    struct Obj {
        int id;
        std::string body;
    };
    std::string image(100u * 100u, static_cast<char>(0x80));
    const std::string content = "q 50 0 0 50 0 0 cm /Im0 Do Q\n0 0 10 10 re f\n";
    std::vector<Obj> objs = {
        {1, "<< /Type /Catalog /Pages 2 0 R >>"},
        {2, "<< /Type /Pages /Count 1 /Kids [3 0 R] >>"},
        {3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 50] "
            "/Resources << /XObject << /Im0 5 0 R >> >> /Contents 4 0 R >>"},
        {4, "<< /Length " + std::to_string(content.size() + 1) + " >>\nstream\n" + content + "\nendstream"},
        {5, "<< /Type /XObject /Subtype /Image /Width 100 /Height 100 /ColorSpace /DeviceGray "
            "/BitsPerComponent 8 /Length " + std::to_string(image.size()) + " >>\nstream\n" + image +
                "\nendstream"},
    };
    std::string out = "%PDF-1.7\n";
    std::vector<size_t> offsets(6, 0);
    for (const Obj& ob : objs) {
        offsets[static_cast<size_t>(ob.id)] = out.size();
        out += std::to_string(ob.id) + " 0 obj\n" + ob.body + "\nendobj\n";
    }
    const size_t xref_off = out.size();
    out += "xref\n0 6\n0000000000 65535 f \n";
    for (int id = 1; id < 6; ++id) {
        char line[32];
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[static_cast<size_t>(id)]);
        out += line;
    }
    out += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref_off) + "\n%%EOF\n";
    return out;
}

// 在 ZIP 中央目录中按名称查找条目，返回压缩方法与未压缩字节数。
// 用于断言子集失败时写出的字体资源确实是完整字体程序，而不是部分或空数据。
bool find_zip_entry(const fs::path& path, const char* wanted, uint16_t& method, uint32_t& uncompressed_size)
{
    if (wanted == nullptr) return false;
    std::vector<unsigned char> b;
    if (!read_bytes(path, b) || b.size() < 22) return false;
    if (b[0] != 'P' || b[1] != 'K' || b[2] != 3 || b[3] != 4) return false;
    const size_t no_pos = static_cast<size_t>(-1);
    size_t eocd = no_pos;
    const size_t scan_min = b.size() > 22 + 65535 ? b.size() - 22 - 65535 : 0;
    for (size_t i = b.size() - 21; i-- > scan_min;) {
        if (b[i] == 0x50 && b[i + 1] == 0x4b && b[i + 2] == 0x05 && b[i + 3] == 0x06) {
            eocd = i;
            break;
        }
    }
    if (eocd == no_pos) return false;
    const uint16_t count = rd16(&b[eocd + 10]);
    const uint32_t cd_size = rd32_le(&b[eocd + 12]);
    const uint32_t cd_offset = rd32_le(&b[eocd + 16]);
    if (count == 0) return false;
    if (static_cast<uint64_t>(cd_offset) + static_cast<uint64_t>(cd_size) > b.size()) return false;
    const size_t wanted_len = std::strlen(wanted);
    size_t pos = cd_offset;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 46 > b.size()) return false;
        if (rd32_le(&b[pos]) != 0x02014b50u) return false;
        const uint16_t name_len = rd16(&b[pos + 28]);
        const uint16_t extra_len = rd16(&b[pos + 30]);
        const uint16_t comment_len = rd16(&b[pos + 32]);
        if (pos + 46 + name_len + extra_len + comment_len > b.size()) return false;
        const char* name = reinterpret_cast<const char*>(&b[pos + 46]);
        if (name_len == wanted_len && std::memcmp(name, wanted, wanted_len) == 0) {
            method = rd16(&b[pos + 10]);
            uncompressed_size = rd32_le(&b[pos + 24]);
            return true;
        }
        pos += 46 + name_len + extra_len + comment_len;
    }
    return false;
}

// 从夹具 PDF 的字体流字典读取 /Length1（嵌入字体程序原始字节数）。
// 真实嵌入字体夹具 embedded_font.pdf 的 FontFile2 解码后长度由该字段给出。
bool read_pdf_font_length1(const fs::path& pdf, uint64_t& out)
{
    std::vector<unsigned char> bytes;
    if (!read_bytes(pdf, bytes) || bytes.empty()) return false;
    const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    size_t pos = text.find("/Length1");
    if (pos == std::string::npos) return false;
    pos += 8;  // strlen("/Length1")
    while (pos < text.size() &&
           (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) {
        ++pos;
    }
    if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') return false;
    uint64_t value = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        value = value * 10 + static_cast<uint64_t>(text[pos] - '0');
        ++pos;
    }
    if (value == 0) return false;
    out = value;
    return true;
}

// 统计输出目录中残留的原子写临时文件（命名规则由 platform.cpp join_temp_path 决定）。
int count_temp_leftovers(const fs::path& dir)
{
    int count = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.find(".ofdium.") != std::string::npos) ++count;
    }
    return count;
}

struct ConvertResult {
    ofdium_error_code code = OFDIUM_ERR_INTERNAL;
    std::string message;
};

void OFDIUM_CALL collect_warning_log(ofdium_log_level level, const char* message, void* user_data) noexcept
{
    if (level != OFDIUM_LOG_WARNING || message == nullptr || user_data == nullptr) return;
    auto* warnings = static_cast<std::string*>(user_data);
    try {
        if (!warnings->empty()) *warnings += "; ";
        *warnings += message;
    }
    catch (...) {
    }
}

ConvertResult convert_file(const fs::path& pdf, const fs::path& ofd, ofdium_mode mode,
                           ofdium_font_policy font_policy = OFDIUM_FONT_POLICY_AUTO,
                           std::string* warning_log = nullptr, uint32_t max_ops_per_page = 0,
                           uint32_t fallback_dpi = 0, uint64_t max_raster_pixels = 0)
{
    ofdium_options options{};
    ofdium_options_init(&options);
    options.mode = mode;
    options.font_policy = font_policy;
    if (max_ops_per_page > 0) options.max_ops_per_page = max_ops_per_page;
    if (fallback_dpi > 0) options.fallback_dpi = fallback_dpi;
    if (max_raster_pixels > 0) options.max_raster_pixels = max_raster_pixels;
    ofdium_callbacks callbacks{};
    const ofdium_callbacks* callbacks_ptr = nullptr;
    if (warning_log != nullptr) {
        warning_log->clear();
        ofdium_callbacks_init(&callbacks);
        callbacks.on_log = collect_warning_log;
        callbacks.user_data = warning_log;
        callbacks_ptr = &callbacks;
    }
    const std::string pdf_s = to_acp(pdf);
    const std::string ofd_s = to_acp(ofd);
    char error[512] = {};
    ConvertResult result;
    try {
        result.code =
            ofdium_convert_file(pdf_s.c_str(), ofd_s.c_str(), &options, callbacks_ptr, error, sizeof(error));
    }
    catch (...) {
        ++g_checks;
        ++g_failures;
        std::fprintf(stderr, "[FAIL] exception escaped ofdium_convert_file\n");
        result.code = OFDIUM_ERR_INTERNAL;
    }
    result.message = error;
    return result;
}

// 工作目录固定在本次构建树（OFDIUM_TEST_WORK_DIR），不使用系统临时目录。
fs::path make_temp_root()
{
    std::error_code ec;
    const fs::path base = fs::path(OFDIUM_TEST_WORK_DIR);
    fs::create_directories(base, ec);
    if (ec) return {};
    wchar_t name[128] = {};
    std::swprintf(name, 128, L"run_%lu_%llu", static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long long>(GetTickCount64()));
    const fs::path dir = base / name;
    fs::create_directories(dir, ec);
    if (ec) return {};
    return dir;
}

fs::path g_temp_root;

struct IterOutcome {
    ofdium_error_code code = OFDIUM_ERR_INTERNAL;
    bool hit = false;
    bool warned_report = false;
};

// 执行一次注入转换并只返回标量结果；选项、路径字符串、错误缓冲与结果容器都在本函数内析构，
// 保证调用方采样时被测路径的局部资源已离开作用域。
IterOutcome run_injected_iteration(const fs::path& pdf, const fs::path& target, ofdium_mode mode,
                                   ofdium_font_policy font_policy, const char* point,
                                   const std::string& sentinel, bool expect_report_warning = false)
{
    IterOutcome outcome;
    if (!write_text(target, sentinel)) {
        return outcome;
    }
    std::string warning_log;
    ofdium::testing::reset_fault();
    ofdium::testing::arm_fault(point);
    const ConvertResult r =
        convert_file(pdf, target, mode, font_policy, expect_report_warning ? &warning_log : nullptr);
    outcome.hit = ofdium::testing::fault_hit();
    outcome.code = r.code;
    outcome.warned_report = expect_report_warning && warning_log.find("failed to write report") != std::string::npos;
    ofdium::testing::reset_fault();
    return outcome;
}

#if defined(_DEBUG) && defined(_MSC_VER)
struct CrtNormalSnapshot {
    size_t blocks = 0;
    size_t bytes = 0;
    bool valid = false;
};
#endif

struct ResourceSnapshot {
#if defined(_DEBUG) && defined(_MSC_VER)
    CrtNormalSnapshot crt;
#endif
    DWORD handles = 0;
    bool handles_valid = false;
};

// 只读取计数，不分配堆内存（_CrtMemCheckpoint 写入栈上状态；GetProcessHandleCount 为系统调用）。
ResourceSnapshot take_resource_snapshot()
{
    ResourceSnapshot snapshot;
    DWORD handle_count = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &handle_count)) {
        snapshot.handles = handle_count;
        snapshot.handles_valid = true;
    }
#if defined(_DEBUG) && defined(_MSC_VER)
    _CrtMemState state{};
    _CrtMemCheckpoint(&state);
    snapshot.crt.blocks = state.lCounts[_NORMAL_BLOCK];
    snapshot.crt.bytes = state.lSizes[_NORMAL_BLOCK];
    snapshot.crt.valid = true;
#endif
    return snapshot;
}

// 持续泄漏判定：预热后的稳定基线与重复执行后的计数必须完全一致（句柄、Debug CRT normal 块/字节）。
void check_resource_stability(const char* point, const ResourceSnapshot& base, const ResourceSnapshot& after)
{
    const bool handles_ok = base.handles_valid && after.handles_valid && base.handles == after.handles;
    CHECK(handles_ok);
    if (!handles_ok) {
        std::fprintf(stderr, "  [LEAK] %s process handles base=%lu after=%lu delta=%lld\n", point,
                     static_cast<unsigned long>(base.handles), static_cast<unsigned long>(after.handles),
                     static_cast<long long>(after.handles) - static_cast<long long>(base.handles));
    }
#if defined(_DEBUG) && defined(_MSC_VER)
    const bool crt_ok = base.crt.valid && after.crt.valid && base.crt.blocks == after.crt.blocks &&
                        base.crt.bytes == after.crt.bytes;
    CHECK(crt_ok);
    if (!crt_ok) {
        const long long block_delta =
            static_cast<long long>(after.crt.blocks) - static_cast<long long>(base.crt.blocks);
        const long long byte_delta =
            static_cast<long long>(after.crt.bytes) - static_cast<long long>(base.crt.bytes);
        std::fprintf(stderr,
                     "  [LEAK] %s CRT normal blocks base=%llu after=%llu delta=%lld bytes base=%llu after=%llu "
                     "delta=%lld\n",
                     point, static_cast<unsigned long long>(base.crt.blocks),
                     static_cast<unsigned long long>(after.crt.blocks), block_delta,
                     static_cast<unsigned long long>(base.crt.bytes),
                     static_cast<unsigned long long>(after.crt.bytes), byte_delta);
    }
#else
    (void)base;
    (void)after;
#endif
}

void test_probe_semantics()
{
    using namespace ofdium::testing;
    reset_fault();
    CHECK(!fault_hit());
    CHECK(!fault_armed());

    bool threw = false;
    try {
        fault_point("any");
    }
    catch (const std::bad_alloc&) {
        threw = true;
    }
    CHECK(!threw);

    arm_fault("unit.a");
    CHECK(fault_armed());
    threw = false;
    try {
        fault_point("unit.b");
    }
    catch (const std::bad_alloc&) {
        threw = true;
    }
    CHECK(!threw);
    CHECK(!fault_hit());
    CHECK(fault_armed());

    threw = false;
    try {
        fault_point("unit.a");
    }
    catch (const std::bad_alloc&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(fault_hit());
    CHECK(!fault_armed());

    threw = false;
    try {
        fault_point("unit.a");
    }
    catch (const std::bad_alloc&) {
        threw = true;
    }
    CHECK(!threw);  // 一次性，不重复触发
    CHECK(consume_fault_hit());
    CHECK(!fault_hit());

    // force_failure 与 fault_point 共用同一单次布防状态：命中返回 true 且不抛异常，仅触发一次。
    reset_fault();
    CHECK(!force_failure("unit.force"));
    arm_fault("unit.force");
    CHECK(!force_failure("unit.other"));
    CHECK(fault_armed());
    CHECK(!fault_hit());
    CHECK(force_failure("unit.force"));
    CHECK(fault_hit());
    CHECK(!fault_armed());
    CHECK(!force_failure("unit.force"));  // 一次性，不重复触发
    reset_fault();

    // 两种命中方式互斥：任一方先命中都会解除布防，另一方不再触发。
    arm_fault("unit.mix.force");
    bool mix_threw = false;
    try {
        CHECK(force_failure("unit.mix.force"));
    }
    catch (...) {
        mix_threw = true;
    }
    CHECK(!mix_threw);
    CHECK(fault_hit());
    mix_threw = false;
    try {
        fault_point("unit.mix.force");
    }
    catch (const std::bad_alloc&) {
        mix_threw = true;
    }
    CHECK(!mix_threw);
    reset_fault();

    arm_fault("unit.mix.throw");
    mix_threw = false;
    try {
        fault_point("unit.mix.throw");
    }
    catch (const std::bad_alloc&) {
        mix_threw = true;
    }
    CHECK(mix_threw);
    CHECK(!force_failure("unit.mix.throw"));
    reset_fault();

    {
        ScopedFault guard("unit.scope");
        CHECK(fault_armed());
    }
    CHECK(!fault_armed());

    // 线程局部：其他线程不受当前线程布防影响。
    reset_fault();
    arm_fault("unit.thread");
    bool other_threw = false;
    std::thread worker([&other_threw]() {
        try {
            ofdium::testing::fault_point("unit.thread");
        }
        catch (const std::bad_alloc&) {
            other_threw = true;
        }
        if (ofdium::testing::fault_hit()) other_threw = true;
    });
    worker.join();
    CHECK(!other_threw);
    bool main_threw = false;
    try {
        fault_point("unit.thread");
    }
    catch (const std::bad_alloc&) {
        main_threw = true;
    }
    CHECK(main_threw);
    reset_fault();

    // 观测探针：与抛异常布防相互独立，命中记录数值且只触发一次；reset 清除全部状态。
    reset_fault();
    arm_fault("unit.throw.side");
    arm_observe("unit.observe");
    observe_point("unit.other", 9);
    CHECK(!observe_hit());
    observe_point("unit.observe", 42);
    CHECK(observe_hit());
    CHECK(observed_value() == 42);
    observe_point("unit.observe", 43);
    CHECK(observed_value() == 42);  // 一次性，不重复记录
    CHECK(fault_armed());         // 观测命中不解除抛异常布防
    reset_fault();
    CHECK(!observe_hit());
    CHECK(observed_value() == 0);
    arm_observe("unit.observe.empty");
    observe_point("unit.observe.empty", 0);
    CHECK(observe_hit());
    CHECK(observed_value() == 0);
    const std::string observe_long(200, 'o');
    arm_observe(observe_long.c_str());
    observe_point(observe_long.c_str(), 7);
    CHECK(!observe_hit());  // 超长名称拒绝布防
    reset_fault();

    // 过长名称直接拒绝布防，避免截断误命中；force_failure 同样不得命中。
    const std::string long_name(200, 'x');
    arm_fault(long_name.c_str());
    CHECK(!fault_armed());
    CHECK(!force_failure(long_name.c_str()));
    CHECK(!fault_hit());
    reset_fault();
}

void run_recovery(const fs::path& dir)
{
    ofdium::testing::reset_fault();
    static int seq = 0;
    ++seq;
    const fs::path pdf = data_dir() / "simple.pdf";
    const fs::path out = dir / ("recovery_" + std::to_string(seq) + ".ofd");
    const ConvertResult r = convert_file(pdf, out, OFDIUM_MODE_AUTO);
    if (r.code != OFDIUM_OK) {
        std::fprintf(stderr, "  recovery failed rc=%d msg=%s\n", static_cast<int>(r.code), r.message.c_str());
    }
    CHECK(r.code == OFDIUM_OK);
    CHECK(is_valid_ofd_zip(out));
    CHECK(report_exists_and_nonempty(out));
    CHECK(count_temp_leftovers(dir) == 0);
}

std::string case_dir_name(const char* point)
{
    std::string name = point;
    for (char& ch : name) {
        if (ch == '.') ch = '_';
    }
    return name;
}

// 提交前故障：预热后重复注入，验证目标保持原状、无临时文件、无句柄/CRT 持续泄漏，随后同进程恢复。
void test_precommit_fault(const char* point, const char* fixture, ofdium_mode mode,
                          ofdium_font_policy font_policy)
{
    const fs::path dir = g_temp_root / case_dir_name(point);
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);
    const fs::path pdf = data_dir() / fixture;
    const fs::path target = dir / "out.ofd";
    const std::string sentinel = "OFDIUM-SENTINEL-ORIGINAL-TARGET";
    CHECK(write_text(target, sentinel));

    std::vector<unsigned char> input_before;
    std::vector<unsigned char> target_before;
    CHECK(read_bytes(pdf, input_before));
    CHECK(read_bytes(target, target_before));

    // 预热一次并完成目标/输入/残留校验，覆盖 CRT/stdio/MuPDF/zlib 首次懒分配。
    const IterOutcome warm = run_injected_iteration(pdf, target, mode, font_policy, point, sentinel);
    CHECK(warm.hit);
    CHECK(warm.code == OFDIUM_ERR_OUT_OF_MEMORY);
    {
        std::vector<unsigned char> warm_target;
        std::vector<unsigned char> warm_input;
        CHECK(read_bytes(target, warm_target));
        CHECK(warm_target == target_before);
        CHECK(read_bytes(pdf, warm_input));
        CHECK(warm_input == input_before);
    }
    CHECK(count_temp_leftovers(dir) == 0);

    // 稳态基线：warm 及校验产生的局部容器均已析构。
    const ResourceSnapshot base = take_resource_snapshot();
    constexpr int kRepeat = 3;
    IterOutcome outcomes[kRepeat];
    for (int i = 0; i < kRepeat; ++i) {
        outcomes[i] = run_injected_iteration(pdf, target, mode, font_policy, point, sentinel);
    }
    // 最后一次注入调用的局部资源已析构；先采样，再做会分配内存的文件校验。
    const ResourceSnapshot after = take_resource_snapshot();

    std::fprintf(stderr, "[CASE] %-18s fixture=%-18s warm_rc=%-2d warm_hit=%d repeat=%d last_rc=%-2d\n", point,
                 fixture, static_cast<int>(warm.code), warm.hit ? 1 : 0, kRepeat,
                 static_cast<int>(outcomes[kRepeat - 1].code));
    for (int i = 0; i < kRepeat; ++i) {
        CHECK(outcomes[i].hit);
        CHECK(outcomes[i].code == OFDIUM_ERR_OUT_OF_MEMORY);
    }
    check_resource_stability(point, base, after);

    std::vector<unsigned char> target_after;
    std::vector<unsigned char> input_after;
    CHECK(read_bytes(target, target_after));
    CHECK(target_after == target_before);
    CHECK(read_bytes(pdf, input_after));
    CHECK(input_after == input_before);
    CHECK(count_temp_leftovers(dir) == 0);

    run_recovery(dir);

    fs::remove_all(dir, ec);
    CHECK(!ec);
}

// 报告写失败：OFD 已提交，必须仍是完整有效包；重复执行后无临时文件/句柄/CRT 持续泄漏。
void test_report_fault()
{
    const fs::path dir = g_temp_root / "platform_report";
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);
    const fs::path pdf = data_dir() / "structure.pdf";
    const fs::path target = dir / "out.ofd";
    const std::string sentinel = "OFDIUM-SENTINEL-REPORT-TARGET";
    CHECK(write_text(target, sentinel));
    std::vector<unsigned char> input_before;
    CHECK(read_bytes(pdf, input_before));

    const IterOutcome warm = run_injected_iteration(pdf, target, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO,
                                                    "platform.report", sentinel, true);
    CHECK(warm.hit);
    // 报告写失败不影响已提交 OFD：转换仍返回成功，目标为完整有效包，并通过日志回调告警。
    CHECK(warm.code == OFDIUM_OK);
    CHECK(warm.warned_report);
    CHECK(is_valid_ofd_zip(target));
    {
        std::vector<unsigned char> warm_input;
        CHECK(read_bytes(pdf, warm_input));
        CHECK(warm_input == input_before);
    }
    CHECK(count_temp_leftovers(dir) == 0);

    const ResourceSnapshot base = take_resource_snapshot();
    constexpr int kRepeat = 3;
    IterOutcome outcomes[kRepeat];
    for (int i = 0; i < kRepeat; ++i) {
        outcomes[i] = run_injected_iteration(pdf, target, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO,
                                             "platform.report", sentinel, true);
    }
    const ResourceSnapshot after = take_resource_snapshot();

    std::fprintf(stderr, "[CASE] %-18s fixture=%-18s warm_rc=%-2d warm_hit=%d repeat=%d last_rc=%-2d\n",
                 "platform.report", "structure.pdf", static_cast<int>(warm.code), warm.hit ? 1 : 0, kRepeat,
                 static_cast<int>(outcomes[kRepeat - 1].code));
    for (int i = 0; i < kRepeat; ++i) {
        CHECK(outcomes[i].hit);
        CHECK(outcomes[i].code == OFDIUM_OK);
        CHECK(outcomes[i].warned_report);
    }
    check_resource_stability("platform.report", base, after);
    CHECK(is_valid_ofd_zip(target));

    std::vector<unsigned char> input_after;
    CHECK(read_bytes(pdf, input_after));
    CHECK(input_after == input_before);
    CHECK(count_temp_leftovers(dir) == 0);

    run_recovery(dir);

    fs::remove_all(dir, ec);
    CHECK(!ec);
}

// 非异常故障：force_failure("pipeline.subset_failed") 模拟子集算法返回失败。
struct ForcedSubsetOutcome {
    bool prepared = false;
    bool hit = false;
    bool logged_warning = false;
    ofdium_error_code code = OFDIUM_ERR_INTERNAL;
};

// 每次迭代先把目标改写为哨兵，强制子集失败成功提交后必须替换为有效 OFD。
ForcedSubsetOutcome run_forced_subset_failure(const fs::path& pdf, const fs::path& target, bool with_log)
{
    ForcedSubsetOutcome outcome;
    outcome.prepared = write_text(target, "OFDIUM-SENTINEL-SUBSET-FAIL");
    if (!outcome.prepared) return outcome;
    std::string warning_log;
    ofdium::testing::reset_fault();
    ofdium::testing::arm_fault("pipeline.subset_failed");
    const ConvertResult r = convert_file(pdf, target, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO,
                                         with_log ? &warning_log : nullptr);
    outcome.hit = ofdium::testing::fault_hit();
    outcome.code = r.code;
    // D-51：WARNING 日志必须带稳定原因码 FONT_SUBSET_FAILED，而非仅有自由文本描述。
    outcome.logged_warning = with_log && warning_log.find("FONT_SUBSET_FAILED") != std::string::npos;
    ofdium::testing::reset_fault();
    return outcome;
}

// 断言强制子集失败后的输出：合法 OFD、字体资源为完整字体程序、报告 subset:false 且含全局告警。
void check_forced_subset_output(const fs::path& target, uint64_t full_font_size)
{
    CHECK(is_valid_ofd_zip(target));
    uint16_t method = 0;
    uint32_t uncompressed_size = 0;
    const bool found = find_zip_entry(target, "Doc_0/Res/font_0.ttf", method, uncompressed_size);
    CHECK(found);
    CHECK(found && static_cast<uint64_t>(uncompressed_size) == full_font_size);

    std::string report;
    const bool have_report = read_report_text(target, report);
    CHECK(have_report);
    if (!have_report) return;
    CHECK(report.find("\"result\": { \"error\": \"OK\", \"error_code\": 0") != std::string::npos);
    CHECK(report.find("\"strategy\": \"embedded\", \"subset\": false") != std::string::npos);
    CHECK(report.find("\"strategy\": \"embedded\", \"subset\": true") == std::string::npos);
    CHECK(report.find("\"code\": \"FONT_SUBSET_FAILED\", \"page\": null") != std::string::npos);
    CHECK(report.find("\"warning_count\": 1,") != std::string::npos);
}

void test_subset_failure_fallback()
{
    const fs::path dir = g_temp_root / "pipeline_subset_failed";
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);
    const fs::path pdf = data_dir() / "embedded_font.pdf";
    const fs::path normal = dir / "normal.ofd";
    const fs::path forced_log = dir / "forced_log.ofd";
    const fs::path forced_nolog = dir / "forced_nolog.ofd";

    // 完整字体原始长度来自夹具 FontFile2 的 /Length1；用于区分整字体与子集资源。
    uint64_t full_font_size = 0;
    CHECK(read_pdf_font_length1(pdf, full_font_size));
    CHECK(full_font_size > 0);

    // 正常基线：子集确实缩小资源，报告 subset:true，且无 FONT_SUBSET_FAILED。
    const ConvertResult base = convert_file(pdf, normal, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    CHECK(base.code == OFDIUM_OK);
    CHECK(is_valid_ofd_zip(normal));
    uint16_t base_method = 0;
    uint32_t base_subset_size = 0;
    const bool base_found = find_zip_entry(normal, "Doc_0/Res/font_0.ttf", base_method, base_subset_size);
    CHECK(base_found);
    CHECK(base_found && base_subset_size > 0 && static_cast<uint64_t>(base_subset_size) < full_font_size);
    {
        std::string report;
        const bool have_report = read_report_text(normal, report);
        CHECK(have_report);
        if (have_report) {
            CHECK(report.find("\"strategy\": \"embedded\", \"subset\": true") != std::string::npos);
            CHECK(report.find("FONT_SUBSET_FAILED") == std::string::npos);
        }
    }

    // 预热有/无日志回调两条路径：转换成功、整字体实际保留；日志 WARNING 必须含 FONT_SUBSET_FAILED 字面码，
    // 报告（含无日志回调路径）仍写全局 FONT_SUBSET_FAILED 告警。
    const ForcedSubsetOutcome warm_log = run_forced_subset_failure(pdf, forced_log, true);
    CHECK(warm_log.prepared);
    CHECK(warm_log.hit);
    CHECK(warm_log.code == OFDIUM_OK);
    CHECK(warm_log.logged_warning);
    check_forced_subset_output(forced_log, full_font_size);

    const ForcedSubsetOutcome warm_nolog = run_forced_subset_failure(pdf, forced_nolog, false);
    CHECK(warm_nolog.prepared);
    CHECK(warm_nolog.hit);
    CHECK(warm_nolog.code == OFDIUM_OK);
    CHECK(!warm_nolog.logged_warning);
    check_forced_subset_output(forced_nolog, full_font_size);
    CHECK(count_temp_leftovers(dir) == 0);

    // 稳态重复：交替有/无日志回调，报告仍须写入全局告警，且无句柄/CRT 持续泄漏。
    const ResourceSnapshot before = take_resource_snapshot();
    constexpr int kRepeat = 4;
    ForcedSubsetOutcome outcomes[kRepeat];
    for (int i = 0; i < kRepeat; ++i) {
        const bool with_log = (i % 2) == 0;
        outcomes[i] = run_forced_subset_failure(pdf, with_log ? forced_log : forced_nolog, with_log);
    }
    const ResourceSnapshot after = take_resource_snapshot();

    std::fprintf(stderr, "[CASE] %-22s fixture=%-18s warm_rc=%-2d warm_hit=%d repeat=%d\n",
                 "pipeline.subset_failed", "embedded_font.pdf", static_cast<int>(warm_log.code),
                 warm_log.hit ? 1 : 0, kRepeat);
    for (int i = 0; i < kRepeat; ++i) {
        const bool with_log = (i % 2) == 0;
        CHECK(outcomes[i].prepared);
        CHECK(outcomes[i].hit);
        CHECK(outcomes[i].code == OFDIUM_OK);
        CHECK(outcomes[i].logged_warning == with_log);
    }
    check_resource_stability("pipeline.subset_failed", before, after);
    check_forced_subset_output(forced_log, full_font_size);
    check_forced_subset_output(forced_nolog, full_font_size);
    CHECK(count_temp_leftovers(dir) == 0);

    // 解除布防后恢复：同进程再次正常子集化，字体资源回到子集大小且不再告警。
    {
        ofdium::testing::reset_fault();
        const fs::path recovered = dir / "recovered.ofd";
        std::string recovery_log;
        const ConvertResult r =
            convert_file(pdf, recovered, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO, &recovery_log);
        CHECK(r.code == OFDIUM_OK);
        CHECK(recovery_log.empty());
        CHECK(is_valid_ofd_zip(recovered));
        uint16_t method = 0;
        uint32_t uncompressed_size = 0;
        const bool found = find_zip_entry(recovered, "Doc_0/Res/font_0.ttf", method, uncompressed_size);
        CHECK(found);
        CHECK(found && uncompressed_size == base_subset_size);
        std::string report;
        const bool have_report = read_report_text(recovered, report);
        CHECK(have_report);
        if (have_report) {
            CHECK(report.find("\"strategy\": \"embedded\", \"subset\": true") != std::string::npos);
            CHECK(report.find("FONT_SUBSET_FAILED") == std::string::npos);
        }
    }

    fs::remove_all(dir, ec);
    CHECK(!ec);
}

// D-53：AUTO 回退在渲染前释放失效矢量载荷（含容量），并保留链接、诊断与扫描 DPI 提示。
// 通过非抛出观测探针在“渲染前”读取容器元素与容量之和，要求为 0；成功与失败路径都覆盖。
void test_auto_fallback_release()
{
    using namespace ofdium::testing;
    const fs::path dir = g_temp_root / "auto_fallback_release";
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);

    // 1) 链接页因操作预算触发 AUTO 回退：释放先于渲染，链接注释与回退诊断保留。
    {
        const fs::path pdf = dir / "linked.pdf";
        const fs::path out = dir / "linked.ofd";
        CHECK(write_text(pdf, build_rects_pdf(200.0, true)));
        reset_fault();
        arm_observe("pipeline.auto_pre_render_ir");
        const ConvertResult r = convert_file(pdf, out, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO, nullptr, 1);
        const bool observed = observe_hit();
        const uint64_t residue = observed_value();
        reset_fault();
        CHECK(r.code == OFDIUM_OK);
        CHECK(observed);
        CHECK(residue == 0);
        CHECK(is_valid_ofd_zip(out));
        CHECK(file_contains(out, "Doc_0/Annotations/Page_0.xml"));
        std::string report;
        CHECK(read_report_text(out, report));
        CHECK(report.find("\"mode\": \"raster_fallback\"") != std::string::npos);
        CHECK(report.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
    }

    // 2) 扫描样式页：源图 DPI 提示（144 > fallback_dpi 72）与 scan_page 必须在释放 images 前提取并保留，
    //    回退渲染使用源图 DPI 而不是退回到 72。
    {
        const fs::path pdf = dir / "scan_budget.pdf";
        const fs::path out = dir / "scan_budget.ofd";
        CHECK(write_text(pdf, build_scan_page_pdf()));
        reset_fault();
        arm_observe("pipeline.auto_pre_render_ir");
        const ConvertResult r = convert_file(pdf, out, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO, nullptr, 1, 72);
        const bool observed = observe_hit();
        const uint64_t residue = observed_value();
        reset_fault();
        CHECK(r.code == OFDIUM_OK);
        CHECK(observed);
        CHECK(residue == 0);
        CHECK(is_valid_ofd_zip(out));
        std::string report;
        CHECK(read_report_text(out, report));
        CHECK(report.find("\"mode\": \"raster_fallback\"") != std::string::npos);
        CHECK(report.find("\"scan_page\": true") != std::string::npos);
        CHECK(report.find("\"raster_dpi\": 144") != std::string::npos);
        CHECK(report.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
    }

    // 3) 真实回退成功路径（SOFT_MASK）：诊断仍写入报告；观测确认释放发生在渲染之前。
    const fs::path soft_pdf = data_dir() / "group_softmask.pdf";
    {
        const fs::path out = dir / "soft_ok.ofd";
        reset_fault();
        arm_observe("pipeline.auto_pre_render_ir");
        const ConvertResult r = convert_file(soft_pdf, out, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
        const bool observed = observe_hit();
        const uint64_t residue = observed_value();
        reset_fault();
        CHECK(r.code == OFDIUM_OK);
        CHECK(observed);
        CHECK(residue == 0);
        CHECK(is_valid_ofd_zip(out));
        std::string report;
        CHECK(read_report_text(out, report));
        CHECK(report.find("\"mode\": \"raster_fallback\"") != std::string::npos);
        CHECK(report.find("SOFT_MASK") != std::string::npos);
    }

    // 4) 回退渲染返回失败（大页面像素预算在 72 DPI 仍无法满足）：释放已先发生，
    //    失败报告保留回退原因诊断，旧目标保持不变且不残留原子写临时文件。
    {
        const fs::path big_pdf = dir / "big_budget.pdf";
        const fs::path out = dir / "big_budget_fail.ofd";
        CHECK(write_text(big_pdf, build_rects_pdf(2000.0, false)));
        const std::string sentinel = "OFDIUM-SENTINEL-AUTO-RELEASE";
        CHECK(write_text(out, sentinel));
        reset_fault();
        arm_observe("pipeline.auto_pre_render_ir");
        // max_ops_per_page=1 触发 AUTO 回退；max_raster_pixels=1000000 是 ABI 允许的最小预算，
        // 对 2000x2000pt 页面在 72 DPI 需要 4,000,000 像素，会在调用渲染前返回预算失败。
        const ConvertResult r =
            convert_file(big_pdf, out, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO, nullptr, 1, 72, 1000000);
        const bool observed = observe_hit();
        const uint64_t residue = observed_value();
        reset_fault();
        CHECK(r.code == OFDIUM_ERR_BUDGET_EXCEEDED);
        CHECK(observed);
        CHECK(residue == 0);
        CHECK(std::string(r.message).find("raster fallback failed") != std::string::npos);
        std::vector<unsigned char> target;
        CHECK(read_bytes(out, target));
        CHECK(std::string(target.begin(), target.end()) == sentinel);
        std::string report;
        CHECK(read_report_text(out, report));
        CHECK(report.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
        CHECK(report.find("RASTER_RENDER_FAILED") != std::string::npos);
        CHECK(count_temp_leftovers(dir) == 0);
    }

    // 5) 回退渲染抛 OOM（engine.render 故障）：异常前释放已完成；失败码精确为 OUT_OF_MEMORY，
    //    旧目标保持不变、无残留临时文件。
    {
        const fs::path out = dir / "soft_render_throw.ofd";
        const std::string sentinel = "OFDIUM-SENTINEL-AUTO-RENDER-THROW";
        CHECK(write_text(out, sentinel));
        reset_fault();
        arm_fault("engine.render");
        arm_observe("pipeline.auto_pre_render_ir");
        const ConvertResult r = convert_file(soft_pdf, out, OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
        const bool observed = observe_hit();
        const uint64_t residue = observed_value();
        const bool render_hit = fault_hit();
        reset_fault();
        CHECK(r.code == OFDIUM_ERR_OUT_OF_MEMORY);
        CHECK(render_hit);
        CHECK(observed);
        CHECK(residue == 0);
        std::vector<unsigned char> target;
        CHECK(read_bytes(out, target));
        CHECK(std::string(target.begin(), target.end()) == sentinel);
        std::string report;
        CHECK(read_report_text(out, report));
        CHECK(report.find("OUT_OF_MEMORY") != std::string::npos);
        CHECK(count_temp_leftovers(dir) == 0);
    }

    // 6) 非回退矢量页不得触发预渲染释放观测点（避免无谓改动正常矢量路径）。
    {
        const fs::path out = dir / "simple_vector.ofd";
        reset_fault();
        arm_observe("pipeline.auto_pre_render_ir");
        const ConvertResult r = convert_file(data_dir() / "simple.pdf", out, OFDIUM_MODE_AUTO);
        const bool observed = observe_hit();
        reset_fault();
        CHECK(r.code == OFDIUM_OK);
        CHECK(!observed);
    }

    fs::remove_all(dir, ec);
    CHECK(!ec);
}

}  // namespace

int main()
{
    using namespace ofdium::testing;
    test_probe_semantics();

    g_temp_root = make_temp_root();
    CHECK(!g_temp_root.empty());
    if (g_temp_root.empty()) {
        std::fprintf(stderr, "cannot create temp directory\n");
        return 1;
    }

    // 基准正常转换，确认夹具与基础链路可用。
    {
        const fs::path dir = g_temp_root / "baseline";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path out = dir / "baseline.ofd";
        const ConvertResult r = convert_file(data_dir() / "simple.pdf", out, OFDIUM_MODE_AUTO);
        CHECK(r.code == OFDIUM_OK);
        CHECK(is_valid_ofd_zip(out));
        CHECK(report_exists_and_nonempty(out));
        fs::remove_all(dir, ec);
    }

    test_precommit_fault("capture.device", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("capture.callback", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("capture.image", "scan_flate.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("capture.font", "cff_raw.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_PREFER_TEXT);
    test_precommit_fault("capture.links", "structure.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("engine.render", "simple.pdf", OFDIUM_MODE_RASTER, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("engine.outline", "structure.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("platform.hash", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("writer.deflate", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("writer.spool", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("platform.write", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_precommit_fault("writer.write", "simple.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_report_fault();

    // R03～05 增补：子集化 OOM 精确失败（旧目标保护与恢复）及非异常子集失败回退整字体（D-51）。
    test_precommit_fault("pipeline.subset", "embedded_font.pdf", OFDIUM_MODE_AUTO, OFDIUM_FONT_POLICY_AUTO);
    test_subset_failure_fallback();

    // D-53：AUTO 回退渲染前释放失效矢量载荷；预渲染故障点验证错误边界与既有目标保护。
    test_auto_fallback_release();
    test_precommit_fault("pipeline.auto_pre_render", "group_softmask.pdf", OFDIUM_MODE_AUTO,
                         OFDIUM_FONT_POLICY_AUTO);

    // 清理全局临时根目录，残留句柄会导致删除失败。
    std::error_code ec;
    fs::remove_all(g_temp_root, ec);
    CHECK(!ec);

    std::fprintf(stderr, "ofdium_test_faults: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
