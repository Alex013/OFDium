// 1-bit 灰度 PNG 编码辅助（纯 C++/zlib，不依赖 MuPDF，可被捕获层与单元测试复用）。
//
// 设计意图（D-56）：
// - 1-bit 黑白/Indexed 扫描图若按通用路径转成 8-bit RGB PNG，像素工作量放大约 24 倍，
//   且输出体积明显膨胀；本模块直接把按 MSB 优先打包的 1-bit 行数据编码为
//   PNG color type 0（灰度）、bit depth 1，跳过 RGB 转换。
// - 输出固定使用 PNG filter type 0（None），不引入额外近似或有损变换；位序与 PDF/PNG
//   约定一致（MSB 优先）。行末不足 8 位的填充位统一清零，保证输出确定性。
// - 仅处理编码；调用方负责严格的前置准入与失败回退。非法参数或 zlib 非 OOM 错误返回
//   false；zlib 内存不足抛 std::bad_alloc，由上层统一映射 OUT_OF_MEMORY。
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <vector>

#include <zlib.h>

namespace ofdium::engine::detail {

inline uint32_t png_crc32(const uint8_t* data, size_t len) noexcept
{
    uLong crc = ::crc32(0L, Z_NULL, 0);
    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = (len - offset) > 0x40000000u ? 0x40000000u : (len - offset);
        crc = ::crc32(crc, data + offset, static_cast<uInt>(chunk));
        offset += chunk;
    }
    return static_cast<uint32_t>(crc);
}

inline void png_append_be32(std::vector<uint8_t>& out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
}

inline void png_append_chunk(std::vector<uint8_t>& out, const char* type, const uint8_t* data, size_t len)
{
    png_append_be32(out, static_cast<uint32_t>(len));
    const size_t crc_start = out.size();
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(type[i]));
    if (len > 0 && data != nullptr) out.insert(out.end(), data, data + len);
    const uint32_t crc = png_crc32(out.data() + crc_start, 4 + len);
    png_append_be32(out, crc);
}

// 校验原始 PDF Flate 流是否可直接作为 PNG IDAT 复用（D-58）：
// - 必须是标准 zlib 流（含 zlib 头与 Adler32），解压后长度恰为
//   height * (ceil(width/8) + 1)，每行首字节为合法 PNG filter type（0..4）；
// - 不允许尾随字节。校验只解压不保存，失败时调用方回退重编码路径。
// 返回 false 表示不满足；zlib 内存不足抛 std::bad_alloc。
inline bool validate_flate_as_png_idat(const uint8_t* data, size_t len, int width, int height)
{
    if (data == nullptr || len == 0 || width <= 0 || height <= 0) return false;
    if (len > static_cast<size_t>(std::numeric_limits<uInt>::max())) return false;
    const size_t row_len = (static_cast<size_t>(width) + 7u) / 8u + 1u;
    if (static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / row_len) return false;
    const size_t expected = row_len * static_cast<size_t>(height);

    z_stream zs{};
    const int init_rc = ::inflateInit(&zs);
    if (init_rc == Z_MEM_ERROR) throw std::bad_alloc{};
    if (init_rc != Z_OK) return false;
    struct InflateGuard {
        z_stream* stream;
        ~InflateGuard() { ::inflateEnd(stream); }
    } guard{&zs};
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(len);
    uint8_t buf[64 * 1024];
    size_t produced = 0;
    size_t row_pos = 0;
    for (;;) {
        zs.next_out = buf;
        zs.avail_out = static_cast<uInt>(sizeof(buf));
        const int rc = ::inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_MEM_ERROR) throw std::bad_alloc{};
        if (rc != Z_OK && rc != Z_STREAM_END) return false;
        const size_t got = sizeof(buf) - zs.avail_out;
        for (size_t i = 0; i < got; ++i) {
            if (row_pos == 0 && buf[i] > 4) return false;
            if (++row_pos == row_len) row_pos = 0;
            if (++produced > expected) return false;
        }
        if (rc == Z_STREAM_END) break;
        if (got == 0 && zs.avail_in == 0) return false;
    }
    return produced == expected && row_pos == 0 && zs.avail_in == 0;
}

inline bool build_png_from_idat(int width, int height, int bit_depth, int color_type, const uint8_t* palette,
                                size_t palette_len, const uint8_t* idat, size_t idat_len, std::vector<uint8_t>& out)
{
    out.clear();
    if (width <= 0 || height <= 0 || idat == nullptr || idat_len == 0) return false;
    if (idat_len > static_cast<size_t>(0xFFFFFFFFu)) return false;
    const bool valid_depth_color = (bit_depth == 1 && (color_type == 0 || color_type == 3)) ||
                                   (bit_depth == 8 && (color_type == 0 || color_type == 2 || color_type == 6));
    if (!valid_depth_color) return false;
    if (color_type == 3) {
        if (palette == nullptr || palette_len != 6) return false;
    }
    else if (palette != nullptr || palette_len != 0) {
        return false;
    }
    std::vector<uint8_t> png;
    png.reserve(8u + 25u + (palette_len > 0 ? 12u + palette_len : 0u) + 12u + idat_len + 12u);
    static const uint8_t kSignature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSignature, kSignature + sizeof(kSignature));
    uint8_t ihdr[13] = {};
    const uint32_t uw = static_cast<uint32_t>(width);
    const uint32_t uh = static_cast<uint32_t>(height);
    ihdr[0] = static_cast<uint8_t>((uw >> 24) & 0xFFu);
    ihdr[1] = static_cast<uint8_t>((uw >> 16) & 0xFFu);
    ihdr[2] = static_cast<uint8_t>((uw >> 8) & 0xFFu);
    ihdr[3] = static_cast<uint8_t>(uw & 0xFFu);
    ihdr[4] = static_cast<uint8_t>((uh >> 24) & 0xFFu);
    ihdr[5] = static_cast<uint8_t>((uh >> 16) & 0xFFu);
    ihdr[6] = static_cast<uint8_t>((uh >> 8) & 0xFFu);
    ihdr[7] = static_cast<uint8_t>(uh & 0xFFu);
    ihdr[8] = static_cast<uint8_t>(bit_depth);
    ihdr[9] = static_cast<uint8_t>(color_type);
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    png_append_chunk(png, "IHDR", ihdr, sizeof(ihdr));
    if (color_type == 3) png_append_chunk(png, "PLTE", palette, palette_len);
    png_append_chunk(png, "IDAT", idat, idat_len);
    png_append_chunk(png, "IEND", nullptr, 0);
    out.swap(png);
    return true;
}

// 用已校验的 zlib 流作为 IDAT 组装 1-bit PNG（color_type 0 灰度或 3 索引调色板）。
inline bool encode_png_from_idat(int width, int height, int color_type, const uint8_t* palette, size_t palette_len,
                                 const uint8_t* idat, size_t idat_len, std::vector<uint8_t>& out)
{
    if (color_type != 0 && color_type != 3) {
        out.clear();
        return false;
    }
    return build_png_from_idat(width, height, 1, color_type, palette, palette_len, idat, idat_len, out);
}

// 把已按 PNG 扫描线格式（每行前置 filter 字节）组织的 8-bit RGBA 数据压缩为 PNG。
// 用于 soft mask 烘焙路径替代 MuPDF PNG writer（D-58）；像素数据与 filter 选择由调用方确定。
inline bool encode_png_rgba8_raw(int width, int height, const uint8_t* raw_scanlines, size_t raw_len,
                                 std::vector<uint8_t>& out)
{
    out.clear();
    if (width <= 0 || height <= 0 || raw_scanlines == nullptr) return false;
    const size_t row_len = 1u + static_cast<size_t>(width) * 4u;
    if (static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / row_len) return false;
    const size_t expected = row_len * static_cast<size_t>(height);
    if (raw_len != expected || expected > static_cast<size_t>(0x7FFFFFFFu)) return false;
    uLongf compressed_len = ::compressBound(static_cast<uLong>(expected));
    std::vector<uint8_t> compressed(static_cast<size_t>(compressed_len));
    const int rc = ::compress2(compressed.data(), &compressed_len, raw_scanlines, static_cast<uLong>(expected),
                               Z_DEFAULT_COMPRESSION);
    if (rc == Z_MEM_ERROR) throw std::bad_alloc{};
    if (rc != Z_OK) return false;
    compressed.resize(static_cast<size_t>(compressed_len));
    return build_png_from_idat(width, height, 8, 6, nullptr, 0, compressed.data(), compressed.size(), out);
}

// 将打包好的 1-bit 灰度行数据编码为完整 PNG 字节。
// packed_rows 每行 row_stride 字节、MSB 优先；invert_bits 为 true 时对每个像素位取反
// （用于调色板 index 0=白、1=黑 的 Indexed 图像映射到 PNG 的 0=黑、1=白）。
// 返回 false 表示参数非法或 zlib 返回非内存错误；失败时 out 为空。
inline bool encode_gray1_png(int width, int height, const uint8_t* packed_rows, size_t row_stride, bool invert_bits,
                             std::vector<uint8_t>& out)
{
    out.clear();
    if (width <= 0 || height <= 0 || packed_rows == nullptr) return false;
    const size_t expected_stride = (static_cast<size_t>(width) + 7u) / 8u;
    if (row_stride != expected_stride) return false;
    const size_t raw_stride = row_stride + 1u;  // 每行前置一个 filter type 字节
    if (static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / raw_stride) return false;
    const size_t raw_size = raw_stride * static_cast<size_t>(height);
    // compress2/deflate 在 Windows 上使用 32 位 uLong；超过上限时回退通用路径。
    if (raw_size > static_cast<size_t>(0x7FFFFFFFu)) return false;

    std::vector<uint8_t> raw(raw_size);
    const unsigned mask_valid = (width & 7) == 0 ? 0xFFu : (0xFFu << (8 - (width & 7))) & 0xFFu;
    for (int y = 0; y < height; ++y) {
        uint8_t* dst = raw.data() + static_cast<size_t>(y) * raw_stride;
        dst[0] = 0;  // PNG filter type 0（None）
        const uint8_t* src = packed_rows + static_cast<size_t>(y) * row_stride;
        for (size_t i = 0; i < row_stride; ++i) {
            uint8_t v = src[i];
            if (invert_bits) v = static_cast<uint8_t>(~v);
            dst[1 + i] = v;
        }
        // 行末非像素填充位清零，保持不同来源输入的输出确定性。
        dst[row_stride] &= static_cast<uint8_t>(mask_valid);
    }

    uLongf compressed_len = ::compressBound(static_cast<uLong>(raw_size));
    std::vector<uint8_t> compressed(static_cast<size_t>(compressed_len));
    const int rc = ::compress2(compressed.data(), &compressed_len, raw.data(), static_cast<uLong>(raw_size),
                               Z_DEFAULT_COMPRESSION);
    if (rc == Z_MEM_ERROR) throw std::bad_alloc{};
    if (rc != Z_OK) return false;
    compressed.resize(static_cast<size_t>(compressed_len));
    if (compressed.size() > static_cast<size_t>(0xFFFFFFFFu)) return false;

    std::vector<uint8_t> png;
    png.reserve(8u + 25u + 12u + compressed.size() + 12u);
    static const uint8_t kSignature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSignature, kSignature + sizeof(kSignature));

    uint8_t ihdr[13] = {};
    const uint32_t uw = static_cast<uint32_t>(width);
    const uint32_t uh = static_cast<uint32_t>(height);
    ihdr[0] = static_cast<uint8_t>((uw >> 24) & 0xFFu);
    ihdr[1] = static_cast<uint8_t>((uw >> 16) & 0xFFu);
    ihdr[2] = static_cast<uint8_t>((uw >> 8) & 0xFFu);
    ihdr[3] = static_cast<uint8_t>(uw & 0xFFu);
    ihdr[4] = static_cast<uint8_t>((uh >> 24) & 0xFFu);
    ihdr[5] = static_cast<uint8_t>((uh >> 16) & 0xFFu);
    ihdr[6] = static_cast<uint8_t>((uh >> 8) & 0xFFu);
    ihdr[7] = static_cast<uint8_t>(uh & 0xFFu);
    ihdr[8] = 1;   // bit depth
    ihdr[9] = 0;   // color type: grayscale
    ihdr[10] = 0;  // compression method: deflate
    ihdr[11] = 0;  // filter method: adaptive
    ihdr[12] = 0;  // interlace: none

    png_append_chunk(png, "IHDR", ihdr, sizeof(ihdr));
    png_append_chunk(png, "IDAT", compressed.data(), compressed.size());
    png_append_chunk(png, "IEND", nullptr, 0);
    out.swap(png);
    return true;
}

}  // namespace ofdium::engine::detail
