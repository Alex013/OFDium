#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ofdium::platform {

// 普通窄字符路径（Windows 系统 ANSI 代码页 CP_ACP）→ UTF-16。空串/转码失败返回 false。
bool acp_to_wide(const char* text, std::wstring& out);

// 普通窄字符文本（CP_ACP，可为空串）→ UTF-8；NULL 或非法 ACP 字节返回 false。
bool acp_to_utf8(const char* text, std::string& out);

// 计算绝对规范路径，用于同路径冲突检查；失败时返回原路径。
std::wstring normalized_path(const std::wstring& path);

// 两个路径是否指向同一规范路径（大小写不敏感，仅词法比较）。
bool same_lexical_path(const std::wstring& a, const std::wstring& b);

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
