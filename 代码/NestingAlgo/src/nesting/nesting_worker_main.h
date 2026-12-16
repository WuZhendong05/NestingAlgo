#pragma once

// [L1 Worker Orchestrator | TaskExecutionPort adapter]
//
// run_nesting_worker() is the public entry point for the nesting worker
// process. It orchestrates contour loading, precheck, instance expansion and
// placement planning, then delegates final result projection to the dedicated
// projection module.
//
// The optional capturedPlan output lets the process wrapper reuse the raw
// PlacementPlan without re-running the solver pipeline.

#include "domain/nesting_model.h"
namespace nesting {

namespace ports {
class IContourRepository;
class IPrecheckPolicy;
class IRepairStrategy;
}  // namespace ports

/// Production entry point. The optional capturedPlan output receives the raw
/// PlacementPlan when the pipeline succeeds.
BusinessResult run_nesting_worker(const TaskContext &context, PlacementPlan *capturedPlan = nullptr);

BusinessResult run_nesting_worker(
	const TaskContext               &context,
	ports::IContourRepository       &repoPort,
	ports::IPrecheckPolicy          &precheckPort,
	ports::IRepairStrategy          &repairPort,
	PlacementPlan                   *capturedPlan = nullptr);

}  // namespace nesting
