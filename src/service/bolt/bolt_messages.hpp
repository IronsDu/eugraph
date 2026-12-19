#pragma once

#include "service/bolt/packstream/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace service {
namespace bolt {

// Bolt v5.1 structure tags
namespace tags {
// Client → Server
constexpr uint8_t HELLO = 0x01;
constexpr uint8_t GOODBYE = 0x02;
constexpr uint8_t LOGON = 0x6A;
constexpr uint8_t LOGOFF = 0x6B;
constexpr uint8_t RESET = 0x0F;
constexpr uint8_t RUN = 0x10;
// 0x2F, not 0x2E: the pair is DISCARD 0x2F / PULL 0x3F. With 0x2E every real
// DISCARD fell into the dispatcher's default branch, so a driver that discards a
// result (the Java driver does) got a ProtocolError back and hung waiting.
constexpr uint8_t DISCARD = 0x2F;
constexpr uint8_t PULL = 0x3F;
constexpr uint8_t BEGIN = 0x11;
constexpr uint8_t COMMIT = 0x12;
constexpr uint8_t ROLLBACK = 0x13;
constexpr uint8_t TELEMETRY = 0x54; // tag shared with TIME (different contexts)
constexpr uint8_t ROUTE = 0x66;

// Server → Client
constexpr uint8_t SUCCESS = 0x70;
constexpr uint8_t RECORD = 0x71;
constexpr uint8_t IGNORED = 0x7E;
constexpr uint8_t FAILURE = 0x7F;

// Result types
constexpr uint8_t NODE = 0x4E;
constexpr uint8_t RELATIONSHIP = 0x52;
constexpr uint8_t UNBOUND_RELATIONSHIP = 0x72;
constexpr uint8_t PATH = 0x50;

// Temporal types (v5.0+)
constexpr uint8_t DATE = 0x44;
constexpr uint8_t TIME = 0x54;
constexpr uint8_t LOCAL_TIME = 0x74;
constexpr uint8_t DATETIME = 0x49;
constexpr uint8_t DATETIME_ZONE_ID = 0x69;
constexpr uint8_t LOCAL_DATETIME = 0x64;
constexpr uint8_t DURATION = 0x45;

// Temporal types (v4.x legacy — DATETIME tags changed in v5.0)
constexpr uint8_t DATETIME_V4 = 0x46;
constexpr uint8_t DATETIME_ZONE_ID_V4 = 0x66;
} // namespace tags

// ==================== Client → Server Messages ====================

struct HelloMessage {
    std::unordered_map<std::string, packstream::Value> fields;
};

struct RunMessage {
    std::string query;
    std::unordered_map<std::string, packstream::Value> parameters;
    std::unordered_map<std::string, packstream::Value> extra;
};

struct PullMessage {
    int64_t n = -1;   // -1 = all records
    int64_t qid = -1; // query id
};

struct DiscardMessage {
    int64_t n = -1;
    int64_t qid = -1;
};

struct BeginMessage {
    std::unordered_map<std::string, packstream::Value> extra;
};

struct RouteMessage {
    std::unordered_map<std::string, packstream::Value> routing;
    std::vector<std::string> bookmarks;
    std::unordered_map<std::string, packstream::Value> extra;
};

// RESET, COMMIT, ROLLBACK, GOODBYE, TELEMETRY have no fields

// ==================== Server → Client Messages ====================

struct SuccessMessage {
    std::unordered_map<std::string, packstream::Value> fields;
};

struct FailureMessage {
    std::string code;
    std::string message;
};

struct RecordMessage {
    std::vector<packstream::Value> fields;
};

// IGNORED has no fields

// ==================== Session State ====================

enum class SessionState {
    CONNECTING,   // Waiting for HELLO
    READY,        // Ready to accept RUN/BEGIN
    STREAMING,    // Auto-commit transaction: RUN sent, waiting for PULL
    TX_READY,     // Explicit transaction: READY after BEGIN
    TX_STREAMING, // Explicit transaction: RUN sent, waiting for PULL
    FAILED,       // Error state, waiting for RESET
    CLOSED,       // Connection closed
};

// ==================== Bolt Handshake ====================

inline constexpr uint32_t BOLT_MAGIC = 0x6060B017;

// Supported versions (most preferred first)
inline constexpr uint32_t BOLT_VERSION_5_1 = 0x00000501;
inline constexpr uint32_t BOLT_VERSION_5_0 = 0x00000500;
inline constexpr uint32_t BOLT_VERSION_4_4 = 0x00000404;

// Supported versions in the internal encoding (major << 8 | minor). On the
// wire each 4-byte proposal is big-endian:
//   byte 0: reserved (0)
//   byte 1: range (number of preceding minor versions covered)
//   byte 2: minor
//   byte 3: major
// For example 5.1 is sent as 00 00 01 05 and 4.4 as 00 00 04 04.
inline constexpr uint32_t BOLT_PROPOSED_VERSIONS[] = {
    BOLT_VERSION_5_1,
    BOLT_VERSION_5_0,
    BOLT_VERSION_4_4,
};

/// Select the first supported version from a Bolt handshake preamble (4-byte
/// magic followed by up to four 4-byte version proposals). Returns 0 when no
/// proposal matches.
inline uint32_t selectBoltHandshakeVersion(const uint8_t* data, size_t len) {
    if (data == nullptr || len < 8)
        return 0;
    const uint32_t magic = (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
                           (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
    if (magic != BOLT_MAGIC)
        return 0;

    const size_t num_versions = std::min<size_t>((len - 4) / 4, 4);
    for (size_t i = 0; i < num_versions; ++i) {
        const size_t off = 4 + i * 4;
        const uint32_t wire = (static_cast<uint32_t>(data[off]) << 24) | (static_cast<uint32_t>(data[off + 1]) << 16) |
                              (static_cast<uint32_t>(data[off + 2]) << 8) | static_cast<uint32_t>(data[off + 3]);
        const uint8_t range = static_cast<uint8_t>((wire >> 16) & 0xFF);
        const uint8_t minor = static_cast<uint8_t>((wire >> 8) & 0xFF);
        const uint8_t major = static_cast<uint8_t>(wire & 0xFF);
        if (major == 0 && minor == 0 && range == 0)
            continue; // remaining padding slot
        for (const uint32_t supported : BOLT_PROPOSED_VERSIONS) {
            const uint8_t sup_major = static_cast<uint8_t>((supported >> 8) & 0xFF);
            const uint8_t sup_minor = static_cast<uint8_t>(supported & 0xFF);
            if (sup_major != major)
                continue;
            if (range == 0) {
                if (sup_minor == minor)
                    return supported;
            } else if (sup_minor <= minor && sup_minor + range >= minor) {
                // Proposal covers [minor - range, minor].
                return supported;
            }
        }
    }
    return 0;
}

// Bolt v5.x maximum chunk payload size (top 2 bits of uint16 header reserved).
inline constexpr uint16_t BOLT_MAX_CHUNK_SIZE = 0x3FFF; // 16383
// Maximum assembled message size to prevent memory exhaustion.
inline constexpr size_t BOLT_MAX_MESSAGE_SIZE = 64ULL * 1024 * 1024; // 64 MiB

} // namespace bolt
} // namespace service
} // namespace eugraph
