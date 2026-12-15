#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/physical_plan/expression_compiler.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace compute {

class SortPhysicalOp : public PhysicalOperator {
public:
    struct SortItem {
        binder::BoundExpression expr;
        bool ascending = true;
    };

    SortPhysicalOp(std::vector<SortItem> sort_items, std::unique_ptr<PhysicalOperator> child)
        : sort_items_(std::move(sort_items)), child_(std::move(child)) {}

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;

    std::string toString() const override {
        return "Sort(items=" + std::to_string(sort_items_.size()) + ")";
    }
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

    void compileExpressions(const TupleSlotLayout& input_layout) override {
        ExpressionCompiler compiler(input_layout);
        for (auto& item : sort_items_)
            compiler.compile(item.expr);
    }

    /// A LIMIT above the Sort lets us keep only the best `limit` rows
    /// (bounded max-heap) instead of materializing and sorting every row.
    bool supportsLimitPushdown() const override {
        return true;
    }
    void setLimitHint(size_t limit) override {
        limit_hint_ = limit_hint_.has_value() ? std::min(*limit_hint_, limit) : limit;
        // A sort must consume its entire input to know the first N rows; the
        // hint is a bound on retained/emitted rows, never on child input.
    }

    void explain(ExplainNode& node, const ExplainContext& ctx) const override {
        node.operator_name = "Sort";
        std::string keys;
        for (size_t i = 0; i < sort_items_.size(); ++i) {
            if (i > 0)
                keys += ", ";
            keys += formatExplainExpression(sort_items_[i].expr, ctx);
            keys += sort_items_[i].ascending ? " ASC" : " DESC";
        }
        node.details.push_back("keys=[" + keys + "]");
    }

private:
    std::vector<SortItem> sort_items_;
    std::unique_ptr<PhysicalOperator> child_;
    std::optional<size_t> limit_hint_;
};

} // namespace compute
} // namespace eugraph
