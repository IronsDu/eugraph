#include "query/physical_plan/spill/spill_records.hpp"

#include "common/types/query_error.hpp"

#include <cstring>
#include <limits>

namespace eugraph {
namespace compute {

namespace {

constexpr size_t kWriteBufferTarget = 64 * 1024;
constexpr size_t kReadChunkBytes = 64 * 1024;
constexpr uint32_t kMaxRecordBytes = 1u << 30;

[[noreturn]] void corruptSpillRecord() {
    throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: truncated or corrupt spill record");
}

} // namespace

SpillRecordWriter::SpillRecordWriter(std::shared_ptr<SpillContext> context, std::shared_ptr<SpillFile> file)
    : context_(std::move(context)), file_(std::move(file)) {}

folly::coro::Task<void> SpillRecordWriter::append(std::string_view record) {
    if (record.size() > std::numeric_limits<uint32_t>::max())
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: spill record is too large");
    const uint32_t length = static_cast<uint32_t>(record.size());
    char prefix[4];
    std::memcpy(prefix, &length, sizeof(prefix));
    buffer_.append(prefix, sizeof(prefix));
    buffer_.append(record.data(), record.size());
    if (buffer_.size() >= kWriteBufferTarget)
        co_await flush();
}

folly::coro::Task<void> SpillRecordWriter::flush() {
    if (buffer_.empty())
        co_return;
    std::string payload = std::move(buffer_);
    buffer_.clear();
    co_await context_->append(*file_, std::move(payload));
}

SpillRecordReader::SpillRecordReader(std::shared_ptr<SpillContext> context, std::shared_ptr<SpillFile> file,
                                     uint64_t offset)
    : context_(std::move(context)), file_(std::move(file)), file_offset_(offset) {}

folly::coro::Task<bool> SpillRecordReader::refill() {
    if (eof_)
        co_return false;
    if (pos_ > 0) {
        buffer_.erase(0, pos_);
        pos_ = 0;
    }
    std::string chunk = co_await context_->readAt(*file_, file_offset_, kReadChunkBytes);
    if (chunk.empty()) {
        eof_ = true;
        co_return false;
    }
    file_offset_ += chunk.size();
    bytes_read_ += chunk.size();
    buffer_.append(chunk);
    co_return true;
}

folly::coro::Task<bool> SpillRecordReader::ensure(size_t bytes) {
    while (buffer_.size() - pos_ < bytes) {
        if (!co_await refill())
            co_return false;
    }
    co_return true;
}

folly::coro::Task<bool> SpillRecordReader::next(std::string& record) {
    if (!co_await ensure(sizeof(uint32_t))) {
        if (buffer_.size() == pos_)
            co_return false;
        corruptSpillRecord();
    }
    uint32_t length = 0;
    std::memcpy(&length, buffer_.data() + pos_, sizeof(length));
    pos_ += sizeof(length);
    if (length > kMaxRecordBytes)
        corruptSpillRecord();
    if (!co_await ensure(length))
        corruptSpillRecord();
    record.assign(buffer_.data() + pos_, length);
    pos_ += length;
    co_return true;
}

} // namespace compute
} // namespace eugraph
