#include <gtest/gtest.h>

#include "common/config/env_vars.hpp"
#include "storage/data/sync_graph_data_store.hpp"
#include "storage/wt_table_ops_test_hooks.hpp"
#include "test_sync_store.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace eugraph;

namespace {
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        const char* old = std::getenv(name);
        if (old != nullptr) {
            had_old_ = true;
            old_ = old;
        }
        setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (had_old_)
            setenv(name_.c_str(), old_.c_str(), 1);
        else
            unsetenv(name_.c_str());
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};
} // namespace

class WTGraphStoreTest : public ::testing::Test {
protected:
    std::string db_path_;
    std::unique_ptr<test::TestSyncGraphDataStore> store_;

    void SetUp() override {
        db_path_ = "/tmp/eugraph_wt_graph_test_" + std::to_string(::getpid()) + "_" +
                   ::testing::UnitTest::GetInstance()->current_test_info()->name();
        store_ = makeStore();
        ASSERT_TRUE(store_->open(db_path_));

        // Pre-create commonly used labels and edge labels
        ASSERT_TRUE(store_->createLabel(1));
        ASSERT_TRUE(store_->createLabel(2));
        ASSERT_TRUE(store_->createLabel(10));
        ASSERT_TRUE(store_->createLabel(11));
        ASSERT_TRUE(store_->createEdgeLabel(1));
        ASSERT_TRUE(store_->createEdgeLabel(2));
    }

    void TearDown() override {
        wt_table_hooks::clear();
        store_.reset();
        std::filesystem::remove_all(db_path_);
    }

    /// Default: no adjacency cache (production configuration). Derived fixtures
    /// override this to exercise the COMPLETE/OVERFLOW paths.
    virtual std::unique_ptr<test::TestSyncGraphDataStore> makeStore() {
        return std::make_unique<test::TestSyncGraphDataStore>();
    }

    static Properties makeProps(std::initializer_list<std::pair<uint16_t, PropertyValue>> items) {
        Properties props;
        for (auto& [id, val] : items) {
            if (id >= props.size())
                props.resize(id + 1);
            props[id] = val;
        }
        return props;
    }

    std::reference_wrapper<GraphSession> writeTxn() {
        auto txn = store_->beginTransaction();
        EXPECT_TRUE(txn.get().active());
        return txn;
    }

    void commit(std::reference_wrapper<GraphSession> txn) {
        EXPECT_TRUE(store_->commitTransaction(txn));
    }
};

/// Same fixture, but with a two-edge COMPLETE adjacency cache. Used to cover
/// the N>0 code paths that production keeps disabled (N=0).
class WTGraphStoreAdjCacheTest : public WTGraphStoreTest {
protected:
    std::unique_ptr<test::TestSyncGraphDataStore> makeStore() override {
        return std::make_unique<test::TestSyncGraphDataStore>(2);
    }
};

TEST_F(WTGraphStoreTest, CoalesceDataBatchMatchesSeparateCalls) {
    auto txn = writeTxn();
    ASSERT_TRUE(
        store_->insertVertex(txn.get(), 700,
                             std::vector<std::pair<LabelId, Properties>>{
                                 {1, makeProps({{0, PropertyValue(int64_t{7})}, {1, PropertyValue(std::string("x"))}})},
                                 {2, makeProps({{0, PropertyValue(int64_t{9})}})}}));
    ASSERT_TRUE(store_->insertVertex(
        txn.get(), 701,
        std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, PropertyValue(int64_t{11})}})}}));
    commit(txn);

    GraphSession& session = store_->autoSession().get();
    std::vector<VertexId> vids{701, 700, 999};
    std::vector<std::pair<LabelId, uint16_t>> candidates{{1, 0}, {2, 0}, {1, 1}};
    auto combined = store_->getVertexCoalesceDataBatch(session, vids, candidates);
    auto values = store_->getVertexCoalescePropertiesBatch(session, vids, candidates);
    auto labels = store_->getVertexLabelsBatch(session, vids);
    ASSERT_EQ(combined.size(), vids.size());
    for (size_t i = 0; i < vids.size(); ++i) {
        ASSERT_EQ(combined[i].values.size(), values[i].size()) << "values differ at " << i;
        for (size_t k = 0; k < values[i].size(); ++k) {
            EXPECT_EQ(combined[i].values[k].index(), values[i][k].index()) << "value kind differs at " << i << "," << k;
            if (std::holds_alternative<int64_t>(values[i][k])) {
                EXPECT_EQ(std::get<int64_t>(combined[i].values[k]), std::get<int64_t>(values[i][k]));
            } else if (std::holds_alternative<std::string>(values[i][k])) {
                EXPECT_EQ(std::get<std::string>(combined[i].values[k]), std::get<std::string>(values[i][k]));
            }
        }
        EXPECT_EQ(combined[i].labels, labels[i]) << "labels differ at " << i;
    }
    ASSERT_EQ(combined[1].labels.count(1), 1u);
    ASSERT_EQ(combined[1].labels.count(2), 1u);
    EXPECT_TRUE(combined[2].labels.empty());
}

// ==================== DDL ====================

TEST_F(WTGraphStoreTest, CreateAndDropLabel) {
    LabelId label_id = 100;
    ASSERT_TRUE(store_->createLabel(label_id));

    // Insert a vertex with this label
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, 1000, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}}));
    commit(txn);

    // Verify vertex is visible
    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), label_id), 1u);

    // Drop the label
    ASSERT_TRUE(store_->dropLabel(label_id));

    // Verify vertex scan returns empty (table dropped)
    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), label_id), 0u);

    // Re-create label should work
    ASSERT_TRUE(store_->createLabel(label_id));
    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), label_id), 0u);
}

TEST_F(WTGraphStoreTest, CreateAndDropEdgeLabel) {
    EdgeLabelId elabel_id = 100;
    ASSERT_TRUE(store_->createEdgeLabel(elabel_id));

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, 2000, 1, 2, elabel_id, Properties{}));
    commit(txn);

    // Drop the edge label
    ASSERT_TRUE(store_->dropEdgeLabel(elabel_id));

    // Edge properties and type index should be gone
    auto props = store_->getEdgeProperties(store_->autoSession(), elabel_id, 2000);
    EXPECT_FALSE(props.has_value());
}

TEST_F(WTGraphStoreTest, InsertEdgeAdjacencyWtErrorSticksToSession) {
    EdgeLabelId elabel_id = 100;
    ASSERT_TRUE(store_->createEdgeLabel(elabel_id));
    auto txn = writeTxn();

    int remaining = 1;
    wt_table_hooks::install([&](std::string_view table, std::string_view operation) {
        if (operation == "put" && table == TABLE_EDGE_INDEX && remaining-- > 0)
            return WT_ROLLBACK;
        return 0;
    });
    EXPECT_FALSE(store_->insertEdge(txn.get(), 2000, 1, 2, elabel_id, Properties{}));
    EXPECT_TRUE(txn.get().transaction_failed()) << "adjacency 写入的 WT_ROLLBACK 必须粘到 GraphSession";
    EXPECT_EQ(txn.get().error().error_class(), TxnErrorClass::Rollback);
    EXPECT_EQ(txn.get().error().outcome().wt_error, WT_ROLLBACK);

    const auto out = txn.get().commit();
    EXPECT_FALSE(out.committed());
    EXPECT_EQ(out.wt_error, WT_ROLLBACK);
    EXPECT_EQ(out.error_class, TxnErrorClass::Rollback);
    EXPECT_TRUE(out.retryable_on_new_session());
    store_->rollbackTransaction(txn);
    wt_table_hooks::clear();
}

TEST_F(WTGraphStoreTest, DeleteEdgeAdjacencyWtErrorSticksToSession) {
    EdgeLabelId elabel_id = 100;
    ASSERT_TRUE(store_->createEdgeLabel(elabel_id));
    auto setup = writeTxn();
    ASSERT_TRUE(store_->insertEdge(setup.get(), 2000, 1, 2, elabel_id, Properties{}));
    ASSERT_TRUE(store_->commitTransaction(setup));

    auto txn = writeTxn();
    int remaining = 1;
    wt_table_hooks::install([&](std::string_view table, std::string_view operation) {
        if (operation == "delete" && table == TABLE_EDGE_INDEX && remaining-- > 0)
            return WT_ROLLBACK;
        return 0;
    });
    EXPECT_FALSE(store_->deleteEdge(txn.get(), 2000, elabel_id, 1, 2)) << "adjacency 删除失败不得被吞掉";
    EXPECT_TRUE(txn.get().transaction_failed()) << "adjacency 删除的 WT_ROLLBACK 必须粘到 GraphSession";
    EXPECT_EQ(txn.get().error().error_class(), TxnErrorClass::Rollback);
    EXPECT_EQ(txn.get().error().outcome().wt_error, WT_ROLLBACK);

    const auto out = txn.get().commit();
    EXPECT_FALSE(out.committed());
    EXPECT_EQ(out.wt_error, WT_ROLLBACK);
    EXPECT_EQ(out.error_class, TxnErrorClass::Rollback);
    store_->rollbackTransaction(txn);
    wt_table_hooks::clear();

    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1, Direction::OUT, std::nullopt), 1u)
        << "失败事务不得留下部分删除";
}

TEST_F(WTGraphStoreTest, InsertFailsWithoutLabelCreation) {
    // Try to insert a vertex with a label that was never created
    auto txn = writeTxn();
    bool result = store_->insertVertex(txn, 9999, std::vector<std::pair<LabelId, Properties>>{{200, Properties{}}});
    // Should fail because table doesn't exist
    EXPECT_FALSE(result);
    store_->rollbackTransaction(txn);
}

TEST_F(WTGraphStoreTest, DropLabelDoesNotAffectOtherLabels) {
    auto txn = writeTxn();
    auto props1 = makeProps({{0, std::string("under_label_1")}});
    auto props2 = makeProps({{0, std::string("under_label_2")}});

    ASSERT_TRUE(store_->insertVertex(txn, 500, std::vector<std::pair<LabelId, Properties>>{{1, props1}, {2, props2}}));
    commit(txn);

    // Drop label 1
    ASSERT_TRUE(store_->dropLabel(1));

    // Vertex properties under label 2 should still be accessible
    auto result = store_->getVertexProperties(store_->autoSession(), 500, 2);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE((*result)[0].has_value());
    EXPECT_EQ(std::get<std::string>((*result)[0].value()), "under_label_2");

    // Vertex properties under label 1 should be gone
    auto result1 = store_->getVertexProperties(store_->autoSession(), 500, 1);
    EXPECT_FALSE(result1.has_value());
}

TEST_F(WTGraphStoreTest, DropLabelTombstoneFiltering) {
    auto txn = writeTxn();
    auto props = makeProps({{0, std::string("test")}});
    ASSERT_TRUE(store_->insertVertex(txn, 600, std::vector<std::pair<LabelId, Properties>>{{1, props}}));
    commit(txn);

    // Drop label 1 (drops the per-label tables)
    ASSERT_TRUE(store_->dropLabel(1));

    // In the new architecture, getVertexLabels returns raw labels from the
    // label_fwd table. Tombstone filtering is handled by the async layer
    // via GraphSchema, not by the sync data store.
    // After dropping label 1, the label_fwd entry may still exist but
    // per-label property tables are gone.
    auto props_result = store_->getVertexProperties(store_->autoSession(), 600, 1);
    EXPECT_FALSE(props_result.has_value());
}

// ==================== Vertex CRUD ====================

TEST_F(WTGraphStoreTest, InsertAndGetVertex) {
    LabelId label_id = 1;
    VertexId vid = 100;
    auto props = makeProps({{0, std::string("Alice")}, {1, int64_t(30)}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, props}}));
    commit(txn);

    auto result = store_->getVertexProperties(store_->autoSession(), vid, label_id);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 2u);
    ASSERT_TRUE((*result)[0].has_value());
    EXPECT_EQ(std::get<std::string>((*result)[0].value()), "Alice");
    ASSERT_TRUE((*result)[1].has_value());
    EXPECT_EQ(std::get<int64_t>((*result)[1].value()), 30);
}

TEST_F(WTGraphStoreTest, DeleteVertex) {
    LabelId label_id = 1;
    VertexId vid = 200;
    auto props = makeProps({{0, std::string("Bob")}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, props}}));
    commit(txn);

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->deleteVertex(txn2, vid));
    commit(txn2);

    auto result = store_->getVertexProperties(store_->autoSession(), vid, label_id);
    EXPECT_FALSE(result.has_value());
}

TEST_F(WTGraphStoreTest, ScanVerticesByLabel) {
    LabelId label_id = 10;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, 500, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}}));
    ASSERT_TRUE(store_->insertVertex(txn, 501, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}}));
    ASSERT_TRUE(store_->insertVertex(txn, 502, std::vector<std::pair<LabelId, Properties>>{{11, Properties{}}}));
    commit(txn);

    std::vector<VertexId> found;
    store_->scanVerticesByLabel(store_->autoSession(), label_id, [&](VertexId v) {
        found.push_back(v);
        return true;
    });

    EXPECT_EQ(found.size(), 2u);
    EXPECT_NE(std::find(found.begin(), found.end(), 500), found.end());
    EXPECT_NE(std::find(found.begin(), found.end(), 501), found.end());
}

// ==================== Edge CRUD ====================

TEST_F(WTGraphStoreTest, InsertAndGetEdge) {
    EdgeLabelId label_id = 1;
    EdgeId eid = 1000;
    auto props = makeProps({{0, int64_t(2020)}, {1, 0.8}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, eid, 1, 2, label_id, props));
    commit(txn);

    auto result = store_->getEdgeProperties(store_->autoSession(), label_id, eid);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 2u);
    ASSERT_TRUE((*result)[0].has_value());
    EXPECT_EQ(std::get<int64_t>((*result)[0].value()), 2020);
    ASSERT_TRUE((*result)[1].has_value());
    EXPECT_DOUBLE_EQ(std::get<double>((*result)[1].value()), 0.8);
}

TEST_F(WTGraphStoreTest, ScanOutEdges) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 100, 1, 2, label_id, Properties{});
    store_->insertEdge(txn, 101, 1, 3, label_id, Properties{});
    commit(txn);

    std::vector<EdgeId> found;
    store_->scanEdges(store_->autoSession(), 1, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                          found.push_back(e.edge_id);
                          return true;
                      });

    EXPECT_EQ(found.size(), 2u);
}

// ==================== Vertex Properties ====================

TEST_F(WTGraphStoreTest, DeleteVertexWithLabels) {
    LabelId label_id = 1;
    VertexId vid = 201;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}}));
    commit(txn);

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->deleteVertex(txn2, vid));
    commit(txn2);

    std::vector<VertexId> found;
    store_->scanVerticesByLabel(store_->autoSession(), label_id, [&](VertexId v) {
        found.push_back(v);
        return true;
    });
    EXPECT_TRUE(found.empty());
}

TEST_F(WTGraphStoreTest, PutAndGetVertexProperty) {
    VertexId vid = 300;
    LabelId label_id = 1;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}}));
    ASSERT_TRUE(store_->putVertexProperty(txn, vid, label_id, 0, std::string("Charlie")));
    commit(txn);

    auto val = store_->getVertexProperty(store_->autoSession(), vid, label_id, 0);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(std::get<std::string>(*val), "Charlie");
}

TEST_F(WTGraphStoreTest, DeleteVertexProperty) {
    VertexId vid = 301;
    LabelId label_id = 1;
    auto props = makeProps({{0, std::string("Dave")}, {1, int64_t(25)}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, props}}));
    commit(txn);

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->deleteVertexProperty(txn2, vid, label_id, 0));
    commit(txn2);

    auto deleted = store_->getVertexProperty(store_->autoSession(), vid, label_id, 0);
    EXPECT_FALSE(deleted.has_value());

    auto remaining = store_->getVertexProperty(store_->autoSession(), vid, label_id, 1);
    ASSERT_TRUE(remaining.has_value());
    EXPECT_EQ(std::get<int64_t>(*remaining), 25);
}

TEST_F(WTGraphStoreTest, UpdateVertexProperty) {
    VertexId vid = 302;
    LabelId label_id = 1;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->putVertexProperty(txn, vid, label_id, 0, int64_t(10)));
    ASSERT_TRUE(store_->putVertexProperty(txn, vid, label_id, 0, int64_t(20)));
    commit(txn);

    auto val = store_->getVertexProperty(store_->autoSession(), vid, label_id, 0);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(std::get<int64_t>(*val), 20);
}

TEST_F(WTGraphStoreTest, MultiLabelProperties) {
    VertexId vid = 303;
    LabelId label1 = 1, label2 = 2;
    auto props1 = makeProps({{0, std::string("Alice")}});
    auto props2 = makeProps({{0, int64_t(999)}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid,
                                     std::vector<std::pair<LabelId, Properties>>{{label1, props1}, {label2, props2}}));
    commit(txn);

    auto r1 = store_->getVertexProperties(store_->autoSession(), vid, label1);
    ASSERT_TRUE(r1.has_value());
    ASSERT_TRUE((*r1)[0].has_value());
    EXPECT_EQ(std::get<std::string>((*r1)[0].value()), "Alice");

    auto r2 = store_->getVertexProperties(store_->autoSession(), vid, label2);
    ASSERT_TRUE(r2.has_value());
    ASSERT_TRUE((*r2)[0].has_value());
    EXPECT_EQ(std::get<int64_t>((*r2)[0].value()), 999);
}

TEST_F(WTGraphStoreTest, InsertVertexWithoutLabels) {
    VertexId vid = 199;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, {}));
    commit(txn);

    // No labels
    auto labels = store_->getVertexLabels(store_->autoSession(), vid);
    EXPECT_TRUE(labels.empty());

    // No properties
    auto props = store_->getVertexProperties(store_->autoSession(), vid, 1);
    EXPECT_FALSE(props.has_value());

    // Can add label afterwards
    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->addVertexLabel(txn2, vid, 1));
    ASSERT_TRUE(store_->putVertexProperty(txn2, vid, 1, 0, std::string("late_prop")));
    commit(txn2);

    labels = store_->getVertexLabels(store_->autoSession(), vid);
    EXPECT_EQ(labels.size(), 1u);
    EXPECT_TRUE(labels.contains(1));

    auto val = store_->getVertexProperty(store_->autoSession(), vid, 1, 0);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(std::get<std::string>(*val), "late_prop");
}

TEST_F(WTGraphStoreTest, PutVertexProperties) {
    VertexId vid = 310;
    LabelId label_id = 1;

    // Insert with label but no properties
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}}));
    // Batch-set properties
    auto props = makeProps({{0, std::string("Eve")}, {1, int64_t(28)}, {2, 3.14}});
    ASSERT_TRUE(store_->putVertexProperties(txn, vid, label_id, props));
    commit(txn);

    auto result = store_->getVertexProperties(store_->autoSession(), vid, label_id);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 3u);
    ASSERT_TRUE((*result)[0].has_value());
    EXPECT_EQ(std::get<std::string>((*result)[0].value()), "Eve");
    ASSERT_TRUE((*result)[1].has_value());
    EXPECT_EQ(std::get<int64_t>((*result)[1].value()), 28);
    ASSERT_TRUE((*result)[2].has_value());
    EXPECT_DOUBLE_EQ(std::get<double>((*result)[2].value()), 3.14);
}

TEST_F(WTGraphStoreTest, PutVertexPropertiesOverwrite) {
    VertexId vid = 311;
    LabelId label_id = 1;
    auto orig = makeProps({{0, std::string("old_name")}, {1, int64_t(10)}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{label_id, orig}}));
    // Overwrite with new values
    auto updated = makeProps({{0, std::string("new_name")}, {1, int64_t(99)}});
    ASSERT_TRUE(store_->putVertexProperties(txn, vid, label_id, updated));
    commit(txn);

    auto result = store_->getVertexProperties(store_->autoSession(), vid, label_id);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE((*result)[0].has_value());
    EXPECT_EQ(std::get<std::string>((*result)[0].value()), "new_name");
    ASSERT_TRUE((*result)[1].has_value());
    EXPECT_EQ(std::get<int64_t>((*result)[1].value()), 99);
}

// ==================== Vertex Labels ====================

TEST_F(WTGraphStoreTest, GetVertexLabels) {
    VertexId vid = 400;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}, {2, Properties{}}}));
    commit(txn);

    auto labels = store_->getVertexLabels(store_->autoSession(), vid);
    EXPECT_EQ(labels.size(), 2u);
    EXPECT_TRUE(labels.contains(1));
    EXPECT_TRUE(labels.contains(2));
}

TEST_F(WTGraphStoreTest, AddVertexLabel) {
    VertexId vid = 401;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    ASSERT_TRUE(store_->addVertexLabel(txn, vid, 2));
    commit(txn);

    auto labels = store_->getVertexLabels(store_->autoSession(), vid);
    EXPECT_EQ(labels.size(), 2u);
    EXPECT_TRUE(labels.contains(2));
}

TEST_F(WTGraphStoreTest, RemoveVertexLabel) {
    VertexId vid = 402;
    LabelId label1 = 1, label2 = 2;
    auto props1 = makeProps({{0, std::string("under_label1")}});
    auto props2 = makeProps({{0, int64_t(42)}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(txn, vid,
                                     std::vector<std::pair<LabelId, Properties>>{{label1, props1}, {label2, props2}}));
    commit(txn);

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->removeVertexLabel(txn2, vid, label1));
    commit(txn2);

    auto labels = store_->getVertexLabels(store_->autoSession(), vid);
    EXPECT_EQ(labels.size(), 1u);
    EXPECT_TRUE(labels.contains(label2));

    auto r1 = store_->getVertexProperties(store_->autoSession(), vid, label1);
    EXPECT_FALSE(r1.has_value());

    auto r2 = store_->getVertexProperties(store_->autoSession(), vid, label2);
    ASSERT_TRUE(r2.has_value());
    ASSERT_TRUE((*r2)[0].has_value());
    EXPECT_EQ(std::get<int64_t>((*r2)[0].value()), 42);
}

// ==================== Edge CRUD ====================

TEST_F(WTGraphStoreTest, DeleteEdge) {
    EdgeLabelId label_id = 1;
    EdgeId eid = 1001;
    auto props = makeProps({{0, int64_t(2021)}});

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, eid, 1, 2, label_id, props));
    commit(txn);

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->deleteEdge(txn2, eid, label_id, 1, 2));
    commit(txn2);

    auto result = store_->getEdgeProperties(store_->autoSession(), label_id, eid);
    EXPECT_FALSE(result.has_value());

    std::vector<EdgeId> found;
    store_->scanEdges(store_->autoSession(), 1, Direction::OUT, label_id,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                          found.push_back(e.edge_id);
                          return true;
                      });
    EXPECT_TRUE(found.empty());
}

TEST_F(WTGraphStoreTest, EdgePropertyCRUD) {
    EdgeLabelId label_id = 1;
    EdgeId eid = 1002;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, eid, 1, 2, label_id, Properties{}));
    ASSERT_TRUE(store_->putEdgeProperty(txn, label_id, eid, 0, std::string("active")));
    commit(txn);

    auto val = store_->getEdgeProperty(store_->autoSession(), label_id, eid, 0);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(std::get<std::string>(*val), "active");

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->deleteEdgeProperty(txn2, label_id, eid, 0));
    commit(txn2);

    auto deleted = store_->getEdgeProperty(store_->autoSession(), label_id, eid, 0);
    EXPECT_FALSE(deleted.has_value());
}

TEST_F(WTGraphStoreTest, EdgePropertyBatchPreservesOrderForSortedProbes) {
    constexpr EdgeLabelId label_id = 1;
    constexpr uint16_t prop_id = 0;
    auto txn = writeTxn();
    for (EdgeId i = 0; i < 80; ++i) {
        const EdgeId eid = 10000 + i;
        ASSERT_TRUE(store_->insertEdge(txn.get(), eid, 1, 2, label_id, Properties{}));
        ASSERT_TRUE(store_->putEdgeProperty(txn.get(), label_id, eid, prop_id, static_cast<int64_t>(i) * 3));
    }
    commit(txn);

    // Descending ids plus a missing id and a duplicate: the batch impl probes
    // in sorted order but must return values in the caller's order.
    std::vector<EdgeId> ids;
    for (EdgeId i = 80; i > 0; --i)
        ids.push_back(10000 + i - 1);
    ids.push_back(424242);    // missing
    ids.push_back(10000 + 7); // duplicate

    auto batch = store_->getEdgePropertyBatch(store_->autoSession(), label_id, ids, prop_id);
    ASSERT_EQ(batch.size(), ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
        auto expected = store_->getEdgeProperty(store_->autoSession(), label_id, ids[i], prop_id);
        ASSERT_EQ(batch[i].has_value(), expected.has_value()) << "index " << i;
        if (expected)
            EXPECT_EQ(*batch[i], *expected) << "index " << i;
    }

    // Small batches keep the original (unsorted) fast path.
    std::vector<EdgeId> small = {10000 + 79, 424242, 10000 + 1};
    auto small_batch = store_->getEdgePropertyBatch(store_->autoSession(), label_id, small, prop_id);
    ASSERT_EQ(small_batch.size(), small.size());
    EXPECT_EQ(std::get<int64_t>(*small_batch[0]), 79 * 3);
    EXPECT_FALSE(small_batch[1].has_value());
    EXPECT_EQ(std::get<int64_t>(*small_batch[2]), 1 * 3);
}

// ==================== Edge Traversal ====================

TEST_F(WTGraphStoreTest, ScanInEdges) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 200, 1, 5, label_id, Properties{});
    store_->insertEdge(txn, 201, 2, 5, label_id, Properties{});
    commit(txn);

    std::vector<EdgeId> found;
    store_->scanEdges(store_->autoSession(), 5, Direction::IN, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                          found.push_back(e.edge_id);
                          return true;
                      });

    EXPECT_EQ(found.size(), 2u);
    EXPECT_NE(std::find(found.begin(), found.end(), 200), found.end());
    EXPECT_NE(std::find(found.begin(), found.end(), 201), found.end());
}

TEST_F(WTGraphStoreTest, ScanEdgesWithLabelFilter) {
    auto txn = writeTxn();
    store_->insertEdge(txn, 300, 1, 2, 1, Properties{}); // label 1
    store_->insertEdge(txn, 301, 1, 3, 2, Properties{}); // label 2
    commit(txn);

    std::vector<EdgeId> found;
    store_->scanEdges(store_->autoSession(), 1, Direction::OUT, 1, [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
        found.push_back(e.edge_id);
        return true;
    });

    EXPECT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0], 300);
}

TEST_F(WTGraphStoreTest, MultipleEdgesSamePair) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 400, 1, 2, label_id, Properties{});
    store_->insertEdge(txn, 401, 1, 2, label_id, Properties{});
    store_->insertEdge(txn, 402, 1, 2, label_id, Properties{});
    commit(txn);

    std::vector<EdgeId> found;
    store_->scanEdges(store_->autoSession(), 1, Direction::OUT, label_id,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                          found.push_back(e.edge_id);
                          return true;
                      });

    EXPECT_EQ(found.size(), 3u);
}

// ==================== Statistics ====================

TEST_F(WTGraphStoreTest, CountVerticesByLabel) {
    // Create extra labels needed for this test
    ASSERT_TRUE(store_->createLabel(20));
    ASSERT_TRUE(store_->createLabel(21));

    LabelId label_id = 20;

    auto txn = writeTxn();
    store_->insertVertex(txn, 600, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}});
    store_->insertVertex(txn, 601, std::vector<std::pair<LabelId, Properties>>{{label_id, Properties{}}});
    store_->insertVertex(txn, 602, std::vector<std::pair<LabelId, Properties>>{{21, Properties{}}});
    commit(txn);

    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), label_id), 2u);
    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), 21), 1u);
    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), 99), 0u);
}

TEST_F(WTGraphStoreTest, CountDegree) {
    auto txn = writeTxn();
    store_->insertEdge(txn, 500, 1, 2, 1, Properties{});
    store_->insertEdge(txn, 501, 1, 3, 1, Properties{});
    store_->insertEdge(txn, 502, 1, 4, 2, Properties{});
    commit(txn);

    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1, Direction::OUT, std::nullopt), 3u);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1, Direction::OUT, 1), 2u);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 2, Direction::IN, std::nullopt), 1u);
}

// ==================== Edge Type Index Scan ====================

TEST_F(WTGraphStoreTest, ScanEdgesByType) {
    EdgeLabelId label1 = 1, label2 = 2;

    auto txn = writeTxn();
    store_->insertEdge(txn, 700, 1, 2, label1, Properties{});
    store_->insertEdge(txn, 701, 3, 4, label1, Properties{});
    store_->insertEdge(txn, 702, 5, 6, label2, Properties{});
    commit(txn);

    std::vector<EdgeId> found;
    store_->scanEdgesByType(store_->autoSession(), label1, std::nullopt, std::nullopt,
                            [&](const ISyncGraphDataStore::EdgeTypeIndexEntry& e) {
                                found.push_back(e.edge_id);
                                return true;
                            });

    EXPECT_EQ(found.size(), 2u);
    EXPECT_NE(std::find(found.begin(), found.end(), 700), found.end());
    EXPECT_NE(std::find(found.begin(), found.end(), 701), found.end());
}

TEST_F(WTGraphStoreTest, ScanEdgesByTypeWithSrcFilter) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 800, 10, 20, label_id, Properties{});
    store_->insertEdge(txn, 801, 10, 30, label_id, Properties{});
    store_->insertEdge(txn, 802, 40, 50, label_id, Properties{});
    commit(txn);

    std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry> found;
    store_->scanEdgesByType(store_->autoSession(), label_id, VertexId(10), std::nullopt,
                            [&](const ISyncGraphDataStore::EdgeTypeIndexEntry& e) {
                                found.push_back(e);
                                return true;
                            });

    EXPECT_EQ(found.size(), 2u);
    for (auto& e : found) {
        EXPECT_EQ(e.src_vertex_id, 10u);
    }
}

TEST_F(WTGraphStoreTest, ScanEdgesByTypeWithSrcDstFilter) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 900, 10, 20, label_id, Properties{});
    store_->insertEdge(txn, 901, 10, 20, label_id, Properties{});
    store_->insertEdge(txn, 902, 10, 30, label_id, Properties{});
    commit(txn);

    std::vector<EdgeId> found;
    store_->scanEdgesByType(store_->autoSession(), label_id, VertexId(10), VertexId(20),
                            [&](const ISyncGraphDataStore::EdgeTypeIndexEntry& e) {
                                found.push_back(e.edge_id);
                                return true;
                            });

    EXPECT_EQ(found.size(), 2u);
    EXPECT_NE(std::find(found.begin(), found.end(), 900), found.end());
    EXPECT_NE(std::find(found.begin(), found.end(), 901), found.end());
}

TEST_F(WTGraphStoreTest, ScanEdgesByTypeAfterDelete) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 950, 1, 2, label_id, Properties{});
    commit(txn);

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->deleteEdge(txn2, 950, label_id, 1, 2));
    commit(txn2);

    std::vector<EdgeId> found;
    store_->scanEdgesByType(store_->autoSession(), label_id, std::nullopt, std::nullopt,
                            [&](const ISyncGraphDataStore::EdgeTypeIndexEntry& e) {
                                found.push_back(e.edge_id);
                                return true;
                            });
    EXPECT_TRUE(found.empty());
}

TEST_F(WTGraphStoreTest, ScanEdgesByTypeReturnsEntryInfo) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 960, 10, 20, label_id, Properties{});
    commit(txn);

    std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry> found;
    store_->scanEdgesByType(store_->autoSession(), label_id, std::nullopt, std::nullopt,
                            [&](const ISyncGraphDataStore::EdgeTypeIndexEntry& e) {
                                found.push_back(e);
                                return true;
                            });

    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].src_vertex_id, 10u);
    EXPECT_EQ(found[0].dst_vertex_id, 20u);
    EXPECT_EQ(found[0].edge_id, 960u);
}

TEST_F(WTGraphStoreTest, ParallelEdgesAreDistinguishedByEdgeId) {
    constexpr EdgeLabelId label_id = 1;
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, 970, 10, 20, label_id, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 971, 10, 20, label_id, Properties{}));
    commit(txn);

    std::vector<ISyncGraphDataStore::EdgeIndexEntry> entries;
    store_->scanEdges(store_->autoSession(), 10, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                          entries.push_back(e);
                          return true;
                      });
    ASSERT_EQ(entries.size(), 2u);
    std::set<EdgeId> ids;
    for (const auto& e : entries) {
        EXPECT_EQ(e.neighbor_id, 20u);
        EXPECT_EQ(e.edge_label_id, label_id);
        ids.insert(e.edge_id);
    }
    EXPECT_EQ(ids, (std::set<EdgeId>{970, 971}));
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 10, Direction::OUT, std::nullopt), 2u);
}

TEST_F(WTGraphStoreTest, ScanEdgesReturnsNeighborInfo) {
    EdgeLabelId label_id = 1;

    auto txn = writeTxn();
    store_->insertEdge(txn, 600, 10, 20, label_id, Properties{});
    commit(txn);

    std::vector<ISyncGraphDataStore::EdgeIndexEntry> entries;
    store_->scanEdges(store_->autoSession(), 10, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                          entries.push_back(e);
                          return true;
                      });

    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].neighbor_id, 20u);
    EXPECT_EQ(entries[0].edge_label_id, label_id);
    EXPECT_EQ(entries[0].edge_id, 600u);
}

// ==================== Transaction ====================

TEST_F(WTGraphStoreTest, TxnRollback) {
    VertexId vid = 701;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("rollback_test")}})}}));
    ASSERT_TRUE(store_->rollbackTransaction(txn));

    auto val = store_->getVertexProperty(store_->autoSession(), vid, 1, 0);
    EXPECT_FALSE(val.has_value());
}

TEST_F(WTGraphStoreTest, TxnCommit) {
    VertexId vid = 700;

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("txn_test")}})}}));
    commit(txn);

    auto val = store_->getVertexProperty(store_->autoSession(), vid, 1, 0);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(std::get<std::string>(*val), "txn_test");
}

// ★ 失败可见性链路：scan cursor 打开失败 ⇒ 粘到会话 ⇒ commit 被拒绝 ✓
TEST_F(WTGraphStoreTest, ScanCursorOpenFailureIsVisibleAndBlocksCommit) {
    auto txn = writeTxn();
    EXPECT_EQ(store_->createVertexScanCursor(txn, /*label_id=*/999), nullptr);
    EXPECT_TRUE(txn.get().transaction_failed()) << "打开失败必须粘到事务 ✓";
    EXPECT_FALSE(store_->commitTransaction(txn)) << "失败后绝不允许提交 ✓";
}

// ★ 回归：批量前缀扫描在「下一个 vid 的 key」处必须正常结束（ret==0），不得误判为错误 ✓
TEST_F(WTGraphStoreTest, BatchVertexLabelsStopsCleanlyAtNextVertex) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 800, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}, {2, Properties{}}}));
    ASSERT_TRUE(store_->insertVertex(txn, 801, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    commit(txn);

    auto labels = store_->getVertexLabelsBatch(store_->autoSession(), {800, 801});
    ASSERT_EQ(labels.size(), 2u);
    EXPECT_EQ(labels[0].size(), 2u) << "跨 vid 边界不得误判失败";
    EXPECT_EQ(labels[1].size(), 1u);
}

TEST_F(WTGraphStoreTest, MatchVertexLabelsBatchMatchesFullFetch) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 820, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}, {2, Properties{}}}));
    ASSERT_TRUE(store_->insertVertex(txn, 821, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    ASSERT_TRUE(store_->insertVertex(txn, 822, {}));
    commit(txn);

    GraphSession& session = store_->autoSession().get();
    std::vector<VertexId> vids{820, 821, 822, 999, 821};
    auto labels = store_->getVertexLabelsBatch(session, vids);
    auto expect_matches = [&](const std::vector<LabelId>& required, const std::vector<uint8_t>& got) {
        ASSERT_EQ(got.size(), vids.size());
        for (size_t i = 0; i < vids.size(); ++i) {
            bool all = true;
            for (LabelId need : required)
                if (labels[i].find(need) == labels[i].end())
                    all = false;
            EXPECT_EQ(got[i] != 0, all) << "vid=" << vids[i] << " index=" << i;
        }
    };

    {
        ScopedEnv path(config::kEnvLabelMembershipPath, "label_fwd");
        expect_matches({1}, store_->matchVertexLabelsBatch(session, vids, {1}));
        expect_matches({2}, store_->matchVertexLabelsBatch(session, vids, {2}));
        expect_matches({1, 2}, store_->matchVertexLabelsBatch(session, vids, {1, 2}));
        expect_matches({10}, store_->matchVertexLabelsBatch(session, vids, {10}));
        auto all = store_->matchVertexLabelsBatch(session, vids, {});
        ASSERT_EQ(all.size(), vids.size());
        for (uint8_t match : all)
            EXPECT_EQ(match, 1);
    }
    {
        ScopedEnv path(config::kEnvLabelMembershipPath, "summary");
        expect_matches({1}, store_->matchVertexLabelsBatch(session, vids, {1}));
        expect_matches({2}, store_->matchVertexLabelsBatch(session, vids, {2}));
        expect_matches({1, 2}, store_->matchVertexLabelsBatch(session, vids, {1, 2}));
        expect_matches({10}, store_->matchVertexLabelsBatch(session, vids, {10}));
    }

    // Label changes are visible to the membership probe via label_fwd, exactly
    // like the full fetch. Recompute the ground truth after each commit.
    auto add = writeTxn();
    ASSERT_TRUE(store_->addVertexLabel(add, 821, 10));
    commit(add);
    labels = store_->getVertexLabelsBatch(session, vids);
    {
        ScopedEnv path(config::kEnvLabelMembershipPath, "label_fwd");
        expect_matches({1, 10}, store_->matchVertexLabelsBatch(session, vids, {1, 10}));
    }
    auto remove = writeTxn();
    ASSERT_TRUE(store_->removeVertexLabel(remove, 821, 10));
    commit(remove);
    labels = store_->getVertexLabelsBatch(session, vids);
    {
        ScopedEnv path(config::kEnvLabelMembershipPath, "label_fwd");
        expect_matches({1, 10}, store_->matchVertexLabelsBatch(session, vids, {1, 10}));
    }
}

// ★ 回归：批量属性前缀扫描同上 ✓
TEST_F(WTGraphStoreTest, BatchVertexPropertiesStopsCleanlyAtNextVertex) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 810,
        std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("a")}, {1, std::string("b")}})}}));
    ASSERT_TRUE(store_->insertVertex(
        txn, 811, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("c")}})}}));
    commit(txn);

    auto props = store_->getVertexPropertiesBatch(store_->autoSession(), 1, {810, 811});
    ASSERT_EQ(props.size(), 2u);
    ASSERT_TRUE(props[0].has_value());
    EXPECT_EQ(props[0]->size(), 2u);
    ASSERT_TRUE(props[1].has_value());
    ASSERT_TRUE((*props[1])[0].has_value());
    EXPECT_EQ(std::get<std::string>((*props[1])[0].value()), "c");
}

TEST_F(WTGraphStoreTest, TxnVisibility) {
    VertexId vid = 702;
    ASSERT_TRUE(store_->putVertexProperty(store_->autoSession(), vid, 1, 0, std::string("no_txn")));

    auto val = store_->getVertexProperty(store_->autoSession(), vid, 1, 0);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(std::get<std::string>(*val), "no_txn");
}
// ==================== vertex_data / scan API coverage ====================

TEST_F(WTGraphStoreTest, DropLabelRemovesVertexDataRecords) {
    constexpr LabelId label_id = 30;
    ASSERT_TRUE(store_->createLabel(label_id));

    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 900, std::vector<std::pair<LabelId, Properties>>{{label_id, makeProps({{0, std::string("gone")}})}}));
    commit(txn);

    ASSERT_TRUE(store_->dropLabel(label_id));
    ASSERT_TRUE(store_->createLabel(label_id));

    // Both the label record and the per-label property records in vertex_data
    // must be gone; dropping only label_fwd would leave them readable.
    auto labels = store_->getVertexLabels(store_->autoSession(), 900);
    EXPECT_FALSE(labels.contains(label_id));
    EXPECT_FALSE(store_->getVertexProperty(store_->autoSession(), 900, label_id, 0).has_value());
    EXPECT_FALSE(store_->getVertexProperties(store_->autoSession(), 900, label_id).has_value());
    EXPECT_EQ(store_->countVerticesByLabel(store_->autoSession(), label_id), 0u);
}

TEST_F(WTGraphStoreTest, DropEdgeLabelRemovesAdjacencyEntries) {
    constexpr EdgeLabelId edge_label = 30;
    ASSERT_TRUE(store_->createEdgeLabel(edge_label));

    auto txn = writeTxn();
    for (VertexId vid : {910u, 911u, 912u}) {
        ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    }
    // 10000/10002 are the dropped label; 10001 stays and must remain visible.
    ASSERT_TRUE(store_->insertEdge(txn, 10000, 910, 911, edge_label, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 10001, 910, 912, 1, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 10002, 911, 910, edge_label, Properties{}));
    commit(txn);

    auto scan = [&](VertexId vid, Direction dir) {
        std::vector<EdgeId> ids;
        store_->scanEdges(store_->autoSession(), vid, dir, std::nullopt,
                          [&](const ISyncGraphDataStore::EdgeIndexEntry& e) {
                              ids.push_back(e.edge_id);
                              return true;
                          });
        return ids;
    };

    ASSERT_TRUE(store_->dropEdgeLabel(edge_label));

    // The drop must delete edge_index rows, not just the per-label etype/eprop tables.
    auto out_910 = scan(910, Direction::OUT);
    ASSERT_EQ(out_910.size(), 1u);
    EXPECT_EQ(out_910[0], 10001u);
    EXPECT_TRUE(scan(911, Direction::IN).empty());
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 910, Direction::OUT, std::nullopt), 1u);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 911, Direction::OUT, std::nullopt), 0u);

    // Re-creating the label must not resurrect the old adjacency entries.
    ASSERT_TRUE(store_->createEdgeLabel(edge_label));
    EXPECT_EQ(scan(910, Direction::OUT).size(), 1u);
    size_t type_edges = 0;
    store_->scanEdgesByType(store_->autoSession(), edge_label, std::nullopt, std::nullopt,
                            [&](const ISyncGraphDataStore::EdgeTypeIndexEntry&) {
                                ++type_edges;
                                return true;
                            });
    EXPECT_EQ(type_edges, 0u);
}

TEST_F(WTGraphStoreTest, DeleteVertexClearsAllVertexDataRecords) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 920, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("old")}})}}));
    ASSERT_TRUE(store_->addVertexLabel(txn, 920, 2));
    ASSERT_TRUE(store_->putVertexProperty(txn, 920, 2, 0, std::string("old2")));
    commit(txn);

    auto del_txn = writeTxn();
    ASSERT_TRUE(store_->deleteVertex(del_txn, 920));
    commit(del_txn);

    auto reinsert_txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        reinsert_txn, 920, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("new")}})}}));
    commit(reinsert_txn);

    auto labels = store_->getVertexLabels(store_->autoSession(), 920);
    EXPECT_TRUE(labels.contains(1));
    EXPECT_FALSE(labels.contains(2)) << "deleted vertex's second label record survived";
    auto p1 = store_->getVertexProperty(store_->autoSession(), 920, 1, 0);
    ASSERT_TRUE(p1.has_value());
    EXPECT_EQ(std::get<std::string>(*p1), "new");
    EXPECT_FALSE(store_->getVertexProperty(store_->autoSession(), 920, 2, 0).has_value())
        << "deleted vertex's property record survived";
}

TEST_F(WTGraphStoreTest, CoalescePropertiesBatchAcrossLabels) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 930,
        std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("A")}, {1, int64_t(42)}})},
                                                    {2, makeProps({{0, std::string("B")}})}}));
    ASSERT_TRUE(store_->insertVertex(
        txn, 931, std::vector<std::pair<LabelId, Properties>>{{2, makeProps({{0, std::string("C")}})}}));
    commit(txn);

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}, {2, 0}, {1, 1}, {2, 1}};
    // Deliberately unsorted: the batch may probe vertex_data in id order, but the
    // result vector must stay aligned with the caller's input order.
    auto out = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {931, 999, 930}, candidates);
    ASSERT_EQ(out.size(), 3u);
    ASSERT_EQ(out[0].size(), 1u);
    EXPECT_EQ(std::get<std::string>(out[0][0]), "C");
    EXPECT_TRUE(out[1].empty());
    ASSERT_EQ(out[2].size(), 3u);
    EXPECT_EQ(std::get<std::string>(out[2][0]), "A");
    EXPECT_EQ(std::get<std::string>(out[2][1]), "B");
    EXPECT_EQ(std::get<int64_t>(out[2][2]), 42);

    auto empty_candidates = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {930}, {});
    ASSERT_EQ(empty_candidates.size(), 1u);
    EXPECT_TRUE(empty_candidates[0].empty());
    auto empty_vids = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {}, candidates);
    EXPECT_TRUE(empty_vids.empty());
}

TEST_F(WTGraphStoreTest, SameTransactionInsertThenPropertyInvalidatesSummary) {
    auto txn = writeTxn();
    // insertVertex writes a summary containing the vertex's label (even with
    // no properties), before the same transaction adds a property.
    ASSERT_TRUE(store_->insertVertex(txn, 945, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    ASSERT_TRUE(store_->putVertexProperty(txn.get(), 945, 1, 0, PropertyValue(int64_t(77))));
    commit(txn);

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}};
    auto after = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {945}, candidates);
    ASSERT_EQ(after.size(), 1u);
    ASSERT_EQ(after[0].size(), 1u);
    EXPECT_EQ(std::get<int64_t>(after[0][0]), 77);
}

TEST_F(WTGraphStoreTest, SummaryIsInvalidatedByPropertyUpdate) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 940,
        std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("A")}, {1, int64_t(1)}})},
                                                    {2, makeProps({{0, std::string("B")}})}}));
    commit(txn);

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}, {2, 0}, {1, 1}};
    auto before = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {940}, candidates);
    ASSERT_EQ(before.size(), 1u);
    ASSERT_EQ(before[0].size(), 3u);
    EXPECT_EQ(std::get<std::string>(before[0][0]), "A");

    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->putVertexProperty(txn2, 940, 1, 0, PropertyValue(std::string("A2"))));
    commit(txn2);

    // The summary must be gone; the canonical row is the source of truth.
    auto after = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {940}, candidates);
    ASSERT_EQ(after.size(), 1u);
    ASSERT_EQ(after[0].size(), 3u);
    EXPECT_EQ(std::get<std::string>(after[0][0]), "A2");

    auto labels = store_->getVertexLabelsBatch(store_->autoSession(), {940});
    ASSERT_EQ(labels.size(), 1u);
    EXPECT_TRUE(labels[0].contains(1));
    EXPECT_TRUE(labels[0].contains(2));
}

TEST_F(WTGraphStoreTest, ConcurrentDifferentPropertyWritesDoNotConflict) {
    auto setup = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        setup, 941, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, int64_t(1)}, {1, int64_t(2)}})}}));
    commit(setup);

    // Both transactions invalidate the same vertex summary through an
    // independent autocommit delete, then write different canonical property
    // keys.  They must not turn the disposable summary row into a user-visible
    // write conflict.
    auto t1 = writeTxn();
    auto t2 = writeTxn();
    ASSERT_TRUE(store_->putVertexProperty(t1.get(), 941, 1, 0, PropertyValue(int64_t(10))));
    ASSERT_TRUE(store_->putVertexProperty(t2.get(), 941, 1, 1, PropertyValue(int64_t(20))));

    EXPECT_TRUE(store_->commitTransaction(t1));
    EXPECT_TRUE(store_->commitTransaction(t2));

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}, {1, 1}};
    auto after = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {941}, candidates);
    ASSERT_EQ(after.size(), 1u);
    ASSERT_EQ(after[0].size(), 2u);
    EXPECT_EQ(std::get<int64_t>(after[0][0]), 10);
    EXPECT_EQ(std::get<int64_t>(after[0][1]), 20);
}

TEST_F(WTGraphStoreTest, SummaryInvalidationOnPropertyWriteRollbackIsSafe) {
    auto setup = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        setup, 943, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, int64_t(1)}, {1, int64_t(2)}})}}));
    commit(setup);

    auto txn = writeTxn();
    ASSERT_TRUE(store_->putVertexProperty(txn.get(), 943, 1, 0, PropertyValue(int64_t(99))));
    store_->rollbackTransaction(txn);

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}, {1, 1}};
    auto after = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {943}, candidates);
    ASSERT_EQ(after.size(), 1u);
    ASSERT_EQ(after[0].size(), 2u);
    EXPECT_EQ(std::get<int64_t>(after[0][0]), 1); // canonical old value
    EXPECT_EQ(std::get<int64_t>(after[0][1]), 2);
}

TEST_F(WTGraphStoreTest, RepeatedPropertyWriteWithoutSummarySucceeds) {
    auto setup = writeTxn();
    ASSERT_TRUE(store_->insertVertex(setup, 944,
                                     std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, int64_t(1)}})}}));
    commit(setup);

    for (int i = 0; i < 3; ++i) {
        auto txn = writeTxn();
        ASSERT_TRUE(store_->putVertexProperty(txn.get(), 944, 1, 0, PropertyValue(int64_t(10 + i))));
        commit(txn);
    }

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}};
    auto after = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {944}, candidates);
    ASSERT_EQ(after.size(), 1u);
    ASSERT_EQ(after[0].size(), 1u);
    EXPECT_EQ(std::get<int64_t>(after[0][0]), 12);
}

TEST_F(WTGraphStoreTest, SummaryTreatsLaterDeclaredPropertyAsNull) {
    // Models "label definition grows after data exists": the vertex was
    // inserted with property 0 only; property 1 is declared later and has no
    // value on this vertex.  The summary (written at insert) has no entry for
    // property 1, which must read as NULL - the same as the canonical rows.
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 942, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("A")}})}}));
    commit(txn);

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}, {1, 1}};
    auto before = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {942}, candidates);
    ASSERT_EQ(before.size(), 1u);
    ASSERT_EQ(before[0].size(), 1u) << "not-yet-set property must not materialize";
    EXPECT_EQ(std::get<std::string>(before[0][0]), "A");

    // Populating the newly declared property must invalidate the summary, so
    // the next probe sees both values.
    auto txn2 = writeTxn();
    ASSERT_TRUE(store_->putVertexProperty(txn2, 942, 1, 1, PropertyValue(int64_t(7))));
    commit(txn2);

    auto after = store_->getVertexCoalescePropertiesBatch(store_->autoSession(), {942}, candidates);
    ASSERT_EQ(after.size(), 1u);
    ASSERT_EQ(after[0].size(), 2u);
    EXPECT_EQ(std::get<std::string>(after[0][0]), "A");
    EXPECT_EQ(std::get<int64_t>(after[0][1]), 7);
}

TEST_F(WTGraphStoreTest, SummaryIsInvalidatedByDropLabel) {
    auto txn = writeTxn();
    ASSERT_TRUE(
        store_->insertVertex(txn, 941,
                             std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("A")}})},
                                                                         {2, makeProps({{0, std::string("B")}})}}));
    commit(txn);

    const std::vector<std::pair<LabelId, uint16_t>> candidates = {{1, 0}, {2, 0}};
    auto before = store_->getVertexCoalesceDataBatch(store_->autoSession(), {941}, candidates);
    ASSERT_EQ(before.size(), 1u);
    ASSERT_EQ(before[0].values.size(), 2u);
    EXPECT_TRUE(before[0].labels.contains(2));

    ASSERT_TRUE(store_->dropLabel(2));

    // DROP LABEL bypasses the per-vertex mutators; the cached summary must not
    // resurrect the dropped label or its property.
    auto after = store_->getVertexCoalesceDataBatch(store_->autoSession(), {941}, candidates);
    ASSERT_EQ(after.size(), 1u);
    EXPECT_FALSE(after[0].labels.contains(2));
    ASSERT_EQ(after[0].values.size(), 1u) << "dropped label's property came back from the summary";
    EXPECT_EQ(std::get<std::string>(after[0].values[0]), "A");

    auto labels = store_->getVertexLabelsBatch(store_->autoSession(), {941});
    ASSERT_EQ(labels.size(), 1u);
    EXPECT_TRUE(labels[0].contains(1));
    EXPECT_FALSE(labels[0].contains(2));
}

TEST_F(WTGraphStoreTest, ScanEdgesBatchCoversSourcesAndDirections) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, 13000, 960, 961, 1, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 13001, 960, 962, 2, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 13002, 963, 960, 1, Properties{}));
    commit(txn);

    GraphSession& session = store_->autoSession().get();
    auto collect = [&](const std::vector<VertexId>& srcs, Direction dir, std::optional<EdgeLabelId> filter) {
        std::vector<std::pair<VertexId, EdgeId>> got;
        store_->scanEdgesBatch(session, srcs, dir, filter,
                               [&](VertexId vid, const ISyncGraphDataStore::EdgeIndexEntry& e) {
                                   got.emplace_back(vid, e.edge_id);
                                   return true;
                               });
        return got;
    };

    auto out = collect({960, 963}, Direction::OUT, std::nullopt);
    EXPECT_EQ(out.size(), 3u);
    auto in = collect({960}, Direction::IN, std::nullopt);
    ASSERT_EQ(in.size(), 1u);
    EXPECT_EQ(in[0].second, 13002u);
    EXPECT_EQ(collect({960}, Direction::BOTH, std::nullopt).size(), 3u);
    EXPECT_EQ(collect({960, 963}, Direction::OUT, 1).size(), 2u);
    EXPECT_TRUE(collect({}, Direction::OUT, std::nullopt).empty());

    size_t calls = 0;
    store_->scanEdgesBatch(session, {960}, Direction::OUT, std::nullopt,
                           [&](VertexId, const ISyncGraphDataStore::EdgeIndexEntry&) {
                               ++calls;
                               return false;
                           });
    EXPECT_EQ(calls, 1u) << "callback false must stop the scan";
}

TEST_F(WTGraphStoreTest, MatchVertexLabelsBatchHandlesUnsortedAndDuplicateVids) {
    auto txn = writeTxn();
    for (VertexId v = 2000; v < 2120; ++v) {
        std::vector<std::pair<LabelId, Properties>> lps;
        if (v % 2 == 0)
            lps.emplace_back(LabelId{1}, Properties{});
        if (v % 3 == 0)
            lps.emplace_back(LabelId{2}, Properties{});
        if (!lps.empty())
            ASSERT_TRUE(store_->insertVertex(txn, v, lps));
    }
    commit(txn);

    // Unsorted order with both consecutive and non-consecutive duplicates and missing vids.
    std::vector<VertexId> vids;
    vids.reserve(180);
    for (VertexId v = 2119; v >= 2000; --v) {
        vids.push_back(v);
        if (v % 5 == 0)
            vids.push_back(v); // consecutive duplicate
    }
    for (VertexId v = 2000; v < 2040; ++v)
        vids.push_back(v); // non-consecutive duplicates
    vids.push_back(999999);
    vids.push_back(999999);

    GraphSession& session = store_->autoSession().get();
    auto res_l1 = store_->matchVertexLabelsBatch(session, vids, {1});
    auto res_l12 = store_->matchVertexLabelsBatch(session, vids, {1, 2});
    ASSERT_EQ(res_l1.size(), vids.size());
    ASSERT_EQ(res_l12.size(), vids.size());
    for (size_t i = 0; i < vids.size(); ++i) {
        const VertexId v = vids[i];
        const bool in_range = v >= 2000 && v < 2120;
        EXPECT_EQ(res_l1[i], (in_range && v % 2 == 0) ? 1u : 0u) << "idx=" << i << " vid=" << v;
        EXPECT_EQ(res_l12[i], (in_range && v % 2 == 0 && v % 3 == 0) ? 1u : 0u) << "idx=" << i << " vid=" << v;
    }

    ScopedEnv summary_path("EUGRAPH_LABEL_MEMBERSHIP_PATH", "summary");
    EXPECT_EQ(store_->matchVertexLabelsBatch(session, vids, {1}), res_l1);
    EXPECT_EQ(store_->matchVertexLabelsBatch(session, vids, {1, 2}), res_l12);
}

TEST_F(WTGraphStoreTest, ScanEdgesBatchHandlesUnsortedSourcesAndFilters) {
    auto txn = writeTxn();
    EdgeId next_eid = 25000;
    for (VertexId v = 3000; v < 3100; ++v) {
        ASSERT_TRUE(store_->insertEdge(txn, next_eid++, v, v + 1000, 1, Properties{}));
        if (v % 2 == 0)
            ASSERT_TRUE(store_->insertEdge(txn, next_eid++, v, v + 2000, 2, Properties{}));
    }
    commit(txn);

    std::vector<VertexId> srcs;
    srcs.reserve(100);
    for (VertexId v = 3099; v >= 3000; --v)
        srcs.push_back(v);

    GraphSession& session = store_->autoSession().get();
    auto collect = [&](Direction dir, std::optional<EdgeLabelId> filter) {
        std::vector<std::tuple<VertexId, VertexId, EdgeLabelId, EdgeId>> got;
        store_->scanEdgesBatch(session, srcs, dir, filter,
                               [&](VertexId vid, const ISyncGraphDataStore::EdgeIndexEntry& e) {
                                   got.emplace_back(vid, e.neighbor_id, e.edge_label_id, e.edge_id);
                                   return true;
                               });
        std::sort(got.begin(), got.end());
        return got;
    };

    EXPECT_EQ(collect(Direction::OUT, std::nullopt).size(), 150u);
    EXPECT_EQ(collect(Direction::OUT, EdgeLabelId{1}).size(), 100u);
    EXPECT_EQ(collect(Direction::OUT, EdgeLabelId{2}).size(), 50u);
}

TEST_F(WTGraphStoreTest, ScanEdgesExactBatchReportsQueryIndex) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(txn, 13100, 970, 971, 1, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 13101, 970, 972, 2, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 13102, 973, 970, 1, Properties{}));
    commit(txn);

    GraphSession& session = store_->autoSession().get();
    std::vector<ISyncGraphDataStore::ExactEdgeQuery> queries = {
        {970, Direction::OUT, 1, 971},  // 0: hit 13100
        {970, Direction::OUT, 1, 972},  // 1: wrong label
        {970, Direction::OUT, 2, 972},  // 2: hit 13101
        {970, Direction::IN, 1, 973},   // 3: hit 13102
        {970, Direction::BOTH, 1, 973}, // 4: hit 13102 via IN
        {970, Direction::OUT, 1, 999},  // 5: no such neighbour
        {970, Direction::OUT, 1, 971},  // 6: duplicate of query 0
    };
    std::vector<std::pair<size_t, EdgeId>> hits;
    store_->scanEdgesExactBatch(session, queries,
                                [&](size_t query_index, const ISyncGraphDataStore::EdgeIndexEntry& entry) {
                                    hits.emplace_back(query_index, entry.edge_id);
                                    return true;
                                });
    EXPECT_EQ(hits, (std::vector<std::pair<size_t, EdgeId>>{
                        {0, 13100},
                        {2, 13101},
                        {3, 13102},
                        {4, 13102},
                        {6, 13100},
                    }));

    size_t empty_calls = 0;
    store_->scanEdgesExactBatch(session, {}, [&](size_t, const ISyncGraphDataStore::EdgeIndexEntry&) {
        ++empty_calls;
        return true;
    });
    EXPECT_EQ(empty_calls, 0u);

    size_t calls = 0;
    store_->scanEdgesExactBatch(session, queries, [&](size_t query_index, const ISyncGraphDataStore::EdgeIndexEntry&) {
        EXPECT_EQ(query_index, 0u);
        ++calls;
        return false;
    });
    EXPECT_EQ(calls, 1u) << "callback false must stop the batch";
}

// ==================== adjacency cache (N=2) ====================

TEST_F(WTGraphStoreAdjCacheTest, CompleteCacheDrivesScanAndCount) {
    auto txn = writeTxn();
    for (VertexId vid : {1000u, 1001u, 1002u}) {
        ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    }
    ASSERT_TRUE(store_->insertEdge(txn, 14000, 1000, 1001, 1, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 14001, 1000, 1002, 1, Properties{}));
    commit(txn);

    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1000, Direction::OUT, std::nullopt), 2u);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1001, Direction::IN, std::nullopt), 1u);

    size_t scanned = 0;
    store_->scanEdges(store_->autoSession(), 1000, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry&) {
                          ++scanned;
                          return true;
                      });
    EXPECT_EQ(scanned, 2u);

    auto cursor = store_->createEdgeScanCursor(store_->autoSession(), 1000, Direction::OUT, std::nullopt);
    ASSERT_NE(cursor, nullptr);
    size_t via_cursor = 0;
    while (cursor->valid()) {
        ++via_cursor;
        cursor->next();
    }
    EXPECT_EQ(via_cursor, 2u);

    size_t via_batch = 0;
    store_->scanEdgesBatch(store_->autoSession(), {1000}, Direction::OUT, std::nullopt,
                           [&](VertexId, const ISyncGraphDataStore::EdgeIndexEntry&) {
                               ++via_batch;
                               return true;
                           });
    EXPECT_EQ(via_batch, 2u);
}

TEST_F(WTGraphStoreAdjCacheTest, PromoteOnOverflowFallsBackToEdgeIndex) {
    auto txn = writeTxn();
    for (VertexId vid : {1010u, 1011u}) {
        ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    }
    for (uint64_t i = 0; i < 3; ++i)
        ASSERT_TRUE(store_->insertEdge(txn, 15000 + i, 1010, 1011, 1, Properties{}));
    commit(txn);

    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1010, Direction::OUT, std::nullopt), 3u);
    size_t scanned = 0;
    store_->scanEdges(store_->autoSession(), 1010, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry&) {
                          ++scanned;
                          return true;
                      });
    EXPECT_EQ(scanned, 3u) << "OVERFLOW must read the complete edge_index set";

    auto del_txn = writeTxn();
    ASSERT_TRUE(store_->deleteEdge(del_txn, 15001, 1, 1010, 1011));
    commit(del_txn);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1010, Direction::OUT, std::nullopt), 2u);
}

TEST_F(WTGraphStoreAdjCacheTest, DeleteFromCompleteCacheUpdatesCount) {
    auto txn = writeTxn();
    for (VertexId vid : {1020u, 1021u}) {
        ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    }
    ASSERT_TRUE(store_->insertEdge(txn, 16000, 1020, 1021, 1, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 16001, 1020, 1021, 1, Properties{}));
    commit(txn);

    auto del_txn = writeTxn();
    ASSERT_TRUE(store_->deleteEdge(del_txn, 16000, 1, 1020, 1021));
    commit(del_txn);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1020, Direction::OUT, std::nullopt), 1u);

    // The state is still COMPLETE and may cache another edge up to N.
    auto add_txn = writeTxn();
    ASSERT_TRUE(store_->insertEdge(add_txn, 16002, 1020, 1021, 1, Properties{}));
    commit(add_txn);
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1020, Direction::OUT, std::nullopt), 2u);
    size_t scanned = 0;
    store_->scanEdges(store_->autoSession(), 1020, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry&) {
                          ++scanned;
                          return true;
                      });
    EXPECT_EQ(scanned, 2u);
}

TEST_F(WTGraphStoreAdjCacheTest, DropEdgeLabelCleansCachedEntries) {
    constexpr EdgeLabelId edge_label = 30;
    ASSERT_TRUE(store_->createEdgeLabel(edge_label));

    auto txn = writeTxn();
    for (VertexId vid : {1030u, 1031u}) {
        ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    }
    ASSERT_TRUE(store_->insertEdge(txn, 17000, 1030, 1031, edge_label, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 17001, 1030, 1031, edge_label, Properties{}));
    commit(txn);

    ASSERT_TRUE(store_->dropEdgeLabel(edge_label));
    ASSERT_TRUE(store_->createEdgeLabel(edge_label));
    EXPECT_EQ(store_->countDegree(store_->autoSession(), 1030, Direction::OUT, std::nullopt), 0u);
    size_t scanned = 0;
    store_->scanEdges(store_->autoSession(), 1030, Direction::OUT, std::nullopt,
                      [&](const ISyncGraphDataStore::EdgeIndexEntry&) {
                          ++scanned;
                          return true;
                      });
    EXPECT_EQ(scanned, 0u);
}

TEST_F(WTGraphStoreAdjCacheTest, CachedCursorHonorsLabelAndBothDirections) {
    auto txn = writeTxn();
    for (VertexId vid : {1040u, 1041u, 1042u}) {
        ASSERT_TRUE(store_->insertVertex(txn, vid, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    }
    ASSERT_TRUE(store_->insertEdge(txn, 18000, 1040, 1041, 1, Properties{}));
    ASSERT_TRUE(store_->insertEdge(txn, 18001, 1040, 1042, 2, Properties{}));
    commit(txn);

    auto count_cursor = [&](Direction dir, std::optional<EdgeLabelId> filter) {
        auto cursor = store_->createEdgeScanCursor(store_->autoSession(), 1040, dir, filter);
        size_t n = 0;
        while (cursor && cursor->valid()) {
            ++n;
            cursor->next();
        }
        return n;
    };
    EXPECT_EQ(count_cursor(Direction::OUT, 1), 1u);
    EXPECT_EQ(count_cursor(Direction::OUT, 2), 1u);
    EXPECT_EQ(count_cursor(Direction::OUT, std::nullopt), 2u);
    EXPECT_EQ(count_cursor(Direction::BOTH, std::nullopt), 2u);
}

// ==================== vertex data batch ====================

TEST_F(WTGraphStoreTest, GetVertexDataBatchLabelsAndProperties) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 960,
        std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("A")}, {1, int64_t(7)}})}}));
    ASSERT_TRUE(
        store_->insertVertex(txn, 961,
                             std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("B")}})},
                                                                         {2, makeProps({{0, std::string("C")}})}}));
    ASSERT_TRUE(store_->insertVertex(txn, 962, std::vector<std::pair<LabelId, Properties>>{{1, Properties{}}}));
    commit(txn);

    auto data = store_->getVertexDataBatch(store_->autoSession(), {960, 961, 962, 999});
    ASSERT_EQ(data.size(), 4u);

    EXPECT_EQ(data[0].labels.size(), 1u);
    EXPECT_TRUE(data[0].labels.contains(1));
    ASSERT_EQ(data[0].properties.count(1), 1u);
    const auto& p960 = data[0].properties.at(1);
    ASSERT_EQ(p960.size(), 2u);
    EXPECT_EQ(std::get<std::string>(*p960[0]), "A");
    EXPECT_EQ(std::get<int64_t>(*p960[1]), 7);

    EXPECT_EQ(data[1].labels.size(), 2u);
    EXPECT_TRUE(data[1].labels.contains(1));
    EXPECT_TRUE(data[1].labels.contains(2));
    EXPECT_EQ(std::get<std::string>(*data[1].properties.at(1)[0]), "B");
    EXPECT_EQ(std::get<std::string>(*data[1].properties.at(2)[0]), "C");

    EXPECT_TRUE(data[2].labels.contains(1));
    EXPECT_TRUE(data[2].properties.empty());
    EXPECT_TRUE(data[3].labels.empty());
    EXPECT_TRUE(data[3].properties.empty());

    EXPECT_TRUE(store_->getVertexDataBatch(store_->autoSession(), {}).empty());
}

TEST_F(WTGraphStoreTest, GetVertexDataBatchKeepsDuplicateInputOrder) {
    auto txn = writeTxn();
    ASSERT_TRUE(store_->insertVertex(
        txn, 965, std::vector<std::pair<LabelId, Properties>>{{1, makeProps({{0, std::string("D")}})}}));
    commit(txn);

    auto data = store_->getVertexDataBatch(store_->autoSession(), {965, 965, 999, 965});
    ASSERT_EQ(data.size(), 4u);
    EXPECT_TRUE(data[0].labels.contains(1));
    EXPECT_TRUE(data[1].labels.contains(1));
    EXPECT_TRUE(data[2].labels.empty());
    EXPECT_TRUE(data[3].labels.contains(1));
}
