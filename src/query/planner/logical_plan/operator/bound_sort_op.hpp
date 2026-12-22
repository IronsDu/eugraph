#pragma once

#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundSortOp {
    struct SortItem {
        BoundExpression expr;
        cypher::OrderBy::Direction direction;
    };

    /// Top-N window fused from an ancestor LIMIT/SKIP by the pre-CBO
    /// normalization pass (`AnnotateTopNNormalization`). When set, only rows
    /// [offset, capacity) of the sorted input can be observed: capacity is
    /// LIMIT+SKIP and offset is SKIP. The annotation is a plan-shape/ownership
    /// descriptor produced in optimizer/normalization; physical lowering only
    /// reads it and must not infer a window from the surrounding plan.
    ///
    /// The fused LIMIT/SKIP nodes are removed from the logical tree, so the
    /// annotation must survive binding → normalization → Memo clone → lowering
    /// (see clone/equality/hash and the clone regression test).
    struct TopNWindow {
        uint64_t capacity = 0;
        uint64_t offset = 0;
    };

    std::vector<SortItem> items;
    BoundLogicalOperator child;

    /// Set only by AnnotateTopNNormalization; std::nullopt keeps the plain Sort.
    std::optional<TopNWindow> top_n;

    /// Set by ChosenPlan materialization when the child already provides the
    /// requested order (e.g. an index range scan). This is a post-CBO
    /// lowering descriptor: the Sort is then implemented as a streaming
    /// window/pass-through instead of a heap or full sort. The RBO fallback
    /// keeps it false.
    bool input_ordered = false;
    /// Set by ChosenPlan materialization when the child provides a prefix of
    /// the sort keys and this is a TopN: lowering may stop the ordered child
    /// once the heap boundary is strictly worse than the incoming row's first
    /// key. The heap still performs the complete sort within that boundary.
    bool input_ordered_prefix = false;
    /// Optimizer descriptor set by GenerateOrderedProbeJoinRule: the Sort's
    /// child is the ordered probe-join candidate, whose probe stream is forced
    /// to provide the index order. This lets the verified prefix-streaming
    /// candidate use the child's normal winner without re-establishing the
    /// order context; lowering still performs the full in-heap sort.
    bool ordered_probe_verified = false;
};

} // namespace binder
} // namespace eugraph
