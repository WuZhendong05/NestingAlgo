#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace nesting {

struct BlankAllowance;

inline double normalize_rotation(double rotationDeg) {
    double normalized = std::fmod(rotationDeg, 360.0);
    if (normalized < 0.0) {
        normalized += 360.0;
    }
    if (normalized >= 360.0) {
        normalized -= 360.0;
    }
    return normalized;
}

inline std::vector<std::string> merge_unique_tools(
    const std::vector<std::string> &frontToolList,
    const std::vector<std::string> &backToolList) {
    std::vector<std::string> merged = frontToolList;
    merged.insert(merged.end(), backToolList.begin(), backToolList.end());
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    return merged;
}

// Tool-limit checks use the identity list when the visible tool id (toolNo/toolName)
// is not unique across holder and length.
inline const std::vector<std::string> &constraint_tool_ids(
    const std::vector<std::string> &listed,
    const std::vector<std::string> &identity) {
    return identity.empty() ? listed : identity;
}

inline void sort_unique_tools(std::vector<std::string> *tools) {
    if (tools == nullptr) {
        return;
    }
    std::sort(tools->begin(), tools->end());
    tools->erase(std::unique(tools->begin(), tools->end()), tools->end());
}

}  // namespace nesting