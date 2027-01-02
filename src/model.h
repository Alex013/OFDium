// OFDium 内部 IR：与 MuPDF、OFD XML 均无关，几何坐标统一为页面毫米（左上原点，Y 向下）。
#pragma once

#include <ofdium/ofdium.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ofdium::model {

constexpr double kMmPerPt = 25.4 / 72.0;

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct PathCmd {
    char op = 0;  // 'M' 移动, 'L' 直线, 'B' 三次贝塞尔, 'C' 闭合
    int n = 0;
    double p[6] = {0, 0, 0, 0, 0, 0};  // 页面绝对毫米坐标
};

// 捕获时的活动裁剪路径（页面绝对毫米坐标）。
struct ClipPath {
    std::vector<PathCmd> cmds;
    bool even_odd = false;
    double bbox[4] = {0, 0, 0, 0};  // x0 y0 x1 y1
};

// 共享不可变裁剪节点：parent 指向外层裁剪节点，-1 表示最外层。
// PageIR::clip_sets 中父节点索引必须小于子节点索引；操作仅引用末端节点索引，
// 展开时沿 parent 链由外到内还原，压栈/弹栈不再复制整份裁剪栈。
struct ClipNode {
    int parent = -1;
    ClipPath path;
};

struct StrokeStyle {
    double line_width = 0.3;  // 页面毫米
    int cap = 0;              // 0 butt, 1 round, 2 square
    int join = 0;             // 0 miter, 1 round, 2 bevel
    double miter = 10.0;
    double dash_phase = 0.0;   // 页面毫米
    std::vector<double> dashes;  // 页面毫米
};

struct PathOp {
    std::vector<PathCmd> cmds;
    int clip_set = -1;  // PageIR::clip_sets 索引；-1 无裁剪
    bool fill = false;
    bool stroke = false;
    bool even_odd = false;
    Rgb color;
    double alpha = 1.0;
    StrokeStyle stroke_style;
    double bbox[4] = {0, 0, 0, 0};  // x0 y0 x1 y1（含描边外扩）
};

struct EmbeddedFont {
    std::vector<uint8_t> bytes;  // TrueType/OpenType 字体程序字节（P3 支持 TrueType 与 OpenType/CFF 整字体）
    std::string format = "ttf";  // "ttf" 或 "otf"
    std::string postscript_name;
    std::string family;
    bool bold = false;
    bool italic = false;
};

struct Glyph {
    int gid = -1;
    int ucs = -1;
    double ox = 0.0;  // 字形原点，页面毫米
    double oy = 0.0;
};

// 一个实际绘制的字形及其对应的字符序列。通常 1 个字符对应 1 个字形；
// 连字（如 f+i 映射到单个 fi 字形）时 char_count > 1，需写 CGTransform。
struct TextCluster {
    int gid = -1;         // 源字体字形 ID（子集化保持 GID 不变）
    int char_index = 0;   // 对应 Glyph 数组（字符序列）起始下标
    int char_count = 1;
};

struct TextOp {
    std::string font_name;
    std::shared_ptr<const EmbeddedFont> embedded;  // 非空表示可嵌入字体（源嵌入或 PREFER_TEXT 替换字体）
    bool substituted = false;  // true 表示使用内置开源替换字体
    bool bold = false;
    bool italic = false;
    bool serif = false;
    bool mono = false;
    bool type3 = false;
    double size = 0.0;  // 字号，页面毫米
    Rgb color;
    double alpha = 1.0;
    bool fill = true;
    bool stroke = false;
    int clip_set = -1;
    StrokeStyle stroke_style;
    bool vertical = false;
    bool rotated = false;
    bool mirrored = false;  // 反射/镜像文字：字形垂直方向与正常相反，用 CTM 表达
    bool force_cgtransform = false;  // 嵌入字体 cmap 与源 GID 不一致时强制用 CGTransform 指定 GID
    double dir_x = 1.0;  // 基线方向（页面坐标系单位向量）
    double dir_y = 0.0;
    double bbox[4] = {0, 0, 0, 0};
    std::vector<Glyph> glyphs;         // 每字符一项（TextCode 字符来源）
    std::vector<TextCluster> clusters; // 每绘制字形一项；空表示按 1:1 逐字符处理（兼容旧 IR）
};

struct ImageOp {
    std::string format;  // "png" 或 "jpg"
    std::string codec;   // "jpeg-passthrough" / "png-reencoded" / "png-bilevel"
    std::vector<uint8_t> bytes;
    int width = 0;
    int height = 0;
    double rect[4] = {0, 0, 0, 0};  // x0 y0 x1 y1，页面毫米（旋转图片为轴对齐外接框）
    double matrix[6] = {0, 0, 0, 0, 0, 0};  // 图片单位正方形到页面毫米的仿射变换 a b c d e f
    double alpha = 1.0;
    int clip_set = -1;
    bool rotated = false;
};

enum class OpKind : uint8_t { Path = 0, Text = 1, Image = 2, Shading = 3 };

struct ColorStop {
    double position = 0.0;
    Rgb color;
};

struct Gradient {
    bool radial = false;
    double start[2] = {0, 0};  // 页面毫米
    double end[2] = {0, 0};
    double start_radius = 0.0;
    double end_radius = 0.0;
    double eccentricity = 0.0;  // 径向渐变椭圆离心率（焦距/长半轴），[0,1)
    double angle = 0.0;         // 径向渐变椭圆长轴与页面 x 正向夹角（度）
    int extend = 0;  // OFD Extend 位图：1=起点方向，2=终点方向
    std::vector<ColorStop> stops;
};

struct ShadingOp {
    Gradient gradient;
    int clip_set = -1;
    double alpha = 1.0;
};

struct PageWarning {
    std::string code;
    std::string message;
};

// 页面链接注释（矩形为页面 mm，左上原点）。target_page 为 0 起始源页序号。
struct LinkAnnot {
    double rect[4] = {0, 0, 0, 0};
    bool has_uri = false;
    std::string uri;
    bool has_goto = false;
    int target_page = -1;
};

// P5 文档结构：元数据与书签（outline target 为 0 起始源页序号）。
struct DocumentMetadata {
    std::string title;
    std::string author;
    std::string subject;
    std::string keywords;
    std::string creator;
    std::string creation_date;
    std::string mod_date;
};

struct OutlineNode {
    std::string title;
    bool has_uri = false;
    std::string uri;
    bool has_goto = false;
    int target_page = -1;
    std::vector<OutlineNode> children;
};

struct DocumentExtras {
    DocumentMetadata metadata;
    std::vector<OutlineNode> outline;
};

struct FontUsage {
    std::string name;
    std::string strategy = "system_reference";  // embedded / system_reference / substituted / outlined
};

struct OpRef {
    OpKind kind = OpKind::Path;
    uint32_t index = 0;
};

struct Counts {
    uint32_t paths = 0;
    uint32_t fills = 0;
    uint32_t strokes = 0;
    uint32_t texts = 0;
    uint32_t glyphs = 0;
    uint32_t images = 0;
    uint32_t clips = 0;
    uint32_t stroke_clips = 0;
    uint32_t text_clips = 0;
    uint32_t image_clips = 0;
    uint32_t shadings = 0;
    uint32_t tiles = 0;
    uint32_t groups = 0;
    uint32_t nondefault_groups = 0;
    uint32_t masks = 0;
    uint32_t layers = 0;
    uint32_t image_masks = 0;
    uint32_t stroke_texts = 0;
    uint32_t ignore_texts = 0;
    uint32_t type3_texts = 0;
    uint32_t rotated_texts = 0;
    uint32_t rotated_images = 0;
    uint32_t unmapped_unicode = 0;
};

struct PageIR {
    // 源 PDF 页尺寸（pt，左上原点）与最终页面尺寸（mm）。
    double box_pt[4] = {0, 0, 0, 0};
    double width_mm = 0.0;
    double height_mm = 0.0;

    std::vector<PathOp> paths;
    std::vector<TextOp> texts;
    std::vector<ImageOp> images;
    std::vector<ShadingOp> shadings;
    std::vector<LinkAnnot> links;  // 页面链接注释
    std::vector<OpRef> z_order;  // 绘制顺序（从底到顶）
    std::vector<ClipNode> clip_sets;  // 共享裁剪节点（父索引共享，见 ClipNode）

    Counts counts;
    std::vector<std::string> fallback_reasons;  // 去重后的回退原因码
    std::vector<PageWarning> warnings;
    std::vector<FontUsage> font_usages;  // 按首次使用顺序去重；供报告与字体策略统计
    bool scan_page = false;
    uint32_t op_limit = 0;          // >0 时捕获阶段达到图元上限后停止追加（提前控内存/耗时）
    bool budget_exceeded = false;   // 捕获阶段已触发图元上限

    bool can_push_op();
    void add_fallback(std::string_view reason);
    void add_warning(std::string_view code, std::string message);
    void add_font_usage(std::string name, std::string strategy);
    void push_path(PathOp&& op);
    void push_text(TextOp&& op);
    void push_image(ImageOp&& op);
    void push_shading(ShadingOp&& op);

    uint32_t operation_count() const { return static_cast<uint32_t>(z_order.size()); }
};

struct RenderedImage {
    int width = 0;
    int height = 0;
    std::string format;  // "png" 或 "jpg"
    std::vector<uint8_t> bytes;
};

// 逻辑字体名规范化：去子集前缀、拆分 ,Bold/Italic 后缀、PostScript 名 → 常见族名。
void canonicalize_font(std::string& name, bool& bold, bool& italic);

// 供 OFD writer 与报告使用的图形单元操作引用与资源模型见上；报告模型如下。
}  // namespace ofdium::model

namespace ofdium::model {

struct ReportFont {
    std::string name;
    std::string strategy = "system_reference";
    bool subset = false;
};

struct ReportWarning {
    std::string code;
    bool has_page = false;
    uint32_t page = 0;
    std::string message;
};

struct ReportObjects {
    uint32_t text = 0;
    uint32_t paths = 0;
    uint32_t images = 0;
    uint32_t shadings = 0;
    uint32_t clips = 0;
};

struct ReportPage {
    uint32_t index = 0;
    uint32_t source_page = 0;
    std::string mode;
    bool scan_page = false;
    std::vector<std::string> fallback_reasons;
    uint32_t raster_dpi = 0;
    ReportObjects objects;
    std::vector<ReportFont> fonts;
    std::vector<ReportWarning> warnings;
};

struct ReportOptions {
    std::string mode = "auto";
    std::string font_policy = "auto";
    uint32_t fallback_dpi = 300;
    std::string fallback_format = "png";
    uint32_t jpeg_quality = 90;
    uint64_t max_raster_pixels = 64000000;
    uint32_t max_ops_per_page = 2000000;
};

struct Report {
    std::string schema = "ofdium.report/1";
    std::string tool_name = "OFDium";
    std::string tool_version;  // 生产由 pipeline 填 OFDIUM_VERSION_STRING，不在此设默认版本
    std::string mupdf_version = "1.28.7";
    ofdium::ofdium_error_code error_code = OFDIUM_OK;
    std::string error_message;
    uint32_t page_count = 0;
    uint32_t selected_pages = 0;
    uint32_t first_page = 0;
    uint32_t last_page = 0;
    bool encrypted = false;
    uint32_t pages_written = 0;
    uint64_t byte_size = 0;
    ReportOptions options;
    std::vector<ReportPage> pages;
    std::vector<ReportWarning> warnings;
};

}  // namespace ofdium::model

namespace ofdium::report {

std::string to_json(const model::Report& report);

}  // namespace ofdium::report

namespace ofdium::model::reason {

inline constexpr const char* kType3Font = "TYPE3_FONT";
inline constexpr const char* kVerticalText = "VERTICAL_TEXT";
inline constexpr const char* kRotatedText = "ROTATED_TEXT";
inline constexpr const char* kMirroredText = "MIRRORED_TEXT";
inline constexpr const char* kRotatedImage = "ROTATED_IMAGE";
inline constexpr const char* kStrokeClip = "STROKE_CLIP";
inline constexpr const char* kTextClip = "TEXT_CLIP";
inline constexpr const char* kImageClip = "IMAGE_CLIP";
inline constexpr const char* kSoftMask = "SOFT_MASK";
inline constexpr const char* kPattern = "PATTERN";
inline constexpr const char* kGroupTransparency = "GROUP_TRANSPARENCY";
inline constexpr const char* kBlendMode = "BLEND_MODE";
inline constexpr const char* kShading = "SHADING";
inline constexpr const char* kMeshShading = "MESH_SHADING";
inline constexpr const char* kColorConverted = "COLOR_CONVERTED";
inline constexpr const char* kImageReencoded = "IMAGE_REENCODED";
inline constexpr const char* kComplexClip = "COMPLEX_CLIP";
inline constexpr const char* kUnmappedUnicode = "UNICODE_UNMAPPED";
inline constexpr const char* kImageDecodeFallback = "IMAGE_DECODE_FALLBACK";
inline constexpr const char* kPageBudgetExceeded = "PAGE_BUDGET_EXCEEDED";
inline constexpr const char* kRasterDpiClamped = "RASTER_DPI_CLAMPED";
inline constexpr const char* kRasterRenderFailed = "RASTER_RENDER_FAILED";
inline constexpr const char* kVectorWriteFailed = "VECTOR_WRITE_FAILED";
inline constexpr const char* kUnsupportedEvent = "UNSUPPORTED_EVENT";
inline constexpr const char* kFontSystemReference = "FONT_SYSTEM_REFERENCE";
inline constexpr const char* kFontProgramUnusable = "FONT_PROGRAM_UNUSABLE";
inline constexpr const char* kFontSubsetFailed = "FONT_SUBSET_FAILED";
inline constexpr const char* kFontSubstituted = "FONT_SUBSTITUTED";
inline constexpr const char* kFontOutlined = "FONT_OUTLINED";
inline constexpr const char* kPdfRepaired = "PDF_REPAIRED";
inline constexpr const char* kMupdfWarning = "MUPDF_WARNING";

}  // namespace ofdium::model::reason
