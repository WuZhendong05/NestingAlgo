#pragma once

#include "contour_model.h"

#include <cstddef>
#include <vector>

namespace contour {

struct EntityDedupConfig {
    double same_point_tol = 1e-6;       // 顶点完全相同/反向重复容差
    double zero_length_tol = 1e-9;      // 零长度图元剔除阈值
    double near_overlap_tol = 1e-4;     // 近似重叠容差(重采样 maxd 对比)
    int    resample_count = 32;         // 近似对比重采样点数
    double collinear_tol = 1e-3;        // 共线判定垂直距离容差(单段直线重叠合并)
    double min_overlap_len = 1e-6;      // 共线投影区间最小重叠长度(小于此视为仅端点相触)
    bool   remove_zero_length = true;       // 剔除零长度图元
    bool   remove_exact_duplicates = true;  // 剔除完全相同图元(顶点序列正向一致)
    bool   remove_reverse_duplicates = true;// 剔除反向重复图元(顶点序列逆序一致)
    bool   remove_near_duplicates = true;   // 剔除近似相同图元(重采样对比)
    bool   merge_collinear_overlap = true;  // 合并共线部分重叠/包含的单段直线
};

struct EntityDedupStats {
    std::size_t input_count = 0;
    std::size_t removed_zero_length = 0;
    std::size_t removed_exact = 0;
    std::size_t removed_reverse = 0;
    std::size_t removed_near = 0;
    std::size_t removed_collinear = 0;
    std::size_t output_count = 0;
};

// 图元级重复检测与主动剔除：在 parse_dxf 之后、build_topology 之前调用。
// 基于每条 ParsedContourPath 的 polyline.vertices 做比较，不打断图元。
// 重复图元剔除时保留路径更长的一方，避免主轮廓被截断。
std::vector<ParsedContourPath> dedup_contour_paths(
    const std::vector<ParsedContourPath> &paths,
    const EntityDedupConfig &config = {},
    EntityDedupStats *stats = nullptr);

}  // namespace contour
