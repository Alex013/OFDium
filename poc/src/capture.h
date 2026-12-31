// P0 技术验证原型：MuPDF 自定义设备捕获（原型代码，不属于交付 DLL 的正式接口）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <mupdf/fitz.h>

namespace p0 {

constexpr double kMmPerPt = 25.4 / 72.0;

struct Rgb {
    uint8_t r = 0, g = 0, b = 0;
};

struct PathCmd {
    char op = 0;  // 'M' 移动, 'L' 直线, 'B' 三次贝塞尔, 'C' 闭合
    int n = 0;    // 坐标分量个数
    float p[6] = {0, 0, 0, 0, 0, 0};
};

// 活动裁剪路径快照（页面坐标 pt）。IR 中每个图元记录其绘制时生效的裁剪集合索引。
struct ClipPath {
    std::vector<PathCmd> cmds;
    bool even_odd = false;
    float bbox[4] = {0, 0, 0, 0};  // 页面坐标 pt: x0 y0 x1 y1
};

struct PathItem {
    std::vector<PathCmd> cmds;
    int clip_set = -1;  // 索引 PageCapture::clip_sets；-1 表示无裁剪
    bool fill = false;
    bool stroke = false;
    bool even_odd = false;
    Rgb color;
    float alpha = 1.0f;
    float line_width = 1.0f;  // 页面坐标 pt（已乘 CTM 缩放）
    int cap = FZ_LINECAP_BUTT;
    int join = FZ_LINEJOIN_MITER;
    float miter = 10.0f;
    float dash_phase = 0.0f;
    std::vector<float> dashes;
    float bbox[4] = {0, 0, 0, 0};  // 页面坐标 pt: x0 y0 x1 y1
};

struct GlyphItem {
    int gid = -1;
    int ucs = -1;
    float ox = 0;  // 字形原点（页面坐标 pt）
    float oy = 0;
};

struct TextItem {
    std::string font_name;
    bool bold = false, italic = false, serif = false, mono = false, type3 = false;
    float size_pt = 0;  // 字号（页面坐标 pt）
    Rgb color;          // 填充文字为填充色，描边文字为描边色
    float alpha = 1.0f;
    bool fill = true;
    bool stroke = false;
    int clip_set = -1;
    // 描边文字（PDF Tr 1/2 的 stroke 部分）的描边样式，单位与 PathItem 一致（页面 pt）
    float line_width = 1.0f;
    int cap = FZ_LINECAP_BUTT;
    int join = FZ_LINEJOIN_MITER;
    float miter = 10.0f;
    float dash_phase = 0.0f;
    std::vector<float> dashes;
    bool vertical = false;
    bool rotated = false;
    float bbox[4] = {0, 0, 0, 0};  // 页面坐标 pt
    std::vector<GlyphItem> glyphs;
};

struct ImageItem {
    std::string format;  // "png" 或 "jpg"
    std::vector<uint8_t> bytes;
    int width = 0, height = 0;
    float rect[4] = {0, 0, 0, 0};  // 页面坐标 pt: x0 y0 x1 y1
    float alpha = 1.0f;
    int clip_set = -1;
    bool rotated = false;
    std::string codec;  // "jpeg-passthrough" 或 "png-reencoded"
};

struct Counts {
    uint32_t paths = 0, strokes = 0, fills = 0;
    uint32_t texts = 0, glyphs = 0, images = 0;
    uint32_t clips = 0, stroke_clips = 0, text_clips = 0, image_clips = 0;
    uint32_t shadings = 0, tiles = 0, groups = 0, nondefault_groups = 0;
    uint32_t masks = 0, layers = 0, image_masks = 0;
    uint32_t stroke_texts = 0, ignore_texts = 0, type3_texts = 0;
    uint32_t rotated_texts = 0, rotated_images = 0;
    uint32_t unmapped_unicode = 0;
};

struct PageCapture {
    float bound[4] = {0, 0, 0, 0};  // 页面坐标 pt: x0 y0 x1 y1
    std::vector<PathItem> paths;
    std::vector<TextItem> texts;
    std::vector<ImageItem> images;
    std::vector<std::vector<ClipPath>> clip_sets;  // 裁剪栈快照池（对象空间换算在写出阶段完成）
    Counts counts;
    std::vector<std::string> fallbacks;  // 回退原因码（去重）

    void add_fallback(const std::string& reason);
};

// 用 CaptureDevice 运行一页并把绘制事件归一化为 PageCapture。失败抛 std::runtime_error。
PageCapture capture_page(fz_context* ctx, fz_page* page);

struct RenderedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> png;
};

// 用 MuPDF 渲染页面为 RGB PNG（白色背景）。失败抛 std::runtime_error。
RenderedImage render_page_png(fz_context* ctx, fz_page* page, float dpi);

}  // namespace p0
