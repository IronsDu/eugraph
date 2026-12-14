#pragma once

#include <cstdint>
#include <string>

namespace eugraph {

/// Query-engine memory and spill settings resolved at server startup.
///
/// See docs/program/design/configuration.md and
/// docs/query/engine/execution/memory-and-spill.md.
struct QueryMemoryConfig {
    static constexpr uint64_t kDefaultQueryLimitBytes = uint64_t{1} << 30;  // 1 GiB
    static constexpr uint64_t kDefaultGlobalLimitBytes = uint64_t{4} << 30; // 4 GiB
    static constexpr uint64_t kDefaultSpillLimitBytes = uint64_t{8} << 30;  // 8 GiB

    /// Per-statement operator working-set limit. 0 = unlimited.
    uint64_t query_limit_bytes = kDefaultQueryLimitBytes;
    /// Process-wide operator working-set limit across all statements. 0 = unlimited.
    uint64_t global_limit_bytes = kDefaultGlobalLimitBytes;
    /// Per-statement spill temporary-file peak limit. 0 = unlimited.
    uint64_t spill_max_bytes = kDefaultSpillLimitBytes;
    bool spill_enabled = true;
    /// Spill root directory; resolved to <data_dir>/spill when left empty.
    std::string spill_dir;
};

} // namespace eugraph
