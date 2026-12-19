#include "common/thread/numa_thread_factory.hpp"
#include "graph/graph_manager.hpp"
#include "program/server/server_config.hpp"
#include "service/bolt/bolt_server.hpp"
#include "service/bolt/ws_origin.hpp"
#include "service/graph_service.hpp"
#include "service/thrift/eugraph_handler.hpp"
#include "service/thrift/gen-cpp2/EuGraphService.h"

#ifdef EUGRAPH_ENABLE_WEB_CONSOLE
#include "service/web/web_console.hpp"
#endif

#include <thrift/lib/cpp2/server/ThriftServer.h>

#include <folly/SocketAddress.h>
#include <folly/init/Init.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#endif
#include <thread>
#include <vector>

using namespace eugraph;
using namespace eugraph::compute;

namespace {

/// Long logical plans (for example a query with hundreds of chained CREATE
/// clauses) recurse through Memo::copyOut and the physical operator tree. With
/// sanitizer frame sizes the 8 MiB default pthread stack can overflow, and the
/// process dies with a SEGV far from the real cause. Raise the soft stack limit
/// before any worker thread is created; the main thread stack is unaffected.
void raiseThreadStackLimit(size_t desired_mb = 32) {
#if defined(_WIN32)
    (void)desired_mb;
#else
    rlimit rl{};
    if (getrlimit(RLIMIT_STACK, &rl) != 0)
        return;
    if (rl.rlim_cur == RLIM_INFINITY)
        return;
    rlim_t desired = static_cast<rlim_t>(desired_mb) * 1024 * 1024;
    if (rl.rlim_max != RLIM_INFINITY)
        desired = std::min(desired, rl.rlim_max);
    if (rl.rlim_cur >= desired)
        return;
    rl.rlim_cur = desired;
    if (setrlimit(RLIMIT_STACK, &rl) == 0)
        std::fprintf(stderr, "[eugraph] stack rlimit raised to %zu MiB\n", desired_mb);

#ifdef __GLIBC__
    // glibc caches the pthread default stack size before main(), so changing
    // RLIMIT_STACK here does not affect std::thread. pthread_setattr_default_np
    // updates the cached default attributes for every thread created later.
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        if (pthread_attr_setstacksize(&attr, static_cast<size_t>(desired)) == 0 &&
            pthread_setattr_default_np(&attr) == 0) {
            std::fprintf(stderr, "[eugraph] thread stack size set to %zu MiB\n", desired_mb);
        }
        pthread_attr_destroy(&attr);
    }
#endif
#endif
}

#if defined(_WIN32)
std::mutex g_console_shutdown_mutex;
std::condition_variable g_console_shutdown_cv;
std::shared_ptr<apache::thrift::ThriftServer> g_console_shutdown_server;
bool g_console_shutdown_complete = false;

BOOL WINAPI consoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type != CTRL_C_EVENT && ctrl_type != CTRL_BREAK_EVENT && ctrl_type != CTRL_CLOSE_EVENT &&
        ctrl_type != CTRL_LOGOFF_EVENT && ctrl_type != CTRL_SHUTDOWN_EVENT)
        return FALSE;

    std::shared_ptr<apache::thrift::ThriftServer> server;
    {
        std::lock_guard<std::mutex> lock(g_console_shutdown_mutex);
        server = g_console_shutdown_server;
    }
    if (!server)
        return FALSE;

    spdlog::info("[server] shutdown requested (console event {})", ctrl_type);
    server->stop();
    if (ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_LOGOFF_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) {
        // Console close/logoff events terminate the process once the handler
        // returns; give main() time to finish cleanup and log the final line.
        std::unique_lock<std::mutex> lock(g_console_shutdown_mutex);
        g_console_shutdown_cv.wait_for(lock, std::chrono::milliseconds(4500),
                                       []() { return g_console_shutdown_complete; });
    }
    return TRUE;
}
#endif

} // namespace

int main(int argc, char* argv[]) {
    raiseThreadStackLimit();
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [thread %t] [%l] %v");

    auto parsed = server::parseServerConfig(argc, argv);
    if (parsed.help_requested) {
        std::cout << parsed.help_text;
        return 0;
    }
    if (!parsed.error.empty()) {
        spdlog::error("{}", parsed.error);
        return 1;
    }
    auto config = std::move(parsed.config);
    int folly_argc = 1;
    folly::Init init(&folly_argc, &argv);

    const std::string txn_sync_cfg = config.wt_txn_sync == "none" ? "transaction_sync=(enabled=false)"
                                                                  : "transaction_sync=(enabled=true,method=fsync)";

    std::string data_wt_config = fmt::format("cache_size={}MB,eviction=(threads_max={}),{}", config.wt_cache_size_mb,
                                             config.wt_evict_threads_max, txn_sync_cfg);

    spdlog::info("Starting EuGraph server...");
    if (!parsed.config_file.empty())
        spdlog::info("  Config file: {}", parsed.config_file);
    spdlog::info("  Thrift RPC port: {}", config.thrift_port);
    spdlog::info("  Data dir: {}", config.data_dir);
    spdlog::info("  WiredTiger data config: {}", data_wt_config);
    spdlog::info("  Query memory: limit={} bytes global={} bytes spill_max={} bytes spill_enabled={} spill_dir={}",
                 config.query_memory.query_limit_bytes, config.query_memory.global_limit_bytes,
                 config.query_memory.spill_max_bytes, config.query_memory.spill_enabled, config.query_memory.spill_dir);

    auto graph_manager = std::make_shared<GraphManager>();
    if (!graph_manager->init(config.data_dir, config.storage_io_threads, config.compute_threads,
                             GraphManager::kDefaultCheckpointIntervalSec, data_wt_config, config.query_memory)) {
        spdlog::error("Failed to initialize graph manager");
        return 1;
    }

    auto graph_service = std::make_shared<service::GraphService>(*graph_manager);

    // Browser WebSocket origins are restricted to loopback plus explicit
    // allow-list entries. Non-browser drivers do not send Origin at all and are
    // unaffected by this policy.
    auto origin_policy = std::make_shared<service::bolt::OriginPolicy>(config.web_allowed_origins);

    // Start Bolt and the (optional) web console before building the Thrift
    // server. If either sidecar fails to start we can tear everything down
    // cleanly; a ThriftServer that never reached serve() cannot be destroyed
    // safely (its thread manager keeps the IO pool alive).
    std::unique_ptr<service::bolt::BoltServer> bolt_server;
    if (config.bolt_port > 0) {
        bolt_server = std::make_unique<service::bolt::BoltServer>(
            *graph_service, static_cast<uint16_t>(config.bolt_port), static_cast<size_t>(config.bolt_io_threads));
        bolt_server->setOriginValidator(
            [origin_policy](std::string_view origin) { return origin_policy->allows(origin); });
        try {
            bolt_server->start();
        } catch (const std::exception& ex) {
            spdlog::error("Failed to start Bolt server on port {}: {}", config.bolt_port, ex.what());
            bolt_server.reset();
            graph_manager->shutdown();
            return 1;
        }
        spdlog::info("Bolt server listening on port {}...", config.bolt_port);
    }

#ifdef EUGRAPH_ENABLE_WEB_CONSOLE
    std::unique_ptr<service::web::WebConsoleServer> web_console;
    if (config.web_port > 0) {
        service::web::WebConsoleConfig web_config;
        web_config.port = static_cast<uint16_t>(config.web_port);
        web_config.bind_address = config.web_bind;
        web_config.bolt_port = static_cast<uint16_t>(config.bolt_port);
        web_console = std::make_unique<service::web::WebConsoleServer>(web_config);
        std::string error;
        if (!web_console->start(&error)) {
            spdlog::error("Failed to start web console: {}", error);
            web_console.reset();
            if (bolt_server) {
                bolt_server->stop();
                bolt_server.reset();
            }
            graph_manager->shutdown();
            return 1;
        }
        spdlog::info("Web console listening on http://{}:{}", config.web_bind, config.web_port);
    }
#endif

    auto handler = std::make_shared<service::thrift::EuGraphHandler>(*graph_service);
    auto server = std::make_shared<apache::thrift::ThriftServer>();
#if defined(_WIN32)
    // On Windows, setFromLocalPort()/AI_ADDRCONFIG can resolve only the IPv6
    // wildcard, leaving IPv4 loopback unreachable. Bind both wildcard families
    // explicitly (the IPv6 socket is v6-only by default on Windows).
    const auto thrift_port = static_cast<uint16_t>(config.thrift_port);
    server->setAddresses({folly::SocketAddress("0.0.0.0", thrift_port), folly::SocketAddress("::", thrift_port)});
#else
    server->setPort(config.thrift_port);
#endif
    server->setAllowPlaintextOnLoopback(true);
    server->setInterface(handler);

    server->setThreadManagerType(apache::thrift::ThriftServer::ThreadManagerType::SIMPLE);
#if defined(_WIN32)
    // Do not share the server IO pool with ThreadManagerExecutorAdapter on
    // Windows: the self-owning adapter deadlocks during ThriftServer teardown.
    // A SIMPLE manager tears down cleanly; async_tm handlers still execute
    // queries on the shared compute pool and complete on the connection EB.
    server->setNumCPUWorkerThreads(static_cast<size_t>(std::max(1, config.thrift_io_threads)));
#endif
    server->setMaxFinishedDebugPayloadsPerWorker(0);

#if defined(__APPLE__)
    // macOS needs the large-stack factory; Linux keeps the previous factory.
    auto ioPool =
        std::make_shared<folly::IOThreadPoolExecutor>(config.thrift_io_threads, common::makeThreadFactory("ThriftIO"));
#else
    auto ioPool = std::make_shared<folly::IOThreadPoolExecutor>(
        config.thrift_io_threads, std::make_shared<folly::NamedThreadFactory>("ThriftIO"));
#endif
    server->setIOThreadPool(ioPool);
#if !defined(_WIN32)
    server->setThreadManagerFromExecutor(ioPool.get());
    spdlog::info("  Thrift handler/stream on IO pool ({} threads); query execution on compute pool ({} threads)",
                 config.thrift_io_threads, config.compute_threads);
#else
    spdlog::info("  Thrift IO pool ({} threads), handler dispatch on SIMPLE thread manager ({} threads); "
                 "query execution on compute pool ({} threads)",
                 config.thrift_io_threads, std::max(1, config.thrift_io_threads), config.compute_threads);
#endif

    spdlog::info("EuGraph server initialized successfully");
    spdlog::info("Listening on Thrift RPC port {}...", config.thrift_port);

#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(g_console_shutdown_mutex);
        g_console_shutdown_server = server;
        g_console_shutdown_complete = false;
    }
    if (!SetConsoleCtrlHandler(consoleCtrlHandler, TRUE))
        spdlog::error("Failed to install console control handler (error {})", GetLastError());
#endif

    server->serve();

#if defined(_WIN32)
    SetConsoleCtrlHandler(consoleCtrlHandler, FALSE);
    {
        std::lock_guard<std::mutex> lock(g_console_shutdown_mutex);
        g_console_shutdown_server.reset();
    }
#endif

    spdlog::info("Shutting down...");
#ifdef EUGRAPH_ENABLE_WEB_CONSOLE
    if (web_console) {
        web_console->stop();
    }
#endif
    if (bolt_server) {
        bolt_server->stop();
    }
    graph_manager->shutdown();
    spdlog::info("Bye.");

#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(g_console_shutdown_mutex);
        g_console_shutdown_complete = true;
    }
    g_console_shutdown_cv.notify_all();
#endif

    return 0;
}
