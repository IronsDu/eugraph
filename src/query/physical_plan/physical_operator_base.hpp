#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/dataset/row.hpp"
#include "query/function/function_def.hpp"
#include "query/physical_plan/explain/explain.hpp"
#include "query/physical_plan/query_context.hpp"
#include "query/physical_plan/slot_layout.hpp"
#include "query/planner/bound_type.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <memory>
#include <string>
#include <vector>

namespace eugraph {
namespace compute {

// ==================== Physical Operator Base ====================

class PhysicalOperator {
public:
    virtual ~PhysicalOperator() = default;

    /// Produce columnar batches. This is the only execution interface: the row-based
    /// `execute()`/`RowBatch` path was removed once every operator produced chunks
    /// natively -- keeping it cost each operator a no-op override and left a
    /// row<->chunk bridge alive that nothing called.
    virtual folly::coro::AsyncGenerator<DataChunk> executeChunk() = 0;

    /// Execute through the optional operator-level trace. With EUGRAPH_OP_TRACE
    /// unset this returns executeChunk() directly (no extra coroutine); when
    /// enabled it records rows/chunks/inclusive wall for this operator.
    folly::coro::AsyncGenerator<DataChunk> executeChunkTraced();

    virtual std::string toString() const = 0;
    /// Details shown in PROFILE after execution. The default is the trace/debug
    /// name; operators with runtime counters override it.
    virtual std::string profileDetails() const {
        return toString();
    }
    /// User-facing EXPLAIN details. The default is the short trace/debug name;
    /// operators with semantic details (predicate/labels/index/keys) override
    /// this without changing toString() used by tracing/logging.
    virtual void explain(ExplainNode& node, const ExplainContext& /*ctx*/) const {
        node.operator_name = toString();
    }
    virtual std::vector<const PhysicalOperator*> children() const {
        return {};
    }

    /// Whether this subtree can perform writes/DDL. LIMIT drains its child
    /// only when this returns true; pure reads can stop early.
    virtual bool mayHaveSideEffects() const {
        for (const auto* child : children()) {
            if (child && child->mayHaveSideEffects())
                return true;
        }
        return false;
    }

    /// Whether this operator preserves row count exactly (no filtering or
    /// deduplication), so an ancestor LIMIT can be pushed through it.
    virtual bool supportsLimitPushdown() const {
        return false;
    }

    /// Push a row bound from an ancestor LIMIT into this pure-read subtree.
    /// Only operators that preserve row count propagate the hint.
    virtual void setLimitHint(size_t limit) {
        if (!supportsLimitPushdown())
            return;
        for (const auto* child : children()) {
            if (child)
                const_cast<PhysicalOperator*>(child)->setLimitHint(limit);
        }
    }

    void setOutputSchema(Schema schema, std::vector<binder::BoundType> types) {
        output_schema_ = std::move(schema);
        output_types_ = std::move(types);
    }

    const Schema& outputSchema() const {
        return output_schema_;
    }
    const std::vector<binder::BoundType>& outputTypes() const {
        return output_types_;
    }

    void setEvalContext(const function::EvalContext& ctx) {
        eval_ctx_ = ctx;
    }

    void setSlotLayout(TupleSlotLayout layout) {
        slot_layout_ = std::move(layout);
    }
    const TupleSlotLayout& slotLayout() const {
        return slot_layout_;
    }

    /// Attach the statement's execution context to this operator and its whole
    /// subtree. Held by shared_ptr, so an operator can never observe a destroyed
    /// context no matter which order the tree is torn down in; the planner attaches
    /// it once, on the root.
    void setQueryContext(std::shared_ptr<QueryContext> ctx) {
        attachQueryContext(std::move(ctx), nullptr);
    }
    const std::shared_ptr<QueryContext>& queryContext() const {
        return query_ctx_;
    }

    /// Compile expressions using the input layout from the child operator.
    /// Called after the physical tree is built, bottom-up (child before
    /// parent).  Each operator resolves its BoundColumnRef slot_ids to
    /// physical column_indices using the child's output layout.
    virtual void compileExpressions(const TupleSlotLayout& /*input_layout*/) {}
    /// After compilation, derive and store this operator's output layout.
    /// Default: same as input (passthrough).  Project / Aggregate override.
    virtual void deriveOutputLayout(const TupleSlotLayout& input_layout) {
        slot_layout_ = input_layout;
    }

protected:
    /// Coroutine used only when EUGRAPH_OP_TRACE is enabled.
    folly::coro::AsyncGenerator<DataChunk> executeChunkTracedImpl();

    function::EvalContext eval_ctx_;
    TupleSlotLayout slot_layout_;

    /// True when this statement has been cancelled (client gone, deadline, ...).
    /// Operators check it as they process each batch of upstream chunks and each
    /// input row of an expansion; a cancelled operator just co_returns and the
    /// pull-based tree unwinds by itself.
    bool cancelled() const {
        return query_ctx_ && query_ctx_->cancelled();
    }

    /// Wrap a store generator so it stops as soon as the statement is cancelled:
    /// the one place cancellation is observed on the storage side of an operator, so
    /// no scan loop has to remember the check.
    ///
    /// Cancellation is checked here rather than inside the store on purpose -- a
    /// store instance is shared by every query of a graph, and query state does not
    /// belong on it. The cost is at most one more batch: the chunk already in
    /// flight is produced and dropped, then the operator returns and its generator
    /// is destroyed. (Two store generators do all their work inside the first
    /// next() -- scanAllVertices and the index scans, which collect their whole
    /// match set in one dispatch -- so those can overshoot by more than a batch;
    /// with a selective index that is still small, and it is the accepted price of
    /// keeping the store query-agnostic.)
    template <typename T> folly::coro::AsyncGenerator<T> cancellable(folly::coro::AsyncGenerator<T> gen) {
        while (auto item = co_await gen.next()) {
            if (cancelled())
                co_return;
            co_yield std::move(*item);
        }
    }

    /// Per-operator memory tracker (child of the statement tracker). Null for
    /// operators built outside a statement (most focused unit tests).
    MemoryTracker* memoryTracker() const noexcept {
        return memory_tracker_.get();
    }

    /// Add this operator's spill deltas to its PROFILE record (no-op without
    /// PROFILE/op-trace, so hot loops pay one null check at report points).
    void recordSpillStats(uint64_t files, uint64_t write_bytes, uint64_t read_bytes) noexcept {
        if (!trace_record_)
            return;
        trace_record_->spill_files += files;
        trace_record_->spill_write_bytes += write_bytes;
        trace_record_->spill_read_bytes += read_bytes;
    }

private:
    void ensureMemoryTracker() {
        if (memory_tracker_ || !query_ctx_ || !query_ctx_->memory())
            return;
        memory_tracker_ = query_ctx_->createOperatorMemoryTracker(toString());
        if (trace_record_)
            trace_record_->memory_tracker = memory_tracker_;
    }

    void attachQueryContext(std::shared_ptr<QueryContext> ctx, OpTraceRecord* parent) {
        query_ctx_ = std::move(ctx);
        if (query_ctx_ && query_ctx_->opTraceEnabled() && !trace_record_) {
            std::vector<std::string> identifiers;
            identifiers.reserve(outputSchema().size());
            for (const auto& column : outputSchema())
                identifiers.push_back(column);
            trace_record_ = query_ctx_->addOpTrace(toString(), parent, std::move(identifiers));
        }
        ensureMemoryTracker();
        for (const auto* child : children()) {
            if (child)
                const_cast<PhysicalOperator*>(child)->attachQueryContext(query_ctx_, trace_record_.get());
        }
    }

    Schema output_schema_;
    std::vector<binder::BoundType> output_types_;
    /// Per-statement execution state; null for operators built outside a statement
    /// (unit tests), where cancelled() is then simply false.
    std::shared_ptr<QueryContext> query_ctx_;
    /// Lazily created on the first traced execution; shared with QueryContext so
    /// the record survives until statement teardown.
    std::shared_ptr<OpTraceRecord> trace_record_;
    std::shared_ptr<MemoryTracker> memory_tracker_;
};

// ── Conversion utilities ──

/// Wrap a hand-built row collection (index DDL, EXPLAIN, database-level DDL results)
/// as a one-batch DataChunk stream, so those paths can feed the same chunk-consuming
/// pipeline as operators without materialising a RowBatch.
///
/// Column kinds are taken from the values themselves; a column whose cells are all
/// null falls back to ANY.
folly::coro::AsyncGenerator<DataChunk> wrapRowsToChunkGenerator(std::vector<Row> rows);

} // namespace compute
} // namespace eugraph
