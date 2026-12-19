#include <gtest/gtest.h>

#include "storage/data/sync_graph_data_store.hpp"
#include "storage/io_scheduler.hpp"
#include "storage/meta/async_graph_meta_store.hpp"
#include "storage/meta/meta_codec.hpp"
#include "storage/meta/schema_relations.hpp"
#include "storage/meta/sync_graph_meta_store.hpp"
#include "test_sync_store.hpp"

#include <filesystem>
#include <folly/coro/BlockingWait.h>
#include <fstream>

using namespace eugraph;
using namespace folly::coro;

namespace {

std::string getTestDbPath() {
    return "/tmp/eugraph_meta_test_" + std::to_string(getpid());
}

// Helper to make PropertyDef concisely
PropertyDef prop(const std::string& name, PropertyType type, bool required = false,
                 std::optional<PropertyValue> default_val = std::nullopt) {
    return PropertyDef{0, name, type, required, std::move(default_val)};
}

class MetadataServiceTest : public ::testing::Test {
protected:
    std::string db_path_;
    std::unique_ptr<test::TestSyncGraphMetaStore> sync_meta_;
    std::unique_ptr<IoScheduler> io_scheduler_;
    std::unique_ptr<AsyncGraphMetaStore> async_meta_;

    void SetUp() override {
        db_path_ = getTestDbPath();
        std::filesystem::remove_all(db_path_);
        std::filesystem::create_directories(db_path_ + "/meta");

        sync_meta_ = std::make_unique<test::TestSyncGraphMetaStore>();
        ASSERT_TRUE(sync_meta_->open(db_path_ + "/meta"));

        async_meta_ = std::make_unique<AsyncGraphMetaStore>();
        io_scheduler_ = std::make_unique<IoScheduler>(2);
        auto result = blockingWait(async_meta_->open(*sync_meta_, *io_scheduler_));
        ASSERT_TRUE(result);
    }

    void TearDown() override {
        blockingWait(async_meta_->close());
        sync_meta_->close();
        std::filesystem::remove_all(db_path_);
    }
};

} // anonymous namespace

// ==================== Label CRUD ====================

TEST_F(MetadataServiceTest, CreateAndGetLabel) {
    auto label_id = blockingWait(async_meta_->createLabel(
        "Person", {prop("name", PropertyType::STRING, true), prop("age", PropertyType::INT64, false)}));
    EXPECT_NE(label_id, INVALID_LABEL_ID);

    auto result = blockingWait(async_meta_->getLabelId("Person"));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, label_id);

    auto name = blockingWait(async_meta_->getLabelName(label_id));
    ASSERT_TRUE(name.has_value());
    EXPECT_EQ(*name, "Person");
}

// createLabel 现在是幂等的：声明（属性 + 主键）一致的重复调用返回既有 id，
// loader 每次运行都会先 createLabel，这是它的正常路径；
// 声明不一致（属性/类型/主键不同）才抛异常，见 CreateLabelConflictThrows。
TEST_F(MetadataServiceTest, CreateLabelDuplicateIsIdempotent) {
    auto id1 = blockingWait(async_meta_->createLabel("Person"));
    EXPECT_NE(id1, INVALID_LABEL_ID);

    auto id2 = blockingWait(async_meta_->createLabel("Person"));
    EXPECT_EQ(id2, id1);
}

TEST_F(MetadataServiceTest, CreateLabelConflictThrows) {
    auto id1 =
        blockingWait(async_meta_->createLabel("Person", {{0, "name", PropertyType::STRING, false, std::nullopt}}));
    EXPECT_NE(id1, INVALID_LABEL_ID);

    // 属性数量不同 → 冲突
    EXPECT_THROW(
        blockingWait(async_meta_->createLabel("Person", {{0, "name", PropertyType::STRING, false, std::nullopt},
                                                         {1, "age", PropertyType::INT64, false, std::nullopt}})),
        std::runtime_error);

    // 属性类型不同 → 冲突
    EXPECT_THROW(
        blockingWait(async_meta_->createLabel("Person", {{0, "name", PropertyType::INT64, false, std::nullopt}})),
        std::runtime_error);

    // 主键声明不同 → 冲突
    EXPECT_THROW(blockingWait(async_meta_->createLabel(
                     "Person", {{0, "name", PropertyType::STRING, false, std::nullopt}}, {"name"})),
                 std::runtime_error);
}

TEST_F(MetadataServiceTest, CreateLabelWithPrimaryKeyResolvesPropIds) {
    auto id = blockingWait(async_meta_->createLabel("User",
                                                    {{0, "tenant", PropertyType::STRING, false, std::nullopt},
                                                     {1, "uid", PropertyType::INT64, false, std::nullopt}},
                                                    {"tenant", "uid"}));
    ASSERT_NE(id, INVALID_LABEL_ID);

    auto labels = blockingWait(async_meta_->listLabels());
    const LabelDef* def = nullptr;
    for (const auto& l : labels) {
        if (l.id == id)
            def = &l;
    }
    ASSERT_NE(def, nullptr);
    // 顺序即主键元组顺序
    ASSERT_EQ(def->pk_prop_ids.size(), 2u);
    EXPECT_EQ(def->pk_prop_ids[0], 0); // tenant
    EXPECT_EQ(def->pk_prop_ids[1], 1); // uid

    // 主键引用未声明的属性 → 报错
    EXPECT_THROW(
        blockingWait(async_meta_->createLabel("Bad", {{0, "a", PropertyType::INT64, false, std::nullopt}}, {"nope"})),
        std::runtime_error);
}

TEST_F(MetadataServiceTest, GetLabelNonexistent) {
    auto result = blockingWait(async_meta_->getLabelId("Nonexistent"));
    EXPECT_FALSE(result.has_value());

    auto name = blockingWait(async_meta_->getLabelName(9999));
    EXPECT_FALSE(name.has_value());
}

TEST_F(MetadataServiceTest, GetLabelDef) {
    auto label_id = blockingWait(async_meta_->createLabel(
        "Person", {prop("name", PropertyType::STRING, true), prop("age", PropertyType::INT64, false)}));

    auto def = blockingWait(async_meta_->getLabelDef("Person"));
    ASSERT_TRUE(def.has_value());
    EXPECT_EQ(def->id, label_id);
    EXPECT_EQ(def->name, "Person");
    ASSERT_EQ(def->properties.size(), 2u);
    EXPECT_EQ(def->properties[0].id, 0);
    EXPECT_EQ(def->properties[0].name, "name");
    EXPECT_EQ(def->properties[0].type, PropertyType::STRING);
    EXPECT_TRUE(def->properties[0].required);
    EXPECT_EQ(def->properties[1].id, 1);
    EXPECT_EQ(def->properties[1].name, "age");
    EXPECT_EQ(def->properties[1].type, PropertyType::INT64);
    EXPECT_FALSE(def->properties[1].required);

    auto def_by_id = blockingWait(async_meta_->getLabelDefById(label_id));
    ASSERT_TRUE(def_by_id.has_value());
    EXPECT_EQ(def_by_id->name, "Person");
}

TEST_F(MetadataServiceTest, ListLabels) {
    blockingWait(async_meta_->createLabel("Person"));
    blockingWait(async_meta_->createLabel("City"));
    blockingWait(async_meta_->createLabel("Company"));

    auto labels = blockingWait(async_meta_->listLabels());
    EXPECT_EQ(labels.size(), 3u);

    std::set<std::string> names;
    for (const auto& l : labels)
        names.insert(l.name);
    EXPECT_TRUE(names.count("Person"));
    EXPECT_TRUE(names.count("City"));
    EXPECT_TRUE(names.count("Company"));
}

// ==================== EdgeLabel CRUD ====================

TEST_F(MetadataServiceTest, CreateAndGetEdgeLabel) {
    auto elabel_id = blockingWait(async_meta_->createEdgeLabel("KNOWS", {prop("since", PropertyType::INT64, false)}));
    EXPECT_NE(elabel_id, INVALID_EDGE_LABEL_ID);

    auto result = blockingWait(async_meta_->getEdgeLabelId("KNOWS"));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, elabel_id);

    auto name = blockingWait(async_meta_->getEdgeLabelName(elabel_id));
    ASSERT_TRUE(name.has_value());
    EXPECT_EQ(*name, "KNOWS");
}

TEST_F(MetadataServiceTest, CreateEdgeLabelDuplicateFails) {
    auto id1 = blockingWait(async_meta_->createEdgeLabel("KNOWS"));
    EXPECT_NE(id1, INVALID_EDGE_LABEL_ID);

    auto id2 = blockingWait(async_meta_->createEdgeLabel("KNOWS"));
    EXPECT_EQ(id2, INVALID_EDGE_LABEL_ID);
}

TEST_F(MetadataServiceTest, GetEdgeLabelDef) {
    auto elabel_id = blockingWait(async_meta_->createEdgeLabel(
        "KNOWS", {prop("since", PropertyType::INT64, false), prop("weight", PropertyType::DOUBLE, false)}));

    auto def = blockingWait(async_meta_->getEdgeLabelDef("KNOWS"));
    ASSERT_TRUE(def.has_value());
    EXPECT_EQ(def->id, elabel_id);
    EXPECT_EQ(def->name, "KNOWS");
    ASSERT_EQ(def->properties.size(), 2u);
    EXPECT_EQ(def->properties[0].id, 0);
    EXPECT_EQ(def->properties[0].name, "since");
    EXPECT_EQ(def->properties[1].id, 1);
    EXPECT_EQ(def->properties[1].name, "weight");

    auto def_by_id = blockingWait(async_meta_->getEdgeLabelDefById(elabel_id));
    ASSERT_TRUE(def_by_id.has_value());
    EXPECT_EQ(def_by_id->name, "KNOWS");
}

TEST_F(MetadataServiceTest, ListEdgeLabels) {
    blockingWait(async_meta_->createEdgeLabel("KNOWS"));
    blockingWait(async_meta_->createEdgeLabel("LIVES_IN"));

    auto labels = blockingWait(async_meta_->listEdgeLabels());
    EXPECT_EQ(labels.size(), 2u);
}

// ==================== ID allocation ====================

TEST_F(MetadataServiceTest, IdAllocation) {
    auto vid1 = blockingWait(async_meta_->nextVertexId());
    auto vid2 = blockingWait(async_meta_->nextVertexId());
    auto vid3 = blockingWait(async_meta_->nextVertexId());
    EXPECT_NE(vid1, vid2);
    EXPECT_NE(vid2, vid3);
    EXPECT_LT(vid1, vid2);
    EXPECT_LT(vid2, vid3);

    auto eid1 = blockingWait(async_meta_->nextEdgeId());
    auto eid2 = blockingWait(async_meta_->nextEdgeId());
    EXPECT_NE(eid1, eid2);
    EXPECT_LT(eid1, eid2);
}

TEST_F(MetadataServiceTest, IdAllocationMany) {
    std::set<VertexId> vids;
    for (int i = 0; i < 100; ++i) {
        auto vid = blockingWait(async_meta_->nextVertexId());
        EXPECT_TRUE(vids.insert(vid).second) << "Duplicate VertexId: " << vid;
    }

    std::set<EdgeId> eids;
    for (int i = 0; i < 100; ++i) {
        auto eid = blockingWait(async_meta_->nextEdgeId());
        EXPECT_TRUE(eids.insert(eid).second) << "Duplicate EdgeId: " << eid;
    }
}

// ==================== Persistence ====================

TEST_F(MetadataServiceTest, PersistenceAcrossRestart) {
    // Create some data
    auto person_id = blockingWait(async_meta_->createLabel(
        "Person", {prop("name", PropertyType::STRING, true), prop("age", PropertyType::INT64, false)}));
    auto knows_id = blockingWait(async_meta_->createEdgeLabel("KNOWS", {prop("since", PropertyType::INT64, false)}));

    // Allocate some IDs
    auto vid = blockingWait(async_meta_->nextVertexId());
    auto eid = blockingWait(async_meta_->nextEdgeId());

    // Close
    blockingWait(async_meta_->close());
    sync_meta_->close();

    // Reopen
    sync_meta_ = std::make_unique<test::TestSyncGraphMetaStore>();
    ASSERT_TRUE(sync_meta_->open(db_path_ + "/meta"));
    async_meta_ = std::make_unique<AsyncGraphMetaStore>();
    io_scheduler_ = std::make_unique<IoScheduler>(2);
    auto opened = blockingWait(async_meta_->open(*sync_meta_, *io_scheduler_));
    ASSERT_TRUE(opened);

    // Verify labels
    auto result = blockingWait(async_meta_->getLabelId("Person"));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, person_id);

    auto def = blockingWait(async_meta_->getLabelDef("Person"));
    ASSERT_TRUE(def.has_value());
    EXPECT_EQ(def->properties.size(), 2u);
    EXPECT_EQ(def->properties[0].name, "name");
    EXPECT_EQ(def->properties[1].name, "age");

    // Verify edge labels
    auto elabel = blockingWait(async_meta_->getEdgeLabelId("KNOWS"));
    ASSERT_TRUE(elabel.has_value());
    EXPECT_EQ(*elabel, knows_id);

    // Verify ID counters continued from where they left off
    auto vid2 = blockingWait(async_meta_->nextVertexId());
    EXPECT_GT(vid2, vid);
    auto eid2 = blockingWait(async_meta_->nextEdgeId());
    EXPECT_GT(eid2, eid);
}

// ==================== PropertyValue serialization ====================

TEST_F(MetadataServiceTest, PropertyDefWithDefaultValue) {
    blockingWait(async_meta_->createLabel(
        "Config", {prop("key", PropertyType::STRING, true),
                   prop("value", PropertyType::STRING, false, PropertyValue(std::string("default"))),
                   prop("count", PropertyType::INT64, false, PropertyValue(int64_t(42))),
                   prop("enabled", PropertyType::BOOL, false, PropertyValue(true)),
                   prop("score", PropertyType::DOUBLE, false, PropertyValue(3.14))}));

    auto def = blockingWait(async_meta_->getLabelDef("Config"));
    ASSERT_TRUE(def.has_value());
    ASSERT_EQ(def->properties.size(), 5u);

    // key — required, no default
    EXPECT_EQ(def->properties[0].name, "key");
    EXPECT_TRUE(def->properties[0].required);
    EXPECT_FALSE(def->properties[0].default_value.has_value());

    // value — string default
    EXPECT_EQ(def->properties[1].name, "value");
    ASSERT_TRUE(def->properties[1].default_value.has_value());
    EXPECT_EQ(std::get<std::string>(*def->properties[1].default_value), "default");

    // count — int64 default
    ASSERT_TRUE(def->properties[2].default_value.has_value());
    EXPECT_EQ(std::get<int64_t>(*def->properties[2].default_value), 42);

    // enabled — bool default
    ASSERT_TRUE(def->properties[3].default_value.has_value());
    EXPECT_EQ(std::get<bool>(*def->properties[3].default_value), true);

    // score — double default
    ASSERT_TRUE(def->properties[4].default_value.has_value());
    EXPECT_DOUBLE_EQ(std::get<double>(*def->properties[4].default_value), 3.14);
}

// ==================== MetadataCodec unit tests ====================

TEST(MetadataCodecTest, LabelDefRoundTrip) {
    LabelDef original;
    original.id = 5;
    original.name = "TestLabel";
    original.properties = {PropertyDef{1, "name", PropertyType::STRING, true, std::nullopt},
                           PropertyDef{2, "age", PropertyType::INT64, false, PropertyValue(int64_t(0))},
                           PropertyDef{3, "tags", PropertyType::STRING_ARRAY, false, std::nullopt}};

    auto encoded = MetadataCodec::encodeLabelDef(original);
    auto decoded = MetadataCodec::decodeLabelDef(encoded);

    EXPECT_EQ(decoded.id, original.id);
    EXPECT_EQ(decoded.name, original.name);
    ASSERT_EQ(decoded.properties.size(), original.properties.size());
    EXPECT_EQ(decoded.properties[0].id, 1);
    EXPECT_EQ(decoded.properties[0].name, "name");
    EXPECT_EQ(decoded.properties[0].type, PropertyType::STRING);
    EXPECT_TRUE(decoded.properties[0].required);

    EXPECT_EQ(decoded.properties[1].name, "age");
    ASSERT_TRUE(decoded.properties[1].default_value.has_value());
    EXPECT_EQ(std::get<int64_t>(*decoded.properties[1].default_value), 0);

    EXPECT_EQ(decoded.properties[2].name, "tags");
    EXPECT_EQ(decoded.properties[2].type, PropertyType::STRING_ARRAY);
}

TEST(MetadataCodecTest, EdgeLabelDefRoundTrip) {
    EdgeLabelDef original;
    original.id = 10;
    original.name = "FOLLOWS";
    original.directed = true;
    original.properties = {PropertyDef{1, "since", PropertyType::INT64, false, std::nullopt}};

    auto encoded = MetadataCodec::encodeEdgeLabelDef(original);
    auto decoded = MetadataCodec::decodeEdgeLabelDef(encoded);

    EXPECT_EQ(decoded.id, original.id);
    EXPECT_EQ(decoded.name, original.name);
    EXPECT_TRUE(decoded.directed);
    ASSERT_EQ(decoded.properties.size(), 1u);
    EXPECT_EQ(decoded.properties[0].name, "since");
}

TEST(MetadataCodecTest, NextIdsRoundTrip) {
    auto encoded = MetadataCodec::encodeNextIds(100, 200, 5, 3, 7);
    VertexId vid;
    EdgeId eid;
    LabelId lid;
    EdgeLabelId elid;
    uint32_t index_id = 0;
    MetadataCodec::decodeNextIds(encoded, vid, eid, lid, elid, index_id);
    EXPECT_EQ(vid, 100u);
    EXPECT_EQ(eid, 200u);
    EXPECT_EQ(lid, 5u);
    EXPECT_EQ(elid, 3u);
    EXPECT_EQ(index_id, 7u);
}

TEST(MetadataCodecTest, PropertyValueAllTypes) {
    auto testRoundTrip = [](const PropertyValue& original) {
        std::string buf;
        MetadataCodec::encodePropertyValue(buf, original);
        size_t offset = 0;
        auto decoded = MetadataCodec::decodePropertyValue(buf, offset);
        EXPECT_EQ(original.index(), decoded.index()) << "Type tag mismatch";
    };

    testRoundTrip(PropertyValue(std::monostate{}));
    testRoundTrip(PropertyValue(false));
    testRoundTrip(PropertyValue(true));
    testRoundTrip(PropertyValue(int64_t(12345)));
    testRoundTrip(PropertyValue(int64_t(-98765)));
    testRoundTrip(PropertyValue(3.14159));
    testRoundTrip(PropertyValue(std::string("hello world")));
    testRoundTrip(PropertyValue(std::vector<int64_t>{1, 2, 3}));
    testRoundTrip(PropertyValue(std::vector<double>{1.1, 2.2}));
    testRoundTrip(PropertyValue(std::vector<std::string>{"a", "bb", "ccc"}));
}

// ==================== Persistence failure ====================

namespace {

/// 所有元数据写入都失败的 store（读取为空）⇒ createLabel 必须失败且不得更新内存 schema。
class FailingMetaStore final : public ISyncGraphMetaStore {
public:
    bool metadataPut(std::string_view, std::string_view) override {
        return false;
    }
    std::optional<std::string> metadataGet(std::string_view) override {
        return std::nullopt;
    }
    bool metadataDel(std::string_view) override {
        return false;
    }
    void metadataScan(std::string_view, folly::FunctionRef<bool(std::string_view, std::string_view)>) override {}
};

} // namespace

TEST(MetadataPersistenceTest, CreateLabelFailsWhenMetadataWriteFails) {
    FailingMetaStore store;
    IoScheduler io(2);
    AsyncGraphMetaStore meta;
    ASSERT_TRUE(blockingWait(meta.open(store, io)));

    EXPECT_THROW(blockingWait(meta.createLabel("Person")), std::runtime_error);
    EXPECT_FALSE(blockingWait(meta.getLabelId("Person")).has_value()) << "持久化失败后不得把 label 留在内存 schema 中";

    blockingWait(meta.close());
}

// ==================== Optional schema-relations sidecar ====================

namespace {

std::shared_ptr<GraphSchema> makeRelationsTestSchema() {
    auto schema = std::make_shared<GraphSchema>();
    for (auto [id, name] : std::vector<std::pair<LabelId, std::string>>{
             {LabelId{2}, "Post"}, {LabelId{7}, "Comment"}, {LabelId{10}, "Message"}, {LabelId{5}, "Person"}}) {
        LabelDef def;
        def.id = id;
        def.name = name;
        schema->labels[id] = def;
        schema->label_name_to_id[name] = id;
    }
    EdgeLabelDef edge;
    edge.id = EdgeLabelId{2};
    edge.name = "HAS_CREATOR";
    schema->edge_labels[EdgeLabelId{2}] = edge;
    schema->edge_label_name_to_id["HAS_CREATOR"] = EdgeLabelId{2};
    return schema;
}

std::string writeRelationsFile(const std::string& body) {
    const auto path = "/tmp/eugraph_schema_relations_" + std::to_string(getpid()) + ".json";
    std::ofstream out(path);
    out << body;
    return path;
}

} // namespace

TEST(SchemaRelationsTest, WrongVersionIsRejected) {
    auto schema = makeRelationsTestSchema();
    const auto path = writeRelationsFile(R"({"version": 2})");
    auto result = loadSchemaRelationsFile(path, *schema);
    std::filesystem::remove(path);
    EXPECT_FALSE(result.loaded);
}

TEST(SchemaRelationsTest, LoadsPropertyRangeStatistics) {
    auto schema = makeRelationsTestSchema();
    const auto path = writeRelationsFile(R"({
      "version": 1,
      "property_stats": [
        {"label": "Post", "property": "creationDate", "min": 100, "max": 200},
        {"label": "Post", "property": "creationDate", "min": 50, "max": 150}
      ],
      "edge_property_stats": [
        {"label": "HAS_CREATOR", "property": "weight", "min": 1.5, "max": 2.5}
      ]
    })");
    auto result = loadSchemaRelationsFile(path, *schema);
    std::filesystem::remove(path);
    ASSERT_TRUE(result.loaded) << result.error;
    EXPECT_EQ(result.property_relations, 2u);
    const auto& vertex_ranges = schema->vertex_property_ranges[LabelId{2}];
    auto range = vertex_ranges.find("creationDate");
    ASSERT_NE(range, vertex_ranges.end());
    EXPECT_TRUE(range->second.valid);
    EXPECT_DOUBLE_EQ(range->second.min_value, 50.0);
    EXPECT_DOUBLE_EQ(range->second.max_value, 200.0);
    const auto& edge_ranges = schema->edge_property_ranges[EdgeLabelId{2}];
    auto edge_range = edge_ranges.find("weight");
    ASSERT_NE(edge_range, edge_ranges.end());
    EXPECT_DOUBLE_EQ(edge_range->second.min_value, 1.5);
}

TEST(SchemaRelationsTest, InvalidPropertyRangeRejectsFile) {
    auto schema = makeRelationsTestSchema();
    const auto path = writeRelationsFile(R"({
      "version": 1,
      "property_stats": [{"label": "Post", "property": "creationDate", "min": 10, "max": 1}]
    })");
    auto result = loadSchemaRelationsFile(path, *schema);
    std::filesystem::remove(path);
    EXPECT_FALSE(result.loaded);
    EXPECT_TRUE(schema->vertex_property_ranges.empty());
}
