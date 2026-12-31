#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

// Materialize a ChosenPlan tree into a fresh BoundLogicalOperator tree by
// cloning each node's source op and recursively attaching materialized
// children through LogicalOpDescriptor::attach_children.
//
// Enricher / PropertyExtract nodes only carry CBO physical properties
// (enrich_output, tags, build side). They are not executable and are skipped;
// their enrich_output is intentionally NOT folded into the logical tree.
// Property demand is collected uniformly by optimizer/extraction from the
// expression tree, so lowering consumes an immutable logical tree and the
// CBO enforcer does not become a second lowering channel.
binder::BoundLogicalOperator materializeChosen(const optimizer::ChosenPlan& chosen, PlanContext& ctx) {
    if (chosen.tag == optimizer::PhysicalOpTag::VertexEnrich || chosen.tag == optimizer::PhysicalOpTag::EdgeEnrich ||
        chosen.tag == optimizer::PhysicalOpTag::PathEnrich ||
        chosen.tag == optimizer::PhysicalOpTag::VertexPropertyExtract ||
        chosen.tag == optimizer::PhysicalOpTag::EdgePropertyExtract ||
        chosen.tag == optimizer::PhysicalOpTag::PathPropertyExtract) {
        return materializeChosen(*chosen.children[0], ctx);
    }

    binder::BoundLogicalOperator result = optimizer::cloneBoundLogicalOperator(chosen.op);
    // Physical descriptor → logical lowering annotation. The RBO path does not
    // have a ChosenPlan and keeps the default (false).
    if (auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&result); sort && *sort) {
        (*sort)->input_ordered = chosen.input_ordered;
        (*sort)->input_ordered_prefix = chosen.input_ordered_prefix;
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
        ctx.chosen_probe_join_build_left[probe_join->get()] = chosen.build_left;
    }
    if (auto* sj = std::get_if<std::unique_ptr<binder::BoundSemiJoinOp>>(&result); sj && *sj) {
        if (chosen.exists_probe)
            ctx.chosen_exists_probes[sj->get()] = *chosen.exists_probe;
    }
    if (auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&result); join && *join) {
        ctx.chosen_join_attrs[join->get()] = PlanContext::ChosenJoinAttr{chosen.tag, chosen.build_left};
    }
    if (auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&result); vle && *vle) {
        ctx.chosen_varlen_batch[vle->get()] = chosen.batch_shortest_path;
    }
    return result;
}

} // namespace compute
} // namespace eugraph
