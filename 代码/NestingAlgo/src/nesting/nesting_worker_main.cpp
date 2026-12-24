#include "nesting_worker_main.h"

#include "geometry/contour_reference_loader.h"   // ContourReferenceLoaderAdapter
#include "geometry/nesting_ring_filter.h"
#include "geometry/nfp_cache_manager.h"
#include "business/order_precheck.h"             // DefaultPrecheckPolicyAdapter
#include "business/tail_sheet_trimmer.h"         // apply_tail_sheet_trimming
#include "repair/refill_coordinator.h"         // DefaultRepairStrategyAdapter
#include "repair/jagua_repair_adapter.h"        // JaguaRepairStrategyAdapter
#include "solver/placement_engine.h"
#include "../common/logging.h"

#ifdef ZK_DEBUG_VIEW
#include "../common/core/nesting_debug_view.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <set>
#include <typeinfo>

namespace nesting {

	namespace {

		constexpr std::size_t kInflightHotKeyTopN = 5;

		// Returns the effective part gap from the first sheet that has placements.
		// Falls back to the first sheet's partSpacing, then to context.partGap (request default).
		// This gives callers a representative actual spacing rather than the request-level default.
		double representative_part_gap(const TaskContext& context, const PlacementPlan& plan) {
			for (const auto& sheet : plan.sheets) {
				if (!sheet.placements.empty()) {
					return effective_part_gap(sheet.spec, context.partGap);
				}
			}
			return context.partGap;
		}

		// For failure paths where no plan exists yet — use the first sheet's partSpacing
		// if available, otherwise the request-level default.
		double representative_part_gap(const TaskContext& context) {
			if (!context.sheetSpecs.empty()) {
				return effective_part_gap(context.sheetSpecs.front(), context.partGap);
			}
			return context.partGap;
		}

		nlohmann::ordered_json build_order_diagnostics_json(const TaskContext& context) {
			nlohmann::ordered_json orders = nlohmann::ordered_json::array();
			for (const auto& order : context.orderContexts) {
				orders.push_back({
					{"morder_no", order.morder_no},
					{"contour_id", order.contour_id},
					{"model", order.model},
					{"quantity", order.quantity},
					{"status", order.status == OrderStatus::Failed ? "Failed" : "Pending"},
					});
			}
			return orders;
		}

		nlohmann::ordered_json build_exception_context_json(const TaskContext& context, const std::string& stage, const std::string& reason) {
			nlohmann::ordered_json json = {
				{"taskId", context.taskId},
				{"requestHash", context.requestHash},
				{"sourcePath", context.sourcePath},
				{"stage", stage},
				{"reason", reason},
				{"orderCount", context.orderContexts.size()},
				{"sheetCount", context.sheetSpecs.size()},
				{"orders", build_order_diagnostics_json(context)},
			};
			if (!context.orderContexts.empty()) {
				json["primaryMorderNo"] = context.orderContexts.front().morder_no;
				json["primaryContourId"] = context.orderContexts.front().contour_id;
			}
			return json;
		}

		std::string describe_exception(std::exception_ptr exception) {
			if (exception == nullptr) {
				return "unknown exception";
			}

			try {
				std::rethrow_exception(exception);
			}
			catch (const std::exception& ex) {
				return ex.what();
			}
			catch (...) {
				return "non-std exception";
			}
		}

		BusinessResult make_unhandled_exception_result(
			const TaskContext& context,
			std::string stage,
			std::exception_ptr exception) {
			const auto reason = describe_exception(exception);
			const auto contextJson = build_exception_context_json(context, stage, reason);

			common::log_json(common::logger_or_default("nesting"), spdlog::level::critical,
				{ "msg", common::json_string("nesting_unhandled_exception") },
				{ "context", contextJson.dump() });

			BusinessResult failed;
			failed.taskId = context.taskId;
			failed.taskStatus = "FAILED";
			failed.taskFailureDetail = FailureDetail{ "NESTING_UNHANDLED_EXCEPTION", reason };
			failed.partGap = representative_part_gap(context);
			for (const auto& order : context.orderContexts) {
				failed.totalPartsInput += static_cast<std::size_t>(std::max(order.quantity, 0));
			}
			return failed;
		}

		double ns_to_ms(std::uint64_t durationNs) {
			return static_cast<double>(durationNs) / 1000000.0;
		}

		double avg_wait_ms(const InflightHotKeyStat& hotKey) {
			if (hotKey.waits == 0) {
				return 0.0;
			}
			return ns_to_ms(hotKey.waitNs) / static_cast<double>(hotKey.waits);
		}

		double share_ratio(std::uint64_t waitNs, std::uint64_t totalWaitNs) {
			if (totalWaitNs == 0) {
				return 0.0;
			}
			return static_cast<double>(waitNs) / static_cast<double>(totalWaitNs);
		}

		nlohmann::ordered_json to_inflight_hot_key_json(
			const std::vector<InflightHotKeyStat>& hotKeys,
			std::uint64_t totalWaitNs,
			std::optional<std::uint64_t> categoryWaitNs = std::nullopt) {
			nlohmann::ordered_json json = nlohmann::ordered_json::array();
			for (const auto& hotKey : hotKeys) {
				nlohmann::ordered_json entry = {
					{"category", hotKey.category},
					{"cacheKey", hotKey.cacheKey},
					{"hits", hotKey.hits},
					{"waits", hotKey.waits},
					{"waitMs", ns_to_ms(hotKey.waitNs)},
					{"avgWaitMs", avg_wait_ms(hotKey)},
					{"shareRatio", share_ratio(hotKey.waitNs, totalWaitNs)},
				};
				if (categoryWaitNs.has_value()) {
					entry["shareRatioGlobal"] = share_ratio(hotKey.waitNs, totalWaitNs);
					entry["shareRatioCategory"] = share_ratio(hotKey.waitNs, *categoryWaitNs);
				}
				json.push_back(std::move(entry));
			}
			return json;
		}

		nlohmann::ordered_json to_inflight_hot_key_by_category_json(
			const std::vector<InflightHotKeyStat>& dimensionHotKeys,
			const std::vector<InflightHotKeyStat>& contourHotKeys,
			const std::vector<InflightHotKeyStat>& polygonHotKeys,
			std::uint64_t totalWaitNs,
			std::uint64_t dimensionWaitNs,
			std::uint64_t contourWaitNs,
			std::uint64_t polygonWaitNs) {
			return {
				{"dimension", {
					{"categoryWaitMsTotal", ns_to_ms(dimensionWaitNs)},
					{"topKeys", to_inflight_hot_key_json(dimensionHotKeys, totalWaitNs, dimensionWaitNs)},
				}},
				{"contour", {
					{"categoryWaitMsTotal", ns_to_ms(contourWaitNs)},
					{"topKeys", to_inflight_hot_key_json(contourHotKeys, totalWaitNs, contourWaitNs)},
				}},
				{"polygon", {
					{"categoryWaitMsTotal", ns_to_ms(polygonWaitNs)},
					{"topKeys", to_inflight_hot_key_json(polygonHotKeys, totalWaitNs, polygonWaitNs)},
				}},
			};
		}

	}  // namespace

	namespace {

		BusinessResult run_nesting_worker_impl(
			const TaskContext& inputContext,
			ports::IContourRepository& repoPort,
			ports::IPrecheckPolicy& precheckPort,
			ports::IRepairStrategy& repairPort,
			PlacementPlan* capturedPlan) {
			try {
				const auto startedAt = std::chrono::steady_clock::now();
				TaskContext context = inputContext;
				context.sourcePath = inputContext.sourcePath;
				NfpCacheManager cache(context.maxNfpCacheEntries);

				std::string error;
				common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
					{ "msg", common::json_string("nesting_task_received") },
					{ "taskId", common::json_string(context.taskId) },
					{ "requestHash", common::json_string(context.requestHash) },
					{ "sourcePath", common::json_string(context.sourcePath) },
					{ "orderCount", common::json_value(context.orderContexts.size()) });

				// L4 — load contour geometry
				if (!repoPort.load(context, &error)) {
					std::cerr << error << '\n';
					common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
						{ "msg", common::json_string("contour_refs_load_failed") },
						{ "taskId", common::json_string(context.taskId) },
						{ "reason", common::json_string(error) });
					BusinessResult failed;
					failed.taskId = context.taskId;
					failed.taskStatus = "FAILED";
					failed.taskFailureDetail = FailureDetail{ "CONTOUR_REFERENCE_LOAD_FAILED", error };
				failed.partGap = representative_part_gap(context);
					for (const auto& order : context.orderContexts) {
						failed.totalPartsInput += static_cast<std::size_t>(std::max(order.quantity, 0));
					}
					return failed;
				}

				// Note: contourRecords now contain full outer_contours + holes
				// from the half-edge topology builder.  Filter intermediate
				// "step" rings so only outermost silhouettes and innermost
				// true holes remain for nesting computation.
				//
				// shape_from_geometry() in NfpCacheManager only uses
				// outerContours; holes are naturally excluded from placement
				// but preserved in the result returned to the projection
				// worker.

				for (auto& [id, geom] : context.contourRecords) {
					filter_nesting_rings(geom);
				}

#ifdef ZK_DEBUG_VIEW
				{
					using namespace nesting::debug_view;
					// Visualize each loaded contour geometry (outer + holes)
					auto& _dbg_contours = context.contourRecords;  // inspect in debugger
					BgMultiPolygon _dbg_allContours;
					for (const auto& [id, geom] : context.contourRecords) {
						auto bgGeom = to_bg_multipolygon(geom);
						for (auto& poly : bgGeom) {
							_dbg_allContours.push_back(std::move(poly));
						}
					}

					// ── Per-contour with holes (individual BgPolygon per contour) ─
					// Each BgPolygon has the outer ring + assigned inner (hole) rings
					BgPolygon _dbg_contour0, _dbg_contour1, _dbg_contour2, _dbg_contour3, _dbg_contour4;
					int _dbg_contourIdx = 0;
					for (const auto& [id, geom] : context.contourRecords) {
						for (const auto& outer : geom.outerContours) {
							if (outer.size() < 3) continue;
							BgPolygon poly;
							append_loop_to(poly.outer(), outer);
							bg::correct(poly);
							for (const auto& hole : geom.holes) {
								if (hole.size() < 3) continue;
								BgPoint sample = to_bg_point(hole.front());
								try {
									if (bg::within(sample, poly)) {
										poly.inners().resize(poly.inners().size() + 1);
										append_loop_to(poly.inners().back(), hole);
										bg::correct(poly);
									}
								}
								catch (...) {}
							}
							switch (_dbg_contourIdx++) {
							case 0: _dbg_contour0 = std::move(poly); break;
							case 1: _dbg_contour1 = std::move(poly); break;
							case 2: _dbg_contour2 = std::move(poly); break;
							case 3: _dbg_contour3 = std::move(poly); break;
							case 4: _dbg_contour4 = std::move(poly); break;
							default: break;
							}
						}
					}

					// ── Hole-only rings (individual BgPolygon) ─────────────
					BgPolygon _dbg_hole0, _dbg_hole1, _dbg_hole2, _dbg_hole3, _dbg_hole4;
					int _dbg_holeIdx = 0;
					for (const auto& [id, geom] : context.contourRecords) {
						for (const auto& hole : geom.holes) {
							if (hole.size() < 3) continue;
							BgPolygon p;
							append_loop_to(p.outer(), hole);
							bg::correct(p);
							switch (_dbg_holeIdx++) {
							case 0: _dbg_hole0 = std::move(p); break;
							case 1: _dbg_hole1 = std::move(p); break;
							case 2: _dbg_hole2 = std::move(p); break;
							case 3: _dbg_hole3 = std::move(p); break;
							case 4: _dbg_hole4 = std::move(p); break;
							default: break;
							}
						}
					}

					// Place breakpoint here → hover _dbg_allContours / _dbg_contours
					// → hover _dbg_contour0 .. _dbg_contour4 (outer+inner rings)
					// → hover _dbg_hole0 .. _dbg_hole4 (hole-only rings)
					// _dbg_contourIdx / _dbg_holeIdx = total count
				}
#endif

				// L3 — per-order business precheck
				if (!precheckPort.run(context, &error)) {
					std::cerr << error << '\n';
					common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
						{ "msg", common::json_string("order_precheck_failed") },
						{ "taskId", common::json_string(context.taskId) },
						{ "reason", common::json_string(error) });
					BusinessResult failed;
					failed.taskId = context.taskId;
					failed.taskStatus = "FAILED";
					failed.taskFailureDetail = FailureDetail{ "ORDER_PRECHECK_FAILED", error };
				failed.partGap = representative_part_gap(context);
					for (const auto& order : context.orderContexts) {
						failed.totalPartsInput += static_cast<std::size_t>(std::max(order.quantity, 0));
					}
					return failed;
				}

				// L2 — expand order quantities to concrete PartInstance list (domain utility)
				const auto instances = expand_part_instances(context);
				common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
					{ "msg", common::json_string("part_instances_expanded") },
					{ "taskId", common::json_string(context.taskId) },
					{ "instanceCount", common::json_value(instances.size()) });

				// L7 — BLF placement + failure rollback + refill loop
				auto plan = repairPort.run(context, instances, cache);

#ifdef ZK_DEBUG_VIEW
				{
					using namespace nesting::debug_view;

					// ── 1. Sheet boundaries ─────────────────────────────────
					BgMultiPolygon _dbg_sheets;
					for (const auto& sheet : plan.sheets) {
						BgPolygon sheetBox;
						bg::append(sheetBox.outer(), BgPoint(sheet.spec.marginLeft, sheet.spec.marginBottom));
						bg::append(sheetBox.outer(), BgPoint(sheet.spec.width - sheet.spec.marginRight, sheet.spec.marginBottom));
						bg::append(sheetBox.outer(), BgPoint(sheet.spec.width - sheet.spec.marginRight, sheet.spec.height - sheet.spec.marginTop));
						bg::append(sheetBox.outer(), BgPoint(sheet.spec.marginLeft, sheet.spec.height - sheet.spec.marginTop));
						bg::append(sheetBox.outer(), BgPoint(sheet.spec.marginLeft, sheet.spec.marginBottom));
						bg::correct(sheetBox);
						_dbg_sheets.push_back(std::move(sheetBox));
					}

					// ── 2. Placed parts (precise polygons with rotation) ──
					BgMultiPolygon _dbg_placed;
					for (const auto& sheet : plan.sheets) {
						for (const auto& p : sheet.placements) {
							auto it = context.contourRecords.find(p.contour_id);
							if (it == context.contourRecords.end()) {
								_dbg_placed.push_back(to_bg_placement_bbox(p));
								continue;
							}
							_dbg_placed.push_back(to_bg_placement_precise(p, it->second));
						}
					}

					// ── 3. Unplaced instances (bboxes) ──────────────────────
					BgMultiPolygon _dbg_unplaced;
					for (const auto& inst : plan.unplacedInstances) {
						auto it = context.contourRecords.find(inst.contour_id);
						if (it != context.contourRecords.end()) {
							BgPolygon box;
							double hw = it->second.boundingBox.width;
							double hh = it->second.boundingBox.height;
							bg::append(box.outer(), BgPoint(0, 0));
							bg::append(box.outer(), BgPoint(hw, 0));
							bg::append(box.outer(), BgPoint(hw, hh));
							bg::append(box.outer(), BgPoint(0, hh));
							bg::append(box.outer(), BgPoint(0, 0));
							bg::correct(box);
							_dbg_unplaced.push_back(std::move(box));
						}
					}

					// ── 4. Per-sheet breakdown (array for inspection) ───
					std::vector<BgMultiPolygon> _dbg_perSheet;
					for (const auto& sheet : plan.sheets) {
						BgMultiPolygon sheetParts;
						for (const auto& p : sheet.placements) {
							auto it = context.contourRecords.find(p.contour_id);
							if (it != context.contourRecords.end()) {
								sheetParts.push_back(to_bg_placement_precise(p, it->second));
							}
							else {
								sheetParts.push_back(to_bg_placement_bbox(p));
							}
						}
						_dbg_perSheet.push_back(std::move(sheetParts));
					}

					// Place breakpoint here → hover: _dbg_sheets, _dbg_placed, _dbg_unplaced, _dbg_perSheet
					// Summary stats:
					int _dbg_placedCount = 0;
					int _dbg_unplacedCount = static_cast<int>(plan.unplacedInstances.size());
					int _dbg_sheetCount = static_cast<int>(plan.sheets.size());
					for (const auto& s : plan.sheets) _dbg_placedCount += static_cast<int>(s.placements.size());
				}
#endif

				if (capturedPlan != nullptr) {
					*capturedPlan = plan;
				}

				std::string planInvalidReason;
				const bool planGeometryValid = placement_plan_geometry_valid(context, plan, &planInvalidReason);
				if (!planGeometryValid) {
					common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
						{ "msg", common::json_string("placement_plan_validation_failed") },
						{ "taskId", common::json_string(context.taskId) },
						{ "reason", common::json_string(planInvalidReason) });
					BusinessResult failed;
					failed.taskId = context.taskId;
					failed.taskStatus = "FAILED";
					failed.taskFailureDetail = FailureDetail{ "PLACEMENT_GEOMETRY_INVALID", planInvalidReason };
				failed.partGap = representative_part_gap(context, plan);
					for (const auto& order : context.orderContexts) {
						failed.totalPartsInput += static_cast<std::size_t>(std::max(order.quantity, 0));
					}
					return failed;
				}

				// Tail-sheet adaptive trimming (尾料自适应切割). Runs AFTER geometry
				// validation (validated against the original margins) and BEFORE the
				// plan is captured for IPC / result assembly. Applies to any valid plan
				// regardless of final taskStatus — behavior stays consistent between
				// SUCCESS and partial-failure tasks. Part coordinates/rotations untouched.
				const bool trimmingApplied = apply_tail_sheet_trimming(context, plan);

				if (capturedPlan != nullptr) {
					*capturedPlan = plan;
				}

				const auto endedAt = std::chrono::steady_clock::now();
				const auto durationSeconds =
					std::chrono::duration<double>(endedAt - startedAt).count();
				const auto cacheStats = cache.stats();
				const auto totalInflightHits =
					cacheStats.inflightDimensionHits +
					cacheStats.inflightContourHits +
					cacheStats.inflightPolygonHits;
				const auto totalInflightWaits =
					cacheStats.inflightDimensionWaits +
					cacheStats.inflightContourWaits +
					cacheStats.inflightPolygonWaits;
				const auto totalInflightWaitNs =
					cacheStats.inflightDimensionWaitNs +
					cacheStats.inflightContourWaitNs +
					cacheStats.inflightPolygonWaitNs;
				const auto avgInflightWaitMs = totalInflightWaits == 0
					? 0.0
					: ns_to_ms(totalInflightWaitNs) / static_cast<double>(totalInflightWaits);
				const auto hotInflightKeys = cache.top_inflight_wait_keys(kInflightHotKeyTopN);
				const auto dimensionHotInflightKeys = cache.top_inflight_wait_keys(kInflightHotKeyTopN, "dimension");
				const auto contourHotInflightKeys = cache.top_inflight_wait_keys(kInflightHotKeyTopN, "contour");
				const auto polygonHotInflightKeys = cache.top_inflight_wait_keys(kInflightHotKeyTopN, "polygon");

				common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
					{ "msg", common::json_string("nfp_cache_inflight_summary") },
					{ "taskId", common::json_string(context.taskId) },
					{ "cacheEntries", common::json_value(cache.entry_count()) },
					{ "duplicateBuildsAvoidedEstimate", common::json_value(totalInflightHits) },
					{ "inflightHitsTotal", common::json_value(totalInflightHits) },
					{ "inflightWaitsTotal", common::json_value(totalInflightWaits) },
					{ "inflightWaitMsTotal", common::json_value(ns_to_ms(totalInflightWaitNs)) },
					{ "inflightWaitMsAvg", common::json_value(avgInflightWaitMs) },
					{ "dimensionInflightHits", common::json_value(cacheStats.inflightDimensionHits) },
					{ "dimensionInflightWaits", common::json_value(cacheStats.inflightDimensionWaits) },
					{ "dimensionInflightWaitMs", common::json_value(ns_to_ms(cacheStats.inflightDimensionWaitNs)) },
					{ "contourInflightHits", common::json_value(cacheStats.inflightContourHits) },
					{ "contourInflightWaits", common::json_value(cacheStats.inflightContourWaits) },
					{ "contourInflightWaitMs", common::json_value(ns_to_ms(cacheStats.inflightContourWaitNs)) },
					{ "polygonInflightHits", common::json_value(cacheStats.inflightPolygonHits) },
					{ "polygonInflightWaits", common::json_value(cacheStats.inflightPolygonWaits) },
					{ "polygonInflightWaitMs", common::json_value(ns_to_ms(cacheStats.inflightPolygonWaitNs)) },
					{ "hotInflightKeys", to_inflight_hot_key_json(hotInflightKeys, totalInflightWaitNs).dump() },
					{ "hotInflightKeysByCategory", to_inflight_hot_key_by_category_json(
						dimensionHotInflightKeys,
						contourHotInflightKeys,
						polygonHotInflightKeys,
						totalInflightWaitNs,
						cacheStats.inflightDimensionWaitNs,
						cacheStats.inflightContourWaitNs,
						cacheStats.inflightPolygonWaitNs).dump() });

				// Build minimal result summary — full BusinessResult assembly
				// is performed by the projection worker via IPC.
				BusinessResult result;
				result.taskId = context.taskId;
				result.nestingDuration = durationSeconds;
				result.trimmingApplied = trimmingApplied ? 1 : 0;
			// Use the first placed sheet's effective part gap as the representative value.
			// Falls back to context.partGap (request default) if no sheet has placements.
			result.partGap = representative_part_gap(context, plan);
			std::size_t placedCount = 0;
			for (const auto& sheet : plan.sheets) {
				placedCount += sheet.placements.size();
			}				const std::size_t unplacedCount = plan.unplacedInstances.size();
				std::size_t inputTotal = 0;
				for (const auto& order : context.orderContexts) {
					inputTotal += static_cast<std::size_t>(std::max(order.quantity, 0));
				}

				result.totalPartsInput = inputTotal;
				result.placedPartCount = placedCount;
				result.unplacedPartCount = unplacedCount;

				// Collect successful / failed morders
				std::set<std::string> placedMorders;
				for (const auto& sheet : plan.sheets) {
					for (const auto& placement : sheet.placements) {
						placedMorders.insert(placement.morder_no);
					}
				}
				for (const auto& order : context.orderContexts) {
					if (order.status == OrderStatus::Failed) {
						result.failedMorders.push_back(order.morder_no);
					}
					else if (placedCount > 0 && placedMorders.count(order.morder_no) == 0) {
						result.failedMorders.push_back(order.morder_no);
					}
					else if (order.quantity > 0) {
						result.successfulMorders.push_back(order.morder_no);
					}
				}
				for (const auto& entry : context.prefailedMorders) {
					if (std::find(result.failedMorders.begin(), result.failedMorders.end(), entry.first) == result.failedMorders.end()) {
						result.failedMorders.push_back(entry.first);
					}
				}

				result.failureDetails = context.failureDetails;
				for (const auto& entry : context.prefailedMorders) {
					if (result.failureDetails.find(entry.first) == result.failureDetails.end()) {
						result.failureDetails[entry.first] = entry.second;
					}
				}

				result.taskStatus = (planGeometryValid && result.failedMorders.empty()) ? "SUCCESS" : "FAILED";
				if (!planGeometryValid) {
					result.taskFailureDetail = FailureDetail{
						"PLACEMENT_GEOMETRY_INVALID",
						planInvalidReason.empty() ? "placement plan failed final geometry validation" : planInvalidReason };
				}
				else if (!result.failedMorders.empty()) {
					result.taskFailureDetail = FailureDetail{
						"NESTING_PARTIAL_FAILURE",
						"some orders were not fully placed" };
				}

				// Coarse sheet statistics
				result.grossUtilizationRate = 0.0;
				if (!plan.sheets.empty()) {
					double totalSheetArea = 0.0;
					double totalPartArea = 0.0;
					for (const auto& sheet : plan.sheets) {
						totalSheetArea += sheet.spec.width * sheet.spec.height;
						totalPartArea += sheet.grossAreaUsed;
					}
					if (totalSheetArea > 0.0) {
						result.grossUtilizationRate = totalPartArea / totalSheetArea;
					}
				}

				common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
					{ "msg", common::json_string("nesting_complete") },
					{ "taskId", common::json_string(context.taskId) },
					{ "status", common::json_string(result.taskStatus) },
					{ "durationSeconds", common::json_value(durationSeconds) },
					{ "placed", common::json_value(result.placedPartCount) },
					{ "unplaced", common::json_value(result.unplacedPartCount) },
					{ "sheetCount", common::json_value(plan.sheets.size()) },
					{ "trimmingApplied", common::json_value(result.trimmingApplied) });

#ifdef ZK_DEBUG_VIEW
				{
					using namespace nesting::debug_view;

					// ── 1. Per-sheet placed parts (plan data, since result.sheets is empty here) ─
					std::vector<BgMultiPolygon> _dbg_resultSheets;
					for (const auto& sheet : plan.sheets) {
						BgMultiPolygon sheetParts;
						for (const auto& p : sheet.placements) {
							auto it = context.contourRecords.find(p.contour_id);
							if (it != context.contourRecords.end()) {
								sheetParts.push_back(to_bg_placement_precise(p, it->second));
							}
							else {
								sheetParts.push_back(to_bg_placement_bbox(p));
							}
						}
						_dbg_resultSheets.push_back(std::move(sheetParts));
					}

					// ── 2. Contour geometries from context (local coords) ──
					BgMultiPolygon _dbg_resultContours;
					for (const auto& [id, geom] : context.contourRecords) {
						BgPolygon poly;
						for (const auto& outer : geom.outerContours) {
							if (outer.size() < 3) continue;
							for (const auto& pt : outer)
								bg::append(poly.outer(), BgPoint(pt.x, pt.y));
							bg::correct(poly);
							break;
						}
						if (!poly.outer().empty()) _dbg_resultContours.push_back(std::move(poly));
					}

					// ── 3. Unplaced instances (plan data) ──────────────────
					BgMultiPolygon _dbg_resultUnplaced;
					for (const auto& inst : plan.unplacedInstances) {
						auto it = context.contourRecords.find(inst.contour_id);
						if (it != context.contourRecords.end()) {
							BgPolygon poly;
							for (const auto& outer : it->second.outerContours) {
								if (outer.size() < 3) continue;
								for (const auto& pt : outer)
									bg::append(poly.outer(), BgPoint(pt.x, pt.y));
								bg::correct(poly);
								break;
							}
							if (!poly.outer().empty()) _dbg_resultUnplaced.push_back(std::move(poly));
						}
					}

					// ── Summary scalars from result ─────────────────────────
					auto _dbg_taskStatus = result.taskStatus;
					auto _dbg_placedCount = result.placedPartCount;
					auto _dbg_unplacedCount = result.unplacedPartCount;
					auto _dbg_sheetCount = result.sheets.empty() ? plan.sheets.size() : result.sheets.size();
					auto _dbg_grossUtil = result.grossUtilizationRate;
					auto _dbg_durationSec = result.nestingDuration;
					// Place breakpoint here → hover: _dbg_resultSheets, _dbg_resultContours, _dbg_resultUnplaced
				}
#endif
				return result;
			}
			catch (...) {
				return make_unhandled_exception_result(
					inputContext,
					"orchestration",
					std::current_exception());
			}
		}

	}  // namespace

	BusinessResult run_nesting_worker(const TaskContext& inputContext, PlacementPlan* capturedPlan) {
		ContourReferenceLoaderAdapter        repoAdapter;
		DefaultPrecheckPolicyAdapter         precheckAdapter;
		DefaultRepairStrategyAdapter         legacyRepairAdapter;
		const char* solverEnv = std::getenv("NESTING_SOLVER");
		const std::string solverMode = solverEnv != nullptr ? std::string(solverEnv) : std::string("jagua");
		JaguaRepairStrategyAdapter jaguaAdapter(/*fallbackToLegacy=*/solverMode == "jagua_fallback");
		ports::IRepairStrategy& repairAdapter =
			(solverMode == "jagua" || solverMode == "jagua_fallback")
				? static_cast<ports::IRepairStrategy&>(jaguaAdapter)
				: static_cast<ports::IRepairStrategy&>(legacyRepairAdapter);
		try {
			return run_nesting_worker_impl(
				inputContext,
				repoAdapter,
				precheckAdapter,
				repairAdapter,
				capturedPlan);
		}
		catch (...) {
			return make_unhandled_exception_result(
				inputContext,
				"run_nesting_worker",
				std::current_exception());
		}
	}

	BusinessResult run_nesting_worker(
		const TaskContext& inputContext,
		ports::IContourRepository& repoPort,
		ports::IPrecheckPolicy& precheckPort,
		ports::IRepairStrategy& repairPort,
		PlacementPlan* capturedPlan) {
		try {
			return run_nesting_worker_impl(
				inputContext,
				repoPort,
				precheckPort,
				repairPort,
				capturedPlan);
		}
		catch (...) {
			return make_unhandled_exception_result(
				inputContext,
				"run_nesting_worker",
				std::current_exception());
		}
	}

}  // namespace nesting
