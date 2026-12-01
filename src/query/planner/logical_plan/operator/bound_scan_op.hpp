#pragma once

#include "common/types/graph_types.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundScanOp {
    std::string variable;
    uint32_t column_index;
};

} // namespace binder
} // namespace eugraph
