#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ofdium::platform {

// 普通窄字符路径（Windows 系统 ANSI 代码页 CP_ACP）→ UTF-16。空串/转码失败返回 false。
bool acp_to_wide(const char* text, std::wstring& out);

// 普通窄字符文本（CP_ACP，可为空串）→ UTF-8；NULL 或非法 ACP 字节返回 false。
bool acp_to_utf8(const char* text, std::string& out);

// UTF-8 安全截断复制：全程不分配、不抛。最多写入 cap-1 字节并补 NUL；
// 不拆开多字节 UTF-8 码点，非法字节以 '?' 代替；dst 为 NULL 或 cap 为 0 时不写入。
void copy_utf8_truncated(char* dst, size_t cap, const char* text) noexcept;
// 同上，先写 prefix 再写 text（用于 "internal error: " + what() 的无分配拼接）。
void copy_utf8_truncated(char* dst, size_t cap, const char* prefix, const char* text) noexcept;

// 计算绝对规范路径，用于同路径冲突检查；失败时返回原路径。
// 规范化包含：绝对路径、统一分隔符、解析 . ..、去 \\?\ 前缀、去 Win32 组件尾部点/空格、
// 对已存在路径尽量展开 8.3 短名。
std::wstring normalized_path(const std::wstring& path);

// 两个路径是否指向同一规范路径（大小写不敏感，仅词法比较）。
bool same_lexical_path(const std::wstring& a, const std::wstring& b);

// 两个路径是否指向同一文件/目录（S01）：除词法规范化外，还识别已存在文件的大小写、
// 相对/绝对、正反斜杠、尾部点/空格、8.3 短名、符号链接/目录联接与 NTFS 硬链接；
// 不存在的路径按规范化后的父目录最终路径 + 文件名比较。
bool paths_refer_to_same_file(const std::wstring& a, const std::wstring& b);

// 检查路径是否为可读的普通文件；失败时填写 error（英文）。
bool check_readable_file(const std::wstring& path, std::string& error);

// 读取文件内容计算 128 位确定性内容指纹（两个 64 位 FNV 变体），用于 OFD DocID。
bool hash_file(const std::wstring& path, uint64_t& h1, uint64_t& h2, std::string& error);

// 原子写文件：目标同目录临时文件 → 写完 flush → MoveFileExW 替换目标。
// 失败时删除临时文件，目标文件保持原状；error 为英文描述。
bool write_file_atomic(const std::wstring& target, const void* data, size_t size, std::string& error);

// P6 阶段 B：可增量追加的原子文件写入器（边转换边写临时文件，成功 commit 时原子替换）。
class AtomicFileWriter {
public:
    AtomicFileWriter();
    ~AtomicFileWriter();
    AtomicFileWriter(const AtomicFileWriter&) = delete;
    AtomicFileWriter& operator=(const AtomicFileWriter&) = delete;

    bool open(const std::wstring& target, std::string& error);
    bool write(const void* data, size_t size, std::string& error);
    bool commit(std::string& error);
    void abort();
    bool is_open() const { return handle_ != nullptr; }
    uint64_t bytes_written() const { return bytes_written_; }

private:
    void* handle_ = nullptr;
    std::wstring target_;
    std::wstring temp_;
    uint64_t bytes_written_ = 0;
    bool committed_ = false;
};

// 删除文件（不存在视为成功）。
void remove_file_if_exists(const std::wstring& path);

}  // namespace ofdium::platform
