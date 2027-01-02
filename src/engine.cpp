#include "engine.h"
#include "capture_internal.h"
#include "fz_owner.h"
#include "p0_fault.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <new>
#include <utility>

namespace ofdium::engine {

namespace {

// 在 fz_catch 内把 MuPDF 异常文本复制到定长缓冲：snprintf 不分配、不抛 C++ 异常；
// 超出容量时保留尾部截断标记，保证诊断信息不静默丢失。
void copy_caught_message(fz_context* ctx, char* buf, size_t capacity) noexcept
{
    if (buf == nullptr || capacity == 0) return;
    buf[0] = '\0';
    const char* msg = fz_caught_message(ctx);
    if (msg == nullptr) return;
    const int written = std::snprintf(buf, capacity, "%s", msg);
    if (written < 0) {
        buf[0] = '\0';
        return;
    }
    if (static_cast<size_t>(written) >= capacity) {
        static constexpr char kSuffix[] = "...(truncated)";
        constexpr size_t kSuffixLen = sizeof(kSuffix) - 1;
        if (capacity > kSuffixLen + 1) {
            std::memcpy(buf + capacity - 1 - kSuffixLen, kSuffix, kSuffixLen);
            buf[capacity - 1] = '\0';
        }
    }
}

// MuPDF 错误采样：仅在 fz_catch 内调用，只写 POD，不分配、不抛（保持 longjmp 安全）。
struct CaughtMuPdfError {
    int code = FZ_ERROR_NONE;
    int sys_errno = 0;
    char message[512] = {};
};

void fill_caught(fz_context* ctx, CaughtMuPdfError& out) noexcept
{
    out.code = fz_caught(ctx);
    // fz_caught_errno 仅在 SYSTEM 错误下有效，其余类型强读属于未定义行为。
    out.sys_errno = (out.code == FZ_ERROR_SYSTEM) ? fz_caught_errno(ctx) : 0;
    copy_caught_message(ctx, out.message, sizeof(out.message));
}

const char* mupdf_error_type_name(int code) noexcept
{
    switch (code) {
        case FZ_ERROR_SYSTEM: return "system";
        case FZ_ERROR_LIBRARY: return "library";
        case FZ_ERROR_ARGUMENT: return "argument";
        case FZ_ERROR_LIMIT: return "limit";
        case FZ_ERROR_UNSUPPORTED: return "unsupported";
        case FZ_ERROR_FORMAT: return "format";
        case FZ_ERROR_SYNTAX: return "syntax";
        case FZ_ERROR_TRYLATER: return "try-later";
        case FZ_ERROR_ABORT: return "abort";
        case FZ_ERROR_GENERIC: return "generic";
        default: return "unknown";
    }
}

// 受限前缀匹配（忽略前导空白与 ASCII 大小写）：仅在缺少结构化错误码/errno 时用于区分 OOM，
// 避免把包含 "out of memory" 字样的路径或正文误判为分配失败。
bool starts_with_ascii_ci(const char* text, const char* prefix) noexcept
{
    if (text == nullptr || prefix == nullptr || *prefix == '\0') return false;
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') ++text;
    const auto lower = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    while (*prefix != '\0') {
        if (lower(*text) != lower(*prefix)) return false;
        ++text;
        ++prefix;
    }
    return true;
}

bool message_indicates_oom(const char* message) noexcept
{
    return starts_with_ascii_ci(message, "out of memory") || starts_with_ascii_ci(message, "cannot allocate") ||
           starts_with_ascii_ci(message, "failed to allocate") || starts_with_ascii_ci(message, "unable to allocate") ||
           starts_with_ascii_ci(message, "memory allocation") || starts_with_ascii_ci(message, "not enough memory");
}

// 生成可读的 MuPDF 错误细节："[MuPDF format] <message>"；在 fz_catch 之外调用，可分配。
std::string caught_detail(const CaughtMuPdfError& caught)
{
    std::string detail;
    if (caught.code != FZ_ERROR_NONE) {
        detail = "[MuPDF ";
        detail += mupdf_error_type_name(caught.code);
        if (caught.code == FZ_ERROR_SYSTEM && caught.sys_errno != 0) {
            detail += " errno=";
            detail += std::to_string(caught.sys_errno);
        }
        detail += "] ";
    }
    if (caught.message[0] != '\0') detail += caught.message;
    return detail;
}

}  // namespace

namespace detail {

ofdium::ofdium_error_code map_mupdf_error(int mupdf_error, int system_errno, const char* message,
                                          ofdium::ofdium_error_code fallback) noexcept
{
    // 结构化错误码/errno 始终优先；消息前缀提示只在二者都缺失时兜底：
    //  - SYSTEM + errno==ENOMEM → OOM；SYSTEM + 其他 errno → I/O；
    //  - SYSTEM + errno==0 时才用前缀提示区分 OOM 与 syscall I/O；
    //  - NONE（捕获层仅回传文本）时才用前缀提示识别 OOM，否则保持 fallback。
    switch (mupdf_error) {
        case FZ_ERROR_SYSTEM:
            if (system_errno == ENOMEM) return OFDIUM_ERR_OUT_OF_MEMORY;
            if (system_errno != 0) return OFDIUM_ERR_IO;
            return message_indicates_oom(message) ? OFDIUM_ERR_OUT_OF_MEMORY : OFDIUM_ERR_IO;
        case FZ_ERROR_FORMAT:
        case FZ_ERROR_SYNTAX:
            return OFDIUM_ERR_OPEN_PDF;
        case FZ_ERROR_LIMIT:
            return OFDIUM_ERR_BUDGET_EXCEEDED;
        case FZ_ERROR_UNSUPPORTED:
            return OFDIUM_ERR_UNSUPPORTED_INPUT;
        case FZ_ERROR_NONE:
            return message_indicates_oom(message) ? OFDIUM_ERR_OUT_OF_MEMORY : fallback;
        default:
            return fallback;
    }
}

namespace {

// 计算不超过 limit 的最长 UTF-8 字符边界前缀长度，避免截断切开多字节字符。
// 仅回退末尾最多 3 个 continuation 字节或 1 个不完整序列起始字节。
size_t utf8_safe_prefix_length(const char* s, size_t limit) noexcept
{
    size_t scan = limit;
    size_t cont = 0;
    while (scan > 0 && cont < 3 && (static_cast<unsigned char>(s[scan - 1]) & 0xC0u) == 0x80u) {
        --scan;
        ++cont;
    }
    if (scan == 0) return limit;
    const unsigned char lead = static_cast<unsigned char>(s[scan - 1]);
    size_t need = 1;
    if ((lead & 0xE0u) == 0xC0u) need = 2;
    else if ((lead & 0xF0u) == 0xE0u) need = 3;
    else if ((lead & 0xF8u) == 0xF0u) need = 4;
    if (need > 1 && limit - (scan - 1) < need) return scan - 1;
    return limit;
}

}  // namespace

// 注册到 MuPDF C 回调边界：绝不向 C 栈抛出 C++ 异常（分配失败降级为截断计数）。
void mupdf_message_cb(void* user, const char* message) noexcept
{
    auto bump = [](size_t& v) noexcept {
        if (v != std::numeric_limits<size_t>::max()) ++v;
    };
    if (user == nullptr || message == nullptr || *message == '\0') return;
    auto* log = static_cast<MupdfMessageLog*>(user);
    if (!log->collect) return;
    try {
        if (log->messages.size() >= MupdfMessageLog::kMaxMessages) {
            log->truncated = true;
            bump(log->dropped);
            return;
        }
        const size_t limit = MupdfMessageLog::kMaxMessageChars;
        size_t len = 0;
        while (len < limit && message[len] != '\0') ++len;
        const bool clipped = (len == limit && message[len] != '\0');
        // 单条超长截断时回退到 UTF-8 字符边界，避免产生半个多字节字符。
        if (clipped) len = utf8_safe_prefix_length(message, limit);
        log->messages.emplace_back(message, len);
        if (clipped) {
            log->truncated = true;
            bump(log->clipped);
        }
    }
    catch (...) {
        // 分配失败不能越过 MuPDF C 调用栈；仅记录截断计数，由 drain 生成诊断条目。
        log->truncated = true;
        bump(log->dropped);
    }
}

std::vector<std::string> drain_mupdf_messages(MupdfMessageLog& log)
{
    std::vector<std::string> out;
    out.swap(log.messages);
    const bool truncated = log.truncated;
    const size_t dropped = log.dropped;
    const size_t clipped = log.clipped;
    log.truncated = false;
    log.dropped = 0;
    log.clipped = 0;
    if (truncated) {
        out.push_back(std::string("MuPDF message log truncated: dropped=") + std::to_string(dropped) +
                      ", clipped=" + std::to_string(clipped));
    }
    return out;
}

}  // namespace detail

struct Document::Impl {
    fz_context* ctx = nullptr;
    fz_document* doc = nullptr;
    detail::CaptureCache* cache = nullptr;  // Phase A：文档级字体/替换字体缓存
    detail::MupdfMessageLog log;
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

using PageOwner = detail::FzOwner<fz_page, fz_drop_page>;

// 窄函数：仅在内部使用 fz_try/fz_catch 并返回原始指针；setjmp 与 FzOwner 分离。
// 失败时返回 nullptr，并在 caught 中写入 MuPDF 错误码/errno/文本（不分配、不抛）。
fz_page* load_page_raw(fz_context* ctx, fz_document* doc, int page_index, CaughtMuPdfError& caught)
{
    fz_page* page = nullptr;
    fz_var(page);
    caught = CaughtMuPdfError{};
    fz_try(ctx) {
        page = fz_load_page(ctx, doc, page_index);
    }
    fz_catch(ctx) {
        fill_caught(ctx, caught);
        page = nullptr;
    }
    return page;
}

std::string page_load_error_message(const CaughtMuPdfError& caught, int page_index)
{
    std::string detail = caught_detail(caught);
    if (detail.empty()) detail = "failed to load PDF page";
    return "cannot load page: " + detail + " (page=" + std::to_string(page_index) + ")";
}

ofdium::ofdium_error_code page_load_error_code(const CaughtMuPdfError& caught)
{
    return detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF);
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
    // C++ 异常隔离：open 内部只允许在 MuPDF fz_try 之外分配 C++ 对象；任何 bad_alloc/
    // 其它异常在此转换为 EngineError，impl 的 RAII 释放已创建的 MuPDF 资源。
    try {
        auto impl = std::make_unique<Impl>();
        impl->ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
        if (impl->ctx == nullptr) {
            error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY, "cannot create MuPDF context"};
            return nullptr;
        }
        impl->cache = detail::create_capture_cache();
        // 接管 MuPDF 警告/错误输出：修复类信息写入报告并结束 stderr 噪声，不再直接打印到控制台。
        fz_set_warning_callback(impl->ctx, detail::mupdf_message_cb, &impl->log);
        fz_set_error_callback(impl->ctx, detail::mupdf_message_cb, &impl->log);

        CaughtMuPdfError caught;
        int handlers_ok = 0;
        fz_var(handlers_ok);
        fz_try(impl->ctx) {
            fz_register_document_handlers(impl->ctx);
            handlers_ok = 1;
        }
        fz_catch(impl->ctx) {
            fill_caught(impl->ctx, caught);
        }
        if (handlers_ok == 0) {
            const ofdium::ofdium_error_code code =
                detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_INTERNAL);
            const std::string detail = caught_detail(caught);
            error = EngineError{code, std::string("cannot initialize MuPDF handlers") +
                                           (detail.empty() ? std::string() : ": " + detail)};
            return nullptr;
        }

        // 注意：fz_try 块内不能 return（会跳过 MuPDF 错误栈清理，Debug 库会断言）；
        // fz_catch 内只调用不分配、不抛的 snprintf 文本复制。
        fz_stream* stream = nullptr;
        fz_var(stream);
        caught = CaughtMuPdfError{};
        fz_try(impl->ctx) {
            stream = fz_open_file_w(impl->ctx, path.c_str());
        }
        fz_catch(impl->ctx) {
            fill_caught(impl->ctx, caught);
        }
        if (stream == nullptr) {
            const ofdium::ofdium_error_code code =
                detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_IO);
            std::string detail = caught_detail(caught);
            if (detail.empty()) detail = "cannot open file";
            error = EngineError{code, "cannot open PDF file: " + detail};
            return nullptr;
        }

        fz_document* doc = nullptr;
        fz_var(doc);
        caught = CaughtMuPdfError{};
        fz_try(impl->ctx) {
            doc = fz_open_document_with_stream(impl->ctx, "application/pdf", stream);
        }
        fz_always(impl->ctx) {
            if (stream != nullptr) {
                fz_drop_stream(impl->ctx, stream);
                stream = nullptr;
            }
        }
        fz_catch(impl->ctx) {
            fill_caught(impl->ctx, caught);
        }
        if (doc == nullptr) {
            const ofdium::ofdium_error_code code =
                detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF);
            std::string detail = caught_detail(caught);
            if (detail.empty()) detail = "failed to open PDF document";
            error = EngineError{code, "cannot parse PDF document: " + detail};
            return nullptr;
        }
        impl->doc = doc;

        // 加密标志：只要 PDF trailer 有 /Encrypt 即为 true（owner 口令无密码打开也算）。
        // 非 OOM 的检测失败保持既有“encrypted=false 并继续”语义；OOM 必须显式向上映射。
        int encrypted_flag = 0;
        int encrypted_failed = 0;
        fz_var(encrypted_flag);
        fz_var(encrypted_failed);
        caught = CaughtMuPdfError{};
        fz_try(impl->ctx) {
            pdf_document* pdf = pdf_specifics(impl->ctx, impl->doc);
            if (pdf != nullptr) {
                pdf_obj* trailer = pdf_trailer(impl->ctx, pdf);
                pdf_obj* enc = pdf_dict_gets(impl->ctx, trailer, "Encrypt");
                encrypted_flag = (enc != nullptr) ? 1 : 0;
            }
        }
        fz_catch(impl->ctx) {
            fill_caught(impl->ctx, caught);
            encrypted_flag = 0;
            encrypted_failed = 1;
        }
        if (encrypted_failed != 0 &&
            detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF) ==
                OFDIUM_ERR_OUT_OF_MEMORY) {
            error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY, "out of memory while inspecting PDF encryption"};
            return nullptr;
        }
        const bool encrypted = encrypted_flag != 0;

        int needs_password = 0;
        int needs_password_ok = 0;
        fz_var(needs_password);
        fz_var(needs_password_ok);
        caught = CaughtMuPdfError{};
        fz_try(impl->ctx) {
            needs_password = fz_needs_password(impl->ctx, impl->doc);
            needs_password_ok = 1;
        }
        fz_catch(impl->ctx) {
            fill_caught(impl->ctx, caught);
        }
        if (needs_password_ok == 0) {
            const ofdium::ofdium_error_code code =
                detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF);
            const std::string detail = caught_detail(caught);
            error = EngineError{code, std::string("cannot inspect PDF encryption") +
                                           (detail.empty() ? std::string() : ": " + detail)};
            return nullptr;
        }

        if (needs_password != 0) {
            if (!has_password) {
                error = EngineError{OFDIUM_ERR_PASSWORD_REQUIRED, "PDF is encrypted and requires a password"};
                return nullptr;
            }
            int auth_ok = 0;
            int auth_failed = 0;
            fz_var(auth_ok);
            fz_var(auth_failed);
            caught = CaughtMuPdfError{};
            fz_try(impl->ctx) {
                auth_ok = fz_authenticate_password(impl->ctx, impl->doc, password.c_str());
            }
            fz_catch(impl->ctx) {
                fill_caught(impl->ctx, caught);
                auth_ok = 0;
                auth_failed = 1;
            }
            if (auth_ok == 0) {
                if (auth_failed != 0) {
                    const ofdium::ofdium_error_code code = detail::map_mupdf_error(
                        caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_WRONG_PASSWORD);
                    const std::string detail = caught_detail(caught);
                    error = EngineError{code, std::string("cannot authenticate PDF password") +
                                                   (detail.empty() ? std::string() : ": " + detail)};
                }
                else {
                    error = EngineError{OFDIUM_ERR_WRONG_PASSWORD, "PDF password is incorrect"};
                }
                return nullptr;
            }
        }

        int pages = 0;
        fz_var(pages);
        caught = CaughtMuPdfError{};
        fz_try(impl->ctx) {
            pages = fz_count_pages(impl->ctx, impl->doc);
        }
        fz_catch(impl->ctx) {
            fill_caught(impl->ctx, caught);
        }
        if (pages <= 0) {
            const std::string detail = caught_detail(caught);
            if (!detail.empty()) {
                const ofdium::ofdium_error_code code =
                    detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF);
                error = EngineError{code, "cannot count PDF pages: " + detail};
            }
            else {
                error = EngineError{OFDIUM_ERR_OPEN_PDF, "PDF has no pages"};
            }
            return nullptr;
        }
        impl->info.page_count = pages;
        impl->info.encrypted = encrypted;
        impl->log.collect = false;
        return std::unique_ptr<Document>(new Document(std::move(impl)));
    }
    catch (const std::bad_alloc&) {
        error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY, "out of memory while opening PDF"};
        return nullptr;
    }
    catch (const std::exception& e) {
        error = EngineError{OFDIUM_ERR_INTERNAL, std::string("internal error while opening PDF: ") + e.what()};
        return nullptr;
    }
    catch (...) {
        error = EngineError{OFDIUM_ERR_INTERNAL, "internal error while opening PDF"};
        return nullptr;
    }
}

namespace {

std::string lookup_meta_string(fz_context* ctx, fz_document* doc, const char* key)
{
    std::vector<char> buf(2048, 0);
    int needed = -1;
    int ok = 0;
    CaughtMuPdfError caught;
    fz_var(needed);
    fz_var(ok);
    fz_try(ctx) {
        needed = fz_lookup_metadata(ctx, doc, key, buf.data(), static_cast<int>(buf.size()));
        ok = needed >= 0 ? 1 : 0;
    }
    fz_catch(ctx) {
        fill_caught(ctx, caught);
        ok = 0;
    }
    if (ok == 0) {
        // OOM 不在元数据读取中静默降级；其余错误保持“可选元数据缺失”语义。
        if (detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF) ==
            OFDIUM_ERR_OUT_OF_MEMORY) {
            throw std::bad_alloc{};
        }
        return {};
    }
    if (needed <= 0) return {};
    if (static_cast<size_t>(needed) >= buf.size()) {
        // buf.assign 在 fz_try 之外分配；失败按 bad_alloc 传播，MuPDF 状态栈干净。
        buf.assign(static_cast<size_t>(needed) + 1, 0);
        ok = 0;
        caught = CaughtMuPdfError{};
        fz_try(ctx) {
            needed = fz_lookup_metadata(ctx, doc, key, buf.data(), static_cast<int>(buf.size()));
            ok = needed >= 0 ? 1 : 0;
        }
        fz_catch(ctx) {
            fill_caught(ctx, caught);
            ok = 0;
        }
        if (ok == 0) {
            if (detail::map_mupdf_error(caught.code, caught.sys_errno, caught.message, OFDIUM_ERR_OPEN_PDF) ==
                OFDIUM_ERR_OUT_OF_MEMORY) {
                throw std::bad_alloc{};
            }
            return {};
        }
    }
    size_t len = 0;
    while (len < buf.size() && buf[len] != '\0') ++len;
    return std::string(buf.data(), len);
}

// 书签遍历诊断：上限截断、内部跳转解析失败均显式计数并汇总，不再静默丢弃。
struct OutlineDiagnostics {
    std::vector<std::string>* sink = nullptr;
    size_t visited = 0;
    size_t depth_truncated = 0;
    bool node_limit_hit = false;
    size_t resolve_failed = 0;
    std::string first_resolve_error;

    void add(std::string message)
    {
        if (sink != nullptr) sink->push_back(std::move(message));
    }
};

// 窄函数：仅在 fz_try 中解析书签内部跳转；失败时采样错误码/errno/文本（不分配、不抛）。
bool resolve_outline_link_raw(fz_context* ctx, fz_document* doc, const char* uri, fz_location& loc,
                              CaughtMuPdfError& caught) noexcept
{
    bool ok = false;
    fz_location result{-1, -1};
    float x = 0.0f;
    float y = 0.0f;
    fz_var(ok);
    fz_var(result);
    fz_var(x);
    fz_var(y);
    caught = CaughtMuPdfError{};
    fz_try(ctx) {
        result = fz_resolve_link(ctx, doc, uri, &x, &y);
        ok = true;
    }
    fz_catch(ctx) {
        fill_caught(ctx, caught);
        result.page = -1;
        result.chapter = -1;
        ok = false;
    }
    loc = result;
    return ok;
}

void append_outline_nodes(fz_context* ctx, fz_document* doc, int page_count, const fz_outline* node,
                          std::vector<model::OutlineNode>& out, int depth, OutlineDiagnostics& diag)
{
    if (node == nullptr) return;
    if (depth > detail::kMaxOutlineDepth) {
        ++diag.depth_truncated;
        return;
    }
    for (const fz_outline* cur = node; cur != nullptr; cur = cur->next) {
        if (diag.node_limit_hit) return;
        if (diag.visited >= detail::kMaxOutlineNodes) {
            diag.node_limit_hit = true;
            return;
        }
        ++diag.visited;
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
                CaughtMuPdfError link_caught;
                if (!resolve_outline_link_raw(ctx, doc, uri.c_str(), loc, link_caught)) {
                    const ofdium::ofdium_error_code code = detail::map_mupdf_error(
                        link_caught.code, link_caught.sys_errno, link_caught.message, OFDIUM_ERR_OPEN_PDF);
                    if (code == OFDIUM_ERR_OUT_OF_MEMORY) throw std::bad_alloc{};
                    ++diag.resolve_failed;
                    if (diag.first_resolve_error.empty()) {
                        diag.first_resolve_error = caught_detail(link_caught);
                        if (diag.first_resolve_error.empty()) diag.first_resolve_error = "unknown MuPDF error";
                    }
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
            if (depth >= detail::kMaxOutlineDepth) {
                // 达到深度上限：不进入子树，显式计数并输出诊断。
                ++diag.depth_truncated;
            }
            else {
                append_outline_nodes(ctx, doc, page_count, cur->down, item.children, depth + 1, diag);
            }
        }
        // 保留有动作的节点；无动作但有子节点的分组标题也保留。
        if (item.has_goto || item.has_uri || !item.children.empty()) {
            out.push_back(std::move(item));
        }
        if (diag.node_limit_hit) return;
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
    return detail::drain_mupdf_messages(impl_->log);
}

std::vector<model::OutlineNode> Document::outline(std::vector<std::string>* warnings) const
{
    std::vector<model::OutlineNode> out;
    OutlineDiagnostics diag;
    diag.sink = warnings;
    fz_context* ctx = impl_->ctx;
    fz_outline* raw = nullptr;
    int load_failed = 0;
    CaughtMuPdfError load_caught;
    fz_var(raw);
    fz_var(load_failed);
    fz_try(ctx) {
        raw = fz_load_outline(ctx, impl_->doc);
    }
    fz_catch(ctx) {
        fill_caught(ctx, load_caught);
        load_failed = 1;
        raw = nullptr;
    }
    // 获取保护：fz_try 已结束，守卫在 setjmp 之外构造；后续任何 C++ 异常（含
    // engine.outline 故障注入 bad_alloc）或正常返回都由守卫释放 outline。
    detail::FzOwner<fz_outline, fz_drop_outline> root{ctx, raw};
    raw = nullptr;
    ::ofdium::testing::fault_point("engine.outline");
    if (load_failed != 0) {
        const ofdium::ofdium_error_code code = detail::map_mupdf_error(
            load_caught.code, load_caught.sys_errno, load_caught.message, OFDIUM_ERR_OPEN_PDF);
        if (code == OFDIUM_ERR_OUT_OF_MEMORY) throw std::bad_alloc{};
        std::string detail = caught_detail(load_caught);
        if (detail.empty()) detail = "unknown MuPDF error";
        diag.add("outline load failed: " + detail);
    }
    else if (root.get() != nullptr) {
        append_outline_nodes(ctx, impl_->doc, impl_->info.page_count, root.get(), out, 0, diag);
        if (diag.node_limit_hit) {
            diag.add("outline truncated: node limit " + std::to_string(detail::kMaxOutlineNodes) +
                     " reached; remaining bookmarks omitted");
        }
        if (diag.depth_truncated > 0) {
            diag.add("outline truncated: depth limit " + std::to_string(detail::kMaxOutlineDepth) + " exceeded; " +
                     std::to_string(diag.depth_truncated) + " subtree(s) omitted");
        }
        if (diag.resolve_failed > 0) {
            diag.add("outline link resolution failed for " + std::to_string(diag.resolve_failed) +
                     " bookmark(s): " + diag.first_resolve_error);
        }
    }
    return out;
}

bool Document::page_box_pt(int page_index, double box[4], EngineError& error) const
{
    fz_context* ctx = impl_->ctx;
    CaughtMuPdfError load_caught;
    PageOwner page{ctx, load_page_raw(ctx, impl_->doc, page_index, load_caught)};
    if (!page) {
        error = EngineError{page_load_error_code(load_caught), page_load_error_message(load_caught, page_index)};
        return false;
    }
    fz_rect r{};
    fz_var(r);
    int bound_ok = 0;
    fz_var(bound_ok);
    CaughtMuPdfError bound_caught;
    fz_try(ctx) {
        r = fz_bound_page(ctx, page.get());
        bound_ok = 1;
    }
    fz_catch(ctx) {
        fill_caught(ctx, bound_caught);
    }
    if (bound_ok == 0) {
        const ofdium::ofdium_error_code code = detail::map_mupdf_error(
            bound_caught.code, bound_caught.sys_errno, bound_caught.message, OFDIUM_ERR_OPEN_PDF);
        std::string detail = caught_detail(bound_caught);
        if (detail.empty()) detail = "unknown MuPDF error";
        error = EngineError{code, "cannot bound page: " + detail + " (page=" + std::to_string(page_index) + ")"};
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
    fz_context* ctx = impl_->ctx;
    CaughtMuPdfError load_caught;
    PageOwner page{ctx, load_page_raw(ctx, impl_->doc, page_index, load_caught)};
    if (!page) {
        error = EngineError{page_load_error_code(load_caught), page_load_error_message(load_caught, page_index)};
        return false;
    }
    std::string capture_msg;
    // C++ 异常隔离：capture_page_impl 可能因内存分配抛异常；在此转换为 EngineError，
    // 并保证 page 守卫在展开时释放页面资源。
    try {
        if (!detail::capture_page_impl(ctx, page.get(), out, capture_msg, font_policy, max_ops_per_page,
                                       impl_->cache)) {
            // 捕获层返回文本而非 MuPDF 错误码：至少把其中的 OOM 提示映射为 OUT_OF_MEMORY，
            // 其余保持既有 OPEN_PDF 语义并附加页序号诊断。
            const ofdium::ofdium_error_code code =
                detail::map_mupdf_error(FZ_ERROR_NONE, 0, capture_msg.c_str(), OFDIUM_ERR_OPEN_PDF);
            error = EngineError{code, "cannot capture page: " + capture_msg + " (page=" +
                                           std::to_string(page_index) + ")"};
            return false;
        }
    }
    catch (const std::bad_alloc&) {
        error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY,
                            "out of memory while capturing page (page=" + std::to_string(page_index) + ")"};
        return false;
    }
    catch (const std::exception& e) {
        error = EngineError{OFDIUM_ERR_INTERNAL, std::string("cannot capture page: ") + e.what() + " (page=" +
                                                       std::to_string(page_index) + ")"};
        return false;
    }
    catch (...) {
        error = EngineError{OFDIUM_ERR_INTERNAL,
                            "cannot capture page: internal error (page=" + std::to_string(page_index) + ")"};
        return false;
    }
    return true;
}

bool Document::capture_links(int page_index, model::PageIR& out, EngineError& error) const
{
    fz_context* ctx = impl_->ctx;
    CaughtMuPdfError load_caught;
    PageOwner page{ctx, load_page_raw(ctx, impl_->doc, page_index, load_caught)};
    if (!page) {
        error = EngineError{page_load_error_code(load_caught), page_load_error_message(load_caught, page_index)};
        return false;
    }
    // 仅调用捕获助手的链接提取；非 OOM 的链接告警由助手写入 out.warnings，
    // 页面加载失败/OOM/未预期异常在此转换为 EngineError 并返回 false。
    try {
        detail::capture_links_impl(ctx, page.get(), out);
    }
    catch (const std::bad_alloc&) {
        error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY,
                            "out of memory while loading page links (page=" + std::to_string(page_index) + ")"};
        return false;
    }
    catch (const std::exception& e) {
        const ofdium::ofdium_error_code code =
            detail::map_mupdf_error(FZ_ERROR_NONE, 0, e.what(), OFDIUM_ERR_INTERNAL);
        error = EngineError{code, std::string(code == OFDIUM_ERR_OUT_OF_MEMORY ? "out of memory while loading page links: "
                                                                                : "cannot load page links: ") +
                                     e.what() + " (page=" + std::to_string(page_index) + ")"};
        return false;
    }
    catch (...) {
        error = EngineError{OFDIUM_ERR_INTERNAL,
                            "cannot load page links: internal error (page=" + std::to_string(page_index) + ")"};
        return false;
    }
    return true;
}

namespace {

// 渲染窄函数：MuPDF fz_try/fz_always/fz_catch 全部收敛在此，只操作平凡类型。
// 成功时返回 fz_buffer 原始指针（所有权交给调用方用 FzOwner 持有）与像素尺寸；
// 失败时返回 false 并采样 MuPDF 错误码/errno/文本，同时释放已分配的资源。
bool render_page_to_buffer(fz_context* ctx, fz_page* page, int dpi, ofdium_raster_format format,
                           int jpeg_quality, fz_buffer*& out_buf, unsigned char*& out_data, size_t& out_len,
                           int& out_w, int& out_h, CaughtMuPdfError& caught)
{
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_buffer* buf = nullptr;
    unsigned char* data = nullptr;
    size_t len = 0;
    int w = 0;
    int h = 0;
    fz_var(pix);
    fz_var(dev);
    fz_var(buf);
    fz_var(data);
    fz_var(len);
    fz_var(w);
    fz_var(h);
    caught = CaughtMuPdfError{};
    fz_try(ctx) {
        const fz_rect bounds = fz_bound_page(ctx, page);
        const float zoom = static_cast<float>(dpi) / 72.0f;
        const fz_matrix ctm = fz_scale(zoom, zoom);
        const fz_irect bbox = fz_round_rect(fz_transform_rect(bounds, ctm));
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), bbox, nullptr, 0);
        if (pix == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot allocate pixmap");
        fz_clear_pixmap_with_value(ctx, pix, 255);
        dev = fz_new_draw_device(ctx, ctm, pix);
        if (dev == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot create draw device");
        fz_run_page(ctx, page, dev, fz_identity, nullptr);
        fz_close_device(ctx, dev);
        // 正常路径：关闭后立即释放 device（fz_drop_device 不抛异常）。
        fz_drop_device(ctx, dev);
        dev = nullptr;
        if (format == OFDIUM_RASTER_JPEG) {
            buf = fz_new_buffer_from_pixmap_as_jpeg(ctx, pix, fz_default_color_params, jpeg_quality, 0);
        }
        else {
            buf = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        }
        if (buf == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "cannot encode rendered page");
        w = pix->w;
        h = pix->h;
        len = fz_buffer_storage(ctx, buf, &data);
    }
    fz_always(ctx) {
        if (pix != nullptr) {
            fz_drop_pixmap(ctx, pix);
            pix = nullptr;
        }
    }
    fz_catch(ctx) {
        // 必须在任何嵌套 fz_try 之前采样原始错误码/errno/文本（嵌套 catch 会覆盖错误栈）。
        fill_caught(ctx, caught);
        if (dev != nullptr) {
            // 异常路径的 device 尚未 close：fz_do_catch 已弹出当前 try 状态，可安全使用
            // 独立 fz_try 关闭（fz_close_device 在 always 中禁用设备），避免
            // fz_drop_device 触发 “dropping unclosed device” 警告；关闭失败不覆盖原错误。
            fz_try(ctx) {
                fz_close_device(ctx, dev);
            }
            fz_catch(ctx) {
                // 忽略关闭阶段的次生异常；设备已被 fz_close_device 内部禁用。
            }
            fz_drop_device(ctx, dev);
            dev = nullptr;
        }
        if (buf != nullptr) {
            fz_drop_buffer(ctx, buf);
            buf = nullptr;
        }
        data = nullptr;
        len = 0;
    }
    if (buf == nullptr) return false;
    out_buf = buf;
    out_data = data;
    out_len = len;
    out_w = w;
    out_h = h;
    return true;
}

}  // namespace

bool Document::render_page(int page_index, int dpi, ofdium_raster_format format, int jpeg_quality,
                           model::RenderedImage& out, EngineError& error) const
{
    fz_context* ctx = impl_->ctx;
    CaughtMuPdfError load_caught;
    PageOwner page{ctx, load_page_raw(ctx, impl_->doc, page_index, load_caught)};
    if (!page) {
        error = EngineError{page_load_error_code(load_caught), page_load_error_message(load_caught, page_index)};
        return false;
    }

    fz_buffer* raw_buf = nullptr;
    unsigned char* raw_data = nullptr;
    size_t raw_len = 0;
    int w = 0;
    int h = 0;
    CaughtMuPdfError render_caught;
    const bool rendered = render_page_to_buffer(ctx, page.get(), dpi, format, jpeg_quality, raw_buf, raw_data,
                                               raw_len, w, h, render_caught);
    // 渲染窄函数已返回（无活动 setjmp），此时在 fz_try 之外接管 buffer。
    detail::FzOwner<fz_buffer, fz_drop_buffer> buf{ctx, raw_buf};
    const std::string where = " (page=" + std::to_string(page_index) + ", dpi=" + std::to_string(dpi) +
                              ", format=" + (format == OFDIUM_RASTER_JPEG ? std::string("jpeg") : std::string("png")) +
                              ")";
    if (!rendered || !buf) {
        // 回退/RASTER 渲染失败：显式携带页号、DPI、格式与 MuPDF 错误分类，错误码按 MuPDF 异常归类。
        const ofdium::ofdium_error_code code = detail::map_mupdf_error(
            render_caught.code, render_caught.sys_errno, render_caught.message, OFDIUM_ERR_INTERNAL);
        std::string detail = caught_detail(render_caught);
        if (detail.empty()) detail = "MuPDF returned no image";
        error = EngineError{code, "page render failed" + where + ": " + detail};
        return false;
    }
    if (raw_data == nullptr || raw_len == 0) {
        error = EngineError{OFDIUM_ERR_INTERNAL, "page render produced empty image" + where};
        return false;
    }

    try {
        // 故障点：渲染 buffer 复制前（无活动 MuPDF fz_try；bad_alloc 由下方 catch 隔离，
        // 栈展开时 buf/page 守卫释放 MuPDF 资源）。
        ::ofdium::testing::fault_point("engine.render");
        model::RenderedImage image;
        image.bytes.assign(raw_data, raw_data + raw_len);
        image.format = (format == OFDIUM_RASTER_JPEG) ? "jpg" : "png";
        image.width = w;
        image.height = h;
        out = std::move(image);
    }
    catch (const std::bad_alloc&) {
        out = model::RenderedImage{};
        error = EngineError{OFDIUM_ERR_OUT_OF_MEMORY, "out of memory while copying rendered page"};
        return false;
    }
    catch (const std::exception& e) {
        out = model::RenderedImage{};
        error = EngineError{OFDIUM_ERR_INTERNAL, std::string("internal error while rendering page: ") + e.what()};
        return false;
    }
    catch (...) {
        out = model::RenderedImage{};
        error = EngineError{OFDIUM_ERR_INTERNAL, "internal error while rendering page"};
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
    if (pos > d.size() || d.size() - pos < 2) return false;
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
    const size_t n_offsets = static_cast<size_t>(out.count) + 1;
    // 偏移数组必须完整落在数据内（先做除法避免乘法溢出）。
    if (n_offsets > (d.size() - pos) / off_size) return false;
    out.offsets.resize(n_offsets);
    for (size_t i = 0; i < n_offsets; ++i) {
        uint32_t v = 0;
        for (uint8_t k = 0; k < off_size; ++k) {
            v = (v << 8) | d[pos + i * off_size + k];
        }
        if (v == 0) {
            out.offsets.clear();
            return false;
        }
        out.offsets[i] = static_cast<size_t>(v) - 1;  // 相对数据区起点
    }
    // CFF INDEX 第一个偏移必须为 1（即相对数据区偏移 0）。
    if (out.offsets[0] != 0) {
        out.offsets.clear();
        return false;
    }
    const size_t data_start = pos + n_offsets * off_size;
    // 所有偏移必须单调不减，否则后续按 [off[i], off[i+1]) 切片会出现反向区间。
    for (size_t i = 1; i < n_offsets; ++i) {
        if (out.offsets[i] < out.offsets[i - 1]) {
            out.offsets.clear();
            return false;
        }
    }
    // 末尾偏移不得越过文件剩余数据区（包含 count=1 等所有项）。
    if (out.offsets.back() > d.size() - data_start) {
        out.offsets.clear();
        return false;
    }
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
    // 调用方传入的 DICT 范围必须先通过区间校验，避免反向区间导致越界读取。
    if (begin > end || end > d.size()) return false;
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
    // 末尾不得残留未跟操作符的操作数（畸形 DICT 拒绝子集化）。
    return current.op < 0 && current.operands.empty();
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

bool build_cff_index(const std::vector<std::vector<uint8_t>>& items, std::vector<uint8_t>& out,
                      std::string& error)
{
    out.clear();
    if (items.size() > 0xFFFFu) {
        error = "CFF INDEX item count too large";
        return false;
    }
    size_t data_size = 0;
    for (const auto& item : items) {
        if (item.size() > std::numeric_limits<size_t>::max() - data_size) {
            error = "CFF INDEX size overflow";
            return false;
        }
        data_size += item.size();
    }
    // CFF v1 偏移为 32 位：最大偏移 = data_size + 1 必须可表示。
    if (data_size > 0xFFFFFFFEu) {
        error = "CFF INDEX data too large";
        return false;
    }
    out.push_back(static_cast<uint8_t>((items.size() >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(items.size() & 0xFF));
    if (items.empty()) return true;
    const size_t max_offset = data_size + 1;
    uint8_t off_size = 1;
    while (off_size < 4 && max_offset >= (static_cast<size_t>(1) << (8 * off_size))) ++off_size;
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
    return true;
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
    if (!cff_index_span(cff, hdr_size, name_index, error)) return false;
    if (name_index.count == 0) {
        error = "CFF has empty name index";
        return false;
    }
    CffIndex top_index;
    if (!cff_index_span(cff, name_index.end, top_index, error)) return false;
    if (top_index.count != 1) {
        error = "invalid CFF top dict index count";
        return false;
    }
    CffIndex string_index;
    if (!cff_index_span(cff, top_index.end, string_index, error)) return false;
    CffIndex global_index;
    if (!cff_index_span(cff, string_index.end, global_index, error)) return false;

    const size_t top_begin = top_index.offsets[0];
    const size_t top_end = top_index.offsets[1];
    if (top_begin > top_end || top_end > cff.size()) {
        error = "invalid CFF top dict range";
        return false;
    }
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
        if (e.op == 15 || e.op == 16 || e.op == 17 || e.op == 1236 || e.op == 1237) {
            if (e.values.size() != 1 || e.is_int.size() != 1 || !e.is_int[0]) {
                error = "invalid CFF top dict operand";
                return false;
            }
            const int v = e.values[0];
            if (e.op == 15) charset_off = v;
            else if (e.op == 16) encoding_off = v;
            else if (e.op == 17) charstrings_off = v;
            else if (e.op == 1236) fdarray_off = v;
            else fdselect_off = v;
        }
        else if (e.op == 18) {
            if (e.values.size() != 2 || e.is_int.size() != 2 || !e.is_int[0] || !e.is_int[1]) {
                error = "invalid CFF private operand";
                return false;
            }
            priv_size = e.values[0];
            priv_off = e.values[1];
            has_private = true;
        }
        else if (e.op == 1230) {
            is_cid = true;
        }
    }
    if (charset_off < 0) {
        error = "invalid CFF charset offset";
        return false;
    }
    if (encoding_off < 0) {
        error = "invalid CFF encoding offset";
        return false;
    }
    if (fdselect_off < 0) {
        error = "invalid CFF FDSelect offset";
        return false;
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
    // 切片区间来自已校验的单调 INDEX 偏移，a <= b 且 b <= cff.size()。
    std::vector<std::vector<uint8_t>> new_charstrings;
    new_charstrings.reserve(num_glyphs);
    for (uint16_t gid = 0; gid < num_glyphs; ++gid) {
        const size_t a = charstrings.offsets[gid];
        const size_t b = charstrings.offsets[static_cast<size_t>(gid) + 1];
        if (a > b || b > cff.size()) {
            error = "invalid CFF CharString range";
            return false;
        }
        if (keep[gid]) {
            new_charstrings.emplace_back(cff.begin() + static_cast<ptrdiff_t>(a),
                                         cff.begin() + static_cast<ptrdiff_t>(b));
        }
        else {
            new_charstrings.push_back(std::vector<uint8_t>{0x0E});
        }
    }
    std::vector<uint8_t> charstrings_bytes;
    if (!build_cff_index(new_charstrings, charstrings_bytes, error)) return false;

    // 复制自定义 Encoding（若非预定义 0/1/2）；偏移与读取区间全部校验。
    std::vector<uint8_t> encoding_bytes;
    if (encoding_off > 2) {
        if (static_cast<size_t>(encoding_off) >= cff.size()) {
            error = "invalid CFF encoding offset";
            return false;
        }
        size_t pos = static_cast<size_t>(encoding_off);
        const uint8_t fmt = cff[pos++];
        if (fmt & 0x80) {
            const size_t need = 1 + static_cast<size_t>(fmt & 0x7F) * 2;
            if (need > cff.size() - pos) {
                error = "truncated CFF encoding";
                return false;
            }
            pos += need;
        }
        else {
            if (cff.size() - pos < 1) {
                error = "truncated CFF encoding";
                return false;
            }
            const uint8_t n_codes = cff[pos++];
            if (static_cast<size_t>(n_codes) > cff.size() - pos) {
                error = "truncated CFF encoding";
                return false;
            }
            pos += n_codes;
        }
        if (cff.size() - pos < 1) {
            error = "truncated CFF encoding supplement";
            return false;
        }
        const uint8_t n_sups = cff[pos++];
        if (static_cast<size_t>(n_sups) * 3 > cff.size() - pos) {
            error = "truncated CFF encoding supplement";
            return false;
        }
        pos += static_cast<size_t>(n_sups) * 3;
        encoding_bytes.assign(cff.begin() + static_cast<ptrdiff_t>(encoding_off),
                              cff.begin() + static_cast<ptrdiff_t>(pos));
    }

    // 复制自定义 Charset（保持 GID->CID 映射不变）；格式与读取区间全部校验。
    std::vector<uint8_t> charset_bytes;
    if (charset_off > 2) {
        if (static_cast<size_t>(charset_off) >= cff.size()) {
            error = "invalid CFF charset offset";
            return false;
        }
        size_t pos = static_cast<size_t>(charset_off);
        const uint8_t fmt = cff[pos++];
        if (fmt == 0) {
            const size_t need = static_cast<size_t>(num_glyphs - 1) * 2;
            if (need > cff.size() - pos) {
                error = "truncated CFF charset";
                return false;
            }
            pos += need;
        }
        else if (fmt == 1 || fmt == 2) {
            uint32_t gid = 1;
            while (gid < num_glyphs) {
                const size_t need = fmt == 1 ? 3 : 4;
                if (need > cff.size() - pos) {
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
        charset_bytes.assign(cff.begin() + static_cast<ptrdiff_t>(charset_off),
                             cff.begin() + static_cast<ptrdiff_t>(pos));
    }

    // 复制 FDSelect（GID 槽位不变，故内容逐字节保持）；格式与长度校验。
    std::vector<uint8_t> fdselect_bytes;
    if (fdselect_off > 0) {
        if (static_cast<size_t>(fdselect_off) >= cff.size()) {
            error = "invalid CFF FDSelect offset";
            return false;
        }
        const size_t start = static_cast<size_t>(fdselect_off);
        size_t pos = start;
        const uint8_t fmt = cff[pos++];
        if (fmt == 0) {
            if (static_cast<size_t>(num_glyphs) > cff.size() - pos) {
                error = "truncated CFF FDSelect";
                return false;
            }
            pos += num_glyphs;
        }
        else if (fmt == 3) {
            if (cff.size() - pos < 2) {
                error = "truncated CFF FDSelect";
                return false;
            }
            const uint16_t n_ranges = rd16(cff.data() + pos);
            pos += 2;
            if (n_ranges == 0) {
                error = "invalid CFF FDSelect ranges";
                return false;
            }
            const size_t need = static_cast<size_t>(n_ranges) * 3 + 2;
            if (need > cff.size() - pos) {
                error = "truncated CFF FDSelect";
                return false;
            }
            pos += need;
        }
        else {
            error = "unsupported CFF FDSelect format";
            return false;
        }
        fdselect_bytes.assign(cff.begin() + static_cast<ptrdiff_t>(start),
                              cff.begin() + static_cast<ptrdiff_t>(pos));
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
        if (fdarray_index.count == 0) {
            error = "CFF FDArray index is empty";
            return false;
        }
        for (uint16_t i = 0; i < fdarray_index.count; ++i) {
            const size_t a = fdarray_index.offsets[i];
            const size_t b = fdarray_index.offsets[static_cast<size_t>(i) + 1];
            if (a > b || b > cff.size()) {
                error = "invalid CFF FD font dict range";
                return false;
            }
            std::vector<CffDictEntry> entries;
            if (!parse_cff_dict_entries(cff, a, b, entries)) {
                error = "invalid CFF FD font dict";
                return false;
            }
            PrivateBlock block;
            for (const CffDictEntry& e : entries) {
                if (e.op == 18) {
                    if (e.values.size() != 2 || e.is_int.size() != 2 || !e.is_int[0] || !e.is_int[1]) {
                        error = "invalid CFF FD private operand";
                        return false;
                    }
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

    // 计算每个 Private 块连同其 Local Subrs INDEX 的原始字节范围；非法范围拒绝子集化。
    for (PrivateBlock& block : private_blocks) {
        if (block.size < 0 || block.offset < 0) {
            error = "invalid CFF Private DICT range";
            return false;
        }
        if (block.size == 0) continue;
        if (block.offset <= 0 || static_cast<size_t>(block.offset) >= cff.size() ||
            static_cast<size_t>(block.size) > cff.size() - static_cast<size_t>(block.offset)) {
            error = "invalid CFF Private DICT range";
            return false;
        }
        const size_t block_start = static_cast<size_t>(block.offset);
        size_t block_end = block_start + static_cast<size_t>(block.size);
        std::vector<CffDictEntry> priv_entries;
        if (!parse_cff_dict_entries(cff, block_start, block_end, priv_entries)) {
            error = "invalid CFF Private DICT";
            return false;
        }
        for (const CffDictEntry& e : priv_entries) {
            if (e.op != 19) continue;
            if (e.values.size() != 1 || e.is_int.size() != 1 || !e.is_int[0]) {
                error = "invalid CFF Subrs operand";
                return false;
            }
            if (e.values[0] < 0) {
                error = "invalid CFF Subrs offset";
                return false;
            }
            if (e.values[0] == 0) continue;
            const size_t subrs_rel = static_cast<size_t>(e.values[0]);
            if (subrs_rel > cff.size() - block_start) {
                error = "invalid CFF Subrs offset";
                return false;
            }
            CffIndex subrs;
            // Local Subrs INDEX 非法时拒绝子集化（保留整字体回退），不再静默忽略。
            if (!cff_index_span(cff, block_start + subrs_rel, subrs, error)) return false;
            if (subrs.end > block_end) block_end = subrs.end;
            break;
        }
        if (block_end < block_start || block_end > cff.size()) {
            error = "invalid CFF Private DICT range";
            return false;
        }
        block.bytes.assign(cff.begin() + static_cast<ptrdiff_t>(block_start),
                           cff.begin() + static_cast<ptrdiff_t>(block_end));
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
    size_t pos = header_bytes.size() + name_bytes.size() + index_size(top_dict_len, 1) + string_bytes.size() +
                 global_bytes.size();
    int new_encoding_off = encoding_off;
    if (encoding_off > 2) {
        if (pos > 0x7FFFFFFFu) {
            error = "CFF output too large";
            return false;
        }
        new_encoding_off = static_cast<int>(pos);
        pos += encoding_bytes.size();
    }
    int new_charset_off = charset_off;
    if (charset_off > 2) {
        if (pos > 0x7FFFFFFFu) {
            error = "CFF output too large";
            return false;
        }
        new_charset_off = static_cast<int>(pos);
        pos += charset_bytes.size();
    }
    int new_fdselect_off = fdselect_off;
    if (fdselect_off > 0) {
        if (pos > 0x7FFFFFFFu) {
            error = "CFF output too large";
            return false;
        }
        new_fdselect_off = static_cast<int>(pos);
        pos += fdselect_bytes.size();
    }
    if (pos > 0x7FFFFFFFu) {
        error = "CFF output too large";
        return false;
    }
    const int new_charstrings_off = static_cast<int>(pos);
    pos += charstrings_bytes.size();
    int new_fdarray_off = 0;
    size_t fdarray_len = 0;
    if (is_cid) {
        if (pos > 0x7FFFFFFFu) {
            error = "CFF output too large";
            return false;
        }
        new_fdarray_off = static_cast<int>(pos);
        size_t sum = 0;
        for (const auto& d : fd_dummy) {
            if (d.size() > std::numeric_limits<size_t>::max() - sum) {
                error = "CFF output too large";
                return false;
            }
            sum += d.size();
        }
        fdarray_len = index_size(sum, fd_dummy.size());
        pos += fdarray_len;
    }
    std::vector<size_t> private_new_offsets(private_blocks.size(), 0);
    for (size_t i = 0; i < private_blocks.size(); ++i) {
        if (private_blocks[i].size > 0 || !private_blocks[i].bytes.empty()) {
            if (pos > 0x7FFFFFFFu) {
                error = "CFF output too large";
                return false;
            }
            private_new_offsets[i] = pos;
            pos += private_blocks[i].bytes.size();
        }
    }
    if (pos > 0x7FFFFFFFu) {
        error = "CFF output too large";
        return false;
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
    const int private_off_for_top =
        (!is_cid && has_private_block) ? static_cast<int>(private_new_offsets[0]) : 0;
    std::vector<uint8_t> top_dict = encode_cff_dict(top_entries, top_final, !is_cid && has_private_block,
                                                    private_off_for_top);
    if (top_dict.size() != top_dict_len) {
        error = "internal CFF top dict length mismatch";
        return false;
    }
    std::vector<uint8_t> top_index_bytes;
    if (!build_cff_index({top_dict}, top_index_bytes, error)) return false;

    std::vector<uint8_t> fdarray_index_bytes;
    if (is_cid) {
        const std::map<int, int> none;
        std::vector<std::vector<uint8_t>> fd_items;
        fd_items.reserve(font_dicts.size());
        for (size_t i = 0; i < font_dicts.size(); ++i) {
            fd_items.push_back(encode_cff_dict(font_dicts[i], none, true,
                                               static_cast<int>(private_new_offsets[i])));
        }
        if (!build_cff_index(fd_items, fdarray_index_bytes, error)) return false;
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
    if (out.size() != pos) {
        error = "internal CFF layout mismatch";
        return false;
    }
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
