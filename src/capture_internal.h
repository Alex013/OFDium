// 仅 engine 内部使用的 MuPDF 头文件入口；不得被其他模块包含。
#pragma once

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "capture_geometry.h"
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

// 捕获页面链接注释（URI / 内部 Goto）。供 capture_page_impl 与管线独立获取链接两条路径复用：
// - 调用方必须预填 out.box_pt / width_mm / height_mm，偏移使用 box_pt[0]/box_pt[1]；
// - 非 OOM 的 MuPDF 错按既有逻辑写入 out.warnings（坏链接跳过，不使整页失败）；
// - OOM（真实 MuPDF FZ_ERROR_SYSTEM+ENOMEM 或 C++ bad_alloc）向上抛出 std::bad_alloc；
// - 保留 "capture.links" 故障注入点，注入异常同样向上抛出。
void capture_links_impl(fz_context* ctx, fz_page* page, model::PageIR& out);

}  // namespace ofdium::engine::detail
