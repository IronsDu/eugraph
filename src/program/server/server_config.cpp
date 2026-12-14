#include "program/server/server_config.hpp"

#include "common/config/env_vars.hpp"

#include <args.hxx>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <string_view>
#include <utility>

namespace eugraph::server {

namespace {

using json = nlohmann::json;

int defaultWebPort() {
#ifdef EUGRAPH_ENABLE_WEB_CONSOLE
    return 7475;
#else
    return 0;
#endif
}

std::string joinPath(const std::string& prefix, std::string_view key) {
    if (prefix.empty())
        return std::string(key);
    return prefix + "." + std::string(key);
}

bool validateComment(const json& value, const std::string& path, std::string& error) {
    const std::string field = joinPath(path, "_comment");
    if (value.is_string())
        return true;
    if (value.is_array()) {
        for (const auto& item : value) {
            if (!item.is_string()) {
                error = field + ": expected a string or an array of strings";
                return false;
            }
        }
        return true;
    }
    error = field + ": expected a string or an array of strings";
    return false;
}

bool checkAllowedKeys(const json& object, std::initializer_list<std::string_view> allowed, const std::string& path,
                      std::string& error) {
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (it.key() == "_comment") {
            if (!validateComment(it.value(), path, error))
                return false;
            continue;
        }
        bool known = false;
        for (std::string_view key : allowed) {
            if (it.key() == key) {
                known = true;
                break;
            }
        }
        if (!known) {
            error = joinPath(path, it.key()) + ": unknown field";
            return false;
        }
    }
    return true;
}

bool parseSizeString(std::string_view text, uint64_t& out, std::string& error) {
    if (text.empty()) {
        error = "expected a byte count";
        return false;
    }
    struct Suffix {
        std::string_view text;
        uint64_t multiplier;
    };
    static constexpr Suffix kSuffixes[] = {
        {"TiB", uint64_t{1} << 40}, {"GiB", uint64_t{1} << 30}, {"MiB", uint64_t{1} << 20},
        {"KiB", uint64_t{1} << 10}, {"B", 1},
    };

    std::string_view digits = text;
    uint64_t multiplier = 1;
    for (const auto& suffix : kSuffixes) {
        if (text.size() > suffix.text.size() && text.ends_with(suffix.text)) {
            digits = text.substr(0, text.size() - suffix.text.size());
            multiplier = suffix.multiplier;
            break;
        }
    }
    if (digits.empty()) {
        error = "expected a non-negative integer byte count (e.g. 1073741824 or \"1GiB\")";
        return false;
    }
    uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (ec != std::errc() || ptr != digits.data() + digits.size()) {
        error = "expected a non-negative integer byte count (e.g. 1073741824 or \"1GiB\")";
        return false;
    }
    if (multiplier != 1 && value > std::numeric_limits<uint64_t>::max() / multiplier) {
        error = "byte count overflows uint64";
        return false;
    }
    out = value * multiplier;
    return true;
}

bool parseJsonSize(const json& value, const std::string& path, uint64_t& out, std::string& error) {
    if (value.is_number_unsigned()) {
        out = value.get<uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const int64_t signed_value = value.get<int64_t>();
        if (signed_value < 0) {
            error = path + ": expected a non-negative size";
            return false;
        }
        out = static_cast<uint64_t>(signed_value);
        return true;
    }
    if (value.is_string()) {
        std::string detail;
        if (!parseSizeString(value.get_ref<const std::string&>(), out, detail)) {
            error = path + ": " + detail;
            return false;
        }
        return true;
    }
    error = path + ": expected a non-negative integer or size string";
    return false;
}

bool parseJsonInt(const json& value, const std::string& path, int64_t min_value, int64_t max_value, int& out,
                  std::string& error) {
    if (!(value.is_number_integer() || value.is_number_unsigned())) {
        error = path + ": expected an integer";
        return false;
    }
    int64_t parsed = 0;
    if (value.is_number_unsigned()) {
        const uint64_t unsigned_value = value.get<uint64_t>();
        if (unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            error = path + ": integer out of range";
            return false;
        }
        parsed = static_cast<int64_t>(unsigned_value);
    } else {
        parsed = value.get<int64_t>();
    }
    if (parsed < min_value || parsed > max_value) {
        error = path + ": integer out of range [" + std::to_string(min_value) + ", " + std::to_string(max_value) + "]";
        return false;
    }
    out = static_cast<int>(parsed);
    return true;
}

bool parseJsonString(const json& value, const std::string& path, std::string& out, std::string& error) {
    if (!value.is_string()) {
        error = path + ": expected a string";
        return false;
    }
    out = value.get<std::string>();
    return true;
}

bool parseJsonBool(const json& value, const std::string& path, bool& out, std::string& error) {
    if (!value.is_boolean()) {
        error = path + ": expected a boolean";
        return false;
    }
    out = value.get<bool>();
    return true;
}

std::string resolveConfigPath(const std::filesystem::path& config_dir, const std::string& value) {
    std::filesystem::path path(value);
    if (path.is_relative())
        path = config_dir / path;
    return path.lexically_normal().string();
}

bool applyJsonConfig(const json& root, const std::filesystem::path& config_dir, ServerConfig& cfg,
                     std::string& error) {
    if (!root.is_object()) {
        error = "root must be an object";
        return false;
    }
    if (!checkAllowedKeys(root, {"version", "server", "query"}, "", error))
        return false;
    if (!root.contains("version")) {
        error = "missing required field 'version'";
        return false;
    }
    int version = 0;
    if (!parseJsonInt(root["version"], "version", 1, 1, version, error))
        return false;

    if (root.contains("server")) {
        const auto& server = root["server"];
        if (!server.is_object()) {
            error = "server: expected an object";
            return false;
        }
        if (!checkAllowedKeys(server,
                              {"data_dir", "thrift_port", "bolt_port", "compute_threads", "storage_io_threads",
                               "thrift_io_threads", "bolt_io_threads", "wt", "web"},
                              "server", error))
            return false;

        auto read_int = [&](const char* key, int min_value, int max_value, int& target) -> bool {
            if (!server.contains(key))
                return true;
            return parseJsonInt(server[key], joinPath("server", key), min_value, max_value, target, error);
        };

        if (server.contains("data_dir")) {
            std::string raw;
            if (!parseJsonString(server["data_dir"], "server.data_dir", raw, error))
                return false;
            if (raw.empty()) {
                error = "server.data_dir: must not be empty";
                return false;
            }
            cfg.data_dir = resolveConfigPath(config_dir, raw);
        }
        if (!read_int("thrift_port", 1, 65535, cfg.thrift_port) || !read_int("bolt_port", 0, 65535, cfg.bolt_port) ||
            !read_int("compute_threads", 1, 100000, cfg.compute_threads) ||
            !read_int("storage_io_threads", 1, 100000, cfg.storage_io_threads) ||
            !read_int("thrift_io_threads", 1, 100000, cfg.thrift_io_threads) ||
            !read_int("bolt_io_threads", 1, 100000, cfg.bolt_io_threads))
            return false;

        if (server.contains("wt")) {
            const auto& wt = server["wt"];
            if (!wt.is_object()) {
                error = "server.wt: expected an object";
                return false;
            }
            if (!checkAllowedKeys(wt, {"cache_size_mb", "evict_threads_max", "txn_sync"}, "server.wt", error))
                return false;
            if (wt.contains("cache_size_mb") &&
                !parseJsonInt(wt["cache_size_mb"], "server.wt.cache_size_mb", 1, 100000000, cfg.wt_cache_size_mb,
                              error))
                return false;
            if (wt.contains("evict_threads_max") &&
                !parseJsonInt(wt["evict_threads_max"], "server.wt.evict_threads_max", 1, 100000000,
                              cfg.wt_evict_threads_max, error))
                return false;
            if (wt.contains("txn_sync") &&
                !parseJsonString(wt["txn_sync"], "server.wt.txn_sync", cfg.wt_txn_sync, error))
                return false;
        }

        if (server.contains("web")) {
            const auto& web = server["web"];
            if (!web.is_object()) {
                error = "server.web: expected an object";
                return false;
            }
            if (!checkAllowedKeys(web, {"port", "bind", "allowed_origins"}, "server.web", error))
                return false;
            if (web.contains("port") &&
                !parseJsonInt(web["port"], "server.web.port", 0, 65535, cfg.web_port, error))
                return false;
            if (web.contains("bind") && !parseJsonString(web["bind"], "server.web.bind", cfg.web_bind, error))
                return false;
            if (web.contains("allowed_origins")) {
                const auto& origins = web["allowed_origins"];
                if (!origins.is_array()) {
                    error = "server.web.allowed_origins: expected an array of strings";
                    return false;
                }
                std::vector<std::string> parsed;
                parsed.reserve(origins.size());
                for (size_t i = 0; i < origins.size(); ++i) {
                    const std::string path = "server.web.allowed_origins[" + std::to_string(i) + "]";
                    if (!origins[i].is_string()) {
                        error = path + ": expected a string";
                        return false;
                    }
                    parsed.push_back(origins[i].get<std::string>());
                }
                cfg.web_allowed_origins = std::move(parsed);
            }
        }
    }

    if (root.contains("query")) {
        const auto& query = root["query"];
        if (!query.is_object()) {
            error = "query: expected an object";
            return false;
        }
        if (!checkAllowedKeys(query, {"memory", "spill"}, "query", error))
            return false;

        if (query.contains("memory")) {
            const auto& memory = query["memory"];
            if (!memory.is_object()) {
                error = "query.memory: expected an object";
                return false;
            }
            if (!checkAllowedKeys(memory, {"limit", "global_limit"}, "query.memory", error))
                return false;
            if (memory.contains("limit") &&
                !parseJsonSize(memory["limit"], "query.memory.limit", cfg.query_memory.query_limit_bytes, error))
                return false;
            if (memory.contains("global_limit") &&
                !parseJsonSize(memory["global_limit"], "query.memory.global_limit",
                               cfg.query_memory.global_limit_bytes, error))
                return false;
        }

        if (query.contains("spill")) {
            const auto& spill = query["spill"];
            if (!spill.is_object()) {
                error = "query.spill: expected an object";
                return false;
            }
            if (!checkAllowedKeys(spill, {"enabled", "dir", "max_bytes_per_query"}, "query.spill", error))
                return false;
            if (spill.contains("enabled") &&
                !parseJsonBool(spill["enabled"], "query.spill.enabled", cfg.query_memory.spill_enabled, error))
                return false;
            if (spill.contains("dir")) {
                std::string raw;
                if (!parseJsonString(spill["dir"], "query.spill.dir", raw, error))
                    return false;
                if (raw.empty()) {
                    error = "query.spill.dir: must not be empty";
                    return false;
                }
                cfg.query_memory.spill_dir = resolveConfigPath(config_dir, raw);
            }
            if (spill.contains("max_bytes_per_query") &&
                !parseJsonSize(spill["max_bytes_per_query"], "query.spill.max_bytes_per_query",
                               cfg.query_memory.spill_max_bytes, error))
                return false;
        }
    }
    return true;
}

bool applyConfigFile(ServerConfig& cfg, const std::string& config_file, std::string& error) {
    std::ifstream input(config_file);
    if (!input) {
        error = "cannot read config '" + config_file + "'";
        return false;
    }
    json root;
    try {
        input >> root;
    } catch (const json::exception& e) {
        error = "invalid config '" + config_file + "': " + e.what();
        return false;
    }
    const std::filesystem::path path(config_file);
    const std::filesystem::path config_dir = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    std::string detail;
    if (!applyJsonConfig(root, config_dir, cfg, detail)) {
        error = "invalid config '" + config_file + "': " + detail;
        return false;
    }
    return true;
}

bool applyEnvironment(ServerConfig& cfg, std::string& error) {
    auto read_size = [&](const char* name, uint64_t& target) -> bool {
        const char* raw = std::getenv(name);
        if (raw == nullptr || *raw == '\0')
            return true;
        std::string detail;
        if (!parseSizeString(raw, target, detail)) {
            error = std::string("invalid environment variable ") + name + ": " + detail;
            return false;
        }
        return true;
    };
    if (!read_size(config::kEnvQueryMemoryBytes, cfg.query_memory.query_limit_bytes) ||
        !read_size(config::kEnvGlobalQueryMemoryBytes, cfg.query_memory.global_limit_bytes) ||
        !read_size(config::kEnvSpillMaxBytes, cfg.query_memory.spill_max_bytes))
        return false;

    if (const char* raw = std::getenv(config::kEnvSpillDir); raw != nullptr && *raw != '\0')
        cfg.query_memory.spill_dir = raw;
    if (const char* raw = std::getenv(config::kEnvSpillOff); raw != nullptr && *raw != '\0') {
        const std::string_view value(raw);
        if (value == "1")
            cfg.query_memory.spill_enabled = false;
        else if (value != "0") {
            error = "invalid environment variable EUGRAPH_SPILL_OFF: expected 0 or 1";
            return false;
        }
    }
    return true;
}

bool validateServerConfig(ServerConfig& cfg, std::string& error) {
    if (cfg.compute_threads <= 0 || cfg.storage_io_threads <= 0 || cfg.thrift_io_threads <= 0 ||
        cfg.bolt_io_threads <= 0) {
        error = "compute_threads/storage_io_threads/thrift_io_threads/bolt_io_threads must be positive";
        return false;
    }
    if (cfg.wt_cache_size_mb <= 0 || cfg.wt_evict_threads_max <= 0) {
        error = "wt.cache_size_mb and wt.evict_threads_max must be positive";
        return false;
    }
    if (cfg.thrift_port < 1 || cfg.thrift_port > 65535) {
        error = "thrift_port must be between 1 and 65535";
        return false;
    }
    if (cfg.bolt_port < 0 || cfg.bolt_port > 65535) {
        error = "bolt_port must be between 0 and 65535";
        return false;
    }
    if (cfg.web_port < 0 || cfg.web_port > 65535) {
        error = "web_port must be between 0 and 65535";
        return false;
    }
    if (cfg.wt_txn_sync != "fsync" && cfg.wt_txn_sync != "none") {
        error = "wt.txn_sync must be 'fsync' or 'none'";
        return false;
    }
    if (cfg.data_dir.empty()) {
        error = "data_dir must not be empty";
        return false;
    }
    if (cfg.web_port > 0 && cfg.bolt_port <= 0) {
        spdlog::warn("Bolt is disabled (bolt_port 0); web console is disabled as well");
        cfg.web_port = 0;
    }
#ifndef EUGRAPH_ENABLE_WEB_CONSOLE
    if (cfg.web_port > 0) {
        error = "this eugraph-server was built without the web console; reconfigure with "
                "-DEUGRAPH_ENABLE_WEB_CONSOLE=ON or pass --web-port 0";
        return false;
    }
#endif
    if (cfg.query_memory.spill_dir.empty())
        cfg.query_memory.spill_dir = (std::filesystem::path(cfg.data_dir) / "spill").lexically_normal().string();
    return true;
}

} // namespace

ServerConfigParseResult parseServerConfig(int argc, char* argv[]) {
    ServerConfigParseResult result;
    result.config.web_port = defaultWebPort();

    args::ArgumentParser parser("EuGraph server.");
    parser.helpParams.addDefault = true;
    args::HelpFlag help(parser, "help", "Show this help menu", {'h', "help"});
    args::ValueFlag<std::string> config_file(parser, "path", "Path to JSON configuration file", {"config"}, "");
    args::ValueFlag<int> thrift_port(parser, "port", "Thrift RPC port", {"thrift-port"}, result.config.thrift_port);
    args::ValueFlag<int> bolt_port(parser, "port", "Bolt protocol port; 0 disables Bolt", {"bolt-port"},
                                   result.config.bolt_port);
    args::ValueFlag<std::string> data_dir(parser, "path", "Data directory", {'d', "data-dir"},
                                          result.config.data_dir);
    args::ValueFlag<int> compute_threads(parser, "n", "Query compute threads", {"compute-threads"},
                                         result.config.compute_threads);
    args::ValueFlag<int> storage_io_threads(parser, "n", "Storage IO threads", {"storage-io-threads"},
                                            result.config.storage_io_threads);
    args::ValueFlag<int> thrift_io_threads(parser, "n", "Thrift IO and handler executor threads", {"thrift-io-threads"},
                                          result.config.thrift_io_threads);
    args::ValueFlag<int> bolt_io_threads(parser, "n", "Bolt EventBase threads", {"bolt-io-threads"},
                                         result.config.bolt_io_threads);
    args::ValueFlag<int> wt_cache_size_mb(parser, "n", "WiredTiger data cache size in MB", {"wt-cache-size-mb"},
                                          result.config.wt_cache_size_mb);
    args::ValueFlag<int> wt_evict_threads_max(parser, "n", "WiredTiger max eviction threads",
                                              {"wt-evict-threads-max"}, result.config.wt_evict_threads_max);
    args::ValueFlag<std::string> wt_txn_sync(parser, "mode", "WiredTiger commit sync: fsync|none", {"wt-txn-sync"},
                                             result.config.wt_txn_sync);
    args::ValueFlag<int> web_port(parser, "port", "Web console HTTP port; 0 disables", {"web-port"},
                                  result.config.web_port);
    args::ValueFlag<std::string> web_bind(parser, "addr", "Web console bind address (IPv4)", {"web-bind"},
                                          result.config.web_bind);
    args::ValueFlagList<std::string> web_allowed_origin(
        parser, "origin", "Additional allowed WebSocket Origin (repeatable)", {"web-allowed-origin"});

    try {
        parser.ParseCLI(argc, argv);
    } catch (const args::Help&) {
        std::ostringstream help_text;
        help_text << parser;
        result.help_requested = true;
        result.help_text = help_text.str();
        return result;
    } catch (const args::ParseError& e) {
        result.error = e.what();
        return result;
    } catch (const args::ValidationError& e) {
        result.error = e.what();
        return result;
    }

    if (config_file.Matched()) {
        result.config_file = args::get(config_file);
        std::string error;
        if (!applyConfigFile(result.config, result.config_file, error)) {
            result.error = std::move(error);
            return result;
        }
    }
    std::string error;
    if (!applyEnvironment(result.config, error)) {
        result.error = std::move(error);
        return result;
    }

    auto apply_int = [](args::ValueFlag<int>& flag, int& target) {
        if (flag.Matched())
            target = args::get(flag);
    };
    auto apply_string = [](args::ValueFlag<std::string>& flag, std::string& target) {
        if (flag.Matched())
            target = args::get(flag);
    };
    apply_int(thrift_port, result.config.thrift_port);
    apply_int(bolt_port, result.config.bolt_port);
    apply_string(data_dir, result.config.data_dir);
    apply_int(compute_threads, result.config.compute_threads);
    apply_int(storage_io_threads, result.config.storage_io_threads);
    apply_int(thrift_io_threads, result.config.thrift_io_threads);
    apply_int(bolt_io_threads, result.config.bolt_io_threads);
    apply_int(wt_cache_size_mb, result.config.wt_cache_size_mb);
    apply_int(wt_evict_threads_max, result.config.wt_evict_threads_max);
    apply_string(wt_txn_sync, result.config.wt_txn_sync);
    apply_int(web_port, result.config.web_port);
    apply_string(web_bind, result.config.web_bind);
    if (web_allowed_origin.Matched())
        result.config.web_allowed_origins = args::get(web_allowed_origin);

    if (!validateServerConfig(result.config, error)) {
        result.error = std::move(error);
        return result;
    }
    return result;
}

} // namespace eugraph::server
