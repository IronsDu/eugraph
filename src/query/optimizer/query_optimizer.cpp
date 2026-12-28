#include "query/optimizer/query_optimizer.hpp"
#include "common/config/env_vars.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/requirement_collector.hpp"
#include "query/optimizer/framework/cbo.hpp"
#include "query/optimizer/normalization/plan_normalizations.hpp"
#include "query/optimizer/rules/logical/decorrelate_left_join_count.hpp"
#include "query/optimizer/rules/logical/edge_uniqueness_pushdown.hpp"
#include "query/optimizer/rules/logical/filter_pushdown.hpp"
#include "query/optimizer/rules/logical/generate_bound_dst_join.hpp"
#include "query/optimizer/rules/logical/generate_fixed_chain_destination_anchor.hpp"
#include "query/optimizer/rules/logical/generate_index_join.hpp"
#include "query/optimizer/rules/logical/generate_index_probe.hpp"
#include "query/optimizer/rules/logical/generate_index_scan.hpp"
#include "query/optimizer/rules/logical/generate_ordered_probe.hpp"
#include "query/optimizer/rules/logical/generate_reverse_varlen.hpp"
#include "query/optimizer/rules/logical/generate_shared_anchor_expand.hpp"
#include "query/optimizer/rules/logical/join_associate.hpp"
#include "query/optimizer/rules/logical/join_commute.hpp"
#include "query/optimizer/rules/logical/path_count_fusion.hpp"
#include "query/optimizer/rules/logical/pattern_comprehension_shared_prefix.hpp"
#include "query/optimizer/rules/logical/prune_expand_edge_labels.hpp"
#include "query/optimizer/rules/logical/prune_varlen_or_filters.hpp"
#include "query/optimizer/rules/logical/push_varlen_path_node_filter.hpp"
#include "query/optimizer/rules/logical/resolve_index_probe.hpp"
#include "query/optimizer/rules/logical/split_varlen_or_by_index.hpp"
#include "query/optimizer/rules/physical/impl_rules.hpp"

#include "query/planner/bound_logical_plan.hpp"
#include <spdlog/spdlog.h>

#include <cstdlib>
#include <functional>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

namespace {} // namespace

std::unique_ptr<ChosenPlan> QueryOptimizer::optimize(binder::BoundLogicalPlan& plan, const catalog::Catalog* catalog,
                                                     const binder::SlotSemanticMap* slot_semantics,
                                                     const function::FunctionRegistry* func_registry) {
    // A QueryOptimizer instance may be reused. Reset per-query state before
    // building a fresh search space; otherwise rules_ accumulates duplicate
    // rule indices and memo_ cross-query deduplicates unrelated plans.
    memo_ = Memo{};
    rules_ = RuleSet{};
    func_registry_ = func_registry;
    initRules();

    // Normalization：建立逻辑计划不变量/标注，不产生 Cascades alternative。
    // 顺序固定、与 RuleSet 分离；结果只通过 NormalizationContext 传回 optimizer。
    NormalizationPipeline normalization;
    normalization.add(std::make_unique<JoinSafetyNormalization>());
    // The binder already emits the correlated endpoint as a bound Expand
    // destination (P2); this pass only marks the batch-probe strategy on it.
    // Physical lowering reads the flag and never decides it.
    normalization.add(std::make_unique<AnnotateCorrelatedEndpointProbeNormalization>());
    normalization.add(std::make_unique<JoinConditionNormalization>());
    // Semantic fact for the correlated-vertex-probe candidate: a filter above
    // CrossProduct(CorrelatedSource, LabelScan) that restricts the scanned
    // vertex to the edge endpoints. Selection stays in CBO (Impl + cost).
    normalization.add(std::make_unique<AnnotateEndpointProbeNormalization>());
    // Top-N: annotate a constant LIMIT/SKIP window onto Sort.top_n (the same
    // window fusion as DuckDB's TopN::Optimize). This is normalization, not a
    // Cascades candidate: there is no cost-based alternative, and the decision
    // must also be visible on the RBO tree (plan.root = memo.copyOut(...)). The
    // LIMIT/SKIP nodes stay for the LateMaterialize boundary and FilterPushdown
    // barrier; physical lowering absorbs them via absorbed_by_top_n.
    normalization.add(std::make_unique<AnnotateTopNNormalization>());
    normalization.add(std::make_unique<PruneVarlenPathPatternQuantifierNormalization>());
    normalization.add(std::make_unique<AnnotateVarlenPathTopologyNormalization>());
    normalization.add(std::make_unique<AnnotateVarlenEndpointPruneNormalization>());
    normalization.add(std::make_unique<PruneRedundantVarlenEndpointDistinctNormalization>(catalog));
    normalization.add(std::make_unique<PushLabelPredicateNormalization>(catalog));
    NormalizationContext normalization_ctx;
    normalization.run(plan.root, normalization_ctx);
    memo_.setCommuteSafe(normalization_ctx.commute_safe);

    // Make the catalog available to LogProp derivation. Group::getLogProp
    // picks it up via Memo::getCatalog() during OInputsTask cost computation.
    memo_.setCatalog(catalog);
    memo_.setSlotSemantics(slot_semantics);

    auto root_gid = memo_.copyIn(plan.root);

    // CBO: root physical property carries the query's required materialisation.
    // The binder has only recorded semantic references; this is the Cascades
    // required-physical-property side of property demand.
    VarRequirements root_reqs;
    if (catalog != nullptr)
        root_reqs = collectOpRequirements(plan.root, catalog, /*query_output=*/true);
    PhysProp root_prop;
    root_prop.setMaterializations(std::move(root_reqs));
    Context root_ctx(std::move(root_prop), Cost::infinity());
    int root_ctx_id = memo_.addContext(std::move(root_ctx));

    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid, root_ctx_id, /*last=*/true));

    constexpr int kMaxIterations = 100000;
    int iterations = 0;
    while (!queue.empty()) {
        auto task = queue.pop();
        task->perform(memo_, rules_, queue);
        if (++iterations >= kMaxIterations) {
            spdlog::warn("[optimizer] Reached max iterations ({}) — stopping early", kMaxIterations);
            break;
        }
    }

    // Publish winners that the cascade registered without closing their group
    // (root group expanded by a rule during the optimization pass).
    memo_.finalizeWinners();

    // CBO Phase 4: extract chosen physical plan. Null if any group lacks a winner.
    auto chosen = memo_.extractChosen(root_gid, PhysProp{});
    if (const char* force_rbo = std::getenv(config::kEnvOptimizerForceRbo); force_rbo != nullptr && *force_rbo == '1') {
        chosen.reset();
    }
    if (!chosen)
        spdlog::debug("[optimizer] no CBO winner; using RBO logical plan");

    // Always populate plan.root as RBO fallback. The RBO tree is not inside
    // the Enricher mechanism, so apply the binder's property demand to it
    // explicitly; the CBO chosen path gets this through PhysProp/PropertyExtract.
    plan.root = memo_.copyOut(root_gid, PhysProp{});
    // TODO experiment: no fallback property pushdown
    return chosen;
}

void QueryOptimizer::initRules() {
    // Transformation rules
    rules_.addRule(std::make_unique<GenerateIndexScanRule>());
    rules_.addRule(std::make_unique<GenerateIndexJoinRule>());
    rules_.addRule(std::make_unique<GenerateBoundDstJoinRule>());
    rules_.addRule(std::make_unique<GenerateSharedAnchorExpandRule>());
    rules_.addRule(std::make_unique<GenerateFixedChainDestinationAnchorRule>());
    // Access-path candidate group switch. Kept as an explicit fallback: setting
    // EUGRAPH_DISABLE_PROBE_RULES=1 restores the pre-ProbeJoin search space
    // (useful for plan A/B and for regressions without a rebuild).
    if (std::getenv(config::kEnvDisableProbeRules) == nullptr) {
        // R1: Filter(Expand) shape -> IndexProbe + ProbeJoin candidate.
        rules_.addRule(std::make_unique<GenerateIndexProbeRule>());
        // R2: refine the probe group's descriptor to a catalog index (shape-only
        // rules never choose indexes; the probe group is optimized independently).
        rules_.addRule(std::make_unique<ResolveIndexProbeRule>());
        // Order-driven candidate for `limit + order by` over Expand: index-ordered
        // probe stream + streaming TopN (c9/a4 shape). Own kill switch; only
        // fires when an index order covers the required keys.
        rules_.addRule(std::make_unique<GenerateOrderedProbeJoinRule>());
        // Edge-only semantic pruning: edges are strong-only, so `r.p IS NOT NULL`
        // may narrow the Expand's edge labels (vertex pruning would be unsound:
        // weak-space values exist outside the declaring label).
        rules_.addRule(std::make_unique<PruneExpandEdgeLabelsRule>());
        // VLE OR pruning: src/dst index allow-sets on the VLE descriptor.
        rules_.addRule(std::make_unique<PruneVarlenOrFiltersRule>());
        // Index-anchored alternative for the same shape: UNION ALL of a
        // forward VLE anchored on the source index and a reverse VLE anchored
        // on the destination index. Same group as Filter(VLE); CBO chooses.
        rules_.addRule(std::make_unique<SplitVarlenOrByIndexRule>());
    }
    // Direction candidates for VarLenExpand (docs: varlen-direction-cbo-design.md).
    // Shape-only: they start the traversal from the destination endpoint and set
    // the optimizer descriptor; access paths are chosen by the existing rules on
    // the anchor child group, and CBO compares against the binder orientation.
    rules_.addRule(std::make_unique<GenerateVarLenDestinationAnchorRule>());
    rules_.addRule(std::make_unique<GenerateVarLenDestinationProbeRule>());
    rules_.addRule(std::make_unique<PushVarlenPathNodeFilterRule>());
    rules_.addRule(std::make_unique<FilterPushdownRule>());
    rules_.addRule(std::make_unique<JoinCommuteRule>());
    rules_.addRule(std::make_unique<JoinAssociateRule>());
    rules_.addRule(std::make_unique<DecorrelateLeftJoinCountRule>());
    rules_.addRule(std::make_unique<EdgeUniquenessPushdownRule>());
    rules_.addRule(std::make_unique<PathCountFusionRule>());
    // Shared-prefix fork candidate for stacked pattern comprehensions. Pure
    // structural equivalence; CBO prices it against the two-apply plan.
    rules_.addRule(std::make_unique<PatternComprehensionSharedPrefixRule>(func_registry_));

    for (auto& rule : custom_rules_)
        rules_.addRule(std::move(rule));
    custom_rules_.clear();

    // Implementation rules (Phase 4) — logical → physical
    rules_.addRule(std::make_unique<ImplSingletonRule>());
    rules_.addRule(std::make_unique<ImplCorrelatedSourceRule>());
    rules_.addRule(std::make_unique<ImplScanRule>());
    rules_.addRule(std::make_unique<ImplLabelScanRule>());
    rules_.addRule(std::make_unique<ImplIndexScanRule>());
    rules_.addRule(std::make_unique<ImplPatternComprehensionApplyRule>());
    rules_.addRule(std::make_unique<ImplPatternComprehensionForkRule>());
    rules_.addRule(std::make_unique<ImplIndexJoinRule>());
    if (std::getenv(config::kEnvDisableProbeRules) == nullptr) {
        rules_.addRule(std::make_unique<ImplIndexProbeRule>());
        rules_.addRule(std::make_unique<ImplIndexProbeJoinRule>());
    }
    rules_.addRule(std::make_unique<ImplFilterRule>());
    rules_.addRule(std::make_unique<ImplProjectRule>());
    rules_.addRule(std::make_unique<ImplExpandRule>());
    rules_.addRule(std::make_unique<ImplVarLenExpandRule>());
    rules_.addRule(std::make_unique<ImplSortRule>());
    rules_.addRule(std::make_unique<ImplLimitRule>());
    rules_.addRule(std::make_unique<ImplSkipRule>());
    rules_.addRule(std::make_unique<ImplDistinctRule>());
    rules_.addRule(std::make_unique<ImplAggregateRule>());
    rules_.addRule(std::make_unique<ImplPathBuildRule>());
    rules_.addRule(std::make_unique<ImplPathCountRule>());
    rules_.addRule(std::make_unique<ImplUnwindRule>());
    rules_.addRule(std::make_unique<ImplCorrelatedVertexProbeRule>());
    rules_.addRule(std::make_unique<ImplHashJoinRule>());
    rules_.addRule(std::make_unique<ImplBinaryJoinRule>());
    rules_.addRule(std::make_unique<ImplLeftJoinRule>());
    rules_.addRule(std::make_unique<ImplSemiJoinRule>());
    rules_.addRule(std::make_unique<ImplExistsProbeRule>());
    rules_.addRule(std::make_unique<ImplUnionRule>());
}

} // namespace optimizer
} // namespace eugraph
