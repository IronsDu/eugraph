#include "query/planner/binder.hpp"

#include "query/planner/binder/pattern/pattern_graph.hpp"

#include <spdlog/spdlog.h>

namespace eugraph {
namespace binder {

// ==================== Pattern Binding ====================

bool Binder::bindNodePattern(const cypher::NodePattern& node, std::string& var_name, uint32_t& col_idx,
                             std::vector<LabelId>& label_ids, std::vector<uint16_t>& /*default_prop_ids*/,
                             bool skip_register) {
    var_name = node.variable.value_or("");
    if (var_name.empty())
        var_name = "__anon_" + std::to_string(nextAnonId());

    if (skip_register) {
        auto* col = ctx_.lookup(var_name);
        if (col) {
            if (!isCompatibleForPatternUse(col->type, BoundType::Vertex())) {
                error("VariableTypeConflict: variable '" + var_name + "' already defined as " + col->type.toString() +
                      " but used as node");
                return false;
            }
            col_idx = col->column_index;
        } else {
            col_idx = nextColumnIndex();
        }
    } else {
        auto* existing = ctx_.lookup(var_name);
        if (existing && !isCompatibleForPatternUse(existing->type, BoundType::Vertex())) {
            error("VariableTypeConflict: variable '" + var_name + "' already defined as " + existing->type.toString() +
                  " but used as node");
            return false;
        }
        // When the variable is already bound, reuse its column_index and slot_id
        // instead of allocating a new one.  This prevents the binder from
        // overwriting the WITH-passed variable and lets ExpressionCompiler
        // resolve the correct column position downstream.
        if (existing) {
            col_idx = existing->column_index;
        } else {
            col_idx = nextColumnIndex();
        }
    }

    label_ids.clear();
    if (!node.labels.empty()) {
        for (const auto& label_name : node.labels) {
            LabelId lid = catalog_.labelNameToId(label_name);
            if (lid == INVALID_LABEL_ID)
                continue; // nonexistent label → skip, consistent with edge label behavior
            if (std::find(label_ids.begin(), label_ids.end(), lid) == label_ids.end())
                label_ids.push_back(lid);
        }
    }

    if (!var_name.empty() && !skip_register && !ctx_.lookup(var_name)) {
        ctx_.symbols[var_name] = makeColumnInfo(var_name, BoundType::Vertex(), label_ids);
    }

    return true;
}

bool Binder::bindRelationshipPattern(const cypher::RelationshipPattern& rel, std::string& var_name, uint32_t& col_idx,
                                     std::vector<EdgeLabelId>& edge_label_ids,
                                     std::vector<uint16_t>& /*default_prop_ids*/) {
    var_name = rel.variable.value_or("");
    if (var_name.empty())
        var_name = "__anon_edge_" + std::to_string(nextAnonId());

    auto* existing = ctx_.lookup(var_name);
    if (existing && !isCompatibleForPatternUse(existing->type, BoundType::Edge())) {
        error("VariableTypeConflict: variable '" + var_name + "' already defined as " + existing->type.toString() +
              " but used as relationship");
        return false;
    }
    if (existing)
        col_idx = existing->column_index;
    else
        col_idx = nextColumnIndex();

    edge_label_ids.clear();
    if (!rel.rel_types.empty()) {
        edge_label_ids = catalog_.resolveEdgeLabelIds(normalizeRelationshipTypes(rel.rel_types));
        // Non-existent edge types produce an empty label list:
        // - MATCH / OPTIONAL MATCH: empty → zero rows (LeftJoin gives null for OPTIONAL)
        // - CREATE / MERGE: empty → label_name is set, auto-created by the physical operator
    } else {
        // No type filter: collect all edge labels
        for (const auto& [id, def] : catalog_.allEdgeLabels()) {
            edge_label_ids.push_back(id);
        }
    }

    if (!var_name.empty() && !ctx_.lookup(var_name)) {
        ctx_.symbols[var_name] = makeColumnInfo(var_name, BoundType::Edge());
    }

    return true;
}

// ==================== Helpers ====================

BoundType Binder::propertyTypeToBoundType(PropertyType pt) {
    switch (pt) {
    case PropertyType::BOOL:
        return BoundType::Bool();
    case PropertyType::INT64:
        return BoundType::Int64();
    case PropertyType::DOUBLE:
        return BoundType::Double();
    case PropertyType::STRING:
        return BoundType::String();
    case PropertyType::DATETIME:
        return BoundType::DateTime();
    case PropertyType::TIME:
        return BoundType::Time();
    case PropertyType::DURATION:
        return BoundType::Duration();
    case PropertyType::INT64_ARRAY:
    case PropertyType::DOUBLE_ARRAY:
    case PropertyType::STRING_ARRAY:
        return BoundType::List(BoundType::Any()); // Simplified
    case PropertyType::DATETIME_ARRAY:
        return BoundType::List(BoundType::DateTime());
    case PropertyType::TIME_ARRAY:
        return BoundType::List(BoundType::Time());
    case PropertyType::DURATION_ARRAY:
        return BoundType::List(BoundType::Duration());
    default:
        return BoundType::Any();
    }
}

ColumnInfo Binder::makeColumnInfo(const std::string& name, BoundType type, std::vector<LabelId> source_labels,
                                  std::optional<uint16_t> source_prop_id, bool strong_typed) {
    ColumnInfo info;
    info.name = name;
    info.type = std::move(type);
    info.column_index = ctx_.next_column_index > 0 ? ctx_.next_column_index - 1 : 0;
    info.slot_id = allocateNamedSlot(name);
    info.scope_id = ctx_.current_scope;
    info.source_labels = std::move(source_labels);
    info.source_prop_id = source_prop_id;
    info.strong_typed = strong_typed;

    SlotSemantics sem;
    sem.slot = info.slot_id;
    sem.name = info.name;
    sem.type = info.type;
    sem.strong = strong_typed;
    sem.vertex_labels = info.source_labels;
    sem.inferred_labels = info.inferred_labels;
    if (info.type.kind == BoundTypeKind::VERTEX) {
        sem.kind = SlotSemanticKind::Vertex;
    } else if (info.type.kind == BoundTypeKind::EDGE) {
        sem.kind = SlotSemanticKind::Edge;
    } else if (info.type.kind == BoundTypeKind::LIST) {
        sem.kind = SlotSemanticKind::List;
    } else if (info.source_prop_id && !info.source_labels.empty()) {
        sem.kind = SlotSemanticKind::Property;
        sem.property_name = "<prop>";
        sem.property_labels = info.source_labels;
        sem.property_ids.push_back(*info.source_prop_id);
        for (LabelId lid : info.source_labels) {
            auto it = catalog_.allLabels().find(lid);
            if (it == catalog_.allLabels().end())
                continue;
            for (const auto& pd : it->second.properties) {
                if (pd.id == *info.source_prop_id) {
                    sem.property_name = pd.name;
                    break;
                }
            }
            if (sem.property_name != "<prop>")
                break;
        }
    }
    ctx_.recordSlotSemantics(sem);
    return info;
}

} // namespace binder
} // namespace eugraph
