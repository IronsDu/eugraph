#pragma once

#include "query/dataset/row.hpp"
#include "query/optimizer/analysis/exists_probe.hpp"
#include "query/optimizer/analysis/expand_strategy.hpp"
#include "query/optimizer/analysis/topn_boundary.hpp"
#include "query/optimizer/extraction/endpoint_ref_plan.hpp"
#include "query/optimizer/extraction/plan_data.hpp"
#include "query/optimizer/extraction/slot_representation.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/optimizer/framework/cost_model.hpp"
#include "query/physical_plan/operator/topn_boundary_state.hpp"
#include "query/physical_plan/physical_operator.hpp"
#include "query/physical_plan/slot_layout.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "storage/data/i_async_graph_data_store.hpp"
#include "storage/meta/i_async_graph_meta_store.hpp"

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace eugraph {
namespace optimizer {
struct ChosenPlan;
struct PEPlan;
} // namespace optimizer

namespace function {
class FunctionRegistry;
} // namespace function

namespace compute {

class ExpandPhysicalOp;

/// P9a runtime boundary states keyed by the materialized logical node address;
/// optimizer/analysis decides the pair, physical lowering only wires the shared
/// state into the TopN and its producer.
struct PlanContext {
    const std::unordered_map<std::string, LabelId>& label_name_to_id;
    std::unordered_map<std::string, EdgeLabelId>& edge_label_name_to_id;
    const std::unordered_map<LabelId, LabelDef>& label_defs;
    const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs;
    /// 不可变 schema 版本：算子/计划持有它，避免逐语句复制 label 定义。
    std::shared_ptr<const GraphSchema> schema;
    /// CBO 选出的物理 Join 算法 + HashJoin build 侧（按 materialized logical node 地址索引）。
    struct ChosenJoinAttr {
        optimizer::PhysicalOpTag tag = optimizer::PhysicalOpTag::CrossProduct;
        bool build_left = false;
    };
    std::unordered_map<const binder::BoundBinaryJoinOp*, ChosenJoinAttr> chosen_join_attrs;
    /// CBO-chosen VarLenExpand strategy attributes (bounded shortestPath batch),
    /// keyed by the materialized logical node address. Lowering only forwards them.
    std::unordered_map<const binder::BoundVarLenExpandOp*, bool> chosen_varlen_batch;
    /// CBO-chosen EXISTS probe descriptors keyed by the materialized SemiJoin.
    /// The decision/shape analysis lives in optimizer; lowering only forwards.
    std::unordered_map<const binder::BoundSemiJoinOp*, optimizer::ExistsProbeDesc> chosen_exists_probes;
    /// CBO-chosen IndexProbeJoin build side (which input feeds the hash table),
    /// keyed by the materialized logical node address. Lowering only forwards it.
    std::unordered_map<const binder::BoundIndexProbeJoinOp*, bool> chosen_probe_join_build_left;
    /// 写语句的本地可变 schema 副本（DML 隐式更新用）；只读语句为 null。
    std::unordered_map<LabelId, LabelDef>* mutable_label_defs = nullptr;
    std::unordered_map<EdgeLabelId, EdgeLabelDef>* mutable_edge_label_defs = nullptr;
    function::EvalContext eval_ctx;
    /// Per-slot requirements collected from downstream operators.
    /// Drives ProjectionExtractPhysicalOp spec generation.
    optimizer::PlanRequirements requirements;
    /// Per-canonical-slot extraction plan produced by buildExtractionInfo
    /// (the Decide phase). dispatchProjectionExtract consumes this directly
    /// so all PE-related decisions — slot allocation, Construct emit, prop
    /// loads — live in one place.
    optimizer::PEPlans extraction_info;
    /// EndpointRef plans: pure Project(EndpointRef) + PE property loads for
    /// `startNode(r).p` / `endNode(r).p`, keyed by the Filter/Project consumer.
    optimizer::EndpointRefPlans endpoint_ref_plans;
    /// Extraction-owned split of PE columns into pre-LIMIT and deferred sets.
    optimizer::SplitPEPlans split_pe_plans;
    /// Per-Project output carrier slot (Q2), parallel to `items`, produced by
    /// lowering::lowerAliasPassthrough. A forwarded graph variable's output
    /// column is labelled with the slot its (rewritten) expression produces
    /// (PE object column, else canonical source column) so downstream refs,
    /// which are promoted to that same slot, resolve. Derived items are
    /// labelled with their user identity (`ProjectItem::slot`). Lowering state,
    /// never written into the logical tree.
    optimizer::ProjectionCarriers projection_carriers;
    /// optimizer/analysis-decided Expand strategies. Lowering forwards them; it
    /// must not infer strategy from the lowered operator tree.
    optimizer::ExpandStrategy expand_strategy;
    /// P9a: TopN -> producer dynamic boundary pairs (optimizer/analysis
    /// decision). Keyed by materialized node identity; lowering checks the
    /// producer kind before wiring the state.
    struct TopNBoundaryBinding {
        std::shared_ptr<TopNBoundaryState> state;
        optimizer::TopKBoundaryProducerKind producer_kind = optimizer::TopKBoundaryProducerKind::Expand;
    };
    std::unordered_map<const binder::BoundLogicalOperator*, TopNBoundaryBinding> topn_boundary_by_sort;
    std::unordered_map<const binder::BoundLogicalOperator*, TopNBoundaryBinding> topn_boundary_by_producer;
    /// optimizer/analysis-derived column representation (topology ref vs
    /// constructed object). Lowering uses it for Project/Aggregate output
    /// types instead of inspecting already-planned children.
    optimizer::SlotRepresentationMap slot_representations;
    /// Maps variable name → globally-unique SlotId. Seeded from the binder's
    /// symbol table; every user SlotId already exists before planning.
    optimizer::NameSlotMap var_slots;
    /// Binder's user-slot allocator high-water mark at the end of binding.
    /// Used by optimizer::auditUserSlots to prove no later layer invented a
    /// user SlotId. INVALID_SLOT_ID when the caller does not track it.
    binder::SlotId user_slot_high_water = binder::INVALID_SLOT_ID;
    /// Scope-aware binding records seeded from Binder::scoped_bindings.
    optimizer::ScopedSlotMap scoped_var_slots;
    /// Alias slot → canonical slot map. Built by collectAliasSlotMap.
    optimizer::AliasSlotMap alias_map;
    /// Slot allocator for ProjectionExtract-appended columns.
    binder::SlotAllocator slot_allocator;
    /// Built-in function catalog, used by dbms.functions() procedure rows.
    const function::FunctionRegistry* func_registry = nullptr;

    /// True when the statement contains no write operator (computed once at
    /// the start of planBound). Correlated sub-plan neighbour caches may only
    /// be enabled here: a read-only statement keeps one WT snapshot for its
    /// whole execution, so cached adjacency cannot go stale.
    bool read_only = false;

    /// Read-only resolver over (var_slots, alias_map). All read-only query
    /// paths should go through this; direct map access is reserved for the
    /// lowering writers that seed the maps.
    optimizer::SlotResolver resolver() const {
        return optimizer::SlotResolver(var_slots, alias_map, &scoped_var_slots);
    }
};

/// Result of planning an operator: the physical operator + its output schema + types
/// + logical slot layout (maps SlotId → physical column_index).
struct PlanOperatorResult {
    std::unique_ptr<PhysicalOperator> op;
    Schema output_schema;
    std::vector<binder::BoundType> output_types;
    TupleSlotLayout slot_layout;
};

/// Result of lowering one logical operator.
using PlanResult = std::variant<PlanOperatorResult, std::string>;

/// Sentinel returned by a per-family lowering function when the operator does
/// not belong to that family. This lets `planBoundOperator` live in its own
/// translation unit while the per-operator lowering code stays grouped by
/// family instead of forming one giant `std::visit`.
struct NotHandled {};
using FamilyResult = std::variant<PlanOperatorResult, std::string, NotHandled>;

/// Slots whose materialization is deferred past the current LIMIT/Filter
/// boundary. The sets are optimizer/extraction decisions (`split_pe_plans`);
/// lowering carries them explicitly while planning the boundary's child.
using DeferredSlotSet = std::unordered_set<binder::SlotId>;

/// Converts a BoundLogicalPlan into a tree of PhysicalOperator.
class PhysicalPlanner {
public:
    /// Plan from a BoundLogicalPlan (Binder output).
    std::variant<std::unique_ptr<PhysicalOperator>, std::string> planBound(binder::BoundLogicalPlan& bound_plan,
                                                                           IAsyncGraphDataStore& store,
                                                                           IAsyncGraphMetaStore& meta,
                                                                           PlanContext& ctx);

    /// Plan from a CBO-chosen physical plan (Phase 4). Materializes the
    /// ChosenPlan tree into a fresh BoundLogicalOperator tree and delegates
    /// to planBoundOperator. Honors the optimizer's tag selections where
    /// they matter; for most operators the source logical operator's variant
    /// type alone determines the physical op (1:1 mapping).
    ///
    /// Falls back to planBound when `chosen` is null.
    std::variant<std::unique_ptr<PhysicalOperator>, std::string> planChosen(const optimizer::ChosenPlan& chosen,
                                                                            IAsyncGraphDataStore& store,
                                                                            IAsyncGraphMetaStore& meta,
                                                                            PlanContext& ctx);

private:
    /// Lowers a rule-produced IndexJoin descriptor. Dynamic-key candidates become
    /// DynamicIndexJoinPhysicalOp: the source child is consumed exactly once,
    /// building the join payload and collecting distinct index keys in the same
    /// pass. The source is never re-executed and is a normal owned child.
    std::variant<PlanOperatorResult, std::string> planIndexJoin(binder::BoundIndexJoinOp& index_join,
                                                                IAsyncGraphDataStore& store, IAsyncGraphMetaStore& meta,
                                                                PlanContext& ctx, Schema input_schema,
                                                                const std::vector<binder::BoundType>& input_types,
                                                                const DeferredSlotSet* deferred);

    /// Lowers an optimizer-chosen IndexProbeJoin: plans the anchor child group
    /// verbatim, synthesizes the probe subtree from the descriptor
    /// (index range scan of the destination label + one edge step back to the
    /// join variable), and hash-joins the two on that variable. All decisions
    /// (anchor group, index, range, edge) come from the descriptor.
    std::variant<PlanOperatorResult, std::string>
    planIndexProbeJoin(binder::BoundIndexProbeJoinOp& probe_join, IAsyncGraphDataStore& store,
                       IAsyncGraphMetaStore& meta, PlanContext& ctx, Schema input_schema,
                       const std::vector<binder::BoundType>& input_types, const DeferredSlotSet* deferred);

    std::variant<PlanOperatorResult, std::string>
    planBoundOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store, IAsyncGraphMetaStore& meta,
                      PlanContext& ctx, Schema input_schema, const std::vector<binder::BoundType>& input_types,
                      const DeferredSlotSet* deferred);

    // Per-family lowering. Each definition visits only the operator types of
    // its family and returns NotHandled for every other alternative; the thin
    // dispatcher above tries the families in order. Keeping the branches in
    // separate translation units is why `planBoundOperator` itself stays small.
    FamilyResult planScanOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                  IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                  const std::vector<binder::BoundType>& input_types, const DeferredSlotSet* deferred);
    FamilyResult planExpandOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                    IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                    const std::vector<binder::BoundType>& input_types, const DeferredSlotSet* deferred);
    FamilyResult planJoinOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                  IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                  const std::vector<binder::BoundType>& input_types, const DeferredSlotSet* deferred);
    FamilyResult planProjectionOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                        IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                        const std::vector<binder::BoundType>& input_types,
                                        const DeferredSlotSet* deferred);
    FamilyResult planDmlOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                 IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                 const std::vector<binder::BoundType>& input_types, const DeferredSlotSet* deferred);
    FamilyResult planMiscOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                  IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                  const std::vector<binder::BoundType>& input_types, const DeferredSlotSet* deferred);
};

} // namespace compute
} // namespace eugraph
