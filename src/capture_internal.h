// 仅 engine 内部使用的 MuPDF 头文件入口；不得被其他模块包含。
#pragma once

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "model.h"

#include <string>

namespace ofdium::engine::detail {

bool capture_page_impl(fz_context* ctx, fz_page* page, model::PageIR& out, std::string& error,
                       ofdium::ofdium_font_policy font_policy, uint32_t max_ops_per_page);

}  // namespace ofdium::engine::detail
