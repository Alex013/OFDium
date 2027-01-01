#include "platform.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cwchar>
#include <vector>

namespace ofdium::platform {

namespace {

std::string win32_error_text(const char* what, unsigned long code)
{
    return std::string(what) + " failed (win32 error " + std::to_string(code) + ")";
}

std::wstring join_temp_path(const std::wstring& target, uint64_t seq)
{
    return target + L".ofdium." + std::to_wstring(static_cast<unsigned long long>(GetCurrentProcessId())) + L"." +
           std::to_wstring(static_cast<unsigned long long>(seq)) + L".tmp";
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

std::wstring normalized_path(const std::wstring& path)
{
    if (path.empty()) {
        return path;
    }
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return path;
    }
    std::vector<wchar_t> buf(static_cast<size_t>(needed) + 1, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
    if (written == 0 || written >= buf.size()) {
        return path;
    }
    return std::wstring(buf.data(), static_cast<size_t>(written));
}

bool same_lexical_path(const std::wstring& a, const std::wstring& b)
{
    const std::wstring na = normalized_path(a);
    const std::wstring nb = normalized_path(b);
    return CompareStringOrdinal(na.c_str(), static_cast<int>(na.size()), nb.c_str(), static_cast<int>(nb.size()),
                                TRUE) == CSTR_EQUAL;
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
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size)) {
        const DWORD err = GetLastError();
        CloseHandle(h);
        error = win32_error_text("stat input file", static_cast<unsigned long>(err));
        return false;
    }
    CloseHandle(h);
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
    std::vector<unsigned char> buf(64 * 1024);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr)) {
            const DWORD err = GetLastError();
            CloseHandle(h);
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
    CloseHandle(h);
    return true;
}

bool write_file_atomic(const std::wstring& target, const void* data, size_t size, std::string& error)
{
    static std::atomic<uint64_t> seq{0};
    std::wstring temp;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 128; ++attempt) {
        const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
        temp = join_temp_path(target, n);
        h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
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

    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    bool ok = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            error = win32_error_text("write temporary output file", static_cast<unsigned long>(GetLastError()));
            ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }
    if (ok && !FlushFileBuffers(h)) {
        error = win32_error_text("flush temporary output file", static_cast<unsigned long>(GetLastError()));
        ok = false;
    }
    if (!CloseHandle(h) && ok) {
        error = win32_error_text("close temporary output file", static_cast<unsigned long>(GetLastError()));
        ok = false;
    }
    if (!ok) {
        DeleteFileW(temp.c_str());
        return false;
    }
    if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = win32_error_text("replace output file", static_cast<unsigned long>(GetLastError()));
        DeleteFileW(temp.c_str());
        return false;
    }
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
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 128; ++attempt) {
        const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
        temp_ = join_temp_path(target, n);
        h = CreateFileW(temp_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS) {
            error = win32_error_text("create temporary output file", static_cast<unsigned long>(err));
            temp_.clear();
            return false;
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        error = "cannot allocate unique temporary output file name";
        temp_.clear();
        return false;
    }
    handle_ = static_cast<void*>(h);
    target_ = target;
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
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            error = win32_error_text("write temporary output file", static_cast<unsigned long>(GetLastError()));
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
    if (!FlushFileBuffers(h)) {
        error = win32_error_text("flush temporary output file", static_cast<unsigned long>(GetLastError()));
        ok = false;
    }
    if (!CloseHandle(h) && ok) {
        error = win32_error_text("close temporary output file", static_cast<unsigned long>(GetLastError()));
        ok = false;
    }
    handle_ = nullptr;
    if (!ok) {
        DeleteFileW(temp_.c_str());
        temp_.clear();
        return false;
    }
    if (!MoveFileExW(temp_.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = win32_error_text("replace output file", static_cast<unsigned long>(GetLastError()));
        DeleteFileW(temp_.c_str());
        temp_.clear();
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
    if (!committed_ && !temp_.empty()) {
        DeleteFileW(temp_.c_str());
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
