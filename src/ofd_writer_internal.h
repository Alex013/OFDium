#pragma once

// 私有内部/测试接口：不属于公开 C ABI，仅供 ofd_writer 实现与单元测试使用。
// ZIP32 上限可注入，便于在小规模数据上验证全部上限/累加边界，而不生成超大文件。

#include "ofd_writer.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ofdium::ofd::detail {

// ZIP32（不做 ZIP64）硬上限；默认值即实际写出时使用的上限：
// - 条目数 <= 0xFFFE：EOCD 的 0xFFFF 是 ZIP64 标记值，不能作为普通计数值写出；
// - 名称长度 <= 0xFFFF：UTF-8 字节数（本地头/中央目录均为 16 位字段，无 ZIP64 扩展）；
// - 单条目压缩/未压缩大小、条目本地头偏移、中央目录大小/偏移 <= 0xFFFFFFFE：
//   0xFFFFFFFF 是 ZIP64 扩展字段标记值，不能代表真实值；
// - 归档总字节数（含 EOCD）<= 0xFFFFFFFF（4 GiB - 1）。
struct Zip32Limits {
    uint64_t max_archive_size = 0xFFFFFFFFull;
    uint64_t max_entry_size = 0xFFFFFFFEull;
    uint64_t max_offset = 0xFFFFFFFEull;
    uint32_t max_entries = 0xFFFEu;
    uint32_t max_name_length = 0xFFFFu;
};

inline Zip32Limits default_zip32_limits() noexcept
{
    return Zip32Limits{};
}

// build_ofd 的可注入上限版本（build_ofd 等价于 default_zip32_limits）。
WriteResult build_ofd_with_limits(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                                  const model::DocumentExtras& extras, const Zip32Limits& limits);

// 内存 ZIP 条目输入：用于直接验证条目数/名称长度/大小/偏移边界。
struct ZipInputEntry {
    std::string name;
    std::vector<uint8_t> data;
    bool compress = true;
};

// 按 ZIP32 上限打包给定量条目；失败时 ok=false、bytes 为空，error_code 区分上限与内部错误。
WriteResult build_zip_for_testing(const std::vector<ZipInputEntry>& entries, const Zip32Limits& limits);

// StreamWriter 私有的带上限 begin 入口；常规 begin 使用 default_zip32_limits()。
class StreamWriterAccess {
public:
    static bool begin_with_limits(StreamWriter& writer, const std::wstring& output_path,
                                  const std::string& doc_id_hex, const model::DocumentExtras& extras,
                                  FontSubsetFn subset_fn, const Zip32Limits& limits, std::string& error);
};

}  // namespace ofdium::ofd::detail
