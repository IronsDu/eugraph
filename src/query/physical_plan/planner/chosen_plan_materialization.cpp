#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

// Recursive helper: walk the materialized BoundLogicalOperator tree and
// merge the Enricher's materialization requirements into the descendant
// scan/expand that produces `var`. This "lowers" the Enricher into the
// RBO-style label_prop_ids / dst_label_prop_ids / edge_prop_ids so
// collectPlanRequirements picks them up and dispatchProjectionExtract
// generates the corresponding ColumnSpec array. A proper runtime Enricher
// operator would make this function obsolete (Phase E).
static void applyEnrichInPlace(binder::BoundLogicalOperator& op, const std::string& var,
                               const optimizer::MaterializationReq& req);

// Walk all variables in `enrich` and apply them to the tree rooted at `op`.
static void applyMultiEnrich(binder::BoundLogicalOperator& op, const optimizer::VarRequirements& enrich) {
    for (const auto& [var, req] : enrich) {
        if (!req.empty())
            applyEnrichInPlace(op, var, req);
    }
}

// Materialize a ChosenPlan tree into a fresh BoundLogicalOperator tree by
// cloning each node's source op and recursively attaching materialized
// children. Mirrors Memo::copyOut's child attachment (handles both the
// single-child `child` field and binary operators' `left`/`right` pair).
// We rebuild rather than reuse plan.root because the CBO winner chain may
// select a different physical plan than the RBO path through plan.root.
//
// Enricher nodes (VertexEnrich/EdgeEnrich/PathEnrich) carry placeholder
// source ops (default BoundSingletonOp) — we fold their enrich_output
// into the descendant topology source's label_prop_ids / edge_prop_ids
// and skip them, so planBoundOperator's property-read wraps produce the
// correct runtime plan.
binder::BoundLogicalOperator materializeChosen(const optimizer::ChosenPlan& chosen, PlanContext& ctx) {
    // Enricher nodes: lower into child tree by merging enrich_output
    // into the descendant scan/expand that produces enrich_variable.
    if (chosen.tag == optimizer::PhysicalOpTag::VertexEnrich || chosen.tag == optimizer::PhysicalOpTag::EdgeEnrich ||
        chosen.tag == optimizer::PhysicalOpTag::PathEnrich) {
        auto child_op = materializeChosen(*chosen.children[0], ctx);
        applyMultiEnrich(child_op, chosen.enrich_output);
        return child_op;
    }

    // PropertyExtract nodes: merge enrich_output into label_prop_ids so the
    // existing wrap pipeline can handle the property loading.
    if (chosen.tag == optimizer::PhysicalOpTag::VertexPropertyExtract ||
        chosen.tag == optimizer::PhysicalOpTag::EdgePropertyExtract ||
        chosen.tag == optimizer::PhysicalOpTag::PathPropertyExtract) {
        auto child_op = materializeChosen(*chosen.children[0], ctx);
        applyMultiEnrich(child_op, chosen.enrich_output);
        return child_op;
    }

    // Non-Enricher nodes: materialize conventionally.
    binder::BoundLogicalOperator result = optimizer::cloneBoundLogicalOperator(chosen.op);

    if (chosen.children.size() == 1) {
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

// --- applyEnrichInPlace — recursive tree walkers ---

// Merge req.need_props into a vertex-level label→prop mapping.
static void mergePropsIntoVertex(std::unordered_map<LabelId, std::vector<uint16_t>>& dst,
                                 const optimizer::MaterializationReq& req) {
    for (const auto& [lid, props] : req.need_props) {
        auto& vec = dst[lid];
        for (uint16_t p : props) {
            if (std::find(vec.begin(), vec.end(), p) == vec.end())
                vec.push_back(p);
        }
    }
}

// Merge req.need_props into an edge-level prop list (not per-label).
static void mergePropsIntoEdge(std::vector<uint16_t>& dst, const optimizer::MaterializationReq& req) {
    for (const auto& [lid, props] : req.need_props) {
        for (uint16_t p : props) {
            if (std::find(dst.begin(), dst.end(), p) == dst.end())
                dst.push_back(p);
        }
    }
}

// Recurse into a unary operator's child (bound form: single `child` field).
static void recurseChild(binder::BoundLogicalOperator& op, const std::string& var,
                         const optimizer::MaterializationReq& req) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            // Unary operators: all have a `child` member of type BoundLogicalOperator.
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v)
                    applyEnrichInPlace(v->child, var, req);
                // BoundCreateNodeOp stores child as optional<BoundLogicalOperator>.
                // All other write-op types store child as plain BoundLogicalOperator.
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v && v->child.has_value())
                    applyEnrichInPlace(*v->child, var, req);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                // Enrichment of the anchor's variables lowers into the anchor
                // subtree; the probe descriptor has no property columns to grow.
                if (v)
                    applyEnrichInPlace(v->anchor, var, req);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                // Both inputs: the row source and the body (which reads enriched
                // values out of the correlated source).
                if (v) {
                    applyEnrichInPlace(v->child, var, req);
                    applyEnrichInPlace(v->body, var, req);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (v)
                    applyEnrichInPlace(v->child, var, req);
            }
            // Binary operators: recursively walk left/right.
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                if (v) {
                    applyEnrichInPlace(v->left, var, req);
                    applyEnrichInPlace(v->right, var, req);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                if (v) {
                    applyEnrichInPlace(v->left, var, req);
                    applyEnrichInPlace(v->right, var, req);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    applyEnrichInPlace(v->left, var, req);
                    applyEnrichInPlace(v->right, var, req);
                }
            }
            // Leaf types: stop.
        },
        op);
}

static void applyEnrichInPlace(binder::BoundLogicalOperator& op, const std::string& var,
                               const optimizer::MaterializationReq& req) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            // Vertex-producing leaf operators.
            if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                if (v.variable == var)
                    mergePropsIntoVertex(v.label_prop_ids, req);
            } else if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                if (v.variable == var)
                    mergePropsIntoVertex(v.label_prop_ids, req);
            }
            // Expand: three variables — src (from child), edge, dst.
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!v)
                    return;
                if (v->dst_variable == var)
                    mergePropsIntoVertex(v->dst_label_prop_ids, req);
                if (v->edge_variable == var)
                    mergePropsIntoEdge(v->edge_prop_ids, req);
                applyEnrichInPlace(v->child, var, req);
            }
            // VarLenExpand: similar to Expand. Note: VarLenExpand uses
            // edge_prop_filters for filtering (not edge_prop_ids for eager
            // loading), so edge-property Enricher lowering drops the prop IDs
            // here. Edge props from VarLenExpand edges rely on the existing
            // planBoundOperator wrap which applies filters, not eager loads.
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (!v)
                    return;
                if (v->dst_variable == var)
                    mergePropsIntoVertex(v->dst_label_prop_ids, req);
                applyEnrichInPlace(v->child, var, req);
            }
            // Recurse into internal operators.
            else {
                recurseChild(op, var, req);
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
