#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/dataset/row.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_records.hpp"

#include <folly/coro/AsyncGenerator.h>
#include <folly/coro/Task.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace compute {

/// Partitioned row storage for spillable operators.
///
/// Partitions first accumulate materialized rows in memory; spill(partition)
/// writes one partition to a statement-private file and releases its in-memory
/// rows. scan(partition) serves either representation. Append-after-spill is
/// rejected: callers finalize a build phase before scanning and spilling.
class SpillableRowStore {
public:
    explicit SpillableRowStore(std::shared_ptr<SpillContext> spill);
    ~SpillableRowStore();

    SpillableRowStore(const SpillableRowStore&) = delete;
    SpillableRowStore& operator=(const SpillableRowStore&) = delete;

    void append(size_t partition, const DataChunk& chunk);
    /// Row-oriented append for streaming partition routing. Once a partition
    /// is spilled, further rows are written directly to its file instead of
    /// accumulating in memory.
    folly::coro::Task<void> appendRow(size_t partition, Row row);
    void finalize();
    /// Flush all spilled partition writers and close the store to appends.
    folly::coro::Task<void> finalizeAsync();
    folly::coro::AsyncGenerator<Row> scan(size_t partition);
    folly::coro::Task<void> spill(size_t partition);
    /// Drop one partition's in-memory rows/file immediately.
    void release(size_t partition);
    bool spilled(size_t partition) const;

    uint64_t inMemoryBytes() const noexcept;
    uint64_t filesCreated() const noexcept {
        return files_created_;
    }
    uint64_t writeBytes() const noexcept {
        return write_bytes_;
    }
    uint64_t readBytes() const noexcept {
        return read_bytes_;
    }

private:
    struct Partition {
        std::vector<Row> rows;
        std::shared_ptr<SpillFile> file;
        std::unique_ptr<SpillRecordWriter> writer;
        bool spilled = false;
    };

    Partition& getOrCreate(size_t partition);
    Partition* find(size_t partition) noexcept;
    const Partition* find(size_t partition) const noexcept;

    std::shared_ptr<SpillContext> spill_;
    std::unordered_map<size_t, std::unique_ptr<Partition>> partitions_;
    bool finalized_ = false;
    uint64_t files_created_ = 0;
    uint64_t write_bytes_ = 0;
    uint64_t read_bytes_ = 0;
};

} // namespace compute
} // namespace eugraph
