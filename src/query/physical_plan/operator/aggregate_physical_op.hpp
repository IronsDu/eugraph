#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/function/function_def.hpp"
#include "query/physical_plan/expression_compiler.hpp"
#include "query/physical_plan/operator/aggregate_distinct_set.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace eugraph {
namespace compute {

class AggregatePhysicalOp : public PhysicalOperator {
public:
    struct GroupKey {
        binder::BoundExpression expr;
        std::string name;
    };

    struct AggregateExpr {
        const function::FunctionDef* func_def = nullptr;
        std::vector<binder::BoundExpression> arguments;
        bool distinct;
        std::string name;
        bool is_internal = false; // accumulated but not output (inner aggregate of complex expression)
        bool keeps_nulls = false;
        /// Physical planner supplied storage kinds for graph arguments after
        /// resolving the actual slot representation. Missing entries keep the
        /// operator's conservative ANY fallback for graph kinds.
        std::vector<binder::BoundTypeKind> argument_storage_hints;
    };

    AggregatePhysicalOp(std::vector<GroupKey> group_keys, std::vector<AggregateExpr> aggregates,
                        std::unique_ptr<PhysicalOperator> child,
                        std::vector<binder::BoundTypeKind> output_type_kinds = {}, Schema input_schema = {})
        : group_keys_(std::move(group_keys)), aggregates_(std::move(aggregates)), child_(std::move(child)),
          output_type_kinds_(std::move(output_type_kinds)), input_schema_(std::move(input_schema)) {}

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;

    std::string toString() const override {
        return "Aggregate(keys=" + std::to_string(group_keys_.size()) + ", aggs=" + std::to_string(aggregates_.size()) +
               ")";
    }
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

    void compileExpressions(const TupleSlotLayout& input_layout) override {
        // Aggregate outputs (group keys + aggregate aliases) are addressed by
        // binder slots that the upstream layouts do not always carry. If a
        // ref's slot is missing from the physical layout, fall back to its
        // output name, exactly like the pre-slot-layout compiler: otherwise a
        // PE inserted between the aggregate and its consumer leaves the
        // bind-time column_index pointing at the wrong column.
        std::function<void(binder::BoundExpression&)> fix_missing = [&](binder::BoundExpression& expr) {
            forEachSubExpr(expr, [&](binder::BoundExpression& child) { fix_missing(child); });
            if (auto* ref = std::get_if<binder::BoundColumnRef>(&expr)) {
                if (!ref->name.empty() && input_layout.getColumnIndex(ref->slot_id) < 0) {
                    for (size_t ci = 0; ci < input_schema_.size(); ++ci) {
                        if (input_schema_[ci] == ref->name) {
                            ref->column_index = static_cast<uint32_t>(ci);
                            break;
                        }
                    }
                }
            }
        };
        for (auto& k : group_keys_)
            fix_missing(k.expr);
        for (auto& a : aggregates_)
            for (auto& arg : a.arguments)
                fix_missing(arg);
        ExpressionCompiler compiler(input_layout);
        for (auto& k : group_keys_)
            compiler.compile(k.expr);
        for (auto& a : aggregates_)
            for (auto& arg : a.arguments)
                compiler.compile(arg);
    }
    void deriveOutputLayout(const TupleSlotLayout& input_layout) override {
        // Aggregate output = group_keys + aggregates (new slots for each).
        // For now, use a fresh sequential layout since aggregate outputs
        // are new columns.
        TupleSlotLayout out;
        for (size_t i = 0; i < group_keys_.size() + aggregates_.size(); ++i)
            out.append(static_cast<uint32_t>(input_layout.size() + i + 1));
        slot_layout_ = std::move(out);
    }

    void explain(ExplainNode& node, const ExplainContext& ctx) const override {
        node.operator_name = "Aggregate";
        std::string keys;
        for (size_t i = 0; i < group_keys_.size(); ++i) {
            if (i > 0)
                keys += ", ";
            keys += formatExplainExpression(group_keys_[i].expr, ctx);
        }
        std::string aggs;
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            if (i > 0)
                aggs += ", ";
            const auto& agg = aggregates_[i];
            aggs += agg.func_def ? agg.func_def->name : "aggregate";
            if (agg.distinct)
                aggs += " DISTINCT";
            aggs += "(";
            for (size_t j = 0; j < agg.arguments.size(); ++j) {
                if (j > 0)
                    aggs += ", ";
                aggs += formatExplainExpression(agg.arguments[j], ctx);
            }
            aggs += ")";
            if (!agg.name.empty())
                aggs +=
                    " AS " + explainVariableName(agg.name) + (explainIsInternalAlias(agg.name) ? " [internal]" : "");
        }
        node.details.push_back("groupBy=[" + keys + "]");
        node.details.push_back("aggs=[" + aggs + "]");
    }
    std::string profileDetails() const override;

private:
    std::vector<GroupKey> group_keys_;
    std::vector<AggregateExpr> aggregates_;
    std::unique_ptr<PhysicalOperator> child_;
    std::vector<binder::BoundTypeKind> output_type_kinds_;
    Schema input_schema_;
    std::vector<AggregateDistinctSet::Kind> distinct_kinds_;
};

} // namespace compute
} // namespace eugraph
