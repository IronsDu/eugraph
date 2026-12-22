#include "query/physical_plan/operator/hash_join_physical_op.hpp"

#include "common/config/env_vars.hpp"
#include "common/types/query_error.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"
#include "query/physical_plan/spill/spillable_row_store.hpp"

#include <folly/container/F14Map.h>

#include <array>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

/// Small hash-join key with inline storage for the common 1–2 key case.
///
/// A std::vector<Value> key puts every build key and every probe lookup on a
/// separate heap allocation. For large probes (89M rows in SF10 #33) that is a
/// large random-access cost in addition to the bucket lookup. Keys longer than
/// two values keep the old growable representation.
class Key {
public:
    static constexpr size_t kInline = 2;

    void reserve(size_t count) {
        if (count > kInline)
            overflow_.reserve(count - kInline);
    }
    void push_back(Value value) {
        if (size_ < kInline)
            inline_[size_] = std::move(value);
        else
            overflow_.push_back(std::move(value));
        ++size_;
    }
    void clear() noexcept {
        overflow_.clear();
        size_ = 0;
    }
    size_t size() const noexcept {
        return size_;
    }
    bool empty() const noexcept {
        return size_ == 0;
    }
    const Value& operator[](size_t index) const noexcept {
        return index < kInline ? inline_[index] : overflow_[index - kInline];
    }
    size_t overflowCapacity() const noexcept {
        return overflow_.capacity();
    }

private:
    std::array<Value, kInline> inline_;
    std::vector<Value> overflow_;
    size_t size_ = 0;
};

constexpr size_t kGracePartitions = 16;
constexpr int kMaxGraceDepth = 4;

bool hasNullKey(const Key& key) {
    for (size_t i = 0; i < key.size(); ++i) {
        if (std::holds_alternative<std::monostate>(key[i]))
            return true;
    }
    return false;
}

// 1 = vertex-like, 2 = edge-like. VertexValue/VertexRef (and EdgeValue/
// EdgeKey) denote the same graph entity with the same identity even when one
// side was materialized and the other is still a topology reference.
int graphEntityKind(const Value& value) {
    if (std::holds_alternative<VertexRef>(value) || std::holds_alternative<VertexValuePtr>(value))
        return 1;
    if (std::holds_alternative<EdgeKey>(value) || std::holds_alternative<EdgeValuePtr>(value))
        return 2;
    return 0;
}

bool joinValueEquals(const Value& a, const Value& b) {
    int kind_a = graphEntityKind(a);
    int kind_b = graphEntityKind(b);
    if (kind_a != 0 && kind_a == kind_b) {
        auto entityId = [](const Value& value) -> uint64_t {
            if (std::holds_alternative<VertexRef>(value))
                return std::get<VertexRef>(value).id;
            if (std::holds_alternative<VertexValuePtr>(value))
                return (*std::get<VertexValuePtr>(value)).id;
            if (std::holds_alternative<EdgeKey>(value))
                return std::get<EdgeKey>(value).id;
            return (*std::get<EdgeValuePtr>(value)).id;
        };
        return entityId(a) == entityId(b);
    }
    auto eq = valueEquals(a, b);
    return eq && *eq;
}

struct KeyHash {
    size_t operator()(const Key& k) const noexcept {
        size_t h = 0x9e3779b9;
        for (size_t i = 0; i < k.size(); ++i)
            h ^= ValueHash{}(k[i]) + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};

struct KeyEq {
    bool operator()(const Key& a, const Key& b) const noexcept {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (!joinValueEquals(a[i], b[i]))
                return false;
        }
        return true;
    }
};

uint64_t mix64(uint64_t value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

size_t partitionFor(const Key& key, int level) {
    const uint64_t seed = 0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(level + 1);
    return static_cast<size_t>(mix64(static_cast<uint64_t>(KeyHash{}(key)) ^ seed) % kGracePartitions);
}

Key keyFromChunk(const DataChunk& chunk, size_t row, const std::vector<uint32_t>& key_cols) {
    Key key;
    key.reserve(key_cols.size());
    for (uint32_t col : key_cols)
        key.push_back(chunk.getValue(col, row));
    return key;
}

void fillKeyFromChunk(Key& key, const DataChunk& chunk, size_t row, const std::vector<uint32_t>& key_cols) {
    key.clear();
    for (uint32_t col : key_cols)
        key.push_back(chunk.getValue(col, row));
}

Key keyFromRow(const Row& row, const std::vector<uint32_t>& key_cols) {
    Key key;
    key.reserve(key_cols.size());
    for (uint32_t col : key_cols)
        key.push_back(row[col]);
    return key;
}

uint64_t estimateJoinKeyBytes(const Key& key) {
    uint64_t total = sizeof(Key);
    total = memory_detail::add(total, memory_detail::mul(key.overflowCapacity(), sizeof(Value)));
    for (size_t i = 0; i < key.size(); ++i)
        total = memory_detail::add(total, memory_detail::estimateValuePayloadBytes(key[i], 4));
    return total;
}

void fillKeyFromRow(Key& key, const Row& row, const std::vector<uint32_t>& key_cols) {
    key.clear();
    for (uint32_t col : key_cols)
        key.push_back(row[col]);
}

std::vector<Value> rowFromChunk(const DataChunk& chunk, size_t row) {
    std::vector<Value> values;
    values.reserve(chunk.numColumns());
    for (size_t c = 0; c < chunk.numColumns(); ++c)
        values.push_back(chunk.getValue(c, row));
    return values;
}

using Rows = std::vector<std::vector<Value>>;
using FlatHashTable = folly::F14FastMap<Key, Rows, KeyHash, KeyEq>;
using LegacyHashTable = std::unordered_map<Key, Rows, KeyHash, KeyEq>;

/// Grow the F14 table by roughly 1.25x instead of letting it pick a larger
/// capacity step. The value vector carries the full Key/Rows pair, so F14's
/// default growth can leave a large untracked capacity slack and a large
/// old+new copy peak. Bounded growth keeps the retained table within the
/// per-key memory charge while keeping the rehash copy volume small.
template <typename HashTable> void ensureInsertCapacity(HashTable& table) {
    if constexpr (std::is_same_v<HashTable, FlatHashTable>) {
        if (table.size() + 1 > table.bucket_count()) {
            const size_t current = table.bucket_count();
            const size_t growth = current / 4 > 8 ? current / 4 : 8;
            table.reserve(current + growth);
        }
    }
}

/// Release the table's retained capacity, not only its entries. F14's clear()
/// keeps its chunk storage, which would leave memory untracked between Grace
/// partitions after memory.reset().
template <typename HashTable> void releaseHashTable(HashTable& table) {
    HashTable empty;
    empty.swap(table);
}

} // namespace

template <typename HashTable> folly::coro::AsyncGenerator<DataChunk> HashJoinPhysicalOp::executeChunkWithTable() {
    // The build side is materialized; the other side is streamed. The planner
    // chooses the smaller side as build and passes an upper bound so a bad
    // estimate cannot silently consume all memory.
    auto& build = build_left_ ? *left_ : *right_;
    auto& probe = build_left_ ? *right_ : *left_;
    const auto& build_key_cols = build_left_ ? left_key_cols_ : right_key_cols_;
    const auto& probe_key_cols = build_left_ ? right_key_cols_ : left_key_cols_;

    HashTable hash_table;
    MemoryReservation memory(memoryTracker(), 0, MemoryClass::OperatorState);
    constexpr uint64_t kHashMapKeyOverhead = 64;
    constexpr uint64_t kHashMapRowOverhead = 32;
    size_t build_rows = 0;

    const auto query_ctx = queryContext();
    const std::shared_ptr<SpillContext> spill = query_ctx ? query_ctx->spillContext() : nullptr;
    const std::shared_ptr<SpillMemoryManager> spill_manager = query_ctx ? query_ctx->spillMemoryManager() : nullptr;
    std::unique_ptr<SpillMemoryState> spill_state;
    if (spill && spill_manager)
        spill_state = spill_manager->createState();

    const size_t build_cols = build.outputSchema().size();
    const size_t probe_cols = probe.outputSchema().size();
    const size_t left_cols = left_->outputSchema().size();
    const size_t right_cols = right_->outputSchema().size();
    const size_t total_cols = left_cols + right_cols;
    if (output_types_.size() != total_cols)
        throw std::runtime_error("HashJoin output type count does not match child schemas");

    auto make_output = [&] {
        DataChunk output;
        output.columns.reserve(total_cols);
        for (size_t c = 0; c < total_cols; ++c)
            output.columns.push_back(Column::flat(output_types_[c].kind));
        output.reserve(DataChunk::DEFAULT_CAPACITY);
        return output;
    };

    auto build_gen = cancellable(build.executeChunkTraced());
    std::optional<DataChunk> unfinished_build_chunk;
    size_t unfinished_row = 0;
    Key unfinished_key;
    std::vector<Value> unfinished_vals;
    bool recover_to_partitions = false;

    while (!recover_to_partitions) {
        auto chunk_opt = co_await build_gen.next();
        if (!chunk_opt)
            break;
        DataChunk& chunk = *chunk_opt;
        if (chunk.count == 0)
            continue;
        for (size_t row = 0; row < chunk.count; ++row) {
            if (max_build_rows_ > 0 && build_rows >= max_build_rows_) {
                throw std::runtime_error("HashJoin build side exceeded memory row budget (" +
                                         std::to_string(max_build_rows_) + "); planner estimate was too small");
            }
            Key key = keyFromChunk(chunk, row, build_key_cols);
            // Cypher: null = null is null, not true; null keys never join.
            if (hasNullKey(key))
                continue;
            const uint64_t key_bytes = estimateJoinKeyBytes(key);
            std::vector<Value> vals;
            vals.reserve(build_cols);
            for (size_t c = 0; c < build_cols; ++c)
                vals.push_back(chunk.getValue(c, row));
            const uint64_t row_bytes = estimateRowBytes(vals);
            const auto existing = hash_table.find(key);
            const bool new_key = existing == hash_table.end();
            const uint64_t needed = row_bytes + kHashMapRowOverhead + (new_key ? key_bytes + kHashMapKeyOverhead : 0);

            bool reserved = false;
            if (spill_state) {
                spill_state->setRequested(memory.bytes() + needed);
                if (spill_state->actual() + needed <= spill_state->granted())
                    reserved = memory.tryGrow(needed);
            } else {
                memory.grow(needed);
                reserved = true;
            }
            if (!reserved) {
                recover_to_partitions = true;
                unfinished_build_chunk = std::move(*chunk_opt);
                unfinished_row = row;
                unfinished_key = std::move(key);
                unfinished_vals = std::move(vals);
                break;
            }
            if (new_key) {
                ensureInsertCapacity(hash_table);
                auto [it, inserted] = hash_table.try_emplace(std::move(key));
                it->second.push_back(std::move(vals));
            } else {
                existing->second.push_back(std::move(vals));
            }
            if (spill_state)
                spill_state->setActual(memory.bytes());
            ++build_rows;
        }
    }
    if (recover_to_partitions) {
        if (!spill || !spill_state)
            throw QueryException(QueryErrorKind::ExecutionFailed, "HashJoin spill requested without a spill context");

        auto build_store = std::make_shared<SpillableRowStore>(spill);
        auto probe_store = std::make_shared<SpillableRowStore>(spill);
        std::vector<std::shared_ptr<SpillableRowStore>> spill_stores;
        spill_stores.push_back(build_store);
        spill_stores.push_back(probe_store);
        for (size_t partition = 0; partition < kGracePartitions; ++partition) {
            co_await build_store->spill(partition);
            co_await probe_store->spill(partition);
        }

        // Move the already-materialized hash table into build partitions.
        for (auto& [key, rows] : hash_table) {
            const size_t partition = partitionFor(key, 0);
            for (auto& values : rows)
                co_await build_store->appendRow(partition, std::move(values));
        }
        releaseHashTable(hash_table);
        memory.reset();
        if (spill_state) {
            spill_state->setActual(0);
            spill_state->setRequested(0);
        }

        // The row that hit the budget and the rest of its chunk.
        ++build_rows;
        co_await build_store->appendRow(partitionFor(unfinished_key, 0), std::move(unfinished_vals));
        auto routeBuildChunkRow = [&](const DataChunk& chunk, size_t row) -> folly::coro::Task<void> {
            if (max_build_rows_ > 0 && build_rows >= max_build_rows_) {
                throw std::runtime_error("HashJoin build side exceeded memory row budget (" +
                                         std::to_string(max_build_rows_) + "); planner estimate was too small");
            }
            Key key = keyFromChunk(chunk, row, build_key_cols);
            if (hasNullKey(key))
                co_return;
            std::vector<Value> values = rowFromChunk(chunk, row);
            ++build_rows;
            co_await build_store->appendRow(partitionFor(key, 0), std::move(values));
        };
        if (unfinished_build_chunk) {
            DataChunk& chunk = *unfinished_build_chunk;
            for (size_t row = unfinished_row + 1; row < chunk.count; ++row)
                co_await routeBuildChunkRow(chunk, row);
            unfinished_build_chunk.reset();
        }
        while (auto next = co_await build_gen.next()) {
            for (size_t row = 0; row < next->count; ++row)
                co_await routeBuildChunkRow(*next, row);
        }
        co_await build_store->finalizeAsync();

        auto probe_gen_partitioned = cancellable(probe.executeChunkTraced());
        Key probe_key;
        while (auto chunk = co_await probe_gen_partitioned.next()) {
            for (size_t row = 0; row < chunk->count; ++row) {
                fillKeyFromChunk(probe_key, *chunk, row, probe_key_cols);
                if (hasNullKey(probe_key))
                    continue;
                co_await probe_store->appendRow(partitionFor(probe_key, 0), rowFromChunk(*chunk, row));
            }
        }
        co_await probe_store->finalizeAsync();

        struct PartitionJob {
            std::shared_ptr<SpillableRowStore> build_store;
            std::shared_ptr<SpillableRowStore> probe_store;
            size_t partition = 0;
            int level = 0;
        };
        std::vector<PartitionJob> jobs;
        jobs.reserve(kGracePartitions);
        for (size_t partition = 0; partition < kGracePartitions; ++partition)
            jobs.push_back(PartitionJob{build_store, probe_store, partition, 0});

        while (!jobs.empty()) {
            PartitionJob job = std::move(jobs.back());
            jobs.pop_back();
            releaseHashTable(hash_table);
            memory.reset();
            if (spill_state) {
                spill_state->setActual(0);
                spill_state->setRequested(0);
            }

            bool fits = true;
            {
                auto partition_rows = job.build_store->scan(job.partition);
                while (auto row = co_await partition_rows.next()) {
                    Key key = keyFromRow(*row, build_key_cols);
                    if (hasNullKey(key))
                        continue;
                    const uint64_t key_bytes = estimateJoinKeyBytes(key);
                    const uint64_t row_bytes = estimateRowBytes(*row);
                    const auto existing = hash_table.find(key);
                    const bool new_key = existing == hash_table.end();
                    const uint64_t needed =
                        row_bytes + kHashMapRowOverhead + (new_key ? key_bytes + kHashMapKeyOverhead : 0);

                    bool reserved = false;
                    if (spill_state) {
                        spill_state->setRequested(memory.bytes() + needed);
                        if (spill_state->actual() + needed <= spill_state->granted())
                            reserved = memory.tryGrow(needed);
                    } else {
                        memory.grow(needed);
                        reserved = true;
                    }
                    if (!reserved) {
                        fits = false;
                        break;
                    }
                    if (new_key) {
                        ensureInsertCapacity(hash_table);
                        auto [it, inserted] = hash_table.try_emplace(std::move(key));
                        it->second.push_back(std::move(*row));
                    } else {
                        existing->second.push_back(std::move(*row));
                    }
                    if (spill_state)
                        spill_state->setActual(memory.bytes());
                }
            }

            if (!fits) {
                releaseHashTable(hash_table);
                memory.reset();
                if (spill_state) {
                    spill_state->setActual(0);
                    spill_state->setRequested(0);
                }
                if (job.level >= kMaxGraceDepth) {
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: HashJoin spill partition still exceeds memory budget "
                                         "(skewed key or tiny budget)");
                }

                auto child_build = std::make_shared<SpillableRowStore>(spill);
                auto child_probe = std::make_shared<SpillableRowStore>(spill);
                spill_stores.push_back(child_build);
                spill_stores.push_back(child_probe);
                for (size_t partition = 0; partition < kGracePartitions; ++partition) {
                    co_await child_build->spill(partition);
                    co_await child_probe->spill(partition);
                }
                {
                    auto parent_rows = job.build_store->scan(job.partition);
                    Key parent_build_key;
                    while (auto row = co_await parent_rows.next()) {
                        fillKeyFromRow(parent_build_key, *row, build_key_cols);
                        if (hasNullKey(parent_build_key))
                            continue;
                        co_await child_build->appendRow(partitionFor(parent_build_key, job.level + 1), std::move(*row));
                    }
                }
                {
                    auto parent_rows = job.probe_store->scan(job.partition);
                    Key parent_probe_key;
                    while (auto row = co_await parent_rows.next()) {
                        fillKeyFromRow(parent_probe_key, *row, probe_key_cols);
                        if (hasNullKey(parent_probe_key))
                            continue;
                        co_await child_probe->appendRow(partitionFor(parent_probe_key, job.level + 1), std::move(*row));
                    }
                }
                co_await child_build->finalizeAsync();
                co_await child_probe->finalizeAsync();
                job.build_store->release(job.partition);
                job.probe_store->release(job.partition);
                for (size_t partition = 0; partition < kGracePartitions; ++partition)
                    jobs.push_back(PartitionJob{child_build, child_probe, partition, job.level + 1});
                continue;
            }

            DataChunk output = make_output();
            if (!hash_table.empty()) {
                auto probe_rows = job.probe_store->scan(job.partition);
                Key probe_key;
                while (auto probe_row = co_await probe_rows.next()) {
                    fillKeyFromRow(probe_key, *probe_row, probe_key_cols);
                    if (hasNullKey(probe_key))
                        continue;
                    auto it = hash_table.find(probe_key);
                    if (it == hash_table.end())
                        continue;
                    for (const auto& build_vals : it->second) {
                        const size_t left_count = build_left_ ? build_vals.size() : probe_row->size();
                        const size_t right_count = build_left_ ? probe_row->size() : build_vals.size();
                        if (left_count != left_cols || right_count != right_cols)
                            throw std::runtime_error("HashJoin child schema mismatch");
                        for (size_t c = 0; c < left_cols; ++c) {
                            output.columns[c].setValue(output.count, build_left_ ? build_vals[c] : (*probe_row)[c]);
                        }
                        for (size_t c = 0; c < right_cols; ++c) {
                            output.columns[left_cols + c].setValue(output.count,
                                                                   build_left_ ? (*probe_row)[c] : build_vals[c]);
                        }
                        output.count++;
                        if (output.count >= DataChunk::DEFAULT_CAPACITY) {
                            output.sel = SelectionVector::identity(output.count);
                            co_yield std::move(output);
                            output = make_output();
                        }
                    }
                }
            }
            if (output.count > 0) {
                output.sel = SelectionVector::identity(output.count);
                co_yield std::move(output);
            }
            job.build_store->release(job.partition);
            job.probe_store->release(job.partition);
            releaseHashTable(hash_table);
            memory.reset();
            if (spill_state) {
                spill_state->setActual(0);
                spill_state->setRequested(0);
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

    auto probe_gen = cancellable(probe.executeChunkTraced());
    Key probe_key;
    while (auto probe_chunk = co_await probe_gen.next()) {
        if (!probe_chunk || probe_chunk->count == 0)
            continue;
        DataChunk output = make_output();

        for (size_t row = 0; row < probe_chunk->count; ++row) {
            fillKeyFromChunk(probe_key, *probe_chunk, row, probe_key_cols);
            if (hasNullKey(probe_key))
                continue;
            auto it = hash_table.find(probe_key);
            if (it == hash_table.end())
                continue;

            for (const auto& build_vals : it->second) {
                const size_t left_count = build_left_ ? build_vals.size() : probe_cols;
                const size_t right_count = build_left_ ? probe_cols : build_vals.size();
                if (left_count != left_cols || right_count != right_cols)
                    throw std::runtime_error("HashJoin child schema mismatch");
                for (size_t c = 0; c < left_cols; ++c) {
                    output.columns[c].setValue(output.count,
                                               build_left_ ? build_vals[c] : probe_chunk->getValue(c, row));
                }
                for (size_t c = 0; c < right_cols; ++c) {
                    output.columns[left_cols + c].setValue(output.count,
                                                           build_left_ ? probe_chunk->getValue(c, row) : build_vals[c]);
                }
                output.count++;
                if (output.count >= DataChunk::DEFAULT_CAPACITY) {
                    output.sel = SelectionVector::identity(output.count);
                    co_yield std::move(output);
                    output = make_output();
                }
            }
        }
        if (output.count > 0) {
            output.sel = SelectionVector::identity(output.count);
            co_yield std::move(output);
        }
    }
}

folly::coro::AsyncGenerator<DataChunk> HashJoinPhysicalOp::executeChunk() {
    const bool use_flat = std::getenv(config::kEnvHashJoinFlatOff) == nullptr;
    flat_table_ = use_flat;
    if (use_flat)
        return executeChunkWithTable<FlatHashTable>();
    return executeChunkWithTable<LegacyHashTable>();
}

std::string HashJoinPhysicalOp::profileDetails() const {
    return std::string("HashJoin(table=") + (flat_table_ ? "f14" : "chained") + ")";
}

} // namespace compute
} // namespace eugraph
