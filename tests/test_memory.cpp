// P0 内存/句柄稳定性测试：直接调用生产 DLL，覆盖 T01/T02/T04。
// 设计约束：
// - 仅使用本进程唯一专属工作目录，不修改 tests/data 等历史数据，可与其它测试并发运行。
// - 预热全部路径后，在 Debug 构建中以 _CrtMemCheckpoint 对共享 Debug CRT 堆做精确差（零容忍）；
//   Private Bytes 与 HANDLE 作为跨 CRT/原生分配的兜底趋势断言，不做按次数放大的宽松阈值。
// - 测试自身的路径、选项与字符串均在预热前构造；测量区间内只让 DLL 与被测路径产生持久分配。
#include <ofdium/ofdium.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#if defined(__SANITIZE_ADDRESS__)
#define OFDIUM_TEST_ASAN 1
#else
#define OFDIUM_TEST_ASAN 0
#endif

// ASan 的分配器 quarantine 与 Debug CRT 堆统计、Private Bytes 阈值不可混用：
// ASan 下由 ASan 负责地址/泄漏检测，Private Bytes 仅记录观测值。
#if defined(_DEBUG) && !OFDIUM_TEST_ASAN
#define OFDIUM_TEST_CRT_TRACKING 1
#include <crtdbg.h>
#else
#define OFDIUM_TEST_CRT_TRACKING 0
#endif

#ifndef OFDIUM_TEST_DATA_DIR
#error "OFDIUM_TEST_DATA_DIR must be defined by the test build"
#endif

#include <algorithm>
#include <array>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace ofdium;

namespace {

constexpr uint32_t kMtThreads = 4;
constexpr uint32_t kMtFixtures = 4;
// 固定 OS 分配器抖动上限（64 KiB），不随调用次数放大；Debug CRT 堆差另以零容忍断言。
constexpr int64_t kPrivateGrowthLimitBytes = 64 * 1024;
constexpr const char* kOldTargetContent = "OLD-TARGET-CONTENT";

int g_failures = 0;

void check(bool ok, const char* expr, int line)
{
    if (!ok) {
        std::fprintf(stderr, "CHECK failed at line %d: %s\n", line, expr);
        ++g_failures;
    }
}

void check_detail(bool ok, const char* expr, int line, const char* detail)
{
    if (!ok) {
        std::fprintf(stderr, "CHECK failed at line %d: %s (%s)\n", line, expr, detail == nullptr ? "" : detail);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define CHECK_DETAIL(expr, detail) check_detail((expr), #expr, __LINE__, (detail))

struct Paths {
    std::wstring wide;
    std::string narrow;
};

std::wstring widen_acp(const std::string& text)
{
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text.c_str(), -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    if (MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text.c_str(), -1, out.data(), needed) <= 0) return {};
    return out;
}

std::string narrow_acp(const std::wstring& text)
{
    if (text.empty()) return {};
    const int needed = WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    if (WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, out.data(), needed, nullptr, nullptr) <= 0) return {};
    return out;
}

std::wstring join_path(const std::wstring& dir, const wchar_t* child)
{
    if (dir.empty()) return std::wstring(child);
    const wchar_t last = dir.back();
    if (last == L'\\' || last == L'/') return dir + child;
    return dir + L"\\" + child;
}

Paths make_paths(const std::wstring& wide)
{
    return Paths{wide, narrow_acp(wide)};
}

Paths make_report_paths(const Paths& output)
{
    return make_paths(output.wide + L".report.json");
}

bool file_exists(const Paths& path)
{
    return !path.wide.empty() && GetFileAttributesW(path.wide.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool path_is_directory(const Paths& path)
{
    const DWORD attrs = GetFileAttributesW(path.wide.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool write_whole_file(const Paths& path, const void* data, size_t size)
{
    HANDLE h = CreateFileW(path.wide.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const auto* ptr = static_cast<const unsigned char*>(data);
    size_t remaining = size;
    bool ok = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }
    if (!CloseHandle(h)) ok = false;
    return ok;
}

bool write_text_file(const Paths& path, const char* text)
{
    return write_whole_file(path, text, std::strlen(text));
}

bool file_equals_text(const Paths& path, const char* expected)
{
    const size_t expected_size = std::strlen(expected);
    HANDLE h = CreateFileW(path.wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != 0 && size.QuadPart == static_cast<LONGLONG>(expected_size);
    if (ok) {
        std::vector<char> buf(expected_size);
        DWORD read = 0;
        if (!ReadFile(h, buf.data(), static_cast<DWORD>(expected_size), &read, nullptr) || read != expected_size ||
            std::memcmp(buf.data(), expected, expected_size) != 0) {
            ok = false;
        }
    }
    CloseHandle(h);
    return ok;
}

bool file_starts_with_pk(const Paths& path)
{
    HANDLE h = CreateFileW(path.wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    unsigned char magic[4] = {0, 0, 0, 0};
    DWORD read = 0;
    const bool ok = ReadFile(h, magic, 4, &read, nullptr) != 0 && read == 4 && magic[0] == 'P' && magic[1] == 'K';
    CloseHandle(h);
    return ok;
}

// 报告开头即包含 error 字段；读取前 4096 字节足以覆盖本测试断言的稳定字段，避免为校验分配内存。
bool file_contains(const Paths& path, const char* needle)
{
    HANDLE h = CreateFileW(path.wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[4097] = {0};
    DWORD read = 0;
    const bool read_ok = ReadFile(h, buf, 4096, &read, nullptr) != 0;
    CloseHandle(h);
    if (!read_ok) return false;
    buf[read] = '\0';
    return std::strstr(buf, needle) != nullptr;
}

uint32_t count_temp_files(const Paths& pattern)
{
    WIN32_FIND_DATAW data{};
    HANDLE h = FindFirstFileW(pattern.wide.c_str(), &data);
    if (h == INVALID_HANDLE_VALUE) return 0;
    uint32_t count = 0;
    do {
        ++count;
    } while (FindNextFileW(h, &data) != 0);
    FindClose(h);
    return count;
}

bool create_truncated_copy(const Paths& source, const Paths& destination)
{
    HANDLE h = CreateFileW(source.wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 64) {
        CloseHandle(h);
        return false;
    }
    const DWORD keep = static_cast<DWORD>(size.QuadPart / 2);
    std::vector<unsigned char> bytes(static_cast<size_t>(keep));
    DWORD total = 0;
    bool ok = true;
    while (total < keep) {
        DWORD got = 0;
        if (!ReadFile(h, bytes.data() + total, keep - total, &got, nullptr) || got == 0) {
            ok = false;
            break;
        }
        total += got;
    }
    CloseHandle(h);
    if (!ok) return false;
    return write_whole_file(destination, bytes.data(), bytes.size());
}

class WorkDir {
public:
    WorkDir() = default;
    WorkDir(const WorkDir&) = delete;
    WorkDir& operator=(const WorkDir&) = delete;
    ~WorkDir()
    {
        if (!path_.empty()) (void)cleanup();
    }

    bool create()
    {
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::current_path(ec);
        if (ec) return false;
        const std::wstring base_w = base.wstring();
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        const unsigned long long tick = static_cast<unsigned long long>(GetTickCount64());
        const unsigned long long nonce = static_cast<unsigned long long>(counter.QuadPart) & 0xFFFFu;
        const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
        for (unsigned attempt = 0; attempt < 256; ++attempt) {
            const std::wstring name = L"ofdium_memory_" + std::to_wstring(pid) + L"_" + std::to_wstring(tick) + L"_" +
                                      std::to_wstring(nonce) + L"_" + std::to_wstring(attempt);
            std::wstring candidate = join_path(base_w, name.c_str());
            if (CreateDirectoryW(candidate.c_str(), nullptr)) {
                path_ = std::move(candidate);
                return true;
            }
            if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
        }
        return false;
    }

    bool cleanup()
    {
        if (path_.empty()) return true;
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        if (ec) return false;
        path_.clear();
        return true;
    }

    const std::wstring& path() const { return path_; }

private:
    std::wstring path_;
};

struct Metrics {
    uint64_t private_bytes = 0;
    uint32_t handles = 0;
#if OFDIUM_TEST_CRT_TRACKING
    _CrtMemState crt{};
#endif
};

struct Delta {
    int64_t crt_blocks = 0;
    int64_t crt_bytes = 0;
    int64_t private_bytes = 0;
    int64_t handles = 0;
};

bool capture_metrics(Metrics& metrics)
{
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                              sizeof(memory))) {
        return false;
    }
    metrics.private_bytes = static_cast<uint64_t>(memory.PrivateUsage);
    DWORD handle_count = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &handle_count)) return false;
    metrics.handles = static_cast<uint32_t>(handle_count);
#if OFDIUM_TEST_CRT_TRACKING
    _CrtMemCheckpoint(&metrics.crt);
#endif
    return true;
}

bool capture_private_bytes(uint64_t& bytes)
{
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                              sizeof(memory))) {
        return false;
    }
    bytes = static_cast<uint64_t>(memory.PrivateUsage);
    return true;
}

#if OFDIUM_TEST_CRT_TRACKING
struct CrtDelta {
    int64_t blocks = 0;
    int64_t bytes = 0;
};

CrtDelta crt_delta(const _CrtMemState& before, const _CrtMemState& after)
{
    CrtDelta delta;
    // 只统计存活块（跳过 _FREE_BLOCK）；lTotalCount/lHighWaterCount 在不同 UCRT 版本含义不稳定，
    // 直接累加各类型计数与字节差更精确。
    for (int i = _NORMAL_BLOCK; i < _MAX_BLOCKS; ++i) {
        delta.blocks += static_cast<int64_t>(after.lCounts[i]) - static_cast<int64_t>(before.lCounts[i]);
        delta.bytes += static_cast<int64_t>(after.lSizes[i]) - static_cast<int64_t>(before.lSizes[i]);
    }
    return delta;
}

bool self_check_crt_tracking()
{
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF);
    _CrtMemState before{}, allocated{}, freed{};
    _CrtMemCheckpoint(&before);
    void* block = std::malloc(128);
    if (block != nullptr) std::memset(block, 0x5A, 128);
    _CrtMemCheckpoint(&allocated);
    const CrtDelta alloc_delta = crt_delta(before, allocated);
    std::free(block);
    _CrtMemCheckpoint(&freed);
    const CrtDelta freed_delta = crt_delta(before, freed);
    return block != nullptr && alloc_delta.blocks == 1 && alloc_delta.bytes == 128 && freed_delta.blocks == 0 &&
           freed_delta.bytes == 0;
}
#endif

Delta diff_metrics(const Metrics& before, const Metrics& after)
{
    Delta delta;
#if OFDIUM_TEST_CRT_TRACKING
    const CrtDelta crt = crt_delta(before.crt, after.crt);
    delta.crt_blocks = crt.blocks;
    delta.crt_bytes = crt.bytes;
#endif
    delta.private_bytes = static_cast<int64_t>(after.private_bytes) - static_cast<int64_t>(before.private_bytes);
    delta.handles = static_cast<int64_t>(after.handles) - static_cast<int64_t>(before.handles);
    return delta;
}


// 块级 Private Bytes 趋势判定；纯函数便于合成自检。
// 规则：
// 1) 连续 3 个块都增长超过 64 KiB，视为持续增长；
// 2) 扣除最大单次块增量后，剩余净增长仍超过 64 KiB 且大于该最大增量，亦视为持续增长；
// 3) 单个/两个连续台阶以及上下波动归入分配器扩容/trim，不判泄漏。
constexpr uint32_t kPrivateSustainedRun = 3;

struct PrivateTrend {
    int64_t net_growth = 0;
    int64_t largest_step = 0;
    int64_t residual = 0;
    uint32_t max_step_run = 0;
    bool sustained = false;
};

PrivateTrend evaluate_private_trend(uint64_t baseline_bytes, const uint64_t* samples, size_t sample_count)
{
    PrivateTrend trend;
    if (samples == nullptr || sample_count == 0) return trend;
    int64_t prev = static_cast<int64_t>(baseline_bytes);
    uint32_t step_run = 0;
    for (size_t i = 0; i < sample_count; ++i) {
        const int64_t current = static_cast<int64_t>(samples[i]);
        const int64_t step = current - prev;
        prev = current;
        if (step > trend.largest_step) trend.largest_step = step;
        if (step > kPrivateGrowthLimitBytes) {
            ++step_run;
            if (step_run > trend.max_step_run) trend.max_step_run = step_run;
        }
        else {
            step_run = 0;
        }
    }
    trend.net_growth = prev - static_cast<int64_t>(baseline_bytes);
    const int64_t positive_largest = std::max<int64_t>(0, trend.largest_step);
    trend.residual = std::max<int64_t>(0, trend.net_growth - positive_largest);
    const bool residual_growth = trend.residual > kPrivateGrowthLimitBytes && trend.residual > positive_largest;
    trend.sustained = trend.max_step_run >= kPrivateSustainedRun || residual_growth;
    return trend;
}

// 初筛触发复测的条件比最终“持续增长”判据更敏感：只要 residual > 64 KiB 就复测，
// 由同进程等负荷复测区分分配器台阶与真实泄漏。原 residual_growth 判据仍用于最终失败。
bool private_trend_needs_retest(const PrivateTrend& trend)
{
    return trend.sustained || trend.residual > kPrivateGrowthLimitBytes;
}

bool self_check_private_trend()
{
    constexpr uint64_t kBase = 64ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kStep = 512ULL * 1024ULL;
    constexpr uint64_t kSmall = 40ULL * 1024ULL;

    const std::array<uint64_t, 5> step_plateau = {kBase + kStep, kBase + kStep, kBase + kStep, kBase + kStep,
                                                  kBase + kStep};
    const std::array<uint64_t, 5> oscillator = {kBase + kStep, kBase, kBase + kStep, kBase, kBase + kStep};
    const std::array<uint64_t, 5> two_step_plateau = {kBase + 200 * 1024, kBase + 400 * 1024, kBase + 400 * 1024,
                                                      kBase + 400 * 1024, kBase + 400 * 1024};
    const std::array<uint64_t, 5> sustained_large = {kBase + 200 * 1024, kBase + 400 * 1024, kBase + 600 * 1024,
                                                     kBase + 800 * 1024, kBase + 1000 * 1024};
    const std::array<uint64_t, 5> sustained_small = {kBase + kSmall, kBase + 2 * kSmall, kBase + 3 * kSmall,
                                                     kBase + 4 * kSmall, kBase + 5 * kSmall};

    const PrivateTrend step_trend = evaluate_private_trend(kBase, step_plateau.data(), step_plateau.size());
    const PrivateTrend osc_trend = evaluate_private_trend(kBase, oscillator.data(), oscillator.size());
    const PrivateTrend two_trend = evaluate_private_trend(kBase, two_step_plateau.data(), two_step_plateau.size());
    const bool ok_step = !step_trend.sustained && !private_trend_needs_retest(step_trend);
    const bool ok_osc = !osc_trend.sustained && !private_trend_needs_retest(osc_trend);
    // 两次台阶虽不是持续增长，但 residual > 64 KiB 必须触发初筛复测。
    const bool ok_two = !two_trend.sustained && private_trend_needs_retest(two_trend);
    const bool ok_large = evaluate_private_trend(kBase, sustained_large.data(), sustained_large.size()).sustained;
    const bool ok_small = evaluate_private_trend(kBase, sustained_small.data(), sustained_small.size()).sustained;
    return ok_step && ok_osc && ok_two && ok_large && ok_small;
}

ofdium_options make_default_options()
{
    ofdium_options options{};
    ofdium_options_init(&options);
    return options;
}

struct TestContext {
    std::wstring work;
    Paths temp_pattern;

    Paths simple_in;
    Paths image_in;
    Paths font_in;
    Paths encrypted_in;
    Paths pattern_in;
    Paths corrupt_in;

    Paths normal_out;
    Paths image_out;
    Paths font_out;
    Paths raster_out;
    Paths corrupt_out;
    Paths password_out;
    Paths password_recovery_out;
    Paths output_fail_out;
    Paths recovery_out;

    Paths normal_report;
    Paths image_report;
    Paths font_report;
    Paths raster_report;
    Paths corrupt_report;
    Paths password_report;
    Paths password_recovery_report;
    Paths recovery_report;

    std::array<Paths, 4> cancel_outs;
    std::array<Paths, 4> cancel_reports;

    Paths old_cancel_out;
    Paths old_fail_out;
    Paths old_cancel_report;
    Paths old_fail_report;
    Paths locked_out;
    Paths locked_report;
    Paths report_unwritable_out;
    Paths report_unwritable_report;
    Paths writing_report_out;
    Paths writing_report_report;

    std::array<std::array<Paths, kMtFixtures>, kMtThreads> mt_outs;
    std::array<std::array<Paths, kMtFixtures>, kMtThreads> mt_reports;
    std::array<const Paths*, kMtFixtures> mt_inputs{};
    std::array<ofdium_options, kMtFixtures> mt_options{};

    std::string wrong_password;
    std::string good_password;
    ofdium_options opt_default;
    ofdium_options opt_raster;
    ofdium_options opt_vector_only;
    ofdium_options opt_wrong_password;
    ofdium_options opt_good_password;
};

void build_context(TestContext& ctx, const std::wstring& data_root, const std::wstring& work)
{
    ctx.work = work;
    ctx.temp_pattern = make_paths(join_path(work, L"*.tmp"));
    ctx.simple_in = make_paths(join_path(data_root, L"simple.pdf"));
    ctx.image_in = make_paths(join_path(data_root, L"scan_flate.pdf"));
    ctx.font_in = make_paths(join_path(data_root, L"embedded_font.pdf"));
    ctx.encrypted_in = make_paths(join_path(data_root, L"encrypted_rc4.pdf"));
    ctx.pattern_in = make_paths(join_path(data_root, L"pattern_fill.pdf"));
    ctx.corrupt_in = make_paths(join_path(work, L"corrupt_truncated.pdf"));

    ctx.normal_out = make_paths(join_path(work, L"normal.ofd"));
    ctx.image_out = make_paths(join_path(work, L"image.ofd"));
    ctx.font_out = make_paths(join_path(work, L"font.ofd"));
    ctx.raster_out = make_paths(join_path(work, L"raster.ofd"));
    ctx.corrupt_out = make_paths(join_path(work, L"corrupt.ofd"));
    ctx.password_out = make_paths(join_path(work, L"password.ofd"));
    ctx.password_recovery_out = make_paths(join_path(work, L"password_recovery.ofd"));
    ctx.output_fail_out = make_paths(join_path(work, L"missing_output_dir\\out.ofd"));
    ctx.recovery_out = make_paths(join_path(work, L"recovery.ofd"));

    ctx.normal_report = make_report_paths(ctx.normal_out);
    ctx.image_report = make_report_paths(ctx.image_out);
    ctx.font_report = make_report_paths(ctx.font_out);
    ctx.raster_report = make_report_paths(ctx.raster_out);
    ctx.corrupt_report = make_report_paths(ctx.corrupt_out);
    ctx.password_report = make_report_paths(ctx.password_out);
    ctx.password_recovery_report = make_report_paths(ctx.password_recovery_out);
    ctx.recovery_report = make_report_paths(ctx.recovery_out);

    const wchar_t* cancel_names[4] = {L"cancel_opening.ofd", L"cancel_analyzing.ofd", L"cancel_converting.ofd",
                                      L"cancel_finalizing.ofd"};
    for (size_t i = 0; i < ctx.cancel_outs.size(); ++i) {
        ctx.cancel_outs[i] = make_paths(join_path(work, cancel_names[i]));
        ctx.cancel_reports[i] = make_report_paths(ctx.cancel_outs[i]);
    }

    ctx.old_cancel_out = make_paths(join_path(work, L"old_cancel.ofd"));
    ctx.old_fail_out = make_paths(join_path(work, L"old_fail.ofd"));
    ctx.old_cancel_report = make_report_paths(ctx.old_cancel_out);
    ctx.old_fail_report = make_report_paths(ctx.old_fail_out);
    ctx.locked_out = make_paths(join_path(work, L"locked_target.ofd"));
    ctx.locked_report = make_report_paths(ctx.locked_out);
    ctx.report_unwritable_out = make_paths(join_path(work, L"report_unwritable.ofd"));
    ctx.report_unwritable_report = make_report_paths(ctx.report_unwritable_out);
    ctx.writing_report_out = make_paths(join_path(work, L"writing_report_cancel.ofd"));
    ctx.writing_report_report = make_report_paths(ctx.writing_report_out);

    for (uint32_t tid = 0; tid < kMtThreads; ++tid) {
        for (uint32_t slot = 0; slot < kMtFixtures; ++slot) {
            const std::wstring name = L"mt_w" + std::to_wstring(tid) + L"_s" + std::to_wstring(slot) + L".ofd";
            ctx.mt_outs[tid][slot] = make_paths(join_path(work, name.c_str()));
            ctx.mt_reports[tid][slot] = make_report_paths(ctx.mt_outs[tid][slot]);
        }
    }

    ctx.wrong_password = "wrong-password";
    ctx.good_password = "test123";
    ctx.opt_default = make_default_options();
    ctx.opt_raster = ctx.opt_default;
    ctx.opt_raster.mode = OFDIUM_MODE_RASTER;
    ctx.opt_raster.fallback_dpi = 72;
    ctx.opt_vector_only = ctx.opt_default;
    ctx.opt_vector_only.mode = OFDIUM_MODE_VECTOR_ONLY;
    ctx.opt_wrong_password = ctx.opt_default;
    ctx.opt_wrong_password.password = ctx.wrong_password.c_str();
    ctx.opt_good_password = ctx.opt_default;
    ctx.opt_good_password.password = ctx.good_password.c_str();

    ctx.mt_inputs = {&ctx.simple_in, &ctx.image_in, &ctx.font_in, &ctx.simple_in};
    ctx.mt_options = {ctx.opt_default, ctx.opt_default, ctx.opt_default, ctx.opt_raster};
}

struct Outcome {
    uint32_t calls = 0;
    uint32_t ok = 0;
    uint32_t fail = 0;
    uint32_t bad = 0;
    uint32_t recover_calls = 0;
    uint32_t recover_bad = 0;
};

void verify_outcome(const char* label, const Outcome& out)
{
    if (out.bad != 0 || out.recover_bad != 0) {
        char detail[256];
        std::snprintf(detail, sizeof(detail), "%s: calls=%u ok=%u fail=%u bad=%u recover=%u recover_bad=%u", label,
                      static_cast<unsigned>(out.calls), static_cast<unsigned>(out.ok), static_cast<unsigned>(out.fail),
                      static_cast<unsigned>(out.bad), static_cast<unsigned>(out.recover_calls),
                      static_cast<unsigned>(out.recover_bad));
        CHECK_DETAIL(out.bad == 0 && out.recover_bad == 0, detail);
    }
}

struct CancelCtx {
    int target_stage = -1;
    uint32_t callbacks = 0;
    uint32_t target_seen = 0;
    uint32_t after_cancel = 0;
    bool cancelled = false;
    bool bad_payload = false;
};

int OFDIUM_CALL cancel_progress_cb(const ofdium_progress* progress, void* user_data)
{
    auto* ctx = static_cast<CancelCtx*>(user_data);
    if (progress == nullptr || ctx == nullptr) {
        if (ctx != nullptr) ctx->bad_payload = true;
        return 1;
    }
    if (ctx->cancelled) {
        ++ctx->after_cancel;
        return 1;
    }
    ++ctx->callbacks;
    if (static_cast<int>(progress->stage) == ctx->target_stage) {
        ctx->cancelled = true;
        ++ctx->target_seen;
        return 1;
    }
    return 0;
}

struct LogCtx {
    uint32_t warnings = 0;
    uint32_t errors = 0;
    bool bad_payload = false;
    char last_warning[256] = {0};
};

void OFDIUM_CALL log_cb(ofdium_log_level level, const char* utf8_message, void* user_data)
{
    auto* ctx = static_cast<LogCtx*>(user_data);
    if (ctx == nullptr) return;
    if (utf8_message == nullptr) ctx->bad_payload = true;
    const char* message = utf8_message == nullptr ? "" : utf8_message;
    if (level == OFDIUM_LOG_WARNING) {
        ++ctx->warnings;
        std::snprintf(ctx->last_warning, sizeof(ctx->last_warning), "%s", message);
    }
    else if (level == OFDIUM_LOG_ERROR) {
        ++ctx->errors;
    }
}

void add_recovery(TestContext& ctx, Outcome& out, const Paths& output, const Paths& report)
{
    char error[256] = {0};
    const ofdium_error_code rc = ofdium_convert_file(ctx.simple_in.narrow.c_str(), output.narrow.c_str(),
                                                     &ctx.opt_default, nullptr, error, sizeof(error));
    ++out.recover_calls;
    if (rc != OFDIUM_OK || error[0] != '\0' || !file_starts_with_pk(output) || !file_contains(report, "\"error\": \"OK\"")) {
        ++out.recover_bad;
    }
}

Outcome do_success_loop(const Paths& input, const Paths& output, const Paths& report,
                        const ofdium_options& options, uint32_t count)
{
    Outcome out;
    char error[256] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        ++out.calls;
        error[0] = '\0';
        const ofdium_error_code rc = ofdium_convert_file(input.narrow.c_str(), output.narrow.c_str(), &options, nullptr,
                                                         error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_OK || error[0] != '\0' || !file_exists(output)) ++out.bad;
    }
    if (!file_starts_with_pk(output) || !file_exists(report) || !file_contains(report, "\"error\": \"OK\"")) ++out.bad;
    return out;
}

Outcome do_corrupt_loop(TestContext& ctx, uint32_t count)
{
    Outcome out;
    char error[256] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        ++out.calls;
        error[0] = '\0';
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.corrupt_in.narrow.c_str(), ctx.corrupt_out.narrow.c_str(), &ctx.opt_default, nullptr,
                                error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_ERR_OPEN_PDF || error[0] == '\0' || file_exists(ctx.corrupt_out)) ++out.bad;
    }
    if (file_exists(ctx.corrupt_out) || !file_contains(ctx.corrupt_report, "\"error\": \"OPEN_PDF\"")) ++out.bad;
    add_recovery(ctx, out, ctx.recovery_out, ctx.recovery_report);
    return out;
}

Outcome do_password_loop(TestContext& ctx, uint32_t count)
{
    Outcome out;
    char error[256] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        ++out.calls;
        error[0] = '\0';
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.encrypted_in.narrow.c_str(), ctx.password_out.narrow.c_str(),
                                &ctx.opt_wrong_password, nullptr, error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_ERR_WRONG_PASSWORD || error[0] == '\0' || file_exists(ctx.password_out)) ++out.bad;
    }
    if (file_exists(ctx.password_out) || !file_contains(ctx.password_report, "\"error\": \"WRONG_PASSWORD\"")) ++out.bad;

    // 错误口令失败后，用正确口令恢复到独立输出路径，避免恢复产物污染错误场景的“无输出”断言。
    char recover_error[256] = {0};
    const ofdium_error_code recover_rc =
        ofdium_convert_file(ctx.encrypted_in.narrow.c_str(), ctx.password_recovery_out.narrow.c_str(),
                            &ctx.opt_good_password, nullptr, recover_error, sizeof(recover_error));
    ++out.recover_calls;
    if (recover_rc != OFDIUM_OK || recover_error[0] != '\0' || !file_starts_with_pk(ctx.password_recovery_out) ||
        !file_contains(ctx.password_recovery_report, "\"error\": \"OK\"")) {
        ++out.recover_bad;
    }
    return out;
}

Outcome do_cancel_loop(TestContext& ctx, size_t stage_index, ofdium_stage stage, uint32_t count)
{
    Outcome out;
    CancelCtx state;
    ofdium_callbacks callbacks;
    ofdium_callbacks_init(&callbacks);
    callbacks.on_progress = cancel_progress_cb;
    callbacks.user_data = &state;
    char error[256] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        ++out.calls;
        state = CancelCtx{};
        state.target_stage = static_cast<int>(stage);
        error[0] = '\0';
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.cancel_outs[stage_index].narrow.c_str(),
                                &ctx.opt_default, &callbacks, error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_ERR_CANCELLED || error[0] == '\0' || file_exists(ctx.cancel_outs[stage_index]) ||
            !state.cancelled || state.target_seen != 1 || state.after_cancel != 0 || state.bad_payload) {
            ++out.bad;
        }
    }
    if (file_exists(ctx.cancel_outs[stage_index]) ||
        !file_contains(ctx.cancel_reports[stage_index], "\"error\": \"CANCELLED\"")) {
        ++out.bad;
    }
    add_recovery(ctx, out, ctx.recovery_out, ctx.recovery_report);
    return out;
}

Outcome do_output_failure_loop(TestContext& ctx, uint32_t count)
{
    Outcome out;
    char error[256] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        ++out.calls;
        error[0] = '\0';
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.output_fail_out.narrow.c_str(), &ctx.opt_default,
                                nullptr, error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_ERR_IO || error[0] == '\0' || file_exists(ctx.output_fail_out)) ++out.bad;
    }
    add_recovery(ctx, out, ctx.recovery_out, ctx.recovery_report);
    return out;
}

Outcome do_old_target_retained(TestContext& ctx)
{
    Outcome out;
    if (!write_text_file(ctx.old_cancel_out, kOldTargetContent) || !write_text_file(ctx.old_fail_out, kOldTargetContent)) {
        ++out.bad;
        return out;
    }

    // 取消路径：已有目标必须保持原样，临时文件清理，报告记录 CANCELLED。
    {
        ++out.calls;
        CancelCtx state;
        state.target_stage = static_cast<int>(OFDIUM_STAGE_CONVERTING);
        ofdium_callbacks callbacks;
        ofdium_callbacks_init(&callbacks);
        callbacks.on_progress = cancel_progress_cb;
        callbacks.user_data = &state;
        char error[256] = {0};
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.old_cancel_out.narrow.c_str(), &ctx.opt_default,
                                &callbacks, error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_ERR_CANCELLED || error[0] == '\0' || !state.cancelled || state.after_cancel != 0 ||
            !file_equals_text(ctx.old_cancel_out, kOldTargetContent) ||
            !file_contains(ctx.old_cancel_report, "\"error\": \"CANCELLED\"") ||
            count_temp_files(ctx.temp_pattern) != 0) {
            ++out.bad;
        }
    }

    // 转换失败路径：VECTOR_ONLY 拒绝夹具，已有目标保持不变。
    {
        ++out.calls;
        char error[256] = {0};
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.pattern_in.narrow.c_str(), ctx.old_fail_out.narrow.c_str(), &ctx.opt_vector_only,
                                nullptr, error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_ERR_UNSUPPORTED_FEATURE || error[0] == '\0' ||
            !file_equals_text(ctx.old_fail_out, kOldTargetContent) ||
            !file_contains(ctx.old_fail_report, "\"error\": \"UNSUPPORTED_FEATURE\"") ||
            count_temp_files(ctx.temp_pattern) != 0) {
            ++out.bad;
        }
    }

    add_recovery(ctx, out, ctx.recovery_out, ctx.recovery_report);
    return out;
}

// T04：用不共享删除权限的句柄锁住既有目标，令 FINALIZING 的 MoveFileExW 真实失败。
Outcome do_locked_target(TestContext& ctx)
{
    Outcome out;
    if (!write_text_file(ctx.locked_out, kOldTargetContent)) {
        ++out.bad;
        return out;
    }

    HANDLE lock = CreateFileW(ctx.locked_out.wide.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        ++out.bad;
        return out;
    }

    ++out.calls;
    char error[256] = {0};
    const ofdium_error_code rc =
        ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.locked_out.narrow.c_str(), &ctx.opt_default, nullptr,
                            error, sizeof(error));
    if (rc == OFDIUM_OK) ++out.ok;
    else ++out.fail;
    // 必须是在最终原子替换阶段失败，而不是更早的参数/打开失败。
    if (rc != OFDIUM_ERR_IO || error[0] == '\0' || std::strstr(error, "replace output file") == nullptr ||
        count_temp_files(ctx.temp_pattern) != 0) {
        ++out.bad;
    }
    CloseHandle(lock);

    // 解锁后：旧内容未被替换，报告记录 IO；再次转换应成功覆盖目标。
    if (!file_equals_text(ctx.locked_out, kOldTargetContent) ||
        !file_contains(ctx.locked_report, "\"error\": \"IO\"")) {
        ++out.bad;
    }

    char recover_error[256] = {0};
    const ofdium_error_code recover_rc =
        ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.locked_out.narrow.c_str(), &ctx.opt_default, nullptr,
                            recover_error, sizeof(recover_error));
    ++out.recover_calls;
    if (recover_rc != OFDIUM_OK || recover_error[0] != '\0' || !file_starts_with_pk(ctx.locked_out) ||
        !file_contains(ctx.locked_report, "\"error\": \"OK\"")) {
        ++out.recover_bad;
    }
    return out;
}

Outcome do_report_unwritable(TestContext& ctx)
{
    Outcome out;
    LogCtx log_state;
    ofdium_callbacks callbacks;
    ofdium_callbacks_init(&callbacks);
    callbacks.on_log = log_cb;
    callbacks.user_data = &log_state;

    // 清理上一轮恢复阶段留下的同名报告文件，确保每轮都从“报告路径为目录”的初始状态开始。
    if (path_is_directory(ctx.report_unwritable_report)) {
        if (!RemoveDirectoryW(ctx.report_unwritable_report.wide.c_str())) {
            ++out.bad;
            return out;
        }
    }
    else if (file_exists(ctx.report_unwritable_report)) {
        if (!DeleteFileW(ctx.report_unwritable_report.wide.c_str())) {
            ++out.bad;
            return out;
        }
    }

    // 以同名目录占住 <ofd>.report.json，报告原子替换必然失败，但输出必须成功且只记录告警。
    if (!CreateDirectoryW(ctx.report_unwritable_report.wide.c_str(), nullptr)) {
        ++out.bad;
        return out;
    }
    {
        ++out.calls;
        char error[256] = {0};
        log_state = LogCtx{};
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.report_unwritable_out.narrow.c_str(), &ctx.opt_default,
                                &callbacks, error, sizeof(error));
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_OK || error[0] != '\0' || !file_starts_with_pk(ctx.report_unwritable_out) ||
            !path_is_directory(ctx.report_unwritable_report) || log_state.warnings == 0 ||
            std::strstr(log_state.last_warning, "failed to write report") == nullptr || log_state.bad_payload ||
            count_temp_files(ctx.temp_pattern) != 0) {
            ++out.bad;
        }
    }
    if (!RemoveDirectoryW(ctx.report_unwritable_report.wide.c_str())) {
        ++out.bad;
        return out;
    }

    // 恢复：报告路径可写后再次转换，输出与报告都成功。
    if (file_exists(ctx.report_unwritable_report)) {
        ++out.bad;
        return out;
    }
    {
        ++out.calls;
        char error[256] = {0};
        log_state = LogCtx{};
        const ofdium_error_code rc =
            ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.report_unwritable_out.narrow.c_str(), &ctx.opt_default,
                                &callbacks, error, sizeof(error));
        ++out.recover_calls;
        if (rc == OFDIUM_OK) ++out.ok;
        else ++out.fail;
        if (rc != OFDIUM_OK || error[0] != '\0' || log_state.warnings != 0 || log_state.bad_payload ||
            !file_starts_with_pk(ctx.report_unwritable_out) ||
            !file_contains(ctx.report_unwritable_report, "\"error\": \"OK\"")) {
            ++out.bad;
            ++out.recover_bad;
        }
    }
    return out;
}

// 已提交后的 WRITING_REPORT 阶段回调返回非零，不得改变成功状态，也不得再收到进度回调。
Outcome do_writing_report_cancel(TestContext& ctx)
{
    Outcome out;
    CancelCtx state;
    state.target_stage = static_cast<int>(OFDIUM_STAGE_WRITING_REPORT);
    ofdium_callbacks callbacks;
    ofdium_callbacks_init(&callbacks);
    callbacks.on_progress = cancel_progress_cb;
    callbacks.user_data = &state;
    char error[256] = {0};
    ++out.calls;
    const ofdium_error_code rc =
        ofdium_convert_file(ctx.simple_in.narrow.c_str(), ctx.writing_report_out.narrow.c_str(), &ctx.opt_default,
                            &callbacks, error, sizeof(error));
    if (rc == OFDIUM_OK) ++out.ok;
    else ++out.fail;
    if (rc != OFDIUM_OK || error[0] != '\0' || !state.cancelled || state.target_seen != 1 || state.after_cancel != 0 ||
        state.bad_payload || !file_starts_with_pk(ctx.writing_report_out) ||
        !file_contains(ctx.writing_report_report, "\"error\": \"OK\"") ||
        count_temp_files(ctx.temp_pattern) != 0) {
        ++out.bad;
    }
    return out;
}

struct WorkerResult {
    uint32_t calls = 0;
    uint32_t ok = 0;
    uint32_t fail = 0;
    uint32_t bad = 0;
};

void mt_worker(const TestContext& ctx, uint32_t tid, uint32_t rounds, WorkerResult& result)
{
    char error[256] = {0};
    for (uint32_t round = 0; round < rounds; ++round) {
        for (uint32_t slot = 0; slot < kMtFixtures; ++slot) {
            const Paths& input = *ctx.mt_inputs[slot];
            const Paths& output = ctx.mt_outs[tid][slot];
            ++result.calls;
            error[0] = '\0';
            const ofdium_error_code rc =
                ofdium_convert_file(input.narrow.c_str(), output.narrow.c_str(), &ctx.mt_options[slot], nullptr, error,
                                    sizeof(error));
            if (rc == OFDIUM_OK) {
                ++result.ok;
                if (error[0] != '\0' || !file_exists(output)) ++result.bad;
            }
            else {
                ++result.fail;
                ++result.bad;
            }
        }
    }
}

Outcome do_multi_thread(TestContext& ctx, uint32_t rounds)
{
    Outcome out;
    std::array<WorkerResult, kMtThreads> results{};
    {
        std::array<std::thread, kMtThreads> threads;
        for (uint32_t tid = 0; tid < kMtThreads; ++tid) {
            threads[tid] = std::thread(mt_worker, std::cref(ctx), tid, rounds, std::ref(results[tid]));
        }
        for (auto& thread : threads) {
            if (thread.joinable()) thread.join();
        }
    }
    for (uint32_t tid = 0; tid < kMtThreads; ++tid) {
        out.calls += results[tid].calls;
        out.ok += results[tid].ok;
        out.fail += results[tid].fail;
        out.bad += results[tid].bad;
        for (uint32_t slot = 0; slot < kMtFixtures; ++slot) {
            if (!file_starts_with_pk(ctx.mt_outs[tid][slot]) ||
                !file_contains(ctx.mt_reports[tid][slot], "\"error\": \"OK\"")) {
                ++out.bad;
            }
        }
    }
    return out;
}

void mt_block_worker(const TestContext& ctx, uint32_t tid, uint32_t total_rounds, uint32_t blocks,
                     WorkerResult& result, std::barrier<>& done, std::barrier<>& go)
{
    const uint32_t base_rounds = total_rounds / blocks;
    const uint32_t extra = total_rounds % blocks;
    for (uint32_t block = 0; block < blocks; ++block) {
        const uint32_t chunk_rounds = base_rounds + (block < extra ? 1u : 0u);
        mt_worker(ctx, tid, chunk_rounds, result);
        done.arrive_and_wait();
        go.arrive_and_wait();
    }
}

// 固定 4 个测试线程跨越多个等负荷块，避免把反复创建测试线程的栈/CRT 缓存计成 DLL 泄漏。
Outcome do_multi_thread_sampled(TestContext& ctx, uint32_t total_rounds, uint32_t blocks,
                                std::array<uint64_t, 5>& samples, uint32_t& captured, bool& samples_ok)
{
    Outcome out;
    samples_ok = true;
    captured = 0;
    std::array<WorkerResult, kMtThreads> results{};
    {
        std::barrier<> done(static_cast<std::ptrdiff_t>(kMtThreads + 1));
        std::barrier<> go(static_cast<std::ptrdiff_t>(kMtThreads + 1));
        std::array<std::thread, kMtThreads> threads;
        for (uint32_t tid = 0; tid < kMtThreads; ++tid) {
            threads[tid] = std::thread(mt_block_worker, std::cref(ctx), tid, total_rounds, blocks,
                                       std::ref(results[tid]), std::ref(done), std::ref(go));
        }
        for (uint32_t block = 0; block < blocks; ++block) {
            done.arrive_and_wait();
            if (!capture_private_bytes(samples[block])) {
                samples_ok = false;
            }
            captured = block + 1;
            go.arrive_and_wait();
        }
        for (auto& thread : threads) {
            if (thread.joinable()) thread.join();
        }
    }
    for (uint32_t tid = 0; tid < kMtThreads; ++tid) {
        out.calls += results[tid].calls;
        out.ok += results[tid].ok;
        out.fail += results[tid].fail;
        out.bad += results[tid].bad;
        for (uint32_t slot = 0; slot < kMtFixtures; ++slot) {
            if (!file_starts_with_pk(ctx.mt_outs[tid][slot]) ||
                !file_contains(ctx.mt_reports[tid][slot], "\"error\": \"OK\"")) {
                ++out.bad;
            }
        }
    }
    return out;
}

enum class Scenario : uint32_t {
    Normal,
    Image,
    Font,
    Raster,
    Corrupt,
    Password,
    CancelOpening,
    CancelAnalyzing,
    CancelConverting,
    CancelFinalizing,
    OutputFailure,
    OldTargetRetained,
    LockedTarget,
    ReportUnwritable,
    WritingReportCancel,
    MultiThread,
};

Outcome execute(TestContext& ctx, Scenario scenario, uint32_t count)
{
    switch (scenario) {
        case Scenario::Normal:
            return do_success_loop(ctx.simple_in, ctx.normal_out, ctx.normal_report, ctx.opt_default, count);
        case Scenario::Image:
            return do_success_loop(ctx.image_in, ctx.image_out, ctx.image_report, ctx.opt_default, count);
        case Scenario::Font:
            return do_success_loop(ctx.font_in, ctx.font_out, ctx.font_report, ctx.opt_default, count);
        case Scenario::Raster:
            return do_success_loop(ctx.simple_in, ctx.raster_out, ctx.raster_report, ctx.opt_raster, count);
        case Scenario::Corrupt:
            return do_corrupt_loop(ctx, count);
        case Scenario::Password:
            return do_password_loop(ctx, count);
        case Scenario::CancelOpening:
            return do_cancel_loop(ctx, 0, OFDIUM_STAGE_OPENING, count);
        case Scenario::CancelAnalyzing:
            return do_cancel_loop(ctx, 1, OFDIUM_STAGE_ANALYZING, count);
        case Scenario::CancelConverting:
            return do_cancel_loop(ctx, 2, OFDIUM_STAGE_CONVERTING, count);
        case Scenario::CancelFinalizing:
            return do_cancel_loop(ctx, 3, OFDIUM_STAGE_FINALIZING, count);
        case Scenario::OutputFailure:
            return do_output_failure_loop(ctx, count);
        case Scenario::OldTargetRetained:
            return do_old_target_retained(ctx);
        case Scenario::LockedTarget:
            return do_locked_target(ctx);
        case Scenario::ReportUnwritable:
            return do_report_unwritable(ctx);
        case Scenario::WritingReportCancel:
            return do_writing_report_cancel(ctx);
        case Scenario::MultiThread:
            return do_multi_thread(ctx, count);
    }
    return Outcome{};
}

struct Scale {
    uint32_t normal;
    uint32_t image;
    uint32_t font;
    uint32_t raster;
    uint32_t corrupt;
    uint32_t password;
    uint32_t cancel_each;
    uint32_t output_failure;
    uint32_t mt_rounds;
};

constexpr uint32_t kRetestRounds = 3;

struct Row {
    const char* name = "";
    Outcome outcome;
    Delta delta;
    uint64_t private_after = 0;
    uint32_t handles_after = 0;
    uint32_t temp_files = 0;
    uint32_t private_blocks = 0;
    int64_t private_largest_step = 0;
    int64_t private_residual = 0;
    uint32_t private_max_step_run = 0;
    bool private_can_trend = false;
    bool private_primary_sustained = false;
    bool crt_ok = false;
    bool handles_ok = false;
    bool private_ok = false;

    bool retest_performed = false;
    uint32_t retest_rounds = 0;
    uint32_t retest_load = 0;
    uint64_t retest_base = 0;
    std::array<uint64_t, kRetestRounds> retest_samples{};
    std::array<int64_t, kRetestRounds> retest_steps{};
    uint32_t retest_max_step_run = 0;
    int64_t retest_residual = 0;
    Outcome retest_outcome;
};

void merge_outcome(Outcome& dst, const Outcome& src)
{
    dst.calls += src.calls;
    dst.ok += src.ok;
    dst.fail += src.fail;
    dst.bad += src.bad;
    dst.recover_calls += src.recover_calls;
    dst.recover_bad += src.recover_bad;
}

void measure_scenario(TestContext& ctx, const Metrics& baseline, Scenario scenario, uint32_t count, const char* name,
                      Row& row, uint64_t& peak_private, bool force_retest)
{
    row = Row{};
    row.name = name;
    Metrics before;
    if (!capture_metrics(before)) {
        CHECK(false && "capture before metrics");
        ++row.outcome.bad;
        return;
    }

    // 常规场景拆成最多 5 个等负荷块；多线程场景保持同一组 4 个线程跨块运行（避免测试自身
    // 反复创建线程的栈缓存被误算作 DLL 增长）。特殊单次用例只观测。
    const bool can_trend = count > 0;
    const uint32_t blocks = can_trend ? std::min<uint32_t>(5, count) : 1;
    const uint32_t base_per_block = can_trend ? count / blocks : 1;
    const uint32_t extra = can_trend ? count % blocks : 0;
    const uint32_t retest_load = base_per_block;
    std::array<uint64_t, 5> samples{};
    bool samples_ok = true;
    Outcome total;
    if (scenario == Scenario::MultiThread && can_trend) {
        uint32_t captured = 0;
        const Outcome part = do_multi_thread_sampled(ctx, count, blocks, samples, captured, samples_ok);
        merge_outcome(total, part);
        if (captured != blocks) samples_ok = false;
    }
    else {
        for (uint32_t block = 0; block < blocks; ++block) {
            const uint32_t block_count = can_trend ? (base_per_block + (block < extra ? 1u : 0u)) : count;
            const Outcome part = execute(ctx, scenario, block_count);
            merge_outcome(total, part);
            if (!capture_private_bytes(samples[block])) {
                samples_ok = false;
            }
        }
    }
    row.outcome = total;
    row.private_blocks = blocks;
    row.private_can_trend = can_trend;
    verify_outcome(name, row.outcome);
    for (uint32_t block = 0; block < blocks; ++block) {
        if (samples_ok) peak_private = std::max(peak_private, samples[block]);
    }

    PrivateTrend primary;
    if (samples_ok) {
        primary = evaluate_private_trend(before.private_bytes, samples.data(), blocks);
    }
    row.private_largest_step = primary.largest_step;
    row.private_residual = primary.residual;
    row.private_max_step_run = primary.max_step_run;
    row.private_primary_sustained = primary.sustained;

    bool retest_resolved = true;
#if OFDIUM_TEST_ASAN
    // ASan quarantine 会保留已释放块，Private Bytes 只观测，不用于阈值判定。
    (void)force_retest;
    row.private_ok = samples_ok;
#else
    // 初筛触发：residual > 64 KiB 或已判定持续增长；非 ASan 且 --full 的 multi_thread
    // 无条件执行 3 轮同进程等负荷复测，确保完整规模下实际覆盖该路径。
    const bool needs_retest =
        can_trend && samples_ok && (force_retest || private_trend_needs_retest(primary));
    if (needs_retest) {
        // 复测仍采用原失败判据 retest_trend.sustained（连续 3 块增长，或 residual 超过 64 KiB
        // 且大于最大单次台阶）。多线程复测保持同一组 4 个线程跨 3 块。
        row.retest_performed = true;
        row.retest_rounds = kRetestRounds;
        row.retest_load = retest_load;
        row.retest_base = samples[blocks - 1];
        std::array<uint64_t, 5> retest_samples{};
        uint32_t retest_captured = 0;
        bool retest_samples_ok = true;
        Outcome retest_total;
        if (scenario == Scenario::MultiThread) {
            retest_total = do_multi_thread_sampled(ctx, retest_load * kRetestRounds, kRetestRounds, retest_samples,
                                                   retest_captured, retest_samples_ok);
        }
        else {
            for (uint32_t round = 0; round < kRetestRounds; ++round) {
                const Outcome part = execute(ctx, scenario, retest_load);
                merge_outcome(retest_total, part);
                if (!capture_private_bytes(retest_samples[round])) {
                    retest_samples_ok = false;
                }
                retest_captured = round + 1;
            }
        }
        row.retest_outcome = retest_total;
        char retest_label[96];
        std::snprintf(retest_label, sizeof(retest_label), "%s.retest", name);
        verify_outcome(retest_label, retest_total);
        int64_t prev = static_cast<int64_t>(row.retest_base);
        for (uint32_t round = 0; round < kRetestRounds; ++round) {
            row.retest_samples[round] = retest_samples[round];
            const int64_t current = static_cast<int64_t>(retest_samples[round]);
            row.retest_steps[round] = current - prev;
            prev = current;
            if (retest_samples_ok) peak_private = std::max(peak_private, retest_samples[round]);
        }
        const PrivateTrend retest_trend =
            evaluate_private_trend(row.retest_base, retest_samples.data(), kRetestRounds);
        row.retest_max_step_run = retest_trend.max_step_run;
        row.retest_residual = retest_trend.residual;
        const bool retest_ok = retest_samples_ok && retest_captured == kRetestRounds &&
                               retest_total.bad == 0 && retest_total.recover_bad == 0;
        retest_resolved = retest_ok && !retest_trend.sustained;
        row.private_ok = retest_resolved;
    }
    else {
        row.private_ok = samples_ok;
    }
#endif
    (void)retest_resolved;
    (void)retest_load;

    Metrics after;
    if (!capture_metrics(after)) {
        CHECK(false && "capture after metrics");
        ++row.outcome.bad;
        return;
    }
    row.delta = diff_metrics(before, after);
    row.private_after = after.private_bytes;
    row.handles_after = after.handles;
    row.temp_files = count_temp_files(ctx.temp_pattern);
    peak_private = std::max(peak_private, after.private_bytes);

#if OFDIUM_TEST_CRT_TRACKING
    row.crt_ok = row.delta.crt_blocks == 0 && row.delta.crt_bytes == 0;
#else
    row.crt_ok = true;
#endif
    row.handles_ok = row.delta.handles <= 0 && after.handles <= baseline.handles;

    char detail[480];
    std::snprintf(detail, sizeof(detail),
                  "%s: crt_blocks=%lld crt_bytes=%lld private_delta=%lld primary_sustained=%d primary_run=%u "
                  "primary_residual=%lld retest=%d retest_run=%u retest_residual=%lld handles_delta=%lld temp=%u",
                  name, static_cast<long long>(row.delta.crt_blocks), static_cast<long long>(row.delta.crt_bytes),
                  static_cast<long long>(row.delta.private_bytes), primary.sustained ? 1 : 0,
                  static_cast<unsigned>(row.private_max_step_run), static_cast<long long>(row.private_residual),
                  row.retest_performed ? 1 : 0, static_cast<unsigned>(row.retest_max_step_run),
                  static_cast<long long>(row.retest_residual), static_cast<long long>(row.delta.handles),
                  static_cast<unsigned>(row.temp_files));
    CHECK_DETAIL(row.crt_ok, detail);
    CHECK_DETAIL(row.handles_ok, detail);
    CHECK_DETAIL(row.private_ok, detail);
    CHECK_DETAIL(row.temp_files == 0, detail);
    CHECK_DETAIL(row.outcome.bad == 0 && row.outcome.recover_bad == 0, detail);
}

void print_header(bool full, const Scale& scale)
{
    std::printf("OFDium memory/handle test [%s]\n", full ? "FULL" : "SHORT");
    std::printf("scale: normal=%u image=%u font=%u raster=%u corrupt=%u wrong_password=%u cancel_each=%u "
                "output_failure=%u mt=%ux%u rounds (%u conversions/round)\n",
                static_cast<unsigned>(scale.normal), static_cast<unsigned>(scale.image),
                static_cast<unsigned>(scale.font), static_cast<unsigned>(scale.raster),
                static_cast<unsigned>(scale.corrupt), static_cast<unsigned>(scale.password),
                static_cast<unsigned>(scale.cancel_each), static_cast<unsigned>(scale.output_failure),
                static_cast<unsigned>(kMtThreads), static_cast<unsigned>(scale.mt_rounds),
                static_cast<unsigned>(kMtFixtures));
#if OFDIUM_TEST_ASAN
    std::printf("instrumentation: AddressSanitizer active; Private Bytes observation-only; HANDLE/recovery/residue "
                "checks active; Debug CRT assertions disabled\n");
#elif OFDIUM_TEST_CRT_TRACKING
    std::printf("instrumentation: Debug CRT exact heap delta + Private Bytes trend + HANDLE count\n");
#else
    std::printf("instrumentation: Release build (Debug CRT heap delta unavailable; Private Bytes trend + HANDLE)\n");
#endif
}

void run_warmup_pass(TestContext& ctx)
{
    // 每轮对常规场景各调用 3 次、多线程 2 轮，让字体/图像/线程栈等一次性分配器高水位在基线前形成。
    constexpr uint32_t kWarmupCalls = 3;
    constexpr uint32_t kWarmupMtRounds = 2;
    Outcome warm;
    warm = execute(ctx, Scenario::Normal, kWarmupCalls);
    verify_outcome("warmup.normal", warm);
    warm = execute(ctx, Scenario::Image, kWarmupCalls);
    verify_outcome("warmup.image", warm);
    warm = execute(ctx, Scenario::Font, kWarmupCalls);
    verify_outcome("warmup.font", warm);
    warm = execute(ctx, Scenario::Raster, kWarmupCalls);
    verify_outcome("warmup.raster", warm);
    warm = execute(ctx, Scenario::Corrupt, kWarmupCalls);
    verify_outcome("warmup.corrupt", warm);
    warm = execute(ctx, Scenario::Password, kWarmupCalls);
    verify_outcome("warmup.password", warm);
    warm = execute(ctx, Scenario::CancelOpening, kWarmupCalls);
    verify_outcome("warmup.cancel_opening", warm);
    warm = execute(ctx, Scenario::CancelAnalyzing, kWarmupCalls);
    verify_outcome("warmup.cancel_analyzing", warm);
    warm = execute(ctx, Scenario::CancelConverting, kWarmupCalls);
    verify_outcome("warmup.cancel_converting", warm);
    warm = execute(ctx, Scenario::CancelFinalizing, kWarmupCalls);
    verify_outcome("warmup.cancel_finalizing", warm);
    warm = execute(ctx, Scenario::OutputFailure, kWarmupCalls);
    verify_outcome("warmup.output_failure", warm);
    warm = execute(ctx, Scenario::OldTargetRetained, 0);
    verify_outcome("warmup.old_target", warm);
    warm = execute(ctx, Scenario::LockedTarget, 0);
    verify_outcome("warmup.locked_target", warm);
    warm = execute(ctx, Scenario::ReportUnwritable, 0);
    verify_outcome("warmup.report_unwritable", warm);
    warm = execute(ctx, Scenario::WritingReportCancel, 0);
    verify_outcome("warmup.writing_report_cancel", warm);
    warm = execute(ctx, Scenario::MultiThread, kWarmupMtRounds);
    verify_outcome("warmup.multi_thread", warm);
    CHECK(count_temp_files(ctx.temp_pattern) == 0);
}

int run_test(bool full)
{
    // 避免测试自身失败输出在基线后首次分配 stderr 缓冲，污染 CRT 堆差。
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const Scale scale = full ? Scale{1000, 200, 200, 200, 1000, 1000, 500, 500, 50}
                             : Scale{10, 5, 5, 5, 10, 10, 5, 10, 4};
    print_header(full, scale);

#if OFDIUM_TEST_CRT_TRACKING
    const bool crt_self_check = self_check_crt_tracking();
    CHECK(crt_self_check);
    std::printf("Debug CRT tracking self-check: %s\n", crt_self_check ? "ok" : "FAILED");
    if (!crt_self_check) return 1;
#endif
    const bool trend_self_check = self_check_private_trend();
    CHECK(trend_self_check);
    std::printf("synthetic trend self-check: %s\n", trend_self_check ? "ok" : "FAILED");
    if (!trend_self_check) return 1;
#if OFDIUM_TEST_ASAN
    std::printf("ASan mode: Private Bytes is observation-only; handle/recovery/residue assertions remain active\n");
#endif

    WorkDir work;
    if (!work.create()) {
        std::fprintf(stderr, "failed to create unique work directory\n");
        return 1;
    }
    std::printf("work directory: %ls\n", work.path().c_str());

    const std::wstring data_root = widen_acp(std::string(OFDIUM_TEST_DATA_DIR));
    TestContext ctx;
    build_context(ctx, data_root, work.path());

    if (ctx.simple_in.wide.empty() || !file_exists(ctx.simple_in) || !file_exists(ctx.image_in) ||
        !file_exists(ctx.font_in) || !file_exists(ctx.encrypted_in) || !file_exists(ctx.pattern_in) ||
        !create_truncated_copy(ctx.simple_in, ctx.corrupt_in)) {
        std::fprintf(stderr, "missing or unusable fixture under OFDIUM_TEST_DATA_DIR\n");
        return 1;
    }

    // 四轮预热：首轮完成 DLL/OS/字体/线程缓存加载，后续三轮观察 Private Bytes 趋势。
    // 三次相邻步都显著正向增长才判为持续增长；最多允许两次连续台阶（堆段提交/trim 波动），
    // 基线取最后一轮，已吸收一次性分配器台阶。Debug CRT 仍要求最后两步精确零差。
    constexpr size_t kWarmupPasses = 4;
    std::array<Metrics, kWarmupPasses> warm_metrics{};
    for (size_t pass = 0; pass < kWarmupPasses; ++pass) {
        run_warmup_pass(ctx);
        Sleep(30);
        if (!capture_metrics(warm_metrics[pass])) {
            std::fprintf(stderr, "failed to capture warmup pass metrics\n");
            return 1;
        }
    }
    std::array<int64_t, kWarmupPasses - 1> warm_steps{};
    uint32_t warm_steps_over = 0;
    for (size_t i = 0; i < warm_steps.size(); ++i) {
        warm_steps[i] = static_cast<int64_t>(warm_metrics[i + 1].private_bytes) -
                        static_cast<int64_t>(warm_metrics[i].private_bytes);
        if (warm_steps[i] > kPrivateGrowthLimitBytes) ++warm_steps_over;
    }
#if OFDIUM_TEST_CRT_TRACKING
    const Delta warm_crt_delta = diff_metrics(warm_metrics[kWarmupPasses - 2], warm_metrics[kWarmupPasses - 1]);
    const bool warm_crt_ok = warm_crt_delta.crt_blocks == 0 && warm_crt_delta.crt_bytes == 0;
#else
    const bool warm_crt_ok = true;
#endif
    const bool warm_handles_ok =
        warm_metrics[kWarmupPasses - 1].handles <= warm_metrics[kWarmupPasses - 2].handles;
    const char* warm_trend = "plateau";
#if OFDIUM_TEST_ASAN
    warm_trend = "observation-only (ASan quarantine)";
#else
    if (warm_steps_over == warm_steps.size()) {
        warm_trend = "allocator ramp (absorbed into baseline)";
    }
    else if (warm_steps_over > 0) {
        warm_trend = "allocator step(s) observed";
    }
#endif
    char warm_detail[400];
    std::snprintf(warm_detail, sizeof(warm_detail),
                  "warmup: pass2=%llu pass3=%llu pass4=%llu steps=%+lld,%+lld,%+lld steps_over=%u "
                  "crt_blocks=%lld crt_bytes=%lld handles_delta=%lld trend=%s",
                  static_cast<unsigned long long>(warm_metrics[1].private_bytes),
                  static_cast<unsigned long long>(warm_metrics[2].private_bytes),
                  static_cast<unsigned long long>(warm_metrics[3].private_bytes),
                  static_cast<long long>(warm_steps[0]), static_cast<long long>(warm_steps[1]),
                  static_cast<long long>(warm_steps[2]), static_cast<unsigned>(warm_steps_over),
#if OFDIUM_TEST_CRT_TRACKING
                  static_cast<long long>(warm_crt_delta.crt_blocks),
                  static_cast<long long>(warm_crt_delta.crt_bytes),
#else
                  0LL, 0LL,
#endif
                  static_cast<long long>(warm_metrics[kWarmupPasses - 1].handles) -
                      static_cast<long long>(warm_metrics[kWarmupPasses - 2].handles),
                  warm_trend);
    CHECK_DETAIL(warm_crt_ok, warm_detail);
    CHECK_DETAIL(warm_handles_ok, warm_detail);
    // 预热阶段只观测 Private Bytes 台阶并确认 CRT/HANDLE 稳定；持续增长由预热后的分块趋势断言判定。
    std::printf("warmup PrivateBytes:");
    for (size_t i = 0; i < kWarmupPasses; ++i) {
        std::printf(" pass%u=%llu", static_cast<unsigned>(i + 1),
                    static_cast<unsigned long long>(warm_metrics[i].private_bytes));
    }
    std::printf(" (steps=%+lld,%+lld,%+lld; trend=%s)\n", static_cast<long long>(warm_steps[0]),
                static_cast<long long>(warm_steps[1]), static_cast<long long>(warm_steps[2]), warm_trend);
    std::printf("warmup handles: pass3=%lu pass4=%lu (delta=%+lld)\n",
                static_cast<unsigned long>(warm_metrics[kWarmupPasses - 2].handles),
                static_cast<unsigned long>(warm_metrics[kWarmupPasses - 1].handles),
                static_cast<long long>(warm_metrics[kWarmupPasses - 1].handles) -
                    static_cast<long long>(warm_metrics[kWarmupPasses - 2].handles));

    const Metrics& baseline = warm_metrics[kWarmupPasses - 1];
#if OFDIUM_TEST_CRT_TRACKING
    const char* baseline_crt = "crt_delta=zero-tolerance";
#elif OFDIUM_TEST_ASAN
    const char* baseline_crt = "crt=disabled(asan)";
#else
    const char* baseline_crt = "crt=n/a(release)";
#endif
    std::printf("baseline: PrivateBytes=%llu bytes, handles=%lu, %s\n",
                static_cast<unsigned long long>(baseline.private_bytes),
                static_cast<unsigned long>(baseline.handles), baseline_crt);

    std::array<Row, 16> rows{};
    size_t row_count = 0;
    uint64_t peak_private = baseline.private_bytes;

    struct Plan {
        Scenario scenario;
        uint32_t count;
        const char* name;
    };
    const std::array<Plan, 16> plan = {{
        {Scenario::Normal, scale.normal, "normal"},
        {Scenario::Image, scale.image, "image"},
        {Scenario::Font, scale.font, "embedded_font_subset"},
        {Scenario::Raster, scale.raster, "raster_forced_72dpi"},
        {Scenario::Corrupt, scale.corrupt, "corrupt_pdf"},
        {Scenario::Password, scale.password, "wrong_password"},
        {Scenario::CancelOpening, scale.cancel_each, "cancel_opening"},
        {Scenario::CancelAnalyzing, scale.cancel_each, "cancel_analyzing"},
        {Scenario::CancelConverting, scale.cancel_each, "cancel_converting"},
        {Scenario::CancelFinalizing, scale.cancel_each, "cancel_finalizing"},
        {Scenario::OutputFailure, scale.output_failure, "output_failure"},
        {Scenario::OldTargetRetained, 0, "old_target_retained"},
        {Scenario::LockedTarget, 0, "locked_target_replace_fail"},
        {Scenario::ReportUnwritable, 0, "report_path_unwritable"},
        {Scenario::WritingReportCancel, 0, "writing_report_cancel"},
        {Scenario::MultiThread, scale.mt_rounds, "multi_thread"},
    }};
    for (const Plan& item : plan) {
        const bool force_retest = full && item.scenario == Scenario::MultiThread;
        measure_scenario(ctx, baseline, item.scenario, item.count, item.name, rows[row_count], peak_private,
                         force_retest);
        ++row_count;
    }

    Metrics final_metrics;
    if (!capture_metrics(final_metrics)) {
        std::fprintf(stderr, "failed to capture final process metrics\n");
        return 1;
    }
    const Delta total_delta = diff_metrics(baseline, final_metrics);
    peak_private = std::max(peak_private, final_metrics.private_bytes);

#if OFDIUM_TEST_CRT_TRACKING
    const bool total_crt_ok = total_delta.crt_blocks == 0 && total_delta.crt_bytes == 0;
#else
    const bool total_crt_ok = true;
#endif
    const bool total_handles_ok = final_metrics.handles <= baseline.handles;

    char final_detail[320];
    std::snprintf(final_detail, sizeof(final_detail),
                  "final: crt_blocks=%lld crt_bytes=%lld private_delta=%lld handles_delta=%lld "
                  "peak_private_delta=%lld",
                  static_cast<long long>(total_delta.crt_blocks), static_cast<long long>(total_delta.crt_bytes),
                  static_cast<long long>(total_delta.private_bytes), static_cast<long long>(total_delta.handles),
                  static_cast<long long>(peak_private - baseline.private_bytes));
    CHECK_DETAIL(total_crt_ok, final_detail);
    CHECK_DETAIL(total_handles_ok, final_detail);
    // Private Bytes 的最终值与峰值仅作观测；每个场景已按块趋势判定，避免把分配器台阶当泄漏。

    const bool cleaned = work.cleanup();
    CHECK_DETAIL(cleaned, "failed to remove unique work directory");

    std::printf("\n%-24s %7s %7s %7s %5s %7s %6s %16s %11s %11s %14s %10s %5s\n", "scenario", "calls", "ok",
                "fail", "bad", "recover", "retest", "CRT", "Private d", "Private", "Trend(res/run)",
                "HANDLE d", "Tmp");
    for (size_t i = 0; i < row_count; ++i) {
        const Row& row = rows[i];
        char crt_text[48];
#if OFDIUM_TEST_CRT_TRACKING
        std::snprintf(crt_text, sizeof(crt_text), "%+lld blk/%+lld B",
                      static_cast<long long>(row.delta.crt_blocks), static_cast<long long>(row.delta.crt_bytes));
#elif OFDIUM_TEST_ASAN
        std::snprintf(crt_text, sizeof(crt_text), "n/a (asan)");
#else
        std::snprintf(crt_text, sizeof(crt_text), "n/a (release)");
#endif
        const double private_kib = static_cast<double>(row.private_after) / 1024.0;
        const double private_delta_kib = static_cast<double>(row.delta.private_bytes) / 1024.0;
        char trend_text[48];
        if (row.private_can_trend) {
            std::snprintf(trend_text, sizeof(trend_text), "%+lldK/%u",
                          static_cast<long long>(row.private_residual / 1024),
                          static_cast<unsigned>(row.private_max_step_run));
        }
        else {
            std::snprintf(trend_text, sizeof(trend_text), "observe");
        }
        char retest_text[24];
        if (row.retest_performed) {
            std::snprintf(retest_text, sizeof(retest_text), "%ur", static_cast<unsigned>(row.retest_rounds));
        }
        else {
            std::snprintf(retest_text, sizeof(retest_text), "-");
        }
        std::printf("%-24s %7u %7u %7u %5u %7u %6s %-16s %+11.1f %10.1f %14s %+10lld %5u\n", row.name,
                    static_cast<unsigned>(row.outcome.calls), static_cast<unsigned>(row.outcome.ok),
                    static_cast<unsigned>(row.outcome.fail), static_cast<unsigned>(row.outcome.bad),
                    static_cast<unsigned>(row.outcome.recover_calls), retest_text, crt_text, private_delta_kib,
                    private_kib, trend_text, static_cast<long long>(row.delta.handles),
                    static_cast<unsigned>(row.temp_files));
    }
    for (size_t i = 0; i < row_count; ++i) {
        const Row& row = rows[i];
        if (!row.retest_performed) continue;
        std::printf("retest %-24s load=%u rounds=%u calls=%u ok=%u fail=%u recover=%u run=%u residual=%+lldK "
                    "result=%s\n",
                    row.name, static_cast<unsigned>(row.retest_load), static_cast<unsigned>(row.retest_rounds),
                    static_cast<unsigned>(row.retest_outcome.calls), static_cast<unsigned>(row.retest_outcome.ok),
                    static_cast<unsigned>(row.retest_outcome.fail),
                    static_cast<unsigned>(row.retest_outcome.recover_calls),
                    static_cast<unsigned>(row.retest_max_step_run),
                    static_cast<long long>(row.retest_residual / 1024),
                    row.private_ok ? "pass(plateau/allocator)" : "FAIL(sustained growth)");
        for (uint32_t round = 0; round < row.retest_rounds; ++round) {
            const int64_t delta = static_cast<int64_t>(row.retest_samples[round]) -
                                  static_cast<int64_t>(row.retest_base);
            std::printf("  retest %-24s round=%u sample_delta=%+lldKiB step=%+lldKiB\n", row.name,
                        static_cast<unsigned>(round + 1), static_cast<long long>(delta / 1024),
                        static_cast<long long>(row.retest_steps[round] / 1024));
        }
    }
    std::printf("\nbaseline PrivateBytes=%llu bytes, final=%llu bytes (delta=%+lld), peak=%llu bytes (delta=%+lld)%s\n",
                static_cast<unsigned long long>(baseline.private_bytes),
                static_cast<unsigned long long>(final_metrics.private_bytes),
                static_cast<long long>(total_delta.private_bytes), static_cast<unsigned long long>(peak_private),
                static_cast<long long>(peak_private - baseline.private_bytes),
#if OFDIUM_TEST_ASAN
                " [observation-only: ASan]"
#else
                ""
#endif
    );
    std::printf("baseline handles=%lu, final=%lu (delta=%+lld); workdir cleanup=%s\n",
                static_cast<unsigned long>(baseline.handles), static_cast<unsigned long>(final_metrics.handles),
                static_cast<long long>(total_delta.handles), cleaned ? "ok" : "FAILED");
    std::printf("crt total delta: blocks=%+lld bytes=%+lld (%s)\n", static_cast<long long>(total_delta.crt_blocks),
                static_cast<long long>(total_delta.crt_bytes),
#if OFDIUM_TEST_CRT_TRACKING
                "exact Debug CRT"
#elif OFDIUM_TEST_ASAN
                "asan: CRT assertions disabled"
#else
                "release build: n/a"
#endif
    );

    if (g_failures != 0) {
        std::fprintf(stderr, "%d memory/handle check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all memory/handle checks passed\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    bool full = false;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--full") == 0) {
            full = true;
        }
        else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            std::printf("usage: ofdium_test_memory [--full]\n");
            return 0;
        }
        else {
            std::fprintf(stderr, "unknown argument: %s\nusage: ofdium_test_memory [--full]\n", arg);
            return 2;
        }
    }
    return run_test(full);
}
