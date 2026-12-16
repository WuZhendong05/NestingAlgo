#pragma once

#include "contour_model.h"

#include <cstddef>
#include <vector>

namespace contour {

struct GapCloseConfig {
    double gap_tolerance     = 0.01;   // 缺口闭合容差（端点间距 <= 此值才闭合）
    double merge_vertex_tol  = 1e-3;   // 同一 polyline 内过近顶点合并容差
};

struct GapCloseStats {
    std::size_t input_count     = 0;
    std::size_t gaps_closed     = 0;   // 闭合的缺口数
    std::size_t vertices_merged = 0;   // 合并的过近顶点数
    std::size_t output_count    = 0;
};

// 缺口闭合 + 过近控制点合并：在 intersect_truncate 之前、build_topology 之前调用。
// 1. 收集所有路径首尾端点，仅将互为最近邻的微小间隙端点移至中点对齐，并同步图元端点
// 2. 对每条路径内部，合并距离 < merge_vertex_tol 的相邻顶点
std::vector<ParsedContourPath> close_gaps_in_paths(
    const std::vector<ParsedContourPath> &paths,
    const GapCloseConfig &config = {},
    GapCloseStats *stats = nullptr);

}  // namespace contour
