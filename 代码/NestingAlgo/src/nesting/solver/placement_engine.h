#pragma once

#include "domain/nesting_model.h"
#include "geometry/nfp_cache_manager.h"

#include <string>
#include <vector>

namespace nesting {

bool can_try_svgnest_fast_path(
    const TaskContext &context,
    const std::vector<PartInstance> &parts,
    const std::vector<SheetRuntime> &initialSheets = {});

PlacementPlan place_parts(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    NfpCacheManager &cache,
    std::vector<SheetRuntime> initialSheets = {});


bool placement_plan_geometry_valid(
    const TaskContext &context,
    const PlacementPlan &plan,
    std::string *reason = nullptr);
}  // namespace nesting
