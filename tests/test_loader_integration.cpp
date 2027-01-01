// Loader 端到端集成测试：schema JSON → 点 → 索引 → 边（主键解析）
//
// 这些用例的判据都必须在缺陷存在时失败：
//   - 属性落在 schema 键（主标签）下，行级标签只是额外标签；
//   - 主键唯一索引在装载期就可用（边端点靠它解析）；
//   - 复合主键按元组解析；
//   - 端点标签缺失/未声明主键 → 启动即报错，而不是运行期静默跳过边。
#include <gtest/gtest.h>

#include <folly/init/Init.h>

#include "graph/graph_manager.hpp"
#include "program/loader/batch_retry.hpp"
#include "program/loader/csv_loader.hpp"
#include "program/loader/loader_progress.hpp"
#include "program/shell/rpc_client.hpp"
#include "query/executor/query_executor.hpp"
#include "service/graph_service.hpp"
#include "service/thrift/eugraph_handler.hpp"
#include "service/thrift/gen-cpp2/eugraph_types.h"
#include "service/thrift/result_format.hpp"
#include "storage/data/async_graph_data_store.hpp"
#include "storage/data/sync_graph_data_store.hpp"
#include "storage/index/index_test_hooks.hpp"
#include "storage/io_scheduler.hpp"
#include "storage/meta/async_graph_meta_store.hpp"
#include "storage/meta/sync_graph_meta_store.hpp"
#include "storage/session/session_test_hooks.hpp"
#include "storage/wt_table_ops_test_hooks.hpp"

#include "test_platform.hpp"

#include <wiredtiger.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <folly/SocketAddress.h>
#include <folly/coro/BlockingWait.h>
#include <fstream>
#include <future>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include <thrift/lib/cpp2/server/ThriftServer.h>
#include <thrift/lib/cpp2/util/ScopedServerInterfaceThread.h>

using namespace eugraph;
using namespace eugraph::thrift_service;
using namespace folly::coro;

namespace {

class LoaderE2ETest : public ::testing::Test {
protected:
    std::string work_dir_;
    std::shared_ptr<GraphManager> graph_manager_;
    std::shared_ptr<service::GraphService> graph_service_;
    std::shared_ptr<service::thrift::EuGraphHandler> handler_;
    std::unique_ptr<apache::thrift::ScopedServerInterfaceThread> server_;
    std::unique_ptr<shell::EuGraphRpcClient> client_;

    void SetUp() override {
        // 唯一临时目录：不写死 /tmp（TMPDIR 可能不同），也不只用 getpid
        // （并行 ctest 下同进程多用例会共用同一路径）。
        auto tmpl = (std::filesystem::temp_directory_path() / "eugraph_loader_e2e_XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        ASSERT_NE(eugraph::test::makeTempDirTemplate(buf.data()), nullptr) << "mkdtemp failed: " << tmpl;
        work_dir_ = buf.data();
        std::filesystem::create_directories(work_dir_ + "/data");

        graph_manager_ = std::make_shared<GraphManager>();
        ASSERT_TRUE(graph_manager_->init(work_dir_ + "/db", 2, 2));

        graph_service_ = std::make_shared<service::GraphService>(*graph_manager_);
        handler_ = std::make_shared<service::thrift::EuGraphHandler>(*graph_service_);

        auto ts = std::make_shared<apache::thrift::ThriftServer>();
        // 显式 IPv4 回环：CI 容器里 IPv6 回环不一定可用，且失败信息会很含糊。
        ts->setAddress(folly::SocketAddress("127.0.0.1", 0));
        ts->setInterface(handler_);
        ts->setThreadManagerType(apache::thrift::ThriftServer::ThreadManagerType::SIMPLE);
        ts->setMaxFinishedDebugPayloadsPerWorker(0);
#if !defined(_WIN32)
        ts->setThreadManagerFromExecutor(ts->getIOThreadPool().get());
#endif
        server_ = std::make_unique<apache::thrift::ScopedServerInterfaceThread>(ts);

        client_ = std::make_unique<shell::EuGraphRpcClient>("127.0.0.1", server_->getPort());
        ASSERT_TRUE(client_->connect()) << "connect to 127.0.0.1:" << server_->getPort() << " failed";
    }

    void TearDown() override {
        index_hooks::clear();
        session_hooks::clear();
        wt_table_hooks::clear();
        client_.reset();
        // 这里刻意用 release() 而非 reset()：本夹具把 ThriftServer 的 thread manager
        // 换成了它自己的 IO 线程池，「析构」与「先 stop() 再析构」两种写法实测都会卡在
        // join 上。代价是每个用例泄漏一个事件循环线程（进程结束即回收，用例数封顶）。
        // 要根治得单独排查该 thread manager 的关闭顺序，不要在别处顺手改。
#if defined(_WIN32)
        // Windows: don't share the server's own IO pool as its thread manager;
        // the self-owning executor adapter deadlocks during ThriftServer cleanup,
        // and a leaked server thread races process exit. A normal SIMPLE thread
        // manager tears down cleanly and still executes the handler via the
        // shared compute pool / connection EventBase path under test.
        server_.reset();
#else
        (void)server_.release();
#endif
        handler_.reset();
        graph_service_.reset();
        graph_manager_->shutdown();
        graph_manager_.reset();
        std::filesystem::remove_all(work_dir_);
    }

    void writeFile(const std::string& rel, const std::string& content) {
        auto path = std::filesystem::path(work_dir_) / "data" / rel;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs << content;
    }

    void writeSchema(const std::string& content) {
        writeFile("../../schema.json", "placeholder"); // 占位，避免被当成数据文件
        std::filesystem::remove(std::filesystem::path(work_dir_) / "schema.json");
        std::ofstream ofs(std::filesystem::path(work_dir_) / "schema.json", std::ios::trunc);
        ofs << content;
    }

    loader::SchemaConfig loadConfig(bool strict_types = true) {
        return loader::loadSchemaConfig(std::filesystem::path(work_dir_) / "schema.json", work_dir_ + "/data",
                                        strict_types);
    }

    /// 执行 Cypher 并返回全部行（每行是格式化后的单元格文本）；查询报错时抛异常。
    std::vector<std::vector<std::string>> queryAll(const std::string& graph, const std::string& cypher) {
        auto [meta, stream] = client_->executeCypher(cypher, graph);
        (void)meta;
        auto gen = std::move(stream).toAsyncGenerator();
        std::vector<std::vector<std::string>> rows;
        folly::coro::blockingWait([&]() -> folly::coro::Task<void> {
            while (auto batch = co_await gen.next()) {
                for (const auto& row : *batch->rows()) {
                    std::vector<std::string> cells;
                    for (const auto& value : *row.values())
                        cells.push_back(eugraph::service::thrift::formatResultValue(value));
                    rows.push_back(std::move(cells));
                }
            }
        }());
        return rows;
    }

    /// 执行 Cypher 并返回「第一行第一列」的格式化文本；查询报错或空结果返回 nullopt。
    std::optional<std::string> querySingle(const std::string& cypher, const std::string& graph = "default") {
        try {
            auto rows = queryAll(graph, cypher);
            if (rows.empty() || rows.front().empty())
                return std::nullopt;
            return rows.front().front();
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }

    /// 走唯一装载管线（与 eugraph-loader 完全同一条路径，含建图/语句/预扫描）。
    std::string runLoad(const std::string& graph = "default") {
        auto config = loadConfig();
        config.graph = graph;
        loader::LoadOptions options;
        options.batch_size = 100;
        std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
        const auto result = loader::loadAll(clients, config, options);
        return "vertices=" + std::to_string(result.vertices_written) +
               " dup=" + std::to_string(result.vertices_duplicate) + " edges=" + std::to_string(result.edges_written) +
               " skipped=" + std::to_string(result.edges_skipped);
    }

    std::string indexState(const std::string& index_name) {
        for (const auto& row : queryAll("default", "SHOW INDEXES")) {
            if (!row.empty() && row[0].find(index_name) != std::string::npos && row.size() > 4)
                return row[4];
        }
        return {};
    }

    bool waitForIndexPublic(const std::string& index_name) {
        for (int i = 0; i < 100; ++i) {
            if (indexState(index_name).find("PUBLIC") != std::string::npos)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }
};

// ==================== 基础装载 + 主键解析 ====================

TEST_F(LoaderE2ETest, LoadsVerticesAndResolvesEdgesByPrimaryKey) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id|since\n1|2|2020\n2|1|2021\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv", "src": {"index": 0}, "dst": {"index": 1},
                                      "src_label": "person", "dst_label": "person",
                                      "columns": { "since": "INT64" } } ] }
    })");

    auto summary = runLoad();
    // 缺陷（端点解析不到）时 edges 会是 0、skipped 会是 2
    EXPECT_NE(summary.find("edges=2"), std::string::npos) << summary;
    EXPECT_NE(summary.find("skipped=0"), std::string::npos) << summary;

    auto count = querySingle("MATCH (a:person)-[:knows]->(b:person) RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "2");

    // 主键唯一索引让点查可走索引（结果正确即可验证索引里确实有条目）
    // 端点列同名（官方 LDBC 的写法），必须以 {"index": N} 区分；写成裸列名会被拒绝（歧义）。
    // 这条断言守住"两端点解析到同一列 ⇒ 全部写成自环"的回归。
    auto self_loops = querySingle("MATCH (a:person)-[:knows]->(b:person) WHERE a.id = b.id RETURN count(*)");
    ASSERT_TRUE(self_loops.has_value());
    EXPECT_EQ(*self_loops, "0");

    auto by_id = querySingle("MATCH (p:person {id: 2}) RETURN p.name");
    ASSERT_TRUE(by_id.has_value());
    EXPECT_NE(by_id->find("bob"), std::string::npos) << *by_id;
}

// ==================== 属性重命名 + 行级标签不抢主标签 ====================

TEST_F(LoaderE2ETest, RenamesPropertiesAndKeepsRowLabelAsExtra) {
    writeFile("place.csv", "id|name|url|type\n1|India|http://x|country\n2|Delhi|http://y|city\n");
    writeFile("person.csv", "id\n1\n");
    writeFile("person_located.csv", "Person.id|Place.id\n1|1\n1|2\n");
    writeSchema(R"({
      "nodes": { "place": [ { "file": "place.csv", "pk": "id",
                               "columns": { "id": "INT64", "name": "STRING", "url": "STRING" },
                               "label": [{ "header": "type" }] } ],
                  "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64" } } ] },
      "relationships": { "isLocatedIn": [ { "file": "person_located.csv", "src": "Person.id", "dst": "Place.id",
                                            "src_label": "person", "dst_label": "place" } ] }
    })");

    runLoad();

    // type 列只作行级标签 → 不产生属性；顶点带 [place, country/city] 两个标签
    auto country = querySingle("MATCH (n:country) RETURN count(*)");
    ASSERT_TRUE(country.has_value());
    EXPECT_EQ(*country, "1");

    // 属性在 schema 键（place）下，因此按 place 查得到
    auto by_place = querySingle("MATCH (n:place {name: 'India'}) RETURN count(*)");
    ASSERT_TRUE(by_place.has_value());
    EXPECT_EQ(*by_place, "1");

    // 行级标签同样能查到同一顶点
    auto by_country = querySingle("MATCH (n:country {name: 'India'}) RETURN count(*)");
    ASSERT_TRUE(by_country.has_value());
    EXPECT_EQ(*by_country, "1");

    // 边靠 place 的复合/单列唯一索引解析成功
    auto edges = querySingle("MATCH (:person)-[:isLocatedIn]->(:place) RETURN count(*)");
    ASSERT_TRUE(edges.has_value());
    EXPECT_EQ(*edges, "2");
}

TEST_F(LoaderE2ETest, RenamedPropertyKeepsSourceColumn) {
    writeFile("org.csv", "id|type|name\n7|company|Acme\n");
    writeSchema(R"({
      "nodes": { "organisation": [ { "file": "org.csv", "pk": "id",
                                      "columns": { "id": "INT64",
                                                   "kind": { "header": "type", "type": "STRING" },
                                                   "name": "STRING" },
                                      "label": [{ "header": "type" }] } ] },
      "relationships": {}
    })");
    runLoad();

    auto kind = querySingle("MATCH (o:organisation {kind: 'company'}) RETURN o.name");
    ASSERT_TRUE(kind.has_value());
    EXPECT_NE(kind->find("Acme"), std::string::npos) << *kind;
}

// ==================== 数据类型声明（不再靠推断） ====================

TEST_F(LoaderE2ETest, DeclaredTypesAreRespected) {
    writeFile("t.csv", "id|tags|score|flag\n1|a;b|1.5|true\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "t.csv", "pk": "id",
                               "columns": { "id": "INT64", "tags": "STRING[]",
                                            "score": "DOUBLE", "flag": "BOOL" } } ] },
      "relationships": {}
    })");
    runLoad();

    auto tags = querySingle("MATCH (t:thing) RETURN size(t.tags)");
    ASSERT_TRUE(tags.has_value());
    EXPECT_EQ(*tags, "2");
    auto score = querySingle("MATCH (t:thing) RETURN t.score");
    ASSERT_TRUE(score.has_value());
    EXPECT_NE(score->find("1.5"), std::string::npos) << *score;
}

// 判据：行级标签只是额外 tag，不应继承主标签的字段声明。修复前 City 会
// 复制 Place 的 name 字段，DESCRIBE LABEL City 有行、n::City.name 返回 null。
TEST_F(LoaderE2ETest, RowTagsHaveNoPropertySchema) {
    writeFile("place.csv", "id|name|type\n1|Delhi|city\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "place.csv", "pk": "id",
                               "columns": { "id": "INT64", "name": "STRING", "type": "STRING" },
                               "label": [ { "header": "type", "case": "capitalize" } ] } ] },
      "relationships": {}
    })");
    runLoad();

    auto cityFields = queryAll("default", "DESCRIBE LABEL City");
    EXPECT_TRUE(cityFields.empty()) << "City 是行级 tag，不应拥有字段声明";
    auto placeFields = queryAll("default", "DESCRIBE LABEL Place");
    EXPECT_FALSE(placeFields.empty()) << "主标签 Place 应保留字段声明";

    auto weak = querySingle("MATCH (n:City) RETURN n.name");
    ASSERT_TRUE(weak.has_value());
    EXPECT_NE(weak->find("Delhi"), std::string::npos) << *weak;

    auto placeStrong = querySingle("MATCH (n:City) RETURN n::Place.name");
    ASSERT_TRUE(placeStrong.has_value());
    EXPECT_NE(placeStrong->find("Delhi"), std::string::npos) << *placeStrong;

    // City 没有 name 字段，强类型访问应在绑定期失败，而不是返回 null。
    auto cityStrong = querySingle("MATCH (n:City) RETURN n::City.name");
    EXPECT_FALSE(cityStrong.has_value()) << "City 无字段，n::City.name 应报错";
}

// ==================== 复合主键 ====================

TEST_F(LoaderE2ETest, CompositePrimaryKeyResolvesEndpoints) {
    // membership 由 (tenantId, userId) 唯一确定；同一 userId 不同 tenant 是两个顶点
    writeFile("membership.csv", "tenant|id\n1|5\n2|5\n");
    writeFile("user.csv", "id|name\n5|alice\n");
    writeFile("belongs.csv", "tenant|id|uid\n1|5|5\n2|5|5\n");
    writeSchema(R"({
      "nodes": { "membership": [ { "file": "membership.csv", "pk": ["tenantId", "userId"],
                                    "columns": { "tenantId": { "header": "tenant", "type": "STRING" },
                                                 "userId": { "header": "id", "type": "INT64" } } } ],
                  "user": [ { "file": "user.csv", "pk": "id",
                              "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "belongsTo": [ { "file": "belongs.csv",
                                          "src": [ "tenant", "id" ],
                                          "dst": "uid",
                                          "src_label": "membership", "dst_label": "user" } ] }
    })");

    auto summary = runLoad();
    // 复合键元组顺序错位时端点会全部解析不到
    EXPECT_NE(summary.find("edges=2"), std::string::npos) << summary;
    EXPECT_NE(summary.find("skipped=0"), std::string::npos) << summary;

    auto memberships = querySingle("MATCH (m:membership) RETURN count(*)");
    ASSERT_TRUE(memberships.has_value());
    EXPECT_EQ(*memberships, "2"); // 同一 userId 不同 tenant 都保留

    auto edges = querySingle("MATCH (:membership)-[:belongsTo]->(:user) RETURN count(*)");
    ASSERT_TRUE(edges.has_value());
    EXPECT_EQ(*edges, "2");
}

// ==================== 严格唯一：重复主键让装载失败 ====================

TEST_F(LoaderE2ETest, DuplicatePrimaryKeyFailsLoad) {
    writeFile("p.csv", "id|name\n1|first\n1|second\n2|third\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    try {
        auto summary = runLoad();
        FAIL() << "duplicate primary key must fail the load: " << summary;
    } catch (const std::exception& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("p.csv"), std::string::npos) << message;
        EXPECT_NE(message.find("unique"), std::string::npos) << message;
    }

    // 重复键发生在唯一索引写入时，整个批量事务必须回滚。
    auto count = querySingle("MATCH (p:person) RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "0");
}

TEST_F(LoaderE2ETest, IntraFileBatchesUseMultipleConnections) {
    writeFile("p.csv", "id|name\n1|alice\n2|bob\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    config.graph = "default";
    (void)loader::ensureGraph(*client_, "default");
    loader::createLabels(*client_, config);

    auto second_client = std::make_unique<shell::EuGraphRpcClient>("127.0.0.1", server_->getPort());
    ASSERT_TRUE(second_client->connect());
    std::vector<shell::EuGraphRpcClient*> clients{client_.get(), second_client.get()};

    // 阻塞第一个 batch 的 commit，观察第二个 batch 是否能在第一条连接尚未返回时进入提交。
    std::promise<void> release_first;
    auto release_future = release_first.get_future().share();
    std::promise<void> first_commit;
    std::promise<void> second_commit;
    auto first_future = first_commit.get_future();
    auto second_future = second_commit.get_future();
    std::atomic<int> commits{0};
    session_hooks::install([&](std::string_view point) {
        if (point != "commit.before_wt")
            return 0;
        const int n = ++commits;
        if (n == 1) {
            first_commit.set_value();
            release_future.wait();
        } else if (n == 2) {
            second_commit.set_value();
        }
        return 0;
    });

    std::pair<int64_t, int64_t> loaded{};
    std::exception_ptr failure;
    std::thread loading([&] {
        try {
            loader::BatchRetryGate retry_gate;
            loaded = loader::loadVertices(clients, config, /*batch_size=*/1, nullptr, &retry_gate);
        } catch (...) {
            failure = std::current_exception();
        }
    });
    const bool saw_first = first_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    const bool saw_second = second_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    release_first.set_value();
    loading.join();
    session_hooks::clear();

    if (failure)
        std::rethrow_exception(failure);
    ASSERT_TRUE(saw_first);
    ASSERT_TRUE(saw_second) << "两个 batch 没有同时在途（文件内并发未生效）";
    EXPECT_EQ(loaded.first, 2);
    auto count = querySingle("MATCH (p:person) RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "2");
}

TEST_F(LoaderE2ETest, DuplicatePrimaryKeyAcrossConcurrentBatchesFailsLoad) {
    writeFile("p.csv", "id|name\n1|first\n1|second\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");

    auto second_client = std::make_unique<shell::EuGraphRpcClient>("127.0.0.1", server_->getPort());
    ASSERT_TRUE(second_client->connect());
    std::vector<shell::EuGraphRpcClient*> clients{client_.get(), second_client.get()};

    auto config = loadConfig();
    config.graph = "default";
    loader::LoadOptions options;
    options.batch_size = 1;
    try {
        auto result = loader::loadAll(clients, config, options);
        FAIL() << "duplicate primary key across batches must fail; vertices=" << result.vertices_written;
    } catch (const std::exception& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("p.csv"), std::string::npos) << message;
        EXPECT_NE(message.find("unique"), std::string::npos) << message;
    }
}

TEST_F(LoaderE2ETest, DuplicatePrimaryKeyAcrossFilesFailsAfterEarlierFileCommits) {
    writeFile("p1.csv", "id|name\n1|first\n");
    writeFile("p2.csv", "id|name\n1|second\n");
    writeSchema(R"({
      "nodes": { "person": [
        { "file": "p1.csv", "pk": "id", "columns": { "id": "INT64", "name": "STRING" } },
        { "file": "p2.csv", "pk": "id", "columns": { "id": "INT64", "name": "STRING" } }
      ] },
      "relationships": {}
    })");

    try {
        auto summary = runLoad();
        FAIL() << "duplicate primary key across files must fail: " << summary;
    } catch (const std::exception& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("p2.csv"), std::string::npos) << message;
        EXPECT_NE(message.find("unique"), std::string::npos) << message;
    }

    // 文件之间按文件边界提交，第一份文件已提交的数据保留；第二份文件失败。
    auto count = querySingle("MATCH (p:person) RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "1");
}

// ==================== 配置校验：启动即报错 ====================

TEST_F(LoaderE2ETest, RejectsEndpointLabelWithoutPrimaryKey) {
    writeFile("a.csv", "id|name\n1|x\n");
    writeFile("b.csv", "id|a_id\n1|1\n");
    // thing 未声明主键 → 被边引用时必须报错（缺陷存在时会静默按 0 端点写入或跳过整份边文件）
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "a.csv", "columns": { "id": "INT64", "name": "STRING" } } ],
                  "edge":  [ { "file": "b.csv", "pk": "id",
                               "columns": { "id": "INT64", "a_id": "INT64" } } ] },
      "relationships": { "rel": [ { "file": "b.csv", "src": "id", "dst": "a_id",
                                    "src_label": "edge", "dst_label": "thing" } ] }
    })");
    try {
        loadConfig();
        FAIL() << "expected missing primary key on referenced label to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("primary key"), std::string::npos) << e.what();
    }
}

TEST_F(LoaderE2ETest, RejectsUndeclaredEndpointLabel) {
    writeFile("a.csv", "id|ref\n1|1\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "a.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": { "rel": [ { "file": "a.csv", "src": "id", "dst": "ref",
                                    "src_label": "thing", "dst_label": "nonexistent" } ] }
    })");
    try {
        loadConfig();
        FAIL() << "expected undeclared endpoint label to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("not declared"), std::string::npos) << e.what();
    }
}

TEST_F(LoaderE2ETest, RejectsPrimaryKeyNotDeclaredInColumns) {
    writeFile("a.csv", "id\n1\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "a.csv", "pk": "nope", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    try {
        loadConfig();
        FAIL() << "expected pk referencing an undeclared property to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("not declared"), std::string::npos) << e.what();
    }
}

TEST_F(LoaderE2ETest, RejectsMissingDataFile) {
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "missing.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    try {
        loadConfig();
        FAIL() << "expected missing data file to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("not found"), std::string::npos) << e.what();
    }
}

// ==================== strict / 非 strict（--no-schema-strict） ====================

TEST_F(LoaderE2ETest, StrictRejectsUndeclaredColumns) {
    writeFile("p.csv", "id|name|score\n1|alice|7\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    try {
        loadConfig();
        FAIL() << "expected undeclared columns to be rejected in strict mode";
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("not declared"), std::string::npos) << msg;
        EXPECT_NE(msg.find("name"), std::string::npos) << msg; // 必须指出具体列名
        EXPECT_NE(msg.find("score"), std::string::npos) << msg;
    }
}

TEST_F(LoaderE2ETest, NonStrictInfersUndeclaredColumns) {
    writeFile("p.csv", "id|name|score\n1|alice|7\n2|bob|9\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig(/*strict_types=*/false);
    // 未声明的列被补上：name=STRING（非全整数），score=INT64（全整数）
    const auto& merged = config.merged_properties.at("person");
    auto type_of = [&](const std::string& prop) -> std::optional<loader::CsvColumnType> {
        for (const auto& c : merged)
            if (c.name == prop)
                return c.type;
        return std::nullopt;
    };
    ASSERT_TRUE(type_of("name").has_value());
    EXPECT_EQ(*type_of("name"), loader::CsvColumnType::STRING);
    ASSERT_TRUE(type_of("score").has_value());
    EXPECT_EQ(*type_of("score"), loader::CsvColumnType::INT64);
}

TEST_F(LoaderE2ETest, MalformedCsvRowIsRejectedByPrescanBeforeGraphCreation) {
    writeFile("p.csv", "id|name\n1|alice\n2|bob|extra\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    // schema 校验只读表头：表头合法时不应在解析阶段扫完数据行。
    auto config = loadConfig();
    ASSERT_FALSE(config.vertex_files.empty());
    config.graph = "malformed_csv_graph";

    loader::LoadOptions options;
    options.batch_size = 100;
    std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
    EXPECT_THROW(loader::loadAll(clients, config, options), std::runtime_error);

    bool graph_exists = false;
    for (const auto& info : client_->listGraphs())
        if (*info.name() == "malformed_csv_graph")
            graph_exists = true;
    // 预扫描必须在 ensureGraph / DDL / 写数据之前暴露畸形 CSV。
    EXPECT_FALSE(graph_exists);
}

TEST_F(LoaderE2ETest, PrevalidateCsvOffSkipsPrescanBeforeGraphCreation) {
    writeFile("p.csv", "id|name\n1|alice\n2|bob|extra\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    ASSERT_FALSE(config.vertex_files.empty());
    config.graph = "off_prevalidate_graph";

    loader::LoadOptions options;
    options.batch_size = 100;
    options.prevalidate_csv = false;
    std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
    EXPECT_THROW(loader::loadAll(clients, config, options), std::runtime_error);
    EXPECT_EQ(config.vertex_files.front().expected_rows, loader::kRowsUnknown);

    bool graph_exists = false;
    for (const auto& info : client_->listGraphs())
        if (*info.name() == "off_prevalidate_graph")
            graph_exists = true;
    // 关闭预校验后，格式错误不再保证发生在 ensureGraph/DDL 之前。
    EXPECT_TRUE(graph_exists);
}

TEST_F(LoaderE2ETest, PrevalidateCsvOffLoadsWithUnknownPlanRows) {
    writeFile("p.csv", "id|name\n1|alice\n2|bob\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    config.graph = "off_valid_graph";

    std::ostringstream out;
    loader::ProgressReporter progress(loader::ProgressMode::PLAIN, out);
    loader::LoadOptions options;
    options.batch_size = 100;
    options.prevalidate_csv = false;
    options.progress = &progress;
    std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
    const auto result = loader::loadAll(clients, config, options);
    EXPECT_EQ(result.vertices_written, 2);
    EXPECT_EQ(config.vertex_files.front().expected_rows, loader::kRowsUnknown);
    const std::string text = out.str();
    EXPECT_NE(text.find("? rows"), std::string::npos) << text;
    EXPECT_NE(text.find("rows unknown"), std::string::npos) << text;
}

// ==================== 文件级 delimiter 覆盖 ====================

// 判据：同一批文件用**不同分隔符**，全局默认只对其中一个成立。
// 若文件级覆盖没生效，另一个文件会整体被当成单列 → 列数校验失败或字段对不上。
TEST_F(LoaderE2ETest, PerFileDelimiterOverridesGlobal) {
    writeFile("a.csv", "id|name\n1|alice\n"); // 用全局默认 '|'
    writeFile("b.csv", "id::score\n2::99\n"); // 用文件级 '::'（多字符）
    writeSchema(R"({
      "delimiter": "|",
      "nodes": {
        "person": [ { "file": "a.csv", "pk": "id",
                      "columns": { "id": "INT64", "name": "STRING" } } ],
        "thing":  [ { "file": "b.csv", "pk": "id", "delimiter": "::",
                      "columns": { "id": "INT64", "score": "INT64" } } ]
      },
      "relationships": {}
    })");
    auto summary = runLoad();
    EXPECT_NE(summary.find("vertices=2"), std::string::npos) << summary;

    auto name = querySingle("MATCH (p:person) RETURN p.name");
    ASSERT_TRUE(name.has_value());
    EXPECT_NE(name->find("alice"), std::string::npos) << *name;

    // '::' 被整体当作分隔符：score 必须是 99（若被逐字符切分则解析不出这个值）
    auto score = querySingle("MATCH (t:thing) RETURN t.score");
    ASSERT_TRUE(score.has_value());
    EXPECT_NE(score->find("99"), std::string::npos) << *score;
}

// ==================== 文件级 date_format 覆盖 ====================

// 判据：两个文件的时间列单位不同（ms / s），各自按自己的 date_format 解析。
// 期望值来自外部换算（1700000000s == 1700000000000ms），不是自己推断。
TEST_F(LoaderE2ETest, PerFileDateFormatOverridesGlobal) {
    writeFile("ms.csv", "id|creationDate\n1|1700000000000\n");
    writeFile("sec.csv", "id|creationDate\n2|1700000000\n");
    writeSchema(R"({
      "date_format": "epoch_ms",
      "nodes": {
        "msEvent":  [ { "file": "ms.csv", "pk": "id",
                        "columns": { "id": "INT64", "creationDate": "DATETIME" } } ],
        "secEvent": [ { "file": "sec.csv", "pk": "id", "date_format": "epoch_s",
                        "columns": { "id": "INT64", "creationDate": "DATETIME" } } ]
      },
      "relationships": {}
    })");
    auto summary = runLoad();
    EXPECT_NE(summary.find("vertices=2"), std::string::npos) << summary;

    // 两个文件写的是**同一时刻**（1700000000000ms == 1700000000s）。
    // 判据用外部换算：正确解析时二者相差 0 毫秒；若文件级 date_format 未生效
    // （sec.csv 被按 epoch_ms 解释），差值会是 1699999998300 秒级的巨大偏移。
    auto diff = querySingle("MATCH (a:msEvent), (b:secEvent) "
                            "RETURN duration.inSeconds(b.creationDate, a.creationDate).seconds");
    ASSERT_TRUE(diff.has_value()) << "duration.inSeconds 查询失败（时间列可能未解析）";
    ASSERT_EQ(diff->find("null"), std::string::npos) << "时间列为 null: " << *diff;
    // 必须解析成**数值 0**：不能用 find('0') 之类的子串判断
    // （错误解析得到的 1698300000 也含 '0'，会被误判为通过）。
    int64_t seconds = -1;
    try {
        seconds = std::stoll(*diff);
    } catch (const std::exception&) {
        FAIL() << "差值的返回值无法解析为整数: " << *diff;
    }
    EXPECT_EQ(seconds, 0) << "两个文件的时间未解析为同一时刻（文件级 date_format 未生效）: " << *diff;
}

// ==================== undeclared_files ====================

TEST_F(LoaderE2ETest, UndeclaredFilesIgnoreSuppressesFailure) {
    writeFile("a.csv", "id\n1\n");
    writeFile("extra.csv", "id\n1\n");
    writeSchema(R"({
      "undeclared_files": "ignore",
      "nodes": { "thing": [ { "file": "a.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    EXPECT_EQ(config.undeclared_files, "ignore");
    // 未声明文件仍能被列出（只是调用方不再据此失败）
    EXPECT_EQ(loader::findUndeclaredCsvFiles(config).size(), 1u);
}

TEST_F(LoaderE2ETest, UndeclaredFilesDefaultsToError) {
    writeFile("a.csv", "id\n1\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "a.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    EXPECT_EQ(loadConfig().undeclared_files, "error");
}

TEST_F(LoaderE2ETest, RejectsBadDelimiterInSchema) {
    writeFile("a.csv", "id\n1\n");
    writeSchema(R"({
      "delimiter": "   ",
      "nodes": { "thing": [ { "file": "a.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    EXPECT_THROW(loadConfig(), std::runtime_error);
}

// ==================== 多来源行级标签（label 数组） ====================

// 判据：一个文件两个列各自贡献标签。只支持单列时 tier 那个标签根本不存在。
TEST_F(LoaderE2ETest, MultipleLabelColumnsEachContribute) {
    writeFile("p.csv", "id|name|type|tier\n1|Delhi|city|gold\n2|India|country|silver\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "p.csv", "pk": "id",
                               "columns": { "id": "INT64", "name": "STRING", "type": "STRING", "tier": "STRING" },
                               "label": [ { "header": "type", "case": "capitalize" },
                                          { "header": "tier", "case": "capitalize" } ] } ] },
      "relationships": {}
    })");
    runLoad();

    // 两个来源都生效
    auto both = querySingle("MATCH (n:City:Gold) RETURN count(n)");
    ASSERT_TRUE(both.has_value()) << "City/Tier 标签未同时生效";
    EXPECT_EQ(*both, "1");

    // 第二个来源（tier）单独也能查到 —— 单列实现下这里必然是 0
    auto tier = querySingle("MATCH (n:Silver) RETURN count(n)");
    ASSERT_TRUE(tier.has_value());
    EXPECT_EQ(*tier, "1");

    auto country = querySingle("MATCH (n:Country) RETURN count(n)");
    ASSERT_TRUE(country.has_value());
    EXPECT_EQ(*country, "1");
}

// 判据：静态标签与列来源混合（你选定的写法）。
TEST_F(LoaderE2ETest, StaticAndColumnSourcesMix) {
    writeFile("p.csv", "id|type\n1|city\n2|country\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "p.csv", "pk": "id",
                               "columns": { "id": "INT64", "type": "STRING" },
                               "label": [ { "derived": ["Entity"] },
                                          { "header": "type", "case": "capitalize" } ] } ] },
      "relationships": {}
    })");
    runLoad();

    // 每个顶点都带静态标签 Entity，同时各自带列来源的标签
    auto entity = querySingle("MATCH (n:Entity) RETURN count(n)");
    ASSERT_TRUE(entity.has_value());
    EXPECT_EQ(*entity, "2");
    auto combo = querySingle("MATCH (n:Entity:City) RETURN count(n)");
    ASSERT_TRUE(combo.has_value());
    EXPECT_EQ(*combo, "1");
}

// 判据：多个来源产出同名标签时**去重**（不去重会变成 2 个标签，但 Cypher 的
// :City 查询仍返回 1 个顶点，所以这里用 labels() 的基数来判断）。
TEST_F(LoaderE2ETest, DuplicateRowLabelsAreDeduplicated) {
    writeFile("p.csv", "id|type\n1|city\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "p.csv", "pk": "id",
                               "columns": { "id": "INT64", "type": "STRING" },
                               "label": [ { "derived": ["City"] },
                                          { "header": "type", "case": "capitalize" } ] } ] },
      "relationships": {}
    })");
    runLoad();

    auto n = querySingle("MATCH (n:Place) RETURN size(labels(n))");
    ASSERT_TRUE(n.has_value()) << "labels() 查询失败";
    EXPECT_EQ(*n, "2") << "应为 [Place, City]（City 只出现一次）: " << *n;
}

// 判据：列值等于主标签名时丢弃，不重复贴主标签。
TEST_F(LoaderE2ETest, RowLabelEqualToPrimaryIsDropped) {
    writeFile("p.csv", "id|type\n1|place\n2|city\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "p.csv", "pk": "id",
                               "columns": { "id": "INT64", "type": "STRING" },
                               "label": [ { "header": "type", "case": "capitalize" } ] } ] },
      "relationships": {}
    })");
    runLoad();

    auto rows = querySingle("MATCH (n:Place {id: 1}) RETURN size(labels(n))");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(*rows, "1") << "type=place 行不应产生额外标签: " << *rows;
}

// 判据：index 与 header 两种写法对同一份数据结果**逐项相等**。
TEST_F(LoaderE2ETest, LabelByIndexEqualsLabelByHeader) {
    writeFile("by_header.csv", "id|type\n1|city\n2|country\n");
    writeFile("by_index.csv", "id|type\n1|city\n2|country\n");
    writeSchema(R"({
      "nodes": {
        "A": [ { "file": "by_header.csv", "pk": "id", "columns": { "id": "INT64", "type": "STRING" },
                 "label": [ { "header": "type", "case": "capitalize" } ] } ],
        "B": [ { "file": "by_index.csv", "pk": "id", "columns": { "id": "INT64", "type": "STRING" },
                 "label": [ { "index": 1, "case": "capitalize" } ] } ]
      },
      "relationships": {}
    })");
    runLoad();

    for (const char* lab : {"City", "Country"}) {
        auto a = querySingle(std::string("MATCH (n:A:") + lab + ") RETURN count(n)");
        auto b = querySingle(std::string("MATCH (n:B:") + lab + ") RETURN count(n)");
        ASSERT_TRUE(a.has_value()) << lab;
        ASSERT_TRUE(b.has_value()) << lab;
        EXPECT_EQ(*a, *b) << lab << " 的 header 与 index 写法结果不一致";
    }
}

// 判据：同名表头必须能出两个不同标签（neo4j :LABEL|:LABEL 惯例），
// 且只用 header 时应报错提示改 index。
TEST_F(LoaderE2ETest, DuplicateHeaderLabelsRequireIndex) {
    writeFile("p.csv", "id|:LABEL|:LABEL\n1|Comment|Message\n");
    writeSchema(R"({
      "nodes": { "Comment": [ { "file": "p.csv", "pk": "id",
                                 "columns": { "id": "INT64" },
                                 "label": [ { "index": 1 }, { "index": 2 } ] } ] },
      "relationships": {}
    })");
    auto summary = runLoad();
    EXPECT_NE(summary.find("vertices=1"), std::string::npos) << summary;

    auto n = querySingle("MATCH (n:Comment:Message) RETURN count(n)");
    ASSERT_TRUE(n.has_value()) << "两个 :LABEL 列未同时生效";
    EXPECT_EQ(*n, "1");

    // 只用 header 指向重名列 → 报错并提示用 index
    writeFile("q.csv", "id|:LABEL|:LABEL\n1|X|Y\n");
    writeSchema(R"({
      "nodes": { "Comment": [ { "file": "q.csv", "pk": "id",
                                 "columns": { "id": "INT64" },
                                 "label": [ { "header": ":LABEL" } ] } ] },
      "relationships": {}
    })");
    try {
        loadConfig();
        FAIL() << "expected duplicate header without index to be rejected";
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("appears 2 times"), std::string::npos) << msg;
        EXPECT_NE(msg.find("index"), std::string::npos) << msg;
    }
}

// 判据：旧的对象写法被明确拒绝，且报错里带上改法。
TEST_F(LoaderE2ETest, ObjectLabelFormIsRejectedWithMigrationHint) {
    writeFile("p.csv", "id|type\n1|city\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "p.csv", "pk": "id",
                               "columns": { "id": "INT64", "type": "STRING" },
                               "label": { "header": "type", "case": "capitalize" } } ] },
      "relationships": {}
    })");
    try {
        loadConfig();
        FAIL() << "expected object form of 'label' to be rejected";
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("must be an array"), std::string::npos) << msg;
        EXPECT_NE(msg.find("Write it as"), std::string::npos) << msg;
    }
}

// 判据：元素内 derived 与 header 同时给出必须报错（旧写法是静默取 derived）。
TEST_F(LoaderE2ETest, DerivedAndHeaderTogetherAreRejected) {
    writeFile("p.csv", "id|type\n1|city\n");
    writeSchema(R"({
      "nodes": { "Place": [ { "file": "p.csv", "pk": "id",
                               "columns": { "id": "INT64", "type": "STRING" },
                               "label": [ { "derived": ["City"], "header": "type" } ] } ] },
      "relationships": {}
    })");
    try {
        loadConfig();
        FAIL() << "expected derived+header combination to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("mutually exclusive"), std::string::npos) << e.what();
    }
}

TEST_F(LoaderE2ETest, ReportsUndeclaredCsvFiles) {
    writeFile("a.csv", "id\n1\n");
    writeFile("extra.csv", "id\n1\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "a.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    auto undeclared = loader::findUndeclaredCsvFiles(config);
    ASSERT_EQ(undeclared.size(), 1u);
    EXPECT_EQ(undeclared[0], "extra.csv");
}

// ==================== CSV 读取能力（BOM / 引号 / 分隔符） ====================

TEST_F(LoaderE2ETest, HandlesBomAndQuotedFields) {
    writeFile("p.csv", "\xEF\xBB\xBFid|name|note\n1|\"a|b\"|\"say \"\"hi\"\"\"\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING", "note": "STRING" } } ] },
      "relationships": {}
    })");
    auto summary = runLoad();
    EXPECT_NE(summary.find("vertices=1"), std::string::npos) << summary;

    auto name = querySingle("MATCH (p:person) RETURN p.name");
    ASSERT_TRUE(name.has_value());
    EXPECT_NE(name->find("a|b"), std::string::npos) << *name;
}

// 分隔符现在来自 schema（不再有 --delimiter）
TEST_F(LoaderE2ETest, HandlesCommaDelimiterFromSchema) {
    writeFile("p.csv", "id,name\n1,alice\n");
    writeSchema(R"({
      "delimiter": ",",
      "nodes": { "person": [ { "file": "p.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    loader::createLabels(*client_, config);
    loader::createPrimaryKeyIndexes(*client_, config);
    std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
    auto [w, d] = loader::loadVertices(clients, config, 100);
    EXPECT_EQ(w, 1);
    EXPECT_EQ(d, 0);
    auto name = querySingle("MATCH (p:person) RETURN p.name");
    ASSERT_TRUE(name.has_value());
    EXPECT_NE(name->find("alice"), std::string::npos) << *name;
}

} // namespace

// ==================== 端点列引用（两种写法）与三条校验 ====================

// 列名重复时必须显式给列号：裸列名一律拒绝（"别猜"）。
TEST_F(LoaderE2ETest, RejectsAmbiguousEndpointColumnName) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id|since\n1|2|2020\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv", "src": "Person.id", "dst": "Person.id",
                                      "src_label": "person", "dst_label": "person",
                                      "columns": { "since": "INT64" } } ] }
    })");
    try {
        runLoad();
        FAIL() << "expected an ambiguous endpoint column name to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("ambiguous"), std::string::npos) << e.what();
        EXPECT_NE(std::string(e.what()).find("index"), std::string::npos) << e.what();
    }
}

// {"index": N} 选中第 N 列：3 点 2 边装成 (1,2)、(2,3)，自环为 0。
TEST_F(LoaderE2ETest, ResolvesEndpointByColumnIndex) {
    writeFile("person.csv", "id|name\n1|a\n2|b\n3|c\n");
    writeFile("knows.csv", "Person.id|Person.id|since\n1|2|2020\n2|3|2021\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv", "src": {"index": 0}, "dst": {"index": 1},
                                      "src_label": "person", "dst_label": "person",
                                      "columns": { "since": "INT64" } } ] }
    })");
    auto summary = runLoad();
    EXPECT_NE(summary.find("edges=2"), std::string::npos) << summary;
    auto self_loops = querySingle("MATCH (a:person)-[:knows]->(b:person) WHERE a.id = b.id RETURN count(*)");
    ASSERT_TRUE(self_loops.has_value());
    EXPECT_EQ(*self_loops, "0");
    auto from_one = querySingle("MATCH (a:person {id: 1})-[:knows]->(b:person) RETURN b.id");
    ASSERT_TRUE(from_one.has_value());
    EXPECT_EQ(*from_one, "2");
}

// src 与 dst 解析到同一列必须拒绝：自环只能来自数据，不能来自 schema 写错。
TEST_F(LoaderE2ETest, RejectsSrcAndDstResolvingToSameColumn) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id|since\n1|2|2020\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv", "src": {"index": 0}, "dst": {"index": 0},
                                      "src_label": "person", "dst_label": "person",
                                      "columns": { "since": "INT64" } } ] }
    })");
    try {
        runLoad();
        FAIL() << "expected src and dst resolving to the same column to be rejected";
    } catch (const std::exception& e) {
        // 两种拒法都算通过（都是 fail-closed，都不会静默写自环）：
        //   - 端点校验先跑：both resolve to column #0 ...；
        //   - 严格列校验先跑：该列第 2 次出现无人声明 ⇒ column(s) not declared。
        const std::string msg = e.what();
        EXPECT_TRUE(msg.find("both resolve to column") != std::string::npos ||
                    msg.find("not declared") != std::string::npos)
            << msg;
    }
}

// 复合端点不得共用列。
TEST_F(LoaderE2ETest, RejectsCollidingCompositeEndpoints) {
    writeFile("thing.csv", "a|b|c\n1|2|3\n");
    writeFile("edge.csv", "a|b|c\n1|2|3\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "a",
                               "columns": { "a": "INT64", "b": "INT64", "c": "INT64" } } ] },
      "relationships": { "rel": [ { "file": "edge.csv", "src": ["a","b"], "dst": ["b","c"],
                                    "src_label": "thing", "dst_label": "thing" } ] }
    })");
    try {
        runLoad();
        FAIL() << "expected colliding composite endpoints to be rejected";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("endpoint"), std::string::npos) << e.what();
    }
}

// ==================== 目标图：--graph 语义 ====================

TEST_F(LoaderE2ETest, CreatesRequestedGraphAndLoadsIntoIt) {
    writeFile("thing.csv", "id|name\n1|a\n2|b\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "id",
                              "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");

    // g2 在装载前不存在：没有「不存在则创建」这一步，装载本身就会报 Graph not found
    auto summary = runLoad("g2");
    EXPECT_NE(summary.find("vertices=2"), std::string::npos) << summary;

    bool created = false;
    for (const auto& info : client_->listGraphs()) {
        if (*info.name() == "g2")
            created = true;
    }
    EXPECT_TRUE(created) << "loadAll 没有创建目标图 'g2'";

    // 数据必须落在 g2（若图名被写死成 default，这里会查不到 label）
    auto in_g2 = querySingle("MATCH (n:thing) RETURN count(*)", "g2");
    ASSERT_TRUE(in_g2.has_value()) << "g2 里查不到 thing";
    EXPECT_EQ(*in_g2, "2");
}

TEST_F(LoaderE2ETest, RejectsAliasedOrEmptyGraphName) {
    // neo4j / system 是服务端对 default 的别名：拿它建图会让写入与查询落到不同的图上
    EXPECT_THROW(loader::ensureGraph(*client_, "neo4j"), std::runtime_error);
    EXPECT_THROW(loader::ensureGraph(*client_, "system"), std::runtime_error);
    EXPECT_THROW(loader::ensureGraph(*client_, ""), std::runtime_error);
}

// ==================== schema 语句：before_load / after_load ====================

TEST_F(LoaderE2ETest, BeforeLoadStatementsRunBeforeData) {
    writeFile("thing.csv", "id\n1\n2\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {},
      "before_load": [ "MATCH (n:thing) DETACH DELETE n" ]
    })");

    auto summary = runLoad();
    // 语句若在数据之后执行，两个顶点会被删掉 → vertices=2 且 count=0
    EXPECT_NE(summary.find("vertices=2"), std::string::npos) << summary;
    auto count = querySingle("MATCH (n:thing) RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "2");
}

TEST_F(LoaderE2ETest, AfterLoadStatementsRunAfterData) {
    writeFile("thing.csv", "id\n1\n2\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {},
      "after_load": [ "MATCH (n:thing) DETACH DELETE n" ]
    })");

    auto summary = runLoad();
    // 数据先写、语句后执行 → 全被删掉；若语句在数据前执行则会剩 2 个
    EXPECT_NE(summary.find("vertices=2"), std::string::npos) << summary;
    auto count = querySingle("MATCH (n:thing) RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "0");
}

TEST_F(LoaderE2ETest, AfterLoadStatementCreatesPublicIndex) {
    writeFile("thing.csv", "id|name\n1|a\n2|b\n");
    // 用带分隔符的 raw string：语句里的 `ON (n.name)` 会与默认的 `)"` 终止符冲突
    writeSchema(R"json({
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "id",
                              "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {},
      "after_load": [ "CREATE INDEX idx_thing_name FOR (n:thing) ON (n.name)" ]
    })json");

    runLoad();

    bool found = false;
    std::string dump;
    for (const auto& row : queryAll("default", "SHOW INDEXES")) {
        dump += "[";
        for (const auto& cell : row)
            dump += cell + " | ";
        dump += "]\n";
        if (row.empty() || row[0].find("idx_thing_name") == std::string::npos)
            continue;
        found = true;
        ASSERT_GE(row.size(), 5u) << row[0];
        EXPECT_NE(row[1].find("thing"), std::string::npos) << row[1];
        EXPECT_NE(row[4].find("PUBLIC"), std::string::npos) << row[4];
    }
    EXPECT_TRUE(found) << "after_load 没有创建索引（语句未执行 / 未 drain 流）\nSHOW INDEXES:\n" << dump;
}

TEST_F(LoaderE2ETest, AfterLoadIndexWaitNoneReturnsBeforeBuildCompletes) {
    writeFile("thing.csv", "id|name\n1|a\n2|b\n");
    writeSchema(R"json({
      "nodes": { "thing": [ { "file": "thing.csv",
                              "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {},
      "after_load": [ "CREATE INDEX idx_thing_name FOR (n:thing) ON (n.name)" ]
    })json");

    std::promise<void> build_paused;
    auto build_paused_future = build_paused.get_future();
    std::promise<void> release_build;
    auto release_future = release_build.get_future().share();
    std::atomic<bool> paused_once{false};
    index_hooks::install([&](std::string_view point, uint64_t) {
        if (point == "finalize.before_public" && !paused_once.exchange(true)) {
            build_paused.set_value();
            release_future.wait();
        }
    });

    auto config = loadConfig();
    loader::LoadOptions options;
    options.batch_size = 100;
    options.after_load_index_wait = loader::IndexWaitMode::None;
    auto future = std::async(std::launch::async, [&] {
        std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
        return loader::loadAll(clients, config, options);
    });

    ASSERT_EQ(build_paused_future.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "after_load 索引构建没有进入 finalize 暂停点";
    const auto status = future.wait_for(std::chrono::seconds(2));
    EXPECT_EQ(status, std::future_status::ready) << "mode=none 不应等待 after_load 索引构建";
    if (status != std::future_status::ready) {
        release_build.set_value();
        (void)future.get();
        FAIL() << "mode=none 被阻塞在 after_load 索引等待上";
    }
    auto result = future.get();
    EXPECT_EQ(result.vertices_written, 2);
    EXPECT_EQ(indexState("idx_thing_name").find("PUBLIC"), std::string::npos)
        << "索引仍在 finalize 暂停点，不应已 PUBLIC: " << indexState("idx_thing_name");

    release_build.set_value();
    EXPECT_TRUE(waitForIndexPublic("idx_thing_name"));
}

TEST_F(LoaderE2ETest, AfterLoadIndexWaitSettledWaitsForBuildCompletion) {
    writeFile("thing.csv", "id|name\n1|a\n2|b\n");
    writeSchema(R"json({
      "nodes": { "thing": [ { "file": "thing.csv",
                              "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {},
      "after_load": [ "CREATE INDEX idx_thing_name FOR (n:thing) ON (n.name)" ]
    })json");

    std::promise<void> build_paused;
    auto build_paused_future = build_paused.get_future();
    std::promise<void> release_build;
    auto release_future = release_build.get_future().share();
    std::atomic<bool> paused_once{false};
    index_hooks::install([&](std::string_view point, uint64_t) {
        if (point == "finalize.before_public" && !paused_once.exchange(true)) {
            build_paused.set_value();
            release_future.wait();
        }
    });

    auto config = loadConfig();
    loader::LoadOptions options;
    options.batch_size = 100;
    options.after_load_index_wait = loader::IndexWaitMode::Settled;
    auto future = std::async(std::launch::async, [&] {
        std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
        return loader::loadAll(clients, config, options);
    });

    ASSERT_EQ(build_paused_future.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "after_load 索引构建没有进入 finalize 暂停点";
    EXPECT_EQ(future.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout)
        << "mode=settled 必须等待 after_load 索引构建完成";
    release_build.set_value();
    auto result = future.get();
    EXPECT_EQ(result.vertices_written, 2);
    EXPECT_TRUE(waitForIndexPublic("idx_thing_name"));
}

TEST_F(LoaderE2ETest, AfterLoadIndexWaitTimeoutReportsState) {
    writeFile("thing.csv", "id|name\n1|a\n2|b\n");
    writeSchema(R"json({
      "nodes": { "thing": [ { "file": "thing.csv",
                              "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {},
      "after_load": [ "CREATE INDEX idx_thing_name FOR (n:thing) ON (n.name)" ]
    })json");

    std::promise<void> build_paused;
    auto build_paused_future = build_paused.get_future();
    std::promise<void> release_build;
    auto release_future = release_build.get_future().share();
    std::atomic<bool> paused_once{false};
    index_hooks::install([&](std::string_view point, uint64_t) {
        if (point == "finalize.before_public" && !paused_once.exchange(true)) {
            build_paused.set_value();
            release_future.wait();
        }
    });

    auto config = loadConfig();
    loader::LoadOptions options;
    options.batch_size = 100;
    options.after_load_index_wait = loader::IndexWaitMode::Settled;
    options.index_wait_timeout = std::chrono::milliseconds(500);
    auto future = std::async(std::launch::async, [&] {
        std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
        return loader::loadAll(clients, config, options);
    });

    ASSERT_EQ(build_paused_future.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "after_load 索引构建没有进入 finalize 暂停点";
    ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    std::string error;
    try {
        (void)future.get();
        FAIL() << "settled 模式等待超时必须报错";
    } catch (const std::exception& e) {
        error = e.what();
    }
    EXPECT_NE(error.find("phase=after_load"), std::string::npos) << error;
    EXPECT_NE(error.find("mode=settled"), std::string::npos) << error;
    EXPECT_NE(error.find("timeout=500ms"), std::string::npos) << error;
    EXPECT_NE(error.find("idx_thing_name"), std::string::npos) << error;
    release_build.set_value();
    EXPECT_TRUE(waitForIndexPublic("idx_thing_name"));
}

TEST_F(LoaderE2ETest, PrimaryKeyIndexWaitRemainsSettledInNoneMode) {
    writeFile("person.csv", "id|name\n1|a\n2|b\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");

    std::promise<void> build_paused;
    auto build_paused_future = build_paused.get_future();
    std::promise<void> release_build;
    auto release_future = release_build.get_future().share();
    std::atomic<bool> paused_once{false};
    index_hooks::install([&](std::string_view point, uint64_t) {
        if (point == "finalize.before_public" && !paused_once.exchange(true)) {
            build_paused.set_value();
            release_future.wait();
        }
    });

    auto config = loadConfig();
    loader::LoadOptions options;
    options.batch_size = 100;
    options.after_load_index_wait = loader::IndexWaitMode::None;
    auto future = std::async(std::launch::async, [&] {
        std::vector<shell::EuGraphRpcClient*> clients{client_.get()};
        return loader::loadAll(clients, config, options);
    });

    ASSERT_EQ(build_paused_future.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "主键索引构建没有进入 finalize 暂停点";
    EXPECT_EQ(future.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout)
        << "mode=none 只跳过 after_load 等待；主键索引等待仍必须生效";
    release_build.set_value();
    auto result = future.get();
    EXPECT_EQ(result.vertices_written, 2);
    EXPECT_TRUE(waitForIndexPublic("idx_person_id_unique"));
}

TEST_F(LoaderE2ETest, StatementFailureAbortsWithStatementContext) {
    writeFile("thing.csv", "id\n1\n");
    writeSchema(R"({
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "id", "columns": { "id": "INT64" } } ] },
      "relationships": {},
      "after_load": [ "THIS IS NOT CYPHER" ]
    })");

    try {
        runLoad();
        FAIL() << "错误的语句必须让装载失败，而不是被静默忽略";
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("after_load"), std::string::npos) << msg;
        EXPECT_NE(msg.find("statement 1"), std::string::npos) << msg;
        EXPECT_NE(msg.find("THIS IS NOT CYPHER"), std::string::npos) << msg;
    }
}

TEST_F(LoaderE2ETest, OnErrorIgnoreAllowsRerun) {
    writeFile("thing.csv", "id|name\n1|a\n");
    const std::string nodes = R"("nodes": { "thing": [ { "file": "thing.csv", "pk": "id",
                              "columns": { "id": "INT64", "name": "STRING" } } ] })";
    const std::string create_index = "CREATE INDEX idx_thing_name FOR (n:thing) ON (n.name)";
    const std::string rest = ", \"relationships\": {}";

    writeSchema("{" + nodes + rest + ", \"after_load\": [ \"" + create_index + "\" ] }");
    EXPECT_NO_THROW(runLoad());

    // 严格唯一下不能重复装载同主键顶点；后续重跑只验证 schema/DDL 幂等，因此先清空数据行。
    writeFile("thing.csv", "id|name\n");

    // 同一份 schema 重跑：索引已存在，默认必须失败（不静默吞错误）
    EXPECT_THROW(runLoad(), std::runtime_error);

    // 显式 on_error=ignore：重跑成功，且索引仍在
    writeSchema("{" + nodes + rest + ", \"after_load\": [ { \"statement\": \"" + create_index +
                "\", \"on_error\": \"ignore\" } ] }");
    EXPECT_NO_THROW(runLoad());

    bool found = false;
    std::string dump;
    for (const auto& row : queryAll("default", "SHOW INDEXES")) {
        dump += "[";
        for (const auto& cell : row)
            dump += cell + " | ";
        dump += "]\n";
        if (!row.empty() && row[0].find("idx_thing_name") != std::string::npos)
            found = true;
    }
    EXPECT_TRUE(found) << "SHOW INDEXES:\n" << dump;
}

// ==================== schema 键：nodes 取代 labels ====================

TEST_F(LoaderE2ETest, RejectsLegacyLabelsKey) {
    writeFile("thing.csv", "id\n1\n");
    writeSchema(R"({
      "labels": { "thing": [ { "file": "thing.csv", "pk": "id", "columns": { "id": "INT64" } } ] }
    })");
    try {
        loadConfig();
        FAIL() << "'labels' 已改名为 'nodes'，不应再被接受";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("'nodes'"), std::string::npos) << e.what();
    }
}

TEST_F(LoaderE2ETest, RejectsGraphKeyInSchema) {
    writeFile("thing.csv", "id\n1\n");
    writeSchema(R"({
      "graph": "g2",
      "nodes": { "thing": [ { "file": "thing.csv", "pk": "id", "columns": { "id": "INT64" } } ] }
    })");
    try {
        loadConfig();
        FAIL() << "目标图是运行期去向，写进 schema 必须报错而不是被静默忽略";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("--graph"), std::string::npos) << e.what();
    }
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    folly::Init init(&argc, &argv, /*removeFlags=*/false);
    return RUN_ALL_TESTS();
}

TEST_F(LoaderE2ETest, BatchInsertDuringOnlineIndexBuildIsMaintained) {
    writeFile("person.csv", "id|name\n1|alice\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    runLoad();

    std::promise<void> scan_paused;
    auto scan_paused_future = scan_paused.get_future();
    std::promise<void> release_scan;
    auto release_future = release_scan.get_future().share();
    std::atomic<bool> hit_once{false};
    index_hooks::install([&](std::string_view point, uint64_t) {
        if (point == "scan.batch_committed" && !hit_once.exchange(true)) {
            scan_paused.set_value();
            release_future.wait();
        }
    });

    queryAll("default", "CREATE INDEX idx_person_name FOR (n:person) ON (n.name)");
    scan_paused_future.wait();

    service::GraphService::BatchVertexEntry entry;
    entry.vid = 0;
    entry.props = {PropertyValue{int64_t(99)}, PropertyValue{std::string("during-build")}};
    std::vector<service::GraphService::BatchVertexEntry> entries;
    entries.push_back(std::move(entry));
    auto outcome = blockingWait(graph_service_->batchInsertVertices("person", std::move(entries), "default"));
    EXPECT_EQ(outcome.duplicate_pk, 0);

    release_scan.set_value();
    // 等异步构建到终态；PUBLIC 后查询必须能看到 batch 行。
    bool public_seen = false;
    std::string dump;
    for (int i = 0; i < 100 && !public_seen; ++i) {
        auto rows = queryAll("default", "SHOW INDEXES");
        for (const auto& row : rows) {
            dump += "[";
            for (const auto& cell : row)
                dump += cell + " | ";
            dump += "]\n";
            if (row.size() >= 5 && row[0].find("idx_person_name") != std::string::npos &&
                row[4].find("PUBLIC") != std::string::npos)
                public_seen = true;
        }
        if (!public_seen)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    index_hooks::clear();
    ASSERT_TRUE(public_seen) << dump;
    auto count = querySingle("MATCH (n:person) WHERE n.name = 'during-build' RETURN count(*)");
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(*count, "1");
}

TEST_F(LoaderE2ETest, BatchInsertReturnsRetryableErrorWithoutServerRetry) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id\n1|2\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv",
                                      "src": { "index": 0 }, "dst": { "index": 1 },
                                      "src_label": "person", "dst_label": "person" } ] }
    })");
    runLoad();

    auto attempts = std::make_shared<int>(0);
    session_hooks::install([attempts](std::string_view point) {
        if (point == "commit.before_wt") {
            ++*attempts;
            return WT_ROLLBACK;
        }
        return 0;
    });
    service::GraphService::BatchEdgeEntry edge;
    edge.src = {"person", {PropertyValue{int64_t(2)}}};
    edge.dst = {"person", {PropertyValue{int64_t(1)}}};
    try {
        blockingWait(graph_service_->batchInsertEdges("knows", {edge}, "default"));
        FAIL() << "服务端必须返回事务失败";
    } catch (const service::BatchImportException& e) {
        EXPECT_TRUE(e.retryable());
        EXPECT_EQ(e.error_class(), "Rollback");
        EXPECT_EQ(e.wt_error(), WT_ROLLBACK);
    }
    EXPECT_EQ(*attempts, 1) << "服务端只做单次事务尝试，不再内部重试";
    session_hooks::clear();

    auto edge_count = querySingle("MATCH (:person)-[:knows]->(:person) RETURN count(*)");
    ASSERT_TRUE(edge_count.has_value());
    EXPECT_EQ(*edge_count, "1") << "失败批次不得留下部分写入";
}

TEST_F(LoaderE2ETest, BatchInsertPreservesAdjacencyWtError) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id\n1|2\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv",
                                      "src": { "index": 0 }, "dst": { "index": 1 },
                                      "src_label": "person", "dst_label": "person" } ] }
    })");
    runLoad();

    int remaining = 1;
    wt_table_hooks::install([&](std::string_view table, std::string_view operation) {
        if (operation == "put" && table == TABLE_EDGE_INDEX && remaining-- > 0)
            return WT_ROLLBACK;
        return 0;
    });
    service::GraphService::BatchEdgeEntry edge;
    edge.src = {"person", {PropertyValue{int64_t(2)}}};
    edge.dst = {"person", {PropertyValue{int64_t(1)}}};
    try {
        blockingWait(graph_service_->batchInsertEdges("knows", {edge}, "default"));
        FAIL() << "adjacency 写入失败必须让整个批次失败";
    } catch (const service::BatchImportException& e) {
        EXPECT_TRUE(e.retryable()) << "首个 WT_ROLLBACK 必须保持可重试，而不是 Unknown/22";
        EXPECT_EQ(e.error_class(), "Rollback");
        EXPECT_EQ(e.wt_error(), WT_ROLLBACK);
    }
    wt_table_hooks::clear();

    auto edge_count = querySingle("MATCH (:person)-[:knows]->(:person) RETURN count(*)");
    ASSERT_TRUE(edge_count.has_value());
    EXPECT_EQ(*edge_count, "1") << "失败批次不得留下部分写入";
}

TEST_F(LoaderE2ETest, BatchInsertReturnsNonRetryableError) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id\n1|2\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv",
                                      "src": { "index": 0 }, "dst": { "index": 1 },
                                      "src_label": "person", "dst_label": "person" } ] }
    })");
    runLoad();

    auto attempts = std::make_shared<int>(0);
    session_hooks::install([attempts](std::string_view point) {
        if (point == "commit.before_wt") {
            ++*attempts;
            return WT_PANIC;
        }
        return 0;
    });
    service::GraphService::BatchEdgeEntry edge;
    edge.src = {"person", {PropertyValue{int64_t(2)}}};
    edge.dst = {"person", {PropertyValue{int64_t(1)}}};
    try {
        blockingWait(graph_service_->batchInsertEdges("knows", {edge}, "default"));
        FAIL() << "不可重试的 WT_PANIC 必须立即失败";
    } catch (const service::BatchImportException& e) {
        const std::string message = e.what();
        EXPECT_FALSE(e.retryable());
        EXPECT_EQ(e.error_class(), "Panic");
        EXPECT_EQ(e.wt_error(), WT_PANIC);
        EXPECT_NE(message.find("WT_PANIC"), std::string::npos) << message;
    }
    EXPECT_EQ(*attempts, 1) << "不可重试错误不得重放";
    session_hooks::clear();

    auto edge_count = querySingle("MATCH (:person)-[:knows]->(:person) RETURN count(*)");
    ASSERT_TRUE(edge_count.has_value());
    EXPECT_EQ(*edge_count, "1") << "失败批次不得留下部分写入";
}

TEST_F(LoaderE2ETest, LoaderRetriesConfirmedRetryableBatchFailures) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeFile("knows.csv", "Person.id|Person.id\n1|2\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": { "knows": [ { "file": "knows.csv",
                                      "src": { "index": 0 }, "dst": { "index": 1 },
                                      "src_label": "person", "dst_label": "person" } ] }
    })");
    auto config = loadConfig();
    loader::createLabels(*client_, config);
    loader::createEdgeLabels(*client_, config);
    loader::createPrimaryKeyIndexes(*client_, config);
    loader::BatchRetryGate retry_gate;

    // 顶点批：连续 5 次服务端确认 WT_ROLLBACK；服务端不重试，由 loader 保留批次重试。
    auto vertex_faults = std::make_shared<int>(5);
    session_hooks::install([vertex_faults](std::string_view point) {
        if (point == "commit.before_wt" && (*vertex_faults)-- > 0)
            return WT_ROLLBACK;
        return 0;
    });
    auto [vertex_written, vertex_duplicate] =
        loader::loadVertices({client_.get()}, config, /*batch_size=*/100, nullptr, &retry_gate);
    EXPECT_EQ(vertex_written, 2);
    EXPECT_EQ(vertex_duplicate, 0);
    session_hooks::clear();

    auto person_count = querySingle("MATCH (p:person) RETURN count(*)");
    ASSERT_TRUE(person_count.has_value());
    EXPECT_EQ(*person_count, "2") << "loader 重试不得重复写入";

    // 边批：首次 EBUSY 由 loader 重试成功。
    auto edge_faults = std::make_shared<int>(1);
    session_hooks::install([edge_faults](std::string_view point) {
        if (point == "commit.before_wt" && (*edge_faults)-- > 0)
            return EBUSY;
        return 0;
    });
    auto [edge_written, edge_skipped] =
        loader::loadEdges({client_.get()}, config, /*batch_size=*/100, nullptr, &retry_gate);
    EXPECT_EQ(edge_written, 1);
    EXPECT_EQ(edge_skipped, 0);
    session_hooks::clear();

    auto edge_count = querySingle("MATCH (:person)-[:knows]->(:person) RETURN count(*)");
    ASSERT_TRUE(edge_count.has_value());
    EXPECT_EQ(*edge_count, "1");
    EXPECT_FALSE(retry_gate.degraded());
    EXPECT_FALSE(retry_gate.aborted());
}

TEST_F(LoaderE2ETest, LoaderFailsFastOnNonRetryableBatchFailure) {
    writeFile("person.csv", "id|name\n1|alice\n2|bob\n");
    writeSchema(R"({
      "nodes": { "person": [ { "file": "person.csv", "pk": "id",
                                "columns": { "id": "INT64", "name": "STRING" } } ] },
      "relationships": {}
    })");
    auto config = loadConfig();
    loader::createLabels(*client_, config);
    loader::createPrimaryKeyIndexes(*client_, config);
    loader::BatchRetryGate retry_gate;

    auto attempts = std::make_shared<int>(0);
    session_hooks::install([attempts](std::string_view point) {
        if (point == "commit.before_wt") {
            ++*attempts;
            return WT_PANIC;
        }
        return 0;
    });
    try {
        loader::loadVertices({client_.get()}, config, /*batch_size=*/100, nullptr, &retry_gate);
        FAIL() << "不可重试错误必须立即失败";
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("error_class=Panic"), std::string::npos) << message;
        EXPECT_NE(message.find("WT_PANIC"), std::string::npos) << message;
        EXPECT_NE(message.find("person.csv"), std::string::npos) << message;
        EXPECT_NE(message.find("line 3"), std::string::npos) << message;
        EXPECT_NE(message.find("batch of 2 rows"), std::string::npos) << message;
    }
    EXPECT_EQ(*attempts, 1) << "loader 不得重试不可重试错误";
    EXPECT_TRUE(retry_gate.aborted());
    session_hooks::clear();

    auto person_count = querySingle("MATCH (p:person) RETURN count(*)");
    ASSERT_TRUE(person_count.has_value());
    EXPECT_EQ(*person_count, "0");
}

TEST(BatchRetryGateTest, DegradedModeSerializesAndSuccessRestores) {
    loader::BatchRetryGate gate;
    const auto now = std::chrono::steady_clock::now();
    EXPECT_FALSE(gate.degraded());
    EXPECT_TRUE(gate.on_failure(now));
    EXPECT_FALSE(gate.on_failure(now));
    EXPECT_TRUE(gate.degraded());

    EXPECT_FALSE(gate.shouldLogStuck(now + std::chrono::minutes(1), std::chrono::minutes(5)));
    EXPECT_TRUE(gate.shouldLogStuck(now + std::chrono::minutes(5), std::chrono::minutes(5)));
    EXPECT_FALSE(gate.shouldLogStuck(now + std::chrono::minutes(6), std::chrono::minutes(5)));
    EXPECT_TRUE(gate.shouldLogStuck(now + std::chrono::minutes(10), std::chrono::minutes(5)));

    auto first = gate.acquire();
    auto second_acquired = std::make_shared<std::promise<void>>();
    auto second_future = second_acquired->get_future();
    std::thread second([&] {
        auto permit = gate.acquire();
        second_acquired->set_value();
    });
    for (int i = 0; i < 1000 && gate.waitingCount() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_GT(gate.waitingCount(), 0u) << "第二个请求必须在降级闸门上等待";
    EXPECT_NE(second_future.wait_for(std::chrono::milliseconds(0)), std::future_status::ready);

    EXPECT_TRUE(gate.on_success());
    EXPECT_EQ(second_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    second.join();
    first.reset();
    EXPECT_FALSE(gate.degraded());
    EXPECT_FALSE(gate.shouldLogStuck(now + std::chrono::hours(1), std::chrono::minutes(5)));
}

TEST(BatchRetryGateTest, AbortWakesWaitersAndRejectsAcquire) {
    loader::BatchRetryGate gate;
    gate.on_failure(std::chrono::steady_clock::now());
    auto first = gate.acquire();
    auto waiter_result = std::make_shared<std::promise<bool>>();
    auto waiter_future = waiter_result->get_future();
    std::thread waiter([&] {
        try {
            auto permit = gate.acquire();
            waiter_result->set_value(false);
        } catch (const std::runtime_error&) {
            waiter_result->set_value(true);
        }
    });
    for (int i = 0; i < 1000 && gate.waitingCount() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_GT(gate.waitingCount(), 0u);
    gate.abort();
    EXPECT_TRUE(gate.aborted());
    EXPECT_EQ(waiter_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_TRUE(waiter_future.get());
    waiter.join();
    first.reset();
    EXPECT_THROW((void)gate.acquire(), std::runtime_error);
}

namespace {

BatchInsertError makeBatchInsertError(bool retryable, std::string error_class, int wt_error, std::string message) {
    BatchInsertError e;
    e.retryable() = retryable;
    e.error_class() = std::move(error_class);
    e.wt_error() = wt_error;
    e.message() = std::move(message);
    return e;
}

} // namespace

TEST(BatchRetryHelperTest, NonRetryableBatchErrorIsNotRetried) {
    loader::BatchRetryGate gate;
    int attempts = 0;
    try {
        loader::runBatchRpcWithRetry(gate, "batch", [&]() -> int {
            ++attempts;
            throw makeBatchInsertError(false, "Panic", WT_PANIC, "WT_PANIC");
        });
        FAIL() << "不可重试的 BatchInsertError 必须立即失败";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("error_class=Panic"), std::string::npos) << e.what();
    }
    EXPECT_EQ(attempts, 1);
    EXPECT_FALSE(gate.degraded());
}

TEST(BatchRetryHelperTest, TransportErrorIsNotRetried) {
    loader::BatchRetryGate gate;
    int attempts = 0;
    EXPECT_THROW(loader::runBatchRpcWithRetry(gate, "batch",
                                              [&]() -> int {
                                                  ++attempts;
                                                  throw std::runtime_error("RPC timeout");
                                              }),
                 std::runtime_error);
    EXPECT_EQ(attempts, 1);
}

TEST(BatchRetryHelperTest, AbortedGateDoesNotStartRpc) {
    loader::BatchRetryGate gate;
    gate.abort();
    int attempts = 0;
    EXPECT_THROW(loader::runBatchRpcWithRetry(gate, "batch",
                                              [&]() -> int {
                                                  ++attempts;
                                                  return 1;
                                              }),
                 std::runtime_error);
    EXPECT_EQ(attempts, 0);
}
