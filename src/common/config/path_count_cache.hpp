#pragma once

#include "common/config/env_vars.hpp"

#include <cstddef>
#include <cstdlib>

namespace eugraph::config {

/// Effective per-PathCount cache capacity shared by optimizer eligibility and
/// the physical operator. 0 disables both the degree and label-membership
/// caches.
inline std::size_t pathCountCacheEntryLimit() {
    const char* env = std::getenv(kEnvPathCountCacheMaxEntries);
    if (env == nullptr || *env == '\0')
        return kDefaultPathCountCacheEntries;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0')
        return kDefaultPathCountCacheEntries;
    return static_cast<std::size_t>(value);
}

} // namespace eugraph::config
