// P0 技术验证原型：最小 OFD 打包写出（不追求完整规范覆盖，仅用于验证链路）。
#pragma once

#include <map>
#include <string>
#include <vector>

#include "capture.h"

namespace p0 {

struct PageOut {
    PageCapture cap;
    bool raster = false;
    RenderedImage raster_image;
    std::vector<std::string> reasons;  // 回退/告警原因
};

class OfdBuilder {
public:
    void add_page(PageOut&& page);
    std::vector<uint8_t> finish(const std::string& doc_id_hex);

    size_t page_count() const { return page_xmls_.size(); }

private:
    struct FontRes {
        int id = 0;
        std::string name;
        bool bold = false, italic = false, serif = false, mono = false;
    };
    struct ImageRes {
        int id = 0;
        std::string format;  // "png" / "jpg"
        std::string filename;
        std::vector<uint8_t> bytes;
    };

    int alloc_id() { return next_id_++; }
    int intern_font(const TextItem& text);
    int intern_image(const std::string& format, const std::vector<uint8_t>& bytes);

    int next_id_ = 1;
    int image_counter_ = 0;
    double doc_w_mm_ = 0.0;
    double doc_h_mm_ = 0.0;
    std::vector<FontRes> fonts_;
    std::map<std::string, int> font_index_;
    std::vector<ImageRes> images_;
    std::map<std::string, int> image_index_;
    std::vector<int> page_ids_;
    std::vector<std::string> page_xmls_;
};

}  // namespace p0
