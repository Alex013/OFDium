#include "engine.h"
#include "capture_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>

namespace ofdium::engine {

struct MupdfMessageLog {
    bool collect = true;
    std::vector<std::string> messages;
};

void mupdf_message_cb(void* user, const char* message)
{
    if (user == nullptr || message == nullptr || *message == '\0') return;
    auto* log = static_cast<MupdfMessageLog*>(user);
    if (!log->collect) return;
    if (log->messages.size() >= 64) return;
    log->messages.emplace_back(message);
}

struct Document::Impl {
    fz_context* ctx = nullptr;
    fz_document* doc = nullptr;
    detail::CaptureCache* cache = nullptr;  // Phase A：文档级字体/替换字体缓存
    MupdfMessageLog log;
    DocumentInfo info;

    ~Impl()
    {
        if (ctx != nullptr) {
            if (doc != nullptr) {
                fz_drop_document(ctx, doc);
                doc = nullptr;
            }
            if (cache != nullptr) {
                detail::destroy_capture_cache(ctx, cache);
                cache = nullptr;
            }
            fz_drop_context(ctx);
            ctx = nullptr;
        }
    }
};

namespace {

// MuPDF 资源统一释放：调用方用 fz_try/fz_always 包裹。
struct PageGuard {
    fz_context* ctx;
    fz_page* page = nullptr;
    ~PageGuard() { fz_drop_page(ctx, page); }
};

bool load_page(fz_context* ctx, fz_document* doc, int page_index, PageGuard& guard, std::string& error)
{
    std::string caught;
    fz_try(ctx) {
        guard.page = fz_load_page(ctx, doc, page_index);
    }
    fz_catch(ctx) {
        caught = fz_caught_message(ctx);
    }
    if (guard.page == nullptr) {
        error = caught.empty() ? "failed to load PDF page" : caught;
        return false;
    }
    return true;
}

}  // namespace

Document::Document(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Document::~Document() = default;

const DocumentInfo& Document::info() const
{
    return impl_->info;
}

std::unique_ptr<Document> Document::open(const std::wstring& path, const std::string& password, bool has_password,
                                         EngineError& error)
{
    auto impl = std::make_unique<Impl>();
    impl->ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (impl->ctx == nullptr) {
        error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY, "cannot create MuPDF context"};
        return nullptr;
    }
    impl->cache = detail::create_capture_cache();
    // 接管 MuPDF 警告/错误输出：修复类信息写入报告并结束 stderr 噪声，不再直接打印到控制台。
    fz_set_warning_callback(impl->ctx, mupdf_message_cb, &impl->log);
    fz_set_error_callback(impl->ctx, mupdf_message_cb, &impl->log);
    fz_register_document_handlers(impl->ctx);

    // 注意：fz_try 块内不能 return（会跳过 MuPDF 错误栈清理，Debug 库会断言）。
    std::string caught;
    fz_stream* stream = nullptr;
    fz_try(impl->ctx) {
        stream = fz_open_file_w(impl->ctx, path.c_str());
    }
    fz_catch(impl->ctx) {
        caught = fz_caught_message(impl->ctx);
    }
    if (stream == nullptr) {
        error = EngineError{OFDIUM_ERR_IO, "cannot open PDF file: " + caught};
        return nullptr;
    }

    fz_document* doc = nullptr;
    fz_try(impl->ctx) {
        doc = fz_open_document_with_stream(impl->ctx, "application/pdf", stream);
    }
    fz_always(impl->ctx) {
        fz_drop_stream(impl->ctx, stream);
    }
    fz_catch(impl->ctx) {
        caught = fz_caught_message(impl->ctx);
    }
    if (doc == nullptr) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot parse PDF document: " + caught};
        return nullptr;
    }
    impl->doc = doc;

    // 加密标志：只要 PDF trailer 有 /Encrypt 即为 true（owner 口令无密码打开也算）。
    bool encrypted = false;
    fz_try(impl->ctx) {
        pdf_document* pdf = pdf_specifics(impl->ctx, impl->doc);
        if (pdf != nullptr) {
            pdf_obj* trailer = pdf_trailer(impl->ctx, pdf);
            pdf_obj* enc = pdf_dict_gets(impl->ctx, trailer, "Encrypt");
            encrypted = (enc != nullptr);
        }
    }
    fz_catch(impl->ctx) {
        encrypted = false;
    }

    if (fz_needs_password(impl->ctx, impl->doc)) {
        if (!has_password) {
            error = EngineError{OFDIUM_ERR_PASSWORD_REQUIRED, "PDF is encrypted and requires a password"};
            return nullptr;
        }
        int ok = 0;
        fz_try(impl->ctx) {
            ok = fz_authenticate_password(impl->ctx, impl->doc, password.c_str());
        }
        fz_catch(impl->ctx) {
            caught = fz_caught_message(impl->ctx);
            ok = 0;
        }
        if (!ok) {
            error = EngineError{OFDIUM_ERR_WRONG_PASSWORD, "PDF password is incorrect"};
            return nullptr;
        }
    }

    int pages = 0;
    caught.clear();
    fz_try(impl->ctx) {
        pages = fz_count_pages(impl->ctx, impl->doc);
    }
    fz_catch(impl->ctx) {
        caught = fz_caught_message(impl->ctx);
    }
    if (pages <= 0) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF,
                            caught.empty() ? "PDF has no pages" : "cannot count PDF pages: " + caught};
        return nullptr;
    }
    impl->info.page_count = pages;
    impl->info.encrypted = encrypted;
    impl->log.collect = false;
    return std::unique_ptr<Document>(new Document(std::move(impl)));
}

namespace {

std::string lookup_meta_string(fz_context* ctx, fz_document* doc, const char* key)
{
    std::vector<char> buf(2048, 0);
    int needed = -1;
    bool ok = false;
    fz_try(ctx) {
        needed = fz_lookup_metadata(ctx, doc, key, buf.data(), static_cast<int>(buf.size()));
        ok = needed >= 0;
    }
    fz_catch(ctx) {
        ok = false;
    }
    if (!ok || needed <= 0) return {};
    if (static_cast<size_t>(needed) >= buf.size()) {
        buf.assign(static_cast<size_t>(needed) + 1, 0);
        ok = false;
        fz_try(ctx) {
            needed = fz_lookup_metadata(ctx, doc, key, buf.data(), static_cast<int>(buf.size()));
            ok = needed >= 0;
        }
        fz_catch(ctx) {
            ok = false;
        }
        if (!ok) return {};
    }
    size_t len = 0;
    while (len < buf.size() && buf[len] != '\0') ++len;
    return std::string(buf.data(), len);
}

void append_outline_nodes(fz_context* ctx, fz_document* doc, int page_count, const fz_outline* node,
                          std::vector<model::OutlineNode>& out, int depth)
{
    if (depth > 32) return;
    int count = 0;
    for (const fz_outline* cur = node; cur != nullptr && count < 20000; cur = cur->next, ++count) {
        model::OutlineNode item;
        item.title = cur->title != nullptr ? cur->title : "";
        const std::string uri = cur->uri != nullptr ? cur->uri : "";
        if (cur->page.page >= 0 && cur->page.page < page_count) {
            item.has_goto = true;
            item.target_page = cur->page.page;
        }
        else if (!uri.empty()) {
            if (uri[0] == '#') {
                fz_location loc{-1, -1};
                float x = 0.0f;
                float y = 0.0f;
                fz_try(ctx) {
                    loc = fz_resolve_link(ctx, doc, uri.c_str(), &x, &y);
                }
                fz_catch(ctx) {
                    loc.page = -1;
                }
                if (loc.page >= 0 && loc.page < page_count) {
                    item.has_goto = true;
                    item.target_page = loc.page;
                }
            }
            else {
                item.has_uri = true;
                item.uri = uri;
            }
        }
        if (cur->down != nullptr) {
            append_outline_nodes(ctx, doc, page_count, cur->down, item.children, depth + 1);
        }
        // 保留有动作的节点；无动作但有子节点的分组标题也保留。
        if (item.has_goto || item.has_uri || !item.children.empty()) {
            out.push_back(std::move(item));
        }
    }
}

}  // namespace

model::DocumentMetadata Document::metadata() const
{
    model::DocumentMetadata md;
    fz_context* ctx = impl_->ctx;
    md.title = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_TITLE);
    md.author = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_AUTHOR);
    md.subject = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_SUBJECT);
    md.keywords = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_KEYWORDS);
    md.creator = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_CREATOR);
    md.creation_date = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_CREATIONDATE);
    md.mod_date = lookup_meta_string(ctx, impl_->doc, FZ_META_INFO_MODIFICATIONDATE);
    return md;
}

std::vector<std::string> Document::take_mupdf_messages()
{
    impl_->log.collect = false;
    std::vector<std::string> out = std::move(impl_->log.messages);
    impl_->log.messages.clear();
    return out;
}

std::vector<model::OutlineNode> Document::outline() const
{
    std::vector<model::OutlineNode> out;
    fz_context* ctx = impl_->ctx;
    fz_outline* root = nullptr;
    fz_try(ctx) {
        root = fz_load_outline(ctx, impl_->doc);
    }
    fz_catch(ctx) {
        root = nullptr;
    }
    if (root != nullptr) {
        append_outline_nodes(ctx, impl_->doc, impl_->info.page_count, root, out, 0);
    }
    fz_drop_outline(ctx, root);
    return out;
}

bool Document::page_box_pt(int page_index, double box[4], EngineError& error) const
{
    PageGuard guard{impl_->ctx};
    std::string msg;
    if (!load_page(impl_->ctx, impl_->doc, page_index, guard, msg)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot load page: " + msg};
        return false;
    }
    fz_rect r{};
    std::string caught;
    fz_try(impl_->ctx) {
        r = fz_bound_page(impl_->ctx, guard.page);
    }
    fz_catch(impl_->ctx) {
        caught = fz_caught_message(impl_->ctx);
    }
    if (!caught.empty()) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot bound page: " + caught};
        return false;
    }
    const double w = static_cast<double>(r.x1) - static_cast<double>(r.x0);
    const double h = static_cast<double>(r.y1) - static_cast<double>(r.y0);
    if (!(w > 0.0) || !(h > 0.0) || !std::isfinite(w) || !std::isfinite(h)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "page has invalid dimensions"};
        return false;
    }
    box[0] = r.x0;
    box[1] = r.y0;
    box[2] = r.x1;
    box[3] = r.y1;
    return true;
}

bool Document::capture_page(int page_index, model::PageIR& out, EngineError& error,
                            ofdium_font_policy font_policy, uint32_t max_ops_per_page) const
{
    PageGuard guard{impl_->ctx};
    std::string msg;
    if (!load_page(impl_->ctx, impl_->doc, page_index, guard, msg)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot load page: " + msg};
        return false;
    }
    if (!detail::capture_page_impl(impl_->ctx, guard.page, out, msg, font_policy, max_ops_per_page,
                                   impl_->cache)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot capture page: " + msg};
        return false;
    }
    return true;
}

bool Document::render_page(int page_index, int dpi, ofdium_raster_format format, int jpeg_quality,
                           model::RenderedImage& out, EngineError& error) const
{
    PageGuard guard{impl_->ctx};
    std::string msg;
    if (!load_page(impl_->ctx, impl_->doc, page_index, guard, msg)) {
        error = EngineError{OFDIUM_ERR_OPEN_PDF, "cannot load page: " + msg};
        return false;
    }
    fz_context* ctx = impl_->ctx;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_buffer* buf = nullptr;
    std::string caught;
    int w = 0;
    int h = 0;
    bool ok = false;
    fz_try(ctx) {
        const fz_rect bounds = fz_bound_page(ctx, guard.page);
        const float zoom = static_cast<float>(dpi) / 72.0f;
        const fz_matrix ctm = fz_scale(zoom, zoom);
        const fz_irect bbox = fz_round_rect(fz_transform_rect(bounds, ctm));
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), bbox, nullptr, 0);
        fz_clear_pixmap_with_value(ctx, pix, 255);
        dev = fz_new_draw_device(ctx, ctm, pix);
        fz_run_page(ctx, guard.page, dev, fz_identity, nullptr);
        fz_close_device(ctx, dev);
        fz_drop_device(ctx, dev);
        dev = nullptr;
        if (format == OFDIUM_RASTER_JPEG) {
            buf = fz_new_buffer_from_pixmap_as_jpeg(ctx, pix, fz_default_color_params, jpeg_quality, 0);
        }
        else {
            buf = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        }
        w = pix->w;
        h = pix->h;
        unsigned char* data = nullptr;
        const size_t len = fz_buffer_storage(ctx, buf, &data);
        if (data != nullptr && len > 0) {
            out.bytes.assign(data, data + len);
            out.format = (format == OFDIUM_RASTER_JPEG) ? "jpg" : "png";
            out.width = w;
            out.height = h;
            ok = true;
        }
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, buf);
        fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, pix);
    }
    fz_catch(ctx) {
        caught = fz_caught_message(ctx);
    }
    if (!ok) {
        error = EngineError{OFDIUM_ERR_INTERNAL,
                            caught.empty() ? "page render produced empty image" : "page render failed: " + caught};
        return false;
    }
    return true;
}

namespace {

uint16_t rd16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t rd32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void wr16(std::vector<uint8_t>& out, size_t pos, uint16_t v)
{
    out[pos] = static_cast<uint8_t>((v >> 8) & 0xFF);
    out[pos + 1] = static_cast<uint8_t>(v & 0xFF);
}

void wr32(std::vector<uint8_t>& out, size_t pos, uint32_t v)
{
    out[pos] = static_cast<uint8_t>((v >> 24) & 0xFF);
    out[pos + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    out[pos + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    out[pos + 3] = static_cast<uint8_t>(v & 0xFF);
}

uint32_t tag(const char (&s)[5])
{
    return (static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(s[3]));
}

uint32_t checksum_be(const uint8_t* data, size_t len)
{
    uint32_t sum = 0;
    size_t words = (len + 3) / 4;
    for (size_t i = 0; i < words; ++i) {
        uint32_t word = 0;
        for (size_t k = 0; k < 4; ++k) {
            const size_t pos = i * 4 + k;
            word = (word << 8) | (pos < len ? data[pos] : 0);
        }
        sum += word;
    }
    return sum;
}

struct SfntTable {
    uint32_t tag = 0;
    std::vector<uint8_t> data;
};

bool parse_sfnt(const std::vector<uint8_t>& in, uint32_t& magic, std::vector<SfntTable>& tables)
{
    tables.clear();
    if (in.size() < 12) return false;
    magic = rd32(in.data());
    const uint16_t num_tables = rd16(in.data() + 4);
    if (num_tables == 0 || 12 + static_cast<size_t>(num_tables) * 16 > in.size()) return false;
    tables.reserve(num_tables);
    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* rec = in.data() + 12 + static_cast<size_t>(i) * 16;
        const uint32_t t = rd32(rec);
        const uint32_t off = rd32(rec + 8);
        const uint32_t len = rd32(rec + 12);
        if (off > in.size() || len > in.size() - off) return false;
        SfntTable table;
        table.tag = t;
        table.data.assign(in.begin() + off, in.begin() + off + len);
        tables.push_back(std::move(table));
    }
    return true;
}

SfntTable* find_table(std::vector<SfntTable>& tables, uint32_t t)
{
    for (SfntTable& table : tables) {
        if (table.tag == t) return &table;
    }
    return nullptr;
}

// 按 OpenType 规则写出 SFNT：表按 tag 升序、4 字节对齐、重算表校验和与 head.checkSumAdjustment。
std::vector<uint8_t> build_sfnt(uint32_t magic, std::vector<SfntTable> tables)
{
    std::sort(tables.begin(), tables.end(),
              [](const SfntTable& a, const SfntTable& b) { return a.tag < b.tag; });
    const uint16_t num_tables = static_cast<uint16_t>(tables.size());
    size_t total = 12 + static_cast<size_t>(num_tables) * 16;
    for (const SfntTable& table : tables) {
        total = (total + 3) & ~static_cast<size_t>(3);
        total += (table.data.size() + 3) & ~static_cast<size_t>(3);
    }
    std::vector<uint8_t> out(total, 0);
    wr32(out, 0, magic);
    wr16(out, 4, num_tables);
    uint16_t entry_selector = 0;
    while ((1u << (entry_selector + 1)) <= num_tables) ++entry_selector;
    const uint16_t search_range = static_cast<uint16_t>((1u << entry_selector) * 16u);
    wr16(out, 6, search_range);
    wr16(out, 8, entry_selector);
    wr16(out, 10, static_cast<uint16_t>(num_tables * 16u - search_range));

    size_t data_pos = 12 + static_cast<size_t>(num_tables) * 16;
    size_t head_off = 0;
    for (uint16_t i = 0; i < num_tables; ++i) {
        SfntTable& table = tables[i];
        data_pos = (data_pos + 3) & ~static_cast<size_t>(3);
        if (table.tag == tag("head") && table.data.size() >= 12) {
            // checkSumAdjustment 必须置零后再计算表校验和与整文件校验和。
            std::fill(table.data.begin() + 8, table.data.begin() + 12, 0);
            head_off = data_pos;
        }
        std::memcpy(out.data() + data_pos, table.data.data(), table.data.size());
        const uint32_t sum = checksum_be(out.data() + data_pos, table.data.size());
        const size_t rec = 12 + static_cast<size_t>(i) * 16;
        wr32(out, rec, table.tag);
        wr32(out, rec + 4, sum);
        wr32(out, rec + 8, static_cast<uint32_t>(data_pos));
        wr32(out, rec + 12, static_cast<uint32_t>(table.data.size()));
        data_pos += (table.data.size() + 3) & ~static_cast<size_t>(3);
    }
    if (head_off != 0) {
        const uint32_t total_sum = checksum_be(out.data(), out.size());
        wr32(out, head_off + 8, 0xB1B0AFBAU - total_sum);
    }
    return out;
}

// TrueType 子集化：保持 numGlyphs/loca 槽位与字形 ID 不变，未用字形清空。
// 这样 cmap、TextCode 的 Unicode 映射与 CGTransform 的 GID 都保持有效。
bool subset_ttf_keep_gids(const std::vector<uint8_t>& in, const std::vector<int>& gids,
                          std::vector<uint8_t>& out, std::string& error)
{
    uint32_t magic = 0;
    std::vector<SfntTable> tables;
    if (!parse_sfnt(in, magic, tables)) {
        error = "invalid sfnt directory";
        return false;
    }
    SfntTable* head = find_table(tables, tag("head"));
    SfntTable* maxp = find_table(tables, tag("maxp"));
    SfntTable* loca = find_table(tables, tag("loca"));
    SfntTable* glyf = find_table(tables, tag("glyf"));
    if (head == nullptr || head->data.size() < 54 || maxp == nullptr || maxp->data.size() < 6 ||
        loca == nullptr || glyf == nullptr) {
        error = "missing required TrueType tables";
        return false;
    }
    const uint16_t num_glyphs = rd16(maxp->data.data() + 4);
    if (num_glyphs == 0) {
        error = "font has no glyphs";
        return false;
    }
    const uint16_t loca_format = rd16(head->data.data() + 50);
    if (loca_format != 0 && loca_format != 1) {
        error = "unsupported loca format";
        return false;
    }
    const size_t entry_bytes = loca_format == 0 ? 2 : 4;
    if (loca->data.size() < (static_cast<size_t>(num_glyphs) + 1) * entry_bytes) {
        error = "truncated loca table";
        return false;
    }
    std::vector<uint32_t> old_off(static_cast<size_t>(num_glyphs) + 1);
    for (size_t i = 0; i <= num_glyphs; ++i) {
        old_off[i] = loca_format == 0 ? static_cast<uint32_t>(rd16(loca->data.data() + i * 2)) * 2u
                                      : rd32(loca->data.data() + i * 4);
    }
    for (size_t i = 0; i <= num_glyphs; ++i) {
        if (old_off[i] > glyf->data.size()) {
            error = "loca offset out of range";
            return false;
        }
        if (i > 0 && old_off[i] < old_off[i - 1]) {
            error = "loca offsets not monotonic";
            return false;
        }
    }

    std::vector<uint8_t> used(num_glyphs, 0);
    auto glyph_len = [&](int gid) -> uint32_t {
        if (gid < 0 || gid >= num_glyphs) return 0;
        return old_off[static_cast<size_t>(gid) + 1] - old_off[static_cast<size_t>(gid)];
    };
    std::vector<int> stack;
    used[0] = 1;
    stack.push_back(0);
    for (int gid : gids) {
        if (gid >= 0 && gid < num_glyphs && !used[static_cast<size_t>(gid)]) {
            used[static_cast<size_t>(gid)] = 1;
            stack.push_back(gid);
        }
    }
    // 复合字形递归包含组件字形。
    while (!stack.empty()) {
        const int gid = stack.back();
        stack.pop_back();
        const uint32_t start = old_off[static_cast<size_t>(gid)];
        const uint32_t len = glyph_len(gid);
        if (len < 10) continue;
        const uint8_t* g = glyf->data.data() + start;
        const int16_t contours = static_cast<int16_t>(rd16(g));
        if (contours >= 0) continue;
        size_t pos = 10;
        while (pos + 4 <= len) {
            const uint16_t flags = rd16(g + pos);
            const uint16_t comp = rd16(g + pos + 2);
            pos += 4;
            pos += (flags & 0x0001u) ? 4u : 2u;
            if (flags & 0x0008u) pos += 2;
            else if (flags & 0x0040u) pos += 4;
            else if (flags & 0x0080u) pos += 8;
            if (comp < num_glyphs && !used[comp]) {
                used[comp] = 1;
                stack.push_back(comp);
            }
            if (!(flags & 0x0020u)) break;
        }
    }

    std::vector<uint8_t> new_glyf;
    new_glyf.reserve(glyf->data.size() / 4 + 16);
    std::vector<uint32_t> new_off(static_cast<size_t>(num_glyphs) + 1, 0);
    for (size_t i = 0; i < num_glyphs; ++i) {
        new_off[i] = static_cast<uint32_t>(new_glyf.size());
        if (!used[i]) continue;
        const uint32_t start = old_off[i];
        const uint32_t len = old_off[i + 1] - start;
        if (len == 0) continue;
        new_glyf.insert(new_glyf.end(), glyf->data.begin() + start, glyf->data.begin() + start + len);
        while ((new_glyf.size() & 3u) != 0) new_glyf.push_back(0);
    }
    new_off[num_glyphs] = static_cast<uint32_t>(new_glyf.size());

    std::vector<uint8_t> new_loca(static_cast<size_t>(num_glyphs + 1) * 4, 0);
    for (size_t i = 0; i <= num_glyphs; ++i) wr32(new_loca, i * 4, new_off[i]);
    glyf->data = std::move(new_glyf);
    loca->data = std::move(new_loca);
    wr16(head->data, 50, 1);  // indexToLocFormat = long

    out = build_sfnt(magic, std::move(tables));
    return true;
}

// ---------- CFF（OpenType/CFF）子集化 ----------

struct CffIndex {
    uint16_t count = 0;
    size_t offset = 0;
    size_t end = 0;
    std::vector<size_t> offsets;  // count+1，相对数据区起点（含 -1 修正后的绝对偏移）
};

bool parse_cff_index(const std::vector<uint8_t>& d, size_t pos, CffIndex& out)
{
    out = CffIndex{};
    if (pos + 2 > d.size()) return false;
    out.count = rd16(d.data() + pos);
    pos += 2;
    out.offset = pos;
    if (out.count == 0) {
        out.end = pos;
        return true;
    }
    if (pos >= d.size()) return false;
    const uint8_t off_size = d[pos++];
    if (off_size < 1 || off_size > 4) return false;
    if (pos + static_cast<size_t>(out.count + 1) * off_size > d.size()) return false;
    out.offsets.resize(static_cast<size_t>(out.count) + 1);
    for (size_t i = 0; i <= out.count; ++i) {
        uint32_t v = 0;
        for (uint8_t k = 0; k < off_size; ++k) v = (v << 8) | d[pos + i * off_size + k];
        if (v == 0) return false;
        out.offsets[i] = static_cast<size_t>(v) - 1;  // 相对数据区起点
    }
    const size_t data_start = pos + static_cast<size_t>(out.count + 1) * off_size;
    if (data_start + out.offsets.back() > d.size()) return false;
    // 统一转成绝对偏移便于取项。
    for (size_t& o : out.offsets) o += data_start;
    out.end = out.offsets.back();
    return true;
}

// CFF DICT：保留原始操作数编码，仅改写需要调整的绝对偏移字段（统一写成 5 字节 int32，
// 使重建后的 DICT 长度与具体偏移值无关，便于先布局再回填）。
struct CffDictEntry {
    int op = -1;
    std::vector<std::vector<uint8_t>> operands;
    std::vector<int32_t> values;
    std::vector<bool> is_int;
};

bool parse_cff_dict_entries(const std::vector<uint8_t>& d, size_t begin, size_t end,
                            std::vector<CffDictEntry>& out)
{
    out.clear();
    CffDictEntry current;
    size_t i = begin;
    while (i < end) {
        const size_t start = i;
        const uint8_t b = d[i++];
        if (b <= 21) {
            int op = b;
            if (b == 12) {
                if (i >= end) return false;
                op = 1200 + d[i++];
            }
            current.op = op;
            out.push_back(std::move(current));
            current = CffDictEntry{};
            continue;
        }
        int32_t value = 0;
        bool is_int = true;
        if (b == 28) {
            if (i + 2 > end) return false;
            value = static_cast<int16_t>(rd16(d.data() + i));
            i += 2;
        }
        else if (b == 29) {
            if (i + 4 > end) return false;
            value = static_cast<int32_t>(rd32(d.data() + i));
            i += 4;
        }
        else if (b == 30) {
            // real number nibble 串直到 0xF；不解析数值（原样复制）。
            is_int = false;
            bool done = false;
            while (i < end && !done) {
                const uint8_t n = d[i++];
                done = ((n & 0x0F) == 0x0F) || ((n >> 4) == 0x0F);
            }
            if (!done) return false;
        }
        else if (b >= 32 && b <= 246) {
            value = static_cast<int32_t>(b) - 139;
        }
        else if (b >= 247 && b <= 250) {
            if (i >= end) return false;
            value = (static_cast<int32_t>(b) - 247) * 256 + d[i++] + 108;
        }
        else if (b >= 251 && b <= 254) {
            if (i >= end) return false;
            value = -(static_cast<int32_t>(b) - 251) * 256 - d[i++] - 108;
        }
        else {
            return false;
        }
        current.operands.emplace_back(d.begin() + start, d.begin() + i);
        current.values.push_back(value);
        current.is_int.push_back(is_int);
    }
    return current.op < 0;
}

void append_cff_int_fixed(std::vector<uint8_t>& out, int32_t v)
{
    out.push_back(29);
    const uint32_t u = static_cast<uint32_t>(v);
    out.push_back(static_cast<uint8_t>((u >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((u >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(u & 0xFF));
}

void append_cff_int(std::vector<uint8_t>& out, int32_t v)
{
    if (v >= -107 && v <= 107) {
        out.push_back(static_cast<uint8_t>(v + 139));
    }
    else if (v >= 108 && v <= 1131) {
        const int u = v - 108;
        out.push_back(static_cast<uint8_t>(247 + (u >> 8)));
        out.push_back(static_cast<uint8_t>(u & 0xFF));
    }
    else if (v >= -1131 && v <= -108) {
        const int u = -v - 108;
        out.push_back(static_cast<uint8_t>(251 + (u >> 8)));
        out.push_back(static_cast<uint8_t>(u & 0xFF));
    }
    else if (v >= -32768 && v <= 32767) {
        out.push_back(28);
        out.push_back(static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFF));
    }
    else {
        append_cff_int_fixed(out, v);
    }
}

void append_cff_op(std::vector<uint8_t>& out, int op)
{
    if (op >= 1200) {
        out.push_back(12);
        out.push_back(static_cast<uint8_t>(op - 1200));
    }
    else {
        out.push_back(static_cast<uint8_t>(op));
    }
}

// patches: op -> 新整数（单操作数偏移类算子，或 Private 的偏移操作数）。
// 单操作数算子：15 charset / 16 encoding / 17 charstrings / 1236 FDArray / 1237 FDSelect。
// Private(18)：保留原 size 操作数，仅替换第二个操作数（偏移）为固定 5 字节。
std::vector<uint8_t> encode_cff_dict(const std::vector<CffDictEntry>& entries,
                                     const std::map<int, int>& patches, bool private_patch, int private_offset = 0)
{
    std::vector<uint8_t> out;
    for (const CffDictEntry& e : entries) {
        const auto patch = patches.find(e.op);
        if (patch != patches.end() && e.op != 18) {
            append_cff_int_fixed(out, patch->second);
            append_cff_op(out, e.op);
            continue;
        }
        if (e.op == 18 && private_patch && e.operands.size() == 2) {
            out.insert(out.end(), e.operands[0].begin(), e.operands[0].end());
            append_cff_int_fixed(out, private_offset);
            append_cff_op(out, e.op);
            continue;
        }
        for (const auto& token : e.operands) out.insert(out.end(), token.begin(), token.end());
        append_cff_op(out, e.op);
    }
    return out;
}

std::vector<uint8_t> build_cff_index(const std::vector<std::vector<uint8_t>>& items)
{
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((items.size() >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(items.size() & 0xFF));
    if (items.empty()) return out;
    size_t data_size = 0;
    for (const auto& item : items) data_size += item.size();
    const size_t max_offset = data_size + 1;
    uint8_t off_size = 1;
    while (off_size < 4 && max_offset >= (size_t(1) << (8 * off_size))) ++off_size;
    out.push_back(off_size);
    size_t running = 1;
    auto put_off = [&](size_t v) {
        for (int k = static_cast<int>(off_size) - 1; k >= 0; --k) {
            out.push_back(static_cast<uint8_t>((v >> (8 * k)) & 0xFF));
        }
    };
    put_off(running);
    for (const auto& item : items) {
        running += item.size();
        put_off(running);
    }
    for (const auto& item : items) out.insert(out.end(), item.begin(), item.end());
    return out;
}

bool cff_index_span(const std::vector<uint8_t>& d, size_t pos, CffIndex& idx, std::string& error)
{
    // parse_cff_index 复用；失败时仅记录错误文本。
    if (!parse_cff_index(d, pos, idx)) {
        error = "cannot parse CFF INDEX";
        return false;
    }
    return true;
}

bool subset_cff_table(const std::vector<uint8_t>& cff, const std::vector<int>& gids,
                      std::vector<uint8_t>& out_cff, std::string& error)
{
    if (cff.size() < 4) {
        error = "CFF table too small";
        return false;
    }
    const size_t hdr_size = cff[2];
    const uint8_t major = cff[0];
    if (hdr_size < 4 || hdr_size > cff.size()) {
        error = "invalid CFF header size";
        return false;
    }
    if (major != 1) {
        error = "unsupported CFF major version";
        return false;
    }
    CffIndex name_index;
    CffIndex top_index;
    if (!cff_index_span(cff, hdr_size, name_index, error) ||
        !cff_index_span(cff, name_index.end, top_index, error) || top_index.count == 0) {
        error = "cannot parse CFF indexes";
        return false;
    }
    CffIndex string_index;
    if (!cff_index_span(cff, top_index.end, string_index, error)) return false;
    CffIndex global_index;
    if (!cff_index_span(cff, string_index.end, global_index, error)) return false;

    const size_t top_begin = top_index.offsets[0];
    const size_t top_end = top_index.offsets[1];
    std::vector<CffDictEntry> top_entries;
    if (!parse_cff_dict_entries(cff, top_begin, top_end, top_entries)) {
        error = "invalid CFF top dict";
        return false;
    }
    int charset_off = 0;
    int encoding_off = 0;
    int charstrings_off = 0;
    int fdarray_off = 0;
    int fdselect_off = 0;
    int priv_size = 0;
    int priv_off = 0;
    bool has_private = false;
    bool is_cid = false;
    for (const CffDictEntry& e : top_entries) {
        if (e.values.empty()) continue;
        if (e.op == 15) charset_off = e.values[0];
        else if (e.op == 16) encoding_off = e.values[0];
        else if (e.op == 17) charstrings_off = e.values[0];
        else if (e.op == 18 && e.values.size() >= 2) {
            priv_size = e.values[0];
            priv_off = e.values[1];
            has_private = true;
        }
        else if (e.op == 1236) fdarray_off = e.values[0];
        else if (e.op == 1237) fdselect_off = e.values[0];
        else if (e.op == 1230) is_cid = true;
    }
    if (charstrings_off <= 0 || static_cast<size_t>(charstrings_off) >= cff.size()) {
        error = "CFF charstrings offset invalid";
        return false;
    }
    CffIndex charstrings;
    if (!cff_index_span(cff, static_cast<size_t>(charstrings_off), charstrings, error)) return false;
    const uint16_t num_glyphs = charstrings.count;
    if (num_glyphs == 0) {
        error = "CFF has no glyphs";
        return false;
    }
    std::vector<bool> keep(num_glyphs, 0);
    keep[0] = 1;
    for (int gid : gids) {
        if (gid >= 0 && gid < num_glyphs) keep[static_cast<size_t>(gid)] = 1;
    }
    // 重建 CharStrings INDEX：保留 GID 槽位数量不变，未用 CharString 写 endchar(0x0E)。
    std::vector<std::vector<uint8_t>> new_charstrings;
    new_charstrings.reserve(num_glyphs);
    for (uint16_t gid = 0; gid < num_glyphs; ++gid) {
        const size_t a = charstrings.offsets[gid];
        const size_t b = charstrings.offsets[static_cast<size_t>(gid) + 1];
        if (keep[gid]) {
            new_charstrings.emplace_back(cff.begin() + a, cff.begin() + b);
        }
        else {
            new_charstrings.push_back(std::vector<uint8_t>{0x0E});
        }
    }
    std::vector<uint8_t> charstrings_bytes = build_cff_index(new_charstrings);

    // 复制自定义 Encoding（若非预定义 0/1/2）。
    std::vector<uint8_t> encoding_bytes;
    size_t encoding_len = 0;
    if (encoding_off > 2) {
        if (static_cast<size_t>(encoding_off) >= cff.size()) {
            error = "invalid CFF encoding offset";
            return false;
        }
        size_t pos = static_cast<size_t>(encoding_off);
        const uint8_t fmt = cff[pos++];
        if (fmt & 0x80) {
            if (pos + 1 + (fmt & 0x7F) * 2 > cff.size()) {
                error = "truncated CFF encoding";
                return false;
            }
            pos += 1 + static_cast<size_t>(fmt & 0x7F) * 2;
        }
        else {
            if (pos + 1 > cff.size()) {
                error = "truncated CFF encoding";
                return false;
            }
            const uint8_t n_codes = cff[pos++];
            if (pos + n_codes > cff.size()) {
                error = "truncated CFF encoding";
                return false;
            }
            pos += n_codes;
        }
        if (pos >= cff.size()) {
            error = "truncated CFF encoding supplement";
            return false;
        }
        const uint8_t n_sups = cff[pos++];
        if (pos + static_cast<size_t>(n_sups) * 3 > cff.size()) {
            error = "truncated CFF encoding supplement";
            return false;
        }
        pos += static_cast<size_t>(n_sups) * 3;
        encoding_len = pos - static_cast<size_t>(encoding_off);
        encoding_bytes.assign(cff.begin() + encoding_off, cff.begin() + pos);
    }

    // 复制自定义 Charset（保持 GID->CID 映射不变）。
    std::vector<uint8_t> charset_bytes;
    size_t charset_len = 0;
    if (charset_off > 2) {
        if (static_cast<size_t>(charset_off) >= cff.size()) {
            error = "invalid CFF charset offset";
            return false;
        }
        size_t pos = static_cast<size_t>(charset_off);
        const uint8_t fmt = cff[pos++];
        uint32_t gid = 1;
        if (fmt == 0) {
            if (pos + static_cast<size_t>(num_glyphs - 1) * 2 > cff.size()) {
                error = "truncated CFF charset";
                return false;
            }
            pos += static_cast<size_t>(num_glyphs - 1) * 2;
        }
        else if (fmt == 1 || fmt == 2) {
            while (gid < num_glyphs) {
                const size_t need = fmt == 1 ? 3 : 4;
                if (pos + need > cff.size()) {
                    error = "truncated CFF charset";
                    return false;
                }
                const uint32_t n_left = fmt == 1 ? cff[pos + 2] : rd16(cff.data() + pos + 2);
                pos += need;
                gid += n_left + 1;
            }
        }
        else {
            error = "unsupported CFF charset format";
            return false;
        }
        charset_len = pos - static_cast<size_t>(charset_off);
        charset_bytes.assign(cff.begin() + charset_off, cff.begin() + pos);
    }

    // 复制 FDSelect（GID 槽位不变，故内容逐字节保持）。
    std::vector<uint8_t> fdselect_bytes;
    size_t fdselect_len = 0;
    if (fdselect_off > 0) {
        if (static_cast<size_t>(fdselect_off) + 1 > cff.size()) {
            error = "invalid CFF FDSelect offset";
            return false;
        }
        const size_t start = static_cast<size_t>(fdselect_off);
        size_t pos = start;
        const uint8_t fmt = cff[pos++];
        if (fmt == 0) {
            if (pos + num_glyphs > cff.size()) {
                error = "truncated CFF FDSelect";
                return false;
            }
            pos += num_glyphs;
        }
        else if (fmt == 3) {
            if (pos + 2 > cff.size()) {
                error = "truncated CFF FDSelect";
                return false;
            }
            const uint16_t n_ranges = rd16(cff.data() + pos);
            pos += 2;
            if (pos + static_cast<size_t>(n_ranges) * 3 + 2 > cff.size()) {
                error = "truncated CFF FDSelect";
                return false;
            }
            pos += static_cast<size_t>(n_ranges) * 3 + 2;
        }
        else {
            error = "unsupported CFF FDSelect format";
            return false;
        }
        fdselect_len = pos - start;
        fdselect_bytes.assign(cff.begin() + start, cff.begin() + pos);
    }

    // 解析 FDArray（CID）或顶层 Private，提取各 Private 块（含 Local Subrs，保持相对偏移不变）。
    struct PrivateBlock {
        int size = 0;
        int offset = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<PrivateBlock> private_blocks;
    std::vector<std::vector<CffDictEntry>> font_dicts;
    if (is_cid) {
        if (fdarray_off <= 0 || static_cast<size_t>(fdarray_off) >= cff.size()) {
            error = "invalid CFF FDArray offset";
            return false;
        }
        CffIndex fdarray_index;
        if (!cff_index_span(cff, static_cast<size_t>(fdarray_off), fdarray_index, error)) return false;
        for (uint16_t i = 0; i < fdarray_index.count; ++i) {
            std::vector<CffDictEntry> entries;
            if (!parse_cff_dict_entries(cff, fdarray_index.offsets[i], fdarray_index.offsets[i + 1], entries)) {
                error = "invalid CFF FD font dict";
                return false;
            }
            PrivateBlock block;
            for (const CffDictEntry& e : entries) {
                if (e.op == 18 && e.values.size() >= 2) {
                    block.size = e.values[0];
                    block.offset = e.values[1];
                }
            }
            font_dicts.push_back(std::move(entries));
            private_blocks.push_back(std::move(block));
        }
    }
    else if (has_private) {
        PrivateBlock block;
        block.size = priv_size;
        block.offset = priv_off;
        private_blocks.push_back(std::move(block));
    }
    // 计算每个 Private 块连同其 Local Subrs INDEX 的原始字节范围。
    for (PrivateBlock& block : private_blocks) {
        if (block.offset <= 0 || block.size <= 0) continue;
        if (static_cast<size_t>(block.offset) + static_cast<size_t>(block.size) > cff.size()) {
            error = "invalid CFF Private DICT range";
            return false;
        }
        size_t block_end = static_cast<size_t>(block.offset) + static_cast<size_t>(block.size);
        std::vector<CffDictEntry> priv_entries;
        if (parse_cff_dict_entries(cff, static_cast<size_t>(block.offset), block_end, priv_entries)) {
            for (const CffDictEntry& e : priv_entries) {
                if (e.op == 19 && !e.values.empty() && e.values[0] > 0) {
                    const size_t subrs_pos = static_cast<size_t>(block.offset) + static_cast<size_t>(e.values[0]);
                    CffIndex subrs;
                    if (cff_index_span(cff, subrs_pos, subrs, error)) {
                        if (subrs.end > block_end) block_end = subrs.end;
                    }
                    break;
                }
            }
        }
        block.bytes.assign(cff.begin() + block.offset, cff.begin() + block_end);
    }

    // 先以占位偏移编码 Top DICT / FDArray 以得到固定长度（偏移字段固定 5 字节）。
    std::map<int, int> top_patches;
    top_patches[17] = 0;
    top_patches[1236] = 0;
    top_patches[1237] = 0;
    if (charset_off > 2) top_patches[15] = 0;
    if (encoding_off > 2) top_patches[16] = 0;
    const bool has_private_block = !private_blocks.empty() &&
                                   (private_blocks[0].size > 0 || !private_blocks[0].bytes.empty());
    const std::vector<uint8_t> top_dummy =
        encode_cff_dict(top_entries, top_patches, !is_cid && has_private_block, 0);
    std::vector<std::vector<uint8_t>> fd_dummy;
    if (is_cid) {
        const std::map<int, int> none;
        for (const auto& entries : font_dicts) {
            fd_dummy.push_back(encode_cff_dict(entries, none, true, 0));
        }
    }

    // 顺序布局：Header, Name, Top DICT, String, Global, Encoding, Charset, FDSelect,
    // CharStrings, FDArray, Private blocks。
    const std::vector<uint8_t> header_bytes(cff.begin(), cff.begin() + static_cast<ptrdiff_t>(hdr_size));
    const std::vector<uint8_t> name_bytes(cff.begin() + static_cast<ptrdiff_t>(hdr_size),
                                           cff.begin() + static_cast<ptrdiff_t>(name_index.end));
    const std::vector<uint8_t> string_bytes(cff.begin() + static_cast<ptrdiff_t>(top_index.end),
                                             cff.begin() + static_cast<ptrdiff_t>(string_index.end));
    const std::vector<uint8_t> global_bytes(cff.begin() + static_cast<ptrdiff_t>(string_index.end),
                                             cff.begin() + static_cast<ptrdiff_t>(global_index.end));
    const size_t top_dict_len = top_dummy.size();
    const auto index_size = [](size_t dict_len, size_t count) {
        const size_t total = dict_len + 1;
        const size_t off_size = total <= 0xFF ? 1 : (total <= 0xFFFF ? 2 : 4);
        return static_cast<size_t>(2 + 1 + (count + 1) * off_size) + dict_len;
    };
    size_t pos = header_bytes.size() + name_bytes.size() + index_size(top_dict_len, 1) +
                 string_bytes.size() + global_bytes.size();
    int new_encoding_off = encoding_off;
    if (encoding_off > 2) {
        new_encoding_off = static_cast<int>(pos);
        pos += encoding_bytes.size();
    }
    int new_charset_off = charset_off;
    if (charset_off > 2) {
        new_charset_off = static_cast<int>(pos);
        pos += charset_bytes.size();
    }
    int new_fdselect_off = fdselect_off;
    if (fdselect_off > 0) {
        new_fdselect_off = static_cast<int>(pos);
        pos += fdselect_bytes.size();
    }
    const int new_charstrings_off = static_cast<int>(pos);
    pos += charstrings_bytes.size();
    int new_fdarray_off = 0;
    size_t fdarray_len = 0;
    if (is_cid) {
        new_fdarray_off = static_cast<int>(pos);
        size_t sum = 0;
        for (const auto& d : fd_dummy) sum += d.size();
        fdarray_len = index_size(sum, fd_dummy.size());
        pos += fdarray_len;
    }
    std::vector<size_t> private_new_offsets(private_blocks.size(), 0);
    for (size_t i = 0; i < private_blocks.size(); ++i) {
        if (private_blocks[i].size > 0 || !private_blocks[i].bytes.empty()) {
            private_new_offsets[i] = pos;
            pos += private_blocks[i].bytes.size();
        }
    }

    // 回填 Top DICT 真实偏移（编码长度与占位版本一致，因为偏移均为固定 5 字节）。
    std::map<int, int> top_final;
    top_final[17] = new_charstrings_off;
    if (is_cid) {
        top_final[1236] = new_fdarray_off;
        top_final[1237] = new_fdselect_off;
    }
    if (charset_off > 2) top_final[15] = new_charset_off;
    if (encoding_off > 2) top_final[16] = new_encoding_off;
    const int private_off_for_top = (!is_cid && has_private_block) ? static_cast<int>(private_new_offsets[0]) : 0;
    std::vector<uint8_t> top_dict = encode_cff_dict(top_entries, top_final, !is_cid && has_private_block,
                                                    private_off_for_top);
    if (top_dict.size() != top_dict_len) {
        error = "internal CFF top dict length mismatch";
        return false;
    }
    std::vector<uint8_t> top_index_bytes = build_cff_index({top_dict});

    std::vector<uint8_t> fdarray_index_bytes;
    if (is_cid) {
        const std::map<int, int> none;
        std::vector<std::vector<uint8_t>> fd_items;
        fd_items.reserve(font_dicts.size());
        for (size_t i = 0; i < font_dicts.size(); ++i) {
            fd_items.push_back(encode_cff_dict(font_dicts[i], none, true,
                                               static_cast<int>(private_new_offsets[i])));
        }
        fdarray_index_bytes = build_cff_index(fd_items);
        if (fdarray_index_bytes.size() != fdarray_len) {
            error = "internal CFF FDArray length mismatch";
            return false;
        }
    }

    std::vector<uint8_t> out;
    out.reserve(pos);
    auto append = [&](const std::vector<uint8_t>& v) { out.insert(out.end(), v.begin(), v.end()); };
    append(header_bytes);
    append(name_bytes);
    append(top_index_bytes);
    append(string_bytes);
    append(global_bytes);
    append(encoding_bytes);
    append(charset_bytes);
    append(fdselect_bytes);
    append(charstrings_bytes);
    append(fdarray_index_bytes);
    for (const PrivateBlock& block : private_blocks) append(block.bytes);
    out_cff = std::move(out);
    return true;
}

bool subset_otf_cff(const std::vector<uint8_t>& in, const std::vector<int>& gids,
                    std::vector<uint8_t>& out, std::string& error)
{
    uint32_t magic = 0;
    std::vector<SfntTable> tables;
    if (!parse_sfnt(in, magic, tables)) {
        error = "invalid sfnt directory";
        return false;
    }
    SfntTable* cff = find_table(tables, tag("CFF "));
    if (cff == nullptr) {
        error = "OpenType font has no CFF table";
        return false;
    }
    std::vector<uint8_t> subset;
    if (!subset_cff_table(cff->data, gids, subset, error)) return false;
    cff->data = std::move(subset);
    out = build_sfnt(magic, std::move(tables));
    return true;
}

}  // namespace

bool subset_font_program(const model::EmbeddedFont& font, const std::vector<int>& gids,
                         std::vector<uint8_t>& out, std::string& error)
{
    out.clear();
    error.clear();
    if (font.bytes.size() < 12) {
        error = "font program too small";
        return false;
    }
    const uint32_t magic = rd32(font.bytes.data());
    bool ok = false;
    std::vector<uint8_t> candidate;
    if (magic == 0x4F54544FU) {
        ok = subset_otf_cff(font.bytes, gids, candidate, error);
    }
    else if (magic == 0x00010000U || std::memcmp(font.bytes.data(), "true", 4) == 0 ||
             std::memcmp(font.bytes.data(), "typ1", 4) == 0) {
        ok = subset_ttf_keep_gids(font.bytes, gids, candidate, error);
    }
    else {
        error = "unsupported font program format";
        return false;
    }
    if (!ok || candidate.empty()) return false;
    if (candidate.size() >= font.bytes.size()) {
        error = "subset is not smaller than original font";
        return false;
    }
    out = std::move(candidate);
    return true;
}

const char* mupdf_version()
{
    return FZ_VERSION;
}

}  // namespace ofdium::engine
