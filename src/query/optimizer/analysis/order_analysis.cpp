#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/catalog/catalog.hpp"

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

/// One index key component: resolved prop id when the scanned label declares
/// the property, otherwise a weak property-name identity (derived labels such
/// as Message have no properties of their own; their weak accessors resolve the
/// value from the declaring labels at write time).
struct IndexOrderComponent {
    /// True when the property is declared on the scanned label and prop_id is
    /// a real id (0 is a valid property id; do not use it as a sentinel).
    bool resolved = false;
    uint16_t prop_id = 0;
    std::string property_name;
    bool ascending = true;
};

struct IndexOrderInfo {
    std::vector<IndexOrderComponent> components;
};

/// Resolve one accessor against the scanned label. Derived labels (Message)
/// declare no properties of their own; a weak accessor then keeps only the
/// property-name identity and the matching is done by name.
std::optional<IndexOrderComponent> resolveAccessor(const LabelDef& label, const IndexAccessorDef& accessor) {
    IndexOrderComponent component;
    component.ascending = accessor.ascending;
    for (const auto& property : label.properties) {
        if (property.name != accessor.property_name)
            continue;
        if (!orderablePropertyType(property.type))
            return std::nullopt;
        component.resolved = true;
        component.prop_id = property.id;
        component.property_name = property.name;
        return component;
    }
    if (accessor.is_strong)
        return std::nullopt;
    component.resolved = false;
    component.prop_id = 0;
    component.property_name = accessor.property_name;
    return component;
}

std::optional<IndexOrderInfo> indexOrderInfo(const binder::BoundLabelScanOp& scan, const LabelDef& label) {
    auto orderable = [&](uint16_t prop_id) {
        const auto type = labelPropertyType(label, prop_id);
        return type.has_value() && orderablePropertyType(*type);
    };
    if (scan.index_id != 0) {
        for (const auto& index : label.indexes) {
            if (index.index_id != scan.index_id)
                continue;
            IndexOrderInfo info;
            if (index.accessors.empty()) {
                for (uint16_t prop_id : index.prop_ids) {
                    if (!orderable(prop_id))
                        return std::nullopt;
                    IndexOrderComponent component;
                    component.resolved = true;
                    component.prop_id = prop_id;
                    info.components.push_back(std::move(component));
                }
                return info;
            }
            for (const auto& accessor : index.accessors) {
                auto component = resolveAccessor(label, accessor);
                if (!component.has_value())
                    return std::nullopt;
                info.components.push_back(std::move(*component));
            }
            return info;
        }
    }
    // Fallback for descriptors that only carry prop ids (hand-built scans).
    if (!scan.index_prop_ids.empty()) {
        IndexOrderInfo info;
        for (uint16_t prop_id : scan.index_prop_ids) {
            if (!orderable(prop_id))
                return std::nullopt;
            IndexOrderComponent component;
            component.resolved = true;
            component.prop_id = prop_id;
            info.components.push_back(std::move(component));
        }
        return info;
    }
    return std::nullopt;
}

} // namespace

bool orderablePropertyType(PropertyType type) {
    return type == PropertyType::BOOL || type == PropertyType::INT64 || type == PropertyType::DOUBLE ||
           type == PropertyType::STRING;
}

std::vector<OrderKey> indexAccessorOrder(const LabelDef& label, const LabelDef::IndexDef& index, binder::SlotId slot,
                                         size_t start) {
    std::vector<OrderKey> order;
    if (index.accessors.empty()) {
        for (size_t i = start; i < index.prop_ids.size(); ++i) {
            const auto type = labelPropertyType(label, index.prop_ids[i]);
            if (!type.has_value() || !orderablePropertyType(*type))
                return {};
            OrderKey key{slot, label.id, index.prop_ids[i], true};
            for (const auto& property : label.properties) {
                if (property.id == index.prop_ids[i]) {
                    key.property_name = property.name;
                    break;
                }
            }
            order.push_back(std::move(key));
        }
        return order;
    }
    for (size_t i = start; i < index.accessors.size(); ++i) {
        auto component = resolveAccessor(label, index.accessors[i]);
        if (!component.has_value())
            return {};
        if (component->resolved) {
            OrderKey key{slot, label.id, component->prop_id, component->ascending};
            key.property_name = component->property_name;
            order.push_back(std::move(key));
        } else {
            order.push_back(OrderKey::weakProperty(slot, component->property_name, component->ascending));
        }
    }
    return order;
}

std::vector<OrderKey> indexProvidedOrder(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog) {
    if (!scan.index_scan || scan.index_scan_values || scan.index_prefix || scan.label_ids.size() != 1 ||
        scan.slot_id == binder::INVALID_SLOT_ID || catalog == nullptr)
        return {};
    const auto label_it = catalog->allLabels().find(scan.label_ids[0]);
    if (label_it == catalog->allLabels().end())
        return {};
    const auto info = indexOrderInfo(scan, label_it->second);
    if (!info.has_value())
        return {};
    // Leading equality components are constant for the whole scan; the order
    // that can satisfy ORDER BY starts at the first non-equality component.
    const size_t start = std::min<size_t>(scan.index_eq_values.size(), info->components.size());
    if (start >= info->components.size())
        return {};
    std::vector<OrderKey> order;
    order.reserve(info->components.size() - start);
    for (size_t i = start; i < info->components.size(); ++i) {
        const auto& component = info->components[i];
        if (component.resolved) {
            OrderKey key{scan.slot_id, scan.label_ids[0], component.prop_id, component.ascending};
            key.property_name = component.property_name;
            order.push_back(std::move(key));
        } else {
            order.push_back(OrderKey::weakProperty(scan.slot_id, component.property_name, component.ascending));
        }
    }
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
        if (chosen == nullptr) {
            if ((*prop)->property_name.empty())
                return {};
            keys.push_back(OrderKey::weakProperty(object->slot_id, (*prop)->property_name, ascending));
            continue;
        }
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

namespace {

OrderKey normalizeKey(const OrderKey& key, const binder::SlotSemanticMap* semantics) {
    if (key.has_property || semantics == nullptr)
        return key;
    const auto it = semantics->find(key.slot_id);
    if (it == semantics->end() || it->second.source_slot == binder::INVALID_SLOT_ID || it->second.property_name.empty())
        return key;
    return OrderKey::weakProperty(it->second.source_slot, it->second.property_name, key.ascending);
}

} // namespace

bool orderCoversResolved(const std::vector<OrderKey>& provided, const std::vector<OrderKey>& required,
                         const binder::SlotSemanticMap* semantics) {
    if (required.empty() || provided.size() < required.size())
        return false;
    for (size_t i = 0; i < required.size(); ++i) {
        OrderKey p = normalizeKey(provided[i], semantics);
        OrderKey r = normalizeKey(required[i], semantics);
        if (p.slot_id != r.slot_id || p.ascending != r.ascending || p.has_property != r.has_property)
            return false;
        if (r.has_property) {
            if (!r.property_name.empty()) {
                if (p.property_name != r.property_name)
                    return false;
            } else if (p.label_id != r.label_id || p.prop_id != r.prop_id) {
                return false;
            }
        }
    }
    return true;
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
