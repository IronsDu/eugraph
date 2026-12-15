#pragma once

#include "query/dataset/row.hpp"
#include "query/physical_plan/spill/spill_context.hpp"

#include <folly/coro/AsyncGenerator.h>
#include <folly/coro/Task.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace eugraph {
namespace compute {

/// Generic external merge sorter for spill files.
///
/// The caller owns the in-memory current run and the spill-trigger policy; this
/// class owns run files (written through RuntimeValueCodec/SpillRecordWriter)
/// and the k-way merge. Rows carry payload columns first and sort keys last.
class ExternalSorter {
public:
    using RowComparator = std::function<bool(const Row&, const Row&)>;

    ExternalSorter(std::shared_ptr<SpillContext> spill, uint32_t num_cols, uint32_t num_keys, RowComparator comparator);
    ~ExternalSorter();

    ExternalSorter(const ExternalSorter&) = delete;
    ExternalSorter& operator=(const ExternalSorter&) = delete;

    /// Sorts `rows` with the configured comparator, writes one ordered run,
    /// then clears the row vector. Empty input is a no-op.
    folly::coro::Task<void> spillRun(std::vector<Row>& rows);

    /// Lazily merges all written runs in comparator order. Intended to be
    /// consumed once and after the final spillRun().
    folly::coro::AsyncGenerator<Row> mergeRuns();

    uint64_t runCount() const noexcept {
        return runs_.size();
    }
    uint64_t writeBytes() const noexcept {
        return write_bytes_;
    }
    uint64_t readBytes() const noexcept {
        return read_bytes_;
    }

private:
    std::shared_ptr<SpillContext> spill_;
    uint32_t num_cols_ = 0;
    uint32_t num_keys_ = 0;
    RowComparator comparator_;
    std::vector<std::shared_ptr<SpillFile>> runs_;
    uint64_t write_bytes_ = 0;
    uint64_t read_bytes_ = 0;
};

} // namespace compute
} // namespace eugraph
