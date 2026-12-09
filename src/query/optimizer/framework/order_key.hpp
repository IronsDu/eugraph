#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <vector>

namespace eugraph {
namespace optimizer {

/// One provided sort key. SlotId is the binder identity of the variable; the
/// label/property pair scopes a vertex property. Direction is kept so the
/// physical-property comparison never treats ASC and DESC as interchangeable.
struct OrderKey {
    binder::SlotId slot_id = binder::INVALID_SLOT_ID;
    LabelId label_id = INVALID_LABEL_ID;
    uint16_t prop_id = 0;
    bool ascending = true;

    bool operator==(const OrderKey& other) const {
        return slot_id == other.slot_id && label_id == other.label_id && prop_id == other.prop_id &&
               ascending == other.ascending;
    }
};

/// `provided` satisfies `required` when its prefix has the same keys/directions.
inline bool orderCovers(const std::vector<OrderKey>& provided, const std::vector<OrderKey>& required) {
    if (required.empty() || provided.size() < required.size())
        return false;
    for (size_t i = 0; i < required.size(); ++i) {
        if (provided[i].slot_id != required[i].slot_id || provided[i].label_id != required[i].label_id ||
            provided[i].prop_id != required[i].prop_id || provided[i].ascending != required[i].ascending)
            return false;
    }
    return true;
}

} // namespace optimizer
} // namespace eugraph
