#pragma once

#include <ofdium/ofdium.h>

#include "model.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace ofdium::engine {

namespace detail {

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
    model::DocumentMetadata metadata() const;
    std::vector<model::OutlineNode> outline() const;

    // 打开阶段 MuPDF 修复/告警信息（如 xref 修复），并结束收集；日志不直接输出到 stderr。
    std::vector<std::string> take_mupdf_messages();

    // 读取页面几何（pt，已应用 CropBox/旋转，左上原点）。
    bool page_box_pt(int page_index, double box[4], EngineError& error) const;

    // 捕获页面绘制事件为 IR；不处理 planner 回退。font_policy 决定字体嵌入/替换/轮廓化。
    bool capture_page(int page_index, model::PageIR& out, EngineError& error,
                      ofdium::ofdium_font_policy font_policy = OFDIUM_FONT_POLICY_AUTO,
                      uint32_t max_ops_per_page = 0) const;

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
