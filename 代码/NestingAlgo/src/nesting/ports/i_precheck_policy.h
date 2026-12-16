#pragma once

// PrecheckPolicyPort — L3 Business Rules boundary
//
// Stable contract: for each OrderContext, apply pre-placement business rules and
// populate per-order outcomes before any geometry solver is invoked.
//
// Post-conditions when run() returns:
//   - OrderContext.status == Failed  → failureDetail populated, order excluded from solving
//   - OrderContext.status == Pending → minSheetCount estimated, order eligible for solving
//
// Error: returns false only when a system-level problem prevents precheck from
//        running at all (e.g. missing configuration).  Per-order failures are
//        NOT propagated as a return value — they are recorded in each OrderContext.
//
// Implementations MUST NOT call geometry solvers (libnest2d / SVGNest).
// Implementations MUST NOT modify context.contourRecords.

#include "../domain/nesting_model.h"

#include <string>

namespace nesting::ports {

class IPrecheckPolicy {
public:
    virtual ~IPrecheckPolicy() = default;

    /// Execute all per-order business rule checks and minSheetCount estimation.
    /// Returns true when precheck completes (even if some orders fail individually);
    /// returns false only on a systemic error that aborts the whole task.
    virtual bool run(TaskContext &context, std::string *error = nullptr) = 0;
};

}  // namespace nesting::ports
