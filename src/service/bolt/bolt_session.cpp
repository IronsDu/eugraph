#include "service/bolt/bolt_session.hpp"
#include "query/physical_plan/explain/explain.hpp"

#include "common/types/query_error.hpp"

#include <spdlog/spdlog.h>

namespace eugraph {
namespace service {
namespace bolt {

namespace {

int64_t elapsedMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

using PackValue = packstream::Value;
using PackMap = std::unordered_map<std::string, packstream::PackStreamValueStorage>;
using PackList = std::vector<packstream::PackStreamValueStorage>;

packstream::PackStreamValueStorage ps(int64_t value) {
    return packstream::PackStreamValueStorage{PackValue{value}};
}
packstream::PackStreamValueStorage ps(double value) {
    return packstream::PackStreamValueStorage{PackValue{value}};
}
packstream::PackStreamValueStorage ps(std::string value) {
    return packstream::PackStreamValueStorage{PackValue{std::move(value)}};
}
packstream::PackStreamValueStorage psMap(PackMap value) {
    return packstream::PackStreamValueStorage{PackValue{std::move(value)}};
}
packstream::PackStreamValueStorage psList(PackList value) {
    return packstream::PackStreamValueStorage{PackValue{std::move(value)}};
}

PackList stringsToPackList(const std::vector<std::string>& values) {
    PackList list;
    list.reserve(values.size());
    for (const auto& value : values)
        list.push_back(ps(value));
    return list;
}

std::string neo4jOperatorType(const std::string& name) {
    // Neo4j Browser/cypher-shell recognize the standard operator names; keep
    // eugraph-specific operators readable but map the common ones.
    if (name == "Project")
        return "Projection";
    if (name == "Aggregate")
        return "Aggregation";
    if (name == "Expand")
        return "Expand(All)";
    if (name == "VarLenExpand")
        return "VarLengthExpand(All)";
    if (name == "ProjectionExtract" || name == "LateMaterialize")
        return "Projection";
    if (name == "LeftJoin")
        return "Optional";
    return name;
}

PackMap planNodeToValue(const compute::ExplainNode& node) {
    PackMap map;
    map.emplace("operatorType", ps(neo4jOperatorType(node.operator_name)));
    PackMap args;
    std::string details;
    for (size_t i = 0; i < node.details.size(); ++i) {
        if (i > 0)
            details += ", ";
        details += node.details[i];
    }
    args.emplace("Details", ps(std::move(details)));
    if (!node.plan_source.empty())
        args.emplace("PlanSource", ps(node.plan_source));
    args.emplace("EstimatedRows", ps(node.estimated_rows.value_or(0.0)));
    map.emplace("args", psMap(std::move(args)));
    PackList identifiers;
    for (const auto& id : node.identifiers)
        identifiers.push_back(ps(id));
    map.emplace("identifiers", psList(std::move(identifiers)));
    map.emplace("estimatedRows", ps(node.estimated_rows.value_or(0.0)));
    PackList children;
    for (const auto& child : node.children) {
        if (child)
            children.push_back(packstream::PackStreamValueStorage{planNodeToValue(*child)});
    }
    map.emplace("children", psList(std::move(children)));
    return map;
}

PackMap profileEugraphNode(const compute::ProfileNode& node) {
    PackMap map;
    map.emplace("chunks", ps(static_cast<int64_t>(node.chunks)));
    map.emplace("scanRows", ps(static_cast<int64_t>(node.scan_rows)));
    map.emplace("selfTimeMs", ps(static_cast<double>(node.self_wall_ns) / 1e6));
    map.emplace("inclusiveTimeMs", ps(static_cast<double>(node.inclusive_wall_ns) / 1e6));
    map.emplace("selfCpuMs", ps(static_cast<double>(node.self_cpu_ns) / 1e6));
    map.emplace("inclusiveCpuMs", ps(static_cast<double>(node.inclusive_cpu_ns) / 1e6));
    map.emplace("ioDispatches", ps(static_cast<int64_t>(node.io_dispatches)));
    map.emplace("wtSearch", ps(static_cast<int64_t>(node.wt_search)));
    map.emplace("wtSearchNear", ps(static_cast<int64_t>(node.wt_search_near)));
    map.emplace("prefetchHits", ps(static_cast<int64_t>(node.prefetch_hits)));
    map.emplace("prefetchMisses", ps(static_cast<int64_t>(node.prefetch_misses)));
    map.emplace("memPeakBytes", ps(static_cast<int64_t>(node.memory_peak_bytes)));
    map.emplace("memLimitHits", ps(static_cast<int64_t>(node.memory_limit_hits)));
    map.emplace("spillFiles", ps(static_cast<int64_t>(node.spill_files)));
    map.emplace("spillWriteBytes", ps(static_cast<int64_t>(node.spill_write_bytes)));
    map.emplace("spillReadBytes", ps(static_cast<int64_t>(node.spill_read_bytes)));
    return map;
}

PackValue profileNodeToValue(const compute::ProfileNode& node, const compute::QueryProfile* summary = nullptr,
                             bool root = false) {
    PackMap map;
    map.emplace("operatorType", ps(node.operator_type + "@eugraph"));
    PackMap args;
    args.emplace("Details", ps(node.details));
    // cypher-shell builds its plan columns from these standard argument keys;
    // without them it omits the Rows / DB Hits columns entirely.
    args.emplace("DbHits", ps(static_cast<int64_t>(node.db_hits)));
    args.emplace("Rows", ps(static_cast<int64_t>(node.rows)));
    // The JS driver exposes args as ProfiledPlan.arguments; the Java/cypher-shell
    // renderer prints all argument *values* in its "Other" column without keys.
    // Keep the custom metrics as one nested map so that column stays readable.
    auto eugraph = profileEugraphNode(node);
    if (summary != nullptr && root) {
        // The root node's own counters usually differ from the statement totals
        // (planning/commit dispatches, child operators). Keep the root's node
        // metrics and expose totals under explicit total* names so neither the
        // Web cards nor cypher-shell's Other column silently show the root's 0.
        eugraph.emplace("planningMs", ps(static_cast<double>(summary->planning_ns) / 1e6));
        eugraph.emplace("executionMs", ps(static_cast<double>(summary->execution_ns) / 1e6));
        eugraph.emplace("commitMs", ps(static_cast<double>(summary->commit_ns) / 1e6));
        eugraph.emplace("totalRows", ps(static_cast<int64_t>(summary->rows)));
        eugraph.emplace("totalChunks", ps(static_cast<int64_t>(summary->chunks)));
        eugraph.emplace("totalDbHits", ps(static_cast<int64_t>(summary->db_hits)));
        eugraph.emplace("totalIoDispatches", ps(static_cast<int64_t>(summary->io_dispatches)));
        eugraph.emplace("totalWtSearch", ps(static_cast<int64_t>(summary->wt_search)));
        eugraph.emplace("totalWtSearchNear", ps(static_cast<int64_t>(summary->wt_search_near)));
        eugraph.emplace("totalScanRows", ps(static_cast<int64_t>(summary->scan_rows)));
        eugraph.emplace("totalPrefetchHits", ps(static_cast<int64_t>(summary->prefetch_hits)));
        eugraph.emplace("totalPrefetchMisses", ps(static_cast<int64_t>(summary->prefetch_misses)));
        eugraph.emplace("queryMemPeakBytes", ps(static_cast<int64_t>(summary->query_memory_peak_bytes)));
        eugraph.emplace("queryMemLimitBytes", ps(static_cast<int64_t>(summary->query_memory_limit_bytes)));
        eugraph.emplace("globalMemPeakBytes", ps(static_cast<int64_t>(summary->global_memory_peak_bytes)));
        eugraph.emplace("globalMemLimitBytes", ps(static_cast<int64_t>(summary->global_memory_limit_bytes)));
        eugraph.emplace("querySpillFiles", ps(static_cast<int64_t>(summary->spill_files)));
        eugraph.emplace("querySpillWriteBytes", ps(static_cast<int64_t>(summary->spill_write_bytes)));
        eugraph.emplace("querySpillReadBytes", ps(static_cast<int64_t>(summary->spill_read_bytes)));
        eugraph.emplace("querySpillPeakBytes", ps(static_cast<int64_t>(summary->spill_peak_bytes)));
    }
    args.emplace("eugraph", psMap(std::move(eugraph)));
    map.emplace("args", psMap(std::move(args)));
    map.emplace("identifiers", psList(stringsToPackList(node.identifiers)));
    map.emplace("dbHits", ps(static_cast<int64_t>(node.db_hits)));
    map.emplace("rows", ps(static_cast<int64_t>(node.rows)));
    // The Java driver's ProfiledPlan.time is a long (milliseconds); sending a
    // double here fails with "Cannot coerce FLOAT to Java long without losing
    // precision" in cypher-shell. Keep the precise value under eugraph.*.
    map.emplace("time", ps(static_cast<int64_t>((node.self_wall_ns + 500000) / 1000000)));

    PackList children;
    children.reserve(node.children.size());
    for (const auto& child : node.children)
        children.push_back(packstream::PackStreamValueStorage{profileNodeToValue(*child)});
    map.emplace("children", psList(std::move(children)));
    map.emplace("eugraph", psMap(profileEugraphNode(node)));
    return PackValue{std::move(map)};
}

PackMap profileSummaryEugraph(const compute::QueryProfile& profile) {
    PackMap map;
    map.emplace("planningMs", ps(static_cast<double>(profile.planning_ns) / 1e6));
    map.emplace("executionMs", ps(static_cast<double>(profile.execution_ns) / 1e6));
    map.emplace("commitMs", ps(static_cast<double>(profile.commit_ns) / 1e6));
    map.emplace("rows", ps(static_cast<int64_t>(profile.rows)));
    map.emplace("chunks", ps(static_cast<int64_t>(profile.chunks)));
    map.emplace("dbHits", ps(static_cast<int64_t>(profile.db_hits)));
    map.emplace("wtSearch", ps(static_cast<int64_t>(profile.wt_search)));
    map.emplace("wtSearchNear", ps(static_cast<int64_t>(profile.wt_search_near)));
    map.emplace("ioDispatches", ps(static_cast<int64_t>(profile.io_dispatches)));
    map.emplace("prefetchHits", ps(static_cast<int64_t>(profile.prefetch_hits)));
    map.emplace("prefetchMisses", ps(static_cast<int64_t>(profile.prefetch_misses)));
    map.emplace("queryMemPeakBytes", ps(static_cast<int64_t>(profile.query_memory_peak_bytes)));
    map.emplace("queryMemLimitBytes", ps(static_cast<int64_t>(profile.query_memory_limit_bytes)));
    map.emplace("globalMemPeakBytes", ps(static_cast<int64_t>(profile.global_memory_peak_bytes)));
    map.emplace("globalMemLimitBytes", ps(static_cast<int64_t>(profile.global_memory_limit_bytes)));
    map.emplace("spillFiles", ps(static_cast<int64_t>(profile.spill_files)));
    map.emplace("spillWriteBytes", ps(static_cast<int64_t>(profile.spill_write_bytes)));
    map.emplace("spillReadBytes", ps(static_cast<int64_t>(profile.spill_read_bytes)));
    map.emplace("spillPeakBytes", ps(static_cast<int64_t>(profile.spill_peak_bytes)));
    return map;
}

} // namespace

// ==================== Handshake ====================

std::vector<uint8_t> BoltSession::negotiateHandshake(const uint8_t* data, size_t len) {
    // Client sends: 4 bytes magic + 4*N bytes version proposals (4 bytes each).
    // We need at least 4 + 4 = 8 bytes.
    if (len < 8) {
        spdlog::error("[bolt] handshake too short: {} bytes", len);
        return {};
    }

    // Verify magic
    uint32_t magic = (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
                     (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
    if (magic != BOLT_MAGIC) {
        spdlog::error("[bolt] invalid magic: 0x{:08x}", magic);
        return {};
    }

    // Parse version proposals. Bolt v5.0+ drivers use a range-based encoding:
    //   uint16 minor_lower | uint8 major | uint8 minor_range
    // Older drivers send simple uint32 version numbers (major << 16 | minor).
    // We check both formats and also handle the catch-all range (0xFF).
    size_t num_versions = (len - 4) / 4;
    uint32_t selected = 0;

    for (size_t i = 0; i < num_versions; i++) {
        size_t off = 4 + i * 4;
        if (off + 4 > len)
            break;
        uint32_t ver = (static_cast<uint32_t>(data[off]) << 24) | (static_cast<uint32_t>(data[off + 1]) << 16) |
                       (static_cast<uint32_t>(data[off + 2]) << 8) | static_cast<uint32_t>(data[off + 3]);
        spdlog::debug("[bolt] client proposes version: 0x{:08x}", ver);

        // Try simple format: major << 16 | minor
        for (auto supported : BOLT_PROPOSED_VERSIONS) {
            if (ver == supported && ver > selected) {
                selected = ver;
            }
        }

        // Try range format: uint16 minor | uint8 major | uint8 range
        if (selected == 0) {
            uint16_t minor_lower = static_cast<uint16_t>((ver >> 16) & 0xFFFF);
            uint8_t major = static_cast<uint8_t>((ver >> 8) & 0xFF);
            uint8_t range = static_cast<uint8_t>(ver & 0xFF);

            for (auto supported : BOLT_PROPOSED_VERSIONS) {
                uint8_t sup_major = static_cast<uint8_t>((supported >> 8) & 0xFF);
                uint8_t sup_minor = static_cast<uint8_t>(supported & 0xFF);
                if (sup_major == major && sup_minor >= minor_lower && sup_minor < minor_lower + range + 1) {
                    if (supported > selected)
                        selected = supported;
                }
            }
        }

        // If we see a catch-all (range == 0xFF for major=1 in new format, or
        // proposal 0x000001FF from neo4j 5.x), accept our best version.
        if (selected == 0 && ver == 0x000001FF) {
            selected = BOLT_VERSION_5_1;
        }
    }

    // If no match: accept the best version anyway (neo4j 5.x drivers use
    // non-obvious range encoding that may not match our simple parsing).
    if (selected == 0) {
        spdlog::info("[bolt] no exact version match, defaulting to 5.1");
        selected = BOLT_VERSION_5_1;
    }

    negotiated_version_ = selected;
    state_ = SessionState::CONNECTING;
    spdlog::info("[bolt] negotiated version: {}.{}", (selected >> 8) & 0xFF, selected & 0xFF);

    // v1 handshake response: 4 bytes total.
    // neo4j driver parses: agreed_version = (response[-1], response[-2]) = (major, minor)
    // Version encoding: major in bits 8-15, minor in bits 0-7 (e.g. 5.1 = 0x0501)
    // So for version 5.1 we send: [0, 0, 1, 5] (minor=1 at index 2, major=5 at index 3)
    uint8_t major = static_cast<uint8_t>((selected >> 8) & 0xFF);
    uint8_t minor = static_cast<uint8_t>(selected & 0xFF);
    std::vector<uint8_t> response(4, 0);
    response[2] = minor;
    response[3] = major;
    return response;
}

// ==================== Serialization helpers ====================

std::vector<uint8_t> BoltSession::serialize(const packstream::Value& v) {
    packstream::Encoder enc;
    enc.writeValue(v);
    return enc.release();
}

std::vector<uint8_t> BoltSession::makeSuccess(const std::unordered_map<std::string, packstream::Value>& fields) {
    packstream::Encoder enc;
    packstream::PackStreamStruct s;
    s.tag = tags::SUCCESS;
    std::unordered_map<std::string, packstream::PackStreamValueStorage> wrapped;
    for (auto& [k, v] : fields)
        wrapped[k] = packstream::PackStreamValueStorage{v};
    s.fields.push_back(packstream::PackStreamValueStorage{std::move(wrapped)});
    enc.writeValue(s);
    return enc.release();
}

std::vector<uint8_t> BoltSession::makeFailure(const std::string& code, const std::string& message) {
    packstream::Encoder enc;
    packstream::PackStreamStruct s;
    s.tag = tags::FAILURE;
    std::unordered_map<std::string, packstream::PackStreamValueStorage> meta;
    meta["code"] = packstream::PackStreamValueStorage{code};
    meta["message"] = packstream::PackStreamValueStorage{message};
    s.fields.push_back(packstream::PackStreamValueStorage{std::move(meta)});
    enc.writeValue(s);
    return enc.release();
}

std::vector<uint8_t> BoltSession::makeFailureFor(const std::exception& e) {
    if (const auto* query_error = dynamic_cast<const QueryException*>(&e))
        return makeFailure(query_error->code(), query_error->message());
    const std::string what = e.what();
    return makeFailure(neo4jStatusCode(classifyQueryErrorMessage(what)), what);
}

std::vector<uint8_t> BoltSession::makeIgnored() {
    packstream::Encoder enc;
    packstream::PackStreamStruct s;
    s.tag = tags::IGNORED;
    enc.writeValue(s);
    return enc.release();
}

std::vector<uint8_t> BoltSession::makeRecord(const std::vector<packstream::Value>& fields) {
    packstream::Encoder enc;
    packstream::PackStreamStruct s;
    s.tag = tags::RECORD;
    std::vector<packstream::PackStreamValueStorage> list;
    for (auto& f : fields)
        list.push_back(packstream::PackStreamValueStorage{f});
    s.fields.push_back(packstream::PackStreamValueStorage{std::move(list)});
    enc.writeValue(s);
    return enc.release();
}

// ==================== Message Processor ====================

folly::coro::Task<std::vector<uint8_t>> BoltSession::processMessage(const uint8_t* data, size_t len) {
    packstream::Decoder decoder(data, len);

    try {
        auto [tag, field_count] = decoder.decodeStructHeader();

        switch (tag) {
        case tags::HELLO: {
            if (field_count != 1) {
                co_return makeFailure("ProtocolError", "HELLO must have 1 field");
            }
            auto val = decoder.decode();
            if (!std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val)) {
                co_return makeFailure("ProtocolError", "HELLO field must be a dictionary");
            }
            // Unwrap PackStreamValueStorage → value
            std::unordered_map<std::string, packstream::Value> fields;
            for (auto& [k, v] : std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val))
                fields[k] = v.value;
            co_return co_await handleHello(fields);
        }
        case tags::LOGON: {
            if (field_count != 1) {
                co_return makeFailure("ProtocolError", "LOGON must have 1 field");
            }
            auto val = decoder.decode();
            std::unordered_map<std::string, packstream::Value> fields;
            if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val)) {
                for (auto& [k, v] : std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val))
                    fields[k] = v.value;
            }
            co_return co_await handleLogon(fields);
        }
        case tags::LOGOFF:
            co_return co_await handleLogoff();
        case tags::RUN: {
            if (field_count != 3) {
                co_return makeFailure("ProtocolError", "RUN must have 3 fields");
            }
            RunMessage msg;
            auto q = decoder.decode();
            if (!std::holds_alternative<std::string>(q))
                co_return makeFailure("ProtocolError", "RUN query must be a string");
            msg.query = std::move(std::get<std::string>(q));

            auto params = decoder.decode();
            if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(params)) {
                for (auto& [k, v] :
                     std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(params))
                    msg.parameters[k] = v.value;
            }
            auto extra = decoder.decode();
            if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(extra)) {
                for (auto& [k, v] :
                     std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(extra))
                    msg.extra[k] = v.value;
            }
            co_return co_await handleRun(msg);
        }
        case tags::PULL: {
            if (field_count != 1) {
                co_return makeFailure("ProtocolError", "PULL must have 1 field");
            }
            auto val = decoder.decode();
            PullMessage msg;
            if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val)) {
                auto& d = std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val);
                auto it = d.find("n");
                if (it != d.end() && std::holds_alternative<int64_t>(it->second.value))
                    msg.n = std::get<int64_t>(it->second.value);
            }
            co_return co_await handlePull(msg);
        }
        case tags::DISCARD: {
            DiscardMessage msg;
            co_return co_await handleDiscard(msg);
        }
        case tags::BEGIN: {
            BeginMessage msg;
            if (field_count >= 1) {
                auto val = decoder.decode();
                if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val)) {
                    for (auto& [k, v] :
                         std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(val))
                        msg.extra[k] = v.value;
                }
            }
            co_return co_await handleBegin(msg);
        }
        case tags::COMMIT:
            co_return co_await handleCommit();
        case tags::ROLLBACK:
            co_return co_await handleRollback();
        case tags::ROUTE: {
            if (field_count != 3) {
                co_return makeFailure("ProtocolError", "ROUTE must have 3 fields");
            }
            RouteMessage msg;
            auto routing = decoder.decode();
            if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(routing)) {
                for (auto& [k, v] :
                     std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(routing))
                    msg.routing[k] = v.value;
            }
            auto bookmarks = decoder.decode();
            if (std::holds_alternative<std::vector<packstream::PackStreamValueStorage>>(bookmarks)) {
                for (auto& b : std::get<std::vector<packstream::PackStreamValueStorage>>(bookmarks)) {
                    if (std::holds_alternative<std::string>(b.value))
                        msg.bookmarks.push_back(std::get<std::string>(b.value));
                }
            }
            auto extra = decoder.decode();
            if (std::holds_alternative<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(extra)) {
                for (auto& [k, v] :
                     std::get<std::unordered_map<std::string, packstream::PackStreamValueStorage>>(extra))
                    msg.extra[k] = v.value;
            }
            co_return co_await handleRoute(msg);
        }
        case tags::TELEMETRY: {
            // TELEMETRY contains API usage stats from the driver.
            // We acknowledge but don't consume the data.
            std::unordered_map<std::string, packstream::Value> meta;
            co_return makeSuccess(meta);
        }
        case tags::RESET:
            co_return co_await handleReset();
        case tags::GOODBYE:
            co_return co_await handleGoodbye();
        default: {
            spdlog::warn("[bolt] unknown message tag: 0x{:02x}", tag);
            co_return makeFailure("ProtocolError", "Unknown message type");
        }
        }
    } catch (const packstream::DecodeError& e) {
        spdlog::error("[bolt] decode error: {}", e.what());
        co_return makeFailure("ProtocolError", e.what());
    } catch (const std::exception& e) {
        spdlog::error("[bolt] session error: {}", e.what());
        if (state_ != SessionState::FAILED) {
            state_ = SessionState::FAILED;
        }
        co_return makeFailureFor(e);
    }
}

// ==================== Message Handlers ====================

folly::coro::Task<std::vector<uint8_t>>
BoltSession::handleHello(const std::unordered_map<std::string, packstream::Value>& fields) {
    if (state_ != SessionState::CONNECTING) {
        co_return makeFailure("ProtocolError", "Unexpected HELLO in current state");
    }

    // Extract user_agent for logging
    auto it = fields.find("user_agent");
    if (it != fields.end() && std::holds_alternative<std::string>(it->second)) {
        spdlog::info("[bolt] client: {}", std::get<std::string>(it->second));
    }

    // Extract database name from HELLO fields
    auto db_it = fields.find("db");
    if (db_it != fields.end() && std::holds_alternative<std::string>(db_it->second)) {
        current_database_ = std::get<std::string>(db_it->second);
        spdlog::info("[bolt] database: {}", current_database_);
    }

    // Extract authentication info (Bolt v5.0+ sends auth in HELLO)
    auto scheme_it = fields.find("scheme");
    if (scheme_it != fields.end() && std::holds_alternative<std::string>(scheme_it->second)) {
        auth_scheme_ = std::get<std::string>(scheme_it->second);
    }

    if (!auth_scheme_.empty()) {
        if (auth_scheme_ != "basic") {
            spdlog::warn("[bolt] unsupported auth scheme: {}", auth_scheme_);
            co_return makeFailure("Neo.ClientError.Security.Unauthorized", "Only BASIC auth is supported");
        }

        std::string principal;
        std::string credentials;
        auto principal_it = fields.find("principal");
        if (principal_it != fields.end() && std::holds_alternative<std::string>(principal_it->second))
            principal = std::get<std::string>(principal_it->second);
        auto creds_it = fields.find("credentials");
        if (creds_it != fields.end() && std::holds_alternative<std::string>(creds_it->second))
            credentials = std::get<std::string>(creds_it->second);

        auth_principal_ = principal;

        if (credentials != "eugraph") {
            spdlog::warn("[bolt] HELLO auth failed for user '{}'", principal);
            co_return makeFailure("Neo.ClientError.Security.Unauthorized", "Invalid credentials");
        }
    }

    std::unordered_map<std::string, packstream::Value> meta;
    meta["server"] = std::string{"Neo4j/EuGraph-1.0"};
    meta["connection_id"] = std::string{"bolt-1"};

    state_ = SessionState::READY;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>>
BoltSession::handleLogon(const std::unordered_map<std::string, packstream::Value>& fields) {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }

    // Extract auth scheme from LOGON fields or fall back to HELLO-provided scheme
    std::string scheme = auth_scheme_;
    auto scheme_it = fields.find("scheme");
    if (scheme_it != fields.end() && std::holds_alternative<std::string>(scheme_it->second))
        scheme = std::get<std::string>(scheme_it->second);

    if (!scheme.empty()) {
        if (scheme != "basic") {
            spdlog::warn("[bolt] unsupported auth scheme: {}", scheme);
            co_return makeFailure("Neo.ClientError.Security.Unauthorized", "Only BASIC auth is supported");
        }

        auto principal_it = fields.find("principal");
        auto creds_it = fields.find("credentials");

        std::string principal;
        std::string credentials;
        if (principal_it != fields.end() && std::holds_alternative<std::string>(principal_it->second))
            principal = std::get<std::string>(principal_it->second);
        if (creds_it != fields.end() && std::holds_alternative<std::string>(creds_it->second))
            credentials = std::get<std::string>(creds_it->second);

        if (credentials != "eugraph") {
            spdlog::warn("[bolt] LOGON failed for user '{}'", principal);
            co_return makeFailure("Neo.ClientError.Security.Unauthorized", "Invalid credentials");
        }
    }

    std::unordered_map<std::string, packstream::Value> meta;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleLogoff() {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    spdlog::debug("[bolt] LOGOFF accepted");
    std::unordered_map<std::string, packstream::Value> meta;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleRun(const RunMessage& msg) {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    if (state_ != SessionState::READY && state_ != SessionState::TX_READY) {
        co_return makeFailure("ProtocolError", "Unexpected RUN in current state");
    }

    query_start_ = std::chrono::steady_clock::now();

    // Convert Bolt parameters to internal Values
    std::unordered_map<std::string, Value> params;
    for (auto& [key, val] : msg.parameters) {
        params[key] = boltParamToValue(val);
    }

    std::string db_name = current_database_;
    try {
        // Use db from RUN extra metadata if present, otherwise keep current
        auto db_it = msg.extra.find("db");
        if (db_it != msg.extra.end() && std::holds_alternative<std::string>(db_it->second))
            db_name = std::get<std::string>(db_it->second);

        // Extract bookmarks from RUN extra metadata
        received_bookmarks_.clear();
        auto bm_it = msg.extra.find("bookmarks");
        if (bm_it != msg.extra.end() &&
            std::holds_alternative<std::vector<packstream::PackStreamValueStorage>>(bm_it->second)) {
            for (auto& bm : std::get<std::vector<packstream::PackStreamValueStorage>>(bm_it->second)) {
                if (std::holds_alternative<std::string>(bm.value))
                    received_bookmarks_.push_back(std::get<std::string>(bm.value));
            }
        }

        spdlog::info("[bolt] RUN db='{}' query='{}'", db_name, msg.query);
        // Hand the connection's liveness flag to the query. If the socket dies
        // mid-execution the operators stop at their next batch boundary instead of
        // scanning the rest of the graph for a client that is no longer there.
        // Explicit transaction: one session spans every statement until COMMIT/ROLLBACK.
        SessionRef txn_session;
        if (in_transaction_) {
            if (!explicit_txn_) {
                auto scope = co_await service_.beginSession(db_name);
                if (!scope)
                    throw std::runtime_error("Failed to begin explicit transaction");
                explicit_txn_ = std::move(*scope);
            }
            txn_session = std::ref(*explicit_txn_->session);
        }
        auto exec_ctx = co_await service_.executeCypher(msg.query, params, db_name, query_cancel_, txn_session);

        // Handle USE <graph> — update session database context
        if (!exec_ctx.switched_database.empty())
            current_database_ = exec_ctx.switched_database;

        // Drop any previous stream (and its unread rows) before adopting this one.
        // An unfinished auto-commit statement is rolled back rather than leaked; an
        // explicit transaction stays parked for the client's COMMIT.
        abandonStream(false);
        stream_ctx_ = std::move(exec_ctx.ctx);
        label_defs_ = std::move(exec_ctx.label_defs);
        edge_label_defs_ = std::move(exec_ctx.edge_label_defs);

        // Build success metadata with field names
        std::unordered_map<std::string, packstream::Value> meta;
        std::vector<packstream::PackStreamValueStorage> field_list;
        for (auto& col : stream_ctx_->columns)
            field_list.push_back({col});
        meta["fields"] = std::move(field_list);
        meta["t_first"] = elapsedMs(query_start_);

        // State transition
        if (state_ == SessionState::TX_READY) {
            state_ = SessionState::TX_STREAMING;
        } else {
            state_ = SessionState::STREAMING;
        }

        co_return makeSuccess(meta);
    } catch (const std::exception& e) {
        spdlog::error("[bolt] RUN failed db='{}' query='{}' error='{}'", db_name, msg.query, e.what());
        // A failed statement invalidates the explicit transaction.
        if (explicit_txn_) {
            explicit_txn_->session->rollback();
            explicit_txn_.reset();
            in_transaction_ = false;
        }
        state_ = SessionState::FAILED;
        co_return makeFailureFor(e);
    }
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handlePull(const PullMessage& msg) {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    if (state_ != SessionState::STREAMING && state_ != SessionState::TX_STREAMING) {
        co_return makeFailure("ProtocolError", "Unexpected PULL in current state");
    }
    if (stream_ctx_)
        stream_ctx_->startProfileExecution();

    if (!stream_ctx_) {
        // No stream context (e.g., CALL db.ping()): return SUCCESS with no records.
        if (state_ == SessionState::TX_STREAMING) {
            state_ = SessionState::TX_READY;
        } else {
            state_ = SessionState::READY;
        }
        std::unordered_map<std::string, packstream::Value> meta;
        meta["type"] = std::string{"r"};
        co_return makeSuccess(meta);
    }

    // Bolt messages may not exceed BOLT_MAX_CHUNK_SIZE bytes in a single
    // chunk. Large messages must be split into multiple chunks, all followed
    // by a single 0x0000 message terminator.
    auto appendChunkedMessage = [](std::vector<uint8_t>& out, const std::vector<uint8_t>& data) {
        size_t offset = 0;
        do {
            size_t chunk_size = std::min<size_t>(BOLT_MAX_CHUNK_SIZE, data.size() - offset);
            if (chunk_size == 0)
                break;
            out.push_back(static_cast<uint8_t>((chunk_size >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(chunk_size & 0xFF));
            out.insert(out.end(), data.begin() + offset, data.begin() + offset + chunk_size);
            offset += chunk_size;
        } while (offset < data.size());
        out.push_back(0x00);
        out.push_back(0x00);
    };

    std::vector<uint8_t> response;
    int64_t fetched = 0;
    const int64_t limit = msg.n; // < 0 means "no limit" (PULL {n: -1})
    bool have_first_record = false;
    std::chrono::steady_clock::time_point first_record_at;
    bool exhausted = false;
    bool disconnected = false;

    try {
        // Pull only what this PULL asked for and leave the stream -- and with it
        // the operator tree and its cursors -- alive in stream_ctx_ for the next
        // PULL. Draining to completion here (as this used to) forces the whole
        // result to be materialised before the first batch is sent, and silently
        // caps the client at `n` records while still reporting has_more=false.
        while (limit < 0 || fetched < limit) {
            // Checked between batches: a client that has gone away makes the rest
            // of this result pointless, and the stream may hold a transaction.
            if (streamCancelled()) {
                spdlog::info("[handlePull] client disconnected; abandoning stream after {} record(s)", fetched);
                disconnected = true;
                break;
            }
            if (!pending_chunk_) {
                auto next = co_await stream_ctx_->gen.next();
                if (!next) {
                    exhausted = true;
                    break;
                }
                pending_chunk_ = std::move(*next);
                pending_row_ = 0;
            }
            const size_t chunk_rows = pending_chunk_->numRows();
            const size_t chunk_cols = pending_chunk_->numColumns();
            // Serialise straight out of the columnar chunk. Materialising the
            // chunk as std::vector<Row> first cost one heap vector per row and
            // copied every cell, only for each row to be read once here.
            std::vector<packstream::Value> record_fields;
            record_fields.reserve(chunk_cols);
            // Resumes at pending_row_, so a page boundary landing inside a chunk
            // keeps the rest of that chunk for the next PULL instead of dropping it.
            for (; pending_row_ < chunk_rows && (limit < 0 || fetched < limit); ++pending_row_) {
                const size_t r = pending_row_;
                if (!have_first_record) {
                    have_first_record = true;
                    first_record_at = std::chrono::steady_clock::now();
                }

                record_fields.clear();
                for (size_t c = 0; c < chunk_cols; ++c) {
                    record_fields.push_back(valueToBolt(pending_chunk_->columns[c].getValue(r), label_defs_,
                                                        edge_label_defs_, negotiated_version_));
                }
                appendChunkedMessage(response, makeRecord(record_fields));
                fetched++;
            }
            if (pending_row_ >= chunk_rows) {
                pending_chunk_.reset();
                pending_row_ = 0;
            }
        }

        std::unordered_map<std::string, packstream::Value> meta;
        meta["type"] = std::string{"r"};
        meta["t_first"] = have_first_record ? elapsedMs(first_record_at) : elapsedMs(query_start_);
        meta["t_last"] = elapsedMs(query_start_);

        // The generator can also end early because the store noticed the cancel flag
        // and stopped producing. That is not a completed result, so it must not be
        // committed; treat it exactly like a disconnect.
        const char* abort_reason = nullptr;
        if (disconnected) {
            abort_reason = "client disconnected";
        } else if (streamCancelled()) {
            spdlog::info("[handlePull] query cancelled mid-stream; rolling back after {} record(s)", fetched);
            abort_reason = "query cancelled";
        }

        // Whatever happens next, the stream has to be torn down BEFORE the
        // transaction is finished. The top-level generator being done does not mean
        // every cursor is closed: operators that stop early (LIMIT) leave their
        // child generators suspended mid-co_yield, and those frames -- and the
        // WtCursor objects in them -- are destroyed by endStream(). Committing or
        // rolling back first frees the WT session and its cursors, so the later
        // ~WtCursor would close freed memory.
        auto stream = stream_ctx_;
        const bool stream_should_commit = stream->should_commit;
        const bool stream_in_txn = in_transaction_;

        if (abort_reason) {
            // Nobody will read this response: release the operator tree (closing its
            // cursors), then roll back rather than commit a write the client never saw.
            endStream();
            stream->gen = folly::coro::AsyncGenerator<DataChunk>{};
            stream->phys_op.reset();
            stream->rollback();
            stream.reset();
            // An aborted statement invalidates the whole explicit transaction.
            if (explicit_txn_) {
                explicit_txn_->session->rollback();
                explicit_txn_.reset();
            }
            in_transaction_ = false;
            state_ = SessionState::FAILED;
            co_return makeFailure("DatabaseError", abort_reason);
        }

        if (!exhausted) {
            // The client asked for fewer records than the stream holds: tell it to
            // PULL again. The stream stays open, keeping its transaction, the
            // labels and the partially consumed generator; nothing is committed
            // until it is drained or discarded.
            meta["has_more"] = true;
            appendChunkedMessage(response, makeSuccess(meta));
            co_return response;
        }

        // Result fully drained: drop the stream (and with it every cursor) first, so
        // the commit below cannot free a session a suspended generator still holds.
        endStream();
        stream->gen = folly::coro::AsyncGenerator<DataChunk>{};
        stream->phys_op.reset();

        // Commit auto-commit transaction (explicit transactions commit at COMMIT ✓)
        const auto commit_start = std::chrono::steady_clock::now();
        if (!stream_in_txn && stream_should_commit && !co_await stream->commitAsync()) {
            spdlog::error("[bolt] 自动提交失败（存储引擎错误，如 WT PANIC）⇒ 明确报错，绝不静默丢写入");
            co_return makeFailure("DatabaseError", "Transaction commit failed (storage engine error)");
        }
        const uint64_t commit_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - commit_start)
                .count());
        if (stream->profile_requested) {
            const auto profile = stream->finalizeProfile(commit_ns);
            if (!profile.roots.empty())
                meta["profile"] = profileNodeToValue(*profile.roots.front(), &profile, /*root=*/true);
            meta["eugraph"] = PackValue{profileSummaryEugraph(profile)};
        }
        if (stream->explain_node)
            meta["plan"] = planNodeToValue(*stream->explain_node);
        stream.reset();

        meta["has_more"] = false;
        if (stream_should_commit && next_bookmark_fn_)
            meta["bookmark"] = std::string{"eugraph:bookmark:" + std::to_string(next_bookmark_fn_())};

        appendChunkedMessage(response, makeSuccess(meta));

        // State transition
        if (state_ == SessionState::TX_STREAMING) {
            state_ = SessionState::TX_READY;
        } else {
            state_ = SessionState::READY;
        }

        co_return response;
    } catch (const std::exception& e) {
        state_ = SessionState::FAILED;
        // The query died mid-stream: end its transaction instead of dropping the
        // handle (an explicit one stays parked for the client's ROLLBACK).
        abandonStream(false);
        co_return makeFailureFor(e);
    }
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleDiscard(const DiscardMessage&) {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    // DISCARD keeps the explicit transaction: the statement's operator tree is
    // destroyed, while the explicit session stays alive for the client's COMMIT.
    abandonStream(false);
    if (state_ == SessionState::TX_STREAMING) {
        state_ = SessionState::TX_READY;
    } else {
        state_ = SessionState::READY;
    }
    std::unordered_map<std::string, packstream::Value> meta;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleBegin(const BeginMessage& msg) {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    if (state_ != SessionState::READY) {
        co_return makeFailure("ProtocolError", "Unexpected BEGIN in current state");
    }

    // Extract bookmarks from BEGIN extra metadata
    received_bookmarks_.clear();
    auto bm_it = msg.extra.find("bookmarks");
    if (bm_it != msg.extra.end() &&
        std::holds_alternative<std::vector<packstream::PackStreamValueStorage>>(bm_it->second)) {
        for (auto& bm : std::get<std::vector<packstream::PackStreamValueStorage>>(bm_it->second)) {
            if (std::holds_alternative<std::string>(bm.value))
                received_bookmarks_.push_back(std::get<std::string>(bm.value));
        }
    }

    auto db_it = msg.extra.find("db");
    if (db_it != msg.extra.end() && std::holds_alternative<std::string>(db_it->second))
        current_database_ = std::get<std::string>(db_it->second);

    in_transaction_ = true;
    state_ = SessionState::TX_READY;
    std::unordered_map<std::string, packstream::Value> meta;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleCommit() {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    if (state_ != SessionState::TX_READY) {
        co_return makeFailure("ProtocolError", "Unexpected COMMIT in current state");
    }

    if (explicit_txn_) {
        bool committed = false;
        {
            auto bound = explicit_txn_->graph.inst->async_data->for_session(*explicit_txn_->session);
            committed = (co_await bound.commitSession()).committed();
        }
        explicit_txn_.reset(); // 归还会话（提交后 close/复用 ✓）
        if (!committed) {
            in_transaction_ = false;
            state_ = SessionState::READY;
            spdlog::error("[bolt] COMMIT 失败（存储引擎错误）⇒ 明确报错");
            co_return makeFailure("DatabaseError", "COMMIT failed (storage engine error)");
        }
    }

    in_transaction_ = false;
    state_ = SessionState::READY;
    std::unordered_map<std::string, packstream::Value> meta;
    if (next_bookmark_fn_)
        meta["bookmark"] = std::string{"eugraph:bookmark:" + std::to_string(next_bookmark_fn_())};
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleRollback() {
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    if (state_ != SessionState::TX_READY) {
        co_return makeFailure("ProtocolError", "Unexpected ROLLBACK in current state");
    }

    if (explicit_txn_) {
        explicit_txn_->session->rollback();
        explicit_txn_.reset();
    }

    in_transaction_ = false;
    state_ = SessionState::READY;
    std::unordered_map<std::string, packstream::Value> meta;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleRoute(const RouteMessage& msg) {
    // ROUTE is valid in READY state (and optional in CONNECTING for drivers
    // that use neo4j:// scheme). Return a routing table pointing to self.
    (void)msg; // routing/extra metadata not consumed in single-node stub
    if (state_ == SessionState::FAILED) {
        co_return makeIgnored();
    }
    if (state_ != SessionState::READY && state_ != SessionState::CONNECTING) {
        co_return makeFailure("ProtocolError", "Unexpected ROUTE in current state");
    }

    // Build single-node routing table using PackStreamValueStorage nesting
    using PS = packstream::PackStreamValueStorage;

    // Neo4j Browser connects to `neo4j://<host>:<port>` and sends its original
    // address in the routing context. Use that address in the returned routing
    // table instead of `localhost`, otherwise a browser on another machine will
    // try to open query connections against its own localhost and hang.
    std::string advertised_address = "localhost:" + std::to_string(bolt_port_);
    auto address_it = msg.routing.find("address");
    if (address_it != msg.routing.end() && std::holds_alternative<std::string>(address_it->second)) {
        auto candidate = std::get<std::string>(address_it->second);
        if (!candidate.empty())
            advertised_address = candidate;
    }

    // Rebuild with the advertised address captured above.
    auto make_server = [advertised_address](const std::string& role) -> PS {
        std::unordered_map<std::string, PS> m;
        m["addresses"] = PS{std::vector<PS>{PS{advertised_address}}};
        m["role"] = PS{role};
        return PS{std::move(m)};
    };

    std::vector<PS> servers;
    servers.push_back(make_server("WRITE"));
    servers.push_back(make_server("READ"));
    servers.push_back(make_server("ROUTE"));

    std::unordered_map<std::string, PS> rt;
    rt["servers"] = PS{std::move(servers)};
    rt["ttl"] = PS{int64_t(3600)};

    std::string route_db = current_database_;
    auto route_db_it = msg.extra.find("db");
    if (route_db_it != msg.extra.end() && std::holds_alternative<std::string>(route_db_it->second))
        route_db = std::get<std::string>(route_db_it->second);
    rt["db"] = PS{route_db};

    std::unordered_map<std::string, packstream::Value> meta;
    meta["rt"] = std::move(rt);
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleReset() {
    spdlog::info("[bolt] RESET handled; cancel flag re-armed");
    // RESET is valid in any state, and aborts everything: the parked explicit
    // transaction and any stream still holding one.
    abandonStream(true);
    // Re-arm cancellation for the next statement. handleReset runs only after
    // the aborted PULL coroutine has finished (messages are serialized), so
    // clearing the same flag cannot revive a still-running operator tree.
    query_cancel_->store(false, std::memory_order_relaxed);
    in_transaction_ = false;
    state_ = SessionState::READY;
    std::unordered_map<std::string, packstream::Value> meta;
    co_return makeSuccess(meta);
}

folly::coro::Task<std::vector<uint8_t>> BoltSession::handleGoodbye() {
    // GOODBYE is valid in any state; the client is done, so nothing is kept.
    abandonStream(true);
    state_ = SessionState::CLOSED;
    // No response needed; connection will be closed by caller
    co_return std::vector<uint8_t>{};
}

} // namespace bolt
} // namespace service
} // namespace eugraph
