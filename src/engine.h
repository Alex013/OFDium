#pragma once

#include <ofdium/ofdium.h>

#include "model.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace ofdium::engine {

namespace detail {

// 书签遍历边界：保留既有合理上限（深度 32、节点总数 20000），达到上限或加载/解析失败时
// 由 Document::outline 追加可读诊断（不静默截断）。
inline constexpr int kMaxOutlineDepth = 32;
inline constexpr size_t kMaxOutlineNodes = 20000;

// P0：MuPDF 警告/错误日志收集器（不含 MuPDF 类型，测试可直接验证回调与截断诊断）。
// 容量与单条长度均有限制；发生丢弃/截断时 drain 会追加一条可诊断说明。
struct MupdfMessageLog {
    static constexpr size_t kMaxMessages = 64;
    static constexpr size_t kMaxMessageChars = 2048;
    bool collect = true;
    bool truncated = false;
    size_t dropped = 0;
    size_t clipped = 0;
    std::vector<std::string> messages;
};

// 注册到 fz_set_warning_callback / fz_set_error_callback；noexcept，绝不向 MuPDF C 栈抛异常。
void mupdf_message_cb(void* user, const char* message) noexcept;

// 取出已收集的消息并重置截断计数；若发生容量/长度截断，末尾追加一条诊断字符串。
std::vector<std::string> drain_mupdf_messages(MupdfMessageLog& log);

// 将 MuPDF 错误分类（fz_caught / fz_caught_errno / caught 文本）映射为稳定错误码：
//  - OOM 提示或 SYSTEM+ENOMEM → OUT_OF_MEMORY；
//  - SYSTEM（非 OOM）→ IO；
//  - FORMAT/SYNTAX → OPEN_PDF；
//  - LIMIT → BUDGET_EXCEEDED；UNSUPPORTED → UNSUPPORTED_INPUT；
//  - 其余（GENERIC/ARGUMENT/LIBRARY/NOERROR 等）→ fallback（由调用阶段决定）。
// 输入为整数值，不向 engine.h 暴露 MuPDF 类型；只在 fz_catch 之外调用。
ofdium::ofdium_error_code map_mupdf_error(int mupdf_error, int system_errno, const char* message,
                                          ofdium::ofdium_error_code fallback) noexcept;

}  // namespace detail

struct EngineError {
    ofdium::ofdium_error_code code = OFDIUM_ERR_INTERNAL;
    std::string message;
};

struct DocumentInfo {
    int page_count = 0;
    bool encrypted = false;
};

class Document {
public:
    static std::unique_ptr<Document> open(const std::wstring& path, const std::string& password, bool has_password,
                                          EngineError& error);
    ~Document();
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    const DocumentInfo& info() const;

    // P5：文档元数据与书签（outline 目标页为 0 起始源页序号）。
    // outline 保留深度/节点上限；达到上限或遇到非 OOM 加载/解析失败时，把可读诊断追加到
    // warnings（可为 nullptr），由调用方（管线）按 MUPDF_WARNING 写入日志与报告；
    // MuPDF OOM 以 std::bad_alloc 向上传播（管线映射 OUT_OF_MEMORY）。
    model::DocumentMetadata metadata() const;
    std::vector<model::OutlineNode> outline(std::vector<std::string>* warnings = nullptr) const;

    // 打开阶段 MuPDF 修复/告警信息（如 xref 修复），并结束收集；日志不直接输出到 stderr。
    std::vector<std::string> take_mupdf_messages();

    // 读取页面几何（pt，已应用 CropBox/旋转，左上原点）。
    bool page_box_pt(int page_index, double box[4], EngineError& error) const;

    // 捕获页面绘制事件为 IR；不处理 planner 回退。font_policy 决定字体嵌入/替换/轮廓化。
    bool capture_page(int page_index, model::PageIR& out, EngineError& error,
                      ofdium::ofdium_font_policy font_policy = OFDIUM_FONT_POLICY_AUTO,
                      uint32_t max_ops_per_page = 0) const;

    // RASTER 模式链接保留：仅加载页面并调用捕获助手提供的 detail::capture_links_impl，
    // 不执行矢量捕获。out 需由调用方预填 box_pt/width_mm/height_mm（链接矩形按页尺寸换算），
    // 非 OOM 的链接告警由捕获助手写入 out.warnings；页面加载失败或 OOM 返回 false 并填 error。
    bool capture_links(int page_index, model::PageIR& out, EngineError& error) const;

    // 整页渲染为 PNG/JPEG 字节。
    bool render_page(int page_index, int dpi, ofdium_raster_format format, int jpeg_quality, model::RenderedImage& out,
                     EngineError& error) const;

private:
    struct Impl;
    explicit Document(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

const char* mupdf_version();

// 对嵌入字体程序做子集化并保留原 GID 编号：TrueType 保留 glyf/loca 的 GID 槽位
// （未用字形清空），OpenType/CFF 使用 MuPDF CFF 子集器（未用 CharString 写 endchar）。
// 输入为整个 SFNT（.ttf/.otf）；成功时 out 为更小的字体程序。失败返回 false，调用方保留整字体。
bool subset_font_program(const model::EmbeddedFont& font, const std::vector<int>& gids,
                         std::vector<uint8_t>& out, std::string& error);

}  // namespace ofdium::engine
