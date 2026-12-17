#include <gtest/gtest.h>

#include "program/server/server_config.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "test_platform.hpp"

using namespace eugraph;
using namespace eugraph::server;

namespace {

class ScopedEnv {
public:
    explicit ScopedEnv(const char* name) : name_(name) {
        if (const char* old = std::getenv(name))
            old_ = old;
        eugraph::test::unsetEnv(name);
    }
    ~ScopedEnv() {
        if (old_.has_value())
            eugraph::test::setEnv(name_, old_->c_str(), 1);
        else
            eugraph::test::unsetEnv(name_);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    const char* name_;
    std::optional<std::string> old_;
};

class ServerConfigTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    ScopedEnv query_memory_{"EUGRAPH_QUERY_MEMORY_BYTES"};
    ScopedEnv global_memory_{"EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES"};
    ScopedEnv spill_dir_{"EUGRAPH_SPILL_DIR"};
    ScopedEnv spill_max_{"EUGRAPH_SPILL_MAX_BYTES"};
    ScopedEnv spill_off_{"EUGRAPH_SPILL_OFF"};

    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() /
               ("eugraph_server_config_test_" + std::to_string(eugraph::test::processId()) + "_" +
                std::to_string(::testing::UnitTest::GetInstance()->current_test_info()->line()));
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
    }
    void TearDown() override {
        std::filesystem::remove_all(dir_);
    }

    std::string writeConfig(const std::string& content, const std::string& name = "server.json") {
        const auto path = dir_ / name;
        std::ofstream out(path);
        out << content;
        out.close();
        return path.string();
    }

    static ServerConfigParseResult parse(std::vector<std::string> args) {
        for (auto& arg : args)
            arg.push_back('\0');
        std::vector<char*> argv;
        argv.reserve(args.size());
        for (auto& arg : args)
            argv.push_back(arg.data());
        return parseServerConfig(static_cast<int>(argv.size()), argv.data());
    }
};

constexpr uint64_t kGiB = uint64_t{1} << 30;

} // namespace

TEST_F(ServerConfigTest, DefaultsKeepExistingValuesAndHaveFiniteMemoryBudgets) {
    auto parsed = parse({"eugraph-server"});
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.config.thrift_port, 9090);
    EXPECT_EQ(parsed.config.bolt_port, 7687);
    EXPECT_EQ(parsed.config.compute_threads, 4);
    EXPECT_EQ(parsed.config.wt_cache_size_mb, 256);
    EXPECT_EQ(parsed.config.query_memory.query_limit_bytes, 1 * kGiB);
    EXPECT_EQ(parsed.config.query_memory.global_limit_bytes, 4 * kGiB);
    EXPECT_EQ(parsed.config.query_memory.spill_max_bytes, 8 * kGiB);
    EXPECT_TRUE(parsed.config.query_memory.spill_enabled);
    EXPECT_EQ(parsed.config.query_memory.spill_dir,
              (std::filesystem::path(parsed.config.data_dir) / "spill").lexically_normal().string());
}

TEST_F(ServerConfigTest, JsonOverridesDefaultsAndResolvesRelativePaths) {
    const auto file = writeConfig(R"({
      "_comment": ["test config", "relative paths"],
      "version": 1,
      "server": {
        "data_dir": "../data-dir",
        "thrift_port": 9191,
        "compute_threads": 2,
        "wt": {"cache_size_mb": 300, "evict_threads_max": 5, "txn_sync": "none"}
      },
      "query": {
        "memory": {"limit": "2GiB", "global_limit": "6GiB"},
        "spill": {"enabled": false, "dir": "tmp/spill", "max_bytes_per_query": "9GiB"}
      }
    })");
    auto parsed = parse({"eugraph-server", "--config", file});
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.config.data_dir, (dir_ / "../data-dir").lexically_normal().string());
    EXPECT_EQ(parsed.config.thrift_port, 9191);
    EXPECT_EQ(parsed.config.compute_threads, 2);
    EXPECT_EQ(parsed.config.wt_cache_size_mb, 300);
    EXPECT_EQ(parsed.config.wt_evict_threads_max, 5);
    EXPECT_EQ(parsed.config.wt_txn_sync, "none");
    EXPECT_EQ(parsed.config.query_memory.query_limit_bytes, 2 * kGiB);
    EXPECT_EQ(parsed.config.query_memory.global_limit_bytes, 6 * kGiB);
    EXPECT_EQ(parsed.config.query_memory.spill_max_bytes, 9 * kGiB);
    EXPECT_FALSE(parsed.config.query_memory.spill_enabled);
    EXPECT_EQ(parsed.config.query_memory.spill_dir, (dir_ / "tmp/spill").lexically_normal().string());
}

TEST_F(ServerConfigTest, PrecedenceIsCliOverEnvOverJsonOverDefaults) {
    const auto file = writeConfig(R"({
      "version": 1,
      "server": {"compute_threads": 2, "thrift_port": 9191},
      "query": {"memory": {"limit": "2GiB"}}
    })");
    eugraph::test::setEnv("EUGRAPH_QUERY_MEMORY_BYTES", "3GiB", 1);
    auto parsed = parse({"eugraph-server", "--config", file, "--compute-threads", "8", "--thrift-port", "9292"});
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.config.compute_threads, 8);                        // explicit CLI
    EXPECT_EQ(parsed.config.thrift_port, 9292);                         // explicit CLI
    EXPECT_EQ(parsed.config.query_memory.query_limit_bytes, 3 * kGiB);  // env over JSON
    EXPECT_EQ(parsed.config.query_memory.global_limit_bytes, 4 * kGiB); // untouched default
}

TEST_F(ServerConfigTest, EnvironmentOverridesJsonButNotExplicitCli) {
    const auto file = writeConfig(R"({
      "version": 1,
      "query": {"spill": {"enabled": true, "max_bytes_per_query": "9GiB"}}
    })");
    eugraph::test::setEnv("EUGRAPH_SPILL_MAX_BYTES", "10GiB", 1);
    eugraph::test::setEnv("EUGRAPH_SPILL_OFF", "1", 1);
    auto parsed = parse({"eugraph-server", "--config", file});
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.config.query_memory.spill_max_bytes, 10 * kGiB);
    EXPECT_FALSE(parsed.config.query_memory.spill_enabled);
}

TEST_F(ServerConfigTest, DefaultSpillDirFollowsEffectiveDataDir) {
    const auto file = writeConfig(R"({
      "version": 1,
      "server": {"data_dir": "json-data"}
    })");
    auto parsed = parse({"eugraph-server", "--config", file, "--data-dir", "cli-data"});
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.config.data_dir, "cli-data");
    EXPECT_EQ(parsed.config.query_memory.spill_dir, (std::filesystem::path("cli-data") / "spill").string());
}

TEST_F(ServerConfigTest, RejectsUnknownFieldsWithFullPath) {
    const auto file = writeConfig(R"({
      "version": 1,
      "server": {"comput_threads": 2}
    })");
    auto parsed = parse({"eugraph-server", "--config", file});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("server.comput_threads: unknown field"), std::string::npos) << parsed.error;
}

TEST_F(ServerConfigTest, RequiresSupportedVersion) {
    const auto missing = writeConfig("{}", "missing-version.json");
    auto parsed = parse({"eugraph-server", "--config", missing});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("version"), std::string::npos) << parsed.error;

    const auto unsupported = writeConfig(R"({"version": 2})", "version-2.json");
    parsed = parse({"eugraph-server", "--config", unsupported});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("version"), std::string::npos) << parsed.error;
}

TEST_F(ServerConfigTest, RejectsBadTypesAndSizes) {
    const auto bad_size = writeConfig(R"({"version": 1, "query": {"memory": {"limit": "1GB"}}})", "bad-size.json");
    auto parsed = parse({"eugraph-server", "--config", bad_size});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("query.memory.limit"), std::string::npos) << parsed.error;

    const auto bad_bool = writeConfig(R"({"version": 1, "query": {"spill": {"enabled": "yes"}}})", "bad-bool.json");
    parsed = parse({"eugraph-server", "--config", bad_bool});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("query.spill.enabled"), std::string::npos) << parsed.error;
}

TEST_F(ServerConfigTest, RejectsMissingOrMalformedFile) {
    auto parsed = parse({"eugraph-server", "--config", (dir_ / "missing.json").string()});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("cannot read config"), std::string::npos) << parsed.error;

    const auto malformed = writeConfig("{not json", "malformed.json");
    parsed = parse({"eugraph-server", "--config", malformed});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("invalid config"), std::string::npos) << parsed.error;
}

TEST_F(ServerConfigTest, RejectsInvalidEnvironmentValues) {
    eugraph::test::setEnv("EUGRAPH_QUERY_MEMORY_BYTES", "not-a-size", 1);
    auto parsed = parse({"eugraph-server"});
    ASSERT_FALSE(parsed.error.empty());
    EXPECT_NE(parsed.error.find("EUGRAPH_QUERY_MEMORY_BYTES"), std::string::npos) << parsed.error;
}

TEST_F(ServerConfigTest, HelpDoesNotReadConfigFile) {
    auto parsed = parse({"eugraph-server", "--help"});
    EXPECT_TRUE(parsed.help_requested);
    EXPECT_TRUE(parsed.error.empty());
    EXPECT_NE(parsed.help_text.find("--config"), std::string::npos) << parsed.help_text;
}
