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
    auto it = partitions_.find(partition);
    if (it == partitions_.end()) {
        auto created = std::make_unique<Partition>();
        it = partitions_.emplace(partition, std::move(created)).first;
    }
    Partition& target = *it->second;
    if (target.spilled)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: append to a spilled partition");
    target.rows.reserve(target.rows.size() + chunk.numRows());
    for (size_t r = 0; r < chunk.numRows(); ++r) {
        Row row;
        row.reserve(chunk.numColumns());
        for (size_t c = 0; c < chunk.numColumns(); ++c)
            row.push_back(chunk.getValue(c, r));
        target.rows.push_back(std::move(row));
    }
}

void SpillableRowStore::finalize() {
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
    auto file = target->file;
    const std::string header = co_await spill_->readAt(*file, 0, kRowStoreHeaderSize);
    verifyRowStoreHeader(header);
    SpillRecordReader reader(spill_, file, kRowStoreHeaderSize);
    std::string record;
    while (co_await reader.next(record))
        co_yield decodeRowRecord(record);
}

folly::coro::Task<void> SpillableRowStore::spill(size_t partition) {
    Partition* target = find(partition);
    if (!target || target->spilled)
        co_return;
    if (!spill_)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: row store has no spill context");
    target->spilled = true;
    if (target->rows.empty())
        co_return;

    auto file = spill_->createFile("row-store");
    co_await spill_->append(*file, makeRowStoreHeader());
    SpillRecordWriter writer(spill_, file);
    for (const auto& row : target->rows)
        co_await writer.append(encodeRowRecord(row));
    co_await writer.flush();
    target->file = std::move(file);
    std::vector<Row>().swap(target->rows);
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
