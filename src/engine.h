#pragma once

#include <ofdium/ofdium.h>

#include "model.h"

#include <memory>
#include <string>
#include <vector>

namespace ofdium::engine {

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

    // 读取页面几何（pt，已应用 CropBox/旋转，左上原点）。
    bool page_box_pt(int page_index, double box[4], EngineError& error) const;

    // 捕获页面绘制事件为 IR；不处理 planner 回退。font_policy 决定字体嵌入/替换/轮廓化。
    bool capture_page(int page_index, model::PageIR& out, EngineError& error,
                      ofdium::ofdium_font_policy font_policy = OFDIUM_FONT_POLICY_AUTO) const;

    // 整页渲染为 PNG/JPEG 字节。
    bool render_page(int page_index, int dpi, ofdium_raster_format format, int jpeg_quality, model::RenderedImage& out,
                     EngineError& error) const;

private:
    struct Impl;
    explicit Document(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

const char* mupdf_version();

}  // namespace ofdium::engine
