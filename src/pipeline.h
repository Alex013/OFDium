#pragma once

#include <ofdium/ofdium.h>

#include <cstdint>
#include <string>

namespace ofdium::pipeline {

struct ConvertOptions {
    ofdium_mode mode = OFDIUM_MODE_AUTO;
    ofdium_font_policy font_policy = OFDIUM_FONT_POLICY_AUTO;
    uint32_t first_page = 0;
    uint32_t last_page = 0;
    uint32_t fallback_dpi = 300;
    ofdium_raster_format fallback_format = OFDIUM_RASTER_PNG;
    uint32_t jpeg_quality = 90;
    uint32_t max_ops_per_page = 2000000;
    uint64_t max_raster_pixels = 64000000;

    std::wstring pdf_path;
    std::wstring ofd_path;
    std::wstring report_path;
    bool has_report_path = false;

    std::string password;
    bool has_password = false;
};

struct CallbackSink {
    ofdium_progress_fn on_progress = nullptr;
    ofdium_log_fn on_log = nullptr;
    void* user_data = nullptr;
};

// 执行一次转换。已通过 ABI 基础参数校验；这里负责打开、规划、写 OFD、写报告与错误映射。
ofdium_error_code convert_file(const ConvertOptions& options, const CallbackSink& callbacks, std::string& error_message);

}  // namespace ofdium::pipeline
