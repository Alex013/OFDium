// engine 模块内部共享的 MuPDF 资源守卫。
// 设计意图：
//  - fz_try/fz_catch 基于 setjmp/longjmp，跳转不会执行 C++ 栈对象的析构；
//    因此所有需要释放的 MuPDF 资源（page/pixmap/device/buffer/outline/stream 等）
//    必须由在 fz_try 之前构造的守卫对象持有，跳转或 C++ 异常（std::bad_alloc 等）
//    发生后由守卫析构统一释放。
//  - FzOwner 不拥有 fz_context，只借用调用方传入的 ctx；Drop 必须是 MuPDF 的
//    “Never throws exceptions” 释放函数（fz_drop_* / pdf_drop_*）。
//  - 重要（setjmp/longjmp 与局部变量规则）：不要在 fz_try 块内修改 FzOwner
//    并在 longjmp 之后继续使用它；即便加了 fz_var，非平凡对象的生命周期跨越
//    longjmp 也不安全。推荐把 fz_try/fz_catch 收敛到只操作平凡类型的窄函数
//    （内部用 fz_var 标注被修改的指针），返回原始指针；调用方在窄函数返回后用
//    该指针构造 FzOwner，setjmp 与所有者彻底分离：
//        fz_page* page = load_page_raw(ctx, doc, 0, msg, sizeof msg);
//        detail::FzOwner<fz_page, fz_drop_page> page_guard{ctx, page};
//    const 指针类型的资源（如 const fz_path*）用 T = const fz_path 实例化。
#pragma once

#include <mupdf/fitz.h>

namespace ofdium::engine::detail {

template <typename T, void (*Drop)(fz_context*, T*)>
class FzOwner {
public:
    FzOwner() noexcept = default;
    FzOwner(fz_context* ctx, T* ptr) noexcept : ctx_(ctx), ptr_(ptr) {}

    ~FzOwner() { reset(); }

    // 禁止复制：避免同一 MuPDF 资源被释放两次。
    FzOwner(const FzOwner&) = delete;
    FzOwner& operator=(const FzOwner&) = delete;

    // 允许移动，用于从工厂函数返回或在容器中保存（被移走方不再拥有资源）。
    FzOwner(FzOwner&& other) noexcept : ctx_(other.ctx_), ptr_(other.ptr_) { other.ptr_ = nullptr; }
    FzOwner& operator=(FzOwner&& other) noexcept
    {
        if (this != &other) {
            reset();
            ctx_ = other.ctx_;
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    T* get() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    // 释放当前资源并接管 ptr（默认清空）；Drop 约定不抛异常，故本函数 noexcept。
    void reset(T* ptr = nullptr) noexcept
    {
        if (ptr_ != nullptr) {
            // 释放函数永不抛异常（MuPDF 文档约定）；若 ctx 为空说明误用，由调用方保证。
            Drop(ctx_, ptr_);
        }
        ptr_ = ptr;
    }

    // 放弃所有权，返回原始指针；调用方负责用 Drop(ctx, ptr) 释放。
    T* release() noexcept
    {
        T* ptr = ptr_;
        ptr_ = nullptr;
        return ptr;
    }

private:
    fz_context* ctx_ = nullptr;
    T* ptr_ = nullptr;
};

}  // namespace ofdium::engine::detail
