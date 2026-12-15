#pragma once

#include "query/physical_plan/spill/spill_context.hpp"

#include <folly/coro/Task.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace eugraph {
namespace compute {

/// Length-prefixed record writer over a SpillFile. Records are buffered until
/// ~64 KiB before an asynchronous append.
class SpillRecordWriter {
public:
    SpillRecordWriter(std::shared_ptr<SpillContext> context, std::shared_ptr<SpillFile> file);

    folly::coro::Task<void> append(std::string_view record);
    folly::coro::Task<void> flush();

private:
    std::shared_ptr<SpillContext> context_;
    std::shared_ptr<SpillFile> file_;
    std::string buffer_;
};

/// Streaming reader for length-prefixed records in a SpillFile.
class SpillRecordReader {
public:
    SpillRecordReader(std::shared_ptr<SpillContext> context, std::shared_ptr<SpillFile> file, uint64_t offset = 0);

    /// Reads the next record. Returns false only on a clean end of file;
    /// truncated/corrupt records throw QueryException(ExecutionFailed, ...).
    folly::coro::Task<bool> next(std::string& record);

    uint64_t bytesRead() const noexcept {
        return bytes_read_;
    }

private:
    folly::coro::Task<bool> ensure(size_t bytes);
    folly::coro::Task<bool> refill();

    std::shared_ptr<SpillContext> context_;
    std::shared_ptr<SpillFile> file_;
    std::string buffer_;
    size_t pos_ = 0;
    uint64_t file_offset_ = 0;
    uint64_t bytes_read_ = 0;
    bool eof_ = false;
};

} // namespace compute
} // namespace eugraph
