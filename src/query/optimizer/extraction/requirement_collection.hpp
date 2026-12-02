#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Walk the entire plan and collect per-slot requirements from all downstream
/// consumers (Project / Filter / Sort / Aggregate / Set / Remove / Delete /
/// Merge). Variable references are resolved via `resolver.slotForName` and
/// canonicalized via `resolver.canonicalOf` before keying the result.
///
/// Identity vs object: a bare entity forwarded by an intermediate Project or
/// used as an Aggregate group key does not raise whole-object demand. Slots
/// that are part of the statement output (terminal Project items / Aggregate
/// group keys) are re-marked whole after the walk, so `RETURN n` still builds
/// a VertexValue.
PlanRequirements collectPlanRequirements(const binder::BoundLogicalOperator& root, const SlotResolver& resolver,
                                         const std::unordered_map<LabelId, LabelDef>* label_defs = nullptr);

/// A collected entity that the whole plan never observes as an object: the list
/// is only counted and its elements are only used as pattern endpoints / UNWIND
/// input (late-materialisation "collected-list element demand", C2).
struct TopologyOnlyCollect {
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string name;
};

/// Read-only guard analysis for the above: returns the collected slots whose
/// whole-object demand may be dropped. Conservative (fails closed on any extra
/// observer, path element, DISTINCT collect or incomplete reference index).
std::vector<TopologyOnlyCollect> findTopologyOnlyCollectedEntities(const binder::BoundLogicalOperator& root,
                                                                   const SlotResolver& resolver);

/// Apply the guard to a requirement map: clear whole-object demand for the
/// returned slots. Read-only statements only (the guard assumes no writes).
void suppressTopologyOnlyCollectedDemand(PlanRequirements& reqs, const binder::BoundLogicalOperator& root,
                                         const SlotResolver& resolver, bool read_only);

/// Walk the bound plan and record, for each source slot, the BoundTypeKind of
/// the column produced by its defining operator. This tells the PE plan builder
/// whether the source is already a constructed object (VERTEX / EDGE — e.g.
/// from CreateNode / CreateEdge / Merge) or a topology form (VERTEX_REF /
/// EDGE_KEY — from LabelScan / Expand). When the source is already
/// constructed, PE must NOT append a redundant Construct column.
SourceTypes collectSourceTypes(const binder::BoundLogicalOperator& root, const SlotResolver& resolver);

} // namespace optimizer
} // namespace eugraph
