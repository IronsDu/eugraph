#include "query/physical_plan/spill/spillable_row_store.hpp"

#include "common/types/query_error.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/physical_plan/spill/runtime_value_codec.hpp"
#include "query/physical_plan/spill/spill_records.hpp"

#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace eugraph {
namespace compute {

namespace {

constexpr size_t kRowStoreHeaderSize = 8;
constexpr char kRowStoreMagic[4] = {'E', 'G', 'R', 'W'};

std::string makeRowStoreHeader() {
    std::string header(kRowStoreHeaderSize, '\0');
    std::memcpy(header.data(), kRowStoreMagic, sizeof(kRowStoreMagic));
    const uint32_t version = 1;
    std::memcpy(header.data() + 4, &version, sizeof(version));
    return header;
}

void verifyRowStoreHeader(std::string_view header) {
    if (header.size() != kRowStoreHeaderSize || std::memcmp(header.data(), kRowStoreMagic, sizeof(kRowStoreMagic)) != 0)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid row store header");
    uint32_t version = 0;
    std::memcpy(&version, header.data() + 4, sizeof(version));
    if (version != 1)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: unsupported row store format version");
}

std::string encodeRowRecord(const Row& row) {
    if (row.size() > std::numeric_limits<uint32_t>::max())
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: row has too many cells");
    const uint32_t cells = static_cast<uint32_t>(row.size());
    std::string record(sizeof(cells), '\0');
    std::memcpy(record.data(), &cells, sizeof(cells));
    record += RuntimeValueCodec::encodeRow(row);
    return record;
}

Row decodeRowRecord(std::string_view record) {
    if (record.size() < sizeof(uint32_t))
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: truncated row store record");
    uint32_t cells = 0;
    std::memcpy(&cells, record.data(), sizeof(cells));
    return RuntimeValueCodec::decodeRow(record.substr(sizeof(cells)), cells);
}

} // namespace

SpillableRowStore::SpillableRowStore(std::shared_ptr<SpillContext> spill) : spill_(std::move(spill)) {}

SpillableRowStore::~SpillableRowStore() = default;

SpillableRowStore::Partition& SpillableRowStore::getOrCreate(size_t partition) {
    auto it = partitions_.find(partition);
    if (it == partitions_.end()) {
        auto created = std::make_unique<Partition>();
        it = partitions_.emplace(partition, std::move(created)).first;
    }
    return *it->second;
}

SpillableRowStore::Partition* SpillableRowStore::find(size_t partition) noexcept {
    auto it = partitions_.find(partition);
    return it == partitions_.end() ? nullptr : it->second.get();
}

const SpillableRowStore::Partition* SpillableRowStore::find(size_t partition) const noexcept {
    auto it = partitions_.find(partition);
    return it == partitions_.end() ? nullptr : it->second.get();
}

void SpillableRowStore::append(size_t partition, const DataChunk& chunk) {
    if (finalized_)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: append to a finalized row store");
    Partition& target = getOrCreate(partition);
    if (target.spilled)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: use appendRow for a spilled partition");
    target.rows.reserve(target.rows.size() + chunk.numRows());
    for (size_t r = 0; r < chunk.numRows(); ++r) {
        Row row;
        row.reserve(chunk.numColumns());
        for (size_t c = 0; c < chunk.numColumns(); ++c)
            row.push_back(chunk.getValue(c, r));
        target.rows.push_back(std::move(row));
    }
}

folly::coro::Task<void> SpillableRowStore::appendRow(size_t partition, Row row) {
    if (finalized_)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: append to a finalized row store");
    Partition& target = getOrCreate(partition);
    if (!target.spilled) {
        target.rows.push_back(std::move(row));
        co_return;
    }
    if (!spill_)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: row store has no spill context");
    if (!target.file) {
        target.file = spill_->createFile("row-store");
        ++files_created_;
        write_bytes_ += kRowStoreHeaderSize;
        co_await spill_->append(*target.file, makeRowStoreHeader());
    }
    if (!target.writer)
        target.writer = std::make_unique<SpillRecordWriter>(spill_, target.file);
    std::string record = encodeRowRecord(row);
    write_bytes_ += sizeof(uint32_t) + record.size();
    co_await target.writer->append(record);
}

void SpillableRowStore::finalize() {
    finalized_ = true;
}

folly::coro::Task<void> SpillableRowStore::finalizeAsync() {
    for (auto& [partition, target] : partitions_) {
        (void)partition;
        if (target->writer) {
            co_await target->writer->flush();
            target->writer.reset();
        }
    }
    finalized_ = true;
}

folly::coro::AsyncGenerator<Row> SpillableRowStore::scan(size_t partition) {
    Partition* target = find(partition);
    if (!target)
        co_return;
    if (!target->spilled) {
        for (const auto& row : target->rows)
            co_yield row;
        co_return;
    }
    if (!target->file)
        co_return;
    if (target->writer)
        co_await target->writer->flush();
    auto file = target->file;
    const std::string header = co_await spill_->readAt(*file, 0, kRowStoreHeaderSize);
    verifyRowStoreHeader(header);
    read_bytes_ += header.size();
    SpillRecordReader reader(spill_, file, kRowStoreHeaderSize);
    std::string record;
    uint64_t counted_read = 0;
    while (co_await reader.next(record)) {
        const uint64_t now = reader.bytesRead();
        read_bytes_ += now - counted_read;
        counted_read = now;
        co_yield decodeRowRecord(record);
    }
    read_bytes_ += reader.bytesRead() - counted_read;
}

folly::coro::Task<void> SpillableRowStore::spill(size_t partition) {
    Partition& target = getOrCreate(partition);
    if (target.spilled)
        co_return;
    if (!spill_)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: row store has no spill context");
    target.spilled = true;
    if (target.rows.empty())
        co_return;

    target.file = spill_->createFile("row-store");
    ++files_created_;
    write_bytes_ += kRowStoreHeaderSize;
    co_await spill_->append(*target.file, makeRowStoreHeader());
    target.writer = std::make_unique<SpillRecordWriter>(spill_, target.file);
    for (const auto& row : target.rows) {
        std::string record = encodeRowRecord(row);
        write_bytes_ += sizeof(uint32_t) + record.size();
        co_await target.writer->append(record);
    }
    std::vector<Row>().swap(target.rows);
}

void SpillableRowStore::release(size_t partition) {
    partitions_.erase(partition);
}

bool SpillableRowStore::spilled(size_t partition) const {
    const Partition* target = find(partition);
    return target && target->spilled;
}

uint64_t SpillableRowStore::inMemoryBytes() const noexcept {
    uint64_t bytes = 0;
    for (const auto& [partition, target] : partitions_) {
        (void)partition;
        for (const auto& row : target->rows)
            bytes += estimateRowBytes(row);
    }
    return bytes;
}

} // namespace compute
} // namespace eugraph
