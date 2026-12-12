#include "common/thread/numa_thread_factory.hpp"
#include "graph/graph_manager.hpp"
#include "service/bolt/bolt_server.hpp"
#include "service/bolt/ws_origin.hpp"
#include "service/graph_service.hpp"
#include "service/thrift/eugraph_handler.hpp"
#include "service/thrift/gen-cpp2/EuGraphService.h"

#ifdef EUGRAPH_ENABLE_WEB_CONSOLE
#include "service/web/web_console.hpp"
#endif

#include <thrift/lib/cpp2/server/ThriftServer.h>

#include <args.hxx>

#include <folly/init/Init.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <sys/resource.h>

#include <pthread.h>
#include <thread>
#include <vector>

using namespace eugraph;
using namespace eugraph::compute;

struct ServerConfig {
    int thrift_port = 9090;
    int bolt_port = 7687;
    std::string data_dir = "./eugraph-data";
    int compute_threads = 4;
    int storage_io_threads = 4;
    int thrift_io_threads = 4;
    int bolt_io_threads = 1;
    int wt_cache_size_mb = 256;
    int wt_evict_threads_max = 4;
    std::string wt_txn_sync = "fsync";
#ifdef EUGRAPH_ENABLE_WEB_CONSOLE
    int web_port = 7475;
#else
    int web_port = 0;
#endif
    std::string web_bind = "127.0.0.1";
    std::vector<std::string> web_allowed_origins;
};

static ServerConfig parseArgs(int argc, char* argv[]) {
    ServerConfig config;
    args::ArgumentParser parser("EuGraph server.");
    parser.helpParams.addDefault = true;
    args::HelpFlag help(parser, "help", "Show this help menu", {'h', "help"});
    args::ValueFlag<int> thrift_port(parser, "port", "Thrift RPC port", {"thrift-port"}, config.thrift_port);
    args::ValueFlag<int> bolt_port(parser, "port", "Bolt protocol port; 0 disables Bolt", {"bolt-port"},
                                   config.bolt_port);
    args::ValueFlag<std::string> data_dir(parser, "path", "Data directory", {'d', "data-dir"}, config.data_dir);
    args::ValueFlag<int> compute_threads(parser, "n", "Query compute threads", {"compute-threads"},
                                         config.compute_threads);
    args::ValueFlag<int> storage_io_threads(parser, "n", "Storage IO threads", {"storage-io-threads"},
                                            config.storage_io_threads);
    args::ValueFlag<int> thrift_io_threads(parser, "n", "Thrift IO and handler executor threads", {"thrift-io-threads"},
                                           config.thrift_io_threads);
    args::ValueFlag<int> bolt_io_threads(parser, "n", "Bolt EventBase threads", {"bolt-io-threads"},
                                         config.bolt_io_threads);
    args::ValueFlag<int> wt_cache_size_mb(parser, "n", "WiredTiger data cache size in MB", {"wt-cache-size-mb"},
                                          config.wt_cache_size_mb);
    args::ValueFlag<int> wt_evict_threads_max(parser, "n", "WiredTiger max eviction threads", {"wt-evict-threads-max"},
                                              config.wt_evict_threads_max);
    args::ValueFlag<std::string> wt_txn_sync(parser, "mode", "WiredTiger commit sync: fsync|none", {"wt-txn-sync"},
                                             config.wt_txn_sync);
    args::ValueFlag<int> web_port(parser, "port", "Web console HTTP port (default 7475); 0 disables", {"web-port"},
                                  config.web_port);
    args::ValueFlag<std::string> web_bind(parser, "addr", "Web console bind address (IPv4)", {"web-bind"},
                                          config.web_bind);
    args::ValueFlagList<std::string> web_allowed_origin(
        parser, "origin", "Additional allowed WebSocket Origin (repeatable)", {"web-allowed-origin"});

    try {
        parser.ParseCLI(argc, argv);
    } catch (const args::Help&) {
        std::cout << parser;
        std::exit(0);
    } catch (const args::ParseError& e) {
        std::cerr << e.what() << '\n';
        std::cerr << parser;
        std::exit(1);
    } catch (const args::ValidationError& e) {
        std::cerr << e.what() << '\n';
        std::cerr << parser;
        std::exit(1);
    }

    config.thrift_port = args::get(thrift_port);
    config.bolt_port = args::get(bolt_port);
    config.data_dir = args::get(data_dir);
    config.compute_threads = args::get(compute_threads);
    config.storage_io_threads = args::get(storage_io_threads);
    config.thrift_io_threads = args::get(thrift_io_threads);
    config.bolt_io_threads = args::get(bolt_io_threads);
    config.wt_cache_size_mb = args::get(wt_cache_size_mb);
    config.wt_evict_threads_max = args::get(wt_evict_threads_max);
    config.wt_txn_sync = args::get(wt_txn_sync);
    config.web_port = args::get(web_port);
    config.web_bind = args::get(web_bind);
    config.web_allowed_origins = args::get(web_allowed_origin);
    return config;
}

namespace {

/// Long logical plans (for example a query with hundreds of chained CREATE
/// clauses) recurse through Memo::copyOut and the physical operator tree. With
/// sanitizer frame sizes the 8 MiB default pthread stack can overflow, and the
/// process dies with a SEGV far from the real cause. Raise the soft stack limit
/// before any worker thread is created; the main thread stack is unaffected.
void raiseThreadStackLimit(size_t desired_mb = 32) {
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
}

} // namespace

int main(int argc, char* argv[]) {
    raiseThreadStackLimit();
    auto config = parseArgs(argc, argv);
    int folly_argc = 1;
    folly::Init init(&folly_argc, &argv);

    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [thread %t] [%l] %v");

    if (config.compute_threads <= 0 || config.storage_io_threads <= 0 || config.thrift_io_threads <= 0 ||
        config.bolt_io_threads <= 0) {
        spdlog::error("--compute-threads/--storage-io-threads/--thrift-io-threads/--bolt-io-threads must be positive");
        return 1;
    }
    if (config.wt_cache_size_mb <= 0 || config.wt_evict_threads_max <= 0) {
        spdlog::error("--wt-cache-size-mb and --wt-evict-threads-max must be positive");
        return 1;
    }
    if (config.web_port < 0 || config.web_port > 65535) {
        spdlog::error("--web-port must be between 0 and 65535");
        return 1;
    }
    if (config.web_port > 0 && config.bolt_port <= 0) {
        // The console talks to Bolt; a Thrift-only deployment (notably the TCK)
        // must keep working without an explicit --web-port 0.
        spdlog::warn("Bolt is disabled (--bolt-port 0); web console is disabled as well");
        config.web_port = 0;
    }
#ifndef EUGRAPH_ENABLE_WEB_CONSOLE
    if (config.web_port > 0) {
        spdlog::error("this eugraph-server was built without the web console; reconfigure with "
                      "-DEUGRAPH_ENABLE_WEB_CONSOLE=ON or pass --web-port 0");
        return 1;
    }
#endif

    std::string txn_sync_cfg;
    if (config.wt_txn_sync == "none") {
        txn_sync_cfg = "transaction_sync=(enabled=false)";
    } else if (config.wt_txn_sync == "fsync") {
        txn_sync_cfg = "transaction_sync=(enabled=true,method=fsync)";
    } else {
        spdlog::error("--wt-txn-sync must be either 'fsync' or 'none'");
        return 1;
    }

    std::string data_wt_config = fmt::format("cache_size={}MB,eviction=(threads_max={}),{}", config.wt_cache_size_mb,
                                             config.wt_evict_threads_max, txn_sync_cfg);

    spdlog::info("Starting EuGraph server...");
    spdlog::info("  Thrift RPC port: {}", config.thrift_port);
    spdlog::info("  Data dir: {}", config.data_dir);
    spdlog::info("  WiredTiger data config: {}", data_wt_config);

    auto graph_manager = std::make_shared<GraphManager>();
    if (!graph_manager->init(config.data_dir, config.storage_io_threads, config.compute_threads,
                             GraphManager::kDefaultCheckpointIntervalSec, data_wt_config)) {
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
        bolt_server->start();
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
    server->setPort(config.thrift_port);
    server->setAllowPlaintextOnLoopback(true);
    server->setInterface(handler);

    server->setThreadManagerType(apache::thrift::ThriftServer::ThreadManagerType::SIMPLE);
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
    server->setThreadManagerFromExecutor(ioPool.get());
    spdlog::info("  Thrift handler/stream on IO pool ({} threads); query execution on compute pool ({} threads)",
                 config.thrift_io_threads, config.compute_threads);

    spdlog::info("EuGraph server initialized successfully");
    spdlog::info("Listening on Thrift RPC port {}...", config.thrift_port);

    server->serve();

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

    return 0;
}
