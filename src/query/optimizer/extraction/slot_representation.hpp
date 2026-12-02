#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <unordered_map>

namespace eugraph {
namespace optimizer {

/// Runtime representation of a slot's column: the semantic VERTEX/EDGE type
/// is a binder contract, but a forwarded entity may still be stored as
/// VERTEX_REF/EDGE_KEY until ProjectionExtract constructs the object. This map
/// is derived from the extraction plans + source operator kinds and is the
/// only input physical lowering may use for output-type adjustment.
using SlotRepresentationMap = std::unordered_map<binder::SlotId, binder::BoundType>;

/// `plans`/`source_types` describe the extraction layout; `carriers` maps each
/// Project's output columns to the slot whose representation they inherit.
/// Read-only; no plan mutation.
SlotRepresentationMap analyzeSlotRepresentations(const binder::BoundLogicalOperator& root, const PEPlans& plans,
                                                 const SourceTypes& source_types, const ProjectionCarriers& carriers);

} // namespace optimizer
} // namespace eugraph
