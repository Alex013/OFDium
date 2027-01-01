// 裁剪预算与共享节点辅助：不依赖 MuPDF，可被 capture.cpp 与单元测试直接复用。
// 预算超限统一走 PageIR::budget_exceeded + PAGE_BUDGET_EXCEEDED（显式回退），
// 不捕获分配失败；真实 OOM 仍以 std::bad_alloc 传播，不得降级。
#pragma once

#include "model.h"

#include <cstddef>
#include <cstdint>

namespace ofdium::engine::detail {

// 裁剪栈最大深度：超出后停止捕获并触发整页预算回退，避免深层 q/Q 与压栈内存失控。
inline constexpr size_t kMaxClipStackDepth = 256;
// 裁剪节点总数上限（共享节点，每次成功压栈只追加一个节点，弹栈不追加）。
inline constexpr size_t kMaxClipNodesPerPage = 32768;
// 裁剪压栈事件总数上限（含无效/退化/不支持裁剪，防止反复 q W* Q 逃过预算）。
inline constexpr size_t kMaxClipAttemptsPerPage = 32768;
// 全页裁剪路径命令总数上限（PathCmd 约 56 字节，上限约 14.7 MB）；
// 实际遍历出的命令无论成功、几何非法还是中途失败均计入，成功节点不重复计费。
inline constexpr size_t kMaxClipPathCmdsPerPage = 262144;
// 偶奇裁剪归一化展开工作量上限（以线段对比较/点数计量的确定性单位）。
inline constexpr size_t kMaxClipExpandWorkPerPage = 50000000;
// 逐图元引用裁剪父链的有效命令总数上限：每个写出图元按从根到当前节点的
// 有效裁剪链命令数累计，限制单页 OFD XML 中 Clips 的重复展开规模。
inline constexpr size_t kMaxClipEffectiveCmdsPerPage = 1000000;
// 活跃软图片蒙版 alpha 缓冲累计字节上限（出栈即归还）。
inline constexpr size_t kMaxActiveSoftMaskBytes = 64u * 1024u * 1024u;
// 单个软蒙版边长上限（与既有 4096 限制一致）；尺寸校验先于昂贵解码。
inline constexpr int kMaxSoftMaskDimension = 4096;

// 捕获阶段裁剪资源预算：所有计数均带溢出检查，超限置位 exceeded 且不修改已用量。
struct ClipBudget {
    size_t nodes = 0;
    size_t clip_attempts = 0;
    size_t path_cmds = 0;
    size_t expand_work_used = 0;
    size_t effective_clip_cmds = 0;  // 已记录图元引用的有效裁剪链命令累计
    size_t active_mask_bytes = 0;
    bool exceeded = false;

    // current_depth 为本次压栈前的栈深；允许压到恰好 kMaxClipStackDepth 层。
    bool check_depth(size_t current_depth) noexcept
    {
        if (current_depth >= kMaxClipStackDepth) {
            exceeded = true;
            return false;
        }
        return true;
    }

    size_t remaining_path_cmds() const noexcept
    {
        return path_cmds >= kMaxClipPathCmdsPerPage ? 0 : kMaxClipPathCmdsPerPage - path_cmds;
    }

    size_t remaining_expand_work() const noexcept
    {
        return expand_work_used >= kMaxClipExpandWorkPerPage ? 0 : kMaxClipExpandWorkPerPage - expand_work_used;
    }

    // 记录一次裁剪压栈事件（不论裁剪是否支持/合法）；超限不改变已用量。
    bool try_count_clip_attempt() noexcept
    {
        if (clip_attempts >= kMaxClipAttemptsPerPage) {
            exceeded = true;
            return false;
        }
        ++clip_attempts;
        return true;
    }

    // 新增一个共享裁剪节点（仅节点计数，命令数由 consume_path_cmds 单独计费一次）。
    bool try_count_node() noexcept
    {
        if (nodes >= kMaxClipNodesPerPage) {
            exceeded = true;
            return false;
        }
        ++nodes;
        return true;
    }

    // 路径遍历产生的命令统一在此计费：成功、几何非法与中途失败均调用，避免双扣或漏计。
    bool consume_path_cmds(size_t cmds) noexcept
    {
        if (cmds > remaining_path_cmds()) {
            exceeded = true;
            return false;
        }
        path_cmds += cmds;
        return true;
    }

    // 扣减展开工作量；不足时置位超限且不部分扣减。
    bool consume_expand_work(size_t work) noexcept
    {
        const size_t remain = remaining_expand_work();
        if (work > remain) {
            exceeded = true;
            expand_work_used = kMaxClipExpandWorkPerPage;
            return false;
        }
        expand_work_used += work;
        return true;
    }

    // 每次记录图元前按其有效裁剪链命令数记账；超限不改变已用量。
    bool consume_clip_reference(size_t chain_cmds) noexcept
    {
        const size_t remain = effective_clip_cmds >= kMaxClipEffectiveCmdsPerPage
                                  ? 0
                                  : kMaxClipEffectiveCmdsPerPage - effective_clip_cmds;
        if (chain_cmds > remain) {
            exceeded = true;
            return false;
        }
        effective_clip_cmds += chain_cmds;
        return true;
    }

    // 解码前预检查：只判断是否可容纳，不修改计数。
    bool mask_fits(uint64_t bytes) const noexcept
    {
        return bytes <= static_cast<uint64_t>(kMaxActiveSoftMaskBytes) &&
               active_mask_bytes <= kMaxActiveSoftMaskBytes - static_cast<size_t>(bytes);
    }

    // 解码成功后登记活跃蒙版字节；超限不改变已用量。
    bool reserve_mask(uint64_t bytes) noexcept
    {
        if (!mask_fits(bytes)) {
            exceeded = true;
            return false;
        }
        active_mask_bytes += static_cast<size_t>(bytes);
        return true;
    }

    // 出栈归还蒙版字节；异常调用按清零处理，避免无符号下溢。
    void release_mask(size_t bytes) noexcept
    {
        if (bytes >= active_mask_bytes) {
            active_mask_bytes = 0;
        }
        else {
            active_mask_bytes -= bytes;
        }
    }
};

// 蒙版尺寸与字节计算校验：先于图像解码/alpha 分配执行，全程无 int 乘法溢出。
inline bool soft_mask_dimensions_valid(int w, int h, uint64_t& bytes_out) noexcept
{
    if (w <= 0 || h <= 0 || w > kMaxSoftMaskDimension || h > kMaxSoftMaskDimension) return false;
    const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (bytes > static_cast<uint64_t>(kMaxActiveSoftMaskBytes)) return false;
    bytes_out = bytes;
    return true;
}

}  // namespace ofdium::engine::detail
