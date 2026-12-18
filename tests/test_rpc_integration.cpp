#include <gtest/gtest.h>

#include <folly/init/Init.h>

#include "graph/graph_manager.hpp"
#include "program/shell/rpc_client.hpp"
#include "query/executor/query_executor.hpp"
#if defined(_WIN32)
#include "service/bolt/bolt_server.hpp"
#endif
#include "service/graph_service.hpp"
#include "service/thrift/eugraph_handler.hpp"
#include "service/thrift/gen-cpp2/eugraph_types.h"
#include "service/thrift/result_format.hpp"
#include "storage/data/async_graph_data_store.hpp"
#include "storage/data/sync_graph_data_store.hpp"
#include "storage/io_scheduler.hpp"
#include "storage/meta/async_graph_meta_store.hpp"
#include "storage/meta/sync_graph_meta_store.hpp"

#include "test_platform.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <folly/SocketAddress.h>
#include <folly/coro/BlockingWait.h>
#include <thread>
#if !defined(_WIN32)
#if defined(__SANITIZE_ADDRESS__)
#define EUGRAPH_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define EUGRAPH_ASAN 1
#endif
#endif
#endif

#if defined(EUGRAPH_ASAN)
#include <sanitizer/lsan_interface.h>
#endif

#include <thrift/lib/cpp2/server/ThriftServer.h>
#include <thrift/lib/cpp2/util/ScopedServerInterfaceThread.h>

#if defined(_WIN32)
// Include after project headers: Windows' minwindef.h defines IN/OUT, which
// collide with Direction enumerators when included before graph_types.hpp.
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

using Clock = std::chrono::steady_clock;

using namespace eugraph;
using namespace eugraph::thrift_service;
using namespace folly::coro;

namespace {

std::string getTestDbPath() {
    return eugraph::test::tempPath("eugraph_rpc_test_");
}

// Helper to create a PropertyDefThrift
PropertyDefThrift makePropDef(const std::string& name, eugraph::thrift_service::PropertyType type) {
    PropertyDefThrift pd;
    pd.name() = name;
    pd.type() = type;
    pd.is_required() = false;
    return pd;
}

class RpcIntegrationTest : public ::testing::Test {
protected:
    std::string db_path_;
    std::shared_ptr<GraphManager> graph_manager_;
    std::shared_ptr<service::GraphService> graph_service_;
    std::shared_ptr<service::thrift::EuGraphHandler> handler_;

    // Real RPC server and client
    std::unique_ptr<apache::thrift::ScopedServerInterfaceThread> server_;
    std::unique_ptr<shell::EuGraphRpcClient> client_;

    void SetUp() override {
        db_path_ = getTestDbPath();
        std::filesystem::remove_all(db_path_);

        graph_manager_ = std::make_shared<GraphManager>();
        ASSERT_TRUE(graph_manager_->init(db_path_, 2, 2));

        graph_service_ = std::make_shared<service::GraphService>(*graph_manager_);
        handler_ = std::make_shared<service::thrift::EuGraphHandler>(*graph_service_);

        // Start a real fbthrift server via ScopedServerInterfaceThread.
        // The IO pool is the network IO / stream-loop executor; handler bodies
        // run on the shared compute pool and complete their callback on the
        // connection EventBase (see src/service/thrift/eugraph_handler.cpp).
        auto ts = std::make_shared<apache::thrift::ThriftServer>();
#if defined(_WIN32)
        // Windows hosts/CI may not have IPv6 loopback enabled; IPv4 loopback is
        // always available. Linux/macOS keep ::1.
        ts->setAddress(folly::SocketAddress("127.0.0.1", 0));
#else
        ts->setAddress(folly::SocketAddress("::1", 0));
#endif
        ts->setAllowPlaintextOnLoopback(true);
        ts->setInterface(handler_);
        // 4 network IO workers: the reply must still complete on the
        // connection's own EventBase (async_tm_executeCypher posts it there);
        // with handler execution offloaded to compute, a pool-wide hop would
        // otherwise land the reply on a different worker and stall 5-7 s.
        ts->setNumIOWorkerThreads(4);
        ts->setNumCPUWorkerThreads(1);
        ts->setThreadManagerType(apache::thrift::ThriftServer::ThreadManagerType::SIMPLE);
        ts->setMaxFinishedDebugPayloadsPerWorker(0);
#if !defined(_WIN32)
        ts->setThreadManagerFromExecutor(ts->getIOThreadPool().get());
#endif

        // Suppress LSan for this allocation: the server must be leaked in
        // TearDown to avoid a deadlock when IO pool is shared with ThreadManager.
#if defined(EUGRAPH_ASAN)
        __lsan_disable();
#endif
        server_ = std::make_unique<apache::thrift::ScopedServerInterfaceThread>(ts);
#if defined(EUGRAPH_ASAN)
        __lsan_enable();
#endif

        // Connect via real TCP socket, same path as the shell client.
#if defined(_WIN32)
        client_ = std::make_unique<shell::EuGraphRpcClient>("127.0.0.1", server_->getPort());
#else
        client_ = std::make_unique<shell::EuGraphRpcClient>("::1", server_->getPort());
#endif
        ASSERT_TRUE(client_->connect());
    }

    void TearDown() override {
        client_.reset();
        // Server teardown can deadlock when IO pool is shared with ThreadManager.
        // Release the pointer without blocking; OS will reclaim resources.
#if defined(_WIN32)
        // Windows: a normal SIMPLE thread manager avoids the self-owning executor
        // adapter deadlock; reset tears the server down cleanly instead of leaking
        // a live server thread that races process exit.
        server_.reset();
#else
        (void)server_.release();
#endif
        handler_.reset();
        graph_manager_->shutdown();
        graph_manager_.reset();
        std::filesystem::remove_all(db_path_);
    }

    struct CypherResult {
        std::string error;
        std::vector<ResultRow> rows;
        std::vector<std::string> columns;
    };

    CypherResult execCypher(const std::string& query) {
        return execCypherOnGraph(query, "default");
    }

    CypherResult execCypherOnGraph(const std::string& query, const std::string& graph_name) {
        CypherResult result;
        try {
            auto [meta, stream] = client_->executeCypher(query, graph_name);
            result.columns = *meta.columns();
            std::move(stream).subscribeInline([&](folly::Try<ResultRowBatch> batch) {
                if (batch.hasValue()) {
                    for (auto& row : *batch->rows()) {
                        result.rows.push_back(std::move(row));
                    }
                } else if (batch.hasException()) {
                    result.error = batch.exception().what();
                }
            });
        } catch (const std::exception& e) {
            result.error = e.what();
        }
        return result;
    }

    CypherResult execCypherWithParams(const std::string& query, const std::map<std::string, std::string>& params) {
        CypherResult result;
        try {
            auto [meta, stream] = client_->executeCypher(query, "default", params);
            result.columns = *meta.columns();
            std::move(stream).subscribeInline([&](folly::Try<ResultRowBatch> batch) {
                if (batch.hasValue()) {
                    for (auto& row : *batch->rows()) {
                        result.rows.push_back(std::move(row));
                    }
                } else if (batch.hasException()) {
                    result.error = batch.exception().what();
                }
            });
        } catch (const std::exception& e) {
            result.error = e.what();
        }
        return result;
    }

    /// CREATE INDEX 是异步 DDL：等目标索引 PUBLIC（与 loader 的轮询语义一致）。
    void waitForIndexPublic(const std::string& index_name) {
        const auto deadline = Clock::now() + std::chrono::seconds(30);
        while (Clock::now() < deadline) {
            auto result = execCypher("SHOW INDEXES");
            if (result.error.empty()) {
                for (const auto& row : result.rows) {
                    const auto& values = *row.values();
                    if (values.size() >= 5 && values[0].get_string_val() == index_name &&
                        values[4].get_string_val() == "PUBLIC")
                        return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        FAIL() << "index '" << index_name << "' did not become PUBLIC within 30s";
    }

    LabelInfo createLabel(const std::string& name, std::vector<PropertyDefThrift> props = {}) {
        return client_->createLabel(name, props, "default");
    }

    EdgeLabelInfo createEdgeLabel(const std::string& name, std::vector<PropertyDefThrift> props = {}) {
        return client_->createEdgeLabel(name, props, "default");
    }
};

// ==================== DDL Tests ====================

TEST_F(RpcIntegrationTest, CreateAndListLabels) {
    auto info = createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                                       makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});
    EXPECT_GE(info.id().value(), 1); // __anon__ label may reserve id=1
    EXPECT_EQ(info.name().value(), "Person");

    auto labels = client_->listLabels("default");
    EXPECT_EQ(labels.size(), 1); // __anon__ is filtered from user-visible labels
}

TEST_F(RpcIntegrationTest, CreateAndListEdgeLabels) {
    auto info = createEdgeLabel("KNOWS");
    EXPECT_EQ(info.id().value(), 1);
    EXPECT_EQ(info.name().value(), "KNOWS");

    auto labels = client_->listEdgeLabels("default");
    EXPECT_EQ(labels.size(), 1);
}

// ==================== Index DDL via RPC ====================

TEST_F(RpcIntegrationTest, CreateAndShowIndexes) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64),
                           makePropDef("city", eugraph::thrift_service::PropertyType::STRING)});

    // CREATE INDEX (non-unique)
    auto r1 = execCypher("CREATE INDEX idx_name FOR (n:Person) ON (n.name)");
    EXPECT_TRUE(r1.error.empty()) << "CREATE INDEX error: " << r1.error;
    ASSERT_EQ(r1.rows.size(), 1);
    waitForIndexPublic("idx_name");
    EXPECT_NE(r1.rows[0].values()->at(0).get_string_val().find("Index created"), std::string::npos);

    // CREATE UNIQUE INDEX
    auto r2 = execCypher("CREATE UNIQUE INDEX idx_city FOR (n:Person) ON (n.city)");
    EXPECT_TRUE(r2.error.empty()) << "CREATE UNIQUE INDEX error: " << r2.error;
    ASSERT_EQ(r2.rows.size(), 1);
    waitForIndexPublic("idx_city");
    EXPECT_NE(r2.rows[0].values()->at(0).get_string_val().find("Index created"), std::string::npos);

    // SHOW INDEXES (list all)
    auto r3 = execCypher("SHOW INDEXES");
    EXPECT_TRUE(r3.error.empty()) << "SHOW INDEXES error: " << r3.error;
    ASSERT_EQ(r3.rows.size(), 2);
    // Verify idx_name (non-unique)
    EXPECT_EQ(r3.rows[0].values()->at(0).get_string_val(), "idx_name");
    EXPECT_EQ(r3.rows[0].values()->at(1).get_string_val(), "Person");
    EXPECT_EQ(r3.rows[0].values()->at(2).get_string_val(), "name ASC");
    EXPECT_EQ(r3.rows[0].values()->at(3).get_string_val(), "false");
    EXPECT_EQ(r3.rows[0].values()->at(4).get_string_val(), "PUBLIC");
    // Verify idx_city (unique)
    EXPECT_EQ(r3.rows[1].values()->at(0).get_string_val(), "idx_city");
    EXPECT_EQ(r3.rows[1].values()->at(1).get_string_val(), "Person");
    EXPECT_EQ(r3.rows[1].values()->at(2).get_string_val(), "city ASC");
    EXPECT_EQ(r3.rows[1].values()->at(3).get_string_val(), "true");
    EXPECT_EQ(r3.rows[1].values()->at(4).get_string_val(), "PUBLIC");
}

TEST_F(RpcIntegrationTest, DropIndex) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING)});
    execCypher("CREATE INDEX idx_name FOR (n:Person) ON (n.name)");

    auto r1 = execCypher("DROP INDEX idx_name");
    EXPECT_TRUE(r1.error.empty()) << "DROP INDEX error: " << r1.error;
    ASSERT_EQ(r1.rows.size(), 1);
    EXPECT_NE(r1.rows[0].values()->at(0).get_string_val().find("Index dropped"), std::string::npos);

    // Verify it's gone
    auto r2 = execCypher("SHOW INDEXES");
    EXPECT_TRUE(r2.error.empty());
    ASSERT_EQ(r2.rows.size(), 0);
}

TEST_F(RpcIntegrationTest, CreateIndexLabelNotFound) {
    auto r = execCypher("CREATE INDEX idx_x FOR (n:NoSuchLabel) ON (n.prop)");
    EXPECT_FALSE(r.error.empty());
    EXPECT_NE(r.error.find("Label not found"), std::string::npos);
}

TEST_F(RpcIntegrationTest, UniqueIndexConstraintViaRpc) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING)});

    // Insert a vertex first so backfill has data to check
    auto r0 = execCypher("CREATE (n:Person {name: \"alice\"})");
    EXPECT_TRUE(r0.error.empty()) << "CREATE error: " << r0.error;

    // Create unique index after data exists — backfill should succeed
    auto r1 = execCypher("CREATE UNIQUE INDEX idx_name FOR (n:Person) ON (n.name)");
    EXPECT_TRUE(r1.error.empty()) << "CREATE UNIQUE INDEX error: " << r1.error;
    ASSERT_EQ(r1.rows.size(), 1);
    waitForIndexPublic("idx_name");

    // Verify PUBLIC state
    auto r2 = execCypher("SHOW INDEXES");
    EXPECT_TRUE(r2.error.empty());
    ASSERT_EQ(r2.rows.size(), 1);
    EXPECT_EQ(r2.rows[0].values()->at(3).get_string_val(), "true");
    EXPECT_EQ(r2.rows[0].values()->at(4).get_string_val(), "PUBLIC");

    // Insert different name — should succeed
    auto r3 = execCypher("CREATE (n:Person {name: \"bob\"})");
    EXPECT_TRUE(r3.error.empty()) << "Insert different name should succeed: " << r3.error;

    // Insert duplicate name — the unique conflict must surface as an error,
    // not a silent first-wins skip.
    auto r4 = execCypher("CREATE (n:Person {name: \"alice\"})");
    EXPECT_FALSE(r4.error.empty()) << "Duplicate insert should report the unique conflict";
    EXPECT_TRUE(r4.rows.empty()) << "Duplicate insert must not return rows";

    // Verify only 1 'alice' vertex
    auto r5 = execCypher("MATCH (n:Person) WHERE n.name = 'alice' RETURN n.name");
    EXPECT_TRUE(r5.error.empty()) << "Scan error: " << r5.error;
    EXPECT_EQ(r5.rows.size(), 1u) << "Should have exactly 1 'alice' vertex";
}

// ==================== Vertex CRUD ====================

TEST_F(RpcIntegrationTest, CreateVerticesWithPropertiesAndQuery) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});

    auto r1 = execCypher("CREATE (alice:Person {name: \"Alice\", age: 30})");
    EXPECT_TRUE(r1.error.empty()) << "CREATE error: " << r1.error;

    auto r2 = execCypher("MATCH (n:Person) RETURN n.name, n.age");
    EXPECT_TRUE(r2.error.empty()) << "MATCH error: " << r2.error;
    ASSERT_EQ(r2.rows.size(), 1);

    const auto& row = r2.rows.at(0);
    ASSERT_EQ(row.values()->size(), 2);
    EXPECT_EQ(row.values()->at(0).getType(), ResultValue::Type::string_val);
    EXPECT_EQ(row.values()->at(0).get_string_val(), "Alice");
    EXPECT_EQ(row.values()->at(1).getType(), ResultValue::Type::int_val);
    EXPECT_EQ(row.values()->at(1).get_int_val(), 30);
}

// ==================== Adjacency Queries ====================

TEST_F(RpcIntegrationTest, CreateEdgeInSingleStatementAndExpand) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});
    createEdgeLabel("KNOWS");

    auto r1 = execCypher("CREATE (alice:Person {name: \"Alice\"})-[:KNOWS]->(bob:Person {name: \"Bob\"})");
    EXPECT_TRUE(r1.error.empty()) << "CREATE edge: " << r1.error;

    auto r2 = execCypher("MATCH (n:Person) RETURN n.name");
    ASSERT_EQ(r2.rows.size(), 2) << "Should have 2 Person vertices";

    auto r3 = execCypher("MATCH (a:Person {name: \"Alice\"})-[:KNOWS]->(b) RETURN b.name");
    EXPECT_TRUE(r3.error.empty()) << "Expand error: " << r3.error;
    ASSERT_EQ(r3.rows.size(), 1) << "Alice should have 1 KNOWS neighbor";
    EXPECT_EQ(r3.rows.at(0).values()->at(0).get_string_val(), "Bob");
}

TEST_F(RpcIntegrationTest, FullAdjacencyScenario) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});
    createEdgeLabel("KNOWS");

    execCypher("CREATE (alice:Person {name: \"Alice\", age: 30})-[:KNOWS]->(bob:Person {name: \"Bob\", age: 25})");
    execCypher("CREATE (bob:Person {name: \"Bob\", age: 25})-[:KNOWS]->(carol:Person {name: \"Carol\", age: 28})");
    execCypher("CREATE (alice:Person {name: \"Alice\", age: 30})-[:KNOWS]->(carol:Person {name: \"Carol\", age: 28})");

    auto r1 = execCypher("MATCH (n:Person) RETURN n.name");
    EXPECT_TRUE(r1.error.empty()) << "Scan error: " << r1.error;
    EXPECT_GE(r1.rows.size(), 3);

    auto r2 = execCypher("MATCH (a:Person {name: \"Alice\"})-[:KNOWS]->(f) RETURN f.name");
    EXPECT_TRUE(r2.error.empty()) << "Alice expand error: " << r2.error;
    EXPECT_GE(r2.rows.size(), 1) << "Alice should have at least 1 friend";

    auto r3 = execCypher("MATCH (a:Person)-[:KNOWS]->(b:Person) RETURN a.name, b.name");
    EXPECT_TRUE(r3.error.empty()) << "All edges error: " << r3.error;
    EXPECT_GE(r3.rows.size(), 1) << "Should have at least 1 edge";
}

// ==================== Performance Benchmark ====================

TEST_F(RpcIntegrationTest, PerformanceBenchmark) {
    using ms = std::chrono::milliseconds;

    auto t0 = Clock::now();
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});
    createEdgeLabel("KNOWS");
    auto t1 = Clock::now();
    std::cout << "[PERF] DDL (createLabel + createEdgeLabel): " << std::chrono::duration_cast<ms>(t1 - t0).count()
              << " ms\n";

    t0 = Clock::now();
    auto r1 =
        execCypher("CREATE (alice:Person {name: \"Alice\", age: 30})-[:KNOWS]->(bob:Person {name: \"Bob\", age: 25})");
    t1 = Clock::now();
    std::cout << "[PERF] CREATE (vertex+edge): " << std::chrono::duration_cast<ms>(t1 - t0).count() << " ms"
              << " error=" << r1.error << "\n";

    t0 = Clock::now();
    auto r2 = execCypher("MATCH (n:Person) RETURN n.name, n.age");
    t1 = Clock::now();
    std::cout << "[PERF] MATCH scan (2 vertices): " << std::chrono::duration_cast<ms>(t1 - t0).count() << " ms"
              << " rows=" << r2.rows.size() << "\n";

    t0 = Clock::now();
    auto r3 = execCypher("MATCH (n:Person {name: \"Alice\"}) RETURN n.name, n.age");
    t1 = Clock::now();
    std::cout << "[PERF] MATCH filter: " << std::chrono::duration_cast<ms>(t1 - t0).count() << " ms"
              << " rows=" << r3.rows.size() << "\n";

    t0 = Clock::now();
    auto r4 = execCypher("MATCH (a:Person {name: \"Alice\"})-[:KNOWS]->(b) RETURN b.name, b.age");
    t1 = Clock::now();
    std::cout << "[PERF] MATCH expand: " << std::chrono::duration_cast<ms>(t1 - t0).count() << " ms"
              << " rows=" << r4.rows.size() << " error=" << r4.error << "\n";

    t0 = Clock::now();
    auto r5 = execCypher("MATCH (a:Person {name: \"Alice\"})-[:KNOWS]->(b) RETURN b.name");
    t1 = Clock::now();
    std::cout << "[PERF] MATCH expand (repeat): " << std::chrono::duration_cast<ms>(t1 - t0).count() << " ms\n";

    t0 = Clock::now();
    auto r6 = execCypher("MATCH (n:Person) RETURN n.name");
    t1 = Clock::now();
    std::cout << "[PERF] MATCH scan (repeat): " << std::chrono::duration_cast<ms>(t1 - t0).count() << " ms\n";
}

TEST_F(RpcIntegrationTest, RPCDetailedTiming) {
    using us = std::chrono::microseconds;

    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});
    createEdgeLabel("KNOWS");

    execCypher("CREATE (a:Person {name: \"Alice\", age: 30})-[:KNOWS]->(b:Person {name: \"Bob\", age: 25})");

    constexpr int N = 20;
    std::vector<long> create_times, scan_times, filter_times, expand_times;

    for (int i = 0; i < N; i++) {
        auto t0 = Clock::now();
        execCypher("CREATE (x:Person {name: \"X\", age: " + std::to_string(i) + "})");
        auto t1 = Clock::now();
        create_times.push_back(std::chrono::duration_cast<us>(t1 - t0).count());

        t0 = Clock::now();
        execCypher("MATCH (n:Person) RETURN n.name");
        t1 = Clock::now();
        scan_times.push_back(std::chrono::duration_cast<us>(t1 - t0).count());

        t0 = Clock::now();
        execCypher("MATCH (n:Person {name: \"Alice\"}) RETURN n.name");
        t1 = Clock::now();
        filter_times.push_back(std::chrono::duration_cast<us>(t1 - t0).count());

        t0 = Clock::now();
        execCypher("MATCH (a:Person {name: \"Alice\"})-[:KNOWS]->(b) RETURN b.name");
        t1 = Clock::now();
        expand_times.push_back(std::chrono::duration_cast<us>(t1 - t0).count());
    }

    auto avg = [](const std::vector<long>& v) -> long {
        long sum = 0;
        for (auto x : v)
            sum += x;
        return sum / (long)v.size();
    };

    std::cout << "\n====== RPC Detailed Timing (avg over " << N << " runs) ======\n";
    std::cout << "CREATE:   " << avg(create_times) << " us\n";
    std::cout << "SCAN:     " << avg(scan_times) << " us\n";
    std::cout << "FILTER:   " << avg(filter_times) << " us\n";
    std::cout << "EXPAND:   " << avg(expand_times) << " us\n";
}

TEST_F(RpcIntegrationTest, MetadataOverheadAnalysis) {
    using us = std::chrono::microseconds;

    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING),
                           makePropDef("age", eugraph::thrift_service::PropertyType::INT64)});
    createEdgeLabel("KNOWS");

    for (int i = 0; i < 50; i++) {
        execCypher("CREATE (p:Person {name: \"P" + std::to_string(i) + "\", age: " + std::to_string(i) + "})");
    }

    constexpr int M = 10;
    std::vector<long> scan_small, scan_large;

    for (int i = 0; i < M; i++) {
        auto t0 = Clock::now();
        execCypher("MATCH (n:Person) RETURN n.name, n.age");
        auto t1 = Clock::now();
        scan_small.push_back(std::chrono::duration_cast<us>(t1 - t0).count());
    }

    for (int i = 0; i < 50; i++) {
        execCypher("CREATE (q:Person {name: \"Q" + std::to_string(i) + "\", age: " + std::to_string(i + 50) + "})");
    }

    for (int i = 0; i < M; i++) {
        auto t0 = Clock::now();
        execCypher("MATCH (n:Person) RETURN n.name, n.age");
        auto t1 = Clock::now();
        scan_large.push_back(std::chrono::duration_cast<us>(t1 - t0).count());
    }

    auto avg = [](const std::vector<long>& v) -> long {
        long sum = 0;
        for (auto x : v)
            sum += x;
        return sum / (long)v.size();
    };

    std::cout << "\n====== Scan Scaling Analysis ======\n";
    std::cout << "Scan ~52 vertices:  " << avg(scan_small) << " us\n";
    std::cout << "Scan ~102 vertices: " << avg(scan_large) << " us\n";
    std::cout << "Per-vertex overhead: " << (avg(scan_large) - avg(scan_small)) / 50 << " us/vertex\n";
    std::cout << "Fixed overhead (approx): " << avg(scan_small) - 52 * ((avg(scan_large) - avg(scan_small)) / 50)
              << " us\n";
}

// ==================== Graph Management Integration Tests ====================

TEST_F(RpcIntegrationTest, CreateAndListGraphs) {
    auto info = client_->createGraph("social");
    EXPECT_EQ(info.name().value(), "social");
    EXPECT_GT(info.graph_id().value(), 0);

    auto graphs = client_->listGraphs();
    ASSERT_EQ(graphs.size(), 2u);

    EXPECT_EQ(graphs[0].name().value(), "default");
    EXPECT_EQ(graphs[1].name().value(), "social");
}

TEST_F(RpcIntegrationTest, CreateDuplicateGraph) {
    auto first = client_->createGraph("test");
    auto second = client_->createGraph("test");
    EXPECT_EQ(first.graph_id().value(), second.graph_id().value());
}

TEST_F(RpcIntegrationTest, DropGraph) {
    client_->createGraph("temp");
    EXPECT_TRUE(client_->dropGraph("temp"));

    auto graphs = client_->listGraphs();
    for (const auto& g : graphs) {
        EXPECT_NE(g.name().value(), "temp");
    }
}

TEST_F(RpcIntegrationTest, DropDefaultGraphFails) {
    EXPECT_THROW(client_->dropGraph("default"), std::exception);
}

TEST_F(RpcIntegrationTest, DropNonExistentGraphFails) {
    EXPECT_THROW(client_->dropGraph("nonexistent"), std::exception);
}

TEST_F(RpcIntegrationTest, GraphIdNotReused) {
    auto first = client_->createGraph("first");
    client_->dropGraph("first");
    auto second = client_->createGraph("second");
    EXPECT_GT(second.graph_id().value(), first.graph_id().value());
}

TEST_F(RpcIntegrationTest, MultiGraphLabelIsolation) {
    client_->createGraph("graph_a");
    client_->createGraph("graph_b");

    auto label_a =
        client_->createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING)}, "graph_a");
    EXPECT_GT(label_a.id().value(), 0);

    auto labels_a = client_->listLabels("graph_a");
    ASSERT_EQ(labels_a.size(), 1u);
    EXPECT_EQ(labels_a[0].name().value(), "Person");

    auto labels_b = client_->listLabels("graph_b");
    EXPECT_EQ(labels_b.size(), 0u);
}

TEST_F(RpcIntegrationTest, MultiGraphCypherIsolation) {
    client_->createGraph("alpha");
    client_->createGraph("beta");

    client_->createLabel("Node", {makePropDef("val", eugraph::thrift_service::PropertyType::INT64)}, "alpha");

    execCypherOnGraph("CREATE (n:Node {val: 42})", "alpha");

    auto result_a = execCypherOnGraph("MATCH (n:Node) RETURN n.val", "alpha");
    ASSERT_EQ(result_a.rows.size(), 1u);

    auto result_b = execCypherOnGraph("MATCH (n:Node) RETURN n.val", "beta");
    EXPECT_EQ(result_b.rows.size(), 0u);
}

// ==================== Parameterized Queries ====================

TEST_F(RpcIntegrationTest, ParameterizedQueryNodeProperty) {
    createLabel("Person", {makePropDef("name", eugraph::thrift_service::PropertyType::STRING)});
    execCypher("CREATE (:Person {name: 'Alice'}), (:Person {name: 'Bob'})");

    auto result = execCypherWithParams("MATCH (n:Person) WHERE n.name = $name RETURN n.name", {{"name", "'Alice'"}});
    ASSERT_EQ(result.rows.size(), 1u);
    ASSERT_EQ(result.rows[0].values()->size(), 1u);
    EXPECT_EQ(result.rows[0].values()->at(0).get_string_val(), "Alice");
}

TEST_F(RpcIntegrationTest, ParameterizedQueryIntegerParam) {
    createLabel("Node", {makePropDef("val", eugraph::thrift_service::PropertyType::INT64)});
    execCypher("CREATE (:Node {val: 10}), (:Node {val: 20}), (:Node {val: 30})");

    auto result = execCypherWithParams("MATCH (n:Node) WHERE n.val > $threshold RETURN n.val", {{"threshold", "15"}});
    ASSERT_EQ(result.rows.size(), 2u);
}

TEST_F(RpcIntegrationTest, ParameterizedQueryMultipleParams) {
    createLabel("Item", {makePropDef("price", eugraph::thrift_service::PropertyType::INT64)});
    execCypher("CREATE (:Item {price: 5}), (:Item {price: 15}), (:Item {price: 25})");

    auto result = execCypherWithParams("MATCH (n:Item) WHERE n.price >= $min AND n.price <= $max RETURN n.price",
                                       {{"min", "10"}, {"max", "20"}});
    ASSERT_EQ(result.rows.size(), 1u);
    ASSERT_EQ(result.rows[0].values()->at(0).get_int_val(), 15);
}

TEST_F(RpcIntegrationTest, ParameterizedQueryEmptyParams) {
    createLabel("Thing", {makePropDef("x", eugraph::thrift_service::PropertyType::INT64)});
    execCypher("CREATE (:Thing {x: 1})");

    auto result = execCypherWithParams("MATCH (n:Thing) RETURN n.x", {});
    ASSERT_EQ(result.rows.size(), 1u);
    EXPECT_EQ(result.rows[0].values()->at(0).get_int_val(), 1);
}

/// A write-only statement (no RETURN, hence no result columns) must have finished its
/// work by the time the caller sees the response.
///
/// Regression: the shell skipped the stream entirely when the result had no columns,
/// so nothing pulled the server-side generator and the statement's side effects had
/// not run yet when the next statement went out. A bare CREATE reported OK while its
/// weak-key registration was still pending.
/// A write-only statement's work happens inside its result stream, not before the
/// response is returned -- so a caller only sees a fully applied statement once it has
/// drained that stream.
///
/// This pins the mechanism behind the "schema looks asynchronous" symptom. The server
/// hands back a lazy generator; whether/when its side effects run is tied to the
/// stream's lifetime, not to the response. The old shell printed OK without
/// subscribing, so the next statement could race the previous one's weak-key
/// registration.
///
/// Note the property ownership contract (docs/features/strong-weak-hybrid.md): DML
/// never declares label columns, so `p` must show up in `__anon__`, not in `Race`.
TEST_F(RpcIntegrationTest, WriteOnlyStatementRunsInsideItsStream) {
    auto [meta, stream] = client_->executeCypher("CREATE (:Race {p: 1})", "default");
    ASSERT_TRUE(meta.columns()->empty()) << "a bare CREATE must report no result columns";

    // Draining it is what guarantees the work is done; the queries below are the
    // observable proof, and are also exactly what the shell now does before reporting OK.
    std::move(stream).subscribeInline([](folly::Try<ResultRowBatch>) {});

    auto described = execCypher("DESCRIBE LABEL __anon__");
    ASSERT_TRUE(described.error.empty()) << described.error;
    bool has_p = false;
    for (const auto& row : described.rows) {
        if (row.values()->size() > 1 && row.values()->at(1).get_string_val() == "p")
            has_p = true;
    }
    EXPECT_TRUE(has_p) << "DESCRIBE LABEL __anon__ has no 'p': the CREATE had not registered its weak key yet";

    auto label = execCypher("DESCRIBE LABEL Race");
    ASSERT_TRUE(label.error.empty()) << label.error;
    EXPECT_TRUE(label.rows.empty()) << "DML must not declare label columns";

    auto value = execCypher("MATCH (n:Race) RETURN n.p");
    ASSERT_TRUE(value.error.empty()) << value.error;
    ASSERT_EQ(value.rows.size(), 1u);
    EXPECT_EQ(value.rows[0].values()->at(0).get_int_val(), 1);
}

/// Property type names accepted on the declaration path (shell `:create-label`,
/// `createLabel` RPC) must cover the array kinds as well as the scalars.
TEST_F(RpcIntegrationTest, ParsePropertyTypeCoversArraysAndScalars) {
    using eugraph::service::thrift::parsePropertyType;
    using eugraph::thrift_service::PropertyType;

    EXPECT_EQ(parsePropertyType("BOOL"), PropertyType::BOOL);
    EXPECT_EQ(parsePropertyType("INT64"), PropertyType::INT64);
    EXPECT_EQ(parsePropertyType("int"), PropertyType::INT64);
    EXPECT_EQ(parsePropertyType("INTEGER"), PropertyType::INT64);
    EXPECT_EQ(parsePropertyType("DOUBLE"), PropertyType::DOUBLE);
    EXPECT_EQ(parsePropertyType("FLOAT"), PropertyType::DOUBLE);
    EXPECT_EQ(parsePropertyType("STRING"), PropertyType::STRING);
    EXPECT_EQ(parsePropertyType("DATETIME"), PropertyType::DATETIME);
    EXPECT_EQ(parsePropertyType("DATE"), PropertyType::DATETIME);
    EXPECT_EQ(parsePropertyType("TIME"), PropertyType::TIME);
    EXPECT_EQ(parsePropertyType("DURATION"), PropertyType::DURATION);

    // Arrays: both spellings of the scalar prefix, and the bracket suffix form.
    EXPECT_EQ(parsePropertyType("INT64_ARRAY"), PropertyType::INT64_ARRAY);
    EXPECT_EQ(parsePropertyType("INTEGER_ARRAY"), PropertyType::INT64_ARRAY);
    EXPECT_EQ(parsePropertyType("INT64[]"), PropertyType::INT64_ARRAY);
    EXPECT_EQ(parsePropertyType("DOUBLE_ARRAY"), PropertyType::DOUBLE_ARRAY);
    EXPECT_EQ(parsePropertyType("FLOAT_ARRAY"), PropertyType::DOUBLE_ARRAY);
    EXPECT_EQ(parsePropertyType("STRING_ARRAY"), PropertyType::STRING_ARRAY);
    EXPECT_EQ(parsePropertyType("STRING[]"), PropertyType::STRING_ARRAY);
    EXPECT_EQ(parsePropertyType("DATETIME_ARRAY"), PropertyType::DATETIME_ARRAY);
    EXPECT_EQ(parsePropertyType("DATE_TIME_ARRAY"), PropertyType::DATETIME_ARRAY);
    EXPECT_EQ(parsePropertyType("TIME_ARRAY"), PropertyType::TIME_ARRAY);
    EXPECT_EQ(parsePropertyType("DURATION_ARRAY"), PropertyType::DURATION_ARRAY);

    // Case-insensitive, and unknown input still falls back to STRING.
    EXPECT_EQ(parsePropertyType("string_array"), PropertyType::STRING_ARRAY);
    EXPECT_EQ(parsePropertyType("who_knows"), PropertyType::STRING);
}

// ==================== thread model / latency regressions ====================

/// Request/response RPCs must not pay the fbthrift WriteBatcher stall. The
/// production server keeps the handler executor on the network IO pool; if
/// that changes (e.g. moving the handler to the compute pool), each of these
/// calls would jump from ~1ms to 5-7s.
TEST_F(RpcIntegrationTest, RequestResponseRpcHasNoMultiSecondStall) {
    // Warm up the connection/thread manager.
    for (int i = 0; i < 2; ++i)
        (void)client_->listLabels("default");

    std::vector<double> ms;
    ms.reserve(20);
    for (int i = 0; i < 20; ++i) {
        const auto t0 = Clock::now();
        (void)client_->listLabels("default");
        ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    std::sort(ms.begin(), ms.end());
    const double p50 = ms[ms.size() / 2];
    const double p100 = ms.back();
    EXPECT_LT(p50, 1000.0) << "median request/response latency regressed to " << p50 << "ms";
    EXPECT_LT(p100, 2000.0) << "request/response latency outlier: " << p100 << "ms";
}

/// The query path offloads planning + operator execution to the compute pool
/// and hops only the batches back to the stream loop. It must keep producing
/// rows without a multi-second stall. (Thread attribution of the operator
/// generator is covered by tests/test_query_stream_hop.cpp.)
TEST_F(RpcIntegrationTest, StreamingQueryCompletesWithoutStall) {
    const auto t0 = Clock::now();
    auto result = execCypher("UNWIND range(1, 3000) AS x RETURN x");
    const auto elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    ASSERT_TRUE(result.error.empty()) << result.error;
    ASSERT_EQ(result.rows.size(), 3000u);
    EXPECT_LT(elapsed_ms, 5000.0) << "streaming query took " << elapsed_ms << "ms";
}

#if defined(_WIN32)
uint16_t findFreeLoopbackPort() {
    const SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET)
        return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
            port = ntohs(addr.sin_port);
    }
    ::closesocket(fd);
    return port;
}

SOCKET connectLoopback(uint16_t port) {
    const SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET)
        return INVALID_SOCKET;
    DWORD timeout_ms = 3000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(fd);
        return INVALID_SOCKET;
    }
    return fd;
}

bool sendBoltHandshake51(SOCKET fd) {
    const uint8_t request[20] = {0x60, 0x60, 0xb0, 0x17, 0x00, 0x00, 0x01, 0x05, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    int sent = 0;
    while (sent < static_cast<int>(sizeof(request))) {
        const int n = ::send(fd, reinterpret_cast<const char*>(request) + sent, sizeof(request) - sent, 0);
        if (n <= 0)
            return false;
        sent += n;
    }
    uint8_t reply[4] = {};
    int received = 0;
    while (received < static_cast<int>(sizeof(reply))) {
        const int n = ::recv(fd, reinterpret_cast<char*>(reply) + received, sizeof(reply) - received, 0);
        if (n <= 0)
            return false;
        received += n;
    }
    return reply[0] == 0x00 && reply[1] == 0x00 && reply[2] == 0x01 && reply[3] == 0x05;
}

TEST_F(RpcIntegrationTest, BoltServerRepeatedStartPortConflictAndActiveConnectionStop) {
    const uint16_t port = findFreeLoopbackPort();
    ASSERT_NE(port, 0u);
    service::bolt::BoltServer server(*graph_service_, port, 4);
    ASSERT_NO_THROW(server.start());

    const SOCKET active = connectLoopback(port);
    ASSERT_NE(active, INVALID_SOCKET);
    ASSERT_TRUE(sendBoltHandshake51(active));

    // A second listener on the same port must fail and clean up its workers
    // without disturbing the existing listener.
    service::bolt::BoltServer conflicting(*graph_service_, port, 2);
    EXPECT_THROW(conflicting.start(), std::exception);
    const SOCKET probe = connectLoopback(port);
    ASSERT_NE(probe, INVALID_SOCKET);
    EXPECT_TRUE(sendBoltHandshake51(probe));
    ::closesocket(probe);

    // Stopping with an active connection closes it and returns without hanging.
    const auto stop_begin = Clock::now();
    EXPECT_NO_THROW(server.stop());
    EXPECT_LT(Clock::now() - stop_begin, std::chrono::seconds(5));
    uint8_t drain[4];
    const int closed = ::recv(active, reinterpret_cast<char*>(drain), sizeof(drain), 0);
    EXPECT_TRUE(closed == 0 || closed == SOCKET_ERROR);
    ::closesocket(active);
    EXPECT_EQ(server.port(), port);

    // The same server object can be started again after stop().
    ASSERT_NO_THROW(server.start());
    const SOCKET restarted = connectLoopback(port);
    ASSERT_NE(restarted, INVALID_SOCKET);
    EXPECT_TRUE(sendBoltHandshake51(restarted));
    ::closesocket(restarted);
    EXPECT_NO_THROW(server.stop());
}
#endif

} // anonymous namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    folly::Init init(&argc, &argv, /*removeFlags=*/false);
    return RUN_ALL_TESTS();
}

TEST_F(RpcIntegrationTest, ProfileSummaryIsSentOnFinalThriftBatch) {
    auto [meta, stream] = client_->executeCypher("PROFILE RETURN 1 AS x", "default");
    ASSERT_EQ(meta.columns()->size(), 1u);

    size_t rows = 0;
    std::optional<QueryProfile> profile;
    std::move(stream).subscribeInline([&](folly::Try<ResultRowBatch> batch) {
        if (!batch.hasValue())
            return;
        if (batch->profile().has_value())
            profile = *batch->profile();
        for (const auto& row : *batch->rows()) {
            EXPECT_EQ(row.values()->size(), 1u);
            ++rows;
        }
    });

    EXPECT_EQ(rows, 1u);
    ASSERT_TRUE(profile.has_value());
    EXPECT_EQ(profile->rows().value(), 1);
    ASSERT_FALSE(profile->roots()->empty());
    EXPECT_EQ(profile->roots()->front().operator_type().value(), "Project");
    EXPECT_GT(profile->execution_ms().value(), 0.0);
}
