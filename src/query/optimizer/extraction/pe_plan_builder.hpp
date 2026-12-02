#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/planner/slot_id.hpp"

namespace eugraph {
namespace optimizer {

struct PropertyDemand;

/// Decide the PE output columns for every requirement and allocate the
/// internal slot_ids they need (`alloc.nextInternal()`). This is the only
/// place that turns requirements into slots: a whole-object requirement either
/// aliases an already-constructed source column or allocates one Construct
/// column; otherwise the plan gets flat per-property / coalesced columns plus
/// optional labels / edge-type columns.
///
/// `source_types` drives the covering decision: when need_whole_* is raised
/// but the source column is already a constructed VERTEX/EDGE, no new object
/// column is allocated — object_slot_id aliases source_slot_id, and
/// dispatchProjectionExtract skips the Construct emit.
PEPlans buildExtractionInfo(const PlanRequirements& reqs, const SourceTypes& source_types,
                            binder::SlotAllocator& alloc);

/// Unified extraction entry: allocate all PE columns once, then split them
/// into pre-LIMIT and deferred plans from PropertyDemand.
SplitPEPlans buildExtractionPlans(const PlanRequirements& reqs, const SourceTypes& source_types,
                                  const PropertyDemand& demand, binder::SlotAllocator& alloc);

} // namespace optimizer
} // namespace eugraph
