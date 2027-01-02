// 故障注入探针：仅专用故障测试目标启用，生产构建完全内联为 noop。
//
// 设计约束：
// - 生产 DLL 不编译本头文件的启用分支，不引入开关变量、线程局部状态或额外导出符号。
// - 启用宏 OFDIUM_ENABLE_FAULT_INJECTION 仅由 CMake 为专用测试目标设置。
// - 故障状态为当前线程私有；arm 后第一次命中该名称的故障点会抛 std::bad_alloc，
//   并自动解除该次布防（一次性），同时记录 hit 供测试确认“确实命中”，
//   避免把实现内部其他路径自然抛出的 bad_alloc 误判为注入成功。
// - 命中抛异常后不再自动重新触发，便于被测代码在 catch/清理路径中继续执行而不被二次打断。
// - force_failure 复用同一单次布防状态：命中返回 true 而不抛异常，用于模拟算法返回失败的故障路径。
#pragma once

#include <cstdint>

#if defined(OFDIUM_ENABLE_FAULT_INJECTION) && OFDIUM_ENABLE_FAULT_INJECTION

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace ofdium::testing {

namespace detail {

struct FaultState {
    char name[128] = {};
    bool armed = false;
    bool hit = false;
    // 观测探针独立于抛异常布防：可在同一轮故障注入中同时记录关键时点的状态值。
    char observe_name[128] = {};
    bool observe_armed = false;
    bool observe_hit = false;
    uint64_t observed = 0;
};

// 复制探针名称；空名称或超长（避免截断后误命中）返回 false。
inline bool set_probe_name(char (&dst)[128], const char* name) noexcept
{
    dst[0] = '\0';
    if (name == nullptr || name[0] == '\0') return false;
    size_t len = 0;
    while (name[len] != '\0' && len + 1 < sizeof(dst)) {
        dst[len] = name[len];
        ++len;
    }
    if (name[len] != '\0') return false;
    dst[len] = '\0';
    return true;
}

inline FaultState& thread_state() noexcept
{
    thread_local FaultState state;
    return state;
}

}  // namespace detail

// 在当前线程布防一个故障点名称；同时清除上一次命中标记。
// 名称为空或过长（截断后失配）均视为未布防；调用方应使用短 ASCII 名称。
inline void arm_fault(const char* name) noexcept
{
    detail::FaultState& state = detail::thread_state();
    state.armed = false;
    state.hit = false;
    state.armed = detail::set_probe_name(state.name, name);
}

// 解除布防，保留命中标记供检查。
inline void disarm_fault() noexcept
{
    detail::thread_state().armed = false;
}

// 清除抛异常布防与观测布防的全部状态。
inline void reset_fault() noexcept
{
    detail::FaultState& state = detail::thread_state();
    state.armed = false;
    state.hit = false;
    state.name[0] = '\0';
    state.observe_armed = false;
    state.observe_hit = false;
    state.observe_name[0] = '\0';
    state.observed = 0;
}

inline bool fault_armed() noexcept
{
    return detail::thread_state().armed;
}

inline bool fault_hit() noexcept
{
    return detail::thread_state().hit;
}

// 读取并清除命中标记，适合多次迭代测试。
inline bool consume_fault_hit() noexcept
{
    detail::FaultState& state = detail::thread_state();
    const bool hit = state.hit;
    state.hit = false;
    return hit;
}

// 故障点：命中已布防名称时记录命中、解除本次布防并抛 std::bad_alloc。
// 未布防或名称不同直接返回，不产生任何副作用。
inline void fault_point(const char* name)
{
    detail::FaultState& state = detail::thread_state();
    if (!state.armed || name == nullptr || std::strcmp(name, state.name) != 0) {
        return;
    }
    state.armed = false;
    state.hit = true;
    throw std::bad_alloc{};
}

// 非异常故障点：用于模拟“算法返回失败”类路径（如字体子集化失败）。
// 与 fault_point 复用同一线程局部单次布防状态：命中时记录 hit、解除本次布防并返回 true；
// 未布防或名称不同返回 false，不产生任何副作用（noexcept，不抛异常）。
inline bool force_failure(const char* name) noexcept
{
    detail::FaultState& state = detail::thread_state();
    if (!state.armed || name == nullptr || std::strcmp(name, state.name) != 0) {
        return false;
    }
    state.armed = false;
    state.hit = true;
    return true;
}

// 布防一个不抛异常的观测探针：命中时记录数值并自动解除，不打断被测路径。
// 用于证明某状态在关键操作（如回退渲染）之前已经达成，且可与 arm_fault 同时使用。
inline void arm_observe(const char* name) noexcept
{
    detail::FaultState& state = detail::thread_state();
    state.observe_armed = false;
    state.observe_hit = false;
    state.observed = 0;
    state.observe_armed = detail::set_probe_name(state.observe_name, name);
}

// 观测点：名称匹配且已布防时记录 value，解除本次观测布防；不抛异常、不产生其他副作用。
inline void observe_point(const char* name, uint64_t value) noexcept
{
    detail::FaultState& state = detail::thread_state();
    if (!state.observe_armed || name == nullptr || std::strcmp(name, state.observe_name) != 0) {
        return;
    }
    state.observe_armed = false;
    state.observe_hit = true;
    state.observed = value;
}

inline bool observe_hit() noexcept
{
    return detail::thread_state().observe_hit;
}

inline uint64_t observed_value() noexcept
{
    return detail::thread_state().observed;
}

// RAII 布防：离开作用域自动解除布防（不清除命中标记）。
class ScopedFault {
public:
    explicit ScopedFault(const char* name) noexcept { arm_fault(name); }
    ~ScopedFault() { disarm_fault(); }
    ScopedFault(const ScopedFault&) = delete;
    ScopedFault& operator=(const ScopedFault&) = delete;
};

}  // namespace ofdium::testing

#else

// 生产构建：内联空操作，编译器可完全消除调用点；不保留任何控制开关或线程局部状态。
namespace ofdium::testing {

inline void fault_point(const char*) noexcept {}
inline bool force_failure(const char*) noexcept { return false; }
inline void arm_observe(const char*) noexcept {}
inline void observe_point(const char*, uint64_t) noexcept {}
inline bool observe_hit() noexcept { return false; }
inline uint64_t observed_value() noexcept { return 0; }

}  // namespace ofdium::testing

#endif
