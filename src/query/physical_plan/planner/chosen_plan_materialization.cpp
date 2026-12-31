#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

// Materialize a ChosenPlan tree into a fresh BoundLogicalOperator tree by
// cloning each node's source op, forwarding typed physical strategy payloads
// into lowering context, and recursively attaching materialized children
// through LogicalOpDescriptor::attach_children.
//
// Property demand and LateMaterialize boundaries are computed uniformly by the
// SlotId-based optimizer/extraction pipeline from the materialized tree.
binder::BoundLogicalOperator materializeChosen(const optimizer::ChosenPlan& chosen, PlanContext& ctx) {
    binder::BoundLogicalOperator result = optimizer::cloneBoundLogicalOperator(chosen.op);

    // Physical descriptor → logical lowering annotation. The RBO path does not
    // have a ChosenPlan and keeps the default (false).
    if (auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&result); sort && *sort) {
        if (const auto* sp = chosen.payloadAs<optimizer::SortPayload>()) {
            (*sort)->input_ordered = (sp->mode == optimizer::SortStreamMode::FullStreaming);
            (*sort)->input_ordered_prefix = (sp->mode == optimizer::SortStreamMode::PrefixStreaming);
        }
    }

    if (!chosen.children.empty()) {
        std::vector<optimizer::LogicalOpPtr> children;
        children.reserve(chosen.children.size());
        for (const auto& child : chosen.children)
            children.push_back(optimizer::boxLogicalOp(materializeChosen(*child, ctx)));
        const auto& desc = optimizer::logicalOpDescriptorForOp(result);
        if (desc.attach_children)
            desc.attach_children(result, std::move(children));
    }

    if (auto* probe_join = std::get_if<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(&result);
        probe_join && *probe_join) {
        const auto* build = chosen.payloadAs<optimizer::HashBuildPayload>();
        ctx.chosen_probe_join_build_left[probe_join->get()] = build != nullptr && build->build_left;
    }
    if (auto* sj = std::get_if<std::unique_ptr<binder::BoundSemiJoinOp>>(&result); sj && *sj) {
        if (const auto* probe = chosen.payloadAs<optimizer::ExistsProbeDesc>())
            ctx.chosen_exists_probes[sj->get()] = *probe;
    }
    if (auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&result); join && *join) {
        const auto* build = chosen.payloadAs<optimizer::HashBuildPayload>();
        ctx.chosen_join_attrs[join->get()] =
            PlanContext::ChosenJoinAttr{chosen.tag, build != nullptr && build->build_left};
    }
    if (auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&result); vle && *vle) {
        const auto* vle_payload = chosen.payloadAs<optimizer::VarLenExpandPayload>();
        ctx.chosen_varlen_batch[vle->get()] = vle_payload != nullptr && vle_payload->batch_shortest_path;
    }
    return result;
}

} // namespace compute
} // namespace eugraph
