#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {
namespace binder {
struct BoundExpandOp;
} // namespace binder

namespace optimizer {

/// Comparison operator of one pushed conjunct. Only scalar comparisons against
/// a literal are represented; everything else stays in the Filter.
enum class PredicateCompare : uint8_t {
    EQ,
    LT,
    LTE,
    GT,
    GTE
};

/// One `property <op> literal` conjunct. The literal is int64/double/bool;
/// the analyzer rejects any other type before publishing the descriptor.
struct PushedComparison {
    PredicateCompare op = PredicateCompare::EQ;
    PropertyValue literal;

    bool operator==(const PushedComparison& other) const {
        return op == other.op && literal == other.literal;
    }
};

/// optimizer/analysis decision for one single-hop Expand: read the destination
/// vertex property (the coalesce candidates below), evaluate the comparisons,
/// and drop rows that provably fail the WHERE conjuncts. The upper Filter is
/// kept, so a dropped row can only be one the Filter would also drop.
///
/// This is an execution strategy, not a logical rewrite: the plan shape, the
/// Filter and the property demand stay unchanged (Phase 1).
struct ExpandPushedPredicate {
    /// Destination binding the property access resolves to. Matches the
    /// Expand's `dst_slot_id` when both sides carry one.
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;

    /// Presentation/debug name of the property; not used for matching.
    std::string property_name;

    /// Coalesce candidates (label, prop) from `BoundPropertyRef::candidates`.
    /// All candidates declare the same scalar type.
    std::vector<std::pair<LabelId, uint16_t>> candidates;

    /// ANDed comparisons on that property.
    std::vector<PushedComparison> comparisons;

    /// Analysis-time selectivity estimate; 0.0 means unknown (no property
    /// distribution statistics yet), so the operator uses its runtime guard.
    double estimated_selectivity = 0.0;
};

/// Keyed by the logical Expand that produced the decision. The logical plan
/// outlives physical planning, so the pointer stays valid through lowering.
using ExpandPushedPredicateMap = std::unordered_map<const binder::BoundExpandOp*, ExpandPushedPredicate>;

} // namespace optimizer
} // namespace eugraph
