#pragma once

#include "common/types/graph_types.hpp"
#include "query/dataset/row.hpp"
#include "query/planner/bound_type.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {

// Forward declarations for evaluator store access (lazy property loading).
class IAsyncGraphDataStore;
class IAsyncGraphMetaStore;

namespace catalog {
class Catalog;
}
struct Column;
namespace function {

/// Base class for aggregate function state (e.g. CountState, SumState, etc.).
struct AggStateBase {
    virtual ~AggStateBase() = default;
};

/// Execution context passed to function callbacks at evaluation time.
/// Provides access to catalog metadata (e.g. for type() to resolve edge label names).
/// Extend with additional fields as needed by future functions.
struct EvalContext {
    const catalog::Catalog* catalog = nullptr;
    /// Live label definitions, updated by DDL operators mid-query.
    const std::unordered_map<LabelId, LabelDef>* label_defs = nullptr;
    /// Live edge label definitions, updated by DDL operators mid-query.
    const std::unordered_map<EdgeLabelId, EdgeLabelDef>* edge_label_defs = nullptr;
    /// Data store for lazy property loading (e.g. startNode result vertices).
    class IAsyncGraphDataStore* store = nullptr;
    /// Meta store for label lookups during lazy loading.
    class IAsyncGraphMetaStore* meta = nullptr;
    /// True for read-only statements: a property reference that binds to no
    /// label/edge-label can be treated as statically NULL by filters.
    bool allow_static_schema_pruning = false;
};

/// Scalar function execution callback (kept only as an adapter source for
/// functions that have not been migrated to a native columnar fn yet).
using ScalarFn = std::function<Value(const std::vector<Value>&, const EvalContext&)>;

/// Columnar function entry point: the only execution callback registered on
/// a FunctionDef.
using FunctionFn =
    std::function<void(const std::vector<const Column*>& args, Column& result, size_t count, const EvalContext&)>;

/// One row's aggregate arguments, already evaluated into typed columns.
///
/// This is a call-scoped, non-owning view: `args` and the pointed-to Columns
/// are owned by AggregatePhysicalOp for the duration of the update call. An
/// aggregate state must never retain the span or the pointers.
struct AggregateInput {
    std::span<const Column* const> args;
    size_t row = 0;
};

/// Aggregate state factory. Captureless function pointer, like DuckDB's
/// aggregate callbacks; no std::function allocation per group.
using AggInitFn = std::unique_ptr<AggStateBase> (*)();

/// Accumulate one row's arguments into aggregate state. Multi-arg aggregates
/// (e.g. percentileDisc(value, p)) read args[1]; count(*) receives one
/// literal-NULL argument column and ignores it.
/// Null / count(*) / DISTINCT filtering is centralized in AggregatePhysicalOp.
using AggUpdateFn = void (*)(AggStateBase&, const AggregateInput&);

/// Logical rows handed to an AggUpdateBatchFn. `indices == nullptr` is the
/// identity selection 0..count-1.
///
/// The operator has already applied its null policy, so a batch hook must not
/// filter rows again. Grouping and DISTINCT dedup never use the batch path.
struct AggregateBatchRows {
    const uint32_t* indices = nullptr;
    size_t count = 0;
};

/// Optional whole-chunk update. Aggregates that can consume a full evaluated
/// batch without per-row dispatch (currently collect) provide this; the
/// operator uses it only for global, non-DISTINCT aggregation. A hook must not
/// retain the span, the columns or the row indices.
using AggUpdateBatchFn = void (*)(AggStateBase&, std::span<const Column* const>, const AggregateBatchRows&);

/// Produce final aggregate result from state.
using AggFinalizeFn = Value (*)(const AggStateBase&);

/// Optional dynamic heap bytes owned by an aggregate state, excluding the fixed
/// state object itself. Used by the physical operator for memory accounting;
/// states that do not grow dynamically may leave this callback null.
using AggStateMemoryFn = uint64_t (*)(const AggStateBase&);

/// Optional spill support for aggregate states.
///
/// Export converts a state into a Value that the spill layer encodes with
/// RuntimeValueCodec. Import rebuilds a state and may take ownership of the
/// Value's heavy payloads. Combine merges `src` into `dst`; the caller may
/// discard `src` afterwards, so the callback is allowed to move payloads out
/// of it. Aggregates without these callbacks cannot have their state spilled.
using AggExportStateFn = Value (*)(const AggStateBase&);
using AggImportStateFn = std::unique_ptr<AggStateBase> (*)(Value&&);
using AggCombineStateFn = void (*)(AggStateBase&, AggStateBase&);

/// Describes a registered function (scalar or aggregate).
struct FunctionDef {
    std::string name;
    std::vector<binder::BoundType> arg_types; // empty = variadic / any-type args
    binder::BoundType return_type;
    bool is_aggregate = false;
    bool has_variadic_args = false; // e.g. coalesce(...)

    // The single function entry point. Always non-null for registered
    // scalar functions.
    FunctionFn fn;

    // Aggregate callbacks (non-null for aggregate functions).
    AggInitFn agg_init;
    AggUpdateFn agg_update;
    AggFinalizeFn agg_finalize;

    /// True if this aggregate should receive null values instead of having
    /// them filtered out by the physical operator before agg_update is called.
    /// Normal collect(x) filters nulls (openCypher TCK Aggregation5); the
    /// internal collect used by pattern/list comprehension sets the binder
    /// flag to keep a null projection (Pattern2 [4]). DISTINCT always filters
    /// nulls regardless of this flag (Aggregation8 [3][4]).
    bool keeps_nulls = false;

    /// True when evaluation depends on process state (e.g. rand()) and must not
    /// be folded even if all argument columns are constant.
    bool is_volatile = false;

    /// Optional whole-chunk aggregate update (see AggUpdateBatchFn).
    AggUpdateBatchFn agg_update_batch = nullptr;

    /// Optional dynamic aggregate-state memory callback (see AggStateMemoryFn).
    AggStateMemoryFn agg_state_memory = nullptr;

    /// Optional aggregate-state spill callbacks (see AggExportStateFn).
    AggExportStateFn agg_export_state = nullptr;
    AggImportStateFn agg_import_state = nullptr;
    AggCombineStateFn agg_combine_state = nullptr;

    /// Unique key for overload resolution: name + arg_types
    std::string signatureKey() const {
        std::string key = name + "(";
        for (size_t i = 0; i < arg_types.size(); ++i) {
            if (i > 0)
                key += ", ";
            key += arg_types[i].toString();
        }
        key += ")";
        return key;
    }

    /// Check if this overload matches the given argument types.
    bool matches(const std::vector<binder::BoundType>& call_arg_types) const {
        return matchCost(call_arg_types) >= 0;
    }

    /// Compute the total implicit cast cost for matching this overload.
    /// Returns -1 if not matched, 0 for exact match, higher values for worse matches.
    /// Used by FunctionRegistry to select the best overload.
    int matchCost(const std::vector<binder::BoundType>& call_arg_types) const {
        if (has_variadic_args)
            return 0; // variadic matches everything at zero cost
        if (arg_types.empty())
            return 0; // untyped overload accepts anything
        if (arg_types.size() != call_arg_types.size())
            return -1;
        int total_cost = 0;
        for (size_t i = 0; i < arg_types.size(); ++i) {
            int cost = call_arg_types[i].implicitCastCost(arg_types[i]);
            if (cost < 0)
                return -1;
            total_cost += cost;
        }
        return total_cost;
    }
};

} // namespace function
} // namespace eugraph
