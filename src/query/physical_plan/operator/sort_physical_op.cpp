#include "query/physical_plan/operator/sort_physical_op.hpp"
#include "common/types/query_error.hpp"
#include "common/types/temporal_value.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/evaluator/columnar_kernels.hpp"
#include "query/evaluator/expression_evaluator.hpp"
#include "query/physical_plan/spill/runtime_value_codec.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_records.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

constexpr size_t kSortRunHeaderSize = 16;
constexpr char kSortRunMagic[4] = {'E', 'G', 'S', 'R'};

std::string makeSortRunHeader(uint32_t num_cols, uint32_t num_keys) {
    std::string header(kSortRunHeaderSize, '\0');
    std::memcpy(header.data(), kSortRunMagic, sizeof(kSortRunMagic));
    const uint32_t version = 1;
    std::memcpy(header.data() + 4, &version, sizeof(version));
    std::memcpy(header.data() + 8, &num_cols, sizeof(num_cols));
    std::memcpy(header.data() + 12, &num_keys, sizeof(num_keys));
    return header;
}

void verifySortRunHeader(std::string_view header, uint32_t expected_cols, uint32_t expected_keys) {
    if (header.size() != kSortRunHeaderSize || std::memcmp(header.data(), kSortRunMagic, sizeof(kSortRunMagic)) != 0)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid sort run header");
    uint32_t version = 0;
    uint32_t num_cols = 0;
    uint32_t num_keys = 0;
    std::memcpy(&version, header.data() + 4, sizeof(version));
    std::memcpy(&num_cols, header.data() + 8, sizeof(num_cols));
    std::memcpy(&num_keys, header.data() + 12, sizeof(num_keys));
    if (version != 1 || num_cols != expected_cols || num_keys != expected_keys)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: sort run schema mismatch");
}

folly::coro::Task<std::shared_ptr<SpillFile>>
writeSortRun(const std::shared_ptr<SpillContext>& spill, std::vector<Row>& rows, uint32_t num_cols, uint32_t num_keys) {
    auto file = spill->createFile("sort-run");
    co_await spill->append(*file, makeSortRunHeader(num_cols, num_keys));
    SpillRecordWriter writer(spill, file);
    for (const auto& row : rows)
        co_await writer.append(RuntimeValueCodec::encodeRow(row));
    co_await writer.flush();
    std::vector<Row>().swap(rows);
    co_return file;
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
    std::shared_ptr<SpillContext> spill = queryContext() ? queryContext()->spillContext() : nullptr;

    std::vector<Row> all_rows;
    std::vector<Row> top_rows;
    std::vector<std::shared_ptr<SpillFile>> spill_runs;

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

        for (size_t r = 0; r < n; ++r) {
            Row row = makeRow(*chunk, key_cols, r);
            const uint64_t row_bytes = estimateRowBytes(row);
            if (!memory.tryGrow(row_bytes)) {
                // The run's rows must be externalized before the new row can
                // be admitted. Without a spill context (disabled or no
                // directory), report the normal memory-limit error.
                if (!spill || all_rows.empty()) {
                    memory.grow(row_bytes);
                } else {
                    std::sort(all_rows.begin(), all_rows.end(), rowLess);
                    auto file = co_await writeSortRun(spill, all_rows, static_cast<uint32_t>(num_cols),
                                                      static_cast<uint32_t>(n_keys));
                    spill_runs.push_back(std::move(file));
                    memory.reset();
                    if (!memory.tryGrow(row_bytes))
                        memory.grow(row_bytes);
                }
            }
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

    if (spill_runs.empty()) {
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
        std::sort(all_rows.begin(), all_rows.end(), rowLess);
        auto file =
            co_await writeSortRun(spill, all_rows, static_cast<uint32_t>(num_cols), static_cast<uint32_t>(n_keys));
        spill_runs.push_back(std::move(file));
        memory.reset();
    }

    const size_t expected_cells = num_cols + n_keys;
    std::vector<std::unique_ptr<SpillRecordReader>> readers;
    std::vector<Row> current_rows;
    std::vector<size_t> heap;
    auto heap_less = [&](size_t a, size_t b) { return rowLess(current_rows[b], current_rows[a]); };

    for (const auto& file : spill_runs) {
        std::string header = co_await spill->readAt(*file, 0, kSortRunHeaderSize);
        verifySortRunHeader(header, static_cast<uint32_t>(num_cols), static_cast<uint32_t>(n_keys));
        readers.push_back(std::make_unique<SpillRecordReader>(spill, file, kSortRunHeaderSize));
        current_rows.emplace_back();
        std::string record;
        if (co_await readers.back()->next(record)) {
            current_rows.back() = RuntimeValueCodec::decodeRow(record, expected_cells);
            heap.push_back(readers.size() - 1);
        }
    }
    std::make_heap(heap.begin(), heap.end(), heap_less);

    DataChunk output = makeOutputChunk();
    size_t row_idx = 0;
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), heap_less);
        const size_t run = heap.back();
        heap.pop_back();
        const Row& row = current_rows[run];
        for (size_t c = 0; c < num_cols && c < row.size(); ++c)
            output.columns[c].setValue(row_idx, row[c]);
        ++row_idx;
        ++output.count;
        if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
            co_yield std::move(output);
            output = makeOutputChunk();
            row_idx = 0;
        }

        std::string record;
        if (co_await readers[run]->next(record)) {
            current_rows[run] = RuntimeValueCodec::decodeRow(record, expected_cells);
            heap.push_back(run);
            std::push_heap(heap.begin(), heap.end(), heap_less);
        } else {
            readers[run].reset();
            current_rows[run] = Row{};
        }
    }
    if (output.count > 0)
        co_yield std::move(output);

    readers.clear();
    spill_runs.clear();
}

} // namespace compute
} // namespace eugraph
