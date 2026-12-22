#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

// Materialize a ChosenPlan tree into a fresh BoundLogicalOperator tree by
// cloning each node's source op and recursively attaching materialized
// children. Mirrors Memo::copyOut's child attachment (handles both the
// single-child `child` field and binary operators' `left`/`right` pair).
//
// Enricher / PropertyExtract nodes only carry CBO physical properties
// (enrich_output, tags, build side). They are not executable and are skipped;
// their enrich_output is intentionally NOT folded into the logical tree.
// Property demand is collected uniformly by optimizer/extraction from the
// expression tree, so lowering consumes an immutable logical tree and the
// CBO enforcer does not become a second lowering channel.
binder::BoundLogicalOperator materializeChosen(const optimizer::ChosenPlan& chosen, PlanContext& ctx) {
    // Enricher nodes: lower into child tree by merging enrich_output
    // into the descendant scan/expand that produces enrich_variable.
    if (chosen.tag == optimizer::PhysicalOpTag::VertexEnrich || chosen.tag == optimizer::PhysicalOpTag::EdgeEnrich ||
        chosen.tag == optimizer::PhysicalOpTag::PathEnrich) {
        // Enricher is a CBO property marker, not a runtime operator. Its
        // demand is already represented by the expression tree; skip it.
        return materializeChosen(*chosen.children[0], ctx);
    }

    // PropertyExtract is a CBO property marker; skip it like an Enricher.
    if (chosen.tag == optimizer::PhysicalOpTag::VertexPropertyExtract ||
        chosen.tag == optimizer::PhysicalOpTag::EdgePropertyExtract ||
        chosen.tag == optimizer::PhysicalOpTag::PathPropertyExtract) {
        return materializeChosen(*chosen.children[0], ctx);
    }

    // Non-Enricher nodes: materialize conventionally.
    binder::BoundLogicalOperator result = optimizer::cloneBoundLogicalOperator(chosen.op);
    // Physical descriptor → logical lowering annotation. The RBO path does not
    // have a ChosenPlan and keeps the default (false).
    if (auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&result); sort && *sort) {
        (*sort)->input_ordered = chosen.input_ordered;
        (*sort)->input_ordered_prefix = chosen.input_ordered_prefix;
    }

    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(result) &&
        chosen.children.size() >= 2) {
        auto& fork = *std::get<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(result);
        fork.left = materializeChosen(*chosen.children[0], ctx);
        fork.anchor = materializeChosen(*chosen.children[1], ctx);
        fork.branches.resize(chosen.children.size() - 2);
        for (size_t i = 2; i < chosen.children.size(); ++i)
            fork.branches[i - 2] = materializeChosen(*chosen.children[i], ctx);
    } else if (chosen.children.size() == 1) {
        optimizer::setChild(result, materializeChosen(*chosen.children[0], ctx));
    } else if (chosen.children.size() == 2) {
        if (std::holds_alternative<std::unique_ptr<binder::BoundBinaryJoinOp>>(result)) {
            auto& join = std::get<std::unique_ptr<binder::BoundBinaryJoinOp>>(result);
            join->left = materializeChosen(*chosen.children[0], ctx);
            join->right = materializeChosen(*chosen.children[1], ctx);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(result)) {
            // Anchor stays a normal subtree; the probe group materializes to the
            // IndexProbe leaf whose descriptor the lowering consumes.
            auto& probe_join = std::get<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(result);
            probe_join->anchor = materializeChosen(*chosen.children[0], ctx);
            auto probe_tree = materializeChosen(*chosen.children[1], ctx);
            if (auto* probe = std::get_if<std::unique_ptr<binder::BoundIndexProbeOp>>(&probe_tree); probe && *probe)
                probe_join->probe = **probe;
            ctx.chosen_probe_join_build_left[probe_join.get()] = chosen.build_left;
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundSemiJoinOp>>(result)) {
            auto& sj = std::get<std::unique_ptr<binder::BoundSemiJoinOp>>(result);
            sj->left = materializeChosen(*chosen.children[0], ctx);
            sj->right = materializeChosen(*chosen.children[1], ctx);
            if (chosen.exists_probe)
                ctx.chosen_exists_probes[sj.get()] = *chosen.exists_probe;
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(result)) {
            auto& pc = std::get<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(result);
            pc->left = materializeChosen(*chosen.children[0], ctx);
            pc->right = materializeChosen(*chosen.children[1], ctx);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundForeachOp>>(result)) {
            auto& fe = std::get<std::unique_ptr<binder::BoundForeachOp>>(result);
            fe->child = materializeChosen(*chosen.children[0], ctx);
            fe->body = materializeChosen(*chosen.children[1], ctx);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundLeftJoinOp>>(result)) {
            auto& lj = std::get<std::unique_ptr<binder::BoundLeftJoinOp>>(result);
            lj->left = materializeChosen(*chosen.children[0], ctx);
            lj->right = materializeChosen(*chosen.children[1], ctx);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundUnionOp>>(result)) {
            auto& uo = std::get<std::unique_ptr<binder::BoundUnionOp>>(result);
            uo->left = materializeChosen(*chosen.children[0], ctx);
            uo->right = materializeChosen(*chosen.children[1], ctx);
        }
    }
    if (auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&result)) {
        if (join && *join)
            ctx.chosen_join_attrs[join->get()] = PlanContext::ChosenJoinAttr{chosen.tag, chosen.build_left};
    }
    if (auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&result); vle && *vle)
        ctx.chosen_varlen_batch[vle->get()] = chosen.batch_shortest_path;
    return result;
}

} // namespace compute
} // namespace eugraph
