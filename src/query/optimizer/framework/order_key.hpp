#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/slot_id.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

/// One sort key. SlotId is the binder identity of the value; a property key
/// also carries its label/property identity (index cursors provide property
/// order, while aliases/columns only have a slot). Direction is kept so the
/// physical-property comparison never treats ASC and DESC as interchangeable.
struct OrderKey {
    binder::SlotId slot_id = binder::INVALID_SLOT_ID;
    bool has_property = false;
    LabelId label_id = INVALID_LABEL_ID;
    uint16_t prop_id = 0;
    /// Set for weak property expressions whose label cannot be resolved at
    /// plan time (e.g. `message.creationDate` where message may be Message /
    /// Post / Comment). Two weak keys compare by slot + property name.
    std::string property_name;
    bool ascending = true;

    OrderKey() = default;
    OrderKey(binder::SlotId slot, LabelId label, uint16_t prop, bool asc)
        : slot_id(slot), has_property(true), label_id(label), prop_id(prop), ascending(asc) {}

    static OrderKey column(binder::SlotId slot, bool asc) {
        OrderKey key;
        key.slot_id = slot;
        key.ascending = asc;
        return key;
    }

    static OrderKey weakProperty(binder::SlotId slot, std::string name, bool asc) {
        OrderKey key;
        key.slot_id = slot;
        key.has_property = true;
        key.property_name = std::move(name);
        key.ascending = asc;
        return key;
    }

    bool operator==(const OrderKey& other) const {
        return slot_id == other.slot_id && has_property == other.has_property && label_id == other.label_id &&
               prop_id == other.prop_id && property_name == other.property_name && ascending == other.ascending;
    }
};

inline bool orderKeyMatches(const OrderKey& provided, const OrderKey& required) {
    if (provided.slot_id != required.slot_id || provided.ascending != required.ascending)
        return false;
    // Property identity is only comparable when both sides carry it. A
    // bare column/alias key must not be treated as the same property key
    // just because it has the same slot.
    if (provided.has_property != required.has_property)
        return false;
    if (required.has_property) {
        if (!required.property_name.empty()) {
            // Weak property expression: label/property ids may differ per
            // candidate label; the stable identity is the property name.
            if (provided.property_name.empty() || provided.property_name != required.property_name)
                return false;
        } else if (provided.label_id != required.label_id || provided.prop_id != required.prop_id) {
            return false;
        }
    }
    return true;
}

/// Number of leading keys `provided` covers in `required`.
inline size_t orderCoveredPrefix(const std::vector<OrderKey>& provided, const std::vector<OrderKey>& required) {
    const size_t n = std::min(provided.size(), required.size());
    for (size_t i = 0; i < n; ++i) {
        if (!orderKeyMatches(provided[i], required[i]))
            return i;
    }
    return n;
}

/// `provided` satisfies `required` when its prefix has the same keys/directions.
inline bool orderCovers(const std::vector<OrderKey>& provided, const std::vector<OrderKey>& required) {
    return !required.empty() && provided.size() >= required.size() &&
           orderCoveredPrefix(provided, required) == required.size();
}

} // namespace optimizer
} // namespace eugraph
