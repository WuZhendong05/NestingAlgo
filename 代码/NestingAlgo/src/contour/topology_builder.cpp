#include "topology_builder.h"

#include "../common/logging.h"

#include <algorithm>
#include <cmath>
#include <map>

using Json = nlohmann::ordered_json;

namespace contour
{

  // ═════════════════════════════════════════════════════════════════════
  //  Internal helpers for half-edge topology
  // ═════════════════════════════════════════════════════════════════════
  namespace
  {

    // ═════════════════════════════════════════════════════════════════════
    //  Ring parent/child classification (ported from tree_temp/nesting_ring_filter.cpp)
    //
    //  Builds a direct-parent tree over the deduplicated cycles (by area,
    //  AABB containment pre-filter, then robust majority-vertex containment)
    //  and classifies each ring into exactly one of three buckets:
    //    - root   (no parent)            -> outer contour
    //    - leaf   (has parent, no child) -> hole
    //    - middle (has parent and child) -> discarded, does not participate
    //      in outer_contours/holes or downstream area calculations.
    // ═════════════════════════════════════════════════════════════════════

    constexpr double kRingEps          = 1e-6;  // 几何容差
    constexpr double kRingBboxEq       = 0.1;   // 包围盒近似相等阈值 (mm)
    constexpr double kRingBoundaryTol  = 0.05;  // 顶点在边界上的容差 (mm)
    constexpr double kRingContainRatio = 0.8;   // 包含判定：≥80%顶点在内即可

    bool ring_point_in(const Point& pt, const std::vector<Point>& ring)
    {
      const std::size_t n = ring.size();
      if (n < 3)
        return false;
      bool inside = false;
      for (std::size_t i = 0; i < n; ++i) {
        const auto&  a  = ring[i];
        const auto&  b  = ring[(i + 1) % n];
        const double dy = b.y - a.y;
        if (((a.y > pt.y) != (b.y > pt.y)) &&
            (pt.x < (b.x - a.x) * (pt.y - a.y) / (std::abs(dy) < kRingEps ? kRingEps : dy) + a.x))
          inside = !inside;
      }
      return inside;
    }

    double ring_point_seg_dist(const Point& p, const Point& a, const Point& b)
    {
      double dx = b.x - a.x, dy = b.y - a.y;
      double len2 = dx * dx + dy * dy;
      if (len2 < kRingEps * kRingEps) {
        double ex = p.x - a.x, ey = p.y - a.y;
        return std::sqrt(ex * ex + ey * ey);
      }
      double t = ((p.x - a.x) * dx + (p.y - a.y) * dy) / len2;
      t        = std::max(0.0, std::min(1.0, t));
      double cx = a.x + t * dx, cy = a.y + t * dy;
      double ex = p.x - cx, ey = p.y - cy;
      return std::sqrt(ex * ex + ey * ey);
    }

    bool ring_point_on_boundary(const Point& pt, const std::vector<Point>& ring)
    {
      const std::size_t n = ring.size();
      for (std::size_t i = 0; i < n; ++i)
        if (ring_point_seg_dist(pt, ring[i], ring[(i + 1) % n]) < kRingBoundaryTol)
          return true;
      return false;
    }

    bool ring_point_in_or_on(const Point& pt, const std::vector<Point>& ring)
    {
      if (ring_point_in(pt, ring))
        return true;
      return ring_point_on_boundary(pt, ring);
    }

    Point ring_centroid(const std::vector<Point>& ring)
    {
      if (ring.size() < 3)
        return ring.empty() ? Point{} : ring.front();
      double cx = 0.0, cy = 0.0, area = 0.0;
      for (std::size_t i = 0; i < ring.size(); ++i) {
        const auto& a     = ring[i];
        const auto& b     = ring[(i + 1) % ring.size()];
        const auto  cross = a.x * b.y - b.x * a.y;
        cx += (a.x + b.x) * cross;
        cy += (a.y + b.y) * cross;
        area += cross;
      }
      area *= 0.5;
      if (std::abs(area) < 1e-12)
        return ring.front();
      return {cx / (6.0 * area), cy / (6.0 * area)};
    }

    // 稳健包含测试：① 质心在外环内（强信号+快速排除） ② ≥80%顶点在外环内或边界附近
    bool ring_robustly_contains(const std::vector<Point>& outer,
                                const std::vector<Point>& inner,
                                const Point&               innerCentroid)
    {
      if (!ring_point_in_or_on(innerCentroid, outer))
        return false;
      int inside = 0;
      for (const auto& pt : inner)
        if (ring_point_in_or_on(pt, outer))
          ++inside;
      return static_cast<double>(inside) / static_cast<double>(inner.size()) >= kRingContainRatio;
    }

    struct RingBBox {
      double minX, minY, maxX, maxY;
    };

    RingBBox ring_bbox(const std::vector<Point>& ring)
    {
      RingBBox bb{1e18, 1e18, -1e18, -1e18};
      for (const auto& p : ring) {
        bb.minX = std::min(bb.minX, p.x);
        bb.minY = std::min(bb.minY, p.y);
        bb.maxX = std::max(bb.maxX, p.x);
        bb.maxY = std::max(bb.maxY, p.y);
      }
      return bb;
    }

    bool ring_bbox_contains_tol(const RingBBox& outer, const RingBBox& inner, double tol)
    {
      return outer.minX <= inner.minX + tol && outer.minY <= inner.minY + tol &&
             outer.maxX >= inner.maxX - tol && outer.maxY >= inner.maxY - tol;
    }

    // 两个环是否近似相同（面积差<0.5% + 包围盒边界差<0.1mm）——阈值与
    // tree_temp/nesting_ring_filter.cpp 保持一致，不做调整。
    bool rings_near_equal(double areaA, const RingBBox& bbA, double areaB, const RingBBox& bbB)
    {
      if (std::abs(areaA - areaB) > std::max(areaA, areaB) * 0.005)
        return false;
      return std::abs(bbA.minX - bbB.minX) <= kRingBboxEq &&
             std::abs(bbA.minY - bbB.minY) <= kRingBboxEq &&
             std::abs(bbA.maxX - bbB.maxX) <= kRingBboxEq &&
             std::abs(bbA.maxY - bbB.maxY) <= kRingBboxEq;
    }

    enum class RingKind { Outer, Hole, Discard };

    struct RingClassification {
      RingKind kind = RingKind::Discard;
    };

    // 输入 @p cycles 必须已按面积降序排列。为每个环找到"直接父节点"（面积
    // 最小的、仍然包含它的环），再按 无父=外轮廓 / 有父无子=内孔 /
    // 有父有子=丢弃 三分类，不做深度奇偶或多级特殊处理。
    template <typename Cycle>
    std::vector<RingClassification> classify_rings_by_parent_tree(const std::vector<Cycle>& cycles)
    {
      const std::size_t     n = cycles.size();
      std::vector<RingBBox> bboxes(n);
      std::vector<Point>    centroids(n);
      std::vector<bool>     isDuplicate(n, false);
      std::vector<int>      parentIndex(n, -1);
      std::vector<int>      childCount(n, 0);

      for (std::size_t i = 0; i < n; ++i) {
        bboxes[i]    = ring_bbox(cycles[i].pts);
        centroids[i] = ring_centroid(cycles[i].pts);
      }

      // 去重：与更大的环几乎完全重合的环视为重复，不参与父子树构建/分类。
      for (std::size_t i = 0; i < n; ++i) {
        if (isDuplicate[i] || cycles[i].area < kRingEps)
          continue;
        for (std::size_t j = i + 1; j < n; ++j) {
          if (isDuplicate[j])
            continue;
          if (rings_near_equal(cycles[i].area, bboxes[i], cycles[j].area, bboxes[j]))
            isDuplicate[j] = true;
        }
      }

      // 构建 parent-child 树：从 i-1 向 0 搜索（面积从小到大），
      // 找到最小的、仍然包含 i 的环作为其直接父节点。
      for (std::size_t i = 0; i < n; ++i) {
        if (isDuplicate[i])
          continue;
        for (int ji = static_cast<int>(i) - 1; ji >= 0; --ji) {
          if (isDuplicate[static_cast<std::size_t>(ji)])
            continue;
          if (!ring_bbox_contains_tol(bboxes[static_cast<std::size_t>(ji)], bboxes[i], kRingBoundaryTol))
            continue;
          if (cycles[static_cast<std::size_t>(ji)].area <= cycles[i].area * 1.001)
            continue;
          if (ring_robustly_contains(cycles[static_cast<std::size_t>(ji)].pts, cycles[i].pts, centroids[i])) {
            parentIndex[i] = ji;
            ++childCount[static_cast<std::size_t>(ji)];
            break;
          }
        }
      }

      std::vector<RingClassification> result(n);
      for (std::size_t i = 0; i < n; ++i) {
        if (isDuplicate[i] || cycles[i].area < kRingEps) {
          result[i].kind = RingKind::Discard;
        } else if (parentIndex[i] == -1) {
          result[i].kind = RingKind::Outer;
        } else if (childCount[i] == 0) {
          result[i].kind = RingKind::Hole;
        } else {
          result[i].kind = RingKind::Discard;  // 中间环（既有父也有子）
        }
      }
      return result;
    }

  }  // namespace

  static ContourDocument trace_rings(const std::vector<ParsedContourPath>& paths)
  {
    constexpr double kPi = 3.14159265358979323846;

    // ── Step 1: Extract raw segments from all paths ────────────────
    struct RawSeg {
      Point a, b;
    };
    std::vector<RawSeg> rawSegs;
    for (const auto& path : paths) {
      const auto& pts = path.polyline.vertices;
      if (pts.size() < 2)
        continue;
      for (std::size_t i = 0; i + 1 < pts.size(); ++i)
        rawSegs.push_back({pts[i], pts[i + 1]});
    }
    if (rawSegs.empty())
      return {};

    // ── Step 2: Snap vertices to 1e-3 grid ─────────────────────────
    auto snapKey = [](const Point& p) -> std::pair<long long, long long> {
      return {static_cast<long long>(std::round(p.x * 1e3)),
              static_cast<long long>(std::round(p.y * 1e3))};
    };
    std::map<std::pair<long long, long long>, int> snapToIdx;
    std::vector<Point>                             verts;
    auto                                           getVert = [&](const Point& p) -> int {
      auto key = snapKey(p);
      auto it  = snapToIdx.find(key);
      if (it != snapToIdx.end())
        return it->second;
      int idx        = static_cast<int>(verts.size());
      snapToIdx[key] = idx;
      verts.push_back(p);
      return idx;
    };

    // ── Step 3: Build half-edge structure ──────────────────────────
    struct HalfEdge {
      int    startVert = 0, endVert = 0, twin = -1, next = -1;
      bool   pruned = false, used = false;
      double outAngle = 0.0;
    };
    std::vector<HalfEdge>         halfEdges;
    std::vector<std::vector<int>> vertexMap;
    for (const auto& seg : rawSegs) {
      int u = getVert(seg.a), v = getVert(seg.b);
      if (u == v)
        continue;
      if (u >= (int)vertexMap.size())
        vertexMap.resize(u + 1);
      if (v >= (int)vertexMap.size())
        vertexMap.resize(v + 1);
      double af = std::atan2(verts[v].y - verts[u].y, verts[v].x - verts[u].x);
      if (af < 0)
        af += 2.0 * kPi;
      double ab = std::atan2(verts[u].y - verts[v].y, verts[u].x - verts[v].x);
      if (ab < 0)
        ab += 2.0 * kPi;
      int fwd = (int)halfEdges.size();
      halfEdges.push_back({u, v, fwd + 1, -1, false, false, af});
      int bwd = (int)halfEdges.size();
      halfEdges.push_back({v, u, fwd, -1, false, false, ab});
      vertexMap[u].push_back(fwd);
      vertexMap[v].push_back(bwd);
    }

    // ── Step 4: Sort outgoing edges by angle ───────────────────────
    for (auto& edges : vertexMap) {
      std::sort(edges.begin(), edges.end(), [&](int ai, int bi) {
        if (std::abs(halfEdges[ai].outAngle - halfEdges[bi].outAngle) > 1e-6)
          return halfEdges[ai].outAngle < halfEdges[bi].outAngle;
        double la = std::hypot(verts[halfEdges[ai].endVert].x - verts[halfEdges[ai].startVert].x,
                               verts[halfEdges[ai].endVert].y - verts[halfEdges[ai].startVert].y);
        double lb = std::hypot(verts[halfEdges[bi].endVert].x - verts[halfEdges[bi].startVert].x,
                               verts[halfEdges[bi].endVert].y - verts[halfEdges[bi].startVert].y);
        return la < lb;
      });
    }

    // ── Step 5: Connect next pointers (outermost turn) ─────────────
    for (int i = 0; i < (int)vertexMap.size(); ++i) {
      for (int ei : vertexMap[i]) {
        int tv = halfEdges[ei].endVert;
        if (tv >= (int)vertexMap.size() || vertexMap[tv].empty())
          continue;
        int tp = -1;
        for (std::size_t k = 0; k < vertexMap[tv].size(); ++k)
          if (vertexMap[tv][k] == halfEdges[ei].twin) {
            tp = (int)k;
            break;
          }
        if (tp != -1) {
          int np             = (tp - 1 + (int)vertexMap[tv].size()) % (int)vertexMap[tv].size();
          halfEdges[ei].next = vertexMap[tv][np];
        }
      }
    }

    // ── Step 6: Trace closed cycles ────────────────────────────────
    struct Cycle {
      std::vector<Point> pts;
      double             area = 0.0;
    };
    std::vector<Cycle> cycles;
    for (std::size_t i = 0; i < halfEdges.size(); ++i) {
      if (halfEdges[i].used || halfEdges[i].pruned)
        continue;
      std::vector<int>   usedList;
      std::vector<Point> path;
      int                cur = (int)i, start = cur;
      bool               closed = false;
      do {
        if (halfEdges[cur].used || halfEdges[cur].pruned)
          break;
        usedList.push_back(cur);
        path.push_back(verts[halfEdges[cur].startVert]);
        int nxt = halfEdges[cur].next;
        if (nxt < 0 || nxt >= (int)halfEdges.size())
          break;
        bool overlap = false;
        for (int uid : usedList)
          if (nxt == halfEdges[uid].twin) {
            overlap = true;
            break;
          }
        if (overlap)
          break;
        if (nxt == start || halfEdges[nxt].endVert == halfEdges[start].startVert) {
          if (halfEdges[start].twin == nxt)
            break;
          closed = true;
          for (int uid : usedList)
            halfEdges[uid].used = true;
          halfEdges[nxt].used = true;
          path.push_back(verts[halfEdges[nxt].startVert]);
          path.push_back(verts[halfEdges[nxt].endVert]);
          break;
        }
        cur = nxt;
      } while (cur != -1);
      if (!closed || path.size() < 3)
        continue;
      double sa = 0.0;
      for (std::size_t k = 0; k < path.size(); ++k) {
        const auto &a = path[k], &b = path[(k + 1) % path.size()];
        sa += a.x * b.y - b.x * a.y;
      }
      sa *= 0.5;
      if (std::abs(sa) < 1e-6)
        continue;
      if (sa < 0) {
        std::reverse(path.begin(), path.end());
        sa = -sa;
      }
      cycles.push_back({std::move(path), sa});
    }

    if (cycles.empty())
      return {};

    // ── Step 7: Deduplicate — remove overlapping duplicate cycles ──
    std::sort(cycles.begin(), cycles.end(),
              [](const Cycle& a, const Cycle& b) { return a.area > b.area; });

    std::vector<Cycle> uniqueCycles;
    for (const auto& c : cycles) {
      bool isDuplicate = false;
      for (auto it = uniqueCycles.rbegin(); it != uniqueCycles.rend(); ++it) {
        if (std::abs(c.area - it->area) > 1e-5)
          break;
        if (c.pts.size() != it->pts.size())
          continue;

        // 闭合环末点重复首点，旋转匹配只比较 n-1 个独立顶点，
        // 否则循环移位后闭合末点无法对齐导致重复环漏检。
        int n       = static_cast<int>(c.pts.size());
        int match_n = n;
        if (n > 1) {
          const auto& cf = c.pts.front();
          const auto& cb = c.pts.back();
          if (std::abs(cf.x - cb.x) <= 1e-10 && std::abs(cf.y - cb.y) <= 1e-10) {
            match_n = n - 1;
          }
        }
        bool matched = false;
        for (int startIdx = 0; startIdx < match_n; ++startIdx) {
          bool currentMatch = true;
          for (int k = 0; k < match_n; ++k) {
            double dx = c.pts[k].x - it->pts[(startIdx + k) % match_n].x;
            double dy = c.pts[k].y - it->pts[(startIdx + k) % match_n].y;
            if (dx * dx + dy * dy > 1e-10) {
              currentMatch = false;
              break;
            }
          }
          if (currentMatch) {
            matched = true;
            break;
          }
        }
        if (matched) {
          isDuplicate = true;
          break;
        }
      }
      if (!isDuplicate)
        uniqueCycles.push_back(c);
    }
    cycles = std::move(uniqueCycles);

    // ── Step 8: Hierarchy — classify root(outer) / leaf(hole) / middle(discard)
    //    via direct-parent tree, instead of containment-level counting.
    //    Rule: no parent -> outer; has parent & no child -> hole;
    //          has parent & has child -> discard (does not participate in
    //          outer_contours/holes nor downstream area calculations).

    const auto classifications = classify_rings_by_parent_tree(cycles);

    ContourDocument document;
    document.geometry       = Json::object();
    document.geometry["v"]  = 1;
    document.geometry["q"]  = 3;
    document.geometry["qa"] = 3;
    document.geometry["r"]  = Json::array();

    std::size_t discardedCount = 0;
    for (std::size_t ci = 0; ci < cycles.size(); ++ci) {
      if (classifications[ci].kind == RingKind::Discard) {
        ++discardedCount;
        continue;
      }
      const auto& cyc    = cycles[ci];
      const bool  isHole = classifications[ci].kind == RingKind::Hole;

      Polyline   pl;
      pl.vertices = cyc.pts;

      // Build "P" (polyline) primitive so hydrate path can recover vertices
      // Format: ["P", closedFlag, [x1, y1, x2, y2, ...]]
      Json prim   = Json::array();
      prim.push_back("P");
      prim.push_back(1);  // closed = true
      Json coords = Json::array();
      for (const auto& pt : cyc.pts) {
        coords.push_back(pt.x);
        coords.push_back(pt.y);
      }
      prim.push_back(std::move(coords));

      Json ring          = Json::object();
      ring["isHole"]     = isHole;
      ring["layer"]      = std::string{};
      ring["primitives"] = Json::array({std::move(prim)});
      document.geometry["r"].push_back(ring);

      if (isHole) {
        document.holes.push_back(std::move(pl));
      } else {
        document.outer_contours.push_back(std::move(pl));
      }
    }

    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
                     {"msg", common::json_string("topology_halfedge_built")},
                     {"pathCount", common::json_value(paths.size())},
                     {"rawSegCount", common::json_value(rawSegs.size())},
                     {"vertCount", common::json_value(verts.size())},
                     {"cycleCount", common::json_value(cycles.size())},
                     {"discardedMiddleRingCount", common::json_value(discardedCount)},
                     {"outerCount", common::json_value(document.outer_contours.size())},
                     {"holeCount", common::json_value(document.holes.size())});

    return document;
  }

  ContourDocument build_topology(const std::vector<ParsedContourPath>& paths)
  {
    auto original = trace_rings(paths);
    if (original.outer_contours.size() == 1)
      return original;

    // Work on sampled endpoints only. The semantic curves remain in source coordinates.
    constexpr double tolerance = 0.002;
    struct Endpoint {
      std::size_t path;
      bool head;
      Point point;
      std::size_t neighbor = 0;
      std::size_t matches = 0;
    };
    std::vector<Endpoint> ends;
    for (std::size_t i = 0; i < paths.size(); ++i) {
      const auto& p = paths[i].polyline.vertices;
      if (p.size() < 2 || std::hypot(p.front().x - p.back().x, p.front().y - p.back().y) <= tolerance)
        continue;
      ends.push_back({i, true, p.front()});
      ends.push_back({i, false, p.back()});
    }
    // Sweep by X so distant endpoints are never compared.
    std::stable_sort(ends.begin(), ends.end(), [](const Endpoint& a, const Endpoint& b) {
      return a.point.x < b.point.x;
    });
    for (std::size_t i = 0; i < ends.size(); ++i) {
      auto& a = ends[i];
      for (std::size_t j = i + 1; j < ends.size(); ++j) {
        auto& b = ends[j];
        if (b.point.x - a.point.x > tolerance)
          break;
        if (a.path == b.path || std::hypot(b.point.x - a.point.x, b.point.y - a.point.y) > tolerance)
          continue;
        ++a.matches;
        ++b.matches;
        a.neighbor = j;
        b.neighbor = i;
      }
    }

    std::vector<ParsedContourPath> view;
    Json joins = Json::array();
    for (std::size_t i = 0; i < ends.size(); ++i) {
      const auto& a = ends[i];
      if (a.matches != 1 || a.neighbor <= i)
        continue;
      const auto& b = ends[a.neighbor];
      if (b.matches != 1 || (std::llround(a.point.x * 1000) == std::llround(b.point.x * 1000) &&
                             std::llround(a.point.y * 1000) == std::llround(b.point.y * 1000)))
        continue;
      if (view.empty())
        view = paths;
      auto& vertices = view[b.path].polyline.vertices;
      (b.head ? vertices.front() : vertices.back()) = a.point;
      joins.push_back({a.point.x, a.point.y, b.point.x, b.point.y});
    }
    if (joins.empty())
      return original;
    auto recovered = trace_rings(view);
    if (recovered.outer_contours.size() != 1 ||
        recovered.holes.size() + 1 <= original.holes.size() + original.outer_contours.size())
      return original;
    recovered.geometry["endpointJoins"] = std::move(joins);
    return recovered;
  }

}  // namespace contour
