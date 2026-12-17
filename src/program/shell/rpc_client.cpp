#include "program/shell/rpc_client.hpp"

#include <thrift/lib/cpp2/async/RocketClientChannel.h>

#include <folly/io/async/AsyncSocket.h>

#include <spdlog/spdlog.h>

#include <chrono>

namespace eugraph {
namespace shell {

static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

EuGraphRpcClient::EuGraphRpcClient(const std::string& host, int port, int timeout_ms)
    : timeout_ms_(timeout_ms), host_(host), port_(port), evb_(std::make_unique<folly::EventBase>()),
      evb_thread_([this] { evb_->loopForever(); }) {
    evb_->waitUntilRunning();
}

EuGraphRpcClient::EuGraphRpcClient(std::unique_ptr<apache::thrift::Client<thrift_service::EuGraphService>> client)
    : port_(0), evb_(std::make_unique<folly::EventBase>()), evb_thread_([this] { evb_->loopForever(); }),
      client_(std::move(client)) {
    evb_->waitUntilRunning();
}

EuGraphRpcClient::~EuGraphRpcClient() {
    evb_->runInEventBaseThread([this] { evb_->terminateLoopSoon(); });
    evb_thread_.join();
}

bool EuGraphRpcClient::connect() {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    if (client_) {
        return true;
    }

    try {
        auto t0 = nowMs();
        evb_->runInEventBaseThreadAndWait([&] {
            auto socket = folly::AsyncSocket::UniquePtr(new folly::AsyncSocket(evb_.get(), host_.c_str(), port_));
            auto channel = apache::thrift::RocketClientChannel::newChannel(std::move(socket));
            channel->setTimeout(timeout_ms_);
            client_ = std::make_unique<apache::thrift::Client<thrift_service::EuGraphService>>(std::move(channel));
        });
        auto t1 = nowMs();
        spdlog::info("[rpc_client] connect: total={}ms", t1 - t0);
        return true;
    } catch (const std::exception& e) {
        spdlog::error("Failed to connect to server at {}:{}: {}", host_, port_, e.what());
        return false;
    }
}

// ==================== Graph Management ====================

thrift_service::GraphInfo EuGraphRpcClient::createGraph(const std::string& name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_createGraph(name).via(evb_.get()).get();
}

bool EuGraphRpcClient::dropGraph(const std::string& name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_dropGraph(name).via(evb_.get()).get();
}

std::vector<thrift_service::GraphInfo> EuGraphRpcClient::listGraphs() {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_listGraphs().via(evb_.get()).get();
}

// ==================== DDL ====================

thrift_service::LabelInfo
EuGraphRpcClient::createLabel(const std::string& name, const std::vector<thrift_service::PropertyDefThrift>& properties,
                              const std::string& graph_name, const std::vector<std::string>& pk_props,
                              const std::vector<thrift_service::PropertyDefThrift>& merge_properties) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_createLabel(name, properties, graph_name, pk_props, merge_properties)
        .via(evb_.get())
        .get();
}

std::vector<thrift_service::LabelInfo> EuGraphRpcClient::listLabels(const std::string& graph_name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_listLabels(graph_name).via(evb_.get()).get();
}

thrift_service::EdgeLabelInfo
EuGraphRpcClient::createEdgeLabel(const std::string& name,
                                  const std::vector<thrift_service::PropertyDefThrift>& properties,
                                  const std::string& graph_name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_createEdgeLabel(name, properties, graph_name).via(evb_.get()).get();
}

std::vector<thrift_service::EdgeLabelInfo> EuGraphRpcClient::listEdgeLabels(const std::string& graph_name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_listEdgeLabels(graph_name).via(evb_.get()).get();
}

// ==================== DML ====================

apache::thrift::ResponseAndClientBufferedStream<thrift_service::QueryStreamMeta, thrift_service::ResultRowBatch>
EuGraphRpcClient::executeCypher(const std::string& query, const std::string& graph_name,
                                const std::map<std::string, std::string>& params) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    return client_->semifuture_executeCypher(query, graph_name, params).via(evb_.get()).get();
}

folly::coro::Task<
    apache::thrift::ResponseAndClientBufferedStream<thrift_service::QueryStreamMeta, thrift_service::ResultRowBatch>>
EuGraphRpcClient::co_executeCypher(const std::string& query, const std::string& graph_name,
                                   const std::map<std::string, std::string>& params) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    co_return client_->semifuture_executeCypher(query, graph_name, params).via(evb_.get()).get();
}

// ==================== Batch Import ====================

thrift_service::BatchInsertVerticesResult
EuGraphRpcClient::batchInsertVertices(const std::string& label_name,
                                      const std::vector<thrift_service::VertexRecord>& records,
                                      const std::string& graph_name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    auto t0 = nowMs();
    auto resp = client_->semifuture_batchInsertVertices(label_name, records, graph_name).via(evb_.get()).get();
    // 每个批次一条：loader 装载一个 sf0.1 语料会产生数千行。降到 debug，
    // 否则 INFO 日志会把装载进度块冲散（排障时把 spdlog 级别调到 debug 即可）。
    spdlog::debug("[rpc_client] batchInsertVertices: {} records, {}ms", *resp.count(), nowMs() - t0);
    return resp;
}

thrift_service::BatchInsertEdgesResult
EuGraphRpcClient::batchInsertEdges(const std::string& edge_label_name,
                                   const std::vector<thrift_service::EdgeRecord>& records,
                                   const std::string& graph_name) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    auto t0 = nowMs();
    auto resp = client_->semifuture_batchInsertEdges(edge_label_name, records, graph_name).via(evb_.get()).get();
    spdlog::debug("[rpc_client] batchInsertEdges: inserted={}, skipped_unresolved={}, {}ms", *resp.inserted(),
                  *resp.skipped_unresolved(), nowMs() - t0);
    return resp;
}

} // namespace shell
} // namespace eugraph
