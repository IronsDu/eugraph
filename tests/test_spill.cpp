#include <gtest/gtest.h>

#include "common/types/query_error.hpp"
#include "common/types/temporal_value.hpp"
#include "query/dataset/row.hpp"
#include "query/dataset/row_identity.hpp"
#include "query/physical_plan/memory/memory_tracker.hpp"
#include "query/physical_plan/spill/external_sorter.hpp"
#include "query/physical_plan/spill/runtime_value_codec.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"
#include "query/physical_plan/spill/spill_records.hpp"
#include "query/physical_plan/spill/spillable_row_store.hpp"

#include <folly/coro/BlockingWait.h>

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "test_platform.hpp"

using namespace eugraph;
using namespace eugraph::compute;
using folly::coro::blockingWait;

namespace {

std::filesystem::path makeTempDir(const char* name) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("eugraph_spill_test_" + std::to_string(eugraph::test::processId()) + "_" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void expectRoundTrip(const Value& value) {
    const std::string encoded = RuntimeValueCodec::encodeValue(value);
    const Value decoded = RuntimeValueCodec::decodeValue(encoded);
    EXPECT_EQ(decoded.index(), value.index());
    EXPECT_EQ(RuntimeValueCodec::encodeValue(decoded), encoded);
}

std::vector<Row> scanStore(SpillableRowStore& store, size_t partition) {
    std::vector<Row> rows;
    blockingWait(folly::coro::co_invoke([&]() -> folly::coro::Task<void> {
        auto gen = store.scan(partition);
        while (auto row = co_await gen.next())
            rows.push_back(std::move(*row));
    }));
    return rows;
}

std::vector<Row> mergeSorter(ExternalSorter& sorter) {
    std::vector<Row> rows;
    blockingWait(folly::coro::co_invoke([&]() -> folly::coro::Task<void> {
        auto gen = sorter.mergeRuns();
        while (auto row = co_await gen.next())
            rows.push_back(std::move(*row));
    }));
    return rows;
}

} // namespace

TEST(SpillCodecTest, RoundTripsEveryRuntimeValueAlternative) {
    std::vector<Value> values;
    values.push_back(Value{});
    values.push_back(Value(true));
    values.push_back(Value(int64_t{-42}));
    values.push_back(Value(3.25));
    values.push_back(Value(std::string("hello")));
    values.push_back(Value(VertexRef{7}));
    values.push_back(Value(EdgeKey{9, 1, 2, 3}));

    auto topology = mk<PathTopology>();
    topology->vertex_ids = {1, 2};
    topology->edge_ids = {3};
    topology->edge_label_ids = {4};
    topology->edge_src_ids = {1};
    topology->edge_dst_ids = {2};
    values.push_back(Value(topology));

    auto vertex = mk<VertexValue>();
    vertex->id = 11;
    vertex->labels = LabelIdSet{1, 2};
    Properties vertex_props;
    vertex_props.emplace_back(PropertyValue(std::string("prop")));
    vertex_props.emplace_back(std::nullopt);
    vertex->properties.emplace(3, std::move(vertex_props));
    values.push_back(Value(vertex));

    auto edge = mk<EdgeValue>();
    edge->id = 13;
    edge->src_id = 1;
    edge->dst_id = 2;
    edge->label_id = 4;
    edge->properties = Properties{PropertyValue(7.5)};
    values.push_back(Value(edge));

    auto path = mk<PathValue>();
    path->elements.push_back(ValueStorage{Value(VertexRef{1})});
    path->elements.push_back(ValueStorage{Value(EdgeKey{3, 1, 2, 4})});
    values.push_back(Value(path));

    DateTimeValue date;
    date.year = 2024;
    date.month = 6;
    date.day = 15;
    date.hour = 10;
    date.minute = 20;
    date.second = 30;
    date.kind = DateTimeKind::DATETIME;
    date.tz_name = std::make_shared<const std::string>("UTC");
    values.push_back(Value(date));

    TimeValue time;
    time.hour = 10;
    time.minute = 20;
    time.kind = TimeKind::TIME;
    values.push_back(Value(time));

    DurationValue duration;
    duration.months = 1;
    duration.days = 2;
    duration.seconds = 3;
    duration.nanos = 4;
    values.push_back(Value(duration));

    auto list = mk<ListValue>();
    list->elements.push_back(ValueStorage{Value(int64_t{1})});
    list->elements.push_back(ValueStorage{Value(std::string("two"))});
    list->elements.push_back(ValueStorage{Value(VertexRef{3})});
    values.push_back(Value(list));

    auto map = mk<MapValue>();
    map->entries.emplace_back("a", ValueStorage{Value(int64_t{1})});
    map->entries.emplace_back("b", ValueStorage{Value(std::string("two"))});
    values.push_back(Value(map));

    auto bytes = mk<BytesValue>();
    bytes->data = {0, 1, 2, 255};
    values.push_back(Value(bytes));

    for (const auto& value : values)
        expectRoundTrip(value);
}

TEST(SpillCodecTest, RoundTripsRowsAndRejectsCorruptRecords) {
    auto list = mk<ListValue>();
    list->elements.push_back(ValueStorage{Value(int64_t{1})});
    list->elements.push_back(ValueStorage{Value{}});
    Row row;
    row.push_back(Value(std::string("name")));
    row.push_back(Value(int64_t{42}));
    row.push_back(Value(list));

    const std::string encoded = RuntimeValueCodec::encodeRow(row);
    const Row decoded = RuntimeValueCodec::decodeRow(encoded, row.size());
    ASSERT_EQ(decoded.size(), row.size());
    EXPECT_EQ(RuntimeValueCodec::encodeRow(decoded), encoded);

    EXPECT_THROW(RuntimeValueCodec::decodeRow(encoded.substr(0, encoded.size() - 1), row.size()), QueryException);
    EXPECT_THROW(RuntimeValueCodec::decodeRow(encoded, row.size() + 1), QueryException);
}

TEST(SpillContextTest, AppendReadQuotaAndCleanup) {
    const auto dir = makeTempDir("ctx");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 1024, &io);
        auto file = context->createFile("test");
        folly::coro::blockingWait(context->append(*file, std::string("hello")));
        EXPECT_EQ(blockingWait(context->readAt(*file, 0, 5)), "hello");
        EXPECT_EQ(file->size(), 5u);
        EXPECT_EQ(context->currentBytes(), 5u);
        EXPECT_EQ(context->totalWrittenBytes(), 5u);
        EXPECT_EQ(context->totalReadBytes(), 5u);
        EXPECT_EQ(context->filesCreated(), 1u);
        const std::string path = file->path();
        EXPECT_TRUE(std::filesystem::exists(path));
        file.reset();
        EXPECT_EQ(context->currentBytes(), 0u);
        EXPECT_FALSE(std::filesystem::exists(path));
    }
    EXPECT_TRUE(std::filesystem::is_empty(dir)) << "query spill directory must be removed";
    std::filesystem::remove_all(dir);
}

TEST(SpillContextTest, AppendAfterPartialReadPreservesExistingBytes) {
    const auto dir = makeTempDir("read-append");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 1024, &io);
        auto file = context->createFile("read-append-test");
        folly::coro::blockingWait(context->append(*file, std::string("abc")));
        EXPECT_EQ(folly::coro::blockingWait(context->readAt(*file, 0, 1)), "a");
        folly::coro::blockingWait(context->append(*file, std::string("d")));
        EXPECT_EQ(folly::coro::blockingWait(context->readAt(*file, 0, 4)), "abcd");
        EXPECT_EQ(file->size(), 4u);
        EXPECT_EQ(context->currentBytes(), 4u);
        EXPECT_EQ(context->totalWrittenBytes(), 4u);
        EXPECT_EQ(context->totalReadBytes(), 5u);
        EXPECT_EQ(std::filesystem::file_size(file->path()), file->size());
    }
    EXPECT_TRUE(std::filesystem::is_empty(dir));
    std::filesystem::remove_all(dir);
}

TEST(SpillContextTest, AppendAfterPartialReadAcrossChunkBoundary) {
    const auto dir = makeTempDir("read-append-large");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 256 * 1024, &io);
        auto file = context->createFile("read-append-large-test");
        const std::string prefix(70000, 'a');
        blockingWait(context->append(*file, prefix));
        // Read across the 64 KiB boundary and stop mid-file.
        EXPECT_EQ(blockingWait(context->readAt(*file, 65530, 100)), std::string(100, 'a'));
        const std::string suffix = "tail-after-partial-read";
        blockingWait(context->append(*file, suffix));
        const std::string full = blockingWait(context->readAt(*file, 0, static_cast<size_t>(file->size())));
        ASSERT_EQ(full.size(), prefix.size() + suffix.size());
        EXPECT_EQ(full.compare(0, prefix.size(), prefix), 0);
        EXPECT_EQ(full.substr(prefix.size()), suffix);
        EXPECT_EQ(file->size(), prefix.size() + suffix.size());
        EXPECT_EQ(context->currentBytes(), file->size());
        EXPECT_EQ(context->totalWrittenBytes(), file->size());
        EXPECT_EQ(context->totalReadBytes(), 100 + file->size());
        EXPECT_EQ(std::filesystem::file_size(file->path()), file->size());
    }
    EXPECT_TRUE(std::filesystem::is_empty(dir));
    std::filesystem::remove_all(dir);
}

TEST(SpillContextTest, InterleavedReadWriteAcrossIoWorkersPreservesFile) {
    const auto dir = makeTempDir("read-append-workers");
    {
        // Operations are interleaved and each dispatch may land on a different
        // IO worker; submissions stay sequential because SpillContext quota /
        // accounting is per-statement serial by contract.
        IoScheduler io(4);
        auto context = std::make_shared<SpillContext>(dir.string(), 256 * 1024, &io);
        auto file = context->createFile("read-append-workers-test");
        std::string expected;
        for (int i = 0; i < 64; ++i) {
            const std::string piece(1, static_cast<char>('a' + (i % 26)));
            expected += piece;
            blockingWait(context->append(*file, piece));
            if (i % 3 == 0)
                EXPECT_EQ(blockingWait(context->readAt(*file, 0, 1)), std::string(1, expected.front()));
            if (i % 7 == 0)
                EXPECT_EQ(blockingWait(context->readAt(*file, 0, static_cast<size_t>(file->size()))), expected);
        }
        EXPECT_EQ(file->size(), expected.size());
        EXPECT_EQ(context->currentBytes(), expected.size());
        EXPECT_EQ(context->totalWrittenBytes(), expected.size());
        EXPECT_EQ(std::filesystem::file_size(file->path()), file->size());
    }
    EXPECT_TRUE(std::filesystem::is_empty(dir));
    std::filesystem::remove_all(dir);
}

TEST(SpillContextTest, QuotaFailureLeavesExplicitErrorAndNoFile) {
    const auto dir = makeTempDir("quota");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 4, &io);
        auto file = context->createFile("quota-test");
        EXPECT_THROW(folly::coro::blockingWait(context->append(*file, std::string("12345"))), QueryException);
        EXPECT_EQ(context->currentBytes(), 0u);
    }
    EXPECT_TRUE(std::filesystem::is_empty(dir));
    std::filesystem::remove_all(dir);
}

TEST(SpillRecordsTest, WritesAndReadsLengthPrefixedRecords) {
    const auto dir = makeTempDir("records");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 0, &io);
        auto file = context->createFile("records");
        SpillRecordWriter writer(context, file);
        folly::coro::blockingWait(writer.append("first"));
        folly::coro::blockingWait(writer.append("second-record"));
        folly::coro::blockingWait(writer.flush());

        SpillRecordReader reader(context, file);
        std::string record;
        ASSERT_TRUE(blockingWait(reader.next(record)));
        EXPECT_EQ(record, "first");
        ASSERT_TRUE(blockingWait(reader.next(record)));
        EXPECT_EQ(record, "second-record");
        EXPECT_FALSE(blockingWait(reader.next(record)));
    }
    std::filesystem::remove_all(dir);
}

TEST(SpillMemoryManagerTest, AllocatesFairSharesAndCountsActualOnce) {
    auto query = std::make_shared<MemoryTracker>("query", 1000);
    auto manager = SpillMemoryManager::create(query.get());
    auto first = manager->createState();
    auto second = manager->createState();

    first->setRequested(800);
    second->setRequested(800);
    EXPECT_EQ(first->granted(), 500u);
    EXPECT_EQ(second->granted(), 500u);

    first->setRequested(200);
    EXPECT_EQ(first->granted(), 200u);
    EXPECT_EQ(second->granted(), 800u);

    // Actual bytes are already in the MemoryTracker. The manager must not
    // subtract them twice when computing the grant pool.
    ASSERT_TRUE(query->tryReserve(300));
    first->setActual(300);
    first->setRequested(800);
    EXPECT_EQ(first->granted(), 500u);
    EXPECT_EQ(second->granted(), 500u);

    query->release(300);
    first->setActual(0);
    second.reset();
    first->setRequested(700);
    EXPECT_EQ(first->granted(), 700u);
}

TEST(SpillMemoryManagerTest, RespectsAncestorBudgetsAndOtherQueries) {
    auto global = std::make_shared<MemoryTracker>("process", 600);
    auto query = std::make_shared<MemoryTracker>("query", 1000, global);
    auto manager = SpillMemoryManager::create(query.get());
    auto state = manager->createState();

    state->setRequested(1000);
    EXPECT_EQ(state->granted(), 600u);

    auto other_query = std::make_shared<MemoryTracker>("other-query", 1000, global);
    ASSERT_TRUE(other_query->tryReserve(200));
    state->setRequested(1000);
    EXPECT_EQ(state->granted(), 400u);

    // This query's own actual bytes are part of the ancestor usage and are
    // added back exactly once.
    ASSERT_TRUE(query->tryReserve(300));
    state->setActual(300);
    state->setRequested(1000);
    EXPECT_EQ(state->granted(), 400u);
}

TEST(ExternalSorterTest, SpillsRunsAndMergesInComparatorOrder) {
    const auto dir = makeTempDir("sorter");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 0, &io);
        ExternalSorter sorter(context, 2, 1, [](const Row& a, const Row& b) {
            return std::get<int64_t>(a[2]) < std::get<int64_t>(b[2]);
        });
        auto makeRow = [](int64_t key) {
            Row row;
            row.push_back(Value(std::string("payload")));
            row.push_back(Value(key));
            row.push_back(Value(key));
            return row;
        };

        std::vector<Row> run1{makeRow(4), makeRow(1)};
        std::vector<Row> run2{makeRow(3), makeRow(2)};
        blockingWait(sorter.spillRun(run1));
        blockingWait(sorter.spillRun(run2));
        EXPECT_TRUE(run1.empty());
        EXPECT_TRUE(run2.empty());
        EXPECT_EQ(sorter.runCount(), 2u);
        EXPECT_GT(sorter.writeBytes(), 0u);

        const auto merged = mergeSorter(sorter);
        ASSERT_EQ(merged.size(), 4u);
        for (size_t i = 0; i < merged.size(); ++i)
            EXPECT_EQ(std::get<int64_t>(merged[i][2]), static_cast<int64_t>(i + 1));
        EXPECT_GT(sorter.readBytes(), 0u);
    }
    std::filesystem::remove_all(dir);
}

TEST(SpillableRowStoreTest, AppendsScansAndSpillsPartition) {
    const auto dir = makeTempDir("rowstore");
    {
        IoScheduler io(1);
        auto context = std::make_shared<SpillContext>(dir.string(), 0, &io);
        auto store = std::make_unique<SpillableRowStore>(context);

        DataChunk chunk;
        chunk.count = 2;
        Column names = Column::flat(binder::BoundTypeKind::ANY, 2);
        names.setValue(0, Value(std::string("a")));
        names.setValue(1, Value(std::string("b")));
        Column ids = Column::flat(binder::BoundTypeKind::ANY, 2);
        ids.setValue(0, Value(int64_t{1}));
        ids.setValue(1, Value(int64_t{2}));
        chunk.columns.push_back(std::move(names));
        chunk.columns.push_back(std::move(ids));

        store->append(0, chunk);
        store->finalize();
        auto memory_rows = scanStore(*store, 0);
        ASSERT_EQ(memory_rows.size(), 2u);
        EXPECT_EQ(std::get<std::string>(memory_rows[0][0]), "a");
        EXPECT_EQ(std::get<int64_t>(memory_rows[1][1]), 2);
        EXPECT_GT(store->inMemoryBytes(), 0u);

        blockingWait(store->spill(0));
        EXPECT_TRUE(store->spilled(0));
        EXPECT_FALSE(store->spilled(1));
        EXPECT_EQ(store->inMemoryBytes(), 0u);
        auto disk_rows = scanStore(*store, 0);
        ASSERT_EQ(disk_rows.size(), memory_rows.size());
        for (size_t r = 0; r < disk_rows.size(); ++r)
            EXPECT_EQ(RuntimeValueCodec::encodeRow(disk_rows[r]), RuntimeValueCodec::encodeRow(memory_rows[r]));

        EXPECT_THROW(store->append(0, chunk), QueryException);
    }
    std::filesystem::remove_all(dir);
}

TEST(SpillCleanupTest, RemovesOnlyStaleQueryDirectories) {
    const auto dir = makeTempDir("cleanup");
    std::filesystem::create_directories(dir / "q-1" / "nested");
    std::filesystem::create_directories(dir / "q-2");
    std::filesystem::create_directories(dir / "keep");
    const auto stats = cleanupStaleSpillDirectories(dir.string());
    EXPECT_EQ(stats.removed_directories, 2u);
    EXPECT_EQ(stats.failed_entries, 0u);
    EXPECT_FALSE(std::filesystem::exists(dir / "q-1"));
    EXPECT_FALSE(std::filesystem::exists(dir / "q-2"));
    EXPECT_TRUE(std::filesystem::exists(dir / "keep"));
    EXPECT_EQ(cleanupStaleSpillDirectories((dir / "missing").string()).removed_directories, 0u);
    std::filesystem::remove_all(dir);
}

TEST(SpillDigestTest, StringDigestMatchesTypedColumnDigest) {
    eugraph::Column col = eugraph::Column::flat(eugraph::binder::BoundTypeKind::STRING, 1);
    col.setValue(0, eugraph::Value(std::string("abc")));
    uint8_t typed_is_entity = 0;
    uint8_t value_is_entity = 0;
    const uint64_t typed = eugraph::cellDigestColumn(col, 0, typed_is_entity);
    const uint64_t value = eugraph::cellDigest(eugraph::Value(std::string("abc")), value_is_entity);
    EXPECT_EQ(typed, value);
    EXPECT_EQ(typed, std::hash<std::string_view>{}("abc"));
    EXPECT_EQ(typed_is_entity, 0);
    EXPECT_EQ(value_is_entity, 0);
}
