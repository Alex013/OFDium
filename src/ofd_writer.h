#pragma once

#include "model.h"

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
};

// P6 阶段 B：字体子集化回调（由 pipeline 注入 engine::subset_font_program，避免 ofd_writer 依赖 MuPDF）。
using FontSubsetFn = std::function<bool(const model::EmbeddedFont& font, const std::vector<int>& gids,
                                        std::vector<uint8_t>& out, std::string& error)>;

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
    void abort();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 把已规划为写出的页面序列打包为 OFD ZIP 字节（确定性：固定 ID/顺序/时间戳/ZIP 压缩）。
// doc_id_hex 必须为 32 位十六进制字符；非法时使用全 0。extras 含文档元数据与书签。
WriteResult build_ofd(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                      const model::DocumentExtras& extras = model::DocumentExtras{});

// 单页写出预检：在进入整包构建前验证该页能否生成 XML/资源（用于 AUTO 失败回退）。
bool preflight_page(const model::PageIR& page, std::string& error);

}  // namespace ofdium::ofd
