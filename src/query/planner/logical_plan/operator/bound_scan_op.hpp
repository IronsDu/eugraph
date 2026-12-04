#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundScanOp {
    std::string variable;
    uint32_t column_index;
    /// Binder-assigned SlotId of `variable`. See BoundLabelScanOp::slot_id.
    SlotId slot_id = INVALID_SLOT_ID;
};

} // namespace binder
} // namespace eugraph
