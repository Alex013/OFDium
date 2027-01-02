#include <ofdium/ofdium.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winver.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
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


struct LogEntry {
    int level = 0;
    std::string message;
};

struct LogCapture {
    bool throw_std = false;
    bool throw_non_std = false;
    int calls = 0;
    std::string joined;
    std::vector<std::string> messages;
    std::vector<LogEntry> entries;

    bool has_at_level(ofdium_log_level level, const char* needle) const
    {
        for (const LogEntry& e : entries) {
            if (e.level == static_cast<int>(level) && needle != nullptr &&
                e.message.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    int count_at_level(ofdium_log_level level) const
    {
        int n = 0;
        for (const LogEntry& e : entries) {
            if (e.level == static_cast<int>(level)) ++n;
        }
        return n;
    }
};

void OFDIUM_CALL log_capture_cb(ofdium_log_level level, const char* message, void* user)
{
    auto* log = static_cast<LogCapture*>(user);
    if (log == nullptr) return;
    ++log->calls;
    if (message != nullptr) {
        log->entries.push_back(LogEntry{static_cast<int>(level), message});
        log->messages.emplace_back(message);
        if (!log->joined.empty()) log->joined += "; ";
        log->joined += message;
    }
    // 故意让异常穿越 C 回调边界，验证库内全部日志调用点都已隔离。
    if (log->throw_std) throw std::runtime_error("log callback failure");
    if (log->throw_non_std) throw 20260101;
}

struct ProgressThrowState {
    int throw_stage = -1;
    bool throw_non_std = false;
    int calls = 0;
};

int OFDIUM_CALL progress_throw_cb(const ofdium_progress* p, void* user)
{
    auto* state = static_cast<ProgressThrowState*>(user);
    if (p == nullptr || state == nullptr) return 1;
    ++state->calls;
    if (static_cast<int>(p->stage) == state->throw_stage) {
        if (state->throw_non_std) throw 20260102;
        throw std::runtime_error("progress callback failure");
    }
    return 0;
}

struct PageCancelState {
    uint32_t cancel_index = 0;
    int calls = 0;
    bool cancelled = false;
};

int OFDIUM_CALL page_cancel_cb(const ofdium_progress* p, void* user)
{
    auto* state = static_cast<PageCancelState*>(user);
    if (p == nullptr || state == nullptr) return 1;
    ++state->calls;
    if (p->stage == OFDIUM_STAGE_CONVERTING && p->page_index == state->cancel_index) {
        state->cancelled = true;
        return 1;
    }
    return 0;
}

std::string pdf_num(double v)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", v);
    std::string s(buf);
    while (s.size() > 1 && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

struct SimplePdfPage {
    double width = 200.0;
    double height = 200.0;
    std::string content;
    std::string uri;
    double link_rect[4] = {10.0, 10.0, 80.0, 40.0};
};

// 生成最小合法 PDF（含正确 xref），用于构造大页面/多图元/链接组合的回归样本。
std::string build_simple_pdf(const std::vector<SimplePdfPage>& pages)
{
    struct Entry {
        int id;
        std::string body;
    };
    std::vector<Entry> entries;
    std::vector<int> page_ids(pages.size(), 0);
    std::vector<int> content_ids(pages.size(), 0);
    std::vector<int> annot_ids(pages.size(), 0);
    int next = 3;
    for (size_t i = 0; i < pages.size(); ++i) {
        page_ids[i] = next++;
        content_ids[i] = next++;
        if (!pages[i].uri.empty()) annot_ids[i] = next++;
    }
    std::string kids;
    for (size_t i = 0; i < page_ids.size(); ++i) {
        if (i > 0) kids += " ";
        kids += std::to_string(page_ids[i]) + " 0 R";
    }
    entries.push_back({1, "<< /Type /Catalog /Pages 2 0 R >>"});
    entries.push_back({2, "<< /Type /Pages /Count " + std::to_string(pages.size()) + " /Kids [" + kids + "] >>"});
    for (size_t i = 0; i < pages.size(); ++i) {
        const SimplePdfPage& p = pages[i];
        std::string annots;
        if (annot_ids[i] != 0) annots = " /Annots [" + std::to_string(annot_ids[i]) + " 0 R]";
        entries.push_back({page_ids[i], "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + pdf_num(p.width) + " " +
                                           pdf_num(p.height) + "] /Resources << >> /Contents " +
                                           std::to_string(content_ids[i]) + " 0 R" + annots + " >>"});
        entries.push_back({content_ids[i], "<< /Length " + std::to_string(p.content.size() + 1) +
                                                " >>\nstream\n" + p.content + "\nendstream"});
        if (annot_ids[i] != 0) {
            entries.push_back({annot_ids[i], "<< /Type /Annot /Subtype /Link /Rect [" + pdf_num(p.link_rect[0]) + " " +
                                                pdf_num(p.link_rect[1]) + " " + pdf_num(p.link_rect[2]) + " " +
                                                pdf_num(p.link_rect[3]) + "] /Border [0 0 0] /A << /S /URI /URI (" +
                                                p.uri + ") >> >>"});
        }
    }
    std::string out = "%PDF-1.7\n";
    std::vector<size_t> offsets(static_cast<size_t>(next), 0);
    for (const Entry& e : entries) {
        offsets[static_cast<size_t>(e.id)] = out.size();
        out += std::to_string(e.id) + " 0 obj\n" + e.body + "\nendobj\n";
    }
    const size_t xref_off = out.size();
    out += "xref\n0 " + std::to_string(next) + "\n";
    out += "0000000000 65535 f \n";
    for (int id = 1; id < next; ++id) {
        char line[32];
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[static_cast<size_t>(id)]);
        out += line;
    }
    out += "trailer\n<< /Size " + std::to_string(next) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xref_off) + "\n%%EOF\n";
    return out;
}


std::string build_test_pdf(double w1, double h1, const char* c1, const char* u1 = "",
                           double w2 = 0.0, double h2 = 0.0, const char* c2 = nullptr, const char* u2 = "")
{
    std::vector<SimplePdfPage> pages;
    SimplePdfPage p1;
    p1.width = w1;
    p1.height = h1;
    p1.content = c1 != nullptr ? c1 : "";
    p1.uri = u1 != nullptr ? u1 : "";
    pages.push_back(p1);
    if (w2 > 0.0 && h2 > 0.0) {
        SimplePdfPage p2;
        p2.width = w2;
        p2.height = h2;
        p2.content = c2 != nullptr ? c2 : "";
        p2.uri = u2 != nullptr ? u2 : "";
        pages.push_back(p2);
    }
    return build_simple_pdf(pages);
}

// OFD 由本库 ZIP 写出：条目名在本地文件头中明文存储，可直接在原始字节中确认条目存在。
bool zip_has_entry(const std::filesystem::path& path, const std::string& name)
{
    const std::vector<uint8_t> bytes = read_bytes(path);
    return std::search(bytes.begin(), bytes.end(), name.begin(), name.end()) != bytes.end();
}

int count_ofdium_temp_files(const std::filesystem::path& dir)
{
    int count = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().find(".ofdium.") != std::string::npos) ++count;
    }
    return count;
}

// 校验 OFDium.dll 的 Windows 版本资源与公开头数值宏一致（D-55）。
bool dll_version_resource_matches(std::string& detail)
{
    HMODULE module = GetModuleHandleW(L"OFDium.dll");
    if (module == nullptr) {
        detail = "GetModuleHandleW(OFDium.dll) failed";
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    const DWORD path_len = GetModuleFileNameW(module, path, MAX_PATH);
    if (path_len == 0 || path_len >= MAX_PATH) {
        detail = "GetModuleFileNameW failed";
        return false;
    }
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
    if (size == 0) {
        detail = "GetFileVersionInfoSizeW failed";
        return false;
    }
    std::vector<BYTE> buffer(size);
    if (!GetFileVersionInfoW(path, 0, size, buffer.data())) {
        detail = "GetFileVersionInfoW failed";
        return false;
    }
    LPVOID raw = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buffer.data(), L"\\", &raw, &len) || raw == nullptr || len < sizeof(VS_FIXEDFILEINFO)) {
        detail = "VerQueryValueW(VS_FIXEDFILEINFO) failed";
        return false;
    }
    const auto* info = static_cast<const VS_FIXEDFILEINFO*>(raw);
    const DWORD expected_ms = (static_cast<DWORD>(OFDIUM_VERSION_MAJOR) << 16) |
                              static_cast<DWORD>(OFDIUM_VERSION_MINOR);
    const DWORD expected_ls = (static_cast<DWORD>(OFDIUM_VERSION_PATCH) << 16);
    if (info->dwSignature != 0xFEEF04BDu ||
        info->dwFileVersionMS != expected_ms || info->dwFileVersionLS != expected_ls ||
        info->dwProductVersionMS != expected_ms || info->dwProductVersionLS != expected_ls) {
        detail = "VS_FIXEDFILEINFO differs from OFDIUM_VERSION_* macros";
        return false;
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
    CHECK(OFDIUM_VERSION_MAJOR == 1u && OFDIUM_VERSION_MINOR == 0u && OFDIUM_VERSION_PATCH == 0u);
    CHECK(sizeof(ofdium_options) == 56 && sizeof(ofdium_callbacks) == 32 && sizeof(ofdium_progress) == 12);
    const std::string expected_version = std::to_string(OFDIUM_VERSION_MAJOR) + "." +
                                         std::to_string(OFDIUM_VERSION_MINOR) + "." +
                                         std::to_string(OFDIUM_VERSION_PATCH);
    CHECK(expected_version == "1.0.0");
    CHECK(std::strcmp(OFDIUM_VERSION_STRING, expected_version.c_str()) == 0);
    CHECK(std::strcmp(ofdium_version_string(), OFDIUM_VERSION_STRING) == 0);
    {
        std::string detail;
        const bool version_ok = dll_version_resource_matches(detail);
        if (!version_ok) std::fprintf(stderr, "DLL version resource: %s\n", detail.c_str());
        CHECK(version_ok);
    }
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
        CHECK(r.find(std::string("\"version\": \"") + OFDIUM_VERSION_STRING + "\"") != std::string::npos);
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
        // D-52：D 级失败页只计 pages_total、等级与原因，不计入三种产出模式。
        CHECK(vr.find("\"pages_total\": 1, \"pages_vector\": 0") != std::string::npos);
        CHECK(vr.find("\"pages_raster_fallback\": 0, \"pages_raster_forced\": 0") != std::string::npos);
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
            // D-52：D 级触发页保留原因与等级，但不计入三种产出模式计数。
            CHECK(vr.find("\"pages_total\": 1, \"pages_vector\": 0") != std::string::npos);
            CHECK(vr.find("\"pages_raster_fallback\": 0, \"pages_raster_forced\": 0") != std::string::npos);
            CHECK(vr.find("\"grade_counts\": { \"A\": 0, \"B\": 0, \"C\": 0, \"D\": 1 }") != std::string::npos);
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


    // 13) P1 R-01：报告写失败、日志/进度回调异常不得反转已提交的成功状态。
    {
        const std::filesystem::path dir = work / "r01";
        std::filesystem::create_directories(dir);
        ofdium_options opt;
        ofdium_options_init(&opt);

        // 报告路径被同名目录占用：报告写失败，但 OFD 已提交且返回 OK，日志告警。
        {
            const std::filesystem::path out = dir / "report_dir.ofd";
            const std::filesystem::path report = report_for(out);
            std::filesystem::create_directories(report);
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            char err[512] = {0};
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(err[0] == '\0');
            CHECK(starts_with_pk(out));
            CHECK(log.calls > 0);
            CHECK(log.joined.find("failed to write report") != std::string::npos);
            CHECK(log.has_at_level(OFDIUM_LOG_WARNING, "failed to write report"));
            CHECK(count_ofdium_temp_files(dir) == 0);
        }

        // 报告写失败 + 日志回调抛异常（std 与非 std）：仍返回 OK 且输出完整。
        for (int variant = 0; variant < 2; ++variant) {
            const std::filesystem::path out =
                dir / (variant == 0 ? "report_dir_throw.ofd" : "report_dir_throw_ns.ofd");
            const std::filesystem::path report = report_for(out);
            std::filesystem::create_directories(report);
            LogCapture log;
            log.throw_std = variant == 0;
            log.throw_non_std = variant != 0;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            char err[512] = {0};
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(err[0] == '\0');
            CHECK(starts_with_pk(out));
            CHECK(log.calls > 0);
        }

        // 成功路径上的日志回调抛异常（std / 非 std）：异常不得穿越回调，结果仍 OK。
        for (int variant = 0; variant < 2; ++variant) {
            const std::filesystem::path out =
                dir / (variant == 0 ? "log_throw.ofd" : "log_throw_ns.ofd");
            LogCapture log;
            log.throw_std = variant == 0;
            log.throw_non_std = variant != 0;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            char err[512] = {0};
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(err[0] == '\0');
            CHECK(starts_with_pk(out));
            CHECK(log.calls > 0);
            CHECK(read_text(report_for(out)).find("\"error\": \"OK\"") != std::string::npos);
        }

        // 提交后 WRITING_REPORT 阶段：进度回调返回非 0 或抛异常（std / 非 std）都不得反转成功。
        {
            CancelState cancel_state;
            cancel_state.cancel_stage = static_cast<int>(OFDIUM_STAGE_WRITING_REPORT);
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_progress = progress_cb;
            cb.user_data = &cancel_state;
            const std::filesystem::path out = dir / "write_report_cancel.ofd";
            char err[512] = {0};
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(err[0] == '\0');
            CHECK(cancel_state.cancelled);
            CHECK(starts_with_pk(out));
            CHECK(std::filesystem::exists(report_for(out)));
        }
        for (int variant = 0; variant < 2; ++variant) {
            ProgressThrowState state;
            state.throw_stage = static_cast<int>(OFDIUM_STAGE_WRITING_REPORT);
            state.throw_non_std = variant != 0;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_progress = progress_throw_cb;
            cb.user_data = &state;
            const std::filesystem::path out =
                dir / (variant == 0 ? "write_report_throw.ofd" : "write_report_throw_ns.ofd");
            char err[512] = {0};
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(err[0] == '\0');
            CHECK(state.calls > 0);
            CHECK(starts_with_pk(out));
            CHECK(read_text(report_for(out)).find("\"error\": \"OK\"") != std::string::npos);
        }

        // 提交前 CONVERTING 进度回调抛异常：视为取消，目标保持原状、报告记录 CANCELLED。
        for (int variant = 0; variant < 2; ++variant) {
            ProgressThrowState state;
            state.throw_stage = static_cast<int>(OFDIUM_STAGE_CONVERTING);
            state.throw_non_std = variant != 0;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_progress = progress_throw_cb;
            cb.user_data = &state;
            const std::filesystem::path out =
                dir / (variant == 0 ? "convert_throw.ofd" : "convert_throw_ns.ofd");
            write_text(out, "KEEP-ME");
            char err[512] = {0};
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_ERR_CANCELLED);
            CHECK(read_text(out) == "KEEP-ME");
            CHECK(read_text(report_for(out)).find("\"error\": \"CANCELLED\"") != std::string::npos);
            CHECK(count_ofdium_temp_files(dir) == 0);
        }

        // 失败路径上的日志回调抛异常：返回真实失败码（不被改成 INTERNAL），报告仍正确。
        {
            const std::filesystem::path pattern = data_dir() / "pattern_fill.pdf";
            ofdium_options vopt;
            ofdium_options_init(&vopt);
            vopt.mode = OFDIUM_MODE_VECTOR_ONLY;
            for (int variant = 0; variant < 2; ++variant) {
                LogCapture log;
                log.throw_std = variant == 0;
                log.throw_non_std = variant != 0;
                ofdium_callbacks cb;
                ofdium_callbacks_init(&cb);
                cb.on_log = log_capture_cb;
                cb.user_data = &log;
                const std::filesystem::path out =
                    dir / (variant == 0 ? "vector_log_throw.ofd" : "vector_log_throw_ns.ofd");
                char err[512] = {0};
                CHECK(convert(pattern, out, &vopt, &cb, err, sizeof(err)) == OFDIUM_ERR_UNSUPPORTED_FEATURE);
                CHECK(log.calls > 0);
                CHECK(!std::filesystem::exists(out));
                CHECK(read_text(report_for(out)).find("\"error\": \"UNSUPPORTED_FEATURE\"") != std::string::npos);
            }
        }
    }

    // 14) P1 R-03：精确区分解析、预算、I/O 等错误码，并给出回退失败诊断。
    {
        const std::filesystem::path dir = work / "r03";
        std::filesystem::create_directories(dir);
        char err[512] = {0};

        // 损坏/非法 PDF：OPEN_PDF（不得归为 INTERNAL），仍写侧车报告。
        const std::filesystem::path malformed = dir / "malformed.pdf";
        write_text(malformed, "%PDF-1.7\nthis is not a valid pdf\n");
        const std::filesystem::path mout = dir / "malformed.ofd";
        CHECK(convert(malformed, mout, nullptr, nullptr, err, sizeof(err)) == OFDIUM_ERR_OPEN_PDF);
        CHECK(err[0] != '\0');
        CHECK(!std::filesystem::exists(mout));
        CHECK(read_text(report_for(mout)).find("\"error\": \"OPEN_PDF\"") != std::string::npos);

        // 强制 RASTER 大页 + 最小像素预算：BUDGET_EXCEEDED + RASTER_RENDER_FAILED 诊断。
        const std::filesystem::path big = dir / "big_raster.pdf";
        write_text(big, build_test_pdf(2000.0, 2000.0, "0 0 20 20 re f"));
        ofdium_options ropt;
        ofdium_options_init(&ropt);
        ropt.mode = OFDIUM_MODE_RASTER;
        ropt.fallback_dpi = 300;
        ropt.max_raster_pixels = 1000000;
        LogCapture rlog;
        ofdium_callbacks rcb;
        ofdium_callbacks_init(&rcb);
        rcb.on_log = log_capture_cb;
        rcb.user_data = &rlog;
        const std::filesystem::path rout = dir / "big_raster.ofd";
        CHECK(convert(big, rout, &ropt, &rcb, err, sizeof(err)) == OFDIUM_ERR_BUDGET_EXCEEDED);
        CHECK(!std::filesystem::exists(rout));
        const std::string rr = read_text(report_for(rout));
        CHECK(rr.find("\"error\": \"BUDGET_EXCEEDED\"") != std::string::npos);
        CHECK(rr.find("RASTER_RENDER_FAILED") != std::string::npos);
        CHECK(rr.find("\"page\": 1") != std::string::npos);
        CHECK(rlog.joined.find("RASTER_RENDER_FAILED") != std::string::npos);

        // VECTOR_ONLY 超图元预算：BUDGET_EXCEEDED（不是 UNSUPPORTED_FEATURE）。
        const std::filesystem::path tworect = dir / "two_rect.pdf";
        write_text(tworect, build_test_pdf(200.0, 200.0, "0 0 20 20 re f\n30 30 20 20 re f"));
        ofdium_options vopt;
        ofdium_options_init(&vopt);
        vopt.mode = OFDIUM_MODE_VECTOR_ONLY;
        vopt.max_ops_per_page = 1;
        LogCapture vlog;
        ofdium_callbacks vcb;
        ofdium_callbacks_init(&vcb);
        vcb.on_log = log_capture_cb;
        vcb.user_data = &vlog;
        const std::filesystem::path vout = dir / "two_rect_vector.ofd";
        CHECK(convert(tworect, vout, &vopt, &vcb, err, sizeof(err)) == OFDIUM_ERR_BUDGET_EXCEEDED);
        CHECK(!std::filesystem::exists(vout));
        const std::string vr = read_text(report_for(vout));
        CHECK(vr.find("\"error\": \"BUDGET_EXCEEDED\"") != std::string::npos);
        CHECK(vr.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
        CHECK(vlog.joined.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
        // D-52：VECTOR_ONLY 失败页为 D 级，计入 pages_total/grade/reason，不计入产出模式。
        CHECK(vr.find("\"pages_total\": 1, \"pages_vector\": 0") != std::string::npos);
        CHECK(vr.find("\"pages_raster_fallback\": 0, \"pages_raster_forced\": 0") != std::string::npos);
        CHECK(vr.find("\"grade\": \"D\"") != std::string::npos);
        CHECK(vr.find("\"grade_counts\": { \"A\": 0, \"B\": 0, \"C\": 0, \"D\": 1 }") != std::string::npos);
    }

    // 15) P1 R-04：所有回退/告警都有原因码、日志回调与报告记录。
    {
        const std::filesystem::path dir = work / "r04";
        std::filesystem::create_directories(dir);
        char err[512] = {0};
        ofdium_options opt;
        ofdium_options_init(&opt);

        // AUTO 回退页：原因码进入报告，同时通过日志回调输出。
        {
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "pattern_auto_log.ofd";
            CHECK(convert(data_dir() / "pattern_fill.pdf", out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            const std::string r = read_text(report_for(out));
            CHECK(r.find("\"PATTERN\": 1") != std::string::npos);
            CHECK(log.joined.find("PATTERN") != std::string::npos);
            CHECK(log.has_at_level(OFDIUM_LOG_WARNING, "PATTERN"));
        }
        // 捕获期告警 COLOR_CONVERTED：日志 + 报告。
        {
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "cmyk_log.ofd";
            CHECK(convert(data_dir() / "cmyk.pdf", out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(read_text(report_for(out)).find("COLOR_CONVERTED") != std::string::npos);
            CHECK(log.joined.find("COLOR_CONVERTED") != std::string::npos);
            CHECK(log.has_at_level(OFDIUM_LOG_WARNING, "COLOR_CONVERTED"));
        }
        // 字体系统引用告警：日志 + 报告。
        {
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "simple_font_log.ofd";
            CHECK(convert(simple, out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(read_text(report_for(out)).find("FONT_SYSTEM_REFERENCE") != std::string::npos);
            CHECK(log.joined.find("FONT_SYSTEM_REFERENCE") != std::string::npos);
            // 信息级记录：日志为 INFO、不得作为 WARNING（报告 warnings 仍保留该记录）。
            CHECK(log.has_at_level(OFDIUM_LOG_INFO, "FONT_SYSTEM_REFERENCE"));
            CHECK(!log.has_at_level(OFDIUM_LOG_WARNING, "FONT_SYSTEM_REFERENCE"));
            CHECK(log.count_at_level(OFDIUM_LOG_WARNING) == 0);
        }
        // RASTER_DPI_CLAMPED：日志 + 报告。
        {
            ofdium_options copt;
            ofdium_options_init(&copt);
            copt.mode = OFDIUM_MODE_RASTER;
            copt.fallback_dpi = 300;
            copt.max_raster_pixels = 1000000;
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "clamp_log.ofd";
            CHECK(convert(simple, out, &copt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(read_text(report_for(out)).find("RASTER_DPI_CLAMPED") != std::string::npos);
            CHECK(log.joined.find("RASTER_DPI_CLAMPED") != std::string::npos);
            CHECK(log.has_at_level(OFDIUM_LOG_INFO, "RASTER_DPI_CLAMPED"));
            CHECK(!log.has_at_level(OFDIUM_LOG_WARNING, "RASTER_DPI_CLAMPED"));
            CHECK(log.count_at_level(OFDIUM_LOG_WARNING) == 0);
        }
        // VECTOR_ONLY 失败页：原因码进入报告与日志。
        {
            ofdium_options vopt;
            ofdium_options_init(&vopt);
            vopt.mode = OFDIUM_MODE_VECTOR_ONLY;
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "pattern_vector_log.ofd";
            CHECK(convert(data_dir() / "pattern_fill.pdf", out, &vopt, &cb, err, sizeof(err)) ==
                  OFDIUM_ERR_UNSUPPORTED_FEATURE);
            const std::string vr = read_text(report_for(out));
            CHECK(vr.find("\"PATTERN\"") != std::string::npos);
            CHECK(vr.find("\"pages_total\": 1, \"pages_vector\": 0") != std::string::npos);
            CHECK(vr.find("\"pages_raster_fallback\": 0, \"pages_raster_forced\": 0") != std::string::npos);
            CHECK(log.joined.find("PATTERN") != std::string::npos);
            CHECK(log.has_at_level(OFDIUM_LOG_ERROR, "PATTERN"));
        }
    }

    // 16) P1 V-06：强制 RASTER 与 AUTO 回退保留链接；书签截断显式诊断。
    {
        const std::filesystem::path dir = work / "v06";
        std::filesystem::create_directories(dir);
        char err[512] = {0};

        // structure.pdf 强制 RASTER：两页链接注释均保留。
        {
            ofdium_options ropt;
            ofdium_options_init(&ropt);
            ropt.mode = OFDIUM_MODE_RASTER;
            ropt.fallback_dpi = 72;
            const std::filesystem::path out = dir / "structure_raster.ofd";
            CHECK(convert(data_dir() / "structure.pdf", out, &ropt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            CHECK(starts_with_pk(out));
            CHECK(zip_has_entry(out, "Doc_0/Annotations/Page_0.xml"));
            CHECK(zip_has_entry(out, "Doc_0/Annotations/Page_1.xml"));
            CHECK(read_text(report_for(out)).find("\"pages_raster_forced\": 2") != std::string::npos);
        }

        // 带 URI 链接的页面：矢量、强制 RASTER、AUTO 回退三种输出都保留链接注释。
        const std::filesystem::path linked = dir / "linked.pdf";
        write_text(linked, build_test_pdf(200.0, 200.0, "0 0 20 20 re f\n30 30 20 20 re f", "https://example.com/ofdium-link"));
        {
            ofdium_options opt;
            ofdium_options_init(&opt);
            const std::filesystem::path out = dir / "linked_vector.ofd";
            CHECK(convert(linked, out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            CHECK(read_text(report_for(out)).find("\"mode\": \"vector\"") != std::string::npos);
            CHECK(zip_has_entry(out, "Doc_0/Annotations/Page_0.xml"));
        }
        {
            ofdium_options ropt;
            ofdium_options_init(&ropt);
            ropt.mode = OFDIUM_MODE_RASTER;
            ropt.fallback_dpi = 72;
            const std::filesystem::path out = dir / "linked_raster.ofd";
            CHECK(convert(linked, out, &ropt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            CHECK(starts_with_pk(out));
            CHECK(zip_has_entry(out, "Doc_0/Annotations/Page_0.xml"));
        }
        {
            ofdium_options fopt;
            ofdium_options_init(&fopt);
            fopt.max_ops_per_page = 1;
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "linked_fallback.ofd";
            CHECK(convert(linked, out, &fopt, &cb, err, sizeof(err)) == OFDIUM_OK);
            const std::string r = read_text(report_for(out));
            CHECK(r.find("\"mode\": \"raster_fallback\"") != std::string::npos);
            CHECK(r.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
            CHECK(zip_has_entry(out, "Doc_0/Annotations/Page_0.xml"));
            CHECK(log.joined.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
        }

        // 书签截断：仅输出第 2 页时第 1 页书签被过滤，必须显式诊断（报告告警 + 日志）。
        {
            ofdium_options opt;
            ofdium_options_init(&opt);
            opt.first_page = 2;
            opt.last_page = 2;
            LogCapture log;
            ofdium_callbacks cb;
            ofdium_callbacks_init(&cb);
            cb.on_log = log_capture_cb;
            cb.user_data = &log;
            const std::filesystem::path out = dir / "structure_p2_diag.ofd";
            CHECK(convert(data_dir() / "structure.pdf", out, &opt, &cb, err, sizeof(err)) == OFDIUM_OK);
            CHECK(starts_with_pk(out));
            const std::string r = read_text(report_for(out));
            CHECK(r.find("MUPDF_WARNING") != std::string::npos);
            CHECK(r.find("outline") != std::string::npos);
            CHECK(log.joined.find("outline") != std::string::npos);
        }
        // 完整页范围无书签截断：不应产生 outline 诊断。
        {
            ofdium_options opt;
            ofdium_options_init(&opt);
            const std::filesystem::path out = dir / "structure_full.ofd";
            CHECK(convert(data_dir() / "structure.pdf", out, &opt, nullptr, err, sizeof(err)) == OFDIUM_OK);
            CHECK(read_text(report_for(out)).find("outline") == std::string::npos);
        }
    }

    // 17) P1 R-05：失败页统计、回退失败诊断、字体子集化报告准确。
    {
        const std::filesystem::path dir = work / "r05";
        std::filesystem::create_directories(dir);
        char err[512] = {0};

        // 两页：第 1 页成功（1 图元）；第 2 页 2 图元超图元预算 -> AUTO 回退，但大页面超像素预算 -> 失败。
        const std::filesystem::path pdf = dir / "partial_fail.pdf";
        write_text(pdf, build_test_pdf(200.0, 200.0, "0 0 20 20 re f", "", 2000.0, 2000.0, "0 0 20 20 re f\n30 30 20 20 re f"));
        ofdium_options opt;
        ofdium_options_init(&opt);
        opt.max_ops_per_page = 1;
        opt.max_raster_pixels = 1000000;
        opt.fallback_dpi = 300;
        LogCapture log;
        ofdium_callbacks cb;
        ofdium_callbacks_init(&cb);
        cb.on_log = log_capture_cb;
        cb.user_data = &log;
        const std::filesystem::path out = dir / "partial_fail.ofd";
        write_text(out, "KEEP-ORIGINAL");
        CHECK(convert(pdf, out, &opt, &cb, err, sizeof(err)) == OFDIUM_ERR_BUDGET_EXCEEDED);
        CHECK(read_text(out) == "KEEP-ORIGINAL");
        CHECK(err[0] != '\0');
        CHECK(count_ofdium_temp_files(dir) == 0);
        const std::string r = read_text(report_for(out));
        CHECK(r.find("\"error\": \"BUDGET_EXCEEDED\"") != std::string::npos);
        // 失败页（第 2 页）未完成，不进入 pages；第 1 页正常计入。
        CHECK(r.find("\"pages_total\": 1, \"pages_vector\": 1") != std::string::npos);
        CHECK(r.find("\"pages_raster_fallback\": 0") != std::string::npos);
        CHECK(r.find("\"pages_written\": 0") != std::string::npos);
        CHECK(r.find("\"byte_size\": 0") != std::string::npos);
        CHECK(r.find("\"source_page\": 1") != std::string::npos);
        CHECK(r.find("\"source_page\": 2") == std::string::npos);
        // 回退原因与回退失败诊断均进入报告与日志。
        CHECK(r.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
        CHECK(r.find("RASTER_RENDER_FAILED") != std::string::npos);
        CHECK(r.find("\"page\": 2") != std::string::npos);
        CHECK(log.joined.find("PAGE_BUDGET_EXCEEDED") != std::string::npos);
        CHECK(log.joined.find("RASTER_RENDER_FAILED") != std::string::npos);
        CHECK(log.has_at_level(OFDIUM_LOG_WARNING, "PAGE_BUDGET_EXCEEDED"));
        CHECK(log.has_at_level(OFDIUM_LOG_ERROR, "RASTER_RENDER_FAILED"));

        // 取消发生在第 2 页开始：第 1 页已完成并计入 pages，第 2 页未完成不计入。
        {
            PageCancelState state;
            state.cancel_index = 1;
            ofdium_callbacks ccb;
            ofdium_callbacks_init(&ccb);
            ccb.on_progress = page_cancel_cb;
            ccb.user_data = &state;
            ofdium_options copt;
            ofdium_options_init(&copt);
            const std::filesystem::path cout = dir / "cancel_page2.ofd";
            CHECK(convert(simple, cout, &copt, &ccb, err, sizeof(err)) == OFDIUM_ERR_CANCELLED);
            CHECK(state.cancelled);
            CHECK(!std::filesystem::exists(cout));
            const std::string cr = read_text(report_for(cout));
            CHECK(cr.find("\"error\": \"CANCELLED\"") != std::string::npos);
            CHECK(cr.find("\"pages_total\": 1, \"pages_vector\": 1") != std::string::npos);
            CHECK(cr.find("\"pages_written\": 0") != std::string::npos);
        }

        // 字体子集化成功：报告 subset=true，日志不得将其描述为程序不可用或保留整字体。
        {
            LogCapture flog;
            ofdium_callbacks fcb;
            ofdium_callbacks_init(&fcb);
            fcb.on_log = log_capture_cb;
            fcb.user_data = &flog;
            ofdium_options fopt;
            ofdium_options_init(&fopt);
            const std::filesystem::path fout = dir / "embedded_subset.ofd";
            CHECK(convert(data_dir() / "embedded_font.pdf", fout, &fopt, &fcb, err, sizeof(err)) == OFDIUM_OK);
            const std::string fr = read_text(report_for(fout));
            CHECK(fr.find("\"strategy\": \"embedded\"") != std::string::npos);
            CHECK(fr.find("\"subset\": true") != std::string::npos);
            CHECK(fr.find("FONT_SUBSET_FAILED") == std::string::npos);
            CHECK(flog.joined.find("FONT_PROGRAM_UNUSABLE") == std::string::npos);
            CHECK(flog.joined.find("FONT_SUBSET_FAILED") == std::string::npos);
            CHECK(flog.joined.find("full program") == std::string::npos);
            CHECK(flog.count_at_level(OFDIUM_LOG_WARNING) == 0);
        }
        // 嵌入程序不可用（裸 CFF）：报告 system_reference + subset=false，日志与报告记录 FONT_PROGRAM_UNUSABLE。
        {
            LogCapture ulog;
            ofdium_callbacks ucb;
            ofdium_callbacks_init(&ucb);
            ucb.on_log = log_capture_cb;
            ucb.user_data = &ulog;
            ofdium_options uopt;
            ofdium_options_init(&uopt);
            const std::filesystem::path uout = dir / "cff_raw_log.ofd";
            CHECK(convert(data_dir() / "cff_raw.pdf", uout, &uopt, &ucb, err, sizeof(err)) == OFDIUM_OK);
            const std::string ur = read_text(report_for(uout));
            CHECK(ur.find("\"strategy\": \"system_reference\", \"subset\": false") != std::string::npos);
            CHECK(ur.find("FONT_PROGRAM_UNUSABLE") != std::string::npos);
            CHECK(ulog.joined.find("FONT_PROGRAM_UNUSABLE") != std::string::npos);
            CHECK(ulog.has_at_level(OFDIUM_LOG_WARNING, "FONT_PROGRAM_UNUSABLE"));
        }
    }

    std::filesystem::remove_all(work, ec);
    if (g_failures != 0) {
        std::fprintf(stderr, "%d ABI check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("ABI integration tests passed\n");
    return 0;
}
