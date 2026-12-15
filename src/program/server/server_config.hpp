#pragma once

#include "common/config/query_memory_config.hpp"

#include <string>
#include <vector>

namespace eugraph::server {

/// Resolved eugraph-server startup configuration.
///
/// Sources are merged in this order (later wins):
/// built-in defaults < JSON config file < environment variables < explicit CLI.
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
    int web_port = 0; // parseServerConfig() sets the build-dependent default
    std::string web_bind = "127.0.0.1";
    std::vector<std::string> web_allowed_origins;
    QueryMemoryConfig query_memory;
};

struct ServerConfigParseResult {
    ServerConfig config;
    std::string error;
    std::string help_text;
    std::string config_file;
    bool help_requested = false;
};

/// Parse command-line flags, JSON config file, environment overrides and
/// validate the result. Never starts threads or touches the data directory.
ServerConfigParseResult parseServerConfig(int argc, char* argv[]);

} // namespace eugraph::server
