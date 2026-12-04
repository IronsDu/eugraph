#pragma once

#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_id.hpp"
#include "query/planner/slot_semantics.hpp"

#include <optional>
#include <string>

namespace eugraph {
namespace catalog {
class Catalog;
}
namespace optimizer {

/// One endpoint of `Filter(src.p = a OR dst.q = b)` directly above a
/// VarLenExpand. Owned by the analysis: the expressions point into the
/// predicate (read-only, stable for the duration of a rule call), values and
/// index ids are extracted facts.
struct VarlenOrSideFact {
    std::string variable;
    LabelId label = INVALID_LABEL_ID;
    uint16_t prop_id = 0;
    std::string property_name;
    PropertyValue value;
    /// Index usable for this endpoint's label/property (0 = none).
    uint32_t index_id = 0;
    /// Binder slot of the endpoint variable (never allocated here).
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    const binder::BoundExpression* property_ref = nullptr;
    const binder::BoundExpression* value_expr = nullptr;
};

/// Read-only facts for the generic index-anchored VLE OR split:
///   Filter(src.p = a OR dst.q = b) over VLE(src -> dst)
/// Requires both endpoints indexable, single-label scans, and a VLE without
/// edge/path outputs (a reversed branch must describe the same endpoint rows).
struct VarlenOrConditionsFact {
    const binder::BoundVarLenExpandOp* vle = nullptr;
    const binder::BoundLabelScanOp* src_scan = nullptr;
    VarlenOrSideFact src;
    VarlenOrSideFact dst;
};

std::optional<VarlenOrConditionsFact> analyzeVarlenOrConditions(const binder::BoundFilterOp& filter,
                                                                const binder::BoundLogicalOperator& vle_op,
                                                                const binder::BoundLogicalOperator& scan_op,
                                                                const catalog::Catalog& catalog,
                                                                const binder::SlotSemanticMap* slot_semantics);

/// Direction used when the same VLE is traversed from its destination back to
/// its source (OUT <-> IN, ANY stays undirected).
cypher::RelationshipDirection reverseVarlenDirection(cypher::RelationshipDirection direction);

} // namespace optimizer
} // namespace eugraph
