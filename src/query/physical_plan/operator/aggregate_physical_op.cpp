#include "query/physical_plan/operator/aggregate_physical_op.hpp"

#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/evaluator/expression_evaluator.hpp"
#include "query/physical_plan/operator/aggregate_distinct_set.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

using BTK = binder::BoundTypeKind;

/// Whether an aggregate may read this argument from a typed column.
///
/// Entities/lists/maps/paths can change representation between plan stages
/// (VERTEX_REF -> VERTEX) and ANY may mix int/double at runtime; those stay on
/// the generic Value column, exactly as before.
///
/// Numeric aggregates (sum/avg) are arithmetic: promoting an int branch to
/// double cannot change the result. count only observes nullness, and its
/// DISTINCT key compares numerically, so a merged DOUBLE type may be coerced
/// safely. Value-preserving aggregates (collect/min/max/percentile) must keep a
/// merged DOUBLE argument on the generic path: a CASE with INT64 and DOUBLE
/// branches binds as DOUBLE but can still yield an int per row, and coercing it
/// would change the collected/returned variant (e.g. 5 -> 5.0).
bool allowsTypedStorage(const function::FunctionDef& fn, BTK kind) {
    const bool scalar = kind == BTK::INT64 || kind == BTK::DOUBLE || kind == BTK::BOOL || kind == BTK::STRING;
    if (!scalar)
        return false;
    if (fn.name == "sum" || fn.name == "avg")
        return kind == BTK::INT64 || kind == BTK::DOUBLE;
    if (fn.name == "count")
        return true;
    if (fn.name == "collect" || fn.name == "min" || fn.name == "max" || fn.name == "percentileDisc" ||
        fn.name == "percentileCont")
        return kind != BTK::DOUBLE;
    return false;
}

/// True when the first `n` rows of a FLAT column are all valid. Used to keep the
/// batch aggregate path on the identity selection instead of materialising a
/// row-index vector for every chunk.
bool allRowsValid(const Column& col, size_t n) {
    if (col.form == VectorForm::CONSTANT)
        return !col.isNull(0);
    if (col.form != VectorForm::FLAT || !col.buffer)
        return false;
    const auto& validity = col.buffer->validity;
    if (validity.empty())
        return true;
    const size_t full_bytes = n / 8;
    for (size_t i = 0; i < full_bytes; ++i) {
        if (validity[i] != 0xFF)
            return false;
    }
    const size_t remainder = n % 8;
    if (remainder != 0) {
        const uint8_t mask = static_cast<uint8_t>((1U << remainder) - 1U);
        if (full_bytes >= validity.size() || (validity[full_bytes] & mask) != mask)
            return false;
    }
    return true;
}

} // namespace

folly::coro::AsyncGenerator<DataChunk> AggregatePhysicalOp::executeChunk() {
    // Per-group aggregate state. distinct_sets mirror the typed storage of the
    // first argument (AggregateDistinctSet) instead of building a Value per row.
    struct GroupState {
        std::vector<std::unique_ptr<function::AggStateBase>> agg_states;
        std::vector<AggregateDistinctSet> distinct_sets;
        uint64_t dynamic_bytes = 0;
    };

    // Aggregate arguments are evaluated once per chunk into typed Columns.
    // Both the columns and the pointer view are reused across chunks so the
    // operator does not allocate fresh buffers for every 1024-row batch.
    struct EvaluatedAggregate {
        std::vector<Column> args;
        std::vector<const Column*> arg_views;
    };

    const bool has_aggregates = !aggregates_.empty();
    bool has_dynamic_memory = false;
    bool has_distinct_sets = false;
    for (const auto& agg : aggregates_) {
        if (agg.func_def && agg.func_def->agg_state_memory)
            has_dynamic_memory = true;
        if (agg.distinct)
            has_distinct_sets = true;
    }
    constexpr uint64_t kGroupFixedOverhead = 128;
    constexpr uint64_t kAggregateFixedOverhead = 96;
    const uint64_t group_fixed_bytes =
        kGroupFixedOverhead + static_cast<uint64_t>(aggregates_.size()) * kAggregateFixedOverhead;

    // Argument storage is fixed by the bound expression types: typed for
    // concrete scalars, ANY otherwise. DISTINCT key sets follow the first
    // argument's storage so they can hash without materialising a Value.
    std::vector<std::vector<BTK>> arg_storage(aggregates_.size());
    std::vector<AggregateDistinctSet::Kind> distinct_kinds(aggregates_.size(), AggregateDistinctSet::Kind::Generic);
    for (size_t a = 0; a < aggregates_.size(); ++a) {
        const auto& agg = aggregates_[a];
        if (!agg.func_def)
            continue; // Complex aggregate: arguments are evaluated during output substitution.
        arg_storage[a].reserve(agg.arguments.size());
        for (const auto& arg : agg.arguments) {
            const auto kind = binder::getBoundExprType(arg).kind;
            arg_storage[a].push_back(allowsTypedStorage(*agg.func_def, kind) ? kind : BTK::ANY);
        }
        if (agg.distinct && !arg_storage[a].empty())
            distinct_kinds[a] = AggregateDistinctSet::kindFor(arg_storage[a][0]);
    }

    // Batch updates bypass per-row dispatch for global, non-DISTINCT
    // aggregation (grouped updates need the per-row group lookup, DISTINCT
    // needs the per-row key set). Only aggregates that opt in via
    // FunctionDef::agg_update_batch participate.
    std::vector<bool> batch_update(aggregates_.size(), false);
    if (group_keys_.empty()) {
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            batch_update[i] = agg.func_def && agg.func_def->agg_update && agg.func_def->agg_update_batch &&
                              !agg.distinct && !agg.arguments.empty();
        }
    }
    // Reused selection buffers for batch aggregates whose first argument has
    // NULLs to skip (one per aggregate, grown on demand).
    std::vector<std::vector<uint32_t>> batch_rows(aggregates_.size());

    // With no GROUP BY, rows are only visited for aggregates that did not take
    // the batch path; skip the loop entirely when every aggregate is batched.
    const bool needs_row_updates =
        std::any_of(batch_update.begin(), batch_update.end(), [](bool batched) { return !batched; }) ||
        !group_keys_.empty();

    // A variadic aggregate with a literal NULL first argument (count(*),
    // collect(null), ...) must not have that null filtered out. The aggregate
    // still receives the literal-null column; this flag only controls the
    // operator's null-skipping policy, exactly as in the old implementation.
    std::vector<bool> literal_null_first_arg(aggregates_.size(), false);
    for (size_t i = 0; i < aggregates_.size(); ++i) {
        const auto& agg = aggregates_[i];
        literal_null_first_arg[i] = agg.func_def && agg.func_def->has_variadic_args && !agg.arguments.empty() &&
                                    std::holds_alternative<binder::BoundLiteral>(agg.arguments[0]) &&
                                    isNull(std::get<binder::BoundLiteral>(agg.arguments[0]).value);
    }

    std::vector<EvaluatedAggregate> evaluated(aggregates_.size());
    for (size_t a = 0; a < aggregates_.size(); ++a) {
        if (!aggregates_[a].func_def)
            continue;
        auto& plan = evaluated[a];
        plan.args.resize(aggregates_[a].arguments.size());
        plan.arg_views.reserve(plan.args.size());
        for (auto& col : plan.args)
            plan.arg_views.push_back(&col);
    }

    std::unordered_map<Row, GroupState, RowHash, RowEqual> groups;
    std::vector<Row> group_order;
    // Pointers into the node-based unordered_map stay valid across rehash;
    // output does not need to re-hash/re-compare nested list/path keys.
    std::vector<GroupState*> group_states;
    MemoryReservation memory(memoryTracker(), 0, MemoryClass::OperatorState);

    // Global aggregation (no GROUP BY) has exactly one group. Keeping it out of
    // the hash map removes a Row construction + lookup from every input row.
    GroupState single_group;
    bool has_single_group = false;

    auto init_group = [&](GroupState& state) {
        state.agg_states.reserve(aggregates_.size());
        state.distinct_sets.reserve(aggregates_.size());
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            state.agg_states.push_back(agg.func_def && agg.func_def->agg_init ? agg.func_def->agg_init() : nullptr);
            state.distinct_sets.emplace_back(distinct_kinds[i]);
        }
    };

    auto refresh_group_memory = [&](GroupState& state) {
        if (!has_dynamic_memory && !has_distinct_sets)
            return;
        uint64_t current = 0;
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            if (agg.func_def && agg.func_def->agg_state_memory && state.agg_states[i])
                current += agg.func_def->agg_state_memory(*state.agg_states[i]);
            if (agg.distinct)
                current += state.distinct_sets[i].memoryBytes();
        }
        if (current > state.dynamic_bytes)
            memory.grow(current - state.dynamic_bytes);
        else if (current < state.dynamic_bytes)
            memory.shrink(state.dynamic_bytes - current);
        state.dynamic_bytes = current;
    };

    auto update_row = [&](GroupState& state, size_t row) {
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            if (batch_update[i])
                continue; // already processed over the whole chunk
            const auto& agg = aggregates_[i];
            if (!agg.func_def || !agg.func_def->agg_update || !state.agg_states[i])
                continue;

            const auto& plan = evaluated[i];
            // Null policy is exactly the old one: count(*) / a variadic
            // literal-null argument never skips; collect keeps nulls; all
            // other aggregates skip a null first argument. DISTINCT always
            // skips nulls because the skip condition is evaluated first.
            if (!literal_null_first_arg[i] && !plan.args.empty() && plan.args[0].isNull(row) &&
                !(agg.keeps_nulls && !agg.distinct))
                continue;

            if (agg.distinct) {
                const bool fresh = plan.args.empty() ? state.distinct_sets[i].insertEmpty()
                                                     : state.distinct_sets[i].insert(plan.args[0], row);
                if (!fresh)
                    continue;
            }

            function::AggregateInput input{std::span<const Column* const>(plan.arg_views.data(), plan.arg_views.size()),
                                           row};
            agg.func_def->agg_update(*state.agg_states[i], input);
        }
        refresh_group_memory(state);
    };

    auto child_gen = cancellable(child_->executeChunkTraced());
    ExpressionEvaluator evaluator(eval_ctx_);

    std::vector<const binder::BoundExpression*> prefetch_exprs;
    prefetch_exprs.reserve(group_keys_.size());
    for (const auto& key : group_keys_)
        prefetch_exprs.push_back(&key.expr);
    for (const auto& agg : aggregates_) {
        for (const auto& arg : agg.arguments)
            prefetch_exprs.push_back(&arg);
    }

    std::vector<Column> key_columns(group_keys_.size());

    while (auto chunk = co_await child_gen.next()) {
        const size_t n = chunk->numRows();
        if (n == 0)
            continue;

        evaluator.resetForChunk();

        // Reuse the key columns and their buffers; the Row map still owns the
        // Values used as keys, so the columns themselves stay ANY.
        for (size_t c = 0; c < group_keys_.size(); ++c) {
            key_columns[c].resetFlat(BTK::ANY, n);
            evaluator.evaluate(group_keys_[c].expr, *chunk, key_columns[c]);
        }

        for (size_t a = 0; a < aggregates_.size(); ++a) {
            const auto& agg = aggregates_[a];
            if (!agg.func_def)
                continue;
            auto& plan = evaluated[a];
            for (size_t j = 0; j < agg.arguments.size(); ++j) {
                plan.args[j].resetFlat(arg_storage[a][j], n);
                evaluator.evaluate(agg.arguments[j], *chunk, plan.args[j]);
            }
        }

        if (group_keys_.empty()) {
            if (!has_single_group) {
                init_group(single_group);
                has_single_group = true;
                memory.grow(group_fixed_bytes);
            }
            for (size_t i = 0; i < aggregates_.size(); ++i) {
                if (!batch_update[i] || !single_group.agg_states[i])
                    continue;
                const auto& agg = aggregates_[i];
                const auto& plan = evaluated[i];
                function::AggregateBatchRows rows;
                if (!literal_null_first_arg[i] && !agg.keeps_nulls && !plan.args.empty()) {
                    // Null-skipping aggregates receive exactly the non-NULL rows.
                    if (allRowsValid(plan.args[0], n)) {
                        rows.count = n;
                    } else {
                        auto& selected = batch_rows[i];
                        selected.clear();
                        selected.reserve(n);
                        for (size_t r = 0; r < n; ++r) {
                            if (!plan.args[0].isNull(r))
                                selected.push_back(static_cast<uint32_t>(r));
                        }
                        rows.indices = selected.data();
                        rows.count = selected.size();
                    }
                } else {
                    // count(*) / collect keep every row (collect also keeps NULLs).
                    rows.count = n;
                }
                agg.func_def->agg_update_batch(
                    *single_group.agg_states[i],
                    std::span<const Column* const>(plan.arg_views.data(), plan.arg_views.size()), rows);
            }
            refresh_group_memory(single_group);
        }

        if (!needs_row_updates && group_keys_.empty())
            continue;

        for (size_t r = 0; r < n; ++r) {
            if (group_keys_.empty()) {
                update_row(single_group, r);
                continue;
            }

            Row key;
            key.reserve(group_keys_.size());
            for (const auto& col : key_columns)
                key.push_back(col.getValue(r));

            auto it = groups.find(key);
            if (it == groups.end()) {
                const uint64_t key_bytes = estimateRowBytes(key);
                memory.grow(key_bytes * 2 + group_fixed_bytes);
                GroupState gs;
                init_group(gs);
                it = groups.emplace(std::move(key), std::move(gs)).first;
                group_order.push_back(it->first);
                group_states.push_back(&it->second);
            }
            update_row(it->second, r);
        }
    }

    // Build output FLAT DataChunk.
    size_t visible_aggs = 0;
    for (const auto& a : aggregates_)
        if (!a.is_internal)
            ++visible_aggs;
    size_t out_cols = group_keys_.size() + visible_aggs;

    auto buildOutputChunk = [&]() -> DataChunk {
        DataChunk dc;
        for (size_t c = 0; c < out_cols; ++c) {
            auto kind = (c < output_type_kinds_.size()) ? output_type_kinds_[c] : binder::BoundTypeKind::ANY;
            dc.columns.push_back(Column::flat(kind, DataChunk::DEFAULT_CAPACITY));
        }
        return dc;
    };

    DataChunk output = buildOutputChunk();
    size_t row_idx = 0;

    const size_t group_count =
        group_keys_.empty() ? ((has_single_group && has_aggregates) ? 1 : 0) : group_order.size();
    for (size_t gi = 0; gi < group_count; ++gi) {
        const Row* key = group_keys_.empty() ? nullptr : &group_order[gi];
        GroupState& state = group_keys_.empty() ? single_group : *group_states[gi];

        if (key != nullptr) {
            for (size_t c = 0; c < key->size(); ++c)
                output.columns[c].setValue(row_idx, (*key)[c]);
        }

        size_t visible_col = group_keys_.size();
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            if (agg.is_internal) {
                // Internal aggregates are accumulated but not output.
                // They serve as inputs to complex aggregate expressions.
                continue;
            }
            size_t col_idx = visible_col++;

            if (agg.func_def && agg.func_def->agg_finalize && state.agg_states[i]) {
                output.columns[col_idx].setValue(row_idx, agg.func_def->agg_finalize(*state.agg_states[i]));
            } else if (!agg.func_def) {
                // Complex aggregate: find internal aggregates that provide inner results,
                // build substitution map, then evaluate the full expression.
                std::unordered_map<const function::FunctionDef*, Value> subs;
                for (size_t j = 0; j < aggregates_.size(); ++j) {
                    if (aggregates_[j].is_internal && aggregates_[j].func_def && state.agg_states[j] &&
                        aggregates_[j].func_def->agg_finalize)
                        subs[aggregates_[j].func_def] = aggregates_[j].func_def->agg_finalize(*state.agg_states[j]);
                }
                DataChunk eval_chunk;
                eval_chunk.count = 1;
                ExpressionEvaluator out_eval(eval_ctx_);
                out_eval.aggregate_substitutions = &subs;
                auto result_col = Column::flat(binder::BoundTypeKind::ANY, 1);
                out_eval.evaluate(agg.arguments[0], eval_chunk, result_col);
                output.columns[col_idx].setValue(row_idx, result_col.getValue(0));
            } else {
                output.columns[col_idx].setNull(row_idx);
            }
        }

        ++row_idx;
        ++output.count;

        if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
            co_yield std::move(output);
            output = buildOutputChunk();
            row_idx = 0;
        }
    }

    // Empty input with aggregates but no group keys → yield one row with default values.
    if (group_keys_.empty() && !has_single_group && has_aggregates) {
        size_t out_idx = 0;
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            if (aggregates_[i].is_internal)
                continue;
            const auto& agg = aggregates_[i];
            if (agg.func_def && agg.func_def->agg_init && agg.func_def->agg_finalize) {
                auto init_state = agg.func_def->agg_init();
                output.columns[out_idx].setValue(0, agg.func_def->agg_finalize(*init_state));
            } else if (!agg.func_def) {
                // Complex aggregate (e.g. size(collect(...))): substitute internal
                // aggregate results with their empty-init values, then evaluate.
                std::unordered_map<const function::FunctionDef*, Value> subs;
                for (size_t j = 0; j < aggregates_.size(); ++j) {
                    if (aggregates_[j].is_internal && aggregates_[j].func_def && aggregates_[j].func_def->agg_init &&
                        aggregates_[j].func_def->agg_finalize) {
                        auto init_state = aggregates_[j].func_def->agg_init();
                        subs[aggregates_[j].func_def] = aggregates_[j].func_def->agg_finalize(*init_state);
                    }
                }
                DataChunk eval_chunk;
                eval_chunk.count = 1;
                ExpressionEvaluator out_eval(eval_ctx_);
                out_eval.aggregate_substitutions = &subs;
                auto result_col = Column::flat(binder::BoundTypeKind::ANY, 1);
                out_eval.evaluate(agg.arguments[0], eval_chunk, result_col);
                output.columns[out_idx].setValue(0, result_col.getValue(0));
            } else {
                output.columns[out_idx].setNull(0);
            }
            ++out_idx;
        }
        output.count = 1;
    }

    if (output.count > 0) {
        co_yield std::move(output);
    }
}

} // namespace compute
} // namespace eugraph
