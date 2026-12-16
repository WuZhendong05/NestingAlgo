#pragma once

#include "contour_model.h"
#include "semantic_contour_utils.h"

#include <cstddef>
#include <vector>

namespace contour {

struct EntityIntersectConfig {
    double same_point_tol   = 1e-6;   // 交点合并 / 切点去重容差
    double overlap_tol      = 1e-6;   // 重叠判定容差
    double zero_length_tol  = 1e-9;   // 零长度子段剔除阈值（对齐 entity_dedup）
    double endpoint_snap_tol = 0.05;   // 交点距图元端点不足此值时复用原端点
    double tangent_tolerance = 0.05;   // 直线与圆弧相切时不切分的距离容差
    bool   handle_self_intersect     = true;  // 处理同一图元内部自交
    bool   cancel_opposite_overlap   = true;  // 反向重叠抵消
};

struct EntityIntersectStats {
    std::size_t input_count    = 0;
    std::size_t output_count   = 0;
    std::size_t intersects     = 0;
    std::size_t overlaps_removed = 0;
    std::size_t segments_after = 0;
};

// 图元级交点计算 + 重叠处理 + 截断：在 parse_dxf 之后、build_topology 之前调用。
// 同步更新 primitives（类型化）与 polyline.vertices（重离散化）两套表示。
// L/A/C/P/LW 参与求交与截断；C 反向映射降级为 A；E/S 原样透传。
// 纯数学自实现，不依赖任何外部几何库。
std::vector<ParsedContourPath> intersect_truncate_paths(
    const std::vector<ParsedContourPath> &paths,
    const EntityIntersectConfig &config = {},
    EntityIntersectStats *stats = nullptr);

}  // namespace contour
