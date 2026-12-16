#include "outer_contour_extractor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

namespace common {

namespace {

bool same_point(const contour::Point &lhs, const contour::Point &rhs) {
    constexpr double kEps = 1e-6;
    return std::abs(lhs.x - rhs.x) < kEps && std::abs(lhs.y - rhs.y) < kEps;
}

}  // namespace

std::vector<contour::Point> extract_outermost_contour(
    const std::vector<contour::ParsedContourPath> &paths) {

    constexpr double kPi = 3.14159265358979323846;

    // ── Step 1: Extract raw segments from all paths ────────────────
    struct RawSeg { contour::Point a, b; };
    std::vector<RawSeg> rawSegs;
    for (const auto &path : paths) {
        const auto &pts = path.polyline.vertices;
        if (pts.size() < 2) continue;
        for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
            rawSegs.push_back({pts[i], pts[i + 1]});
        }
    }
    if (rawSegs.empty()) return {};

    // ── Step 2: Snap vertices to 1e-3 grid ─────────────────────────
    auto snapKey = [](const contour::Point &p) -> std::pair<long long, long long> {
        return {static_cast<long long>(std::round(p.x * 1e3)),
                static_cast<long long>(std::round(p.y * 1e3))};
    };
    std::map<std::pair<long long, long long>, int> snapToIdx;
    std::vector<contour::Point> verts;
    auto getVert = [&](const contour::Point &p) -> int {
        auto key = snapKey(p);
        auto it = snapToIdx.find(key);
        if (it != snapToIdx.end()) return it->second;
        int idx = static_cast<int>(verts.size());
        snapToIdx[key] = idx;
        verts.push_back(p);
        return idx;
    };

    // ── Step 3: Build half-edge structure ──────────────────────────
    struct HalfEdge {
        int startVert = 0, endVert = 0;
        int twin = -1;
        int next = -1;
        bool pruned = false, used = false;
        double outAngle = 0.0;
    };
    std::vector<HalfEdge> halfEdges;
    std::vector<std::vector<int>> vertexMap;

    for (const auto &seg : rawSegs) {
        int u = getVert(seg.a), v = getVert(seg.b);
        if (u == v) continue;
        if (u >= static_cast<int>(vertexMap.size())) vertexMap.resize(u + 1);
        if (v >= static_cast<int>(vertexMap.size())) vertexMap.resize(v + 1);

        double angleFwd = std::atan2(verts[v].y - verts[u].y, verts[v].x - verts[u].x);
        if (angleFwd < 0) angleFwd += 2.0 * kPi;
        double angleBwd = std::atan2(verts[u].y - verts[v].y, verts[u].x - verts[v].x);
        if (angleBwd < 0) angleBwd += 2.0 * kPi;

        int fwd = static_cast<int>(halfEdges.size());
        halfEdges.push_back({u, v, fwd + 1, -1, false, false, angleFwd});
        int bwd = static_cast<int>(halfEdges.size());
        halfEdges.push_back({v, u, fwd, -1, false, false, angleBwd});

        vertexMap[u].push_back(fwd);
        vertexMap[v].push_back(bwd);
    }

    // ── Step 4: Sort outgoing edges by angle at each vertex ────────
    for (int i = 0; i < static_cast<int>(vertexMap.size()); ++i) {
        auto &edges = vertexMap[i];
        std::sort(edges.begin(), edges.end(), [&](int aIdx, int bIdx) {
            if (std::abs(halfEdges[aIdx].outAngle - halfEdges[bIdx].outAngle) > 1e-6)
                return halfEdges[aIdx].outAngle < halfEdges[bIdx].outAngle;
            double lenA = std::hypot(verts[halfEdges[aIdx].endVert].x - verts[i].x,
                                      verts[halfEdges[aIdx].endVert].y - verts[i].y);
            double lenB = std::hypot(verts[halfEdges[bIdx].endVert].x - verts[i].x,
                                      verts[halfEdges[bIdx].endVert].y - verts[i].y);
            return lenA < lenB;
        });
    }

    // ── Step 5: Connect half-edges (outermost turn at each vertex) ─
    for (int i = 0; i < static_cast<int>(vertexMap.size()); ++i) {
        auto &edges = vertexMap[i];
        for (int edgeIdx : edges) {
            int tv = halfEdges[edgeIdx].endVert;
            const auto &targetEdges = vertexMap[tv];
            if (targetEdges.empty()) continue;
            int twinIdx = halfEdges[edgeIdx].twin;
            int twinPos = -1;
            for (std::size_t k = 0; k < targetEdges.size(); ++k)
                if (targetEdges[k] == twinIdx) { twinPos = static_cast<int>(k); break; }
            if (twinPos != -1) {
                int nextPos = (twinPos - 1 + static_cast<int>(targetEdges.size())) %
                              static_cast<int>(targetEdges.size());
                halfEdges[edgeIdx].next = targetEdges[static_cast<std::size_t>(nextPos)];
            }
        }
    }

    // ── Step 6: Trace closed Eulerian cycles ───────────────────────
    struct Cycle {
        std::vector<contour::Point> pts;
        double area = 0.0;
    };
    std::vector<Cycle> cycles;

    auto selectNext = [&](int cur) -> int {
        int tv = halfEdges[cur].endVert;
        const auto &tedges = vertexMap[tv];
        if (tedges.empty()) return -1;
        int twinIdx = halfEdges[cur].twin;
        int twinPos = -1;
        for (std::size_t k = 0; k < tedges.size(); ++k)
            if (tedges[k] == twinIdx) { twinPos = static_cast<int>(k); break; }
        if (twinPos == -1) return -1;
        for (int offset = 1; offset <= static_cast<int>(tedges.size()); ++offset) {
            int np = (twinPos - offset + static_cast<int>(tedges.size())) %
                     static_cast<int>(tedges.size());
            int cand = tedges[static_cast<std::size_t>(np)];
            if (halfEdges[cand].pruned || halfEdges[cand].used) continue;
            if (cand == twinIdx) continue;
            return cand;
        }
        return -1;
    };

    for (std::size_t i = 0; i < halfEdges.size(); ++i) {
        if (halfEdges[i].used || halfEdges[i].pruned) continue;

        std::vector<int> usedList;
        std::vector<contour::Point> path;
        int startIdx = static_cast<int>(i), current = startIdx;
        bool isClosed = false;

        do {
            if (halfEdges[current].used || halfEdges[current].pruned) break;
            usedList.push_back(current);
            path.push_back(verts[halfEdges[current].startVert]);
            int nxt = selectNext(current);
            if (nxt < 0 || nxt >= static_cast<int>(halfEdges.size())) break;
            bool overlap = false;
            for (int uid : usedList)
                if (nxt == halfEdges[uid].twin) { overlap = true; break; }
            if (overlap) break;
            if (nxt == startIdx || halfEdges[nxt].endVert == halfEdges[startIdx].startVert) {
                if (halfEdges[startIdx].twin == nxt) break;
                isClosed = true;
                for (int uid : usedList) halfEdges[uid].used = true;
                halfEdges[nxt].used = true;
                path.push_back(verts[halfEdges[nxt].startVert]);
                path.push_back(verts[halfEdges[nxt].endVert]);
                usedList.push_back(nxt);
                break;
            }
            current = nxt;
        } while (current != -1);

        if (!isClosed || path.size() < 3) continue;

        double sa = 0.0;
        for (std::size_t k = 0; k < path.size(); ++k) {
            const auto &a = path[k], &b = path[(k + 1) % path.size()];
            sa += a.x * b.y - b.x * a.y;
        }
        sa *= 0.5;
        if (std::abs(sa) < 1e-6) continue;

        // Unify to CCW (positive area)
        if (sa < 0) {
            std::reverse(path.begin(), path.end());
            sa = -sa;
        }

        Cycle cyc;
        cyc.pts = std::move(path);
        cyc.area = sa;
        cycles.push_back(std::move(cyc));
    }

    // ── Step 7: Select outermost (largest area) contour ────────────
    if (cycles.empty()) return {};

    std::sort(cycles.begin(), cycles.end(),
        [](const Cycle &a, const Cycle &b) { return a.area > b.area; });

    std::fprintf(stderr, "[outer_contour] paths=%zu segs=%zu verts=%zu cycles=%zu area=%.1f\n",
        paths.size(), rawSegs.size(), verts.size(), cycles.size(), cycles.front().area);

    return cycles.front().pts;
}

std::vector<contour::Point> extract_outermost_contour_from_geometry(
    const ContourGeometry &geom) {
    // Convert ContourGeometry's outer contours to raw segments and run
    // the same half-edge pipeline.
    // Build synthetic ParsedContourPath entries from each outer loop.
    std::vector<contour::ParsedContourPath> paths;
    paths.reserve(geom.outerContours.size());
    for (const auto &outer : geom.outerContours) {
        contour::ParsedContourPath pp;
        pp.polyline.vertices = outer;
        paths.push_back(std::move(pp));
    }
    return extract_outermost_contour(paths);
}

}  // namespace common
