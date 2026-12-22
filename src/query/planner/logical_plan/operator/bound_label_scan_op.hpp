#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundLabelScanOp {
    std::string variable;
    uint32_t column_index;
    /// Binder-assigned SlotId of `variable` in the scope where this scan was
    /// bound. Physical layout must publish this slot verbatim: `variable` is a
    /// presentation label and may be shadowed by another binding of the same
    /// name, so resolving the scan's column identity by name is wrong.
    SlotId slot_id = INVALID_SLOT_ID;
    std::vector<LabelId> label_ids;
    std::vector<std::string> label_names;
    // Set by the logical reorder rule: emit vertices from an index scan over
    // runtime-provided values instead of a full label scan.
    bool index_scan_values = false;
    uint32_t index_id = 0;
    // Optimizer-selected ordinary index access path. Set by the access-path
    // pass on a direct Filter(LabelScan); physical lowering only instantiates it.
    bool index_scan = false;
    /// True when the range cursor walks the index backwards. Set by the
    /// ordered-probe optimizer candidate, consumed by lowering/storage.
    bool reverse_scan = false;
    /// Prefix scan: the last provided equality value is a string prefix. The
    /// scan stops at that index component; `Filter` may be dropped only when
    /// every predicate was consumed by the index (see GenerateIndexScanRule).
    bool index_prefix = false;
    std::vector<uint16_t> index_prop_ids;
    std::vector<PropertyValue> index_eq_values;
    std::optional<PropertyValue> index_lower;
    std::optional<PropertyValue> index_upper;
    bool index_lower_inclusive = false;
    bool index_upper_inclusive = false;
    /// Rule-owned cost descriptor: output cardinality this access path is
    /// expected to produce. Set by a rule that knows the access path is
    /// selective (index-anchored candidates); LogProp uses it verbatim instead
    /// of the label's full vertex count. Negative = not provided. This is a
    /// cost annotation, not a semantic identity: it participates in memo
    /// equality only so a hint-bearing candidate is not merged into the
    /// unhinted group (where the LogProp would lose the hint).
    double cost_cardinality_hint = -1.0;
};

} // namespace binder
} // namespace eugraph
