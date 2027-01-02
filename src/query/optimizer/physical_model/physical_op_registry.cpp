#include "query/optimizer/framework/cost_model.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/logical_model/log_prop_deriver.hpp"
#include "query/optimizer/physical_model/physical_properties.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <unordered_set>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

/// Expand accesses the source adjacency once per input row (batched, but still
/// a WT search_near per distinct source).
constexpr double kExpandSourceAccessRowCost = 5.0;

bool cboTraceEnabled() {
    static const bool enabled = std::getenv(config::kEnvCboTrace) != nullptr;
    return enabled;
}

double inputCard(const std::vector<LogProp>& input_lps, size_t idx) {
    return idx < input_lps.size() ? input_lps[idx].cardinality : 0.0;
}

bool joinAllowsBuildSpill(const PhysicalExpr* phys) {
    if (phys == nullptr)
        return false;
    const auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&phys->source);
    return join != nullptr && *join != nullptr && (*join)->allow_build_spill;
}

bool payloadBuildLeft(const PhysicalExpr* phys) {
    if (phys == nullptr)
        return false;
    const auto* build = phys->payloadAs<HashBuildPayload>();
    return build != nullptr && build->build_left;
}

/// A LeftJoin's right child is re-executed once per left row when the right
/// subtree consumes outer values through a CorrelatedSource. The child cost is
/// the per-execution cost; CBO must pay it once per left row, not once total.
bool groupSubtreeHasCorrelatedSource(Memo& memo, GroupId gid, std::unordered_set<GroupId>& seen) {
    if (!seen.insert(gid).second)
        return false;
    Group& group = memo.getGroup(gid);
    for (ExprId eid : group.logical_exprs) {
        GroupExpr& candidate = memo.getExpr(eid);
        if (logicalOpDescriptorForOp(candidate.op).node_type == OptNodeType::CorrelatedSource)
            return true;
        for (GroupId child : candidate.child_groups) {
            if (groupSubtreeHasCorrelatedSource(memo, child, seen))
                return true;
        }
    }
    return false;
}

// ============================================================
// Reusable per-operator cost & child-adjustment callbacks
// ============================================================

Cost costGroupCardinality(const LogProp& group_lp, const std::vector<LogProp>& /*input_lps*/,
                          const PhysicalExpr* /*phys*/) {
    return Cost(group_lp.cardinality);
}

Cost costConstantOne(const LogProp& /*group_lp*/, const std::vector<LogProp>& /*input_lps*/,
                     const PhysicalExpr* /*phys*/) {
    return Cost(1.0);
}

Cost costInput0Cardinality(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps,
                           const PhysicalExpr* /*phys*/) {
    return Cost(inputCard(input_lps, 0));
}

Cost costSumInputs(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps, const PhysicalExpr* /*phys*/) {
    return Cost(inputCard(input_lps, 0) + inputCard(input_lps, 1));
}

Cost costProductInputs(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps,
                       const PhysicalExpr* /*phys*/) {
    return Cost(inputCard(input_lps, 0) * inputCard(input_lps, 1));
}

Cost costIndexScan(const LogProp& group_lp, const std::vector<LogProp>& /*input_lps*/, const PhysicalExpr* phys) {
    double selectivity = 1.0;
    if (phys != nullptr) {
        if (const auto* scan = std::get_if<binder::BoundLabelScanOp>(&phys->source); scan && scan->index_scan) {
            if (!scan->index_eq_values.empty())
                selectivity = LogPropDeriver::kIndexedSelectivity;
            else if (scan->index_lower || scan->index_upper)
                selectivity = LogPropDeriver::kIndexRangeSelectivity;
        }
    }
    return Cost(group_lp.cardinality * selectivity);
}

Cost costExpand(const LogProp& group_lp, const std::vector<LogProp>& input_lps, const PhysicalExpr* /*phys*/) {
    return Cost(group_lp.cardinality + inputCard(input_lps, 0) * kExpandSourceAccessRowCost);
}

Cost costHashJoin(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps, const PhysicalExpr* phys) {
    constexpr double kBuildMemoryPremium = 1.1;
    const bool build_left = payloadBuildLeft(phys);
    const double build = build_left ? inputCard(input_lps, 0) : inputCard(input_lps, 1);
    const double probe = build_left ? inputCard(input_lps, 1) : inputCard(input_lps, 0);
    if (build <= 0.0 || probe <= 0.0)
        return Cost::infinity();
    const size_t budget = joinBuildRowBudget();
    if (budget == 0)
        return Cost::infinity();
    if (build > static_cast<double>(budget) && !joinAllowsBuildSpill(phys))
        return Cost::infinity();
    return Cost(kBuildMemoryPremium * build + probe);
}

Cost costIndexProbeJoin(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps, const PhysicalExpr* phys) {
    constexpr double kBuildMemoryPremium = 1.1;
    const bool build_left = payloadBuildLeft(phys);
    const double build = build_left ? inputCard(input_lps, 0) : inputCard(input_lps, 1);
    const double probe = build_left ? inputCard(input_lps, 1) : inputCard(input_lps, 0);
    if (build <= 0.0 || probe <= 0.0)
        return Cost::infinity();
    if (build > static_cast<double>(joinBuildRowBudget()))
        return Cost::infinity();
    return Cost(kBuildMemoryPremium * build + probe);
}

Cost costCorrelatedVertexProbe(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps,
                               const PhysicalExpr* /*phys*/) {
    return Cost(inputCard(input_lps, 1) * 0.5 + inputCard(input_lps, 0));
}

Cost costSort(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps, const PhysicalExpr* phys) {
    if (phys != nullptr) {
        const auto* sp = phys->payloadAs<SortPayload>();
        if (sp != nullptr && sp->mode != SortStreamMode::Full)
            return Cost(0.0);
    }
    double n = inputCard(input_lps, 0);
    if (n <= 1.0)
        return Cost(1.0);
    return Cost(n * std::log2(n));
}

Cost costPathCount(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps, const PhysicalExpr* /*phys*/) {
    return Cost(inputCard(input_lps, 0) * 1.05);
}

Cost costIndexJoin(const LogProp& /*group_lp*/, const std::vector<LogProp>& input_lps, const PhysicalExpr* /*phys*/) {
    constexpr double kDynamicProbeSeekCost = 0.001;
    return Cost(inputCard(input_lps, 0) * kDynamicProbeSeekCost);
}

Cost adjustLeftJoinChildCost(const ChildCostAdjustContext& ctx, int child_index, Cost child_cost,
                             double /*child_output_card*/) {
    if (child_index != 1 || child_cost.isInfinity() || ctx.group_expr.child_groups.size() != 2)
        return child_cost;
    std::unordered_set<GroupId> seen;
    if (!groupSubtreeHasCorrelatedSource(ctx.memo, ctx.group_expr.child_groups[1], seen))
        return child_cost;
    const double left_rows = (!ctx.input_cards.empty() && ctx.input_cards[0] > 0.0)
                                 ? ctx.input_cards[0]
                                 : (ctx.input_lps.empty() ? 0.0 : ctx.input_lps[0].cardinality);
    if (left_rows > 1.0) {
        if (cboTraceEnabled())
            spdlog::info("[CBO] correlated LeftJoin re-executes right child: cost={:.1f} x left_rows={:.0f}",
                         child_cost.value(), left_rows);
        return Cost(child_cost.value() * left_rows);
    }
    return child_cost;
}

bool sortHasChildCostDiscount(const PhysicalExpr& phys) {
    const auto* sp = phys.payloadAs<SortPayload>();
    return sp != nullptr && sp->mode == SortStreamMode::PrefixStreaming;
}

Cost adjustSortChildCost(const ChildCostAdjustContext& ctx, int child_index, Cost child_cost,
                         double child_output_card) {
    if (child_index != 0 || child_cost.isInfinity() || child_output_card <= 0.0)
        return child_cost;
    const double capacity = PhysicalProperties::topNCapacity(ctx.phys);
    if (capacity <= 0.0)
        return child_cost;
    const double fraction = std::min(1.0, capacity / child_output_card);
    return Cost(child_cost.value() * fraction);
}

// ============================================================
// Compile-time exhaustive PhysicalOpTraits<PhysicalOpTag>
//
// Primary template is intentionally left undefined: adding a new
// PhysicalOpTag without specializing PhysicalOpTraits<Tag> fails to
// compile (mirrored from LogicalOpTraits<T> in logical_op_registry.cpp).
// ============================================================
template <PhysicalOpTag Tag> struct PhysicalOpTraits;

#define EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(TAG_NAME, COST_FN, HAS_DISCOUNT_FN, ADJUST_CHILD_FN, POST_EXTRACT_FN)         \
    template <> struct PhysicalOpTraits<PhysicalOpTag::TAG_NAME> {                                                     \
        static constexpr const char* kName = #TAG_NAME;                                                                \
        static constexpr auto kFindLocalCost = COST_FN;                                                                \
        static constexpr bool (*kHasChildCostDiscount)(const PhysicalExpr&) = HAS_DISCOUNT_FN;                         \
        static constexpr Cost (*kAdjustChildCost)(const ChildCostAdjustContext&, int, Cost, double) = ADJUST_CHILD_FN; \
        static constexpr void (*kPostExtract)(ChosenPlan&, const Memo&) = POST_EXTRACT_FN;                             \
    };

// Scans
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(NodeScan, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(LabelScan, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(IndexScan, &costIndexScan, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(EdgeIndexScan, &costGroupCardinality, nullptr, nullptr, nullptr)

// Leaf sources
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Singleton, &costConstantOne, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(CorrelatedSource, &costConstantOne, nullptr, nullptr, nullptr)

// Unary
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Filter, &costInput0Cardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Project, &costInput0Cardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Expand, &costExpand, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(VarLenExpand, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(MultiExpand, &costGroupCardinality, nullptr, nullptr, nullptr)

// Joins
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(NestedLoopJoin, &costProductInputs, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(CrossProduct, &costProductInputs, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(HashJoin, &costHashJoin, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(CorrelatedVertexProbe, &costCorrelatedVertexProbe, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(SemiJoin, &costSumInputs, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(ExistsProbe, &costInput0Cardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(LeftJoin, &costSumInputs, nullptr, &adjustLeftJoinChildCost, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Union, &costSumInputs, nullptr, nullptr, nullptr)

// Streaming
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Sort, &costSort, &sortHasChildCostDiscount, &adjustSortChildCost,
                                 &PhysicalProperties::applyPostExtractSortFallback)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Limit, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Skip, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Distinct, &costInput0Cardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Aggregate, &costInput0Cardinality, nullptr, nullptr, nullptr)

// Path / list / access path candidates
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(PathBuild, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(Unwind, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(PathCount, &costPathCount, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(IndexJoin, &costIndexJoin, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(PatternComprehensionApply, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(PatternComprehensionFork, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(IndexProbe, &costGroupCardinality, nullptr, nullptr, nullptr)
EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT(IndexProbeJoin, &costIndexProbeJoin, nullptr, nullptr, nullptr)

#undef EUGRAPH_DEFINE_PHYSICAL_OP_TRAIT

// Compile-time guard: fails with -Wswitch if any PhysicalOpTag enumerator is
// added past IndexProbeJoin without updating kPhysicalOpTagCount.
constexpr bool verifyPhysicalOpTagExhaustive(PhysicalOpTag tag) {
    switch (tag) {
    case PhysicalOpTag::NodeScan:
    case PhysicalOpTag::LabelScan:
    case PhysicalOpTag::IndexScan:
    case PhysicalOpTag::EdgeIndexScan:
    case PhysicalOpTag::Singleton:
    case PhysicalOpTag::CorrelatedSource:
    case PhysicalOpTag::Filter:
    case PhysicalOpTag::Project:
    case PhysicalOpTag::Expand:
    case PhysicalOpTag::VarLenExpand:
    case PhysicalOpTag::MultiExpand:
    case PhysicalOpTag::NestedLoopJoin:
    case PhysicalOpTag::CrossProduct:
    case PhysicalOpTag::HashJoin:
    case PhysicalOpTag::CorrelatedVertexProbe:
    case PhysicalOpTag::SemiJoin:
    case PhysicalOpTag::ExistsProbe:
    case PhysicalOpTag::LeftJoin:
    case PhysicalOpTag::Union:
    case PhysicalOpTag::Sort:
    case PhysicalOpTag::Limit:
    case PhysicalOpTag::Skip:
    case PhysicalOpTag::Distinct:
    case PhysicalOpTag::Aggregate:
    case PhysicalOpTag::PathBuild:
    case PhysicalOpTag::Unwind:
    case PhysicalOpTag::PathCount:
    case PhysicalOpTag::IndexJoin:
    case PhysicalOpTag::PatternComprehensionApply:
    case PhysicalOpTag::PatternComprehensionFork:
    case PhysicalOpTag::IndexProbe:
    case PhysicalOpTag::IndexProbeJoin:
        return static_cast<size_t>(tag) < kPhysicalOpTagCount;
    }
    return false;
}

template <size_t I> PhysicalOpDescriptor makeDescriptorForIndex() {
    constexpr PhysicalOpTag kTag = static_cast<PhysicalOpTag>(I);
    static_assert(verifyPhysicalOpTagExhaustive(kTag), "PhysicalOpTag index out of range");
    using Traits = PhysicalOpTraits<kTag>;
    PhysicalOpDescriptor desc;
    desc.tag = kTag;
    desc.name = Traits::kName;
    desc.find_local_cost = Traits::kFindLocalCost;
    desc.input_reqd_prop = &PhysicalProperties::inputReqdProp;
    desc.find_phys_prop = &PhysicalProperties::findPhysProp;
    desc.has_child_cost_discount = Traits::kHasChildCostDiscount;
    desc.adjust_child_cost = Traits::kAdjustChildCost;
    desc.post_extract = Traits::kPostExtract;
    return desc;
}

template <size_t... Is>
std::array<PhysicalOpDescriptor, sizeof...(Is)> makeDescriptorTable(std::index_sequence<Is...>) {
    return {makeDescriptorForIndex<Is>()...};
}

const std::array<PhysicalOpDescriptor, kPhysicalOpTagCount>& descriptorTable() {
    static const auto kTable = makeDescriptorTable(std::make_index_sequence<kPhysicalOpTagCount>{});
    return kTable;
}

const PhysicalOpDescriptor& unknownDescriptor() {
    static const PhysicalOpDescriptor kUnknown{};
    return kUnknown;
}

} // namespace

const PhysicalOpDescriptor& physicalOpDescriptor(PhysicalOpTag tag) {
    const size_t idx = static_cast<size_t>(tag);
    const auto& table = descriptorTable();
    return idx < table.size() ? table[idx] : unknownDescriptor();
}

std::span<const PhysicalOpDescriptor> allPhysicalOpDescriptors() {
    return descriptorTable();
}

const char* physicalOpTagName(PhysicalOpTag tag) {
    return physicalOpDescriptor(tag).name;
}

Cost findLocalCost(PhysicalOpTag tag, const LogProp& group_lp, const std::vector<LogProp>& input_lps,
                   const PhysicalExpr* phys) {
    const auto& desc = physicalOpDescriptor(tag);
    return desc.find_local_cost ? desc.find_local_cost(group_lp, input_lps, phys) : Cost(0.0);
}

size_t joinBuildRowBudget() {
    const char* env = std::getenv(config::kEnvHashJoinMaxBuildRows);
    if (env == nullptr || *env == '\0')
        return 1'000'000;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0')
        return 1'000'000;
    return static_cast<size_t>(parsed);
}

} // namespace optimizer
} // namespace eugraph
