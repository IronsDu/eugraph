#include "query/physical_plan/spill/external_sorter.hpp"

#include "common/types/query_error.hpp"
#include "query/physical_plan/spill/runtime_value_codec.hpp"
#include "query/physical_plan/spill/spill_records.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

namespace eugraph {
namespace compute {

namespace {

constexpr size_t kSortRunHeaderSize = 16;
constexpr char kSortRunMagic[4] = {'E', 'G', 'S', 'R'};

std::string makeSortRunHeader(uint32_t num_cols, uint32_t num_keys) {
    std::string header(kSortRunHeaderSize, '\0');
    std::memcpy(header.data(), kSortRunMagic, sizeof(kSortRunMagic));
    const uint32_t version = 1;
    std::memcpy(header.data() + 4, &version, sizeof(version));
    std::memcpy(header.data() + 8, &num_cols, sizeof(num_cols));
    std::memcpy(header.data() + 12, &num_keys, sizeof(num_keys));
    return header;
}

void verifySortRunHeader(std::string_view header, uint32_t expected_cols, uint32_t expected_keys) {
    if (header.size() != kSortRunHeaderSize || std::memcmp(header.data(), kSortRunMagic, sizeof(kSortRunMagic)) != 0)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: invalid sort run header");
    uint32_t version = 0;
    uint32_t num_cols = 0;
    uint32_t num_keys = 0;
    std::memcpy(&version, header.data() + 4, sizeof(version));
    std::memcpy(&num_cols, header.data() + 8, sizeof(num_cols));
    std::memcpy(&num_keys, header.data() + 12, sizeof(num_keys));
    if (version != 1 || num_cols != expected_cols || num_keys != expected_keys)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: sort run schema mismatch");
}

} // namespace

ExternalSorter::ExternalSorter(std::shared_ptr<SpillContext> spill, uint32_t num_cols, uint32_t num_keys,
                               RowComparator comparator)
    : spill_(std::move(spill)), num_cols_(num_cols), num_keys_(num_keys), comparator_(std::move(comparator)) {}

ExternalSorter::~ExternalSorter() = default;

folly::coro::Task<void> ExternalSorter::spillRun(std::vector<Row>& rows) {
    if (rows.empty())
        co_return;
    if (!spill_)
        throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: external sorter has no spill context");
    std::sort(rows.begin(), rows.end(), comparator_);

    auto file = spill_->createFile("sort-run");
    co_await spill_->append(*file, makeSortRunHeader(num_cols_, num_keys_));
    SpillRecordWriter writer(spill_, file);
    for (const auto& row : rows)
        co_await writer.append(RuntimeValueCodec::encodeRow(row));
    co_await writer.flush();
    write_bytes_ += file->size();
    runs_.push_back(std::move(file));
    std::vector<Row>().swap(rows);
}

folly::coro::AsyncGenerator<Row> ExternalSorter::mergeRuns() {
    if (runs_.empty())
        co_return;
    const size_t expected_cells = static_cast<size_t>(num_cols_) + num_keys_;
    std::vector<std::unique_ptr<SpillRecordReader>> readers;
    readers.reserve(runs_.size());
    std::vector<Row> current_rows;
    current_rows.reserve(runs_.size());
    std::vector<size_t> heap;
    heap.reserve(runs_.size());

    for (const auto& file : runs_) {
        std::string header = co_await spill_->readAt(*file, 0, kSortRunHeaderSize);
        read_bytes_ += header.size();
        verifySortRunHeader(header, num_cols_, num_keys_);
        readers.push_back(std::make_unique<SpillRecordReader>(spill_, file, kSortRunHeaderSize));
        current_rows.emplace_back();
        std::string record;
        if (co_await readers.back()->next(record)) {
            current_rows.back() = RuntimeValueCodec::decodeRow(record, expected_cells);
            heap.push_back(readers.size() - 1);
        }
    }

    auto heap_less = [&](size_t a, size_t b) { return comparator_(current_rows[b], current_rows[a]); };
    std::make_heap(heap.begin(), heap.end(), heap_less);
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), heap_less);
        const size_t run = heap.back();
        heap.pop_back();
        co_yield current_rows[run];

        std::string record;
        if (co_await readers[run]->next(record)) {
            current_rows[run] = RuntimeValueCodec::decodeRow(record, expected_cells);
            heap.push_back(run);
            std::push_heap(heap.begin(), heap.end(), heap_less);
        } else {
            current_rows[run] = Row{};
        }
    }

    for (const auto& reader : readers)
        read_bytes_ += reader->bytesRead();
}

} // namespace compute
} // namespace eugraph
