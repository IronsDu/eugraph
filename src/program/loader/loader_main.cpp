#include "program/loader/csv_loader.hpp"
#include "program/loader/loader_progress.hpp"
#include "program/shell/rpc_client.hpp"

#include <args.hxx>

#include <folly/init/Init.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

eugraph::loader::ProgressMode parseProgressMode(const std::string& raw) {
    if (raw == "auto")
        return eugraph::loader::ProgressMode::AUTO;
    if (raw == "plain")
        return eugraph::loader::ProgressMode::PLAIN;
    if (raw == "off")
        return eugraph::loader::ProgressMode::OFF;
    throw std::runtime_error("--progress must be auto|plain|off, got '" + raw + "'");
}

std::string formatElapsed(std::chrono::steady_clock::duration elapsed) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(1);
    oss << static_cast<double>(ms) / 1000.0 << "s";
    return oss.str();
}

} // namespace

int main(int argc, char* argv[]) {
    // Parse our args before folly::Init to avoid gflags conflicts
    args::ArgumentParser parser("EuGraph CSV loader (schema-driven).");
    parser.helpParams.addDefault = true;
    args::HelpFlag help(parser, "help", "Show this help menu", {"help"});
    args::ValueFlag<std::string> host_flag(parser, "host", "Server address", {"host"}, "127.0.0.1");
    args::ValueFlag<int> port_flag(parser, "port", "Server port", {"port"}, 9090);
    args::ValueFlag<std::string> schema_flag(
        parser, "path", "Schema config (JSON). Required: the only declaration entry point", {"schema"});
    args::ValueFlag<std::string> data_dir_flag(
        parser, "path", "Data directory; schema 'file' paths are resolved against it. Required", {"data-dir"});
    args::ValueFlag<std::string> graph_flag(parser, "name", "Target graph; created when missing (default: default)",
                                            {"graph"}, "default");
    args::ValueFlag<std::string> progress_flag(parser, "mode", "Progress display: auto (bar on a TTY) | plain | off",
                                               {"progress"}, "auto");
    args::ValueFlag<int> batch_size_flag(parser, "n", "Records per RPC batch", {"batch-size"}, 500);
    args::ValueFlag<int> rpc_connections_flag(
        parser, "n", "Number of concurrent RPC connections (also max in-flight batches per CSV file)",
        {"rpc-connections"}, 1);
    args::ValueFlag<int> rpc_timeout_flag(parser, "ms",
                                          "RPC timeout in milliseconds (0 = no timeout; index backfill needs more)",
                                          {"rpc-timeout-ms"}, 30000);
    args::ValueFlag<std::string> after_load_index_wait_flag(
        parser, "mode", "after_load index wait mode: settled (wait for PUBLIC) | none (do not wait)",
        {"after-load-index-wait"}, "settled");
    args::ValueFlag<int> index_wait_timeout_flag(
        parser, "ms", "Timeout in milliseconds for waiting for index builds to settle (positive)",
        {"index-wait-timeout-ms"}, 600000);
    args::ValueFlag<std::string> prevalidate_csv_flag(
        parser, "mode", "Pre-validate all CSV files before any DDL/write: on | off", {"prevalidate-csv"}, "on");
    args::Flag no_strict_flag(parser, "no-schema-strict",
                              "Infer types for columns not declared in the schema (default: error)",
                              {"no-schema-strict"});
    args::ValueFlag<std::string> relations_out_flag(
        parser, "dir",
        "Write the property-bounds sidecar to <dir>/<graph>.json (server reads <data-dir>/schema-relations/).",
        {"relations-out-dir"});
    args::Flag relations_only_flag(
        parser, "relations-only",
        "Write only the property-bounds sidecar and exit (no data load, no server connection).", {"relations-only"});
    args::Flag property_stats_flag(
        parser, "property-stats",
        "Scan numeric CSV properties and include their min/max bounds in the property-bounds sidecar "
        "(requires --relations-out-dir).",
        {"property-stats"});

    try {
        parser.ParseCLI(argc, argv);
    } catch (const args::Help&) {
        std::cout << parser;
        return 0;
    } catch (const args::ParseError& e) {
        std::cerr << e.what() << '\n';
        std::cerr << parser;
        return 1;
    } catch (const args::ValidationError& e) {
        std::cerr << e.what() << '\n';
        std::cerr << parser;
        return 1;
    }

    const std::string host = args::get(host_flag);
    const int port = args::get(port_flag);
    const std::string schema_path = args::get(schema_flag);
    const std::string data_dir = args::get(data_dir_flag);
    const std::string graph_name = args::get(graph_flag);
    const int batch_size = args::get(batch_size_flag);
    const int rpc_connections = args::get(rpc_connections_flag);
    const bool strict_types = !args::get(no_strict_flag);

    if (schema_path.empty() || data_dir.empty()) {
        std::cerr << "Error: --schema and --data-dir are required (the schema file is the only declaration entry "
                     "point)\n";
        std::cerr << parser;
        return 1;
    }
    const int rpc_timeout_ms = args::get(rpc_timeout_flag);
    const int index_wait_timeout_ms = args::get(index_wait_timeout_flag);
    if (batch_size <= 0 || rpc_connections <= 0 || rpc_timeout_ms < 0 || index_wait_timeout_ms <= 0) {
        std::cerr << "Error: --batch-size/--rpc-connections must be positive; "
                     "--rpc-timeout-ms must be non-negative (0 disables the RPC timeout); "
                     "--index-wait-timeout-ms must be positive\n";
        return 1;
    }

    eugraph::loader::IndexWaitMode after_load_index_wait;
    const std::string after_load_index_wait_value = args::get(after_load_index_wait_flag);
    if (after_load_index_wait_value == "settled") {
        after_load_index_wait = eugraph::loader::IndexWaitMode::Settled;
    } else if (after_load_index_wait_value == "none") {
        after_load_index_wait = eugraph::loader::IndexWaitMode::None;
    } else {
        std::cerr << "Error: --after-load-index-wait must be 'settled' or 'none', got '" << after_load_index_wait_value
                  << "'\n";
        return 1;
    }

    bool prevalidate_csv = true;
    const std::string prevalidate_csv_value = args::get(prevalidate_csv_flag);
    if (prevalidate_csv_value == "on") {
        prevalidate_csv = true;
    } else if (prevalidate_csv_value == "off") {
        prevalidate_csv = false;
    } else {
        std::cerr << "Error: --prevalidate-csv must be 'on' or 'off', got '" << prevalidate_csv_value << "'\n";
        return 1;
    }

    const std::string relations_out_dir = args::get(relations_out_flag);
    const bool relations_only = args::get(relations_only_flag);
    const bool property_stats = args::get(property_stats_flag);
    if (relations_only && relations_out_dir.empty()) {
        std::cerr << "Error: --relations-only requires --relations-out-dir\n";
        return 1;
    }
    if (property_stats && relations_out_dir.empty()) {
        std::cerr << "Error: --property-stats requires --relations-out-dir\n";
        return 1;
    }

    eugraph::loader::ProgressMode progress_mode;
    try {
        progress_mode = parseProgressMode(args::get(progress_flag));
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << '\n';
        return 1;
    }

    // Parse the schema before connecting: --relations-only must work without a
    // server, and a schema error should fail before any graph is touched.
    eugraph::loader::SchemaConfig config;
    try {
        config = eugraph::loader::loadSchemaConfig(schema_path, data_dir, strict_types);
    } catch (const std::exception& e) {
        spdlog::error("[loader] schema error: {}", e.what());
        return 1;
    }
    config.graph = graph_name;
    if (!relations_out_dir.empty()) {
        try {
            std::vector<eugraph::loader::PropertyStatsEntry> stats;
            if (property_stats)
                stats = eugraph::loader::scanPropertyStats(config);
            eugraph::loader::writeSchemaRelationsFile(config, relations_out_dir, stats);
        } catch (const std::exception& e) {
            spdlog::error("[loader] failed to write schema relations: {}", e.what());
            return 1;
        }
    }
    if (relations_only)
        return 0;

    // folly::Init only needs program name; our custom flags confuse gflags
    int folly_argc = 1;
    folly::Init init(&folly_argc, &argv);

    spdlog::set_level(spdlog::level::info);

    // 先连服务器：端口写错 / 服务没起时立刻失败，不要等解析完 schema、扫完数据目录才发现。
    //
    // 注意 `EuGraphRpcClient::connect()` 只建 channel（惰性连接），返回 true 不代表对端可达；
    // 因此这里用一次真实 RPC（listGraphs）做握手验证。
    auto reachable = [&](eugraph::shell::EuGraphRpcClient& c, int index) {
        try {
            (void)c.listGraphs();
            return true;
        } catch (const std::exception& e) {
            spdlog::error("[loader] Cannot reach server {}:{} (connection {} of {}): {}", host, port, index,
                          rpc_connections, e.what());
            return false;
        }
    };

    eugraph::shell::EuGraphRpcClient client(host, port, rpc_timeout_ms);
    if (!client.connect() || !reachable(client, 1))
        return 1;

    std::vector<std::unique_ptr<eugraph::shell::EuGraphRpcClient>> extra_clients;
    std::vector<eugraph::shell::EuGraphRpcClient*> clients;
    clients.reserve(static_cast<size_t>(rpc_connections));
    clients.push_back(&client);
    for (int i = 1; i < rpc_connections; i++) {
        auto extra = std::make_unique<eugraph::shell::EuGraphRpcClient>(host, port, rpc_timeout_ms);
        if (!extra->connect() || !reachable(*extra, i + 1))
            return 1;
        extra_clients.push_back(std::move(extra));
        clients.push_back(extra_clients.back().get());
    }
    spdlog::info("[loader] Connected to {}:{} with {} RPC connection(s)", host, port, clients.size());

    if (config.undeclared_files == "error") {
        auto undeclared = eugraph::loader::findUndeclaredCsvFiles(config);
        if (!undeclared.empty()) {
            std::string list;
            for (const auto& f : undeclared)
                list += "\n  " + f;
            spdlog::error("[loader] {} CSV file(s) under {} are not declared in the schema (declare them, add them "
                          "to 'ignore', or set \"undeclared_files\": \"ignore\"):{}",
                          undeclared.size(), data_dir, list);
            return 1;
        }
    }

    spdlog::info("[loader] graph='{}', rpc-connections={}, batch-size={}", config.graph, rpc_connections, batch_size);

    const auto started = std::chrono::steady_clock::now();
    try {
        eugraph::loader::ProgressReporter progress(progress_mode, std::cerr);
        eugraph::loader::LoadOptions options;
        options.batch_size = batch_size;
        options.progress = &progress;
        options.after_load_index_wait = after_load_index_wait;
        options.index_wait_timeout = std::chrono::milliseconds(index_wait_timeout_ms);
        options.prevalidate_csv = prevalidate_csv;
        const auto result = eugraph::loader::loadAll(clients, config, options);

        spdlog::info("[loader] Vertices: {} written", result.vertices_written);
        spdlog::info("[loader] Edges: {} written, {} skipped (endpoint unresolved)", result.edges_written,
                     result.edges_skipped);
        spdlog::info("[loader] All data loaded into graph '{}' in {}", config.graph,
                     formatElapsed(std::chrono::steady_clock::now() - started));
    } catch (const std::exception& e) {
        spdlog::error("[loader] load failed: {}", e.what());
        return 1;
    }

    return 0;
}
