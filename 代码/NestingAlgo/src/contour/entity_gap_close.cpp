#include "entity_gap_close.h"
#include "semantic_contour_utils.h"

#include <cmath>
#include <map>
#include <utility>
#include <vector>

namespace contour
{

namespace
{

struct EndPointInfo {
    std::size_t endpoint_index;
};

inline double dist(const Point &a, const Point &b)
{
    const double dx = a.x - b.x;
    const double dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

bool same_point(const Point &a, const Point &b)
{
    return dist(a, b) <= 1e-9;
}

bool primitive_endpoint_is_editable(const ParsedContourPath &path, bool is_head)
{
    const auto &primitives = path.primitives;
    if (is_head) {
        for (const auto &primitive : primitives) {
            if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
                continue;
            }
            const auto tag = primitive[0].get<std::string>();
            return tag == "L" || tag == "P" || tag == "LW";
        }
    } else {
        for (auto it = primitives.rbegin(); it != primitives.rend(); ++it) {
            if (!it->is_array() || it->empty() || !(*it)[0].is_string()) {
                continue;
            }
            const auto tag = (*it)[0].get<std::string>();
            return tag == "L" || tag == "P" || tag == "LW";
        }
    }
    return false;
}

// Move an explicit primitive endpoint so primitives remain the source of truth
// for the following intersection pass. Arcs are left untouched because their
// endpoint is derived from center/radius/angles rather than stored directly.
bool move_primitive_endpoint(ParsedContourPath &path, bool is_head,
                             const Point &old_point, const Point &new_point)
{
    auto update = [&](common::Json &primitive, bool first) -> bool {
        if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
            return false;
        }
        const std::string tag = primitive[0].get<std::string>();
        if (tag == "L" && primitive.size() >= 5) {
            const std::size_t x = first ? 1 : 3;
            const std::size_t y = first ? 2 : 4;
            const Point current{primitive[x].get<double>(), primitive[y].get<double>()};
            if (!same_point(current, old_point)) {
                return false;
            }
            primitive[x] = new_point.x;
            primitive[y] = new_point.y;
            return true;
        }
        if ((tag == "P" || tag == "LW") && primitive.size() >= 3 && primitive[2].is_array()) {
            auto &raw = primitive[2];
            const std::size_t stride = tag == "LW" ? 3 : 2;
            if (raw.size() < stride) {
                return false;
            }
            const std::size_t offset = first ? 0 : raw.size() - stride;
            const Point current{raw[offset].get<double>(), raw[offset + 1].get<double>()};
            if (!same_point(current, old_point)) {
                return false;
            }
            raw[offset] = new_point.x;
            raw[offset + 1] = new_point.y;
            return true;
        }
        return false;
    };

    if (is_head) {
        for (auto &primitive : path.primitives) {
            if (update(primitive, true)) {
                return true;
            }
        }
    } else {
        for (auto it = path.primitives.rbegin(); it != path.primitives.rend(); ++it) {
            if (update(*it, false)) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

std::vector<ParsedContourPath> close_gaps_in_paths(
    const std::vector<ParsedContourPath> &paths,
    const GapCloseConfig &config,
    GapCloseStats *stats)
{
    GapCloseStats local;
    local.input_count = paths.size();

    auto out = paths;

    /*-- Phase 1: 缺口闭合 --*/
    {
        const double cellSize = config.gap_tolerance * 2.0;

        auto getGridKey = [cellSize](const Point &p) -> std::pair<long long, long long> {
            return {static_cast<long long>(std::floor(p.x / cellSize)),
                    static_cast<long long>(std::floor(p.y / cellSize))};
        };

        /*-- 收集所有端点 --*/
        struct EndPoint {
            std::size_t path_index;
            bool        is_head;
            Point       point;
        };
        std::vector<EndPoint> endpoints;
        endpoints.reserve(out.size() * 2);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto &verts = out[i].polyline.vertices;
            if (verts.size() < 2) {
                continue;
            }
            endpoints.push_back({i, true, verts.front()});
            endpoints.push_back({i, false, verts.back()});
        }

        /*-- 用空间网格分桶 --*/
        std::map<std::pair<long long, long long>, std::vector<EndPointInfo>> grid;
        for (std::size_t ei = 0; ei < endpoints.size(); ++ei) {
            auto key = getGridKey(endpoints[ei].point);
            grid[key].push_back({ei});
        }

        /*-- 距离容差表达的是同一个拓扑节点，不是二元最近邻关系。
         * 以连通分量归并可避免三条以上实体汇合时被拆成多个端点。 --*/
        std::vector<std::size_t> parent(endpoints.size());
        for (std::size_t i = 0; i < parent.size(); ++i) {
            parent[i] = i;
        }
        auto find_root = [&](std::size_t index) {
            std::size_t root = index;
            while (parent[root] != root) {
                root = parent[root];
            }
            while (parent[index] != index) {
                const auto next = parent[index];
                parent[index] = root;
                index = next;
            }
            return root;
        };
        auto join = [&](std::size_t left, std::size_t right) {
            left = find_root(left);
            right = find_root(right);
            if (left != right) {
                parent[right] = left;
            }
        };
        for (std::size_t left = 0; left < endpoints.size(); ++left) {
            for (std::size_t right = 0; right < left; ++right) {
                if (dist(endpoints[left].point, endpoints[right].point) <= config.gap_tolerance) {
                    join(left, right);
                }
            }
        }

        std::map<std::size_t, std::vector<std::size_t>> clusters;
        for (std::size_t i = 0; i < endpoints.size(); ++i) {
            clusters[find_root(i)].push_back(i);
        }
        for (const auto &[root, members] : clusters) {
            (void)root;
            if (members.size() < 2) {
                continue;
            }
            Point target{};
            bool has_fixed_endpoint = false;
            for (const auto index : members) {
                const auto &endpoint = endpoints[index];
                if (!primitive_endpoint_is_editable(out[endpoint.path_index], endpoint.is_head)) {
                    target = endpoint.point;
                    has_fixed_endpoint = true;
                    break;
                }
            }
            if (!has_fixed_endpoint) {
                for (const auto index : members) {
                    target.x += endpoints[index].point.x;
                    target.y += endpoints[index].point.y;
                }
                target.x /= static_cast<double>(members.size());
                target.y /= static_cast<double>(members.size());
            }

            bool moved = false;
            for (const auto index : members) {
                const auto &endpoint = endpoints[index];
                auto &path = out[endpoint.path_index];
                auto &vertex = endpoint.is_head ? path.polyline.vertices.front()
                                                : path.polyline.vertices.back();
                if (primitive_endpoint_is_editable(path, endpoint.is_head) &&
                    !move_primitive_endpoint(path, endpoint.is_head, vertex, target)) {
                    continue;
                }
                moved = moved || !same_point(vertex, target);
                vertex = target;
            }
            if (moved) {
                ++local.gaps_closed;
            }
        }
    }

    /*-- Phase 2: 过近控制点合并 --*/
    {
        for (auto &path : out) {
            auto &verts = path.polyline.vertices;
            if (verts.size() < 3) {
                continue;
            }
            /*-- 检测是否闭合环（首尾距离 < merge_vertex_tol） --*/
            const bool isClosed = dist(verts.front(), verts.back()) < config.merge_vertex_tol;

            std::vector<Point> merged;
            merged.reserve(verts.size());
            merged.push_back(verts[0]);

            for (std::size_t i = 1; i < verts.size(); ++i) {
                double d = dist(merged.back(), verts[i]);
                if (d < config.merge_vertex_tol) {
                    /*-- 如果 i 是最后一个顶点且是闭合环，保留（保持闭合性） --*/
                    if (i == verts.size() - 1 && isClosed) {
                        /*-- 更新首尾一致：把 first 拉到当前位置的中点 --*/
                        Point mid{(merged.front().x + verts[i].x) * 0.5,
                                  (merged.front().y + verts[i].y) * 0.5};
                        merged.front() = mid;
                        continue;
                    }
                    /*-- 跳过过近顶点 --*/
                    ++local.vertices_merged;
                    continue;
                }
                merged.push_back(verts[i]);
            }
            verts = std::move(merged);
        }
    }

    local.output_count = out.size();
    if (stats) {
        *stats = local;
    }
    return out;
}

}  // namespace contour
