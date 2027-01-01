#include "query/physical_plan/operator/dynamic_index_join_physical_op.hpp"

#include "common/types/query_error.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/dataset/row_identity.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"
#include "query/physical_plan/spill/spillable_row_store.hpp"

#include <folly/coro/Task.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

constexpr size_t kGracePartitions = 16;
constexpr int kMaxGraceDepth = 4;
constexpr uint64_t kSourceMapKeyOverhead = 64;
constexpr uint64_t kSourceRowOverhead = 32;
constexpr uint64_t kKeySetEntryOverhead = 48;

std::optional<PropertyValue> toIndexValue(const Value& value) {
    return std::visit(
        [](const auto& v) -> std::optional<PropertyValue> {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::monostate>)
                return std::nullopt;
            else if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, int64_t> || std::is_same_v<T, double> ||
                               std::is_same_v<T, std::string> || std::is_same_v<T, std::vector<uint8_t>>)
                return PropertyValue{v};
            else
                return std::nullopt;
        },
        value);
}

RowDigest digestOf(const Value& value) {
    RowDigest digest;
    uint8_t entity = 0;
    digest.cells.push_back(cellDigest(value, entity));
    digest.is_entity.push_back(entity);
    return digest;
}

bool isNullValue(const Value& value) {
    return std::holds_alternative<std::monostate>(value);
}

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

Value indexPropertyToValue(const PropertyValue& value) {
    return std::visit(
        [](const auto& v) -> Value {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, int64_t> || std::is_same_v<T, double> ||
                          std::is_same_v<T, std::string>) {
                return Value(v);
            } else {
                throw QueryException(QueryErrorKind::ExecutionFailed,
                                     "SpillIoError: unsupported dynamic index key type for spill");
            }
        },
        value);
}

} // namespace

DynamicIndexJoinPhysicalOp::DynamicIndexJoinPhysicalOp(std::unique_ptr<PhysicalOperator> source,
                                                       std::unique_ptr<PhysicalOperator> index_chain,
                                                       IndexScanValuesPhysicalOp* index_scan, uint32_t source_key_col,
                                                       uint32_t dynamic_key_col, uint32_t match_key_col,
                                                       Schema source_schema, Schema match_schema,
                                                       std::vector<binder::BoundType> output_types,
                                                       Schema output_schema, size_t max_build_rows)
    : source_(std::move(source)), index_chain_(std::move(index_chain)), index_scan_(index_scan),
      source_key_col_(source_key_col), dynamic_key_col_(dynamic_key_col), match_key_col_(match_key_col),
      source_schema_(std::move(source_schema)), match_schema_(std::move(match_schema)),
      output_types_(std::move(output_types)), output_schema_(std::move(output_schema)),
      max_build_rows_(max_build_rows) {
    setOutputSchema(output_schema_, output_types_);
}

std::string DynamicIndexJoinPhysicalOp::profileDetails() const {
    return "DynamicIndexJoin(source_passes=" + std::to_string(source_passes_) +
           ", key_scan_batches=" + std::to_string(key_scan_batches_) +
           ", null_key_rows=" + std::to_string(null_key_rows_) + ")";
}

folly::coro::AsyncGenerator<DataChunk> DynamicIndexJoinPhysicalOp::executeChunk() {
    using Key = RowDigest;
    source_passes_ = 0;
    key_scan_batches_ = 0;
    null_key_rows_ = 0;

    std::unordered_map<Key, std::vector<std::vector<Value>>, RowDigestHash> source_rows;
    std::unordered_set<Key, RowDigestHash> seen_keys;
    std::vector<PropertyValue> index_values;
    MemoryReservation memory(memoryTracker(), 0, MemoryClass::OperatorState);
    size_t build_rows = 0;

    const auto query_ctx = queryContext();
    const std::shared_ptr<SpillContext> spill = query_ctx ? query_ctx->spillContext() : nullptr;
    const std::shared_ptr<SpillMemoryManager> spill_manager = query_ctx ? query_ctx->spillMemoryManager() : nullptr;
    std::unique_ptr<SpillMemoryState> spill_state;
    if (spill && spill_manager)
        spill_state = spill_manager->createState();

    std::shared_ptr<SpillableRowStore> source_store;
    std::shared_ptr<SpillableRowStore> key_store;
    std::shared_ptr<SpillableRowStore> match_store;
    std::vector<std::shared_ptr<SpillableRowStore>> spill_stores;
    bool partitioned = false;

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

    auto transitionToPartitions = [&]() -> folly::coro::Task<void> {
        source_store = std::make_shared<SpillableRowStore>(spill);
        key_store = std::make_shared<SpillableRowStore>(spill);
        spill_stores.push_back(source_store);
        spill_stores.push_back(key_store);
        co_await markPartitionsSpilled(source_store);
        co_await markPartitionsSpilled(key_store);

        for (auto& [digest, rows] : source_rows) {
            const size_t partition = partitionForDigest(digest, 0);
            for (auto& row : rows)
                co_await source_store->appendRow(partition, std::move(row));
        }
        for (auto& property_value : index_values) {
            Row key_row;
            key_row.push_back(indexPropertyToValue(property_value));
            // Compute the partition before passing std::move(key_row): argument
            // evaluation order is unspecified, and evaluating digestOf(key_row[0])
            // after the move would index an already-emptied row.
            const size_t key_partition = partitionForDigest(digestOf(key_row[0]), 0);
            co_await key_store->appendRow(key_partition, std::move(key_row));
        }

        decltype(source_rows)().swap(source_rows);
        decltype(seen_keys)().swap(seen_keys);
        decltype(index_values)().swap(index_values);
        resetMemory();
        partitioned = true;
    };

    auto makeOutput = [&]() {
        DataChunk output;
        for (size_t c = 0; c < output_types_.size(); ++c)
            output.columns.push_back(Column::flat(output_types_[c].kind));
        output.reserve(DataChunk::DEFAULT_CAPACITY);
        return output;
    };

    auto appendOutputFromChunk = [&](DataChunk& output, const std::vector<Value>& left, const DataChunk& right,
                                     size_t right_row) {
        for (size_t c = 0; c < left.size(); ++c)
            output.columns[c].setValue(output.count, left[c]);
        for (size_t c = 0; c < match_schema_.size(); ++c)
            output.columns[left.size() + c].setValue(output.count, right.getValue(c, right_row));
        ++output.count;
    };

    auto appendOutputFromRow = [&](DataChunk& output, const std::vector<Value>& left, const Row& right) {
        for (size_t c = 0; c < left.size(); ++c)
            output.columns[c].setValue(output.count, left[c]);
        for (size_t c = 0; c < match_schema_.size(); ++c)
            output.columns[left.size() + c].setValue(output.count, right[c]);
        ++output.count;
    };

    // Single pass over source: build join payload and collect distinct index keys.
    auto source_gen = source_->executeChunk();
    ++source_passes_;
    while (auto chunk = co_await source_gen.next()) {
        if (!chunk || chunk->count == 0)
            continue;
        for (size_t row = 0; row < chunk->count; ++row) {
            const Value join_value = chunk->getValue(source_key_col_, row);
            if (isNullValue(join_value))
                continue;
            if (max_build_rows_ > 0 && build_rows >= max_build_rows_)
                throw std::runtime_error("DynamicIndexJoin source exceeded memory row budget (" +
                                         std::to_string(max_build_rows_) + ")");

            const Value dynamic_key = chunk->getValue(dynamic_key_col_, row);
            if (isNullValue(dynamic_key))
                ++null_key_rows_;
            std::optional<PropertyValue> index_value = toIndexValue(dynamic_key);

            std::vector<Value> payload;
            payload.reserve(source_schema_.size());
            for (size_t c = 0; c < source_schema_.size(); ++c)
                payload.push_back(chunk->getValue(c, row));
            const RowDigest source_key = digestOf(join_value);

            if (partitioned) {
                co_await source_store->appendRow(partitionForDigest(source_key, 0), std::move(payload));
                if (index_value) {
                    Row key_row;
                    key_row.push_back(dynamic_key);
                    co_await key_store->appendRow(partitionForDigest(digestOf(dynamic_key), 0), std::move(key_row));
                }
                ++build_rows;
                continue;
            }

            const auto existing_source = source_rows.find(source_key);
            const bool new_source_key = existing_source == source_rows.end();
            uint64_t needed = estimateRowBytes(payload) + kSourceRowOverhead;
            if (new_source_key)
                needed += estimateDigestBytes(source_key) + kSourceMapKeyOverhead;

            RowDigest dynamic_key_digest;
            bool new_dynamic_key = false;
            if (index_value) {
                dynamic_key_digest = digestOf(dynamic_key);
                new_dynamic_key = seen_keys.find(dynamic_key_digest) == seen_keys.end();
                if (new_dynamic_key) {
                    needed += estimateDigestBytes(dynamic_key_digest) + kKeySetEntryOverhead;
                    needed += estimatePropertyValueBytes(*index_value) + 8;
                }
            }

            if (!canReserve(needed)) {
                if (!spill_state)
                    throw QueryException(QueryErrorKind::ExecutionFailed,
                                         "MemoryLimitExceeded: DynamicIndexJoin state cannot be reserved");
                co_await transitionToPartitions();
                co_await source_store->appendRow(partitionForDigest(source_key, 0), std::move(payload));
                if (index_value) {
                    Row key_row;
                    key_row.push_back(dynamic_key);
                    co_await key_store->appendRow(partitionForDigest(digestOf(dynamic_key), 0), std::move(key_row));
                }
                ++build_rows;
                continue;
            }

            auto inserted = source_rows.try_emplace(source_key);
            inserted.first->second.push_back(std::move(payload));
            if (index_value && new_dynamic_key) {
                seen_keys.insert(dynamic_key_digest);
                index_values.push_back(std::move(*index_value));
            }
            ++build_rows;
        }
    }

    if (!partitioned) {
        index_scan_->setValues(std::make_shared<std::vector<PropertyValue>>(std::move(index_values)));
        ++key_scan_batches_;
        DataChunk output = makeOutput();
        auto match_gen = index_chain_->executeChunk();
        while (auto chunk = co_await match_gen.next()) {
            if (!chunk || chunk->count == 0)
                continue;
            for (size_t row = 0; row < chunk->count; ++row) {
                const Value match_value = chunk->getValue(match_key_col_, row);
                if (isNullValue(match_value))
                    continue;
                auto it = source_rows.find(digestOf(match_value));
                if (it == source_rows.end())
                    continue;
                for (const auto& payload : it->second) {
                    appendOutputFromChunk(output, payload, *chunk, row);
                    if (output.count >= DataChunk::DEFAULT_CAPACITY) {
                        output.sel = SelectionVector::identity(output.count);
                        co_yield std::move(output);
                        output = makeOutput();
                    }
                }
            }
        }
        if (output.count > 0) {
            output.sel = SelectionVector::identity(output.count);
            co_yield std::move(output);
        }
        co_return;
    }

    co_await source_store->finalizeAsync();
    co_await key_store->finalizeAsync();

    match_store = std::make_shared<SpillableRowStore>(spill);
    spill_stores.push_back(match_store);
    co_await markPartitionsSpilled(match_store);

    // Process the distinct dynamic keys partition by partition. Each leaf scans
    // its keys exactly once; duplicate keys are deduplicated before probing.
    struct KeyJob {
        std::shared_ptr<SpillableRowStore> store;
        size_t partition = 0;
        int level = 0;
    };
    std::vector<KeyJob> key_jobs;
    key_jobs.reserve(kGracePartitions);
    for (size_t p = 0; p < kGracePartitions; ++p)
        key_jobs.push_back(KeyJob{key_store, p, 0});

    while (!key_jobs.empty()) {
        KeyJob job = std::move(key_jobs.back());
        key_jobs.pop_back();

        std::unordered_set<Key, RowDigestHash> keys;
        std::vector<PropertyValue> values;
        bool fits = true;
        {
            auto partition_rows = job.store->scan(job.partition);
            while (auto key_row = co_await partition_rows.next()) {
                if (!key_row || key_row->empty())
                    continue;
                const Value& key_value = (*key_row)[0];
                auto index_value = toIndexValue(key_value);
                if (!index_value)
                    continue;
                const Key digest = digestOf(key_value);
                if (keys.find(digest) != keys.end())
                    continue;
                const uint64_t needed =
                    estimateDigestBytes(digest) + kKeySetEntryOverhead + estimatePropertyValueBytes(*index_value) + 8;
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
                    fits = false;
                    break;
                }
                keys.insert(digest);
                values.push_back(std::move(*index_value));
                if (spill_state)
                    spill_state->setActual(memory.bytes());
            }
        }

        if (!fits) {
            decltype(keys)().swap(keys);
            decltype(values)().swap(values);
            resetMemory();
            if (job.level >= kMaxGraceDepth) {
                throw QueryException(QueryErrorKind::ExecutionFailed,
                                     "MemoryLimitExceeded: DynamicIndexJoin dynamic key partition still exceeds "
                                     "memory budget (skewed key or tiny budget)");
            }

            auto child = std::make_shared<SpillableRowStore>(spill);
            spill_stores.push_back(child);
            co_await markPartitionsSpilled(child);
            {
                auto partition_rows = job.store->scan(job.partition);
                while (auto key_row = co_await partition_rows.next()) {
                    if (!key_row || key_row->empty())
                        continue;
                    const Value& key_value = (*key_row)[0];
                    if (!toIndexValue(key_value))
                        continue;
                    co_await child->appendRow(partitionForDigest(digestOf(key_value), job.level + 1),
                                              std::move(*key_row));
                }
            }
            co_await child->finalizeAsync();
            job.store->release(job.partition);
            for (size_t p = 0; p < kGracePartitions; ++p)
                key_jobs.push_back(KeyJob{child, p, job.level + 1});
            continue;
        }

        if (!values.empty()) {
            index_scan_->setValues(std::make_shared<std::vector<PropertyValue>>(std::move(values)));
            ++key_scan_batches_;
            auto match_gen = index_chain_->executeChunk();
            while (auto chunk = co_await match_gen.next()) {
                if (!chunk || chunk->count == 0)
                    continue;
                for (size_t row = 0; row < chunk->count; ++row) {
                    const Value match_value = chunk->getValue(match_key_col_, row);
                    if (isNullValue(match_value))
                        continue;
                    Row match_row;
                    match_row.reserve(match_schema_.size());
                    for (size_t c = 0; c < match_schema_.size(); ++c)
                        match_row.push_back(chunk->getValue(c, row));
                    co_await match_store->appendRow(partitionForDigest(digestOf(match_value), 0), std::move(match_row));
                }
            }
            index_scan_->setValues(std::make_shared<std::vector<PropertyValue>>());
        }

        job.store->release(job.partition);
        decltype(keys)().swap(keys);
        decltype(values)().swap(values);
        resetMemory();
    }

    co_await match_store->finalizeAsync();

    // Grace-style join of source rows and match rows. Build side is the source
    // partition; probe rows stream from the match partition.
    struct JoinJob {
        std::shared_ptr<SpillableRowStore> source;
        std::shared_ptr<SpillableRowStore> match;
        size_t partition = 0;
        int level = 0;
    };
    std::vector<JoinJob> join_jobs;
    join_jobs.reserve(kGracePartitions);
    for (size_t p = 0; p < kGracePartitions; ++p)
        join_jobs.push_back(JoinJob{source_store, match_store, p, 0});

    while (!join_jobs.empty()) {
        JoinJob job = std::move(join_jobs.back());
        join_jobs.pop_back();

        std::unordered_map<Key, std::vector<std::vector<Value>>, RowDigestHash> rows;
        bool fits = true;
        {
            auto source_rows_gen = job.source->scan(job.partition);
            while (auto source_row = co_await source_rows_gen.next()) {
                if (!source_row)
                    continue;
                const Value join_value = (*source_row)[source_key_col_];
                if (isNullValue(join_value))
                    continue;
                const Key digest = digestOf(join_value);
                const uint64_t row_bytes = estimateRowBytes(*source_row);
                const auto existing = rows.find(digest);
                const bool new_key = existing == rows.end();
                const uint64_t needed = row_bytes + kSourceRowOverhead +
                                        (new_key ? estimateDigestBytes(digest) + kSourceMapKeyOverhead : 0);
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
                    fits = false;
                    break;
                }
                auto it = existing;
                if (new_key)
                    it = rows.try_emplace(digest).first;
                it->second.push_back(std::move(*source_row));
                if (spill_state)
                    spill_state->setActual(memory.bytes());
            }
        }

        if (!fits) {
            decltype(rows)().swap(rows);
            resetMemory();
            if (job.level >= kMaxGraceDepth) {
                throw QueryException(QueryErrorKind::ExecutionFailed,
                                     "MemoryLimitExceeded: DynamicIndexJoin spill partition still exceeds memory "
                                     "budget (skewed key or tiny budget)");
            }

            auto child_source = std::make_shared<SpillableRowStore>(spill);
            auto child_match = std::make_shared<SpillableRowStore>(spill);
            spill_stores.push_back(child_source);
            spill_stores.push_back(child_match);
            co_await markPartitionsSpilled(child_source);
            co_await markPartitionsSpilled(child_match);
            {
                auto source_rows_gen = job.source->scan(job.partition);
                while (auto row = co_await source_rows_gen.next()) {
                    if (!row)
                        continue;
                    const Value join_value = (*row)[source_key_col_];
                    if (isNullValue(join_value))
                        continue;
                    co_await child_source->appendRow(partitionForDigest(digestOf(join_value), job.level + 1),
                                                     std::move(*row));
                }
            }
            {
                auto match_rows = job.match->scan(job.partition);
                while (auto row = co_await match_rows.next()) {
                    if (!row)
                        continue;
                    const Value match_value = (*row)[match_key_col_];
                    if (isNullValue(match_value))
                        continue;
                    co_await child_match->appendRow(partitionForDigest(digestOf(match_value), job.level + 1),
                                                    std::move(*row));
                }
            }
            co_await child_source->finalizeAsync();
            co_await child_match->finalizeAsync();
            job.source->release(job.partition);
            job.match->release(job.partition);
            for (size_t p = 0; p < kGracePartitions; ++p)
                join_jobs.push_back(JoinJob{child_source, child_match, p, job.level + 1});
            continue;
        }

        DataChunk output = makeOutput();
        {
            auto match_rows = job.match->scan(job.partition);
            while (auto match_row = co_await match_rows.next()) {
                if (!match_row)
                    continue;
                const Value match_value = (*match_row)[match_key_col_];
                if (isNullValue(match_value))
                    continue;
                auto it = rows.find(digestOf(match_value));
                if (it == rows.end())
                    continue;
                for (const auto& payload : it->second) {
                    appendOutputFromRow(output, payload, *match_row);
                    if (output.count >= DataChunk::DEFAULT_CAPACITY) {
                        output.sel = SelectionVector::identity(output.count);
                        co_yield std::move(output);
                        output = makeOutput();
                    }
                }
            }
        }
        if (output.count > 0) {
            output.sel = SelectionVector::identity(output.count);
            co_yield std::move(output);
        }
        job.source->release(job.partition);
        job.match->release(job.partition);
        decltype(rows)().swap(rows);
        resetMemory();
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

void DynamicIndexJoinPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    (void)ctx;
    node.operator_name = "DynamicIndexJoin";
    node.details.push_back("mode=dynamic-index-key");
    node.details.push_back("sourceKey=" + source_schema_[source_key_col_]);
    node.details.push_back("indexKey=" + source_schema_[dynamic_key_col_]);
    node.details.push_back("matchKey=" + match_schema_[match_key_col_]);
    if (max_build_rows_ > 0)
        node.details.push_back("max_build_rows=" + std::to_string(max_build_rows_));
}

} // namespace compute
} // namespace eugraph
