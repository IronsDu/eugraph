#include "query/optimizer/analysis/order_analysis.hpp"

#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"

#include <algorithm>
#include <optional>

namespace eugraph {
namespace optimizer {

namespace {

std::optional<PropertyType> labelPropertyType(const LabelDef& label, uint16_t prop_id) {
    for (const auto& property : label.properties) {
        if (property.id == prop_id)
            return property.type;
    }
    return std::nullopt;
}

std::vector<uint16_t> indexOrderProps(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog) {
    if (scan.index_id == 0 || scan.label_ids.size() != 1 || catalog == nullptr)
        return {};
    const auto label_it = catalog->allLabels().find(scan.label_ids[0]);
    if (label_it == catalog->allLabels().end())
        return {};
    const LabelDef& label = label_it->second;
    if (!scan.index_prop_ids.empty()) {
        std::vector<uint16_t> order;
        for (uint16_t prop_id : scan.index_prop_ids) {
            const auto type = labelPropertyType(label, prop_id);
            if (!type.has_value() || !orderablePropertyType(*type))
                return {};
            order.push_back(prop_id);
        }
        return order;
    }
    for (const auto& index : label.indexes) {
        if (index.index_id != scan.index_id)
            continue;
        std::vector<uint16_t> order;
        if (index.accessors.empty()) {
            for (uint16_t prop_id : index.prop_ids) {
                const auto type = labelPropertyType(label, prop_id);
                if (!type.has_value() || !orderablePropertyType(*type))
                    return {};
                order.push_back(prop_id);
            }
            return order;
        }
        for (const auto& accessor : index.accessors) {
            const PropertyDef* found = nullptr;
            for (const auto& property : label.properties) {
                if (property.name == accessor.property_name) {
                    found = &property;
                    break;
                }
            }
            if (found == nullptr || !orderablePropertyType(found->type))
                return {};
            order.push_back(found->id);
        }
        return order;
    }
    return {};
}

} // namespace

bool orderablePropertyType(PropertyType type) {
    return type == PropertyType::BOOL || type == PropertyType::INT64 || type == PropertyType::DOUBLE ||
           type == PropertyType::STRING;
}

std::vector<OrderKey> indexProvidedOrder(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog,
                                         bool descending) {
    if (!scan.index_scan || scan.index_scan_values || scan.index_prefix || scan.label_ids.size() != 1 ||
        scan.slot_id == binder::INVALID_SLOT_ID)
        return {};
    const auto props = indexOrderProps(scan, catalog);
    const size_t start = std::min<size_t>(scan.index_eq_values.size(), props.size());
    if (start >= props.size())
        return {};
    std::vector<OrderKey> order;
    for (size_t i = start; i < props.size(); ++i)
        order.push_back(OrderKey{scan.slot_id, scan.label_ids[0], props[i], !descending});
    return order;
}

std::vector<OrderKey> sortKeysOf(const binder::BoundSortOp& sort, const std::vector<OrderKey>* child_order,
                                 const binder::SlotSemanticMap* semantics) {
    std::vector<OrderKey> keys;
    keys.reserve(sort.items.size());
    for (size_t i = 0; i < sort.items.size(); ++i) {
        const bool ascending = sort.items[i].direction == cypher::OrderBy::Direction::ASC;
        if (const auto* column = std::get_if<binder::BoundColumnRef>(&sort.items[i].expr)) {
            if (column->slot_id == binder::INVALID_SLOT_ID)
                return {};
            keys.push_back(OrderKey::column(column->slot_id, ascending));
            continue;
        }
        const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&sort.items[i].expr);
        if (prop == nullptr || !*prop)
            return {};
        const auto* object = std::get_if<binder::BoundColumnRef>(&(*prop)->object);
        if (object == nullptr || object->slot_id == binder::INVALID_SLOT_ID)
            return {};
        const binder::BoundPropertyRef::ResolvedProperty* chosen = nullptr;
        if (child_order != nullptr && i < child_order->size() && (*child_order)[i].slot_id == object->slot_id &&
            (*child_order)[i].has_property) {
            for (const auto& candidate : (*prop)->candidates) {
                if (candidate.label_id == (*child_order)[i].label_id &&
                    candidate.prop_id == (*child_order)[i].prop_id) {
                    chosen = &candidate;
                    break;
                }
            }
        }
        if (chosen == nullptr && semantics != nullptr) {
            const auto it = semantics->find(object->slot_id);
            if (it != semantics->end() && it->second.vertex_labels.size() == 1) {
                for (const auto& candidate : (*prop)->candidates) {
                    if (candidate.label_id == it->second.vertex_labels[0]) {
                        chosen = &candidate;
                        break;
                    }
                }
            }
        }
        if (chosen == nullptr && (*prop)->candidates.size() == 1)
            chosen = &(*prop)->candidates[0];
        if (chosen == nullptr)
            return {};
        keys.push_back(OrderKey{object->slot_id, chosen->label_id, chosen->prop_id, ascending});
    }
    return keys;
}

bool isOrderPreservingTag(PhysicalOpTag tag) {
    switch (tag) {
    case PhysicalOpTag::Filter:
    case PhysicalOpTag::Project:
    case PhysicalOpTag::Limit:
    case PhysicalOpTag::Skip:
    case PhysicalOpTag::VertexEnrich:
    case PhysicalOpTag::EdgeEnrich:
    case PhysicalOpTag::PathEnrich:
    case PhysicalOpTag::VertexPropertyExtract:
    case PhysicalOpTag::EdgePropertyExtract:
    case PhysicalOpTag::PathPropertyExtract:
    case PhysicalOpTag::PathBuild:
    case PhysicalOpTag::Expand:
    case PhysicalOpTag::VarLenExpand:
    case PhysicalOpTag::MultiExpand:
    case PhysicalOpTag::PatternComprehensionApply:
        return true;
    default:
        return false;
    }
}

bool isLeftOrderPreservingJoinTag(PhysicalOpTag tag) {
    switch (tag) {
    case PhysicalOpTag::NestedLoopJoin:
    case PhysicalOpTag::CrossProduct:
    case PhysicalOpTag::LeftJoin:
    case PhysicalOpTag::SemiJoin:
    case PhysicalOpTag::IndexJoin:
    case PhysicalOpTag::IndexProbeJoin:
    case PhysicalOpTag::CorrelatedVertexProbe:
        return true;
    default:
        return false;
    }
}

bool orderKeysInSchema(const std::vector<OrderKey>& keys, const LogProp& input_lp,
                       const binder::SlotSemanticMap* semantics) {
    if (keys.empty())
        return true;
    if (semantics == nullptr)
        return false;
    for (const auto& key : keys) {
        const auto it = semantics->find(key.slot_id);
        if (it == semantics->end())
            return false;
        const std::string& name = it->second.name;
        if (name.empty())
            return false;
        bool found = false;
        for (const auto& column : input_lp.columns) {
            if (column.variable == name) {
                found = true;
                break;
            }
        }
        if (!found)
            return false;
    }
    return true;
}

} // namespace optimizer
} // namespace eugraph
