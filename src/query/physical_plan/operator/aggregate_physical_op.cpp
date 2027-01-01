#include "query/physical_plan/operator/aggregate_physical_op.hpp"

#include "common/config/env_vars.hpp"
#include "common/types/query_error.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/evaluator/expression_evaluator.hpp"
#include "query/physical_plan/operator/aggregate_distinct_set.hpp"
#include "query/physical_plan/spill/coroutine_resume_guard.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"
#include "query/physical_plan/spill/spillable_row_store.hpp"

#include <folly/coro/Task.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

using BTK = binder::BoundTypeKind;

/// Conservative row-independence check used only to decide whether a spilled
/// DISTINCT percentile aggregate can be rebuilt without changing which
/// percentile argument wins. Parameters are query constants; anything that
/// reads a row/group value is treated as variable.
bool boundExpressionIsConstant(const binder::BoundExpression& expr) {
    return std::visit(
        [&](const auto& value) -> bool {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, binder::BoundLiteral> || std::is_same_v<T, binder::BoundParameter>) {
                return true;
            } else if constexpr (std::is_same_v<T, binder::BoundColumnRef> ||
                                 std::is_same_v<T, binder::BoundVariableRef>) {
                return false;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>> ||
                                 std::is_same_v<T, binder::BoundPatternComprehension>) {
                return false;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (value == nullptr || value->func_def == nullptr || value->func_def->is_volatile)
                    return false;
                for (const auto& arg : value->args) {
                    if (!boundExpressionIsConstant(arg))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                return value != nullptr && boundExpressionIsConstant(value->object);
            } else {
                bool constant = true;
                binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
                    if (constant && !boundExpressionIsConstant(child))
                        constant = false;
                });
                return constant;
            }
        },
        expr);
}

struct NumericAwareDistinctHash {
    size_t operator()(const Value& value) const noexcept {
        if (const auto* i = std::get_if<int64_t>(&value))
            return std::hash<double>{}(static_cast<double>(*i));
        if (const auto* d = std::get_if<double>(&value))
            return std::hash<double>{}(*d);
        return ValueHash{}(value);
    }
};

constexpr size_t kSpillPartitions = 16;
constexpr int kSpillMaxDepth = 4;

uint64_t spillMix64(uint64_t value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

size_t groupPartitionFor(const Row& key, int level) {
    const uint64_t seed = 0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(level + 1);
    return static_cast<size_t>(spillMix64(static_cast<uint64_t>(RowHash{}(key)) ^ seed) % kSpillPartitions);
}

size_t distinctPartitionFor(const Value& key, int level) {
    const uint64_t seed = 0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(level + 1);
    return static_cast<size_t>(spillMix64(static_cast<uint64_t>(NumericAwareDistinctHash{}(key)) ^ seed) %
                               kSpillPartitions);
}

using DistinctExtraArgs = std::unordered_map<Value, Row, NumericAwareDistinctHash, ValueContentEqual>;

struct DistinctEntryKey {
    Row group_key;
    bool has_distinct_key = false;
    Value distinct_key;
};

struct DistinctEntryKeyHash {
    size_t operator()(const DistinctEntryKey& key) const noexcept {
        size_t h = RowHash{}(key.group_key);
        if (key.has_distinct_key)
            h ^= NumericAwareDistinctHash{}(key.distinct_key) + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};

struct DistinctEntryKeyEqual {
    bool operator()(const DistinctEntryKey& a, const DistinctEntryKey& b) const noexcept {
        if (a.has_distinct_key != b.has_distinct_key)
            return false;
        if (!RowEqual{}(a.group_key, b.group_key))
            return false;
        return !a.has_distinct_key || ValueContentEqual{}(a.distinct_key, b.distinct_key);
    }
};

/// Per-group aggregate state. In the fast path it also holds the inline
/// DISTINCT sets. After the first spill the distinct sets are converted to
/// independent tables and only the non-distinct states remain here.
struct GroupState {
    std::vector<std::unique_ptr<function::AggStateBase>> agg_states;
    std::vector<AggregateDistinctSet> distinct_sets;
    std::vector<std::unique_ptr<DistinctExtraArgs>> distinct_extra_args;
    /// Incremental accounting for distinct_extra_args. Kept in sync on first
    /// key insertion so per-row memory refresh stays O(aggregates), not O(keys).
    std::vector<uint64_t> distinct_extra_args_bytes;
    uint64_t dynamic_bytes = 0;
    uint64_t base_bytes = 0;
};

/// Whether an aggregate may read this argument from a typed column.
///
/// Entity arguments are typed only when the physical planner resolved the
/// child's actual representation (VERTEX_REF / VERTEX / EDGE_KEY / EDGE) and
/// the aggregate can consume that representation (count/collect). Lists, maps,
/// paths, temporals, ANY and unresolved entity arguments stay on the generic
/// Value column.
///
/// Numeric aggregates (sum/avg) are arithmetic: promoting an int branch to
/// double cannot change the result. count only observes nullness, and its
/// DISTINCT key compares numerically, so a merged DOUBLE type may be coerced
/// safely. Value-preserving aggregates (collect/min/max/percentile) must keep a
/// merged DOUBLE argument on the generic path: a CASE with INT64 and DOUBLE
/// branches binds as DOUBLE but can still yield an int per row, and coercing it
/// would change the collected/returned variant (e.g. 5 -> 5.0).
bool allowsTypedStorage(const function::FunctionDef& fn, BTK kind) {
    const bool entity = kind == BTK::VERTEX || kind == BTK::VERTEX_REF || kind == BTK::EDGE || kind == BTK::EDGE_KEY;
    if (entity)
        return fn.name == "count" || fn.name == "collect";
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
    bool has_variable_distinct_percentile = false;
    for (const auto& agg : aggregates_) {
        if (!agg.distinct || !agg.func_def)
            continue;
        if (agg.func_def->name != "percentileDisc" && agg.func_def->name != "percentileCont")
            continue;
        if (agg.arguments.size() < 2 || !boundExpressionIsConstant(agg.arguments[1]))
            has_variable_distinct_percentile = true;
    }
    constexpr uint64_t kGroupFixedOverhead = 128;
    constexpr uint64_t kAggregateFixedOverhead = 96;
    const uint64_t group_fixed_bytes =
        kGroupFixedOverhead + static_cast<uint64_t>(aggregates_.size()) * kAggregateFixedOverhead;

    // Argument storage is typed for concrete scalars, and for entity
    // arguments only when the planner supplied the child's actual
    // representation; everything else stays ANY. DISTINCT key sets follow the
    // first argument's storage so they can hash without materialising a Value.
    std::vector<std::vector<BTK>> arg_storage(aggregates_.size());
    std::vector<AggregateDistinctSet::Kind> distinct_kinds(aggregates_.size(), AggregateDistinctSet::Kind::Generic);
    std::vector<bool> needs_extra_args(aggregates_.size(), false);
    const bool entity_typed_enabled = std::getenv(config::kEnvAggregateEntityTypedOff) == nullptr;
    for (size_t a = 0; a < aggregates_.size(); ++a) {
        const auto& agg = aggregates_[a];
        if (!agg.func_def)
            continue; // Complex aggregate: arguments are evaluated during output substitution.
        arg_storage[a].reserve(agg.arguments.size());
        for (size_t j = 0; j < agg.arguments.size(); ++j) {
            const auto& arg = agg.arguments[j];
            BTK kind = binder::getBoundExprType(arg).kind;
            if (binder::isSemanticGraphKind(kind) || binder::isTopologyKind(kind)) {
                // Entity representations must match the actual child slot.
                // Without a planner-resolved hint, keep the generic Value path.
                kind = BTK::ANY;
                if (entity_typed_enabled && j < agg.argument_storage_hints.size())
                    kind = agg.argument_storage_hints[j];
            }
            arg_storage[a].push_back(allowsTypedStorage(*agg.func_def, kind) ? kind : BTK::ANY);
        }
        if (agg.distinct && !arg_storage[a].empty())
            distinct_kinds[a] = AggregateDistinctSet::kindFor(arg_storage[a][0]);
        if (agg.func_def && agg.distinct && agg.arguments.size() > 1)
            needs_extra_args[a] = true;
    }
    distinct_kinds_ = distinct_kinds;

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
    using GroupMap = decltype(groups);
    MemoryReservation memory(memoryTracker(), 0, MemoryClass::OperatorState);

    // Global aggregation (no GROUP BY) has exactly one group. Keeping it out of
    // the hash map removes a Row construction + lookup from every input row.
    GroupState single_group;
    bool has_single_group = false;

    const auto query_ctx = queryContext();
    const std::shared_ptr<SpillContext> spill = query_ctx ? query_ctx->spillContext() : nullptr;
    const std::shared_ptr<SpillMemoryManager> spill_manager = query_ctx ? query_ctx->spillMemoryManager() : nullptr;
    std::unique_ptr<SpillMemoryState> spill_state;
    if (spill && spill_manager)
        spill_state = spill_manager->createState();

    bool converted = false;
    bool spill_requested = false;
    std::shared_ptr<SpillableRowStore> group_state_store;
    struct DistinctTable {
        int aggregate_index = -1;
        size_t arg_count = 0;
        std::shared_ptr<SpillableRowStore> store;
    };
    std::vector<DistinctTable> distinct_tables;
    std::vector<int> distinct_table_by_agg(aggregates_.size(), -1);
    std::vector<int> non_distinct_state_indices;
    std::vector<int> distinct_aggregate_indices;
    for (size_t i = 0; i < aggregates_.size(); ++i) {
        const auto& agg = aggregates_[i];
        if (!agg.func_def)
            continue;
        if (agg.distinct)
            distinct_aggregate_indices.push_back(static_cast<int>(i));
        else
            non_distinct_state_indices.push_back(static_cast<int>(i));
    }
    std::vector<std::shared_ptr<SpillableRowStore>> spill_stores;

    auto resetGroupMemory = [&]() {
        memory.reset();
        if (spill_state) {
            spill_state->setActual(0);
            spill_state->setRequested(0);
        }
    };

    auto syncSpillMemory = [&]() {
        if (spill_state) {
            spill_state->setActual(memory.bytes());
            spill_state->setRequested(memory.bytes());
        }
    };

    auto tryReserveGroupMemory = [&](uint64_t bytes) -> bool {
        if (bytes == 0)
            return true;
        if (!spill_state) {
            memory.grow(bytes);
            return true;
        }
        spill_state->setRequested(memory.bytes() + bytes);
        if (spill_state->actual() + bytes > spill_state->granted()) {
            spill_state->setRequested(memory.bytes());
            return false;
        }
        if (!memory.tryGrow(bytes)) {
            spill_state->setRequested(memory.bytes());
            return false;
        }
        spill_state->setActual(memory.bytes());
        return true;
    };

    auto initGroupStates = [&](GroupState& state) {
        state.agg_states.resize(aggregates_.size());
        state.distinct_sets.resize(aggregates_.size());
        state.distinct_extra_args.resize(aggregates_.size());
        state.distinct_extra_args_bytes.assign(aggregates_.size(), 0);
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            state.agg_states[i] = agg.func_def && agg.func_def->agg_init ? agg.func_def->agg_init() : nullptr;
            state.distinct_sets[i] = AggregateDistinctSet(distinct_kinds[i]);
            if (needs_extra_args[i])
                state.distinct_extra_args[i] = std::make_unique<DistinctExtraArgs>();
        }
    };

    auto initSpillGroupStates = [&](GroupState& state) {
        state.agg_states.resize(aggregates_.size());
        for (const int index : non_distinct_state_indices) {
            const auto& agg = aggregates_[static_cast<size_t>(index)];
            state.agg_states[static_cast<size_t>(index)] =
                agg.func_def && agg.func_def->agg_init ? agg.func_def->agg_init() : nullptr;
        }
    };

    auto init_group = [&](GroupState& state) { initGroupStates(state); };

    auto computeGroupDynamic = [&](const GroupState& state) -> uint64_t {
        uint64_t current = 0;
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            if (agg.func_def && agg.func_def->agg_state_memory && i < state.agg_states.size() && state.agg_states[i])
                current += agg.func_def->agg_state_memory(*state.agg_states[i]);
            if (agg.distinct) {
                if (i < state.distinct_sets.size())
                    current += state.distinct_sets[i].memoryBytes();
                if (i < state.distinct_extra_args_bytes.size())
                    current += state.distinct_extra_args_bytes[i];
            }
        }
        return current;
    };

    auto refresh_group_memory = [&](GroupState& state) {
        if (!has_dynamic_memory && !has_distinct_sets)
            return;
        const uint64_t current = computeGroupDynamic(state);
        if (current > state.dynamic_bytes) {
            if (!tryReserveGroupMemory(current - state.dynamic_bytes)) {
                spill_requested = true;
                return;
            }
        } else if (current < state.dynamic_bytes) {
            memory.shrink(state.dynamic_bytes - current);
            syncSpillMemory();
        }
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
                if (needs_extra_args[i] && state.distinct_extra_args[i]) {
                    Value key = plan.args[0].getValue(row);
                    Row extra;
                    extra.reserve(agg.arguments.size() - 1);
                    for (size_t j = 1; j < agg.arguments.size(); ++j)
                        extra.push_back(plan.args[j].getValue(row));
                    const uint64_t extra_bytes =
                        sizeof(Value) + estimateValuePayloadBytes(key, 4) + estimateRowBytes(extra) + 32;
                    auto [it, inserted] = state.distinct_extra_args[i]->emplace(std::move(key), std::move(extra));
                    (void)it;
                    if (inserted && i < state.distinct_extra_args_bytes.size())
                        state.distinct_extra_args_bytes[i] += extra_bytes;
                }
            }

            function::AggregateInput input{std::span<const Column* const>(plan.arg_views.data(), plan.arg_views.size()),
                                           row};
            agg.func_def->agg_update(*state.agg_states[i], input);
        }
        refresh_group_memory(state);
    };

    auto requireSpillCapability = [&](const AggregateExpr& agg) {
        if (!agg.func_def || !agg.func_def->agg_export_state || !agg.func_def->agg_import_state ||
            !agg.func_def->agg_combine_state) {
            const std::string name = agg.func_def ? agg.func_def->name : std::string("aggregate");
            throw QueryException(QueryErrorKind::ExecutionFailed,
                                 "MemoryLimitExceeded: Aggregate spill is not supported for aggregate function '" +
                                     name + "'");
        }
    };

    auto prepareGroupStateStore = [&]() -> folly::coro::Task<void> {
        if (group_state_store)
            co_return;
        group_state_store = std::make_shared<SpillableRowStore>(spill);
        spill_stores.push_back(group_state_store);
        for (size_t p = 0; p < kSpillPartitions; ++p)
            co_await group_state_store->spill(p);
    };

    auto prepareDistinctTables = [&]() -> folly::coro::Task<void> {
        if (!distinct_tables.empty() || distinct_aggregate_indices.empty())
            co_return;
        for (const int index : distinct_aggregate_indices) {
            const size_t agg_index = static_cast<size_t>(index);
            DistinctTable table;
            table.aggregate_index = index;
            table.arg_count = aggregates_[agg_index].arguments.size();
            table.store = std::make_shared<SpillableRowStore>(spill);
            spill_stores.push_back(table.store);
            for (size_t p = 0; p < kSpillPartitions; ++p)
                co_await table.store->spill(p);
            distinct_table_by_agg[agg_index] = static_cast<int>(distinct_tables.size());
            distinct_tables.push_back(std::move(table));
        }
    };

    auto exportGroupStateRow = [&](const Row& key, GroupState& state) {
        Row row = key;
        row.reserve(key.size() + non_distinct_state_indices.size());
        for (const int index : non_distinct_state_indices) {
            const size_t idx = static_cast<size_t>(index);
            const auto& agg = aggregates_[idx];
            requireSpillCapability(agg);
            if (!state.agg_states[idx])
                throw QueryException(QueryErrorKind::ExecutionFailed,
                                     "SpillIoError: missing aggregate state while spilling group");
            row.push_back(agg.func_def->agg_export_state(*state.agg_states[idx]));
        }
        return row;
    };

    auto spillAllGroups = [&]() -> folly::coro::Task<void> {
        if (groups.empty())
            co_return;
        co_await prepareGroupStateStore();
        size_t groups_since_yield = 0;
        for (auto& [key, state] : groups) {
            Row row = exportGroupStateRow(key, state);
            co_await group_state_store->appendRow(groupPartitionFor(key, 0), std::move(row));
            if (resumeStackYieldDue(groups_since_yield))
                co_await folly::coro::co_reschedule_on_current_executor;
        }
        GroupMap().swap(groups);
        decltype(group_order)().swap(group_order);
        decltype(group_states)().swap(group_states);
        resetGroupMemory();
    };

    auto convertGroupDistinct = [&](const Row& group_key, GroupState& state) -> folly::coro::Task<void> {
        const size_t partition = groupPartitionFor(group_key, 0);
        size_t rows_since_yield = 0;
        for (auto& table : distinct_tables) {
            const size_t agg_index = static_cast<size_t>(table.aggregate_index);
            if (table.arg_count == 0) {
                auto keys = state.distinct_sets[agg_index].takeKeys(1);
                if (!keys.empty()) {
                    Row entry = group_key;
                    co_await table.store->appendRow(partition, std::move(entry));
                }
                state.distinct_sets[agg_index].clear();
            } else if (table.arg_count == 1) {
                while (true) {
                    auto keys = state.distinct_sets[agg_index].takeKeys(256);
                    if (keys.empty())
                        break;
                    for (auto& key : keys) {
                        Row entry = group_key;
                        entry.push_back(std::move(key));
                        co_await table.store->appendRow(partition, std::move(entry));
                        if (resumeStackYieldDue(rows_since_yield))
                            co_await folly::coro::co_reschedule_on_current_executor;
                    }
                }
                state.distinct_sets[agg_index].clear();
            } else {
                auto& extra = state.distinct_extra_args[agg_index];
                if (!extra)
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "SpillIoError: missing distinct argument state while spilling");
                while (!extra->empty()) {
                    std::vector<std::pair<Value, Row>> batch;
                    batch.reserve(256);
                    auto it = extra->begin();
                    while (it != extra->end() && batch.size() < 256) {
                        batch.emplace_back(std::move(it->first), std::move(it->second));
                        it = extra->erase(it);
                    }
                    for (auto& [key, args] : batch) {
                        Row entry = group_key;
                        entry.push_back(std::move(key));
                        for (auto& value : args)
                            entry.push_back(std::move(value));
                        co_await table.store->appendRow(partition, std::move(entry));
                        if (resumeStackYieldDue(rows_since_yield))
                            co_await folly::coro::co_reschedule_on_current_executor;
                    }
                }
                state.distinct_sets[agg_index].clear();
                state.distinct_extra_args[agg_index].reset();
                if (agg_index < state.distinct_extra_args_bytes.size())
                    state.distinct_extra_args_bytes[agg_index] = 0;
            }
            state.agg_states[agg_index].reset();
        }
    };

    auto convertToSpillMode = [&]() -> folly::coro::Task<void> {
        if (converted)
            co_return;
        if (!spill || !spill_state) {
            throw QueryException(QueryErrorKind::ExecutionFailed,
                                 "MemoryLimitExceeded: Aggregate spill requested without a spill context");
        }
        if (has_variable_distinct_percentile) {
            throw QueryException(
                QueryErrorKind::ExecutionFailed,
                "MemoryLimitExceeded: Aggregate cannot spill a DISTINCT percentile with a non-constant "
                "percentile argument");
        }
        co_await prepareDistinctTables();
        if (group_keys_.empty()) {
            if (has_single_group) {
                co_await convertGroupDistinct(Row{}, single_group);
                spill_requested = false;
                refresh_group_memory(single_group);
                if (spill_requested) {
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: Aggregate global state exceeds memory budget and cannot "
                                         "be partitioned");
                }
            }
            converted = true;
            co_return;
        }

        size_t groups_since_yield = 0;
        for (auto& [key, state] : groups) {
            co_await convertGroupDistinct(key, state);
            if (resumeStackYieldDue(groups_since_yield))
                co_await folly::coro::co_reschedule_on_current_executor;
        }
        co_await spillAllGroups();
        spill_requested = false;
        converted = true;
    };

    auto appendDistinctEntriesForRow = [&](const Row& group_key, size_t row) -> folly::coro::Task<void> {
        for (auto& table : distinct_tables) {
            const size_t agg_index = static_cast<size_t>(table.aggregate_index);
            if (table.arg_count > 0 && evaluated[agg_index].args[0].isNull(row))
                continue;
            Row entry = group_key;
            entry.reserve(group_key.size() + table.arg_count);
            for (size_t j = 0; j < table.arg_count; ++j)
                entry.push_back(evaluated[agg_index].args[j].getValue(row));
            co_await table.store->appendRow(groupPartitionFor(group_key, 0), std::move(entry));
        }
    };

    auto update_row_non_distinct = [&](GroupState& state, size_t row, bool skip_applied_batch) {
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            if (!agg.func_def || agg.distinct || !agg.func_def->agg_update || !state.agg_states[i])
                continue;
            if (skip_applied_batch && batch_update[i])
                continue;

            const auto& plan = evaluated[i];
            if (!literal_null_first_arg[i] && !plan.args.empty() && plan.args[0].isNull(row) &&
                !(agg.keeps_nulls && !agg.distinct))
                continue;

            function::AggregateInput input{std::span<const Column* const>(plan.arg_views.data(), plan.arg_views.size()),
                                           row};
            agg.func_def->agg_update(*state.agg_states[i], input);
        }
        refresh_group_memory(state);
    };

    auto processGroupedSpillRow = [&](const Row& key, size_t row) -> folly::coro::Task<void> {
        while (true) {
            auto it = groups.find(key);
            if (it != groups.end()) {
                update_row_non_distinct(it->second, row, false);
                co_await appendDistinctEntriesForRow(key, row);
                if (spill_requested) {
                    co_await spillAllGroups();
                    spill_requested = false;
                }
                co_return;
            }

            const uint64_t base = estimateRowBytes(key) * 2 + group_fixed_bytes;
            if (!tryReserveGroupMemory(base)) {
                if (groups.empty()) {
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: Aggregate group state cannot fit under the memory "
                                         "budget");
                }
                co_await spillAllGroups();
                spill_requested = false;
                continue;
            }

            GroupState state;
            initSpillGroupStates(state);
            state.base_bytes = base;
            auto inserted = groups.emplace(key, std::move(state));
            update_row_non_distinct(inserted.first->second, row, false);
            co_await appendDistinctEntriesForRow(key, row);
            if (spill_requested) {
                co_await spillAllGroups();
                spill_requested = false;
            }
            co_return;
        }
    };

    auto refreshGroupMemoryForFinalize = [&](GroupState& state) -> bool {
        if (!has_dynamic_memory && !has_distinct_sets)
            return true;
        const uint64_t current = computeGroupDynamic(state);
        if (current > state.dynamic_bytes) {
            if (!tryReserveGroupMemory(current - state.dynamic_bytes))
                return false;
        } else if (current < state.dynamic_bytes) {
            memory.shrink(state.dynamic_bytes - current);
            syncSpillMemory();
        }
        state.dynamic_bytes = current;
        return true;
    };

    auto completeGroupStates = [&](GroupState& state) -> bool {
        state.agg_states.resize(aggregates_.size());
        for (size_t i = 0; i < aggregates_.size(); ++i) {
            const auto& agg = aggregates_[i];
            if (!agg.func_def || !agg.func_def->agg_init || state.agg_states[i])
                continue;
            state.agg_states[i] = agg.func_def->agg_init();
        }
        return refreshGroupMemoryForFinalize(state);
    };

    auto processDistinctEntries = [&](const DistinctTable& table, std::shared_ptr<SpillableRowStore> store,
                                      size_t group_partition, GroupMap& group_map,
                                      bool preserve_store_for_group_split) -> folly::coro::Task<bool> {
        struct Job {
            std::shared_ptr<SpillableRowStore> store;
            size_t partition = 0;
            int level = 0;
        };
        std::vector<Job> jobs;
        jobs.push_back(Job{std::move(store), group_partition, 0});

        const size_t agg_index = static_cast<size_t>(table.aggregate_index);
        const size_t arg_count = table.arg_count;
        const auto& agg = aggregates_[agg_index];
        if (!agg.func_def || !agg.func_def->agg_update)
            throw QueryException(QueryErrorKind::ExecutionFailed,
                                 "MemoryLimitExceeded: Aggregate cannot rebuild spilled distinct state");

        std::vector<Column> arg_cols;
        std::vector<const Column*> arg_views;
        arg_cols.reserve(arg_count);
        arg_views.reserve(arg_count);
        for (size_t j = 0; j < arg_count; ++j) {
            arg_cols.push_back(Column::flat(arg_storage[agg_index][j], 1));
            arg_views.push_back(&arg_cols.back());
        }

        size_t rows_since_yield = 0;
        while (!jobs.empty()) {
            Job job = std::move(jobs.back());
            jobs.pop_back();

            const uint64_t group_memory = memory.bytes();
            bool fits = true;
            {
                struct EntryValue {
                    Row args;
                    uint64_t bytes = 0;
                };
                std::unordered_map<DistinctEntryKey, EntryValue, DistinctEntryKeyHash, DistinctEntryKeyEqual> entries;
                {
                    auto rows = job.store->scan(job.partition);
                    while (auto row = co_await rows.next()) {
                        if (resumeStackYieldDue(rows_since_yield))
                            co_await folly::coro::co_reschedule_on_current_executor;
                        if (!row)
                            continue;
                        if (row->size() < group_keys_.size() + arg_count) {
                            fits = false;
                            break;
                        }
                        DistinctEntryKey key;
                        key.group_key.assign(row->begin(),
                                             row->begin() + static_cast<std::ptrdiff_t>(group_keys_.size()));
                        if (arg_count > 0) {
                            key.has_distinct_key = true;
                            key.distinct_key = (*row)[group_keys_.size()];
                        }
                        Row args;
                        if (arg_count > 0) {
                            args.assign(row->begin() + static_cast<std::ptrdiff_t>(group_keys_.size()),
                                        row->begin() + static_cast<std::ptrdiff_t>(group_keys_.size() + arg_count));
                        }
                        if (entries.find(key) != entries.end())
                            continue;
                        uint64_t needed =
                            estimateRowBytes(key.group_key) + estimateRowBytes(args) + sizeof(DistinctEntryKey) + 64;
                        if (key.has_distinct_key)
                            needed += estimateValuePayloadBytes(key.distinct_key, 4);
                        if (!tryReserveGroupMemory(needed)) {
                            fits = false;
                            break;
                        }
                        entries.emplace(std::move(key), EntryValue{std::move(args), needed});
                    }
                }

                uint64_t remaining_entry_bytes = fits ? memory.bytes() - group_memory : 0;
                if (fits) {
                    for (auto it = entries.begin(); it != entries.end();) {
                        DistinctEntryKey key = std::move(it->first);
                        Row args = std::move(it->second.args);
                        const uint64_t entry_bytes = it->second.bytes;
                        it = entries.erase(it);
                        remaining_entry_bytes =
                            entry_bytes >= remaining_entry_bytes ? 0 : remaining_entry_bytes - entry_bytes;
                        if (entry_bytes > 0) {
                            memory.shrink(entry_bytes);
                            syncSpillMemory();
                        }
                        auto group = group_map.find(key.group_key);
                        if (group == group_map.end())
                            throw QueryException(QueryErrorKind::ExecutionFailed,
                                                 "SpillIoError: distinct aggregate entry has no group state");
                        auto& state = group->second;
                        if (agg_index >= state.agg_states.size() || !state.agg_states[agg_index])
                            throw QueryException(QueryErrorKind::ExecutionFailed,
                                                 "SpillIoError: distinct aggregate state was not initialized");
                        for (size_t j = 0; j < arg_count; ++j)
                            arg_cols[j].setValue(0, args[j]);
                        function::AggregateInput input{
                            std::span<const Column* const>(arg_views.data(), arg_views.size()), 0};
                        agg.func_def->agg_update(*state.agg_states[agg_index], input);
                        if (!refreshGroupMemoryForFinalize(state)) {
                            if (preserve_store_for_group_split) {
                                if (remaining_entry_bytes > 0) {
                                    memory.shrink(remaining_entry_bytes);
                                    syncSpillMemory();
                                }
                                fits = false;
                                break;
                            }
                            throw QueryException(
                                QueryErrorKind::ExecutionFailed,
                                "MemoryLimitExceeded: Aggregate group state exceeds memory budget while rebuilding "
                                "DISTINCT state");
                        }
                    }
                } else {
                    const uint64_t reserved = memory.bytes() - group_memory;
                    if (reserved > 0) {
                        memory.shrink(reserved);
                        syncSpillMemory();
                    }
                }
            }

            if (!fits) {
                if (preserve_store_for_group_split)
                    co_return false;
                if (arg_count == 0 || job.level >= kSpillMaxDepth) {
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: Aggregate DISTINCT partition still exceeds memory "
                                         "budget (skewed key or tiny budget)");
                }
                auto child = std::make_shared<SpillableRowStore>(spill);
                spill_stores.push_back(child);
                for (size_t p = 0; p < kSpillPartitions; ++p)
                    co_await child->spill(p);
                {
                    auto rows = job.store->scan(job.partition);
                    while (auto row = co_await rows.next()) {
                        if (resumeStackYieldDue(rows_since_yield))
                            co_await folly::coro::co_reschedule_on_current_executor;
                        if (!row)
                            continue;
                        const Value& distinct_value = (*row)[group_keys_.size()];
                        co_await child->appendRow(distinctPartitionFor(distinct_value, job.level + 1), std::move(*row));
                    }
                }
                co_await child->finalizeAsync();
                job.store->release(job.partition);
                for (size_t p = 0; p < kSpillPartitions; ++p)
                    jobs.push_back(Job{child, p, job.level + 1});
                continue;
            }

            if (!preserve_store_for_group_split)
                job.store->release(job.partition);
        }
        co_return true;
    };

    // Publish the minimum global group-state reservation before consuming child
    // chunks so sibling spillable operators sharing the query budget cannot hold
    // memory that Aggregate needs for its single group. Only global aggregation
    // (group_keys_.empty()) needs this: its single non-DISTINCT group cannot be
    // partitioned when tryReserveGroupMemory() fails, whereas grouped aggregate
    // can spill groups to partitioned stores (processGroupedSpillRow /
    // convertToSpillMode) and retry even with almost no resident budget.
    if (spill_state && group_keys_.empty())
        spill_state->setRequested(group_fixed_bytes);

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

        bool batch_applied_this_chunk = false;
        if (group_keys_.empty()) {
            if (!has_single_group) {
                const uint64_t base = group_fixed_bytes;
                if (!tryReserveGroupMemory(base)) {
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: Aggregate global state cannot fit under the memory "
                                         "budget");
                }
                init_group(single_group);
                single_group.base_bytes = base;
                has_single_group = true;
            }
            if (!converted) {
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
                batch_applied_this_chunk = true;
                refresh_group_memory(single_group);
                if (spill_requested) {
                    if (!distinct_aggregate_indices.empty() && spill_state) {
                        co_await convertToSpillMode();
                        spill_requested = false;
                    } else {
                        throw QueryException(QueryErrorKind::ExecutionFailed,
                                             "MemoryLimitExceeded: Aggregate global state exceeds memory budget and "
                                             "cannot be partitioned");
                    }
                }
            }
        }

        if (group_keys_.empty()) {
            if (!needs_row_updates && !converted)
                continue;
            size_t rows_since_yield = 0;
            for (size_t r = 0; r < n; ++r) {
                if (converted) {
                    update_row_non_distinct(single_group, r, batch_applied_this_chunk);
                    co_await appendDistinctEntriesForRow(Row{}, r);
                    if (spill_requested) {
                        throw QueryException(QueryErrorKind::ExecutionFailed,
                                             "MemoryLimitExceeded: Aggregate global state exceeds memory budget and "
                                             "cannot be partitioned");
                    }
                    if (resumeStackYieldDue(rows_since_yield))
                        co_await folly::coro::co_reschedule_on_current_executor;
                    continue;
                }
                update_row(single_group, r);
                if (spill_requested) {
                    if (!distinct_aggregate_indices.empty() && spill_state) {
                        co_await convertToSpillMode();
                        spill_requested = false;
                    } else {
                        throw QueryException(QueryErrorKind::ExecutionFailed,
                                             "MemoryLimitExceeded: Aggregate global state exceeds memory budget and "
                                             "cannot be partitioned");
                    }
                }
            }
            continue;
        }

        size_t rows_since_yield = 0;
        for (size_t r = 0; r < n; ++r) {
            Row key;
            key.reserve(group_keys_.size());
            for (const auto& col : key_columns)
                key.push_back(col.getValue(r));

            if (converted) {
                co_await processGroupedSpillRow(key, r);
                if (resumeStackYieldDue(rows_since_yield))
                    co_await folly::coro::co_reschedule_on_current_executor;
                continue;
            }

            auto it = groups.find(key);
            if (it == groups.end()) {
                const uint64_t base = estimateRowBytes(key) * 2 + group_fixed_bytes;
                if (!tryReserveGroupMemory(base)) {
                    co_await convertToSpillMode();
                    spill_requested = false;
                    co_await processGroupedSpillRow(key, r);
                    if (resumeStackYieldDue(rows_since_yield))
                        co_await folly::coro::co_reschedule_on_current_executor;
                    continue;
                }
                GroupState gs;
                init_group(gs);
                gs.base_bytes = base;
                it = groups.emplace(std::move(key), std::move(gs)).first;
                group_order.push_back(it->first);
                group_states.push_back(&it->second);
            }
            update_row(it->second, r);
            if (spill_requested) {
                co_await convertToSpillMode();
                spill_requested = false;
            }
        }
    }

    if (converted) {
        size_t visible_aggs = 0;
        for (const auto& a : aggregates_)
            if (!a.is_internal)
                ++visible_aggs;
        const size_t out_cols = group_keys_.size() + visible_aggs;

        auto buildSpillOutput = [&]() -> DataChunk {
            DataChunk dc;
            for (size_t c = 0; c < out_cols; ++c) {
                auto kind = (c < output_type_kinds_.size()) ? output_type_kinds_[c] : binder::BoundTypeKind::ANY;
                dc.columns.push_back(Column::flat(kind, DataChunk::DEFAULT_CAPACITY));
            }
            return dc;
        };

        auto writeSpillGroupRow = [&](DataChunk& dc, size_t row_idx, const Row* key, GroupState& state) {
            if (key != nullptr) {
                for (size_t c = 0; c < key->size(); ++c)
                    dc.columns[c].setValue(row_idx, (*key)[c]);
            }
            size_t visible_col = group_keys_.size();
            for (size_t i = 0; i < aggregates_.size(); ++i) {
                const auto& agg = aggregates_[i];
                if (agg.is_internal)
                    continue;
                const size_t col_idx = visible_col++;
                if (agg.func_def && agg.func_def->agg_finalize && state.agg_states[i]) {
                    dc.columns[col_idx].setValue(row_idx, agg.func_def->agg_finalize(*state.agg_states[i]));
                } else if (!agg.func_def) {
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
                    dc.columns[col_idx].setValue(row_idx, result_col.getValue(0));
                } else {
                    dc.columns[col_idx].setNull(row_idx);
                }
            }
        };

        DataChunk output = buildSpillOutput();
        size_t row_idx = 0;

        if (group_keys_.empty()) {
            for (auto& table : distinct_tables)
                co_await table.store->finalizeAsync();
            if (has_single_group) {
                if (!completeGroupStates(single_group)) {
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: Aggregate global state exceeds memory budget");
                }
                GroupMap global_map;
                global_map.emplace(Row{}, std::move(single_group));
                has_single_group = false;
                for (auto& table : distinct_tables) {
                    if (!co_await processDistinctEntries(table, table.store, groupPartitionFor(Row{}, 0), global_map,
                                                         false)) {
                        throw QueryException(QueryErrorKind::ExecutionFailed,
                                             "SpillIoError: global distinct state could not be rebuilt");
                    }
                }
                auto group = global_map.begin();
                if (group == global_map.end())
                    throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: global group state was lost");
                writeSpillGroupRow(output, 0, nullptr, group->second);
                output.count = 1;
                output.sel = SelectionVector::identity(output.count);
                co_yield std::move(output);
                GroupMap().swap(global_map);
                resetGroupMemory();
            }
        } else {
            co_await spillAllGroups();
            if (group_state_store)
                co_await group_state_store->finalizeAsync();
            for (auto& table : distinct_tables)
                co_await table.store->finalizeAsync();
            resetGroupMemory();

            if (group_state_store) {
                struct GroupJob {
                    std::shared_ptr<SpillableRowStore> states;
                    std::vector<std::shared_ptr<SpillableRowStore>> distinct_stores;
                    size_t partition = 0;
                    int level = 0;
                };
                std::vector<std::shared_ptr<SpillableRowStore>> initial_distinct;
                initial_distinct.reserve(distinct_tables.size());
                for (const auto& table : distinct_tables)
                    initial_distinct.push_back(table.store);

                std::vector<GroupJob> jobs;
                jobs.reserve(kSpillPartitions);
                for (size_t p = 0; p < kSpillPartitions; ++p)
                    jobs.push_back(GroupJob{group_state_store, initial_distinct, p, 0});

                const size_t group_key_columns = group_keys_.size();
                const size_t state_cells = non_distinct_state_indices.size();

                while (!jobs.empty()) {
                    GroupJob job = std::move(jobs.back());
                    jobs.pop_back();

                    GroupMap group_map;
                    bool fits = true;
                    {
                        auto state_rows = job.states->scan(job.partition);
                        size_t state_rows_since_yield = 0;
                        while (auto state_row = co_await state_rows.next()) {
                            if (resumeStackYieldDue(state_rows_since_yield))
                                co_await folly::coro::co_reschedule_on_current_executor;
                            if (!state_row)
                                continue;
                            if (state_row->size() != group_key_columns + state_cells) {
                                fits = false;
                                break;
                            }
                            Row key(state_row->begin(),
                                    state_row->begin() + static_cast<std::ptrdiff_t>(group_key_columns));
                            auto group = group_map.find(key);
                            if (group == group_map.end()) {
                                const uint64_t base = estimateRowBytes(key) * 2 + group_fixed_bytes;
                                if (!tryReserveGroupMemory(base)) {
                                    fits = false;
                                    break;
                                }
                                GroupState state;
                                state.agg_states.resize(aggregates_.size());
                                state.base_bytes = base;
                                group = group_map.emplace(std::move(key), std::move(state)).first;
                            }
                            GroupState& state = group->second;
                            for (size_t j = 0; j < state_cells; ++j) {
                                const size_t agg_index = static_cast<size_t>(non_distinct_state_indices[j]);
                                const auto& agg = aggregates_[agg_index];
                                requireSpillCapability(agg);
                                auto imported =
                                    agg.func_def->agg_import_state(std::move((*state_row)[group_key_columns + j]));
                                if (!imported)
                                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                                         "SpillIoError: unable to import aggregate state");
                                if (state.agg_states[agg_index]) {
                                    agg.func_def->agg_combine_state(*state.agg_states[agg_index], *imported);
                                } else {
                                    state.agg_states[agg_index] = std::move(imported);
                                }
                            }
                            if (!refreshGroupMemoryForFinalize(state)) {
                                fits = false;
                                break;
                            }
                        }
                    }
                    if (fits) {
                        for (auto& [key, state] : group_map) {
                            (void)key;
                            if (!completeGroupStates(state)) {
                                fits = false;
                                break;
                            }
                        }
                    }

                    bool need_group_split = !fits;
                    if (!need_group_split && !group_map.empty()) {
                        const bool multi_group = group_map.size() > 1;
                        for (size_t t = 0; t < distinct_tables.size(); ++t) {
                            if (!co_await processDistinctEntries(distinct_tables[t], job.distinct_stores[t],
                                                                 job.partition, group_map, multi_group)) {
                                need_group_split = true;
                                break;
                            }
                        }
                        if (!need_group_split && multi_group) {
                            for (auto& store : job.distinct_stores)
                                store->release(job.partition);
                        }
                    } else if (!need_group_split) {
                        for (auto& store : job.distinct_stores)
                            store->release(job.partition);
                    }

                    if (need_group_split) {
                        GroupMap().swap(group_map);
                        resetGroupMemory();
                        if (job.level >= kSpillMaxDepth) {
                            throw QueryException(QueryErrorKind::ExecutionFailed,
                                                 "MemoryLimitExceeded: Aggregate group partition still exceeds memory "
                                                 "budget");
                        }

                        auto child_states = std::make_shared<SpillableRowStore>(spill);
                        spill_stores.push_back(child_states);
                        for (size_t p = 0; p < kSpillPartitions; ++p)
                            co_await child_states->spill(p);
                        std::vector<std::shared_ptr<SpillableRowStore>> child_distinct;
                        child_distinct.reserve(job.distinct_stores.size());
                        for (auto& store : job.distinct_stores) {
                            (void)store;
                            auto child = std::make_shared<SpillableRowStore>(spill);
                            spill_stores.push_back(child);
                            for (size_t p = 0; p < kSpillPartitions; ++p)
                                co_await child->spill(p);
                            child_distinct.push_back(std::move(child));
                        }
                        {
                            auto state_rows = job.states->scan(job.partition);
                            size_t state_rows_since_yield = 0;
                            while (auto state_row = co_await state_rows.next()) {
                                if (resumeStackYieldDue(state_rows_since_yield))
                                    co_await folly::coro::co_reschedule_on_current_executor;
                                if (!state_row)
                                    continue;
                                Row key(state_row->begin(),
                                        state_row->begin() + static_cast<std::ptrdiff_t>(group_key_columns));
                                co_await child_states->appendRow(groupPartitionFor(key, job.level + 1),
                                                                 std::move(*state_row));
                            }
                        }
                        for (size_t t = 0; t < job.distinct_stores.size(); ++t) {
                            auto rows = job.distinct_stores[t]->scan(job.partition);
                            size_t rows_since_yield = 0;
                            while (auto row = co_await rows.next()) {
                                if (resumeStackYieldDue(rows_since_yield))
                                    co_await folly::coro::co_reschedule_on_current_executor;
                                if (!row)
                                    continue;
                                Row key(row->begin(), row->begin() + static_cast<std::ptrdiff_t>(group_key_columns));
                                co_await child_distinct[t]->appendRow(groupPartitionFor(key, job.level + 1),
                                                                      std::move(*row));
                            }
                        }
                        co_await child_states->finalizeAsync();
                        for (auto& child : child_distinct)
                            co_await child->finalizeAsync();
                        job.states->release(job.partition);
                        for (auto& store : job.distinct_stores)
                            store->release(job.partition);
                        for (size_t p = 0; p < kSpillPartitions; ++p)
                            jobs.push_back(GroupJob{child_states, child_distinct, p, job.level + 1});
                        continue;
                    }

                    for (auto& [key, state] : group_map) {
                        const Row* key_ptr = group_keys_.empty() ? nullptr : &key;
                        writeSpillGroupRow(output, row_idx, key_ptr, state);
                        ++row_idx;
                        ++output.count;
                        if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
                            output.sel = SelectionVector::identity(output.count);
                            co_yield std::move(output);
                            output = buildSpillOutput();
                            row_idx = 0;
                        }
                    }
                    if (row_idx > 0) {
                        output.sel = SelectionVector::identity(output.count);
                        co_yield std::move(output);
                        output = buildSpillOutput();
                        row_idx = 0;
                    }

                    job.states->release(job.partition);
                    GroupMap().swap(group_map);
                    resetGroupMemory();
                }
            }

            if (output.count > 0) {
                output.sel = SelectionVector::identity(output.count);
                co_yield std::move(output);
            }
        }

        uint64_t spill_files = 0;
        uint64_t spill_write_bytes = 0;
        uint64_t spill_read_bytes = 0;
        for (const auto& store : spill_stores) {
            spill_files += store->filesCreated();
            spill_write_bytes += store->writeBytes();
            spill_read_bytes += store->readBytes();
        }
        recordSpillStats(spill_files, spill_write_bytes, spill_read_bytes);
        co_return;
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

std::string AggregatePhysicalOp::profileDetails() const {
    std::string details = toString();
    bool any = false;
    for (size_t i = 0; i < aggregates_.size() && i < distinct_kinds_.size(); ++i) {
        if (!aggregates_[i].distinct)
            continue;
        if (!any) {
            details += ", distinctKinds=[";
            any = true;
        } else {
            details += ",";
        }
        details += AggregateDistinctSet::kindName(distinct_kinds_[i]);
    }
    if (any)
        details += "]";
    return details;
}

} // namespace compute
} // namespace eugraph
