#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/lowering/endpoint_hoist_lowering.hpp"
#include "query/optimizer/analysis/endpoint_hoist.hpp"
#include "query/optimizer/analysis/endpoint_ref.hpp"
#include "query/optimizer/extraction/endpoint_hoist_plan.hpp"
#include "query/optimizer/extraction/endpoint_ref_plan.hpp"

#include "common/config/env_vars.hpp"
#include "common/types/graph_types.hpp"
#include "query/lowering/slot_lowering.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/plan_analysis.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/analysis/property_demand.hpp"
#include "query/optimizer/analysis/slot_validation.hpp"
#include "query/optimizer/analysis/topn_boundary.hpp"
#include "query/optimizer/extraction/materialization_boundary.hpp"
#include "query/optimizer/extraction/pe_plan_builder.hpp"
#include "query/optimizer/extraction/requirement_collection.hpp"
#include "query/optimizer/extraction/requirement_normalization.hpp"
#include "query/optimizer/framework/chosen_plan.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/physical_plan/operator/apply_physical_op.hpp"
#include "query/physical_plan/operator/call_physical_op.hpp"
#include "query/physical_plan/operator/correlated_source_physical_op.hpp"
#include "query/physical_plan/operator/correlated_vertex_probe_physical_op.hpp"
#include "query/physical_plan/operator/cross_product_physical_op.hpp"
#include "query/physical_plan/operator/delete_physical_op.hpp"
#include "query/physical_plan/operator/distinct_physical_op.hpp"
#include "query/physical_plan/operator/dynamic_index_join_physical_op.hpp"
#include "query/physical_plan/operator/foreach_physical_op.hpp"
#include "query/physical_plan/operator/hash_join_physical_op.hpp"
#include "query/physical_plan/operator/index_scan_physical_op.hpp"
#include "query/physical_plan/operator/index_scan_values_physical_op.hpp"
#include "query/physical_plan/operator/late_materialize_physical_op.hpp"
#include "query/physical_plan/operator/left_join_physical_op.hpp"
#include "query/physical_plan/operator/materialize_physical_op.hpp"
#include "query/physical_plan/operator/merge_physical_op.hpp"
#include "query/physical_plan/operator/path_count_physical_op.hpp"
#include "query/physical_plan/operator/path_element_property_read_physical_op.hpp"
#include "query/physical_plan/operator/pattern_comprehension_apply_physical_op.hpp"
#include "query/physical_plan/operator/projection_extract_physical_op.hpp"
#include "query/physical_plan/operator/property_value_convert.hpp"
#include "query/physical_plan/operator/semi_join_physical_op.hpp"
#include "query/physical_plan/operator/shortest_path_physical_op.hpp"
#include "query/physical_plan/operator/singleton_physical_op.hpp"
#include "query/physical_plan/operator/union_physical_op.hpp"
#include "query/physical_plan/operator/unwind_physical_op.hpp"
#include "query/physical_plan/operator/varlen_expand_physical_op.hpp"
#include "query/physical_plan/planner/bound_expression_debug.hpp"
#include "query/physical_plan/planner/plan_internal.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "storage/index/index_runtime_registry.hpp"

#include <functional>
#include <set>

#include <spdlog/spdlog.h>

namespace eugraph {
namespace compute {

namespace {} // namespace

static void compileOperatorTree(PhysicalOperator* op, PlanContext& ctx) {
    if (!op)
        return;
    for (auto* child : op->children())
        compileOperatorTree(const_cast<PhysicalOperator*>(child), ctx);
    const auto& children = op->children();
    if (!children.empty() && children[0]) {
        TupleSlotLayout child_layout = children[0]->slotLayout();
        const auto& child_schema = children[0]->outputSchema();
        // Build/repair child_layout so it has one slot per output_schema entry.
        // Some operators (Expand, PathBuild, CreateNode, ...) append columns
        // but the inherited slot_layout doesn't include slots for them —
        // compileExpressions would then fail to resolve BoundColumnRef.slot_id
        // for those columns. Fall back to name-based layout whenever the
        // child's slot count doesn't match its schema size.
        if (child_layout.size() != child_schema.size() && !child_schema.empty())
            child_layout = makeSlotLayout(child_schema, ctx);
        op->compileExpressions(child_layout);
        // Only derive output layout if the planner didn't set one explicitly
        // (e.g. Project / PE / Aggregate set theirs via makeSlotLayout on
        // their own output_schema; overwriting would clobber appended-column
        // slots and misalign downstream column_index resolution).
        if (op->slotLayout().size() == 0)
            op->deriveOutputLayout(child_layout);
    }
}

namespace {
/// Diagnostic: print the physical operator tree with each node's slot layout.
/// Enable with EUGRAPH_PLAN_DEBUG=1.
void dumpPhysicalPlan(const PhysicalOperator* op, int depth) {
    if (!op)
        return;
    std::string indent(static_cast<size_t>(depth) * 2, ' ');
    std::string layout;
    for (size_t i = 0; i < op->slotLayout().size(); ++i) {
        layout += " " + std::to_string(op->slotLayout().slotAt(i));
    }
    spdlog::info("[PLAN] {}{} |slots:{} |", indent, op->toString(), layout);
    for (const auto* child : op->children())
        dumpPhysicalPlan(child, depth + 1);
}

/// Count variable names referenced by operator *fields* (Expand src/dst/edge,
/// VarLen endpoints, Unwind variable, path elements, correlated columns). These
/// are not expressions, so countExprRefs cannot see them. The endpoint rewrite
/// must not rename a destination that a later operator still reads by name.
} // namespace

/// P1.1 acceptance: prove that every user SlotId the plan reads already
/// exists (binder-assigned) before lowering runs.
/// `EUGRAPH_SLOT_VALIDATION=off` disables, `=enforce` turns violations into a
/// plan error; the default only reports.
static std::string auditPlanSlots(const binder::BoundLogicalOperator& root, const PlanContext& ctx, const char* phase) {
    const char* mode = std::getenv("EUGRAPH_SLOT_VALIDATION");
    if (mode != nullptr && std::string(mode) == "off")
        return {};
    const optimizer::SlotAudit audit = optimizer::auditUserSlots(root, ctx.user_slot_high_water);
    if (audit.ok())
        return {};
    const std::string message = std::string("[") + phase + "] user-slot audit: " + audit.describe();
    spdlog::error("{}", message);
    if (mode != nullptr && std::string(mode) == "enforce")
        return message;
    return {};
}

namespace {

/// P9a: create the shared runtime boundary states from the optimizer analysis.
/// Called after `analyzeExpandStrategy` on the same materialized tree, so the
/// TopN/Expand pointers the lowering sees are the keys used here.
void dumpPEPlans(const PlanContext& ctx) {
    if (std::getenv(config::kEnvDplDebug) == nullptr)
        return;
    for (const auto& [slot, pi] : ctx.extraction_info) {
        std::string props;
        for (size_t i = 0; i < pi.prop_order.size() && i < pi.prop_slot_ids.size(); ++i) {
            if (i)
                props += ",";
            props += std::to_string(pi.prop_order[i].first) + "." + std::to_string(pi.prop_order[i].second) + "->" +
                     std::to_string(pi.prop_slot_ids[i]);
        }
        std::string coalesce;
        for (const auto& [name, co] : pi.coalesce_vertices) {
            if (!coalesce.empty())
                coalesce += ",";
            coalesce += name + "->" + std::to_string(co.slot_id);
        }
        spdlog::info("[PE] slot={} src={} obj={} props=[{}] coalesce=[{}]", slot, pi.source_slot_id, pi.object_slot_id,
                     props, coalesce);
    }
}

bool endpointRefEnabled() {
    static const bool disabled = std::getenv(config::kEnvEndpointRefOff) != nullptr;
    return !disabled;
}

/// Every endpoint property rewritten by the endpoint-ref pass must have a PE
/// plan for its endpoint column. Missing here means extraction lost the demand;
/// fail fast instead of letting the consumer read a NULL column.
std::string validateEndpointRefPlans(const PlanContext& ctx) {
    for (const auto& [consumer, plan] : ctx.endpoint_ref_plans) {
        (void)consumer;
        for (const auto& property : plan.properties) {
            const binder::SlotId ref_slot = property.start ? plan.start_ref_slot : plan.end_ref_slot;
            auto it = ctx.extraction_info.find(ref_slot);
            if (it == ctx.extraction_info.end())
                return "internal error: endpoint ref PE plan missing for slot " + std::to_string(ref_slot);
            const optimizer::PEPlan& pi = it->second;
            bool found = false;
            if (property.candidates.size() == 1) {
                const auto& candidate = property.candidates.front();
                for (size_t i = 0; i < pi.prop_order.size() && i < pi.prop_slot_ids.size(); ++i) {
                    if (pi.prop_order[i].first == candidate.first && pi.prop_order[i].second == candidate.second) {
                        found = true;
                        break;
                    }
                }
            } else {
                found = pi.coalesce_vertices.find(property.property_name) != pi.coalesce_vertices.end();
            }
            if (!found)
                return "internal error: endpoint ref property slot missing for " + property.property_name +
                       " (ref_slot=" + std::to_string(ref_slot) +
                       ", candidates=" + std::to_string(property.candidates.size()) +
                       ", pe_props=" + std::to_string(pi.prop_order.size()) +
                       ", pe_coalesce=" + std::to_string(pi.coalesce_vertices.size()) + ")";
        }
    }
    return {};
}

void setupTopNBoundaries(const binder::BoundLogicalOperator& root, PlanContext& ctx) {
    if (!ctx.read_only)
        return;
    for (const auto& plan :
         optimizer::analyzeTopNBoundaryPushdown(root, ctx.expand_strategy.pushed_predicates, ctx.read_only)) {
        auto state = std::make_shared<TopNBoundaryState>(plan.ascending, plan.explainLabel());
        PlanContext::TopNBoundaryBinding binding{state, plan.producerKind()};
        ctx.topn_boundary_by_sort.emplace(plan.sort_node, binding);
        ctx.topn_boundary_by_producer.emplace(plan.producer_node, std::move(binding));
    }
}

} // namespace

std::variant<std::unique_ptr<PhysicalOperator>, std::string>
PhysicalPlanner::planBound(binder::BoundLogicalPlan& bound_plan, IAsyncGraphDataStore& store,
                           IAsyncGraphMetaStore& meta, PlanContext& ctx) {
    // Wire up evaluator context so that functions and property evaluators
    // can load vertex/edge properties lazily (e.g. for startNode results).
    ctx.eval_ctx.store = &store;
    ctx.eval_ctx.meta = &meta;
    ctx.eval_ctx.edge_label_defs = &ctx.edge_label_defs;

    // A statement with no write operator keeps one read snapshot for its whole
    // execution; only then may correlated sub-plans memoize adjacency scans.
    ctx.read_only = !optimizer::planHasWriteOperator(bound_plan.root);
    if (auto audit_error = auditPlanSlots(bound_plan.root, ctx, "planBound"); !audit_error.empty())
        return audit_error;
    ctx.expand_strategy = optimizer::analyzeExpandStrategy(bound_plan.root, ctx.read_only, ctx.eval_ctx.catalog);
    setupTopNBoundaries(bound_plan.root, ctx);

    // Phase 0: slot identities are assigned by the binder (ProjectItem::slot,
    // Every user SlotId exists before planning). Lowering only derives the
    // alias → canonical-slot map by scanning Project items; nothing allocates.
    optimizer::normalizeEdgeUniquenessRefs(bound_plan.root, ctx.var_slots);
    optimizer::normalizePredicateRefs(bound_plan.root, ctx.var_slots);
    ctx.alias_map = optimizer::collectAliasSlotMap(bound_plan.root, ctx.var_slots);

    // Endpoint-id hoisting: analysis finds the facts, extraction allocates the
    // internal columns, lowering materialises them on the chosen plan. It must
    // run before requirement collection so the correlation columns and the
    // rewritten endpoint filter are part of the demand walk.
    if (auto facts = optimizer::collectEndpointHoistFacts(bound_plan.root); !facts.empty()) {
        auto plans = optimizer::buildEndpointHoistPlans(std::move(facts), ctx.slot_allocator);
        lowering::lowerEndpointHoists(bound_plan.root, std::move(plans), ctx.var_slots);
    }

    // Endpoint references: `startNode(r).p` / `endNode(r).p`.
    // analysis finds the facts; extraction allocates internal columns; lowering
    // inserts Project(EndpointRef) + ProjectionExtract and rewrites the
    // original property access. Runs before requirement collection so the
    // endpoint property becomes a normal PE demand.
    if (endpointRefEnabled()) {
        if (auto facts = optimizer::collectEndpointRefFacts(bound_plan.root, ctx.eval_ctx.catalog); !facts.empty()) {
            auto plans = optimizer::buildEndpointRefPlans(std::move(facts), ctx.slot_allocator);
            optimizer::rewriteEndpointRefs(bound_plan.root, plans);
            ctx.endpoint_ref_plans = std::move(plans);
        }
    }

    // Phase 1: Scan the bound plan once to collect per-slot requirements
    // from every downstream consumer (Project / Filter / Sort / Aggregate /
    // Set / Remove / Delete / Merge). Variable references are canonicalized
    // through alias_map before keying the result.
    ctx.requirements = optimizer::collectPlanRequirements(bound_plan.root, ctx.resolver(), &ctx.label_defs);
    // Representation demand (C2): a collected entity that is never observed as
    // an object may stay at the topology stage. The guard and the suppression
    // both live in optimizer/extraction so every plan path applies them.
    optimizer::suppressTopologyOnlyCollectedDemand(ctx.requirements, bound_plan.root, ctx.resolver(), ctx.read_only);

    // Phase 2 (Decide): Allocate slot_ids for every appended PE column.
    // source_types tells the Decide phase which source columns are already
    // constructed objects (VERTEX/EDGE) so it can skip allocating a redundant
    // $obj slot — dispatchProjectionExtract then skips the matching Construct.
    auto source_types = optimizer::collectSourceTypes(bound_plan.root, ctx.resolver());
    ctx.split_pe_plans = optimizer::buildExtractionPlans(
        ctx.requirements, source_types, optimizer::analyzePlan(bound_plan.root).property, ctx.slot_allocator);
    ctx.extraction_info = ctx.split_pe_plans.all;
    dumpPEPlans(ctx);
    if (auto error = validateEndpointRefPlans(ctx); !error.empty())
        return error;

    // Phase 3 (Alias passthrough): For each Project item of the form
    // `BoundVariableRef(X) AS Y`, propagate X's derived PE columns through Y
    // so downstream consumers of Y can reference them via the alias slot.
    lowering::lowerAliasPassthrough(bound_plan.root, ctx.extraction_info, ctx.var_slots, ctx.alias_map,
                                    ctx.projection_carriers);
    ctx.slot_representations = optimizer::analyzeSlotRepresentations(bound_plan.root, ctx.split_pe_plans.all,
                                                                     source_types, ctx.projection_carriers);
    // (the per-LIMIT split is computed after lowerColumnIndices below)

    // Phase 4 (Lower): Rewrite BoundPropertyRef → BoundColumnRef using the
    // slot_ids allocated above. No base_col / ProjectResetMap machinery —
    // slot_ids are stable across schema-changing operators.
    lowering::lowerColumnIndices(bound_plan.root, ctx.extraction_info, ctx.resolver());
    // Same optimizer-owned boundary decisions as the CBO path.
    optimizer::computeMaterializationBoundaries(bound_plan.root, ctx.extraction_info, ctx.resolver(),
                                                ctx.split_pe_plans);

    Schema empty_schema;
    std::vector<binder::BoundType> empty_types;
    auto result = planBoundOperator(bound_plan.root, store, meta, ctx, empty_schema, empty_types, nullptr);
    if (std::holds_alternative<std::string>(result))
        return std::get<std::string>(result);
    auto phys_op = finalizePlanResult(std::move(std::get<PlanOperatorResult>(result)));
    compileOperatorTree(phys_op.get(), ctx);
    if (std::getenv(config::kEnvPredDebug)) {
        std::function<void(const PhysicalOperator*)> dump_pred = [&](const PhysicalOperator* o) {
            if (!o)
                return;
            if (auto* f = dynamic_cast<const FilterPhysicalOp*>(o))
                spdlog::info("[PRED] filter pred={}", describeBoundExpression(f->predicate()));
            for (const auto* c : o->children())
                dump_pred(c);
        };
        dump_pred(phys_op.get());
    }
    static const bool plan_debug = std::getenv(config::kEnvPlanDebug) != nullptr;
    if (plan_debug)
        dumpPhysicalPlan(phys_op.get(), 0);
    return phys_op;
}

std::variant<std::unique_ptr<PhysicalOperator>, std::string>
PhysicalPlanner::planChosen(const optimizer::ChosenPlan& chosen, IAsyncGraphDataStore& store,
                            IAsyncGraphMetaStore& meta, PlanContext& ctx) {
    // CBO path: materializeChosen clones the chosen logical tree and skips
    // Enricher/PropertyExtract cost markers. We then reuse the same
    // requirement-collection + column-rewrite + ProjectionExtract pipeline
    // as planBound so both paths converge on the unified extract operator.
    ctx.eval_ctx.store = &store;
    ctx.eval_ctx.meta = &meta;
    ctx.eval_ctx.edge_label_defs = &ctx.edge_label_defs;

    binder::BoundLogicalOperator materialized = materializeChosen(chosen, ctx);
    // A statement with no write operator keeps one read snapshot for its whole
    // execution; only then may correlated sub-plans memoize adjacency scans.
    ctx.read_only = !optimizer::planHasWriteOperator(materialized);
    if (auto audit_error = auditPlanSlots(materialized, ctx, "planChosen"); !audit_error.empty())
        return audit_error;
    ctx.expand_strategy = optimizer::analyzeExpandStrategy(materialized, ctx.read_only, ctx.eval_ctx.catalog);
    setupTopNBoundaries(materialized, ctx);
    optimizer::normalizeEdgeUniquenessRefs(materialized, ctx.var_slots);
    optimizer::normalizePredicateRefs(materialized, ctx.var_slots);
    ctx.alias_map = optimizer::collectAliasSlotMap(materialized, ctx.var_slots);
    if (auto facts = optimizer::collectEndpointHoistFacts(materialized); !facts.empty()) {
        auto plans = optimizer::buildEndpointHoistPlans(std::move(facts), ctx.slot_allocator);
        lowering::lowerEndpointHoists(materialized, std::move(plans), ctx.var_slots);
    }
    if (endpointRefEnabled()) {
        if (auto facts = optimizer::collectEndpointRefFacts(materialized, ctx.eval_ctx.catalog); !facts.empty()) {
            auto plans = optimizer::buildEndpointRefPlans(std::move(facts), ctx.slot_allocator);
            optimizer::rewriteEndpointRefs(materialized, plans);
            ctx.endpoint_ref_plans = std::move(plans);
        }
    }
    ctx.requirements = optimizer::collectPlanRequirements(materialized, ctx.resolver(), &ctx.label_defs);
    // Same representation demand as the RBO path: the collected-list element
    // guard must not depend on which extraction path produced the plan.
    optimizer::suppressTopologyOnlyCollectedDemand(ctx.requirements, materialized, ctx.resolver(), ctx.read_only);
    auto source_types = optimizer::collectSourceTypes(materialized, ctx.resolver());
    ctx.split_pe_plans = optimizer::buildExtractionPlans(
        ctx.requirements, source_types, optimizer::analyzePlan(materialized).property, ctx.slot_allocator);
    ctx.extraction_info = ctx.split_pe_plans.all;
    dumpPEPlans(ctx);
    if (auto error = validateEndpointRefPlans(ctx); !error.empty())
        return error;
    lowering::lowerAliasPassthrough(materialized, ctx.extraction_info, ctx.var_slots, ctx.alias_map,
                                    ctx.projection_carriers);
    ctx.slot_representations = optimizer::analyzeSlotRepresentations(materialized, ctx.split_pe_plans.all, source_types,
                                                                     ctx.projection_carriers);
    lowering::lowerColumnIndices(materialized, ctx.extraction_info, ctx.resolver());
    // Late-materialisation boundaries (Limit + Filter) are an optimizer
    // decision; the demand walk needs the alias-resolved refs, so it runs here.
    optimizer::computeMaterializationBoundaries(materialized, ctx.extraction_info, ctx.resolver(), ctx.split_pe_plans);
    Schema empty_schema;
    std::vector<binder::BoundType> empty_types;
    auto result = planBoundOperator(materialized, store, meta, ctx, empty_schema, empty_types, nullptr);
    if (std::holds_alternative<std::string>(result))
        return std::get<std::string>(result);
    auto phys_op = finalizePlanResult(std::move(std::get<PlanOperatorResult>(result)));
    compileOperatorTree(phys_op.get(), ctx);
    static const bool chosen_plan_debug = std::getenv(config::kEnvPlanDebug) != nullptr;
    if (chosen_plan_debug)
        dumpPhysicalPlan(phys_op.get(), 0);
    return phys_op;
}

} // namespace compute
} // namespace eugraph
