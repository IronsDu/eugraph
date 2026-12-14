#include "query/physical_plan/operator/sort_physical_op.hpp"
#include "common/types/query_error.hpp"
#include "common/types/temporal_value.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/evaluator/columnar_kernels.hpp"
#include "query/evaluator/expression_evaluator.hpp"
#include "query/physical_plan/spill/external_sorter.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

[[noreturn]] void throwSortReservationTooSmall(uint64_t granted, uint64_t row_bytes) {
    throw QueryException(QueryErrorKind::ExecutionFailed, "MemoryLimitExceeded: Sort spill reservation " +
                                                              std::to_string(granted) + " bytes cannot fit a row of " +
                                                              std::to_string(row_bytes) + " bytes");
}

} // namespace

folly::coro::AsyncGenerator<DataChunk> SortPhysicalOp::executeChunk() {
    const size_t n_keys = sort_items_.size();
    const std::optional<size_t> top_n =
        (limit_hint_.has_value() && *limit_hint_ > 0) ? limit_hint_ : std::optional<size_t>{};

    size_t num_cols = 0;
    auto child_gen = cancellable(child_->executeChunkTraced());
    ExpressionEvaluator evaluator(eval_ctx_);
    MemoryReservation memory(memoryTracker(), 0, MemoryClass::OperatorState);

    const auto query_ctx = queryContext();
    const std::shared_ptr<SpillContext> spill = query_ctx ? query_ctx->spillContext() : nullptr;
    const std::shared_ptr<SpillMemoryManager> spill_manager = query_ctx ? query_ctx->spillMemoryManager() : nullptr;
    std::unique_ptr<ExternalSorter> sorter;
    std::unique_ptr<SpillMemoryState> spill_state;
    uint64_t requested_bytes = 0;
    uint64_t reported_files = 0;
    uint64_t reported_write_bytes = 0;
    uint64_t reported_read_bytes = 0;

    std::vector<Row> all_rows;
    std::vector<Row> top_rows;

    auto rowLess = [&](const Row& a, const Row& b) {
        for (size_t i = 0; i < n_keys; ++i) {
            const Value& va = a[num_cols + i];
            const Value& vb = b[num_cols + i];
            int cmp = cypherCompareValues(va, vb);
            if (cmp == 0)
                continue;
            return sort_items_[i].ascending ? (cmp < 0) : (cmp > 0);
        }
        return false;
    };

    auto reportSpillStats = [&]() {
        if (!sorter)
            return;
        const uint64_t files = sorter->runCount();
        const uint64_t write_bytes = sorter->writeBytes();
        const uint64_t read_bytes = sorter->readBytes();
        recordSpillStats(files - reported_files, write_bytes - reported_write_bytes, read_bytes - reported_read_bytes);
        reported_files = files;
        reported_write_bytes = write_bytes;
        reported_read_bytes = read_bytes;
    };

    auto makeRow = [&](const DataChunk& chunk, const std::vector<Column>& key_cols, size_t row) {
        Row materialized;
        materialized.reserve(num_cols + n_keys);
        for (size_t c = 0; c < num_cols; ++c)
            materialized.push_back(chunk.getValue(c, row));
        for (size_t k = 0; k < n_keys; ++k)
            materialized.push_back(key_cols[k].getValue(row));
        return materialized;
    };

    auto makeOutputChunk = [&]() {
        DataChunk output;
        for (size_t c = 0; c < num_cols; ++c)
            output.columns.push_back(Column::flat(binder::BoundTypeKind::ANY, DataChunk::DEFAULT_CAPACITY));
        return output;
    };

    while (auto chunk = co_await child_gen.next()) {
        const size_t n = chunk->numRows();
        if (n == 0)
            continue;
        num_cols = chunk->numColumns();

        evaluator.resetForChunk();
        std::vector<Column> key_cols(n_keys);
        for (size_t k = 0; k < n_keys; ++k) {
            key_cols[k] = Column::flat(binder::BoundTypeKind::ANY, n);
            evaluator.evaluate(sort_items_[k].expr, *chunk, key_cols[k]);
        }

        if (top_n) {
            const size_t capacity = *top_n;
            for (size_t r = 0; r < n; ++r) {
                bool accept = top_rows.size() < capacity;
                if (!accept) {
                    const Row& worst = top_rows.front();
                    for (size_t k = 0; k < n_keys; ++k) {
                        const Value candidate = key_cols[k].getValue(r);
                        const int cmp = cypherCompareValues(candidate, worst[num_cols + k]);
                        if (cmp == 0)
                            continue;
                        accept = sort_items_[k].ascending ? (cmp < 0) : (cmp > 0);
                        break;
                    }
                }
                if (!accept)
                    continue;
                if (top_rows.size() >= capacity) {
                    std::pop_heap(top_rows.begin(), top_rows.end(), rowLess);
                    memory.shrink(estimateRowBytes(top_rows.back()));
                    top_rows.pop_back();
                }
                Row row = makeRow(*chunk, key_cols, r);
                memory.grow(estimateRowBytes(row));
                top_rows.push_back(std::move(row));
                std::push_heap(top_rows.begin(), top_rows.end(), rowLess);
            }
            continue;
        }

        if (!sorter && spill) {
            sorter = std::make_unique<ExternalSorter>(spill, static_cast<uint32_t>(num_cols),
                                                      static_cast<uint32_t>(n_keys), rowLess);
            if (spill_manager)
                spill_state = spill_manager->createState();
        }

        for (size_t r = 0; r < n; ++r) {
            Row row = makeRow(*chunk, key_cols, r);
            const uint64_t row_bytes = estimateRowBytes(row);
            if (spill_state) {
                requested_bytes = row_bytes > std::numeric_limits<uint64_t>::max() - requested_bytes
                                      ? std::numeric_limits<uint64_t>::max()
                                      : requested_bytes + row_bytes;
                spill_state->setRequested(requested_bytes);
            }
            const bool over_grant = spill_state && spill_state->actual() + row_bytes > spill_state->granted();
            if (!over_grant && memory.tryGrow(row_bytes)) {
                if (spill_state)
                    spill_state->setActual(memory.bytes());
                all_rows.push_back(std::move(row));
                continue;
            }

            // The current run must be externalized before the new row can be
            // admitted. Without a sorter (spill disabled / no spill context) or
            // with no rows to externalize, fall back to the hard budget.
            if (!sorter || all_rows.empty()) {
                if (over_grant && spill_state)
                    throwSortReservationTooSmall(spill_state->granted(), row_bytes);
                memory.grow(row_bytes);
                if (spill_state)
                    spill_state->setActual(memory.bytes());
                all_rows.push_back(std::move(row));
                continue;
            }

            co_await sorter->spillRun(all_rows);
            reportSpillStats();
            memory.reset();
            if (spill_state) {
                spill_state->setActual(0);
                spill_state->setRequested(requested_bytes);
                if (spill_state->granted() < row_bytes)
                    throwSortReservationTooSmall(spill_state->granted(), row_bytes);
            }
            if (!memory.tryGrow(row_bytes))
                memory.grow(row_bytes);
            if (spill_state)
                spill_state->setActual(memory.bytes());
            all_rows.push_back(std::move(row));
        }
    }

    if (top_n) {
        if (top_rows.empty())
            co_return;
        std::sort(top_rows.begin(), top_rows.end(), rowLess);
        DataChunk output = makeOutputChunk();
        size_t row_idx = 0;
        for (const auto& row : top_rows) {
            for (size_t c = 0; c < num_cols && c < row.size(); ++c)
                output.columns[c].setValue(row_idx, row[c]);
            ++row_idx;
            ++output.count;
            if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
                co_yield std::move(output);
                output = makeOutputChunk();
                row_idx = 0;
            }
        }
        if (output.count > 0)
            co_yield std::move(output);
        co_return;
    }

    if (!sorter || sorter->runCount() == 0) {
        if (all_rows.empty())
            co_return;
        std::sort(all_rows.begin(), all_rows.end(), rowLess);
        DataChunk output = makeOutputChunk();
        size_t row_idx = 0;
        for (const auto& row : all_rows) {
            for (size_t c = 0; c < num_cols && c < row.size(); ++c)
                output.columns[c].setValue(row_idx, row[c]);
            ++row_idx;
            ++output.count;
            if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
                co_yield std::move(output);
                output = makeOutputChunk();
                row_idx = 0;
            }
        }
        if (output.count > 0)
            co_yield std::move(output);
        co_return;
    }

    if (!all_rows.empty()) {
        co_await sorter->spillRun(all_rows);
        reportSpillStats();
        memory.reset();
        if (spill_state)
            spill_state->setActual(0);
    }

    auto merged = sorter->mergeRuns();
    DataChunk output = makeOutputChunk();
    size_t row_idx = 0;
    while (auto row = co_await merged.next()) {
        for (size_t c = 0; c < num_cols && c < row->size(); ++c)
            output.columns[c].setValue(row_idx, (*row)[c]);
        ++row_idx;
        ++output.count;
        if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
            co_yield std::move(output);
            output = makeOutputChunk();
            row_idx = 0;
        }
    }
    if (output.count > 0)
        co_yield std::move(output);
    reportSpillStats();
}

} // namespace compute
} // namespace eugraph
