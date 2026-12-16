#include "query/physical_plan/operator/distinct_physical_op.hpp"

#include "common/types/query_error.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/dataset/row_identity.hpp"
#include "query/physical_plan/spill/coroutine_resume_guard.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"
#include "query/physical_plan/spill/spillable_row_store.hpp"

#include <folly/coro/Task.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

constexpr size_t kGracePartitions = 16;
constexpr int kMaxGraceDepth = 4;
constexpr uint64_t kHashSetEntryOverhead = 48;

uint64_t mix64(uint64_t value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

size_t partitionForDigest(const RowDigest& digest, int level) {
    const uint64_t seed = 0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(level + 1);
    return static_cast<size_t>(mix64(static_cast<uint64_t>(RowDigestHash{}(digest)) ^ seed) % kGracePartitions);
}

RowDigest digestOfRow(const Row& row) {
    RowDigest digest;
    digest.cells.resize(row.size());
    digest.is_entity.resize(row.size());
    for (size_t i = 0; i < row.size(); ++i)
        digest.cells[i] = cellDigest(row[i], digest.is_entity[i]);
    return digest;
}

std::vector<uint8_t> encodeDigest(const RowDigest& digest) {
    if (digest.cells.size() != digest.is_entity.size() || digest.cells.size() > std::numeric_limits<uint32_t>::max()) {
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid distinct digest");
    }
    const uint32_t count = static_cast<uint32_t>(digest.cells.size());
    std::vector<uint8_t> data(4 + digest.cells.size() * sizeof(uint64_t) + digest.is_entity.size());
    std::memcpy(data.data(), &count, sizeof(count));
    if (!digest.cells.empty())
        std::memcpy(data.data() + 4, digest.cells.data(), digest.cells.size() * sizeof(uint64_t));
    if (!digest.is_entity.empty())
        std::memcpy(data.data() + 4 + digest.cells.size() * sizeof(uint64_t), digest.is_entity.data(),
                    digest.is_entity.size());
    return data;
}

RowDigest decodeDigest(const std::vector<uint8_t>& data) {
    if (data.size() < 4)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: truncated distinct digest");
    uint32_t count = 0;
    std::memcpy(&count, data.data(), sizeof(count));
    const size_t expected = 4 + static_cast<size_t>(count) * (sizeof(uint64_t) + 1);
    if (data.size() != expected)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid distinct digest length");
    RowDigest digest;
    digest.cells.resize(count);
    digest.is_entity.resize(count);
    if (count > 0) {
        std::memcpy(digest.cells.data(), data.data() + 4, static_cast<size_t>(count) * sizeof(uint64_t));
        std::memcpy(digest.is_entity.data(), data.data() + 4 + static_cast<size_t>(count) * sizeof(uint64_t), count);
    }
    return digest;
}

Row digestToStorageRow(const RowDigest& digest) {
    auto bytes = mk<BytesValue>();
    bytes->data = encodeDigest(digest);
    Row row;
    row.push_back(Value(bytes));
    return row;
}

RowDigest digestFromStorageRow(const Row& row) {
    if (row.size() != 1)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid distinct digest row");
    const auto* bytes = std::get_if<BytesValuePtr>(&row[0]);
    if (bytes == nullptr || !*bytes)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid distinct digest value");
    return decodeDigest((*bytes)->data);
}

} // namespace

folly::coro::AsyncGenerator<DataChunk> DistinctPhysicalOp::executeChunk() {
    std::unordered_set<RowDigest, RowDigestHash> seen;
    MemoryReservation memory(memoryTracker(), 0, MemoryClass::OperatorState);
    std::vector<binder::BoundTypeKind> output_types;
    bool output_types_captured = false;

    const auto query_ctx = queryContext();
    const std::shared_ptr<SpillContext> spill = query_ctx ? query_ctx->spillContext() : nullptr;
    const std::shared_ptr<SpillMemoryManager> spill_manager = query_ctx ? query_ctx->spillMemoryManager() : nullptr;
    std::unique_ptr<SpillMemoryState> spill_state;
    if (spill && spill_manager)
        spill_state = spill_manager->createState();

    std::shared_ptr<SpillableRowStore> digest_store;
    std::shared_ptr<SpillableRowStore> row_store;
    std::vector<std::shared_ptr<SpillableRowStore>> spill_stores;
    bool spilled = false;

    auto resetMemory = [&]() {
        memory.reset();
        if (spill_state) {
            spill_state->setActual(0);
            spill_state->setRequested(0);
        }
    };

    auto canReserve = [&](uint64_t bytes) -> bool {
        if (bytes == 0)
            return true;
        if (spill_state) {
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
        }
        memory.grow(bytes);
        return true;
    };

    auto markPartitionsSpilled = [&](const std::shared_ptr<SpillableRowStore>& store) -> folly::coro::Task<void> {
        for (size_t p = 0; p < kGracePartitions; ++p)
            co_await store->spill(p);
    };

    auto transitionToSpill = [&]() -> folly::coro::Task<void> {
        digest_store = std::make_shared<SpillableRowStore>(spill);
        row_store = std::make_shared<SpillableRowStore>(spill);
        spill_stores.push_back(digest_store);
        spill_stores.push_back(row_store);
        co_await markPartitionsSpilled(digest_store);
        co_await markPartitionsSpilled(row_store);
        size_t digests_since_yield = 0;
        for (const auto& digest : seen) {
            co_await digest_store->appendRow(partitionForDigest(digest, 0), digestToStorageRow(digest));
            if (resumeStackYieldDue(digests_since_yield))
                co_await folly::coro::co_reschedule_on_current_executor;
        }
        seen.clear();
        seen.rehash(0);
        resetMemory();
        spilled = true;
    };

    auto materializeRow = [&](const DataChunk& chunk, size_t row) {
        Row values;
        values.reserve(chunk.numColumns());
        for (size_t c = 0; c < chunk.numColumns(); ++c)
            values.push_back(chunk.getValue(c, row));
        return values;
    };

    auto buildFastOutput = [&](const DataChunk& chunk, const SelectionVector& selection) {
        DataChunk output;
        for (const auto& col : chunk.columns) {
            if ((col.form == VectorForm::FLAT || col.form == VectorForm::DICTIONARY) && col.buffer) {
                SelectionVector mapped;
                mapped.is_identity = false;
                mapped.indices.reserve(selection.count);
                for (size_t i = 0; i < selection.count; ++i) {
                    const uint32_t physical = selection[i];
                    if (col.form == VectorForm::DICTIONARY)
                        mapped.indices.push_back(col.dict_sel[physical]);
                    else
                        mapped.indices.push_back(physical);
                }
                mapped.count = selection.count;
                output.columns.push_back(Column::dict(col.buffer, mapped));
            } else if (col.form == VectorForm::CONSTANT) {
                output.columns.push_back(Column::constant(col.constant_value));
            } else {
                output.columns.push_back(Column(col.type));
            }
        }
        output.count = selection.count;
        return output;
    };

    auto makeSpillOutput = [&]() {
        DataChunk output;
        for (size_t c = 0; c < output_types.size(); ++c)
            output.columns.push_back(Column::flat(output_types[c], DataChunk::DEFAULT_CAPACITY));
        return output;
    };

    auto child_gen = cancellable(child_->executeChunkTraced());
    while (auto chunk = co_await child_gen.next()) {
        const size_t n = chunk->numRows();
        if (n == 0)
            continue;
        if (!output_types_captured) {
            output_types.reserve(chunk->columns.size());
            for (const auto& col : chunk->columns)
                output_types.push_back(col.type);
            output_types_captured = true;
        }

        SelectionVector new_sel;
        new_sel.is_identity = false;
        new_sel.indices.reserve(n);

        RowDigest key;
        size_t rows_since_yield = 0;
        for (size_t i = 0; i < n; ++i) {
            digestChunkRow(*chunk, i, key);
            if (spilled) {
                co_await row_store->appendRow(partitionForDigest(key, 0), materializeRow(*chunk, i));
                if (resumeStackYieldDue(rows_since_yield))
                    co_await folly::coro::co_reschedule_on_current_executor;
                continue;
            }
            if (seen.find(key) != seen.end())
                continue;

            const uint64_t needed = estimateDigestBytes(key) + kHashSetEntryOverhead;
            if (!canReserve(needed)) {
                if (!spill || !spill_state)
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: Distinct state cannot be reserved");
                new_sel.count = new_sel.indices.size();
                if (new_sel.count > 0)
                    co_yield buildFastOutput(*chunk, new_sel);
                new_sel.indices.clear();
                new_sel.count = 0;
                co_await transitionToSpill();
                co_await row_store->appendRow(partitionForDigest(key, 0), materializeRow(*chunk, i));
                if (resumeStackYieldDue(rows_since_yield))
                    co_await folly::coro::co_reschedule_on_current_executor;
                continue;
            }
            seen.insert(key);
            new_sel.indices.push_back(static_cast<uint32_t>(i));
        }

        if (!spilled) {
            new_sel.count = new_sel.indices.size();
            if (new_sel.count > 0)
                co_yield buildFastOutput(*chunk, new_sel);
        }
    }

    if (!spilled)
        co_return;

    co_await digest_store->finalizeAsync();
    co_await row_store->finalizeAsync();

    struct Job {
        std::shared_ptr<SpillableRowStore> digest;
        std::shared_ptr<SpillableRowStore> rows;
        size_t partition = 0;
        int level = 0;
    };
    std::vector<Job> jobs;
    jobs.reserve(kGracePartitions);
    for (size_t p = 0; p < kGracePartitions; ++p)
        jobs.push_back(Job{digest_store, row_store, p, 0});

    DataChunk output = makeSpillOutput();

    size_t rows_since_yield = 0;
    while (!jobs.empty()) {
        Job job = std::move(jobs.back());
        jobs.pop_back();

        std::unordered_set<RowDigest, RowDigestHash> partition_seen;
        bool digest_fits = true;
        {
            auto digest_rows = job.digest->scan(job.partition);
            while (auto digest_row = co_await digest_rows.next()) {
                if (resumeStackYieldDue(rows_since_yield))
                    co_await folly::coro::co_reschedule_on_current_executor;
                if (!digest_row)
                    continue;
                RowDigest digest = digestFromStorageRow(*digest_row);
                if (partition_seen.find(digest) != partition_seen.end())
                    continue;
                const uint64_t needed = estimateDigestBytes(digest) + kHashSetEntryOverhead;
                bool reserved = false;
                if (spill_state) {
                    spill_state->setRequested(memory.bytes() + needed);
                    if (spill_state->actual() + needed <= spill_state->granted())
                        reserved = memory.tryGrow(needed);
                    if (!reserved)
                        spill_state->setRequested(memory.bytes());
                } else {
                    memory.grow(needed);
                    reserved = true;
                }
                if (!reserved) {
                    digest_fits = false;
                    break;
                }
                partition_seen.insert(std::move(digest));
                if (spill_state)
                    spill_state->setActual(memory.bytes());
            }
        }

        if (!digest_fits) {
            decltype(partition_seen)().swap(partition_seen);
            resetMemory();
            if (job.level >= kMaxGraceDepth) {
                throw QueryException(QueryErrorKind::ExecutionFailed,
                                     "MemoryLimitExceeded: Distinct digest partition still exceeds memory budget "
                                     "(skewed key or tiny budget)");
            }

            auto child_digest = std::make_shared<SpillableRowStore>(spill);
            auto child_rows = std::make_shared<SpillableRowStore>(spill);
            spill_stores.push_back(child_digest);
            spill_stores.push_back(child_rows);
            co_await markPartitionsSpilled(child_digest);
            co_await markPartitionsSpilled(child_rows);
            {
                auto digest_rows = job.digest->scan(job.partition);
                while (auto digest_row = co_await digest_rows.next()) {
                    if (resumeStackYieldDue(rows_since_yield))
                        co_await folly::coro::co_reschedule_on_current_executor;
                    if (!digest_row)
                        continue;
                    RowDigest digest = digestFromStorageRow(*digest_row);
                    co_await child_digest->appendRow(partitionForDigest(digest, job.level + 1),
                                                     digestToStorageRow(digest));
                }
            }
            {
                auto rows = job.rows->scan(job.partition);
                while (auto row = co_await rows.next()) {
                    if (resumeStackYieldDue(rows_since_yield))
                        co_await folly::coro::co_reschedule_on_current_executor;
                    if (!row)
                        continue;
                    const RowDigest digest = digestOfRow(*row);
                    co_await child_rows->appendRow(partitionForDigest(digest, job.level + 1), std::move(*row));
                }
            }
            co_await child_digest->finalizeAsync();
            co_await child_rows->finalizeAsync();
            job.digest->release(job.partition);
            job.rows->release(job.partition);
            for (size_t p = 0; p < kGracePartitions; ++p)
                jobs.push_back(Job{child_digest, child_rows, p, job.level + 1});
            continue;
        }

        job.digest->release(job.partition);

        bool split = false;
        std::shared_ptr<SpillableRowStore> child_digest;
        std::shared_ptr<SpillableRowStore> child_rows;
        {
            auto rows = job.rows->scan(job.partition);
            while (auto row = co_await rows.next()) {
                if (resumeStackYieldDue(rows_since_yield))
                    co_await folly::coro::co_reschedule_on_current_executor;
                if (!row)
                    continue;
                const RowDigest digest = digestOfRow(*row);
                if (partition_seen.find(digest) != partition_seen.end())
                    continue;
                const uint64_t needed = estimateDigestBytes(digest) + kHashSetEntryOverhead;
                if (!canReserve(needed)) {
                    if (job.level >= kMaxGraceDepth) {
                        throw QueryException(QueryErrorKind::ExecutionFailed,
                                             "MemoryLimitExceeded: Distinct partition digest set grew beyond memory "
                                             "budget (skewed key or tiny budget)");
                    }
                    child_digest = std::make_shared<SpillableRowStore>(spill);
                    child_rows = std::make_shared<SpillableRowStore>(spill);
                    spill_stores.push_back(child_digest);
                    spill_stores.push_back(child_rows);
                    co_await markPartitionsSpilled(child_digest);
                    co_await markPartitionsSpilled(child_rows);
                    for (const auto& seen_digest : partition_seen) {
                        co_await child_digest->appendRow(partitionForDigest(seen_digest, job.level + 1),
                                                         digestToStorageRow(seen_digest));
                        if (resumeStackYieldDue(rows_since_yield))
                            co_await folly::coro::co_reschedule_on_current_executor;
                    }
                    co_await child_rows->appendRow(partitionForDigest(digest, job.level + 1), std::move(*row));
                    while (auto remaining = co_await rows.next()) {
                        if (resumeStackYieldDue(rows_since_yield))
                            co_await folly::coro::co_reschedule_on_current_executor;
                        if (!remaining)
                            continue;
                        const RowDigest remaining_digest = digestOfRow(*remaining);
                        co_await child_rows->appendRow(partitionForDigest(remaining_digest, job.level + 1),
                                                       std::move(*remaining));
                    }
                    co_await child_digest->finalizeAsync();
                    co_await child_rows->finalizeAsync();
                    split = true;
                    break;
                }

                partition_seen.insert(digest);
                if (spill_state)
                    spill_state->setActual(memory.bytes());
                for (size_t c = 0; c < output.columns.size(); ++c)
                    output.columns[c].setValue(output.count, (*row)[c]);
                ++output.count;
                if (output.count >= DataChunk::DEFAULT_CAPACITY) {
                    output.sel = SelectionVector::identity(output.count);
                    co_yield std::move(output);
                    output = makeSpillOutput();
                }
            }
        }

        if (split) {
            job.rows->release(job.partition);
            for (size_t p = 0; p < kGracePartitions; ++p)
                jobs.push_back(Job{child_digest, child_rows, p, job.level + 1});
            decltype(partition_seen)().swap(partition_seen);
            resetMemory();
            continue;
        }

        job.rows->release(job.partition);
        decltype(partition_seen)().swap(partition_seen);
        resetMemory();
    }

    if (output.count > 0) {
        output.sel = SelectionVector::identity(output.count);
        co_yield std::move(output);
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
}

} // namespace compute
} // namespace eugraph
