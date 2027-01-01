#pragma once

#include "model.h"
#include "ofdium/ofdium.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ofdium::ofd {

struct WriteResult {
    bool ok = false;
    std::vector<uint8_t> bytes;
    std::string error;
    // 失败分类（成功为 OFDIUM_OK）：
    // - OFDIUM_ERR_UNSUPPORTED_FEATURE：ZIP32 上限（大小/偏移/条目数/名称长度）等资源上限；
    // - OFDIUM_ERR_IO：实际文件/临时 spool 读写失败；
    // - OFDIUM_ERR_OUT_OF_MEMORY：分配失败（build_ofd 不抛出，转为该错误码）；
    // - OFDIUM_ERR_INTERNAL：内部数据错误（如非有限几何）。
    ofdium_error_code error_code = OFDIUM_OK;
};

// P6 阶段 B：字体子集化回调（由 pipeline 注入 engine::subset_font_program，避免 ofd_writer 依赖 MuPDF）。
using FontSubsetFn = std::function<bool(const model::EmbeddedFont& font, const std::vector<int>& gids,
                                        std::vector<uint8_t>& out, std::string& error)>;

namespace detail {
class StreamWriterAccess;
}

// P6 阶段 B：页面级流式 OFD 写出器。add_page 立即把页面 XML/图片写入临时 spool，
// finish 按原有 ZIP 顺序写出元数据/资源/页面/字体并原子提交；内存占用 O(单页 + 唯一资源)。
class StreamWriter {
public:
    StreamWriter();
    ~StreamWriter();
    StreamWriter(const StreamWriter&) = delete;
    StreamWriter& operator=(const StreamWriter&) = delete;

    bool begin(const std::wstring& output_path, const std::string& doc_id_hex, const model::DocumentExtras& extras,
               FontSubsetFn subset_fn, std::string& error);
    bool add_page(const model::PageIR& page, std::string& error);
    bool finish(std::vector<std::string>& subset_font_names, uint64_t& byte_size, std::string& error);
    void abort() noexcept;

    // 最近一次 begin/add_page/finish 的失败分类（成功为 OFDIUM_OK）：
    // ZIP32 超限 -> OFDIUM_ERR_UNSUPPORTED_FEATURE；实际 I/O -> OFDIUM_ERR_IO；
    // 其它内部错误 -> OFDIUM_ERR_INTERNAL。OOM 通过重新抛出 std::bad_alloc 传播，不在此返回。
    ofdium_error_code last_error_code() const noexcept;

    // finish 成功后查询：该嵌入字体资源是否实际以子集字形程序写出（false 表示整字体或未登记）。
    // 按实际字体资源（指针 -> 内容键 -> 资源 ID -> 字体记录）判定，不受同名不同字体影响；
    // 全程无内存分配、不抛异常。
    bool font_was_subset(const model::EmbeddedFont& font) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend class detail::StreamWriterAccess;
};

// 把已规划为写出的页面序列打包为 OFD ZIP 字节（确定性：固定 ID/顺序/时间戳/ZIP 压缩）。
// doc_id_hex 必须为 32 位十六进制字符；非法时使用全 0。extras 含文档元数据与书签。
WriteResult build_ofd(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                      const model::DocumentExtras& extras = model::DocumentExtras{});

// 单页写出预检：在进入整包构建前验证该页能否生成 XML/资源（用于 AUTO 失败回退）。
// OOM（std::bad_alloc）会重新抛出，由管线映射为 OUT_OF_MEMORY，不误判为页面写出失败。
bool preflight_page(const model::PageIR& page, std::string& error);

}  // namespace ofdium::ofd
