#pragma once

// ContourRepositoryPort — L4 Geometry Asset boundary
//
// Stable contract: given a TaskContext with contourRefs, load all referenced
// contour geometry (.ctr) into context.contourRecords.
//
// Error categories (both are system failures that abort the task):
//   CONTOUR_MISSING  — .ctr file absent for a pinned contour_id
//   CONTOUR_CORRUPT  — .ctr file present but unreadable / validation failed
//
// Implementations MUST NOT write OrderContext.status or failedMorders.
// Implementations MUST NOT emit BusinessResult.

#include "../domain/nesting_model.h"

#include <string>

namespace nesting::ports {

class IContourRepository {
public:
    virtual ~IContourRepository() = default;

    /// Load all contour references listed in context into context.contourRecords.
    /// Returns true on full success; on false, *error contains a human-readable
    /// reason and no partial result should be relied upon.
    virtual bool load(TaskContext &context, std::string *error = nullptr) = 0;
};

}  // namespace nesting::ports
