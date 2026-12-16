#include "nesting_ring_filter.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace nesting {

namespace {

constexpr double kEps          = 1e-6;    // 几何容差
constexpr double kBboxEq       = 0.1;     // 包围盒近似相等阈值 (mm)
constexpr double kBoundaryTol  = 0.05;    // 顶点在边界上的容差 (mm)
constexpr double kContainRatio = 0.8;     // 包含判定：≥80%顶点在内即可

// ── 有符号面积 ─────────────────────────────────────────────────────
double signed_area(const std::vector<common::Point> &ring) {
    if (ring.size() < 3) return 0.0;
    double sa = 0.0;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const auto &a = ring[i];
        const auto &b = ring[(i + 1) % ring.size()];
        sa += a.x * b.y - b.x * a.y;
    }
    return sa * 0.5;
}

// ── 射线法 point-in-polygon（兼容闭合/非闭合环）────────────────────
bool point_in_ring(const common::Point &pt, const std::vector<common::Point> &ring) {
    const std::size_t n = ring.size();
    if (n < 3) return false;
    bool inside = false;
    for (std::size_t i = 0; i < n; ++i) {
        const auto &a = ring[i];
        const auto &b = ring[(i + 1) % n];
        const double dy = b.y - a.y;
        if (((a.y > pt.y) != (b.y > pt.y)) &&
            (pt.x < (b.x - a.x) * (pt.y - a.y) / (std::abs(dy) < kEps ? kEps : dy) + a.x))
            inside = !inside;
    }
    return inside;
}

// ── 点到线段最短距离 ───────────────────────────────────────────────
double point_seg_dist(const common::Point &p,
                      const common::Point &a, const common::Point &b) {
    double dx = b.x - a.x, dy = b.y - a.y;
    double len2 = dx * dx + dy * dy;
    if (len2 < kEps * kEps) {
        double ex = p.x - a.x, ey = p.y - a.y;
        return std::sqrt(ex * ex + ey * ey);
    }
    double t = ((p.x - a.x) * dx + (p.y - a.y) * dy) / len2;
    t = std::max(0.0, std::min(1.0, t));
    double cx = a.x + t * dx, cy = a.y + t * dy;
    double ex = p.x - cx, ey = p.y - cy;
    return std::sqrt(ex * ex + ey * ey);
}

// ── 点是否在环的边界附近（容差内）──────────────────────────────────
bool point_on_boundary(const common::Point &pt,
                       const std::vector<common::Point> &ring) {
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i)
        if (point_seg_dist(pt, ring[i], ring[(i + 1) % n]) < kBoundaryTol)
            return true;
    return false;
}

// ── 点在环内部或边界附近 ───────────────────────────────────────────
bool point_in_or_on_ring(const common::Point &pt,
                         const std::vector<common::Point> &ring) {
    if (point_in_ring(pt, ring)) return true;       // 先做快速射线法
    return point_on_boundary(pt, ring);              // 仅外部点才查边界
}

// ── 多边形质心 ─────────────────────────────────────────────────────
common::Point centroid_of(const std::vector<common::Point> &ring) {
    if (ring.size() < 3) return ring.empty() ? common::Point{} : ring.front();
    double cx = 0.0, cy = 0.0, area = 0.0;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const auto &a = ring[i];
        const auto &b = ring[(i + 1) % ring.size()];
        const auto cross = a.x * b.y - b.x * a.y;
        cx += (a.x + b.x) * cross;
        cy += (a.y + b.y) * cross;
        area += cross;
    }
    area *= 0.5;
    if (std::abs(area) < 1e-12) return ring.front();
    return {cx / (6.0 * area), cy / (6.0 * area)};
}

// ── 稳健包含测试 ───────────────────────────────────────────────────
//  ① 质心在外环内（强信号 + 快速排除）
//  ② ≥ kContainRatio 比例的顶点在外环内或边界附近
//  兼顾效率与鲁棒性，容忍部分重叠/精度误差
// ──────────────────────────────────────────────────────────────────
bool ring_robustly_contains(const std::vector<common::Point> &outer,
                            const std::vector<common::Point> &inner,
                            const common::Point &innerCentroid) {
    // ① 质心预检：O(V_outer)，快速排除绝大多数无关对
    if (!point_in_or_on_ring(innerCentroid, outer)) return false;

    // ② 统计在内/边界顶点比例
    int inside = 0;
    for (const auto &pt : inner)
        if (point_in_or_on_ring(pt, outer)) ++inside;

    return static_cast<double>(inside) /
               static_cast<double>(inner.size()) >= kContainRatio;
}

// ── 包围盒 ─────────────────────────────────────────────────────────
struct BBox { double minX, minY, maxX, maxY; };

BBox compute_bbox(const std::vector<common::Point> &ring) {
    BBox bb{1e18, 1e18, -1e18, -1e18};
    for (const auto &p : ring) {
        bb.minX = std::min(bb.minX, p.x);  bb.minY = std::min(bb.minY, p.y);
        bb.maxX = std::max(bb.maxX, p.x);  bb.maxY = std::max(bb.maxY, p.y);
    }
    return bb;
}

// AABB 包含（带容差，容忍部分重叠导致的微小偏出）
bool bbox_contains_tol(const BBox &outer, const BBox &inner, double tol) {
    return outer.minX <= inner.minX + tol && outer.minY <= inner.minY + tol &&
           outer.maxX >= inner.maxX - tol && outer.maxY >= inner.maxY - tol;
}

// ── 两个环是否近似相同（面积 + 包围盒）──────────────────────────────
bool rings_near_equal(double areaA, const BBox &bbA, double areaB, const BBox &bbB) {
    if (std::abs(areaA - areaB) > std::max(areaA, areaB) * 0.005) return false;
    return std::abs(bbA.minX - bbB.minX) <= kBboxEq &&
           std::abs(bbA.minY - bbB.minY) <= kBboxEq &&
           std::abs(bbA.maxX - bbB.maxX) <= kBboxEq &&
           std::abs(bbA.maxY - bbB.maxY) <= kBboxEq;
}

// ── 环节点 ─────────────────────────────────────────────────────────
struct RingNode {
    double        area   = 0.0;
    BBox          bbox;
    common::Point centroid;
    int           parentIndex = -1;
    int           childCount  = 0;
    bool          isDuplicate = false;
    const std::vector<common::Point> *points = nullptr;
};

}  // namespace

void filter_nesting_rings(common::ContourGeometry &geom) {
    // 1. 收集所有环
    std::vector<const std::vector<common::Point> *> allRings;
    allRings.reserve(geom.outerContours.size() + geom.holes.size());
    for (const auto &o : geom.outerContours) allRings.push_back(&o);
    for (const auto &h : geom.holes)         allRings.push_back(&h);

    if (allRings.size() <= 1) return;

    // 2. 构建节点（面积 + 包围盒 + 质心）
    std::vector<RingNode> nodes(allRings.size());
    for (std::size_t i = 0; i < allRings.size(); ++i) {
        nodes[i].area     = std::abs(signed_area(*allRings[i]));
        nodes[i].bbox     = compute_bbox(*allRings[i]);
        nodes[i].centroid = centroid_of(*allRings[i]);
        nodes[i].points   = allRings[i];
    }

    // 3. 按面积降序排列
    std::sort(nodes.begin(), nodes.end(),
        [](const RingNode &a, const RingNode &b) { return a.area > b.area; });

    // 4. 去重：完全重叠的环只保留第一个
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].isDuplicate || nodes[i].area < kEps) continue;
        for (std::size_t j = i + 1; j < nodes.size(); ++j) {
            if (nodes[j].isDuplicate) continue;
            if (rings_near_equal(nodes[i].area, nodes[i].bbox,
                                  nodes[j].area, nodes[j].bbox))
                nodes[j].isDuplicate = true;
        }
    }

    // 5. 构建 parent-child 树
    //    从 i-1 向 0 搜索（面积从小到大），找到最小包含环作为直接父节点
    //    三级过滤：AABB(带容差) → 质心预检 → 多数顶点稳健包含
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].isDuplicate) continue;
        for (int ji = static_cast<int>(i) - 1; ji >= 0; --ji) {
            if (nodes[ji].isDuplicate) continue;
            // ① AABB 带容差预筛（O(1)）
            if (!bbox_contains_tol(nodes[ji].bbox, nodes[i].bbox, kBoundaryTol))
                continue;
            // ② 面积必须明显更大
            if (nodes[ji].area <= nodes[i].area * 1.001) continue;
            // ③ 稳健包含（质心预检 + 多数顶点）
            if (ring_robustly_contains(*nodes[ji].points, *nodes[i].points,
                                        nodes[i].centroid)) {
                nodes[i].parentIndex = ji;
                ++nodes[ji].childCount;
                break;  // 找到最小父节点，停止
            }
        }
    }

    // 6. 分类：根 → 外轮廓，叶子 → 空洞，中间 → 丢弃
    std::vector<std::vector<common::Point>> newOuter;
    std::vector<std::vector<common::Point>> newHoles;

    for (const auto &node : nodes) {
        if (node.isDuplicate || node.area < kEps) continue;
        if (node.parentIndex == -1) {
            newOuter.push_back(*node.points);     // 根：外轮廓
        } else if (node.childCount == 0) {
            newHoles.push_back(*node.points);     // 叶子：空洞
        }
        // else: 中间环（台阶）→ 丢弃
    }

    geom.outerContours = std::move(newOuter);
    geom.holes         = std::move(newHoles);
}

}  // namespace nesting
