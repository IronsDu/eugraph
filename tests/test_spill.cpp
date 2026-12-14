#include <gtest/gtest.h>

#include "common/types/query_error.hpp"
#include "common/types/temporal_value.hpp"
#include "query/dataset/row.hpp"
#include "query/physical_plan/spill/runtime_value_codec.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_records.hpp"

#include <folly/coro/BlockingWait.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

using namespace eugraph;
using namespace eugraph::compute;
using folly::coro::blockingWait;

namespace {

std::filesystem::path makeTempDir(const char* name) {
    const auto dir =
        std::filesystem::temp_directory_path() / ("eugraph_spill_test_" + std::to_string(::getpid()) + "_" + name);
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
