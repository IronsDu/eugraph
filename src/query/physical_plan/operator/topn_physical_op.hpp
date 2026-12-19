#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/physical_plan/expression_compiler.hpp"
#include "query/physical_plan/operator/topn_boundary_state.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace eugraph {
namespace compute {

/// Bounded Top-N: keeps at most `limit + offset` candidate rows in a max-heap
/// while draining the child, then emits the first `limit` rows of the sorted
/// result after dropping `offset` rows.
///
/// The operator is the lowering target of `BoundSortOp::top_n`, the window
/// annotation produced by the pre-CBO `AnnotateTopNNormalization` pass. The fused
/// LIMIT/SKIP nodes stay in the logical tree with `absorbed_by_top_n` set; It must not decide on its own whether
/// an ORDER BY/LIMIT pair is a Top-N: the physical planner only instantiates it
/// when the Sort carries the annotation.
///
/// Compared to Sort + Limit pushdown, the heap holds only surviving chunks:
/// input chunks with no row in the current candidate set are released as they
/// are evicted, so peak memory is bounded by the number of chunks contributing
/// to the top N instead of the whole input. Sort keys are compared with the
/// same `cypherCompareValues` semantics as Sort, so ASC/DESC/multi-key/NULL
/// ordering is identical.
class TopNPhysicalOp : public PhysicalOperator {
public:
    struct SortItem {
        binder::BoundExpression expr;
        bool ascending = true;
    };

    /// `limit` rows are emitted, after dropping `offset` rows. The heap only
    /// ever holds `limit + offset` candidates.
    TopNPhysicalOp(std::vector<SortItem> sort_items, size_t limit, size_t offset,
                   std::unique_ptr<PhysicalOperator> child, bool ordered_prefix = false)
        : sort_items_(std::move(sort_items)), limit_(limit), offset_(offset), child_(std::move(child)),
          ordered_prefix_(ordered_prefix) {}

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;

    std::string toString() const override;
    std::string profileDetails() const override;
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

    /// P9a: publish the current k-th best first key to the producer (decided by
    /// optimizer/analysis; lowering only wires the state).
    void setTopNBoundary(std::shared_ptr<TopNBoundaryState> state) {
        topn_boundary_ = std::move(state);
    }

    void compileExpressions(const TupleSlotLayout& input_layout) override {
        ExpressionCompiler compiler(input_layout);
        for (auto& item : sort_items_)
            compiler.compile(item.expr);
    }

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;

private:
    std::vector<SortItem> sort_items_;
    size_t limit_;
    size_t offset_;
    std::unique_ptr<PhysicalOperator> child_;
    std::shared_ptr<TopNBoundaryState> topn_boundary_;
    /// Optimizer descriptor (ChosenPlan): the child provides the first sort
    /// key in order, so a full heap may fail-fast once the incoming first key
    /// is strictly worse than the heap boundary. Equal keys still enter the
    /// heap so the remaining keys are ordered correctly.
    bool ordered_prefix_ = false;
    bool ordered_prefix_stopped_ = false;
};

} // namespace compute
} // namespace eugraph
