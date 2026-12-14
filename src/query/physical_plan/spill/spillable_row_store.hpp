#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/dataset/row.hpp"
#include "query/physical_plan/spill/spill_context.hpp"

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
    void finalize();
    folly::coro::AsyncGenerator<Row> scan(size_t partition);
    folly::coro::Task<void> spill(size_t partition);
    bool spilled(size_t partition) const;

    uint64_t inMemoryBytes() const noexcept;

private:
    struct Partition {
        std::vector<Row> rows;
        std::shared_ptr<SpillFile> file;
        bool spilled = false;
    };

    Partition* find(size_t partition) noexcept;
    const Partition* find(size_t partition) const noexcept;

    std::shared_ptr<SpillContext> spill_;
    std::unordered_map<size_t, std::unique_ptr<Partition>> partitions_;
    bool finalized_ = false;
};

} // namespace compute
} // namespace eugraph
