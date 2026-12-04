#pragma once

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
#include "query/physical_plan/operator/pattern_comprehension_fork_physical_op.hpp"
#include "query/physical_plan/operator/projection_extract_physical_op.hpp"
#include "query/physical_plan/operator/property_value_convert.hpp"
#include "query/physical_plan/operator/semi_join_physical_op.hpp"
#include "query/physical_plan/operator/shortest_path_physical_op.hpp"
#include "query/physical_plan/operator/singleton_physical_op.hpp"
#include "query/physical_plan/operator/union_physical_op.hpp"
#include "query/physical_plan/operator/unwind_physical_op.hpp"
#include "query/physical_plan/operator/varlen_expand_physical_op.hpp"
#include "query/physical_plan/planner/physical_planner.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include <spdlog/spdlog.h>

#include <optional>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

namespace eugraph {
namespace compute {

/// Convert a planner result into a family result (joined families use the
/// same PlanResult variant as the recursive planner entry points).
inline FamilyResult asFamily(PlanResult result) {
    if (auto* plan = std::get_if<PlanOperatorResult>(&result))
        return std::move(*plan);
    return std::move(std::get<std::string>(result));
}

/// __anon__ label id used by scan/create lowering for label-less vertices.
inline LabelId resolveAnonLabelId(const PlanContext& ctx) {
    for (const auto& [lid, ldef] : ctx.label_defs) {
        if (ldef.name == kAnonLabelName)
            return lid;
    }
    return INVALID_LABEL_ID;
}

// Lowering helpers shared by the per-operator-family translation units. They
// stay in physical_planner.cpp for now; the declarations live here so the
// split lowering files can call them without re-deriving layout/name logic.

binder::BoundType propertyTypeToBoundType(PropertyType pt);
binder::SlotId userSlotForColumn(PlanContext& ctx, const std::string& name);
TupleSlotLayout makeSlotLayout(const Schema& output_schema, PlanContext& ctx);
/// Layout for a single-column operator that carries its binder SlotId
/// (Scan / LabelScan). Never resolves the column identity by name when the
/// binder slot is present.
TupleSlotLayout slotLayoutForVariable(binder::SlotId slot, const Schema& output_schema, PlanContext& ctx);
int resolveMutationColumn(PlanContext& ctx, const TupleSlotLayout& layout, binder::SlotId slot, const std::string& var);

PlanOperatorResult dispatchProjectionExtract(PlanOperatorResult&& child_result, IAsyncGraphDataStore& store,
                                             PlanContext& ctx, bool as_late_materialize,
                                             const DeferredSlotSet* deferred);

/// While planning a correlated sub-plan, dispatchProjectionExtract must see
/// only the PE columns that sub-plan actually consumes. Extraction produced
/// that scoped view (`SplitPEPlans::correlated_scopes`, keyed by the join
/// node); lowering only swaps it in for the duration of the sub-plan and
/// restores the outer view. It never decides which columns are in the scope.
class CorrelatedExtractionScope {
public:
    CorrelatedExtractionScope(PlanContext& ctx, const binder::BoundLogicalOperator& correlated_join) : ctx_(ctx) {
        auto it = ctx.split_pe_plans.correlated_scopes.find(&correlated_join);
        if (it == ctx.split_pe_plans.correlated_scopes.end())
            return;
        saved_ = std::move(ctx.extraction_info);
        ctx.extraction_info = it->second;
        active_ = true;
    }
    ~CorrelatedExtractionScope() {
        if (active_)
            ctx_.extraction_info = std::move(saved_);
    }
    CorrelatedExtractionScope(const CorrelatedExtractionScope&) = delete;
    CorrelatedExtractionScope& operator=(const CorrelatedExtractionScope&) = delete;

private:
    PlanContext& ctx_;
    optimizer::PEPlans saved_;
    bool active_ = false;
};
PlanOperatorResult materializeDeferred(PlanOperatorResult&& input, PlanContext& ctx,
                                       const std::unordered_set<binder::SlotId>& deferred, IAsyncGraphDataStore& store,
                                       bool as_late_materialize);
PlanOperatorResult materializeDeferredAfterLimit(PlanOperatorResult&& limit_result, PlanContext& ctx,
                                                 const std::unordered_set<binder::SlotId>& deferred,
                                                 IAsyncGraphDataStore& store);

binder::SlotId directRefSlot(const binder::BoundExpression& expr, const PlanContext& ctx);
PlanOperatorResult planProjectOperator(binder::BoundProjectOp& v, PlanOperatorResult&& child_result, PlanContext& ctx);
PlanOperatorResult wrapPathElementPropertyRead(PlanOperatorResult&& child_result, const std::string& path_variable,
                                               IAsyncGraphDataStore& store);

void remapLogicalOpColumnIndices(binder::BoundLogicalOperator& op, uint32_t offset);
void offsetAnonymousColumnRefs(binder::BoundExpression& expr, uint32_t offset);
PropertyType boundExprToPropertyType(const binder::BoundExpression& expr);

int findColumn(const Schema& schema, const std::string& name);
PlanOperatorResult extractChildResult(PlanOperatorResult&& cr);
PlanOperatorResult extractChildResult(std::variant<PlanOperatorResult, std::string>&& child_result);
void ensureSlotLayout(PlanOperatorResult& result, PlanContext& ctx);
std::unique_ptr<PhysicalOperator> finalizePlanResult(PlanOperatorResult&& result);

/// Lower a ChosenPlan into a fresh BoundLogicalOperator tree, folding the
/// optimizer's Enricher/PropertyExtract attributes into the descendant
/// scan/expand property lists (Phase E adapter until a runtime Enricher lands).
binder::BoundLogicalOperator materializeChosen(const optimizer::ChosenPlan& chosen, PlanContext& ctx);

std::variant<PlanOperatorResult, std::string> planHonoredHashJoin(const binder::BoundBinaryJoinOp& join,
                                                                  PlanOperatorResult& lr, PlanOperatorResult& rr,
                                                                  PlanContext& ctx, bool build_left);

} // namespace compute
} // namespace eugraph
