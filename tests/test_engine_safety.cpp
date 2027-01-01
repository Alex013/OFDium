// P0 引擎安全回归测试（独立 main）：
//  1. FzOwner 资源守卫语义（禁止复制、reset/release、引用计数释放）；
//  2. 真实 MuPDF fz_throw -> fz_catch longjmp（持有 fz_pixmap/fz_buffer/fz_device），
//     守卫资源在跳转后仍有效并可安全释放、同一 fz_context 随后仍可正常操作；
//  3. 引擎 render_page 中 MuPDF 真实抛错（超大页面）后同一 Document/context 可继续渲染；
//  4. 日志回调不抛异常、容量/单条长度截断可诊断（MupdfMessageLog 直接回归）；
//  5. CFF INDEX 所有偏移与使用区间校验，非法输入拒绝子集化（调用方回退保留整字体）；
//  6. 正常渲染/书签/元数据输出保持；
//  7. 故障注入测试点 engine.render / engine.outline（仅当测试构建定义
//     OFDIUM_ENABLE_FAULT_INJECTION 时启用；正常 ofdium_core 构建中故障点为空操作，
//     端到端故障注入由独立目标 ofdium_test_faults 覆盖）。
#include <ofdium/ofdium.h>

#include "engine.h"
#include "fz_owner.h"
#include "model.h"
#include "p0_fault.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace ofdium;
using namespace ofdium::engine;

namespace {

int g_checks = 0;
int g_failures = 0;

void check_impl(bool ok, const char* expr, int line)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)

fs::path& work_dir()
{
    static fs::path dir = fs::current_path() / "engine_safety_work";
    return dir;
}

fs::path data_file(const char* name)
{
    return fs::path(OFDIUM_TEST_DATA_DIR) / name;
}

bool write_bytes(const fs::path& path, const std::vector<uint8_t>& data)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

void put_be16(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void put_be32(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void put_be32_at(std::vector<uint8_t>& data, size_t pos, uint32_t v)
{
    if (pos > data.size() || data.size() - pos < 4) return;
    data[pos] = static_cast<uint8_t>((v >> 24) & 0xFF);
    data[pos + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    data[pos + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    data[pos + 3] = static_cast<uint8_t>(v & 0xFF);
}

uint16_t rd_be16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t rd_be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

std::vector<uint8_t> with_byte(std::vector<uint8_t> data, size_t pos, uint8_t value)
{
    if (pos < data.size()) data[pos] = value;
    return data;
}

void append_bytes(std::vector<uint8_t>& out, const std::string& s)
{
    out.insert(out.end(), s.begin(), s.end());
}

// 生成最小 PDF：objects 按下标 1..N 顺序写出，根对象为 1 0 R。
std::vector<uint8_t> build_pdf(const std::vector<std::vector<uint8_t>>& objects, bool bad_xref = false)
{
    std::vector<uint8_t> out;
    const unsigned char header[] = {'%', 'P', 'D', 'F', '-', '1', '.', '4', '\n', '%', 0xE2, 0xE3, 0xCF, 0xD3, '\n'};
    out.insert(out.end(), header, header + sizeof(header));
    std::vector<size_t> offsets;
    offsets.push_back(0);
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(out.size());
        append_bytes(out, std::to_string(i + 1) + " 0 obj\n");
        out.insert(out.end(), objects[i].begin(), objects[i].end());
        append_bytes(out, "\nendobj\n");
    }
    const size_t xref_pos = out.size();
    append_bytes(out, "xref\n0 " + std::to_string(objects.size() + 1) + "\n");
    append_bytes(out, "0000000000 65535 f \n");
    char line[64] = {};
    for (size_t i = 1; i <= objects.size(); ++i) {
        if (bad_xref) {
            append_bytes(out, "0000999999 00000 n \n");
        }
        else {
            std::snprintf(line, sizeof(line), "%010llu 00000 n \n", static_cast<unsigned long long>(offsets[i]));
            append_bytes(out, line);
        }
    }
    append_bytes(out, "trailer\n<< /Size " + std::to_string(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
                          std::to_string(xref_pos) + "\n%%EOF\n");
    return out;
}

std::vector<uint8_t> stream_obj(const std::string& data, const std::string& extra = {})
{
    std::vector<uint8_t> out;
    append_bytes(out, "<< /Length " + std::to_string(data.size()) + " " + extra + " >>\nstream\n");
    out.insert(out.end(), data.begin(), data.end());
    append_bytes(out, "\nendstream");
    return out;
}

// ---------- CFF / SFNT 测试构造 ----------

std::vector<uint8_t> make_cff_index(const std::vector<std::vector<uint8_t>>& items)
{
    std::vector<uint8_t> out;
    put_be16(out, static_cast<uint32_t>(items.size()));
    if (items.empty()) return out;
    size_t data_size = 0;
    for (const auto& item : items) data_size += item.size();
    uint8_t off_size = 1;
    while (off_size < 4 && (data_size + 1) >= (static_cast<size_t>(1) << (8 * off_size))) ++off_size;
    out.push_back(off_size);
    auto put_off = [&](size_t v) {
        for (int k = static_cast<int>(off_size) - 1; k >= 0; --k) {
            out.push_back(static_cast<uint8_t>((v >> (8 * k)) & 0xFF));
        }
    };
    size_t running = 1;
    put_off(running);
    for (const auto& item : items) {
        running += item.size();
        put_off(running);
    }
    for (const auto& item : items) out.insert(out.end(), item.begin(), item.end());
    return out;
}

void push_fixed_int(std::vector<uint8_t>& out, int32_t v)
{
    out.push_back(29);
    put_be32(out, static_cast<uint32_t>(v));
}

struct TopConfig {
    bool cid = false;
    int32_t charset = 0;
    int32_t encoding = 0;
    bool has_private = false;
    int32_t priv_size = 0;
    int32_t priv_off = 0;
    int32_t charstrings = 0;
    int32_t fdarray = 0;
    int32_t fdselect = 0;
};

std::vector<uint8_t> build_top_dict(const TopConfig& cfg, std::map<int, size_t>* positions)
{
    std::vector<uint8_t> d;
    auto put_single = [&](int op, int32_t val) {
        d.push_back(29);
        if (positions != nullptr) (*positions)[op] = d.size();
        put_be32(d, static_cast<uint32_t>(val));
        if (op >= 1200) {
            d.push_back(12);
            d.push_back(static_cast<uint8_t>(op - 1200));
        }
        else {
            d.push_back(static_cast<uint8_t>(op));
        }
    };
    if (cfg.cid) {
        // ROS（12 30）：3 个 SID 操作数，单字节 int 0 编码 139。
        d.push_back(139);
        d.push_back(139);
        d.push_back(139);
        d.push_back(12);
        d.push_back(30);
        put_single(15, cfg.charset);
        put_single(1236, cfg.fdarray);
        put_single(1237, cfg.fdselect);
        put_single(17, cfg.charstrings);
    }
    else {
        put_single(15, cfg.charset);
        put_single(16, cfg.encoding);
        put_single(17, cfg.charstrings);
        if (cfg.has_private) {
            d.push_back(29);
            if (positions != nullptr) (*positions)[1801] = d.size();
            put_be32(d, static_cast<uint32_t>(cfg.priv_size));
            d.push_back(29);
            if (positions != nullptr) (*positions)[1802] = d.size();
            put_be32(d, static_cast<uint32_t>(cfg.priv_off));
            d.push_back(18);
        }
    }
    return d;
}

struct BuiltCff {
    std::vector<uint8_t> bytes;
    std::map<int, size_t> top_pos;  // op -> 固定 int32 载荷起始位置
    size_t charstrings_pos = 0;
    size_t fdarray_pos = 0;
    size_t fdselect_pos = 0;
    size_t private_pos = 0;
};

struct CffBuildOptions {
    bool cid = false;
    bool custom_charset = false;
    bool custom_encoding = false;
    bool with_private = true;
    std::vector<uint8_t> charstrings;  // 空则使用默认 2 字形 INDEX
};

BuiltCff build_cff(const CffBuildOptions& opt)
{
    BuiltCff result;
    const std::vector<uint8_t> name_index = make_cff_index({{'A'}});
    std::vector<uint8_t> charstrings = opt.charstrings;
    if (charstrings.empty()) {
        std::vector<uint8_t> g0 = {0x0E};
        std::vector<uint8_t> g1 = {139, 139, 139, 139, 139, 139, 139, 139, 139, 0x0E};
        charstrings = make_cff_index({g0, g1});
    }
    // Private DICT：操作数 6 + op 19（Subrs 相对偏移 6），随后是空 Local Subrs INDEX。
    const std::vector<uint8_t> private_block = {29, 0, 0, 0, 6, 19, 0, 0};
    const bool has_private = opt.cid || opt.with_private;

    TopConfig placeholder;
    placeholder.cid = opt.cid;
    placeholder.has_private = has_private && !opt.cid;
    const size_t dict_len = build_top_dict(placeholder, nullptr).size();
    const size_t name_index_size = name_index.size();
    const size_t top_index_size = 2 + 1 + 2 + dict_len;  // count=1, offSize=1, 2 offsets, dict

    size_t pos = 4 + name_index_size + top_index_size + 2 + 2;  // header + name + top + string0 + global0
    const size_t charset_pos = opt.custom_charset ? pos : 0;
    if (opt.custom_charset) pos += 3;  // fmt0 + 1 个 SID（2 字节）
    const size_t encoding_pos = opt.custom_encoding ? pos : 0;
    if (opt.custom_encoding) pos += 3;  // fmt0 + nCodes0 + nSups0
    const size_t fdselect_pos = opt.cid ? pos : 0;
    if (opt.cid) pos += 3;  // fmt0 + 2 个 GID
    const size_t charstrings_pos = pos;
    pos += charstrings.size();
    const size_t fdarray_pos = opt.cid ? pos : 0;
    if (opt.cid) pos += 16;  // count1+offSize1+offsets2 + FD dict(5+5+1=11)
    const size_t private_pos = has_private ? pos : 0;
    if (has_private) pos += private_block.size();

    TopConfig cfg;
    cfg.cid = opt.cid;
    cfg.charset = opt.custom_charset ? static_cast<int32_t>(charset_pos) : 0;
    cfg.encoding = opt.custom_encoding ? static_cast<int32_t>(encoding_pos) : 0;
    cfg.has_private = has_private && !opt.cid;
    cfg.priv_size = 6;
    cfg.priv_off = static_cast<int32_t>(private_pos);
    cfg.charstrings = static_cast<int32_t>(charstrings_pos);
    cfg.fdarray = static_cast<int32_t>(fdarray_pos);
    cfg.fdselect = static_cast<int32_t>(fdselect_pos);
    std::map<int, size_t> positions;
    const std::vector<uint8_t> top_dict = build_top_dict(cfg, &positions);
    const std::vector<uint8_t> top_index = make_cff_index({top_dict});

    std::vector<uint8_t> fdarray_index;
    if (opt.cid) {
        std::vector<uint8_t> fd_dict;
        push_fixed_int(fd_dict, 6);
        push_fixed_int(fd_dict, static_cast<int32_t>(private_pos));
        fd_dict.push_back(18);
        fdarray_index = make_cff_index({fd_dict});
    }

    std::vector<uint8_t> out;
    out.push_back(1);  // major
    out.push_back(0);  // minor
    out.push_back(4);  // hdrSize
    out.push_back(1);  // offSize（保留）
    out.insert(out.end(), name_index.begin(), name_index.end());
    out.insert(out.end(), top_index.begin(), top_index.end());
    out.push_back(0);
    out.push_back(0);  // String INDEX count=0
    out.push_back(0);
    out.push_back(0);  // Global Subr INDEX count=0
    if (opt.custom_charset) {
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
    }
    if (opt.custom_encoding) {
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
    }
    if (opt.cid) {
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
    }
    out.insert(out.end(), charstrings.begin(), charstrings.end());
    if (opt.cid) out.insert(out.end(), fdarray_index.begin(), fdarray_index.end());
    if (has_private) out.insert(out.end(), private_block.begin(), private_block.end());

    result.bytes = std::move(out);
    result.top_pos = std::move(positions);
    result.charstrings_pos = charstrings_pos;
    result.fdarray_pos = fdarray_pos;
    result.fdselect_pos = fdselect_pos;
    result.private_pos = private_pos;
    return result;
}

std::vector<uint8_t> wrap_cff_in_sfnt(const std::vector<uint8_t>& cff)
{
    std::vector<uint8_t> out;
    put_be32(out, 0x4F54544FU);  // 'OTTO'
    put_be16(out, 1);            // numTables
    put_be16(out, 16);           // searchRange
    put_be16(out, 0);            // entrySelector
    put_be16(out, 0);            // rangeShift
    put_be32(out, 0x43464620U);  // 'CFF '
    put_be32(out, 0);            // checksum（解析不校验）
    put_be32(out, 28);           // offset = 12 + 16
    put_be32(out, static_cast<uint32_t>(cff.size()));
    out.insert(out.end(), cff.begin(), cff.end());
    while ((out.size() & 3u) != 0) out.push_back(0);
    return out;
}

model::EmbeddedFont font_from_cff(const std::vector<uint8_t>& cff)
{
    model::EmbeddedFont font;
    font.bytes = wrap_cff_in_sfnt(cff);
    font.format = "otf";
    return font;
}

bool subset_rejected(const std::vector<uint8_t>& cff)
{
    const model::EmbeddedFont font = font_from_cff(cff);
    std::vector<uint8_t> out;
    std::string error;
    const bool ok = subset_font_program(font, {0}, out, error);
    return !ok && out.empty() && !error.empty();
}

bool subset_accepted_smaller(const std::vector<uint8_t>& cff)
{
    const model::EmbeddedFont font = font_from_cff(cff);
    std::vector<uint8_t> out;
    std::string error;
    const bool ok = subset_font_program(font, {0}, out, error);
    return ok && error.empty() && !out.empty() && out.size() < font.bytes.size() && out.size() >= 4 &&
           out[0] == 'O' && out[1] == 'T' && out[2] == 'T' && out[3] == 'O';
}

// 从 SFNT 中定位 CFF 表偏移与长度；失败返回 false。
bool find_cff_table(const std::vector<uint8_t>& sfnt, size_t& off, size_t& len)
{
    if (sfnt.size() < 12) return false;
    const uint16_t num_tables = rd_be16(sfnt.data() + 4);
    if (num_tables == 0 || 12 + static_cast<size_t>(num_tables) * 16 > sfnt.size()) return false;
    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* rec = sfnt.data() + 12 + static_cast<size_t>(i) * 16;
        if (rd_be32(rec) == 0x43464620U) {
            const uint32_t o = rd_be32(rec + 8);
            const uint32_t l = rd_be32(rec + 12);
            if (o > sfnt.size() || l > sfnt.size() - o) return false;
            off = o;
            len = l;
            return true;
        }
    }
    return false;
}

// ---------- 真实 MuPDF 异常路径辅助 ----------

// 在 fz_try 之外用 FzOwner 持有 pixmap/buffer/device，再触发真实 fz_throw；
// 跳转后校验守卫资源仍有效且可用，函数返回时守卫析构释放。
bool real_mupdf_throw_with_resources(fz_context* ctx, std::string& caught)
{
    fz_pixmap* raw_pix = nullptr;
    fz_buffer* raw_buf = nullptr;
    fz_device* raw_dev = nullptr;
    fz_var(raw_pix);
    fz_var(raw_buf);
    fz_var(raw_dev);
    fz_try(ctx) {
        raw_pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), fz_make_irect(0, 0, 16, 16), nullptr, 0);
        raw_buf = fz_new_buffer(ctx, 64);
        raw_dev = fz_new_draw_device(ctx, fz_identity, raw_pix);
    }
    fz_catch(ctx) {
        fz_drop_device(ctx, raw_dev);
        fz_drop_buffer(ctx, raw_buf);
        fz_drop_pixmap(ctx, raw_pix);
        raw_dev = nullptr;
        raw_buf = nullptr;
        raw_pix = nullptr;
    }
    if (raw_dev == nullptr || raw_buf == nullptr || raw_pix == nullptr) {
        caught = "resource setup failed";
        return false;
    }
    // 以下守卫在 setjmp 之外构造，随后才请求 fz_throw；不修改守卫本身。
    detail::FzOwner<fz_device, fz_drop_device> dev{ctx, raw_dev};
    detail::FzOwner<fz_buffer, fz_drop_buffer> buf{ctx, raw_buf};
    detail::FzOwner<fz_pixmap, fz_drop_pixmap> pix{ctx, raw_pix};
    CHECK(dev.get() != nullptr && buf.get() != nullptr && pix.get() != nullptr);

    char msg[512] = {};
    bool jumped = false;
    fz_try(ctx) {
        fz_throw(ctx, FZ_ERROR_GENERIC, "p0-real-throw: simulated mupdf failure");
    }
    fz_catch(ctx) {
        jumped = true;
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
    }
    caught = msg;
    if (!jumped) return false;
    if (std::strstr(msg, "p0-real-throw") == nullptr) return false;
    // longjmp 后守卫仍持有原资源，且可继续对资源操作。
    if (pix.get() == nullptr || buf.get() == nullptr || dev.get() == nullptr) return false;
    if (pix.get()->w != 16 || pix.get()->h != 16) return false;
    fz_clear_pixmap_with_value(ctx, pix.get(), 255);
    // 正常关闭 device（在独立窄作用域内），避免析构守卫释放未关闭 device 时触发 MuPDF 警告。
    fz_try(ctx) {
        fz_close_device(ctx, dev.get());
    }
    fz_catch(ctx) {
        // 关闭失败不覆盖前面断言：fz_close_device 内部总会在 always 中禁用设备。
    }
    return true;
}

bool context_renders_after_throw(fz_context* ctx)
{
    fz_pixmap* pix = nullptr;
    fz_buffer* png = nullptr;
    unsigned char* data = nullptr;
    size_t len = 0;
    bool ok = false;
    fz_var(pix);
    fz_var(png);
    fz_var(data);
    fz_var(len);
    fz_var(ok);
    fz_try(ctx) {
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), fz_make_irect(0, 0, 8, 8), nullptr, 0);
        fz_clear_pixmap_with_value(ctx, pix, 255);
        png = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        len = fz_buffer_storage(ctx, png, &data);
        ok = (png != nullptr && data != nullptr && len > 0);
    }
    fz_catch(ctx) {
        ok = false;
    }
    const bool result = ok;
    if (png != nullptr) fz_drop_buffer(ctx, png);
    if (pix != nullptr) fz_drop_pixmap(ctx, pix);
    return result;
}

// ---------- 大纲截断夹具 ----------

// 生成单页 PDF，带线性嵌套大纲链：levels 层，每层一个子节点；
// 每层均带 /Dest 指向第 1 页，确保深度截断后祖先节点仍被保留。
std::vector<uint8_t> build_outline_chain_pdf(int levels)
{
    std::vector<std::vector<uint8_t>> objects;
    auto bytes_of = [](const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    objects.push_back(bytes_of("<< /Type /Catalog /Pages 2 0 R /Outlines 5 0 R >>"));
    objects.push_back(bytes_of("<< /Type /Pages /Kids [3 0 R] /Count 1 >>"));
    objects.push_back(bytes_of("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R >>"));
    objects.push_back(stream_obj("0 0 100 100 re f"));
    const int first_obj = 6;
    objects.push_back(bytes_of("<< /Type /Outlines /First " + std::to_string(first_obj) + " 0 R /Last " +
                               std::to_string(first_obj) + " 0 R /Count " + std::to_string(levels) + " >>"));
    for (int i = 0; i < levels; ++i) {
        const int obj = first_obj + i;
        const int parent = (i == 0) ? 5 : obj - 1;
        std::string d = "<< /Title (Level " + std::to_string(i) + ") /Parent " + std::to_string(parent) + " 0 R";
        if (i + 1 < levels) {
            d += " /First " + std::to_string(obj + 1) + " 0 R /Last " + std::to_string(obj + 1) + " 0 R /Count " +
                 std::to_string(levels - 1 - i);
        }
        // 每层均带目标页，便于在深度截断后仍保留已纳入上限的祖先节点与层数断言。
        d += " /Dest [3 0 R /Fit] >>";
        objects.push_back(bytes_of(d));
    }
    return build_pdf(objects);
}

// 生成单页 PDF，带 count 个同级大纲节点（每个节点 /Dest 指向第 1 页）。
std::vector<uint8_t> build_outline_wide_pdf(size_t count)
{
    std::vector<std::vector<uint8_t>> objects;
    auto bytes_of = [](const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    objects.reserve(count + 5);
    objects.push_back(bytes_of("<< /Type /Catalog /Pages 2 0 R /Outlines 5 0 R >>"));
    objects.push_back(bytes_of("<< /Type /Pages /Kids [3 0 R] /Count 1 >>"));
    objects.push_back(bytes_of("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R >>"));
    objects.push_back(stream_obj("0 0 100 100 re f"));
    const size_t first_obj = 6;
    objects.push_back(bytes_of("<< /Type /Outlines /First " + std::to_string(first_obj) + " 0 R /Last " +
                               std::to_string(first_obj + count - 1) + " 0 R /Count " + std::to_string(count) +
                               " >>"));
    for (size_t i = 0; i < count; ++i) {
        const size_t obj = first_obj + i;
        std::string d = "<< /Title (Node " + std::to_string(i) + ") /Parent 5 0 R";
        if (i > 0) d += " /Prev " + std::to_string(obj - 1) + " 0 R";
        if (i + 1 < count) d += " /Next " + std::to_string(obj + 1) + " 0 R";
        d += " /Dest [3 0 R /Fit] >>";
        objects.push_back(bytes_of(d));
    }
    return build_pdf(objects);
}

// ---------- 测试用例 ----------

void test_fz_owner()
{
    using BufferOwner = detail::FzOwner<fz_buffer, fz_drop_buffer>;
    static_assert(!std::is_copy_constructible_v<BufferOwner>, "FzOwner must not be copyable");
    static_assert(!std::is_copy_assignable_v<BufferOwner>, "FzOwner must not be copy-assignable");
    static_assert(std::is_move_constructible_v<BufferOwner>, "FzOwner supports move");

    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    CHECK(ctx != nullptr);
    if (ctx == nullptr) return;

    fz_buffer* a = fz_new_buffer(ctx, 16);
    CHECK(a != nullptr);
    if (a != nullptr) {
        fz_keep_buffer(ctx, a);  // refs=2：测试持有 1，交给守卫释放 1
        CHECK(a->refs == 2);
        {
            BufferOwner owner{ctx, a};
            CHECK(owner.get() == a);
            CHECK(static_cast<bool>(owner));
            owner.reset();  // 释放守卫持有的引用，测试引用仍在
            CHECK(owner.get() == nullptr);
            CHECK(!static_cast<bool>(owner));
            CHECK(a->refs == 1);
            owner.reset(a);  // 再次接管测试引用
            CHECK(owner.get() == a);
            BufferOwner moved{std::move(owner)};
            CHECK(owner.get() == nullptr);
            CHECK(moved.get() == a);
            BufferOwner assigned{ctx, nullptr};
            assigned = std::move(moved);
            CHECK(moved.get() == nullptr);
            CHECK(assigned.get() == a);
            fz_buffer* released = assigned.release();
            CHECK(released == a);
            CHECK(assigned.get() == nullptr);
            fz_drop_buffer(ctx, released);  // refs -> 0
            a = nullptr;
        }
        CHECK(a == nullptr);
    }
    fz_drop_context(ctx);
}

void test_real_mupdf_throw_and_context_reuse()
{
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    CHECK(ctx != nullptr);
    if (ctx == nullptr) return;
    std::string caught;
    const bool ok = real_mupdf_throw_with_resources(ctx, caught);
    CHECK(ok);
    CHECK(caught.find("p0-real-throw") != std::string::npos);
    // 守卫已在 helper 返回时析构；同一 context 仍可正常分配、编码与进入新的 fz_try。
    CHECK(context_renders_after_throw(ctx));
    // 再次验证 longjmp 之后的新 fz_try/fz_catch 状态机正常。
    bool second = false;
    fz_try(ctx) {
        second = true;
    }
    fz_catch(ctx) {
        second = false;
    }
    CHECK(second);
    fz_drop_context(ctx);
}

void test_log_callback_truncation()
{
    static_assert(noexcept(detail::mupdf_message_cb(static_cast<void*>(nullptr),
                                                    static_cast<const char*>(nullptr))),
                  "MuPDF log callback must be noexcept");
    detail::MupdfMessageLog log;
    CHECK(log.collect);
    // 无效参数不崩溃、不产生记录。
    detail::mupdf_message_cb(nullptr, "ignored");
    detail::mupdf_message_cb(&log, nullptr);
    detail::mupdf_message_cb(&log, "");
    CHECK(log.messages.empty());
    CHECK(!log.truncated);

    // 超过容量（64 条）时截断必须可诊断。
    for (int i = 0; i < 100; ++i) {
        const std::string m = "msg-" + std::to_string(i);
        detail::mupdf_message_cb(&log, m.c_str());
    }
    CHECK(log.messages.size() == detail::MupdfMessageLog::kMaxMessages);
    CHECK(log.messages.size() == 64);
    CHECK(log.truncated);
    CHECK(log.dropped == 36);
    CHECK(log.clipped == 0);
    CHECK(!log.messages.empty() && log.messages.front() == "msg-0");
    CHECK(log.messages.back() == "msg-63");

    std::vector<std::string> drained = detail::drain_mupdf_messages(log);
    CHECK(drained.size() == 65);
    CHECK(drained[0] == "msg-0");
    CHECK(drained[63] == "msg-63");
    CHECK(drained[64].find("truncated") != std::string::npos);
    CHECK(drained[64].find("dropped=36") != std::string::npos);
    CHECK(log.messages.empty());
    CHECK(!log.truncated);
    CHECK(log.dropped == 0 && log.clipped == 0);
    CHECK(detail::drain_mupdf_messages(log).empty());

    // 单条消息超过上限：截到上限并记录 clipped，不丢消息。
    const std::string long_msg(3000, 'x');
    detail::mupdf_message_cb(&log, long_msg.c_str());
    CHECK(log.messages.size() == 1);
    CHECK(log.messages[0].size() == detail::MupdfMessageLog::kMaxMessageChars);
    CHECK(log.messages[0].size() == 2048);
    CHECK(log.clipped == 1 && log.dropped == 0 && log.truncated);
    std::vector<std::string> clipped_out = detail::drain_mupdf_messages(log);
    CHECK(clipped_out.size() == 2);
    CHECK(clipped_out[1].find("clipped=1") != std::string::npos);

    // 恰好等于上限不视为截断。
    const std::string exact(detail::MupdfMessageLog::kMaxMessageChars, 'y');
    detail::mupdf_message_cb(&log, exact.c_str());
    CHECK(log.messages.size() == 1);
    CHECK(log.messages[0].size() == detail::MupdfMessageLog::kMaxMessageChars);
    CHECK(!log.truncated && log.clipped == 0);
    (void)detail::drain_mupdf_messages(log);

    // UTF-8 字符边界：截断点落在多字节字符中间时必须回退到完整字符边界。
    {
        detail::MupdfMessageLog utf8_log;
        std::string m(2046, 'a');
        m += "\xE4\xB8\xAD";  // “中”，3 字节：2046..2048，上限 2048 会切在中间
        m += "tail";
        detail::mupdf_message_cb(&utf8_log, m.c_str());
        CHECK(utf8_log.messages.size() == 1);
        CHECK(utf8_log.messages[0].size() == 2046);
        CHECK(utf8_log.messages[0] == std::string(2046, 'a'));
        CHECK(utf8_log.clipped == 1 && utf8_log.truncated);
    }
    {
        detail::MupdfMessageLog utf8_log;
        std::string m(2045, 'a');
        m += "\xE4\xB8\xAD";  // 恰好结束在 2048 字节边界，应保留完整字符
        m += "tail";
        detail::mupdf_message_cb(&utf8_log, m.c_str());
        CHECK(utf8_log.messages.size() == 1);
        CHECK(utf8_log.messages[0].size() == 2048);
        CHECK(utf8_log.messages[0].substr(2045) == "\xE4\xB8\xAD");
        CHECK(utf8_log.clipped == 1 && utf8_log.truncated);
    }
    {
        detail::MupdfMessageLog utf8_log;
        std::string m(2046, 'a');
        m += "\xF0\x9F\x98\x80";  // 4 字节 emoji，上限 2048 切在第 3 字节
        m += "tail";
        detail::mupdf_message_cb(&utf8_log, m.c_str());
        CHECK(utf8_log.messages.size() == 1);
        CHECK(utf8_log.messages[0].size() == 2046);
        CHECK(utf8_log.messages[0] == std::string(2046, 'a'));
        CHECK(utf8_log.clipped == 1 && utf8_log.truncated);
    }
    {
        detail::MupdfMessageLog utf8_log;
        std::string m(2044, 'a');
        m += "\xF0\x9F\x98\x80";  // 4 字节 emoji 恰好结束在 2048 字节边界，应完整保留
        m += "tail";
        detail::mupdf_message_cb(&utf8_log, m.c_str());
        CHECK(utf8_log.messages.size() == 1);
        CHECK(utf8_log.messages[0].size() == 2048);
        CHECK(utf8_log.messages[0].substr(2044) == "\xF0\x9F\x98\x80");
        CHECK(utf8_log.clipped == 1 && utf8_log.truncated);
    }

    // collect=false 后不再收集。
    log.collect = false;
    detail::mupdf_message_cb(&log, "after-close");
    CHECK(log.messages.empty());
    CHECK(!log.truncated);
}

void test_engine_normal_output()
{
    EngineError err;
    const std::wstring simple_path = data_file("simple.pdf").wstring();
    std::unique_ptr<Document> doc = Document::open(simple_path, "", false, err);
    CHECK(doc != nullptr);
    if (doc != nullptr) {
        // simple.pdf 夹具实际为 2 页：第 1 页 MediaBox 300x200 pt，第 2 页 400x200 pt。
        CHECK(doc->info().page_count == 2);
        CHECK(!doc->info().encrypted);
        model::RenderedImage png;
        EngineError rerr;
        CHECK(doc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, png, rerr));
        CHECK(png.format == "png");
        CHECK(png.width == 300 && png.height == 200);
        CHECK(png.bytes.size() > 100);
        CHECK(png.bytes.size() >= 4 && png.bytes[0] == 0x89 && png.bytes[1] == 'P' && png.bytes[2] == 'N' &&
              png.bytes[3] == 'G');
        // 正常输出保持确定性（重复渲染字节一致）。
        model::RenderedImage png2;
        EngineError rerr2;
        CHECK(doc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, png2, rerr2));
        CHECK(png2.bytes == png.bytes);
        model::RenderedImage jpg;
        EngineError jerr;
        CHECK(doc->render_page(0, 72, OFDIUM_RASTER_JPEG, 90, jpg, jerr));
        CHECK(jpg.format == "jpg");
        CHECK(jpg.width == 300 && jpg.height == 200);
        CHECK(jpg.bytes.size() > 100 && jpg.bytes[0] == 0xFF && jpg.bytes[1] == 0xD8);
        // simple.pdf 无书签；消息接口可重复调用且第二次为空。
        CHECK(doc->outline().empty());
        (void)doc->take_mupdf_messages();
        CHECK(doc->take_mupdf_messages().empty());
    }

    // 打开阶段 MuPDF 修复告警仍被收集，且未触发截断诊断。
    {
        std::vector<std::vector<uint8_t>> objects;
        auto bytes_of = [](const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); };
        objects.push_back(bytes_of("<< /Type /Catalog /Pages 2 0 R >>"));
        objects.push_back(bytes_of("<< /Type /Pages /Kids [3 0 R] /Count 1 >>"));
        objects.push_back(bytes_of("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R >>"));
        objects.push_back(stream_obj("0 0 100 100 re f"));
        const fs::path bad_path = work_dir() / "bad_xref.pdf";
        CHECK(write_bytes(bad_path, build_pdf(objects, true)));
        EngineError bad_err;
        std::unique_ptr<Document> bad_doc = Document::open(bad_path.wstring(), "", false, bad_err);
        CHECK(bad_doc != nullptr);
        if (bad_doc != nullptr) {
            const std::vector<std::string> msgs = bad_doc->take_mupdf_messages();
            CHECK(!msgs.empty());
            std::string joined;
            for (const std::string& m : msgs) {
                joined += m;
                joined += '\n';
            }
            CHECK(joined.find("repair") != std::string::npos || joined.find("xref") != std::string::npos);
            CHECK(joined.find("truncated") == std::string::npos);
            CHECK(bad_doc->take_mupdf_messages().empty());
        }
    }

    // structure.pdf：书签/元数据读取与渲染正常。
    {
        EngineError s_err;
        std::unique_ptr<Document> sdoc = Document::open(data_file("structure.pdf").wstring(), "", false, s_err);
        CHECK(sdoc != nullptr);
        if (sdoc != nullptr) {
            const std::vector<model::OutlineNode> o1 = sdoc->outline();
            const std::vector<model::OutlineNode> o2 = sdoc->outline();
            CHECK(!o1.empty());
            CHECK(o1.size() == o2.size());
            bool has_title = false;
            for (const model::OutlineNode& n : o1) {
                if (!n.title.empty() || !n.children.empty()) has_title = true;
            }
            CHECK(has_title);
            const model::DocumentMetadata md = sdoc->metadata();
            CHECK(md.title.size() + md.author.size() + md.subject.size() <= 4096);
            model::RenderedImage img;
            EngineError rerr;
            CHECK(sdoc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, img, rerr));
            CHECK(!img.bytes.empty());
        }
    }
}

void test_engine_real_mupdf_throw_same_context()
{
    // 两页 PDF：第 0 页 1000000x1000000 pt（fz_new_pixmap_with_bbox 触发真实 MuPDF 抛错
    // “Overly large image”），第 1 页正常。验证 render_page 的 fz_try/fz_catch 恢复、
    // page 资源释放，同一 Document/fz_context 之后仍可继续渲染。
    auto bytes_of = [](const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    std::vector<std::vector<uint8_t>> objects;
    objects.push_back(bytes_of("<< /Type /Catalog /Pages 2 0 R >>"));
    objects.push_back(bytes_of("<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>"));
    objects.push_back(bytes_of("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 1000000 1000000] /Contents 4 0 R >>"));
    objects.push_back(stream_obj("0 0 10 10 re f"));
    objects.push_back(bytes_of("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 6 0 R >>"));
    objects.push_back(stream_obj("0 0 100 100 re f"));
    const fs::path huge_path = work_dir() / "huge_page.pdf";
    CHECK(write_bytes(huge_path, build_pdf(objects)));

    EngineError open_err;
    std::unique_ptr<Document> doc = Document::open(huge_path.wstring(), "", false, open_err);
    CHECK(doc != nullptr);
    if (doc == nullptr) return;
    CHECK(doc->info().page_count == 2);

    model::RenderedImage bad_img;
    EngineError bad_err;
    const bool bad_ok = doc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, bad_img, bad_err);
    CHECK(!bad_ok);
    CHECK(!bad_err.message.empty());
    // 引擎回退渲染失败必须携带页号/DPI/格式与 MuPDF 错误类别，错误码按 MuPDF 异常归类。
    CHECK(bad_err.code == OFDIUM_ERR_BUDGET_EXCEEDED);
    CHECK(bad_err.message.find("page=0") != std::string::npos);
    CHECK(bad_err.message.find("dpi=72") != std::string::npos);
    CHECK(bad_err.message.find("format=png") != std::string::npos);
    CHECK(bad_img.bytes.empty());
    CHECK(bad_img.width == 0 && bad_img.height == 0);

    // 同一 context 随后渲染正常页成功。
    model::RenderedImage good1;
    EngineError good_err1;
    CHECK(doc->render_page(1, 72, OFDIUM_RASTER_PNG, 90, good1, good_err1));
    CHECK(good1.width == 200 && good1.height == 200);
    CHECK(!good1.bytes.empty());

    // 再次触发 MuPDF 抛错后仍可渲染，证明错误栈/资源状态未损坏。
    model::RenderedImage bad_img2;
    EngineError bad_err2;
    CHECK(!doc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, bad_img2, bad_err2));
    CHECK(!bad_err2.message.empty());
    model::RenderedImage good2;
    EngineError good_err2;
    CHECK(doc->render_page(1, 72, OFDIUM_RASTER_PNG, 90, good2, good_err2));
    CHECK(good2.bytes == good1.bytes);
}

void test_cff_subset_validation()
{
    // 合法最小 CFF：子集化成功、输出更小且保持 GID 槽位数量。
    const CffBuildOptions base_opt;
    const BuiltCff base = build_cff(base_opt);
    CHECK(!base.bytes.empty());
    CHECK(subset_accepted_smaller(base.bytes));

    // 头部/版本校验。
    CHECK(subset_rejected(std::vector<uint8_t>(3, 0)));
    CHECK(subset_rejected(with_byte(base.bytes, 2, 2)));
    CHECK(subset_rejected(with_byte(base.bytes, 0, 2)));

    // NAME INDEX：offSize 非法（0）、偏移为 0、首偏移不为 1（header 4 + count 2 = 6，
    // offSize 位于 6，偏移从 7 开始）。
    CHECK(subset_rejected(with_byte(base.bytes, 6, 0)));
    CHECK(subset_rejected(with_byte(base.bytes, 7, 0)));
    CHECK(subset_rejected(with_byte(base.bytes, 7, 2)));  // 首偏移必须为 1

    // Top DICT INDEX：count=0 / count=2。
    {
        const size_t top_count_pos = 4 + make_cff_index({{'A'}}).size();
        std::vector<uint8_t> m = with_byte(base.bytes, top_count_pos + 1, 0);
        m[top_count_pos] = 0;
        CHECK(subset_rejected(m));
        CHECK(subset_rejected(with_byte(base.bytes, top_count_pos + 1, 2)));
    }

    // CharStrings INDEX 偏移校验：offSize 非法、零偏移、非单调、越界、截断。
    {
        auto make_with_cs = [](const std::vector<uint8_t>& cs) {
            CffBuildOptions o;
            o.with_private = false;
            o.charstrings = cs;
            return build_cff(o).bytes;
        };
        // count=2, offSize=1, offsets [1, 12, 11] => 相对 [0, 11, 10] 非单调。
        const std::vector<uint8_t> non_monotonic = {0, 2, 1, 1, 12, 11,
                                                    14, 139, 139, 139, 139, 139, 139, 139, 139, 14};
        CHECK(subset_rejected(make_with_cs(non_monotonic)));
        // 末尾偏移越过数据区。
        const std::vector<uint8_t> out_of_range = {0, 2, 1, 1, 2, 127,
                                                   14, 139, 139, 139, 139, 139, 139, 139, 139, 14};
        CHECK(subset_rejected(make_with_cs(out_of_range)));
        // 偏移为 0。
        const std::vector<uint8_t> zero_off = {0, 2, 1, 0, 2, 11,
                                               14, 139, 139, 139, 139, 139, 139, 139, 139, 14};
        CHECK(subset_rejected(make_with_cs(zero_off)));
        // offSize 为 0。
        const std::vector<uint8_t> bad_off_size = {0, 2, 0, 1, 2, 11,
                                                   14, 139, 139, 139, 139, 139, 139, 139, 139, 14};
        CHECK(subset_rejected(make_with_cs(bad_off_size)));
        // 偏移数组截断（count=2 需要 3 个偏移，仅提供 2 个且无数据区）。
        CHECK(subset_rejected(make_with_cs({0, 2, 1, 1, 2})));
        // 首偏移必须为 1：count=1，偏移 [2, 2] 单调且在数据区内但首项非法。
        CHECK(subset_rejected(make_with_cs({0, 1, 1, 2, 2, 14})));
    }

    // Top DICT 中 CharStrings 偏移非法/为 0。
    {
        std::vector<uint8_t> m = base.bytes;
        put_be32_at(m, base.top_pos.at(17), static_cast<uint32_t>(m.size() + 16));
        CHECK(subset_rejected(m));
        m = base.bytes;
        put_be32_at(m, base.top_pos.at(17), 0);
        CHECK(subset_rejected(m));
    }

    // Charset / Encoding 偏移非法与截断。
    {
        CffBuildOptions o;
        o.custom_charset = true;
        o.custom_encoding = true;
        const BuiltCff b = build_cff(o);
        CHECK(subset_accepted_smaller(b.bytes));
        std::vector<uint8_t> m = b.bytes;
        put_be32_at(m, b.top_pos.at(15), static_cast<uint32_t>(m.size() + 8));
        CHECK(subset_rejected(m));
        m = b.bytes;
        put_be32_at(m, b.top_pos.at(16), 0xFFFFFFFFu);  // 负偏移
        CHECK(subset_rejected(m));
        m = b.bytes;
        put_be32_at(m, b.top_pos.at(16), static_cast<uint32_t>(m.size() + 8));
        CHECK(subset_rejected(m));
        m = b.bytes;
        put_be32_at(m, b.top_pos.at(15), 0xFFFFFFFFu);
        CHECK(subset_rejected(m));
    }

    // Private DICT 范围 / 内容 / Local Subrs INDEX 校验。
    {
        std::vector<uint8_t> m = base.bytes;
        put_be32_at(m, base.top_pos.at(1801), 0x7FFFFFFFu);  // size 越界
        CHECK(subset_rejected(m));
        m = base.bytes;
        put_be32_at(m, base.top_pos.at(1802), static_cast<uint32_t>(m.size() + 8));  // offset 越界
        CHECK(subset_rejected(m));
        m = base.bytes;
        put_be32_at(m, base.top_pos.at(1802), 0xFFFFFFFFu);  // 负 offset
        CHECK(subset_rejected(m));
        // Private DICT 末尾为操作数而非操作符。
        m = with_byte(base.bytes, base.private_pos + 5, 139);
        CHECK(subset_rejected(m));
        // Local Subrs 偏移指向截断的 INDEX。
        m = with_byte(base.bytes, base.private_pos + 4, 7);
        CHECK(subset_rejected(m));
    }

    // CID-keyed CFF：FDArray / FDSelect 偏移与内容校验。
    {
        CffBuildOptions o;
        o.cid = true;
        const BuiltCff cid = build_cff(o);
        CHECK(subset_accepted_smaller(cid.bytes));

        std::vector<uint8_t> m = cid.bytes;
        put_be32_at(m, cid.top_pos.at(1236), static_cast<uint32_t>(m.size() + 16));
        CHECK(subset_rejected(m));
        m = cid.bytes;
        put_be32_at(m, cid.top_pos.at(1237), static_cast<uint32_t>(m.size() + 16));
        CHECK(subset_rejected(m));
        // FDArray INDEX offSize=0 / count=0 / 首偏移=0。
        CHECK(subset_rejected(with_byte(cid.bytes, cid.fdarray_pos + 2, 0)));
        CHECK(subset_rejected(with_byte(with_byte(cid.bytes, cid.fdarray_pos, 0), cid.fdarray_pos + 1, 0)));
        CHECK(subset_rejected(with_byte(cid.bytes, cid.fdarray_pos + 3, 0)));
        // FDSelect 不支持格式（fmt=2）。
        CHECK(subset_rejected(with_byte(cid.bytes, cid.fdselect_pos, 2)));
        // FD dict 末尾操作数未闭合。
        CHECK(subset_rejected(with_byte(cid.bytes, cid.fdarray_pos + 15, 139)));
        // FD dict 中 Private offset 越界。
        m = cid.bytes;
        put_be32_at(m, cid.fdarray_pos + 6, static_cast<uint32_t>(m.size() + 16));
        CHECK(subset_rejected(m));
    }

    // SFNT 包装畸形。
    {
        model::EmbeddedFont tiny;
        tiny.bytes = {0x4F, 0x54, 0x54, 0x4F};
        std::vector<uint8_t> out;
        std::string error;
        CHECK(!subset_font_program(tiny, {0}, out, error));
        CHECK(out.empty() && !error.empty());
        model::EmbeddedFont unknown;
        unknown.bytes.assign(16, 0xAB);
        error.clear();
        CHECK(!subset_font_program(unknown, {0}, out, error));
        CHECK(out.empty() && !error.empty());
    }

    // 真实 CFF 夹具：正常子集化成功；破坏 CFF 表 Name INDEX offSize 后拒绝子集化。
    {
        EngineError open_err;
        std::unique_ptr<Document> doc = Document::open(data_file("cff_opentype.pdf").wstring(), "", false, open_err);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            model::PageIR page;
            EngineError cap_err;
            CHECK(doc->capture_page(0, page, cap_err));
            const model::EmbeddedFont* embedded = nullptr;
            for (const model::TextOp& t : page.texts) {
                if (t.embedded != nullptr) {
                    embedded = t.embedded.get();
                    break;
                }
            }
            CHECK(embedded != nullptr);
            if (embedded != nullptr) {
                std::vector<int> gids;
                for (const model::TextOp& t : page.texts) {
                    for (const model::Glyph& g : t.glyphs) gids.push_back(g.gid);
                }
                if (gids.empty()) gids.push_back(0);
                std::vector<uint8_t> out;
                std::string error;
                CHECK(subset_font_program(*embedded, gids, out, error));
                CHECK(!out.empty() && out.size() < embedded->bytes.size() && error.empty());

                size_t cff_off = 0;
                size_t cff_len = 0;
                if (find_cff_table(embedded->bytes, cff_off, cff_len) && cff_len > 8) {
                    model::EmbeddedFont broken = *embedded;
                    broken.bytes[cff_off + 6] = 0;  // Name INDEX offSize 非法
                    std::vector<uint8_t> broken_out;
                    std::string broken_err;
                    CHECK(!subset_font_program(broken, gids, broken_out, broken_err));
                    CHECK(broken_out.empty() && !broken_err.empty());
                }
                else {
                    CHECK(false);
                }
            }
        }
    }
}

void test_mupdf_error_mapping()
{
    using detail::map_mupdf_error;
    const ofdium::ofdium_error_code fallback = OFDIUM_ERR_INTERNAL;

    // 结构化错误码/errno 优先：
    // OOM：SYSTEM+ENOMEM 最明确；SYSTEM 无 errno 时才允许用受限前缀提示区分 OOM。
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, ENOMEM, "permission denied", fallback) == OFDIUM_ERR_OUT_OF_MEMORY);
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, 0, "Out of memory", fallback) == OFDIUM_ERR_OUT_OF_MEMORY);
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, 0, "  cannot allocate 1024 bytes", fallback) == OFDIUM_ERR_OUT_OF_MEMORY);

    // I/O：SYSTEM + 非 ENOMEM errno 或 syscall 消息。
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, EIO, "read error", fallback) == OFDIUM_ERR_IO);
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, EACCES, "access denied", fallback) == OFDIUM_ERR_IO);
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, 0, "cannot read stream", fallback) == OFDIUM_ERR_IO);

    // 反例：路径/正文含 "out of memory" 不能覆盖明确的 errno 或结构化错误类型。
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, EACCES, "out of memory.pdf: permission denied", fallback) == OFDIUM_ERR_IO);
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, ENOENT, "cannot allocate /out of memory/file", fallback) == OFDIUM_ERR_IO);
    CHECK(map_mupdf_error(FZ_ERROR_SYSTEM, 0, "cannot open /tmp/out of memory.pdf", fallback) == OFDIUM_ERR_IO);
    CHECK(map_mupdf_error(FZ_ERROR_FORMAT, 0, "out of memory", fallback) == OFDIUM_ERR_OPEN_PDF);
    CHECK(map_mupdf_error(FZ_ERROR_SYNTAX, 0, "cannot allocate glyph", fallback) == OFDIUM_ERR_OPEN_PDF);
    CHECK(map_mupdf_error(FZ_ERROR_LIMIT, 0, "out of memory", fallback) == OFDIUM_ERR_BUDGET_EXCEEDED);
    CHECK(map_mupdf_error(FZ_ERROR_GENERIC, 0, "out of memory", fallback) == fallback);

    // 解析/格式错误与资源上限（结构化类型优先于消息）。
    CHECK(map_mupdf_error(FZ_ERROR_FORMAT, 0, "cannot find startxref", fallback) == OFDIUM_ERR_OPEN_PDF);
    CHECK(map_mupdf_error(FZ_ERROR_SYNTAX, 0, "syntax error", fallback) == OFDIUM_ERR_OPEN_PDF);
    CHECK(map_mupdf_error(FZ_ERROR_LIMIT, 0, "Overly large image", fallback) == OFDIUM_ERR_BUDGET_EXCEEDED);

    // NONE（捕获层仅回传文本）时只接受受限前缀提示的 OOM。
    CHECK(map_mupdf_error(FZ_ERROR_NONE, 0, "out of memory", fallback) == OFDIUM_ERR_OUT_OF_MEMORY);
    CHECK(map_mupdf_error(FZ_ERROR_NONE, 0, "failed to allocate mask buffer", fallback) == OFDIUM_ERR_OUT_OF_MEMORY);
    CHECK(map_mupdf_error(FZ_ERROR_NONE, 0, "cannot open /tmp/out of memory.pdf", fallback) == fallback);
    CHECK(map_mupdf_error(FZ_ERROR_NONE, 0, "prefix out of memory", fallback) == fallback);
    CHECK(map_mupdf_error(FZ_ERROR_NONE, 0, "", fallback) == fallback);

    // 未明确归类（GENERIC/ARGUMENT/LIBRARY/NOERROR）保持调用方默认值。
    CHECK(map_mupdf_error(FZ_ERROR_GENERIC, 0, "generic failure", OFDIUM_ERR_OPEN_PDF) == OFDIUM_ERR_OPEN_PDF);
    CHECK(map_mupdf_error(FZ_ERROR_ARGUMENT, 0, "bad argument", fallback) == fallback);
    CHECK(map_mupdf_error(FZ_ERROR_LIBRARY, 0, "library failure", fallback) == fallback);
    CHECK(map_mupdf_error(FZ_ERROR_NONE, 0, "", fallback) == fallback);

    // 对接引擎真实入口：不存在路径 → IO；空/非 PDF → OPEN_PDF；加密错误码保持。
    EngineError err;
    CHECK(Document::open((work_dir() / "missing_input.pdf").wstring(), "", false, err) == nullptr);
    CHECK(err.code == OFDIUM_ERR_IO);
    CHECK(!err.message.empty());

    const fs::path empty_path = work_dir() / "empty_input.pdf";
    CHECK(write_bytes(empty_path, {}));
    EngineError empty_err;
    CHECK(Document::open(empty_path.wstring(), "", false, empty_err) == nullptr);
    CHECK(empty_err.code == OFDIUM_ERR_OPEN_PDF);
    CHECK(!empty_err.message.empty());

    const fs::path text_path = work_dir() / "not_pdf.pdf";
    CHECK(write_bytes(text_path, std::vector<uint8_t>{'h', 'e', 'l', 'l', 'o', '\n'}));
    EngineError text_err;
    CHECK(Document::open(text_path.wstring(), "", false, text_err) == nullptr);
    CHECK(text_err.code == OFDIUM_ERR_OPEN_PDF);
    CHECK(!text_err.message.empty());

    EngineError pwd_req;
    CHECK(Document::open(data_file("encrypted_rc4.pdf").wstring(), "", false, pwd_req) == nullptr);
    CHECK(pwd_req.code == OFDIUM_ERR_PASSWORD_REQUIRED);
    EngineError pwd_bad;
    CHECK(Document::open(data_file("encrypted_rc4.pdf").wstring(), "wrong-password", true, pwd_bad) == nullptr);
    CHECK(pwd_bad.code == OFDIUM_ERR_WRONG_PASSWORD);
}

void test_engine_invalid_page_diagnostics()
{
    EngineError err;
    std::unique_ptr<Document> doc = Document::open(data_file("simple.pdf").wstring(), "", false, err);
    CHECK(doc != nullptr);
    if (doc == nullptr) return;

    // 越界页：四个入口都显式返回 OPEN_PDF，诊断包含页序号且不产生部分输出。
    model::RenderedImage img;
    EngineError rerr;
    CHECK(!doc->render_page(7, 72, OFDIUM_RASTER_PNG, 90, img, rerr));
    CHECK(rerr.code == OFDIUM_ERR_OPEN_PDF);
    CHECK(rerr.message.find("page=7") != std::string::npos);
    CHECK(img.bytes.empty());

    model::PageIR cap;
    EngineError cerr;
    CHECK(!doc->capture_page(7, cap, cerr));
    CHECK(cerr.code == OFDIUM_ERR_OPEN_PDF);
    CHECK(cerr.message.find("page=7") != std::string::npos);
    CHECK(cap.texts.empty() && cap.paths.empty());

    model::PageIR link_page;
    link_page.width_mm = 100.0;
    link_page.height_mm = 100.0;
    EngineError lerr;
    CHECK(!doc->capture_links(7, link_page, lerr));
    CHECK(lerr.code == OFDIUM_ERR_OPEN_PDF);
    CHECK(!lerr.message.empty());
    CHECK(link_page.links.empty());

    double box[4] = {0, 0, 0, 0};
    EngineError berr;
    CHECK(!doc->page_box_pt(7, box, berr));
    CHECK(berr.code == OFDIUM_ERR_OPEN_PDF);
    CHECK(!berr.message.empty());
}

void test_engine_capture_links()
{
    EngineError err;
    std::unique_ptr<Document> doc = Document::open(data_file("structure.pdf").wstring(), "", false, err);
    CHECK(doc != nullptr);
    if (doc != nullptr) {
        bool saw_uri = false;
        bool saw_goto = false;
        for (int page_index = 0; page_index < doc->info().page_count; ++page_index) {
            double box[4] = {0, 0, 0, 0};
            EngineError gerr;
            CHECK(doc->page_box_pt(page_index, box, gerr));
            model::PageIR page;
            page.box_pt[0] = box[0];
            page.box_pt[1] = box[1];
            page.box_pt[2] = box[2];
            page.box_pt[3] = box[3];
            page.width_mm = (box[2] - box[0]) * 25.4 / 72.0;
            page.height_mm = (box[3] - box[1]) * 25.4 / 72.0;
            EngineError lerr;
            CHECK(doc->capture_links(page_index, page, lerr));
            CHECK(lerr.message.empty());
            // capture_links 只提取链接，不执行矢量捕获，不破坏预填页面几何。
            CHECK(page.texts.empty() && page.paths.empty() && page.images.empty());
            CHECK(page.box_pt[2] == box[2] && page.box_pt[3] == box[3]);
            CHECK(page.width_mm == (box[2] - box[0]) * 25.4 / 72.0);
            CHECK(page.height_mm == (box[3] - box[1]) * 25.4 / 72.0);
            for (const model::LinkAnnot& link : page.links) {
                CHECK(link.rect[2] > link.rect[0] && link.rect[3] > link.rect[1]);
                CHECK(link.rect[0] >= 0.0 && link.rect[1] >= 0.0);
                CHECK(link.rect[2] <= page.width_mm + 1e-6 && link.rect[3] <= page.height_mm + 1e-6);
                if (link.has_uri) {
                    CHECK(!link.uri.empty());
                    saw_uri = true;
                }
                if (link.has_goto) {
                    CHECK(link.target_page >= 0 && link.target_page < doc->info().page_count);
                    saw_goto = true;
                }
            }
            CHECK(page.warnings.empty());
        }
        CHECK(saw_uri);
        CHECK(saw_goto);
    }

    // 无链接页：成功返回空列表与空告警。
    EngineError serr;
    std::unique_ptr<Document> simple = Document::open(data_file("simple.pdf").wstring(), "", false, serr);
    CHECK(simple != nullptr);
    if (simple != nullptr) {
        model::PageIR page;
        page.width_mm = 300.0 * 25.4 / 72.0;
        page.height_mm = 200.0 * 25.4 / 72.0;
        EngineError lerr;
        CHECK(simple->capture_links(0, page, lerr));
        CHECK(page.links.empty());
        CHECK(page.warnings.empty());
    }
}

void test_outline_truncation_diagnostics()
{
    // 1) 深度上限：构造深链，保留到 kMaxOutlineDepth 层并输出截断诊断。
    {
        const int levels = detail::kMaxOutlineDepth + 8;
        const fs::path path = work_dir() / "outline_deep.pdf";
        CHECK(write_bytes(path, build_outline_chain_pdf(levels)));
        EngineError err;
        std::unique_ptr<Document> doc = Document::open(path.wstring(), "", false, err);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            std::vector<std::string> warnings;
            const std::vector<model::OutlineNode> nodes = doc->outline(&warnings);
            CHECK(nodes.size() == 1);
            int depth = 0;
            const model::OutlineNode* cur = nodes.empty() ? nullptr : &nodes.front();
            while (cur != nullptr) {
                ++depth;
                cur = cur->children.empty() ? nullptr : &cur->children.front();
            }
            CHECK(depth == detail::kMaxOutlineDepth + 1);
            bool has_truncated = false;
            bool has_depth = false;
            bool has_limit = false;
            for (const std::string& w : warnings) {
                if (w.find("outline truncated") != std::string::npos) has_truncated = true;
                if (w.find("depth") != std::string::npos) has_depth = true;
                if (w.find(std::to_string(detail::kMaxOutlineDepth)) != std::string::npos) has_limit = true;
            }
            CHECK(has_truncated);
            CHECK(has_depth);
            CHECK(has_limit);
            // warnings 为空指针时不崩溃，返回同样受上限约束的结果。
            (void)doc->outline(nullptr);
            const std::vector<model::OutlineNode> again = doc->outline();
            CHECK(again.size() == nodes.size());
        }
    }

    // 2) 节点总数上限：超出上限的兄弟节点被省略，并输出可诊断的告警。
    {
        const size_t total = detail::kMaxOutlineNodes + 1;
        const fs::path path = work_dir() / "outline_wide.pdf";
        CHECK(write_bytes(path, build_outline_wide_pdf(total)));
        EngineError err;
        std::unique_ptr<Document> doc = Document::open(path.wstring(), "", false, err);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            std::vector<std::string> warnings;
            const std::vector<model::OutlineNode> nodes = doc->outline(&warnings);
            CHECK(nodes.size() == detail::kMaxOutlineNodes);
            bool has_truncated = false;
            bool has_node_limit = false;
            bool has_limit_value = false;
            for (const std::string& w : warnings) {
                if (w.find("outline truncated") != std::string::npos) has_truncated = true;
                if (w.find("node limit") != std::string::npos) has_node_limit = true;
                if (w.find(std::to_string(detail::kMaxOutlineNodes)) != std::string::npos) has_limit_value = true;
            }
            CHECK(has_truncated);
            CHECK(has_node_limit);
            CHECK(has_limit_value);
        }
    }

    // 3) 正常大纲：structure.pdf 的诊断列表为空（无截断/解析失败）。
    {
        EngineError err;
        std::unique_ptr<Document> doc = Document::open(data_file("structure.pdf").wstring(), "", false, err);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            std::vector<std::string> warnings;
            const std::vector<model::OutlineNode> nodes = doc->outline(&warnings);
            CHECK(!nodes.empty());
            CHECK(warnings.empty());
        }
    }
}

#if defined(OFDIUM_ENABLE_FAULT_INJECTION) && OFDIUM_ENABLE_FAULT_INJECTION
void test_engine_fault_injection()
{
    using namespace ofdium::testing;

    // engine.render：buffer 复制前注入 std::bad_alloc，render_page 应隔离为
    // OUT_OF_MEMORY，释放 MuPDF 资源，且同一 Document 之后渲染正常。
    {
        reset_fault();
        EngineError err;
        std::unique_ptr<Document> doc = Document::open(data_file("simple.pdf").wstring(), "", false, err);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            model::RenderedImage img;
            EngineError rerr;
            arm_fault("engine.render");
            CHECK(fault_armed());
            const bool ok = doc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, img, rerr);
            CHECK(!ok);
            CHECK(fault_hit());
            CHECK(rerr.code == OFDIUM_ERR_OUT_OF_MEMORY);
            CHECK(img.bytes.empty());
            reset_fault();
            model::RenderedImage img2;
            EngineError rerr2;
            CHECK(doc->render_page(0, 72, OFDIUM_RASTER_PNG, 90, img2, rerr2));
            CHECK(!img2.bytes.empty());
        }
    }

    // engine.outline：书签获取保护后注入 std::bad_alloc，异常向上传播（管线转
    // OUT_OF_MEMORY），FzOwner 释放 outline，同一 Document 随后可再次获取书签。
    {
        reset_fault();
        EngineError err;
        std::unique_ptr<Document> doc = Document::open(data_file("structure.pdf").wstring(), "", false, err);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            const std::vector<model::OutlineNode> normal = doc->outline();
            CHECK(!normal.empty());
            arm_fault("engine.outline");
            bool threw = false;
            try {
                (void)doc->outline();
            }
            catch (const std::bad_alloc&) {
                threw = true;
            }
            CHECK(fault_hit());
            CHECK(threw);
            reset_fault();
            const std::vector<model::OutlineNode> again = doc->outline();
            CHECK(again.size() == normal.size());
        }
    }
}
#endif

}  // namespace

int main()
{
    std::error_code ec;
    fs::remove_all(work_dir(), ec);
    fs::create_directories(work_dir(), ec);
    CHECK(!ec);

    test_fz_owner();
    test_real_mupdf_throw_and_context_reuse();
    test_log_callback_truncation();
    test_engine_normal_output();
    test_mupdf_error_mapping();
    test_engine_invalid_page_diagnostics();
    test_engine_capture_links();
    test_outline_truncation_diagnostics();
    test_engine_real_mupdf_throw_same_context();
    test_cff_subset_validation();
#if defined(OFDIUM_ENABLE_FAULT_INJECTION) && OFDIUM_ENABLE_FAULT_INJECTION
    test_engine_fault_injection();
#else
    std::fprintf(stderr,
                 "note: fault points compiled out in normal ofdium_core build; "
                 "C++ bad_alloc injection is covered by ofdium_test_faults\n");
#endif

    std::error_code cleanup_ec;
    fs::remove_all(work_dir(), cleanup_ec);
    std::fprintf(stderr, "ofdium_test_engine_safety: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
