#pragma once

#include "query/optimizer/framework/memo.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"

#include <optional>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Read-only facts for a destination-first (reverse) fixed-length Expand chain
/// candidate. Produced by analysis only; candidate eligibility and costing stay
/// in the rule/CBO layers.
///
/// Eligibility:
/// - the chain is a linear sequence of fixed directed Expands with explicit
///   relationship types, ending at one plain single-label LabelScan;
/// - every Expand has one destination label and unique graph bindings/slots;
/// - the destination endpoint label has fewer vertices than the source label,
///   so the reverse traversal starts from the smaller label. This also keeps
///   the rule from reversing a candidate it already produced.
struct FixedChainDirectionFact {
    const binder::BoundLabelScanOp* source_scan = nullptr;
    /// Expands from the outermost (closest to the group root) to the innermost
    /// (directly above `source_scan`).
    std::vector<const binder::BoundExpandOp*> expands;
    LabelId source_label = INVALID_LABEL_ID;
    LabelId destination_label = INVALID_LABEL_ID;
    binder::SlotId source_slot = binder::INVALID_SLOT_ID;
    binder::SlotId destination_slot = binder::INVALID_SLOT_ID;
};

/// Analyze `expr` (which must be the group root Expand expression) and its
/// child groups. Returns nullopt unless the complete chain is eligible.
std::optional<FixedChainDirectionFact> analyzeFixedChainDirection(Memo& memo, GroupExpr& expr);

} // namespace optimizer
} // namespace eugraph
