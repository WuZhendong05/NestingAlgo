#pragma once

#include "domain/nesting_model.h"
#include "geometry/nfp_cache_manager.h"

#include <deque>

namespace nesting {

void place_into_holes(
    TaskContext &context,
    SheetRuntime &sheet,
    const PlacementRuntime &hostPlacement,
    std::deque<PartInstance> &remaining,
    NfpCacheManager &cache,
    std::size_t depth = 1);

}  // namespace nesting
