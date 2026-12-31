#include "query/optimizer/physical_model/physical_properties.hpp"

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/framework/chosen_plan.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"

#include <cstdlib>

namespace eugraph {
namespace optimizer {

namespace {

bool isOrderPreservingTag(PhysicalOpTag tag) {
    switch (tag) {
    case PhysicalOpTag::Filter:
    case PhysicalOpTag::Project:
    case PhysicalOpTag::Limit:
    case PhysicalOpTag::Skip:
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

std::vector<OrderKey> sortKeysOfSource(const binder::BoundLogicalOperator& source, const Memo& memo) {
    const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&source);
    if (sort == nullptr || !*sort)
        return {};
    return sortKeysOf(**sort, nullptr, memo.getSlotSemantics());
}

std::vector<OrderKey> indexOrderOfSource(const binder::BoundLogicalOperator& source, const Memo& memo) {
    const auto* scan = std::get_if<binder::BoundLabelScanOp>(&source);
    auto order = scan != nullptr ? indexProvidedOrder(*scan, memo.getCatalog()) : std::vector<OrderKey>{};
    if (scan != nullptr && scan->reverse_scan) {
        for (auto& key : order)
            key.ascending = !key.ascending;
    }
    return order;
}

std::optional<OrderKey> directKeyOf(const binder::BoundExpression& expr, const Memo& memo, bool ascending) {
    if (const auto* column = std::get_if<binder::BoundColumnRef>(&expr)) {
        if (column->slot_id == binder::INVALID_SLOT_ID)
            return std::nullopt;
        return OrderKey::column(column->slot_id, ascending);
    }
    const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr);
    if (prop == nullptr || !*prop)
        return std::nullopt;
    const auto* object = std::get_if<binder::BoundColumnRef>(&(*prop)->object);
    if (object == nullptr || object->slot_id == binder::INVALID_SLOT_ID)
        return std::nullopt;
    if ((*prop)->candidates.size() == 1)
        return OrderKey{object->slot_id, (*prop)->candidates[0].label_id, (*prop)->candidates[0].prop_id, ascending};
    if (memo.getSlotSemantics() != nullptr) {
        const auto it = memo.getSlotSemantics()->find(object->slot_id);
        if (it != memo.getSlotSemantics()->end() && it->second.vertex_labels.size() == 1) {
            for (const auto& candidate : (*prop)->candidates) {
                if (candidate.label_id == it->second.vertex_labels[0])
                    return OrderKey{object->slot_id, candidate.label_id, candidate.prop_id, ascending};
            }
        }
    }
    if (!(*prop)->property_name.empty())
        return OrderKey::weakProperty(object->slot_id, (*prop)->property_name, ascending);
    return std::nullopt;
}

const binder::BoundProjectOp* projectSource(const PhysicalExpr& phys) {
    const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&phys.source);
    return project != nullptr && *project ? project->get() : nullptr;
}

std::vector<OrderKey> projectOutputOrder(const binder::BoundProjectOp& project, const std::vector<OrderKey>& child,
                                         const Memo& memo) {
    std::vector<OrderKey> result;
    std::vector<bool> used(project.items.size(), false);
    for (const auto& key : child) {
        std::optional<OrderKey> mapped;
        for (size_t i = 0; i < project.items.size(); ++i) {
            if (used[i])
                continue;
            auto source = directKeyOf(project.items[i].expr, memo, key.ascending);
            if (!source.has_value() || source->slot_id != key.slot_id)
                continue;
            if (key.has_property) {
                if (!source->has_property)
                    continue;
                if (!key.property_name.empty()) {
                    if (source->property_name != key.property_name)
                        continue;
                } else if (source->label_id != key.label_id || source->prop_id != key.prop_id) {
                    continue;
                }
            }
            used[i] = true;
            if (project.items[i].slot == key.slot_id)
                mapped = key;
            else
                mapped = OrderKey::column(project.items[i].slot, key.ascending);
            break;
        }
        if (!mapped.has_value())
            break;
        result.push_back(*mapped);
    }
    return result;
}

std::vector<OrderKey> projectInputOrder(const binder::BoundProjectOp& project, const std::vector<OrderKey>& output,
                                        const Memo& memo) {
    std::vector<OrderKey> result;
    for (const auto& key : output) {
        std::optional<OrderKey> mapped;
        for (const auto& item : project.items) {
            if (item.slot != key.slot_id)
                continue;
            mapped = directKeyOf(item.expr, memo, key.ascending);
            break;
        }
        if (!mapped.has_value())
            return {};
        result.push_back(*mapped);
    }
    return result;
}

bool hashBuildLeft(const PhysicalExpr& phys) {
    const auto* build = phys.payloadAs<HashBuildPayload>();
    return build != nullptr && build->build_left;
}

int probeInput(const PhysicalExpr& phys) {
    // HashJoin output follows the probe side. build_left=true => probe=right.
    return hashBuildLeft(phys) ? 1 : 0;
}

} // namespace

InputPropResult PhysicalProperties::inputReqdProp(const PhysicalExpr& phys, const PhysProp& required, int input_no,
                                                  const LogProp& input_lp, const Memo& memo) {
    InputPropResult result;
    const auto required_order = required.order();

    if (phys.tag == PhysicalOpTag::Sort) {
        const auto* sp = phys.payloadAs<SortPayload>();
        const SortStreamMode mode = sp != nullptr ? sp->mode : SortStreamMode::Full;
        if (mode == SortStreamMode::Full)
            return result; // normal Sort accepts any child order
        if (mode == SortStreamMode::PrefixStreaming && sp->prefix_unchecked)
            return result; // rule-verified probe order; no second order search
        auto keys = sortKeysOfSource(phys.source, memo);
        if (keys.empty()) {
            result.possible = false;
            return result;
        }
        if (mode == SortStreamMode::PrefixStreaming)
            keys.resize(1);
        if (input_no != 0 || !orderKeysInSchema(keys, input_lp, memo.getSlotSemantics())) {
            result.possible = false;
            return result;
        }
        result.order = std::move(keys);
        return result;
    }

    if (required_order.empty())
        return result;

    if (phys.tag == PhysicalOpTag::Project) {
        const auto* project = projectSource(phys);
        if (project == nullptr || input_no != 0) {
            result.possible = false;
            return result;
        }
        auto mapped = projectInputOrder(*project, required_order, memo);
        if (mapped.empty() || !orderKeysInSchema(mapped, input_lp, memo.getSlotSemantics())) {
            result.possible = false;
            return result;
        }
        result.order = std::move(mapped);
        return result;
    }

    if (isOrderPreservingTag(phys.tag)) {
        if (input_no != 0)
            return result;
        if (!orderKeysInSchema(required_order, input_lp, memo.getSlotSemantics())) {
            result.possible = false;
            return result;
        }
        result.order = required_order;
        return result;
    }

    if (isLeftOrderPreservingJoinTag(phys.tag)) {
        if (input_no != 0)
            return result;
        if (!orderKeysInSchema(required_order, input_lp, memo.getSlotSemantics())) {
            result.possible = false;
            return result;
        }
        result.order = required_order;
        return result;
    }

    if (phys.tag == PhysicalOpTag::HashJoin) {
        if (input_no != probeInput(phys))
            return result;
        if (!orderKeysInSchema(required_order, input_lp, memo.getSlotSemantics())) {
            result.possible = false;
            return result;
        }
        result.order = required_order;
        return result;
    }

    return result;
}

PhysProp PhysicalProperties::findPhysProp(const PhysicalExpr& phys, const std::vector<const PhysProp*>& input_props,
                                          const Memo& memo) {
    PhysProp provided;
    std::vector<OrderKey> order;
    switch (phys.tag) {
    case PhysicalOpTag::IndexScan:
        order = indexOrderOfSource(phys.source, memo);
        break;
    case PhysicalOpTag::IndexProbeJoin: {
        // The join streams the probe side, so its provided order is the probe
        // index scan's order. The descriptor pins the leading component with an
        // equality/range; later components are the order it provides.
        // The probe stream is only the HashJoin's streaming input when the
        // anchor (left) is the build side. With the probe as build, the join
        // output follows the anchor and must not claim the probe order.
        const auto* probe_join = std::get_if<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(&phys.source);
        if (hashBuildLeft(phys) && probe_join != nullptr && *probe_join && memo.getCatalog() != nullptr) {
            const auto& probe = (*probe_join)->probe;
            if (probe.index_id != 0 && probe.target_slot_id != binder::INVALID_SLOT_ID &&
                probe.target_label_ids.size() == 1 && !probe.index_property_name.empty()) {
                const auto label_it = memo.getCatalog()->allLabels().find(probe.target_label_ids.front());
                if (label_it != memo.getCatalog()->allLabels().end()) {
                    for (const auto& index : label_it->second.indexes) {
                        if (index.index_id != probe.index_id || index.accessors.empty())
                            continue;
                        // A single-property probe can only pin the leading
                        // component; anything else does not provide the suffix.
                        if (index.accessors.front().property_name != probe.index_property_name)
                            continue;
                        const size_t start = probe.equality.has_value() ? 1 : 0;
                        order = indexAccessorOrder(label_it->second, index, probe.target_slot_id, start);
                        if (probe.reverse_scan) {
                            for (auto& key : order)
                                key.ascending = !key.ascending;
                        }
                        break;
                    }
                }
            }
        }
        break;
    }
    case PhysicalOpTag::Sort:
        order = sortKeysOfSource(phys.source, memo);
        break;
    case PhysicalOpTag::Project:
        if (!input_props.empty() && input_props[0] != nullptr) {
            if (const auto* project = projectSource(phys))
                order = projectOutputOrder(*project, input_props[0]->order(), memo);
        }
        break;
    case PhysicalOpTag::HashJoin:
        if (probeInput(phys) < static_cast<int>(input_props.size()) && input_props[probeInput(phys)] != nullptr)
            order = input_props[probeInput(phys)]->order();
        break;
    default:
        if ((isOrderPreservingTag(phys.tag) || isLeftOrderPreservingJoinTag(phys.tag)) && !input_props.empty() &&
            input_props[0] != nullptr) {
            order = input_props[0]->order();
        }
        break;
    }
    provided.setOrder(std::move(order));
    return provided;
}

void PhysicalProperties::applyPostExtractSortFallback(ChosenPlan& plan, const Memo& memo) {
    if (plan.tag != PhysicalOpTag::Sort || std::getenv("EUGRAPH_INDEX_ORDER_OFF") != nullptr || plan.children.empty()) {
        return;
    }
    const auto* existing = plan.payloadAs<SortPayload>();
    if (existing != nullptr && existing->mode == SortStreamMode::FullStreaming) {
        return;
    }
    const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&plan.op);
    if (sort == nullptr || !*sort)
        return;
    auto required = sortKeysOf(**sort, &plan.children[0]->provided_order, memo.getSlotSemantics());
    if (orderCoversResolved(plan.children[0]->provided_order, required, memo.getSlotSemantics())) {
        SortPayload updated = existing != nullptr ? *existing : SortPayload{};
        updated.mode = SortStreamMode::FullStreaming;
        plan.payload = updated;
        return;
    }
    if ((existing == nullptr || existing->mode == SortStreamMode::Full) && (*sort)->top_n.has_value() &&
        !required.empty() &&
        orderCoversResolved(plan.children[0]->provided_order, std::vector<OrderKey>{required.front()},
                            memo.getSlotSemantics())) {
        SortPayload updated = existing != nullptr ? *existing : SortPayload{};
        updated.mode = SortStreamMode::PrefixStreaming;
        plan.payload = updated;
    }
}

double PhysicalProperties::topNCapacity(const PhysicalExpr& phys) {
    const auto* sp = phys.payloadAs<SortPayload>();
    if (phys.tag != PhysicalOpTag::Sort || sp == nullptr || sp->mode != SortStreamMode::PrefixStreaming)
        return 0.0;
    const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&phys.source);
    if (sort != nullptr && *sort && (*sort)->top_n.has_value())
        return static_cast<double>((*sort)->top_n->capacity);
    return 0.0;
}

} // namespace optimizer
} // namespace eugraph
