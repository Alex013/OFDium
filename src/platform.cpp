#include "platform.h"

#include "p0_fault.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <string>
#include <vector>

namespace ofdium::platform {

namespace {

// 作用域句柄守卫：任何异常路径都关闭 HANDLE，避免 hash_file / 临时输出等泄漏内核句柄。
struct HandleGuard {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit HandleGuard(HANDLE h) : value(h) {}
    ~HandleGuard()
    {
        if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    HANDLE get() const { return value; }
    HANDLE release()
    {
        const HANDLE h = value;
        value = INVALID_HANDLE_VALUE;
        return h;
    }
};

std::string win32_error_text(const char* what, unsigned long code)
{
    return std::string(what) + " failed (win32 error " + std::to_string(code) + ")";
}

std::wstring join_temp_path(const std::wstring& target, uint64_t seq)
{
    return target + L".ofdium." + std::to_wstring(static_cast<unsigned long long>(GetCurrentProcessId())) + L"." +
           std::to_wstring(static_cast<unsigned long long>(seq)) + L".tmp";
}

// 去掉 Win32 扩展路径前缀，使 \\?\C:\x 与 C:\x、\\?\UNC\srv\share 与 \\srv\share 可比较。
std::wstring strip_extended_prefix(const std::wstring& path)
{
    if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        return L"\\\\" + path.substr(8);
    }
    if (path.rfind(L"\\\\?\\", 0) == 0) {
        return path.substr(4);
    }
    if (path.rfind(L"\\??\\", 0) == 0) {
        return path.substr(4);
    }
    return path;
}

// Win32 文件 API 会忽略路径组件末尾的空格与点（未使用 \\?\ 前缀时）；
// 冲突比较前按组件裁掉，避免 "a.ofd " / "a.ofd." 绕过同文件检查。
std::wstring trim_trailing_dot_space_components(const std::wstring& path)
{
    if (path.empty()) return path;
    std::wstring out;
    out.reserve(path.size());
    size_t start = 0;
    for (;;) {
        const size_t sep = path.find(L'\\', start);
        const size_t end = (sep == std::wstring::npos) ? path.size() : sep;
        std::wstring component = path.substr(start, end - start);
        const bool is_drive = (start == 0 && component.size() == 2 && component[1] == L':');
        if (!component.empty() && !is_drive) {
            size_t trimmed = component.size();
            while (trimmed > 0 && (component[trimmed - 1] == L' ' || component[trimmed - 1] == L'.')) {
                --trimmed;
            }
            component.resize(trimmed);
        }
        out += component;
        if (sep == std::wstring::npos) break;
        out += L'\\';
        start = end + 1;
    }
    return out;
}

bool compare_ordinal_ignore_case(const std::wstring& a, const std::wstring& b)
{
    if (a.size() > 0x7FFFFFFFu || b.size() > 0x7FFFFFFFu) return a == b;
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}

struct FileIdentity {
    DWORD volume = 0;
    DWORD index_high = 0;
    DWORD index_low = 0;
    bool valid = false;
};

bool same_identity(const FileIdentity& a, const FileIdentity& b)
{
    return a.valid && b.valid && a.volume == b.volume && a.index_high == b.index_high && a.index_low == b.index_low;
}

bool final_path_from_handle(HANDLE h, std::wstring& out)
{
    out.clear();
    const DWORD needed = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0) return false;
    std::vector<wchar_t> buf(static_cast<size_t>(needed) + 1, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || static_cast<size_t>(written) >= buf.size()) return false;
    out.assign(buf.data(), static_cast<size_t>(written));
    out = strip_extended_prefix(out);
    out = trim_trailing_dot_space_components(out);
    return !out.empty();
}

// 探测已存在路径：返回打开结果、卷+文件索引（硬链接/符号链接同一目标）与最终规范路径。
bool probe_existing(const std::wstring& path, FileIdentity& id, std::wstring& final_path)
{
    id = FileIdentity{};
    final_path.clear();
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    HandleGuard guard(h);
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info)) {
        id.volume = info.dwVolumeSerialNumber;
        id.index_high = info.nFileIndexHigh;
        id.index_low = info.nFileIndexLow;
        id.valid = true;
    }
    (void)final_path_from_handle(h, final_path);
    return true;
}

// 规范化比较路径：已存在时使用句柄最终路径（解析 8.3/符号链接/目录联接）；
// 不存在时解析父目录最终路径后拼接文件名，捕获经由父目录别名的冲突。
std::wstring canonical_compare_path(const std::wstring& path, bool exists, const std::wstring& final_path)
{
    if (exists && !final_path.empty()) return final_path;
    const std::wstring abs = normalized_path(path);
    if (abs.empty()) return abs;
    const size_t sep = abs.find_last_of(L'\\');
    if (sep == std::wstring::npos || sep + 1 >= abs.size()) return abs;
    const std::wstring parent = abs.substr(0, sep + 1);
    const std::wstring leaf = abs.substr(sep + 1);
    if (leaf.empty()) return abs;
    FileIdentity id;
    std::wstring parent_final;
    if (probe_existing(parent, id, parent_final) && !parent_final.empty()) {
        std::wstring joined = parent_final;
        if (!joined.empty() && joined.back() != L'\\') joined += L'\\';
        joined += leaf;
        return trim_trailing_dot_space_components(joined);
    }
    return abs;
}

void append_utf8(char* dst, size_t limit, size_t& used, const char* text) noexcept
{
    if (text == nullptr) return;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
    while (*p != 0) {
        const unsigned char b = *p;
        size_t len = 0;
        if (b < 0x80) {
            len = 1;
        }
        else if ((b & 0xE0) == 0xC0) {
            len = 2;
        }
        else if ((b & 0xF0) == 0xE0) {
            len = 3;
        }
        else if ((b & 0xF8) == 0xF0) {
            len = 4;
        }
        else {
            if (used + 1 > limit) return;
            dst[used++] = '?';
            ++p;
            continue;
        }
        bool valid = true;
        for (size_t k = 1; k < len; ++k) {
            if ((p[k] & 0xC0) != 0x80) {
                valid = false;
                break;
            }
        }
        if (valid) {
            if (len == 2) {
                if (b < 0xC2) valid = false;
            }
            else if (len == 3) {
                if (b == 0xE0 && p[1] < 0xA0) valid = false;
                else if (b == 0xED && p[1] >= 0xA0) valid = false;  // UTF-16 代理区
            }
            else if (len == 4) {
                if (b > 0xF4) valid = false;
                else if (b == 0xF0 && p[1] < 0x90) valid = false;
                else if (b == 0xF4 && p[1] >= 0x90) valid = false;
            }
        }
        if (!valid) {
            if (used + 1 > limit) return;
            dst[used++] = '?';
            ++p;
            continue;
        }
        if (used + len > limit) return;  // 不截断在码点中间
        for (size_t k = 0; k < len; ++k) dst[used++] = static_cast<char>(p[k]);
        p += len;
    }
}

}  // namespace

bool acp_to_wide(const char* text, std::wstring& out)
{
    out.clear();
    if (text == nullptr || *text == '\0') {
        return false;
    }
    const int needed = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    std::vector<wchar_t> buf(static_cast<size_t>(needed));
    const int written = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, -1, buf.data(), needed);
    if (written <= 0) {
        return false;
    }
    out.assign(buf.data(), static_cast<size_t>(written > 0 ? written - 1 : 0));
    return !out.empty();
}

bool acp_to_utf8(const char* text, std::string& out)
{
    out.clear();
    if (text == nullptr) {
        return false;
    }
    const int wlen = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::vector<wchar_t> wbuf(static_cast<size_t>(wlen));
    if (MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, -1, wbuf.data(), wlen) <= 0) {
        return false;
    }
    const int ulen = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wbuf.data(), wlen - 1, nullptr, 0, nullptr,
                                         nullptr);
    if (ulen < 0) {
        return false;
    }
    std::vector<char> ubuf(static_cast<size_t>(ulen));
    if (ulen > 0 &&
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wbuf.data(), wlen - 1, ubuf.data(), ulen, nullptr,
                            nullptr) <= 0) {
        return false;
    }
    out.assign(ubuf.data(), ubuf.size());
    return true;
}

void copy_utf8_truncated(char* dst, size_t cap, const char* text) noexcept
{
    if (dst == nullptr || cap == 0) return;
    dst[0] = '\0';
    if (text == nullptr) return;
    size_t used = 0;
    append_utf8(dst, cap - 1, used, text);
    dst[used] = '\0';
}

void copy_utf8_truncated(char* dst, size_t cap, const char* prefix, const char* text) noexcept
{
    if (dst == nullptr || cap == 0) return;
    dst[0] = '\0';
    size_t used = 0;
    append_utf8(dst, cap - 1, used, prefix);
    append_utf8(dst, cap - 1, used, text);
    dst[used] = '\0';
}

std::wstring normalized_path(const std::wstring& path)
{
    if (path.empty()) return path;
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) return path;
    std::vector<wchar_t> buf(static_cast<size_t>(needed) + 1, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
    if (written == 0 || static_cast<size_t>(written) >= buf.size()) return path;
    std::wstring abs(buf.data(), static_cast<size_t>(written));
    abs = strip_extended_prefix(abs);
    abs = trim_trailing_dot_space_components(abs);
    // 已存在时展开 8.3 短名；不存在时保持规范化绝对路径。
    const DWORD long_needed = GetLongPathNameW(abs.c_str(), nullptr, 0);
    if (long_needed > 0) {
        std::vector<wchar_t> long_buf(static_cast<size_t>(long_needed) + 1, L'\0');
        const DWORD long_written =
            GetLongPathNameW(abs.c_str(), long_buf.data(), static_cast<DWORD>(long_buf.size()));
        if (long_written > 0 && static_cast<size_t>(long_written) < long_buf.size()) {
            abs.assign(long_buf.data(), static_cast<size_t>(long_written));
            abs = strip_extended_prefix(abs);
            abs = trim_trailing_dot_space_components(abs);
        }
    }
    return abs;
}

bool same_lexical_path(const std::wstring& a, const std::wstring& b)
{
    return compare_ordinal_ignore_case(normalized_path(a), normalized_path(b));
}

bool paths_refer_to_same_file(const std::wstring& a, const std::wstring& b)
{
    if (a.empty() || b.empty()) return false;
    FileIdentity id_a;
    FileIdentity id_b;
    std::wstring final_a;
    std::wstring final_b;
    const bool exists_a = probe_existing(a, id_a, final_a);
    const bool exists_b = probe_existing(b, id_b, final_b);
    if (exists_a && exists_b && id_a.valid && id_b.valid) {
        // 两者都存在：卷+文件索引相同即同一文件（硬链接/符号链接/目录联接/大小写/8.3 均覆盖）。
        return same_identity(id_a, id_b);
    }
    const std::wstring canon_a = canonical_compare_path(a, exists_a, final_a);
    const std::wstring canon_b = canonical_compare_path(b, exists_b, final_b);
    return compare_ordinal_ignore_case(canon_a, canon_b);
}

bool check_readable_file(const std::wstring& path, std::string& error)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        error = win32_error_text("open input file", static_cast<unsigned long>(err));
        return false;
    }
    HandleGuard guard(h);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(guard.get(), &size)) {
        const DWORD err = GetLastError();
        error = win32_error_text("stat input file", static_cast<unsigned long>(err));
        return false;
    }
    if (size.QuadPart == 0) {
        error = "input file is empty";
        return false;
    }
    return true;
}

bool hash_file(const std::wstring& path, uint64_t& h1, uint64_t& h2, std::string& error)
{
    h1 = 1469598103934665603ULL;
    h2 = 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = win32_error_text("open input file for hashing", static_cast<unsigned long>(GetLastError()));
        return false;
    }
    // 句柄一取得立即交给守卫：后续缓冲分配/读取/错误字符串分配抛异常也不泄漏 HANDLE。
    HandleGuard guard(h);
    ::ofdium::testing::fault_point("platform.hash");
    std::vector<unsigned char> buf(64 * 1024);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(guard.get(), buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr)) {
            const DWORD err = GetLastError();
            error = win32_error_text("read input file for hashing", static_cast<unsigned long>(err));
            return false;
        }
        if (read == 0) {
            break;
        }
        for (DWORD i = 0; i < read; ++i) {
            const uint8_t b = buf[i];
            h1 ^= b;
            h1 *= 1099511628211ULL;
            h2 = (h2 ^ (static_cast<uint64_t>(b) + 0x9E)) * 0x100000001B3ULL;
            h2 ^= h2 >> 29;
        }
    }
    return true;
}

bool write_file_atomic(const std::wstring& target, const void* data, size_t size, std::string& error)
{
    static std::atomic<uint64_t> seq{0};
    std::wstring temp;
    HANDLE created = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 128; ++attempt) {
        const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
        std::wstring candidate = join_temp_path(target, n);
        HANDLE h = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            // 只有 CREATE_NEW 成功的文件才归本调用所有，后续只删除自己创建的临时文件。
            temp = std::move(candidate);
            created = h;
            break;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS) {
            error = win32_error_text("create temporary output file", static_cast<unsigned long>(err));
            return false;
        }
    }
    if (created == INVALID_HANDLE_VALUE) {
        error = "cannot allocate unique temporary output file name";
        return false;
    }
    bool committed = false;
    // 注意析构顺序：TempOwned 必须先构造、HandleGuard 后构造，异常展开时先由
    // HandleGuard 关闭句柄（本文件以 share=0 打开），再由 TempOwned 删除临时文件；
    // 否则句柄仍占用会导致 DeleteFileW 失败并残留临时文件。
    struct TempOwned {
        const std::wstring& path;
        bool& done;
        ~TempOwned()
        {
            if (!done) DeleteFileW(path.c_str());
        }
    } temp_owned{temp, committed};
    HandleGuard guard(created);
    // 报告临时文件已独占创建并受守卫保护，此注入点之后的任何异常都只清理自身临时文件。
    ::ofdium::testing::fault_point("platform.report");

    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    if (remaining > 0) {
        // 实际写入前注入点（供异常安全验证）：不得残留临时文件或破坏目标文件。
        ::ofdium::testing::fault_point("platform.write");
    }
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
        DWORD written = 0;
        if (!WriteFile(guard.get(), ptr, chunk, &written, nullptr) || written != chunk) {
            const DWORD err = GetLastError();
            error = win32_error_text("write temporary output file", static_cast<unsigned long>(err));
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    if (!FlushFileBuffers(guard.get())) {
        const DWORD err = GetLastError();
        error = win32_error_text("flush temporary output file", static_cast<unsigned long>(err));
        return false;
    }
    if (!CloseHandle(guard.release())) {
        const DWORD err = GetLastError();
        error = win32_error_text("close temporary output file", static_cast<unsigned long>(err));
        return false;
    }
    if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        error = win32_error_text("replace output file", static_cast<unsigned long>(err));
        return false;
    }
    committed = true;
    return true;
}

AtomicFileWriter::AtomicFileWriter() = default;

AtomicFileWriter::~AtomicFileWriter()
{
    if (!committed_) abort();
}

bool AtomicFileWriter::open(const std::wstring& target, std::string& error)
{
    if (handle_ != nullptr) {
        error = "atomic file writer already open";
        return false;
    }
    static std::atomic<uint64_t> seq{0};
    std::wstring temp;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 128; ++attempt) {
        const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
        std::wstring candidate = join_temp_path(target, n);
        HANDLE attempt_handle =
            CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (attempt_handle != INVALID_HANDLE_VALUE) {
            // 只有 CREATE_NEW 成功后才记录所有权；循环中已存在的同名文件属于他人，绝不删除。
            temp = std::move(candidate);
            h = attempt_handle;
            break;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS) {
            error = win32_error_text("create temporary output file", static_cast<unsigned long>(err));
            return false;
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        error = "cannot allocate unique temporary output file name";
        return false;
    }
    temp_ = std::move(temp);
    handle_ = static_cast<void*>(h);
    try {
        target_ = target;
    }
    catch (...) {
        // 赋值异常时清理自己刚创建的临时文件，保持对象可析构且不影响他人文件。
        CloseHandle(h);
        handle_ = nullptr;
        DeleteFileW(temp_.c_str());
        temp_.clear();
        throw;
    }
    bytes_written_ = 0;
    committed_ = false;
    return true;
}

bool AtomicFileWriter::write(const void* data, size_t size, std::string& error)
{
    if (handle_ == nullptr) {
        error = "atomic file writer is not open";
        return false;
    }
    HANDLE h = static_cast<HANDLE>(handle_);
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
        // 原子输出实际写入前注入点：抛异常后由上层 abort/析构清理临时文件，目标保持原状。
        ::ofdium::testing::fault_point("platform.write");
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            const DWORD err = GetLastError();
            error = win32_error_text("write temporary output file", static_cast<unsigned long>(err));
            return false;
        }
        ptr += written;
        remaining -= written;
        bytes_written_ += written;
    }
    return true;
}

bool AtomicFileWriter::commit(std::string& error)
{
    if (handle_ == nullptr || committed_) {
        error = "atomic file writer is not open";
        return false;
    }
    HANDLE h = static_cast<HANDLE>(handle_);
    bool ok = true;
    DWORD failure = 0;
    if (!FlushFileBuffers(h)) {
        failure = GetLastError();
        ok = false;
    }
    if (!CloseHandle(h) && ok) {
        failure = GetLastError();
        ok = false;
    }
    handle_ = nullptr;
    if (!ok) {
        // 先清理自身临时文件，再构造错误文本（错误文本分配失败也不残留临时文件）。
        DeleteFileW(temp_.c_str());
        temp_.clear();
        error = win32_error_text("flush temporary output file", static_cast<unsigned long>(failure));
        return false;
    }
    if (!MoveFileExW(temp_.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        DeleteFileW(temp_.c_str());
        temp_.clear();
        error = win32_error_text("replace output file", static_cast<unsigned long>(err));
        return false;
    }
    temp_.clear();
    committed_ = true;
    return true;
}

void AtomicFileWriter::abort()
{
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
    // temp_ 仅在成功 CREATE_NEW 后非空，因此这里只会删除自己创建的临时文件。
    if (!committed_ && !temp_.empty()) {
        DeleteFileW(temp_.c_str());
        temp_.clear();
    }
    else if (committed_) {
        temp_.clear();
    }
}

void remove_file_if_exists(const std::wstring& path)
{
    if (!path.empty()) {
        DeleteFileW(path.c_str());
    }
}

}  // namespace ofdium::platform
