#pragma once

#include "common/types/graph_types.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/slot_id.hpp"

#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace binder {

/// Index probe over a single edge step. This operator owns only the probe
/// (target index scan + reverse edge to source); it deliberately carries no
/// anchor subtree, so a separate rule decides which Group supplies the anchor.
struct BoundIndexProbeOp {
    std::string source_variable;
    std::string target_variable;
    /// Binder slot of the scanned target variable; carried so provided order
    /// (`ORDER BY` on the scan) can be claimed by the probe-join candidate.
    SlotId target_slot_id = INVALID_SLOT_ID;
    std::string edge_variable;
    std::vector<EdgeLabelId> edge_label_ids;
    cypher::RelationshipDirection direction = cypher::RelationshipDirection::UNDIRECTED;
    std::vector<LabelId> target_label_ids;
    uint32_t index_id = 0;
    uint16_t index_prop = 0;
    std::string index_property_name;
    std::optional<PropertyValue> equality;
    std::optional<PropertyValue> lower;
    std::optional<PropertyValue> upper;
    bool lower_inclusive = false;
    bool upper_inclusive = false;
    /// Ordered-probe candidate: scan the ASC index backwards so the probe
    /// stream provides the requested descending order.
    bool reverse_scan = false;
    /// Ordered-probe candidate: the join must stream the probe side (build the
    /// anchor) so its index order is preserved for a prefix-streaming TopN.
    bool require_probe_stream = false;
};

} // namespace binder
} // namespace eugraph
