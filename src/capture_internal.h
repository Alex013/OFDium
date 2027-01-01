// 仅 engine 内部使用的 MuPDF 头文件入口；不得被其他模块包含。
#pragma once

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "model.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ofdium::engine::detail {

struct CapturedFontInfo {
    std::string family;
    std::string ps_name;
    std::shared_ptr<const model::EmbeddedFont> embedded;
    bool has_program = false;  // 源 PDF 含字体程序但不可用（如裸 CFF/Type1）
    std::string program_issue;
};

struct CachedFontProgram {
    bool parsed = false;
    bool ok = false;
    std::shared_ptr<const model::EmbeddedFont> embedded;
    std::string family;
    std::string ps_name;
    std::string issue;
};

struct SubstituteSlot {
    std::shared_ptr<const model::EmbeddedFont> font;
    fz_font* fz = nullptr;
};

// 文档级捕获缓存（Phase A）：字体程序按 PDF 对象号缓存并跨页共享；替换字体提取一次。
struct CaptureCache {
    std::map<int, CachedFontProgram> font_programs;
    SubstituteSlot substitute_latin;
    SubstituteSlot substitute_cjk;
};

CaptureCache* create_capture_cache();
void destroy_capture_cache(fz_context* ctx, CaptureCache* cache);

bool capture_page_impl(fz_context* ctx, fz_page* page, model::PageIR& out, std::string& error,
                       ofdium::ofdium_font_policy font_policy, uint32_t max_ops_per_page,
                       CaptureCache* cache);

}  // namespace ofdium::engine::detail
