#pragma once

#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/slot_id.hpp"

#include <string>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundProjectOp {
    struct ProjectItem {
        BoundExpression expr;
        std::string alias;
        BoundType result_type;
        /// User SlotId of the output binding this item introduces (Q1: "which
        /// variable is this column?"). Assigned once by the binder, immutable
        /// afterwards — like every other user SlotId (`VariableId = SlotId`).
        ///
        /// Rules that rewrite/clone a Project must carry this field through
        /// (see cloneBoundLogicalOperator); they must never allocate.
        ///
        /// The *physical carrier column* of this output is not stored here:
        /// lowering derives it from `expr` + the PEPlan (Q2), so a forwarded
        /// variable may read a source column or an internal PE column without
        /// changing this identity.
        ///
        /// INVALID_SLOT_ID only for lowering-appended internal forwarding
        /// columns (`__fwd_*`); those carry an internal slot in `expr`.
        SlotId slot = INVALID_SLOT_ID;
    };
    std::vector<ProjectItem> items;
    BoundLogicalOperator child;
};

} // namespace binder
} // namespace eugraph
