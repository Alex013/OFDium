// 捕获层纯几何辅助：裁剪路径归一化、仿射/相似变换判定与软蒙版采样。
// 本头文件不依赖 MuPDF，可被 capture.cpp 与单元测试直接复用；所有函数仅做
// 确定性数值计算，不分配大型位图、不访问全局状态，异常由标准容器自然传播。
#pragma once

#include "model.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace ofdium::engine::detail {

// ---------- 仿射矩阵（页面毫米坐标，[a b c d e f]） ----------
// 与 model::ImageOp::matrix 约定一致：
//   x = a * u + c * v + e
//   y = b * u + d * v + f
// 其中 u/v 为单位正方形坐标。

inline void affine_apply(const double m[6], double u, double v, double& x, double& y) noexcept
{
    x = m[0] * u + m[2] * v + m[4];
    y = m[1] * u + m[3] * v + m[5];
}

inline bool affine_invert(const double m[6], double inv[6]) noexcept
{
    const double a = m[0];
    const double b = m[1];
    const double c = m[2];
    const double d = m[3];
    const double det = a * d - b * c;
    if (!std::isfinite(det) || std::fabs(det) < 1e-12) return false;
    const double ia = d / det;
    const double ib = -b / det;
    const double ic = -c / det;
    const double id = a / det;
    const double ie = -(ia * m[4] + ic * m[5]);
    const double if_ = -(ib * m[4] + id * m[5]);
    if (!std::isfinite(ia) || !std::isfinite(ib) || !std::isfinite(ic) || !std::isfinite(id) ||
        !std::isfinite(ie) || !std::isfinite(if_)) {
        return false;
    }
    inv[0] = ia;
    inv[1] = ib;
    inv[2] = ic;
    inv[3] = id;
    inv[4] = ie;
    inv[5] = if_;
    return true;
}

// 2x2 线性部分是否为相似变换（旋转/均匀缩放/任意轴反射，可含数值舍入误差）。
// OFD TextObject 只能以“单位基线方向 + 字号 + 垂直方向”表达相似变换；
// 非等比缩放或斜切必须走轮廓化/显式回退，否则会出现静默变形。
inline bool affine_is_similarity(double a, double b, double c, double d, double rel_tol = 1e-4) noexcept
{
    if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || !std::isfinite(d)) return false;
    const double lx = std::hypot(a, b);
    const double ly = std::hypot(c, d);
    if (!(lx > 1e-12) || !(ly > 1e-12)) return false;
    const double scale = std::max(lx, ly);
    if (std::fabs(lx - ly) > rel_tol * scale) return false;
    const double dot = a * c + b * d;
    if (std::fabs(dot) > rel_tol * lx * ly) return false;
    return true;
}

// ---------- 软蒙版采样（经 CTM 的页面坐标映射） ----------
// mask_matrix 为蒙版图像单位正方形到页面毫米的仿射矩阵；scissor_mm 为空表示无裁剪。
// 返回 false 仅表示参数/缓冲/矩阵无效（调用方应显式回退）；返回 true 时 out 为采样结果：
// 页面点位于蒙版/裁剪范围之外时 out 为 0（透明），范围内按双线性重采样。
//
// D-57：逐像素采样前先构造 SoftMaskSampler（完成尺寸/缓冲校验、矩阵求逆与 scissor
// 边界预计算），像素循环内只做坐标映射和查表，避免每个像素重复求逆与合法性检查。

struct SoftMaskSampler {
    double inv[6] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    int w = 0;
    int h = 0;
    const uint8_t* alpha = nullptr;
    bool has_scissor = false;
    double scissor_min_x = 0.0;
    double scissor_min_y = 0.0;
    double scissor_max_x = 0.0;
    double scissor_max_y = 0.0;
};

inline bool init_soft_mask_sampler(const double mask_matrix[6], bool has_scissor, const double scissor_mm[4],
                                   int mask_w, int mask_h, const std::vector<uint8_t>& alpha,
                                   SoftMaskSampler& out) noexcept
{
    out = SoftMaskSampler{};
    if (mask_w <= 0 || mask_h <= 0) return false;
    const uint64_t need = static_cast<uint64_t>(mask_w) * static_cast<uint64_t>(mask_h);
    if (need > static_cast<uint64_t>(alpha.size())) return false;
    if (!affine_invert(mask_matrix, out.inv)) return false;
    out.w = mask_w;
    out.h = mask_h;
    out.alpha = alpha.data();
    if (has_scissor && scissor_mm != nullptr) {
        const double eps = 1e-7;
        out.has_scissor = true;
        out.scissor_min_x = scissor_mm[0] - eps;
        out.scissor_min_y = scissor_mm[1] - eps;
        out.scissor_max_x = scissor_mm[2] + eps;
        out.scissor_max_y = scissor_mm[3] + eps;
    }
    return true;
}

inline bool soft_mask_sample(const SoftMaskSampler& sampler, double px, double py, uint8_t& out) noexcept
{
    out = 0;
    if (!std::isfinite(px) || !std::isfinite(py)) return false;
    if (sampler.w <= 0 || sampler.h <= 0 || sampler.alpha == nullptr) return false;
    if (sampler.has_scissor && (px < sampler.scissor_min_x || px > sampler.scissor_max_x ||
                                py < sampler.scissor_min_y || py > sampler.scissor_max_y)) {
        return true;
    }
    double u = 0.0;
    double v = 0.0;
    affine_apply(sampler.inv, px, py, u, v);
    if (!std::isfinite(u) || !std::isfinite(v)) return false;
    if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) return true;

    // 像素中心对齐：相同 CTM 与相同尺寸时，目标像素中心精确映射到蒙版像素中心。
    double fx = u * static_cast<double>(sampler.w) - 0.5;
    double fy = v * static_cast<double>(sampler.h) - 0.5;
    const double max_x = static_cast<double>(sampler.w - 1);
    const double max_y = static_cast<double>(sampler.h - 1);
    fx = std::clamp(fx, 0.0, max_x);
    fy = std::clamp(fy, 0.0, max_y);
    const int x0 = static_cast<int>(std::floor(fx));
    const int y0 = static_cast<int>(std::floor(fy));
    const int x1 = std::min(x0 + 1, sampler.w - 1);
    const int y1 = std::min(y0 + 1, sampler.h - 1);
    const double wx = fx - static_cast<double>(x0);
    const double wy = fy - static_cast<double>(y0);
    const auto at = [&sampler](int x, int y) -> double {
        return static_cast<double>(sampler.alpha[static_cast<size_t>(y) * static_cast<size_t>(sampler.w) +
                                                 static_cast<size_t>(x)]);
    };
    const double top = at(x0, y0) * (1.0 - wx) + at(x1, y0) * wx;
    const double bottom = at(x0, y1) * (1.0 - wx) + at(x1, y1) * wx;
    const double value = top * (1.0 - wy) + bottom * wy;
    if (!std::isfinite(value)) return false;
    const long rounded = std::lround(value);
    out = static_cast<uint8_t>(std::clamp<long>(rounded, 0L, 255L));
    return true;
}

inline bool mask_sample_transformed(double px, double py, const double mask_matrix[6],
                                    const double* scissor_mm, int mask_w, int mask_h,
                                    const std::vector<uint8_t>& alpha, uint8_t& out) noexcept
{
    SoftMaskSampler sampler;
    if (!init_soft_mask_sampler(mask_matrix, scissor_mm != nullptr, scissor_mm, mask_w, mask_h, alpha, sampler)) {
        out = 0;
        return false;
    }
    return soft_mask_sample(sampler, px, py, out);
}

// ---------- 偶奇裁剪归一化 ----------
// OFD 与参考渲染器对 Clip/Path@Rule="Even-Odd" 支持不一致，因此偶奇裁剪需在捕获阶段
// 转换为等价 NonZero 轮廓（按包含深度交替方向）。该转换只对“简单且互不相交的层叠
// （laminar）轮廓族”严格等价；任何相交、自交、退化或无法判定包含关系的轮廓都必须
// 显式失败，由调用方回退 COMPLEX_CLIP，禁止静默输出错误裁剪区。

struct FlatPoint {
    double x = 0.0;
    double y = 0.0;
};

struct ClipContour {
    std::vector<model::PathCmd> cmds;
    std::vector<FlatPoint> poly;
    double area2 = 0.0;
    bool closed = false;
};

constexpr double kClipFlatnessMm = 0.002;
constexpr size_t kClipMaxPoints = 4096;       // 单轮廓展开后点数上限
constexpr size_t kClipMaxTotalPoints = 4096;  // 全部轮廓总点数上限（计算前限制）
constexpr size_t kClipMaxContours = 256;      // 偶奇裁剪轮廓数上限（计算前限制）
constexpr int kClipMaxFlattenDepth = 16;

enum class ClipNormalizeStatus { Ok, InvalidGeometry, BudgetExceeded };

// 统一扣减接口：units 超过剩余预算时立即短路并清零剩余；已执行部分的扣减不回退。
inline bool clip_consume_work(size_t& remaining, uint64_t units) noexcept
{
    if (units > static_cast<uint64_t>(remaining)) {
        remaining = 0;
        return false;
    }
    remaining -= static_cast<size_t>(units);
    return true;
}

inline bool same_point(const FlatPoint& a, const FlatPoint& b, double eps = 1e-9) noexcept
{
    return std::fabs(a.x - b.x) <= eps && std::fabs(a.y - b.y) <= eps;
}

// 追加展开点：先检查点数上限并预付 1 单位工作；触顶返回 BudgetExceeded，不再静默 push 近似点。
inline ClipNormalizeStatus append_flat_point(std::vector<FlatPoint>& poly, const FlatPoint& p,
                                             size_t& work_remaining)
{
    if (!poly.empty() && same_point(poly.back(), p)) return ClipNormalizeStatus::Ok;
    if (poly.size() >= kClipMaxPoints) return ClipNormalizeStatus::BudgetExceeded;
    if (!clip_consume_work(work_remaining, 1)) return ClipNormalizeStatus::BudgetExceeded;
    poly.push_back(p);
    return ClipNormalizeStatus::Ok;
}

// 三次贝塞尔展开：每层递归与每个输出点预先计费并立即短路。
// 只有真正平坦（flat）才允许追加终点；深度耗尽仍未平坦、触点数上限或工作预算不足
// 均返回 BudgetExceeded（内部预算，由调用方走 PAGE_BUDGET_EXCEEDED，不得近似成功）。
inline ClipNormalizeStatus flatten_cubic_recursive(std::vector<FlatPoint>& poly, const FlatPoint& p0,
                                                   const FlatPoint& p1, const FlatPoint& p2,
                                                   const FlatPoint& p3, int depth, size_t& work_remaining)
{
    if (!clip_consume_work(work_remaining, 1)) return ClipNormalizeStatus::BudgetExceeded;
    const double dx = p3.x - p0.x;
    const double dy = p3.y - p0.y;
    const double len = std::hypot(dx, dy);
    bool flat = false;
    if (len > 1e-12) {
        const double d1 = std::fabs((p1.x - p0.x) * dy - (p1.y - p0.y) * dx) / len;
        const double d2 = std::fabs((p2.x - p0.x) * dy - (p2.y - p0.y) * dx) / len;
        flat = d1 <= kClipFlatnessMm && d2 <= kClipFlatnessMm;
    }
    else {
        flat = std::hypot(p1.x - p0.x, p1.y - p0.y) <= kClipFlatnessMm &&
               std::hypot(p2.x - p0.x, p2.y - p0.y) <= kClipFlatnessMm;
    }
    if (flat) return append_flat_point(poly, p3, work_remaining);
    if (depth >= kClipMaxFlattenDepth) return ClipNormalizeStatus::BudgetExceeded;
    if (poly.size() >= kClipMaxPoints) return ClipNormalizeStatus::BudgetExceeded;

    const FlatPoint q0{p0.x + 0.5 * (p1.x - p0.x), p0.y + 0.5 * (p1.y - p0.y)};
    const FlatPoint q1{p1.x + 0.5 * (p2.x - p1.x), p1.y + 0.5 * (p2.y - p1.y)};
    const FlatPoint q2{p2.x + 0.5 * (p3.x - p2.x), p2.y + 0.5 * (p3.y - p2.y)};
    const FlatPoint r0{q0.x + 0.5 * (q1.x - q0.x), q0.y + 0.5 * (q1.y - q0.y)};
    const FlatPoint r1{q1.x + 0.5 * (q2.x - q1.x), q1.y + 0.5 * (q2.y - q1.y)};
    const FlatPoint s{r0.x + 0.5 * (r1.x - r0.x), r0.y + 0.5 * (r1.y - r0.y)};
    const ClipNormalizeStatus left =
        flatten_cubic_recursive(poly, p0, q0, r0, s, depth + 1, work_remaining);
    if (left != ClipNormalizeStatus::Ok) return left;
    return flatten_cubic_recursive(poly, s, r1, q2, p3, depth + 1, work_remaining);
}

// 带预算的轮廓解析：逐命令、逐点、逐展开递归计费并在首次越限时立即短路；
// 轮廓数/点数上限与工作预算不足统一归为 BudgetExceeded，真实几何/命令非法归为
// InvalidGeometry。失败时此前已执行步骤的预算扣减保留（失败也计费）。
inline ClipNormalizeStatus parse_clip_contours_checked(const std::vector<model::PathCmd>& cmds,
                                                       std::vector<ClipContour>& out,
                                                       size_t& work_remaining)
{
    out.clear();
    size_t total_points = 0;
    for (const model::PathCmd& c : cmds) {
        // 每条命令先计费：预算不足立即短路，已扣减工作不复原。
        if (!clip_consume_work(work_remaining, 1)) return ClipNormalizeStatus::BudgetExceeded;
        if (c.op == 'M') {
            // 计算（自交/相交/包含/反向）前先限制轮廓数，越限属于内部预算而非几何失败。
            if (out.size() >= kClipMaxContours) return ClipNormalizeStatus::BudgetExceeded;
            if (total_points >= kClipMaxTotalPoints) return ClipNormalizeStatus::BudgetExceeded;
            if (!clip_consume_work(work_remaining, 1)) return ClipNormalizeStatus::BudgetExceeded;
            ClipContour contour;
            contour.cmds.push_back(c);
            contour.poly.push_back(FlatPoint{c.p[0], c.p[1]});
            ++total_points;
            out.push_back(std::move(contour));
        }
        else if (c.op == 'L' || c.op == 'B') {
            if (out.empty()) return ClipNormalizeStatus::InvalidGeometry;
            ClipContour& cur = out.back();
            cur.cmds.push_back(c);
            if (c.op == 'L') {
                const FlatPoint p{c.p[0], c.p[1]};
                if (cur.poly.empty() || !same_point(cur.poly.back(), p)) {
                    if (cur.poly.size() >= kClipMaxPoints || total_points >= kClipMaxTotalPoints) {
                        return ClipNormalizeStatus::BudgetExceeded;
                    }
                    if (!clip_consume_work(work_remaining, 1)) return ClipNormalizeStatus::BudgetExceeded;
                    cur.poly.push_back(p);
                    ++total_points;
                }
            }
            else {
                if (cur.poly.empty()) return ClipNormalizeStatus::InvalidGeometry;
                const FlatPoint prev = cur.poly.back();
                const FlatPoint p1{c.p[0], c.p[1]};
                const FlatPoint p2{c.p[2], c.p[3]};
                const FlatPoint p3{c.p[4], c.p[5]};
                const size_t before = cur.poly.size();
                const ClipNormalizeStatus flat_status =
                    flatten_cubic_recursive(cur.poly, prev, p1, p2, p3, 0, work_remaining);
                if (flat_status != ClipNormalizeStatus::Ok) return flat_status;
                const size_t added = cur.poly.size() - before;
                // 展开点数费用已由 flatten 逐点扣除；此处只做总点数上限分类。
                if (added > kClipMaxTotalPoints - total_points) return ClipNormalizeStatus::BudgetExceeded;
                total_points += added;
            }
            if (cur.poly.size() > kClipMaxPoints) return ClipNormalizeStatus::BudgetExceeded;
        }
        else if (c.op == 'C') {
            if (out.empty()) return ClipNormalizeStatus::InvalidGeometry;
            out.back().closed = true;
            out.back().cmds.push_back(c);
        }
        else {
            return ClipNormalizeStatus::InvalidGeometry;
        }
    }
    if (out.empty()) return ClipNormalizeStatus::InvalidGeometry;
    // 面积计算逐轮廓/逐点预付费，失败同样保留已扣减工作。
    size_t point_count = 0;
    for (const ClipContour& cnt : out) point_count += cnt.poly.size();
    if (!clip_consume_work(work_remaining, point_count)) return ClipNormalizeStatus::BudgetExceeded;
    for (ClipContour& cnt : out) {
        while (cnt.poly.size() > 1 && same_point(cnt.poly.front(), cnt.poly.back())) {
            cnt.poly.pop_back();
        }
        double area2 = 0.0;
        const size_t n = cnt.poly.size();
        if (n >= 3) {
            for (size_t i = 0; i < n; ++i) {
                const FlatPoint& a = cnt.poly[i];
                const FlatPoint& b = cnt.poly[(i + 1) % n];
                area2 += a.x * b.y - b.x * a.y;
            }
        }
        cnt.area2 = area2;
    }
    return ClipNormalizeStatus::Ok;
}

inline bool parse_clip_contours(const std::vector<model::PathCmd>& cmds, std::vector<ClipContour>& out)
{
    size_t unlimited = std::numeric_limits<size_t>::max();
    return parse_clip_contours_checked(cmds, out, unlimited) == ClipNormalizeStatus::Ok;
}

inline std::vector<model::PathCmd> reverse_contour(const ClipContour& c)
{
    struct Seg {
        char op = 'L';
        double start[2] = {0, 0};
        double end[2] = {0, 0};
        double c1[2] = {0, 0};
        double c2[2] = {0, 0};
    };
    std::vector<Seg> segs;
    if (c.cmds.empty()) return {};
    double cur[2] = {c.cmds.front().p[0], c.cmds.front().p[1]};
    for (size_t i = 1; i < c.cmds.size(); ++i) {
        const model::PathCmd& cmd = c.cmds[i];
        if (cmd.op == 'C') continue;
        Seg s;
        s.op = cmd.op;
        s.start[0] = cur[0];
        s.start[1] = cur[1];
        if (cmd.op == 'L') {
            s.end[0] = cmd.p[0];
            s.end[1] = cmd.p[1];
        }
        else if (cmd.op == 'B') {
            s.c1[0] = cmd.p[0];
            s.c1[1] = cmd.p[1];
            s.c2[0] = cmd.p[2];
            s.c2[1] = cmd.p[3];
            s.end[0] = cmd.p[4];
            s.end[1] = cmd.p[5];
        }
        else {
            continue;
        }
        cur[0] = s.end[0];
        cur[1] = s.end[1];
        segs.push_back(s);
    }
    if (segs.empty()) return {};
    std::vector<model::PathCmd> rev;
    model::PathCmd mv;
    mv.op = 'M';
    mv.n = 2;
    mv.p[0] = segs.back().end[0];
    mv.p[1] = segs.back().end[1];
    rev.push_back(mv);
    for (auto it = segs.rbegin(); it != segs.rend(); ++it) {
        model::PathCmd cmd;
        cmd.op = it->op;
        if (it->op == 'L') {
            cmd.n = 2;
            cmd.p[0] = it->start[0];
            cmd.p[1] = it->start[1];
        }
        else {
            cmd.op = 'B';
            cmd.n = 6;
            cmd.p[0] = it->c2[0];
            cmd.p[1] = it->c2[1];
            cmd.p[2] = it->c1[0];
            cmd.p[3] = it->c1[1];
            cmd.p[4] = it->start[0];
            cmd.p[5] = it->start[1];
        }
        rev.push_back(cmd);
    }
    if (c.closed) {
        model::PathCmd close;
        close.op = 'C';
        close.n = 0;
        rev.push_back(close);
    }
    return rev;
}

inline long double cross_ld(const FlatPoint& a, const FlatPoint& b, const FlatPoint& c) noexcept
{
    return static_cast<long double>(b.x - a.x) * static_cast<long double>(c.y - a.y) -
           static_cast<long double>(b.y - a.y) * static_cast<long double>(c.x - a.x);
}

inline bool point_on_segment(const FlatPoint& p, const FlatPoint& a, const FlatPoint& b, long double eps) noexcept
{
    const long double cr = cross_ld(a, b, p);
    if (std::fabs(cr) > eps) return false;
    const long double minx = std::min(a.x, b.x) - 1e-9L;
    const long double maxx = std::max(a.x, b.x) + 1e-9L;
    const long double miny = std::min(a.y, b.y) - 1e-9L;
    const long double maxy = std::max(a.y, b.y) + 1e-9L;
    return p.x >= minx && p.x <= maxx && p.y >= miny && p.y <= maxy;
}

inline bool segments_intersect_or_touch(const FlatPoint& a, const FlatPoint& b, const FlatPoint& c,
                                        const FlatPoint& d) noexcept
{
    const long double min_ab_x = std::min(a.x, b.x);
    const long double max_ab_x = std::max(a.x, b.x);
    const long double min_ab_y = std::min(a.y, b.y);
    const long double max_ab_y = std::max(a.y, b.y);
    const long double min_cd_x = std::min(c.x, d.x);
    const long double max_cd_x = std::max(c.x, d.x);
    const long double min_cd_y = std::min(c.y, d.y);
    const long double max_cd_y = std::max(c.y, d.y);
    const long double bbox_eps = 1e-9L;
    if (max_ab_x < min_cd_x - bbox_eps || max_cd_x < min_ab_x - bbox_eps || max_ab_y < min_cd_y - bbox_eps ||
        max_cd_y < min_ab_y - bbox_eps) {
        return false;
    }
    const long double max_coord = std::max({std::fabs(static_cast<long double>(a.x)),
                                            std::fabs(static_cast<long double>(a.y)),
                                            std::fabs(static_cast<long double>(b.x)),
                                            std::fabs(static_cast<long double>(b.y)),
                                            std::fabs(static_cast<long double>(c.x)),
                                            std::fabs(static_cast<long double>(c.y)),
                                            std::fabs(static_cast<long double>(d.x)),
                                            std::fabs(static_cast<long double>(d.y))});
    const long double scale = 1.0L + max_coord;
    const long double eps = 1e-12L * scale * scale;
    const long double o1 = cross_ld(a, b, c);
    const long double o2 = cross_ld(a, b, d);
    const long double o3 = cross_ld(c, d, a);
    const long double o4 = cross_ld(c, d, b);
    const auto sgn = [eps](long double v) -> int { return v > eps ? 1 : (v < -eps ? -1 : 0); };
    const int s1 = sgn(o1);
    const int s2 = sgn(o2);
    const int s3 = sgn(o3);
    const int s4 = sgn(o4);
    if (s1 == 0 && point_on_segment(c, a, b, eps)) return true;
    if (s2 == 0 && point_on_segment(d, a, b, eps)) return true;
    if (s3 == 0 && point_on_segment(a, c, d, eps)) return true;
    if (s4 == 0 && point_on_segment(b, c, d, eps)) return true;
    return s1 != s2 && s3 != s4;
}

// 相邻边只允许共享唯一端点且不折返重叠；共线折返意味着轮廓自交/退化。
inline bool adjacent_edges_backtrack(const FlatPoint& shared, const FlatPoint& a, const FlatPoint& b) noexcept
{
    const long double max_coord = std::max({std::fabs(static_cast<long double>(shared.x)),
                                            std::fabs(static_cast<long double>(shared.y)),
                                            std::fabs(static_cast<long double>(a.x)),
                                            std::fabs(static_cast<long double>(a.y)),
                                            std::fabs(static_cast<long double>(b.x)),
                                            std::fabs(static_cast<long double>(b.y))});
    const long double scale = 1.0L + max_coord;
    const long double eps = 1e-12L * scale * scale;
    if (std::fabs(cross_ld(shared, a, b)) > eps) return false;
    const long double ax = static_cast<long double>(a.x) - shared.x;
    const long double ay = static_cast<long double>(a.y) - shared.y;
    const long double bx = static_cast<long double>(b.x) - shared.x;
    const long double by = static_cast<long double>(b.y) - shared.y;
    return ax * bx + ay * by > 0.0L;
}

inline bool contour_is_simple(const ClipContour& c)
{
    const std::vector<FlatPoint>& p = c.poly;
    const size_t n = p.size();
    if (n < 3) return false;
    for (size_t i = 0; i < n; ++i) {
        const FlatPoint& a = p[i];
        const FlatPoint& b = p[(i + 1) % n];
        for (size_t j = i + 1; j < n; ++j) {
            const FlatPoint& cc = p[j];
            const FlatPoint& dd = p[(j + 1) % n];
            const bool adjacent = (j == i + 1) || (i == 0 && j == n - 1);
            if (adjacent) {
                if (j == i + 1) {
                    if (adjacent_edges_backtrack(b, a, dd)) return false;
                }
                else {
                    if (adjacent_edges_backtrack(a, b, cc)) return false;
                }
            }
            else if (segments_intersect_or_touch(a, b, cc, dd)) {
                return false;
            }
        }
    }
    return true;
}

enum class PointLocation { Outside, Inside, Boundary };

inline PointLocation locate_point_in_contour(const FlatPoint& p, const ClipContour& c)
{
    const std::vector<FlatPoint>& poly = c.poly;
    const size_t n = poly.size();
    if (n < 3) return PointLocation::Outside;
    const long double max_coord = std::max({std::fabs(static_cast<long double>(p.x)),
                                            std::fabs(static_cast<long double>(p.y)),
                                            1.0L});
    const long double eps = 1e-12L * (1.0L + max_coord) * (1.0L + max_coord);
    bool inside = false;
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        const FlatPoint& a = poly[i];
        const FlatPoint& b = poly[j];
        if (point_on_segment(p, a, b, eps)) return PointLocation::Boundary;
        if (((a.y > p.y) != (b.y > p.y))) {
            const long double xint =
                (static_cast<long double>(b.x - a.x) * static_cast<long double>(p.y - a.y)) /
                    static_cast<long double>(b.y - a.y) +
                static_cast<long double>(a.x);
            if (static_cast<long double>(p.x) < xint) inside = !inside;
        }
    }
    return inside ? PointLocation::Inside : PointLocation::Outside;
}

// 带预算的偶奇裁剪归一化：work_remaining 为调用方剩余工作量，按确定性单位扣减
// （逐命令/逐点/展平递归/轮廓自交检查 n^2/轮廓对 bbox 与线段对比较/包含判定）。预算不足或
// 内部上限（轮廓数、点数、深度耗尽未平坦）返回 BudgetExceeded；真实几何非法返回 InvalidGeometry。
inline ClipNormalizeStatus normalize_even_odd_clip_checked(std::vector<model::PathCmd>& cmds,
                                                            size_t& work_remaining)
{
    // 统一扣减入口：与 clip_consume_work 同义，供后续几何步骤局部使用。
    auto consume = [&work_remaining](uint64_t units) noexcept -> bool {
        return clip_consume_work(work_remaining, units);
    };

    // 解析/展平由 checked 版本逐命令、逐点、逐递归计费，失败也保留已扣减工作。
    std::vector<ClipContour> contours;
    const ClipNormalizeStatus parse_status = parse_clip_contours_checked(cmds, contours, work_remaining);
    if (parse_status != ClipNormalizeStatus::Ok) return parse_status;

    // 先对全部有面积的轮廓做自交/折返检查；自交轮廓即使总面积为 0（如对称 8 字）
    // 也不能按面积符号简单定向，必须显式失败。
    constexpr double kAreaEps = 1e-10;
    std::vector<size_t> active;
    for (size_t i = 0; i < contours.size(); ++i) {
        ClipContour& c = contours[i];
        if (c.poly.size() < 3) continue;
        // contour_is_simple 为 O(n^2) 线段对检查，先按最坏规模计费再执行。
        const uint64_t n = static_cast<uint64_t>(c.poly.size());
        if (!consume(n * n)) return ClipNormalizeStatus::BudgetExceeded;
        if (!contour_is_simple(c)) return ClipNormalizeStatus::InvalidGeometry;
        if (std::fabs(c.area2) <= kAreaEps) continue;
        active.push_back(i);
    }
    if (active.empty()) return ClipNormalizeStatus::InvalidGeometry;

    // 任意两个有效轮廓不得相交或接触，否则包含关系不是“全部在内或全部在外”。
    for (size_t ai = 0; ai < active.size(); ++ai) {
        const ClipContour& a = contours[active[ai]];
        for (size_t bi = ai + 1; bi < active.size(); ++bi) {
            const ClipContour& b = contours[active[bi]];
            const uint64_t na = static_cast<uint64_t>(a.poly.size());
            const uint64_t nb = static_cast<uint64_t>(b.poly.size());
            // bbox 计算与（可能执行的）线段对比较均先计费，避免超预算长循环。
            if (!consume(na + nb)) return ClipNormalizeStatus::BudgetExceeded;
            double abox[4] = {a.poly[0].x, a.poly[0].y, a.poly[0].x, a.poly[0].y};
            double bbox[4] = {b.poly[0].x, b.poly[0].y, b.poly[0].x, b.poly[0].y};
            for (const FlatPoint& p : a.poly) {
                abox[0] = std::min(abox[0], p.x);
                abox[1] = std::min(abox[1], p.y);
                abox[2] = std::max(abox[2], p.x);
                abox[3] = std::max(abox[3], p.y);
            }
            for (const FlatPoint& p : b.poly) {
                bbox[0] = std::min(bbox[0], p.x);
                bbox[1] = std::min(bbox[1], p.y);
                bbox[2] = std::max(bbox[2], p.x);
                bbox[3] = std::max(bbox[3], p.y);
            }
            if (abox[2] < bbox[0] - 1e-9 || bbox[2] < abox[0] - 1e-9 || abox[3] < bbox[1] - 1e-9 ||
                bbox[3] < abox[1] - 1e-9) {
                continue;
            }
            if (!consume(na * nb)) return ClipNormalizeStatus::BudgetExceeded;
            for (size_t i = 0; i < a.poly.size(); ++i) {
                const FlatPoint& a0 = a.poly[i];
                const FlatPoint& a1 = a.poly[(i + 1) % a.poly.size()];
                for (size_t j = 0; j < b.poly.size(); ++j) {
                    const FlatPoint& b0 = b.poly[j];
                    const FlatPoint& b1 = b.poly[(j + 1) % b.poly.size()];
                    if (segments_intersect_or_touch(a0, a1, b0, b1)) {
                        return ClipNormalizeStatus::InvalidGeometry;
                    }
                }
            }
        }
    }

    std::vector<model::PathCmd> normalized;
    for (size_t idx : active) {
        const ClipContour& c = contours[idx];
        int depth = 0;
        for (size_t other : active) {
            if (other == idx) continue;
            // 每次包含判定 O(other.poly.size())，逐次计费。
            if (!consume(static_cast<uint64_t>(contours[other].poly.size()))) {
                return ClipNormalizeStatus::BudgetExceeded;
            }
            const PointLocation loc0 = locate_point_in_contour(c.poly.front(), contours[other]);
            if (loc0 == PointLocation::Boundary) return ClipNormalizeStatus::InvalidGeometry;
            if (c.poly.size() > 1) {
                if (!consume(static_cast<uint64_t>(contours[other].poly.size()))) {
                    return ClipNormalizeStatus::BudgetExceeded;
                }
                const PointLocation loc1 = locate_point_in_contour(c.poly[1], contours[other]);
                if (loc1 == PointLocation::Boundary) return ClipNormalizeStatus::InvalidGeometry;
                if (loc0 != loc1) return ClipNormalizeStatus::InvalidGeometry;
            }
            if (loc0 == PointLocation::Inside) ++depth;
        }
        const bool reverse = c.area2 > 0.0 ? (depth % 2 == 1) : (depth % 2 == 0);
        if (!consume(static_cast<uint64_t>(c.cmds.size()))) return ClipNormalizeStatus::BudgetExceeded;
        const std::vector<model::PathCmd> piece = reverse ? reverse_contour(c) : c.cmds;
        normalized.insert(normalized.end(), piece.begin(), piece.end());
    }
    if (normalized.empty()) return ClipNormalizeStatus::InvalidGeometry;
    cmds = std::move(normalized);
    return ClipNormalizeStatus::Ok;
}

// 兼容既有调用：不设工作量上限，仅返回是否归一化成功。
inline bool normalize_even_odd_clip(std::vector<model::PathCmd>& cmds)
{
    size_t unlimited = std::numeric_limits<size_t>::max();
    return normalize_even_odd_clip_checked(cmds, unlimited) == ClipNormalizeStatus::Ok;
}

}  // namespace ofdium::engine::detail
