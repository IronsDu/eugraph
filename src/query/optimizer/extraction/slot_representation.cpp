#include "query/optimizer/extraction/slot_representation.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"

namespace eugraph {
namespace optimizer {

namespace {

binder::BoundType typeForKind(binder::BoundTypeKind kind) {
    switch (kind) {
    case binder::BoundTypeKind::VERTEX:
        return binder::BoundType::Vertex();
    case binder::BoundTypeKind::VERTEX_REF:
        return binder::BoundType::VertexRef();
    case binder::BoundTypeKind::EDGE:
        return binder::BoundType::Edge();
    case binder::BoundTypeKind::EDGE_KEY:
        return binder::BoundType::EdgeKey();
    case binder::BoundTypeKind::PATH:
        return binder::BoundType::Path();
    case binder::BoundTypeKind::PATH_TOPOLOGY:
        return binder::BoundType::PathTopology();
    case binder::BoundTypeKind::ANY:
        return binder::BoundType::Any();
    default:
        return binder::BoundType::Any();
    }
}

bool isEdgeKind(binder::BoundTypeKind kind) {
    return kind == binder::BoundTypeKind::EDGE || kind == binder::BoundTypeKind::EDGE_KEY;
}

} // namespace

SlotRepresentationMap analyzeSlotRepresentations(const binder::BoundLogicalOperator& root, const PEPlans& plans,
                                                 const SourceTypes& source_types, const ProjectionCarriers& carriers) {
    SlotRepresentationMap out;

    // Every source column starts in the representation its defining operator
    // produces (scan/expand: topology refs; Create/Merge: constructed objects).
    for (const auto& [slot, kind] : source_types)
        out.emplace(slot, typeForKind(kind));

    // ProjectionExtract may append a constructed object column next to the
    // topology source column; both slots are addressable by downstream refs.
    for (const auto& [canon, plan] : plans) {
        (void)canon;
        auto sit = source_types.find(plan.source_slot_id);
        const binder::BoundTypeKind source_kind =
            sit != source_types.end() ? sit->second : binder::BoundTypeKind::VERTEX_REF;
        if (plan.source_slot_id != binder::INVALID_SLOT_ID)
            out[plan.source_slot_id] = typeForKind(source_kind);
        if (plan.object_slot_id == binder::INVALID_SLOT_ID)
            continue;
        if (plan.object_slot_id == plan.source_slot_id) {
            out[plan.object_slot_id] = typeForKind(source_kind);
        } else {
            out[plan.object_slot_id] =
                isEdgeKind(source_kind) ? binder::BoundType::Edge() : binder::BoundType::Vertex();
        }
    }

    // A Project output column inherits the representation of its carrier slot;
    // this also covers alias chains where the item identity slot differs from
    // the column chosen by lowerAliasPassthrough.
    std::function<void(const binder::BoundLogicalOperator&)> walk = [&](const binder::BoundLogicalOperator& op) {
        if (const auto* pp = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op); pp && *pp) {
            const auto cit = carriers.find(pp->get());
            if (cit != carriers.end()) {
                for (size_t i = 0; i < (*pp)->items.size() && i < cit->second.size(); ++i) {
                    const binder::SlotId carrier = cit->second[i];
                    auto rep = out.find(carrier);
                    if (rep != out.end())
                        out[(*pp)->items[i].slot] = rep->second;
                }
            }
        }
        forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) { walk(child); });
    };
    walk(root);
    return out;
}

} // namespace optimizer
} // namespace eugraph
