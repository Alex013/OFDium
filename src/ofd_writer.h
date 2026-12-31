#pragma once

#include "model.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ofdium::ofd {

struct WriteResult {
    bool ok = false;
    std::vector<uint8_t> bytes;
    std::string error;
};

// 把已规划为写出的页面序列打包为 OFD ZIP 字节（确定性：固定 ID/顺序/时间戳/ZIP 压缩）。
// doc_id_hex 必须为 32 位十六进制字符；非法时使用全 0。extras 含文档元数据与书签。
WriteResult build_ofd(const std::vector<model::PageIR>& pages, const std::string& doc_id_hex,
                      const model::DocumentExtras& extras = model::DocumentExtras{});

// 单页写出预检：在进入整包构建前验证该页能否生成 XML/资源（用于 AUTO 失败回退）。
bool preflight_page(const model::PageIR& page, std::string& error);

}  // namespace ofdium::ofd
