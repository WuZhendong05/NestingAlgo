#include "entity_dedup.h"

#include "../common/logging.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace contour {

namespace {

struct BBox {
    double minx = std::numeric_limits<double>::infinity();
    double miny = std::numeric_limits<double>::infinity();
    double maxx = -std::numeric_limits<double>::infinity();
    double maxy = -std::numeric_limits<double>::infinity();
    bool valid = false;
};

BBox compute_bbox(const std::vector<Point> &pts) {
    BBox bb;
    for (const auto &p : pts) {
        bb.minx = std::min(bb.minx, p.x);
        bb.miny = std::min(bb.miny, p.y);
        bb.maxx = std::max(bb.maxx, p.x);
        bb.maxy = std::max(bb.maxy, p.y);
    }
    bb.valid = !pts.empty() && bb.minx <= bb.maxx && bb.miny <= bb.maxy;
    return bb;
}

bool bbox_overlap(const BBox &a, const BBox &b, double tol) {
    return !(a.maxx < b.minx - tol || b.maxx < a.minx - tol ||
             a.maxy < b.miny - tol || b.maxy < a.miny - tol);
}

double path_length(const std::vector<Point> &pts) {
    double total = 0.0;
    for (std::size_t i = 1; i < pts.size(); ++i) {
        total += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
    }
    return total;
}

bool vertices_equal(const std::vector<Point> &a, const std::vector<Point> &b, double tol) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a[i].x - b[i].x) > tol || std::abs(a[i].y - b[i].y) > tol) return false;
    }
    return true;
}

bool vertices_equal_reverse(const std::vector<Point> &a, const std::vector<Point> &b, double tol) {
    if (a.size() != b.size()) return false;
    const std::size_t n = a.size();
    for (std::size_t i = 0; i < n; ++i) {
        const auto &pa = a[i];
        const auto &pb = b[n - 1 - i];
        if (std::abs(pa.x - pb.x) > tol || std::abs(pa.y - pb.y) > tol) return false;
    }
    return true;
}

std::vector<Point> resample_path(const std::vector<Point> &pts, int count) {
    std::vector<Point> out;
    if (pts.empty() || count <= 0) return out;
    if (count == 1) { out.push_back(pts.front()); return out; }
    std::vector<double> seglen(pts.size(), 0.0);
    double total = 0.0;
    for (std::size_t i = 1; i < pts.size(); ++i) {
        total += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
        seglen[i] = total;
    }
    if (total <= 0.0) { out.assign(static_cast<std::size_t>(count), pts.front()); return out; }
    out.reserve(static_cast<std::size_t>(count));
    for (int s = 0; s < count; ++s) {
        double t = static_cast<double>(s) / static_cast<double>(count - 1) * total;
        std::size_t idx = 1;
        while (idx < seglen.size() && seglen[idx] < t) ++idx;
        if (idx >= seglen.size()) { out.push_back(pts.back()); continue; }
        const double prev = seglen[idx - 1];
        const double next = seglen[idx];
        const double local = (next - prev) > 0.0 ? (t - prev) / (next - prev) : 0.0;
        const auto &p0 = pts[idx - 1];
        const auto &p1 = pts[idx];
        out.push_back({(1.0 - local) * p0.x + local * p1.x, (1.0 - local) * p0.y + local * p1.y});
    }
    return out;
}

double max_sample_distance(const std::vector<Point> &a, const std::vector<Point> &b) {
    double maxd = 0.0;
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        maxd = std::max(maxd, std::hypot(a[i].x - b[i].x, a[i].y - b[i].y));
    }
    return maxd;
}

// ── 共线单段直线 Point 运算（dedup.cpp 内部自用，不依赖 intersect_truncate） ──
inline Point sub_pt(const Point &a, const Point &b) { return {a.x - b.x, a.y - b.y}; }
inline double dot_pt(const Point &a, const Point &b) { return a.x * b.x + a.y * b.y; }
inline double perp_dot_pt(const Point &u, const Point &v) { return u.x * v.y - u.y * v.x; }
inline double length_pt(const Point &v) { return std::hypot(v.x, v.y); }

// 共线包含合并结果：仅处理严格包含/完全重叠；部分重叠保守不合并。
struct CollinearResult {
    bool overlap = false;  // 共线且有实质重叠
    bool killB = false;    // B 整条删除（B 被 A 包含，或与 A 完全重叠且 A 较长/等长）
    bool killA = false;    // A 整条删除（A 被 B 包含）
};

// 判定两条单段直线 A=(a0→a1)、B=(b0→b1) 是否共线且一条被另一条包含。
// 共线容差: |perp_dot(du, b-a0)| ≤ collinear_tol · max(1, |du|)（参考 intersect_truncate L277）。
// 重叠容差: 区间交集长度 > min_overlap_len（纯端点相触不算）。
CollinearResult merge_collinear_segments(const Point &a0, const Point &a1,
                                         const Point &b0, const Point &b1,
                                         double collinear_tol,
                                         double min_overlap_len) {
    CollinearResult r;
    const Point du = sub_pt(a1, a0);
    const double duL = length_pt(du);
    if (duL <= 1e-15) return r;  // A 零长度
    const double scale = std::max(1.0, duL);
    const double perp_limit = collinear_tol * scale + 1e-12;
    const Point wb0 = sub_pt(b0, a0);
    const Point wb1 = sub_pt(b1, a0);
    // 1. 共线判定：B 两端点到 A 所在直线的垂直距离都 ≤ perp_limit
    if (std::abs(perp_dot_pt(du, wb0)) > perp_limit ||
        std::abs(perp_dot_pt(du, wb1)) > perp_limit) {
        return r;  // 不共线
    }
    // 2. 投影到 du 参数轴：A 区间归一为 [0,1]
    const double duL2 = dot_pt(du, du);
    if (duL2 <= 1e-18) return r;
    const double tb0 = dot_pt(wb0, du) / duL2;
    const double tb1 = dot_pt(wb1, du) / duL2;
    const double tb_min = std::min(tb0, tb1);
    const double tb_max = std::max(tb0, tb1);
    // 3. 区间交集（A=[0,1] 与 B=[tb_min,tb_max]）
    const double lo = std::max(0.0, tb_min);
    const double hi = std::min(1.0, tb_max);
    if ((hi - lo) * duL <= min_overlap_len) return r;  // 无实质重叠（端点相触/不相交）
    r.overlap = true;
    // 4. 包含判定（参数域容差，由 min_overlap_len 转换）
    const double eps_param = min_overlap_len / std::max(1.0, duL);
    const bool b_in_a = (tb_min >= -eps_param) && (tb_max <= 1.0 + eps_param);
    const bool a_in_b = (0.0 >= tb_min - eps_param) && (1.0 <= tb_max + eps_param);
    if (b_in_a && a_in_b) {
        // 完全重叠：删较短者（等长删 B，与 pick_remove 一致）
        const double lenB = length_pt(sub_pt(b1, b0));
        if (lenB <= duL) r.killB = true;
        else r.killA = true;
    } else if (b_in_a) {
        r.killB = true;  // B 被 A 包含 → 删 B 保 A（短线藏长线）
    } else if (a_in_b) {
        r.killA = true;  // A 被 B 包含 → 删 A 保 B
    } else {
        // 部分重叠（各有非重叠尾段）：保守不合并，交给 intersect_truncate 兜底
        r.overlap = false;
    }
    return r;
}

// 重复图元剔除时保留路径更长的一方，避免主轮廓被截断；等长剔除后者。
std::size_t pick_remove(std::size_t i, std::size_t j, double len_i, double len_j) {
    if (len_i + 1e-12 < len_j) return i;
    return j;
}

struct PathInfo {
    std::size_t idx = 0;
    double length = 0.0;
    BBox bbox;
};

}  // namespace

std::vector<ParsedContourPath> dedup_contour_paths(
    const std::vector<ParsedContourPath> &paths,
    const EntityDedupConfig &config,
    EntityDedupStats *stats) {
    EntityDedupStats local;
    local.input_count = paths.size();

    std::vector<bool> dead(paths.size(), false);

    // ── 阶段1：零长度图元剔除 ─────────────────────────────────────
    if (config.remove_zero_length) {
        for (std::size_t i = 0; i < paths.size(); ++i) {
            const auto &v = paths[i].polyline.vertices;
            if (v.size() < 2 || path_length(v) < config.zero_length_tol) {
                dead[i] = true;
                ++local.removed_zero_length;
            }
        }
    }

    // ── 阶段2+3：BBox 加速成对去重(完全相同 / 反向重复 / 近似相同) ─
    std::vector<PathInfo> infos;
    infos.reserve(paths.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (dead[i]) continue;
        PathInfo info;
        info.idx = i;
        info.length = path_length(paths[i].polyline.vertices);
        info.bbox = compute_bbox(paths[i].polyline.vertices);
        infos.push_back(std::move(info));
    }
    std::sort(infos.begin(), infos.end(),
              [](const PathInfo &a, const PathInfo &b) { return a.bbox.minx < b.bbox.minx; });

    const double pair_tol = config.same_point_tol;
    const double near_tol = config.near_overlap_tol;

    for (std::size_t ii = 0; ii < infos.size(); ++ii) {
        const std::size_t i = infos[ii].idx;
        if (dead[i]) continue;
        const auto &va = paths[i].polyline.vertices;
        const double len_i = infos[ii].length;

        for (std::size_t jj = ii + 1; jj < infos.size(); ++jj) {
            const std::size_t j = infos[jj].idx;
            if (dead[j]) continue;
            // bbox x 快速终止：后续都不可能相交
            if (infos[jj].bbox.minx > infos[ii].bbox.maxx + near_tol) break;
            if (!bbox_overlap(infos[ii].bbox, infos[jj].bbox, near_tol)) continue;

            const auto &vb = paths[j].polyline.vertices;
            const double len_j = infos[jj].length;
            std::size_t remove_idx = paths.size();  // sentinel: none

            if (config.remove_exact_duplicates && va.size() == vb.size() &&
                vertices_equal(va, vb, pair_tol)) {
                remove_idx = pick_remove(i, j, len_i, len_j);
                ++local.removed_exact;
            } else if (config.remove_reverse_duplicates && va.size() == vb.size() &&
                       vertices_equal_reverse(va, vb, pair_tol)) {
                remove_idx = pick_remove(i, j, len_i, len_j);
                ++local.removed_reverse;
            } else if (config.remove_near_duplicates && config.resample_count > 1) {
                const auto sa = resample_path(va, config.resample_count);
                const auto sb = resample_path(vb, config.resample_count);
                if (sa.size() == static_cast<std::size_t>(config.resample_count) &&
                    sb.size() == static_cast<std::size_t>(config.resample_count)) {
                    if (max_sample_distance(sa, sb) <= near_tol) {
                        remove_idx = pick_remove(i, j, len_i, len_j);
                        ++local.removed_near;
                    }
                }
            }

            // 共线单段直线重叠/包含合并（独立判断，不与 near 互斥：
            // near 要求等长重采样逐点对应，对"长线包含短线"无能为力）
            if (remove_idx >= paths.size() &&
                config.merge_collinear_overlap &&
                va.size() == 2 && vb.size() == 2) {
                auto res = merge_collinear_segments(va[0], va[1], vb[0], vb[1],
                                                    config.collinear_tol,
                                                    config.min_overlap_len);
                if (res.overlap) {
                    if (res.killB) { remove_idx = j; ++local.removed_collinear; }
                    else if (res.killA) { remove_idx = i; ++local.removed_collinear; }
                }
            }

            if (remove_idx < paths.size()) {
                dead[remove_idx] = true;
                if (remove_idx == i) break;  // i 已剔除，终止内层
            }
        }
    }

    // ── 构建输出 ───────────────────────────────────────────────────
    std::vector<ParsedContourPath> result;
    result.reserve(paths.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (!dead[i]) result.push_back(paths[i]);
    }
    local.output_count = result.size();

    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("entity_dedup_completed")},
        {"inputCount", common::json_value(local.input_count)},
        {"removedZeroLength", common::json_value(local.removed_zero_length)},
        {"removedExact", common::json_value(local.removed_exact)},
        {"removedReverse", common::json_value(local.removed_reverse)},
        {"removedNear", common::json_value(local.removed_near)},
        {"removedCollinear", common::json_value(local.removed_collinear)},
        {"outputCount", common::json_value(local.output_count)});

    if (stats != nullptr) *stats = local;
    return result;
}

}  // namespace contour
