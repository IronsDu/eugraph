#include "query/optimizer/analysis/requirement_collector.hpp"
#include "query/optimizer/framework/chosen_plan.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/optimizer/logical_model/log_prop_deriver.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/optimizer/logical_model/operator_eq.hpp"
#include "query/optimizer/logical_model/operator_hash.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

// ============================================================
// Compile-time exhaustive LogicalOpTraits<T>
//
// Primary template is intentionally undefined: adding a new alternative to
// binder::BoundLogicalOperator without adding its LogicalOpTraits<T>
// specialization fails to compile immediately, preventing silent fallbacks
// (Issue #293 / #456).
// ============================================================
template <typename AltT> struct LogicalOpTraits;

// Helper mixins for the 3 common structural shapes (leaf, unary `->child`,
// binary `->left`/`->right`). Special shapes (CreateNode, Foreach, IndexJoin,
// IndexProbeJoin, PatternComprehensionFork) specialize directly below.

template <typename AltT, OptNodeType Type> struct LeafOpTraits {
    static constexpr OptNodeType kNodeType = Type;
    static constexpr bool kRboEligible = true;

    static int childCount(const AltT&) {
        return 0;
    }
    static void extractChildren(AltT&, std::vector<LogicalOpPtr>&) {}
    static void attachChildren(AltT&, std::vector<LogicalOpPtr>) {}
};

template <typename OpT, OptNodeType Type> struct UnaryChildOpTraits {
    static constexpr OptNodeType kNodeType = Type;
    static constexpr bool kRboEligible = true;

    static int childCount(const std::unique_ptr<OpT>& val) {
        return val ? 1 : 0;
    }
    static void extractChildren(std::unique_ptr<OpT>& val, std::vector<LogicalOpPtr>& out) {
        if (!val)
            return;
        out.push_back(boxLogicalOp(std::move(val->child)));
        val->child = binder::BoundScanOp{};
    }
    static void attachChildren(std::unique_ptr<OpT>& val, std::vector<LogicalOpPtr> children) {
        if (!val || children.empty() || !children[0])
            return;
        val->child = std::move(*children[0]);
    }
};

template <typename OpT, OptNodeType Type> struct BinaryLeftRightOpTraits {
    static constexpr OptNodeType kNodeType = Type;
    static constexpr bool kRboEligible = true;

    static int childCount(const std::unique_ptr<OpT>& val) {
        return val ? 2 : 0;
    }
    static void extractChildren(std::unique_ptr<OpT>& val, std::vector<LogicalOpPtr>& out) {
        if (!val)
            return;
        out.push_back(boxLogicalOp(std::move(val->left)));
        val->left = binder::BoundScanOp{};
        out.push_back(boxLogicalOp(std::move(val->right)));
        val->right = binder::BoundScanOp{};
    }
    static void attachChildren(std::unique_ptr<OpT>& val, std::vector<LogicalOpPtr> children) {
        if (!val || children.size() < 2)
            return;
        if (children[0])
            val->left = std::move(*children[0]);
        if (children[1])
            val->right = std::move(*children[1]);
    }
};

// ---- Leaf operators ----
template <>
struct LogicalOpTraits<binder::BoundSingletonOp> : LeafOpTraits<binder::BoundSingletonOp, OptNodeType::Singleton> {};
template <>
struct LogicalOpTraits<binder::BoundCorrelatedSourceOp>
    : LeafOpTraits<binder::BoundCorrelatedSourceOp, OptNodeType::CorrelatedSource> {};
template <> struct LogicalOpTraits<binder::BoundScanOp> : LeafOpTraits<binder::BoundScanOp, OptNodeType::Scan> {};
template <>
struct LogicalOpTraits<binder::BoundLabelScanOp> : LeafOpTraits<binder::BoundLabelScanOp, OptNodeType::LabelScan> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundCallOp>>
    : LeafOpTraits<std::unique_ptr<binder::BoundCallOp>, OptNodeType::Call> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundIndexProbeOp>>
    : LeafOpTraits<std::unique_ptr<binder::BoundIndexProbeOp>, OptNodeType::IndexProbe> {};

// ---- Unary operators (`->child`) ----
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundExpandOp>>
    : UnaryChildOpTraits<binder::BoundExpandOp, OptNodeType::Expand> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundFilterOp>>
    : UnaryChildOpTraits<binder::BoundFilterOp, OptNodeType::Filter> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundProjectOp>>
    : UnaryChildOpTraits<binder::BoundProjectOp, OptNodeType::Project> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundAggregateOp>>
    : UnaryChildOpTraits<binder::BoundAggregateOp, OptNodeType::Aggregate> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundSortOp>>
    : UnaryChildOpTraits<binder::BoundSortOp, OptNodeType::Sort> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundSkipOp>>
    : UnaryChildOpTraits<binder::BoundSkipOp, OptNodeType::Skip> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundLimitOp>>
    : UnaryChildOpTraits<binder::BoundLimitOp, OptNodeType::Limit> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundDistinctOp>>
    : UnaryChildOpTraits<binder::BoundDistinctOp, OptNodeType::Distinct> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundCreateEdgeOp>>
    : UnaryChildOpTraits<binder::BoundCreateEdgeOp, OptNodeType::CreateEdge> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundSetOp>> : UnaryChildOpTraits<binder::BoundSetOp, OptNodeType::Set> {
};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundRemoveOp>>
    : UnaryChildOpTraits<binder::BoundRemoveOp, OptNodeType::Remove> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundDeleteOp>>
    : UnaryChildOpTraits<binder::BoundDeleteOp, OptNodeType::Delete> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundPathBuildOp>>
    : UnaryChildOpTraits<binder::BoundPathBuildOp, OptNodeType::PathBuild> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundVarLenExpandOp>>
    : UnaryChildOpTraits<binder::BoundVarLenExpandOp, OptNodeType::VarLenExpand> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundUnwindOp>>
    : UnaryChildOpTraits<binder::BoundUnwindOp, OptNodeType::Unwind> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundMergeOp>>
    : UnaryChildOpTraits<binder::BoundMergeOp, OptNodeType::Merge> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundPathCountOp>>
    : UnaryChildOpTraits<binder::BoundPathCountOp, OptNodeType::PathCount> {};

// ---- Binary operators (`->left` / `->right`) ----
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundBinaryJoinOp>>
    : BinaryLeftRightOpTraits<binder::BoundBinaryJoinOp, OptNodeType::BinaryJoin> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundLeftJoinOp>>
    : BinaryLeftRightOpTraits<binder::BoundLeftJoinOp, OptNodeType::LeftJoin> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundSemiJoinOp>>
    : BinaryLeftRightOpTraits<binder::BoundSemiJoinOp, OptNodeType::SemiJoin> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundUnionOp>>
    : BinaryLeftRightOpTraits<binder::BoundUnionOp, OptNodeType::Union> {};
template <>
struct LogicalOpTraits<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>
    : BinaryLeftRightOpTraits<binder::BoundPatternComprehensionApplyOp, OptNodeType::PatternComprehensionApply> {};

// ---- Special-shape operators ----

template <> struct LogicalOpTraits<std::unique_ptr<binder::BoundCreateNodeOp>> {
    static constexpr OptNodeType kNodeType = OptNodeType::CreateNode;
    static constexpr bool kRboEligible = true;

    static int childCount(const std::unique_ptr<binder::BoundCreateNodeOp>& val) {
        return (val && val->child.has_value()) ? 1 : 0;
    }
    static void extractChildren(std::unique_ptr<binder::BoundCreateNodeOp>& val, std::vector<LogicalOpPtr>& out) {
        if (!val || !val->child.has_value())
            return;
        out.push_back(boxLogicalOp(std::move(*val->child)));
        val->child = std::nullopt;
    }
    static void attachChildren(std::unique_ptr<binder::BoundCreateNodeOp>& val, std::vector<LogicalOpPtr> children) {
        if (!val || children.empty() || !children[0])
            return;
        val->child = std::move(*children[0]);
    }
};

template <> struct LogicalOpTraits<std::unique_ptr<binder::BoundForeachOp>> {
    static constexpr OptNodeType kNodeType = OptNodeType::Foreach;
    static constexpr bool kRboEligible = true;

    static int childCount(const std::unique_ptr<binder::BoundForeachOp>& val) {
        return val ? 2 : 0;
    }
    static void extractChildren(std::unique_ptr<binder::BoundForeachOp>& val, std::vector<LogicalOpPtr>& out) {
        if (!val)
            return;
        out.push_back(boxLogicalOp(std::move(val->child)));
        val->child = binder::BoundScanOp{};
        out.push_back(boxLogicalOp(std::move(val->body)));
        val->body = binder::BoundScanOp{};
    }
    static void attachChildren(std::unique_ptr<binder::BoundForeachOp>& val, std::vector<LogicalOpPtr> children) {
        if (!val || children.size() < 2)
            return;
        if (children[0])
            val->child = std::move(*children[0]);
        if (children[1])
            val->body = std::move(*children[1]);
    }
};

template <> struct LogicalOpTraits<std::unique_ptr<binder::BoundIndexJoinOp>> {
    static constexpr OptNodeType kNodeType = OptNodeType::IndexJoin;
    static constexpr bool kRboEligible = true;

    static int childCount(const std::unique_ptr<binder::BoundIndexJoinOp>& val) {
        return val ? 1 : 0;
    }
    static void extractChildren(std::unique_ptr<binder::BoundIndexJoinOp>& val, std::vector<LogicalOpPtr>& out) {
        if (!val)
            return;
        out.push_back(boxLogicalOp(std::move(val->left)));
        val->left = binder::BoundScanOp{};
    }
    static void attachChildren(std::unique_ptr<binder::BoundIndexJoinOp>& val, std::vector<LogicalOpPtr> children) {
        if (!val || children.empty() || !children[0])
            return;
        val->left = std::move(*children[0]);
    }
};

template <> struct LogicalOpTraits<std::unique_ptr<binder::BoundIndexProbeJoinOp>> {
    static constexpr OptNodeType kNodeType = OptNodeType::IndexProbeJoin;
    // CBO-only alternative: unresolved probes have no RBO lowering.
    static constexpr bool kRboEligible = false;

    static int childCount(const std::unique_ptr<binder::BoundIndexProbeJoinOp>& val) {
        return val ? static_cast<int>(binder::BoundIndexProbeJoinOp::kChildCount) : 0;
    }
    static void extractChildren(std::unique_ptr<binder::BoundIndexProbeJoinOp>& val, std::vector<LogicalOpPtr>& out) {
        if (!val)
            return;
        out.push_back(boxLogicalOp(std::move(val->anchor)));
        val->anchor = binder::BoundScanOp{};
        out.push_back(
            boxLogicalOp(binder::BoundLogicalOperator(std::make_unique<binder::BoundIndexProbeOp>(val->probe))));
    }
    static void attachChildren(std::unique_ptr<binder::BoundIndexProbeJoinOp>& val,
                               std::vector<LogicalOpPtr> children) {
        if (!val || children.size() < binder::BoundIndexProbeJoinOp::kChildCount)
            return;
        if (children[binder::BoundIndexProbeJoinOp::kAnchorChild])
            val->anchor = std::move(*children[binder::BoundIndexProbeJoinOp::kAnchorChild]);
        if (children[binder::BoundIndexProbeJoinOp::kProbeChild]) {
            if (auto* p = std::get_if<std::unique_ptr<binder::BoundIndexProbeOp>>(
                    children[binder::BoundIndexProbeJoinOp::kProbeChild].get());
                p && *p) {
                val->probe = **p;
            }
        }
    }
};

template <> struct LogicalOpTraits<std::unique_ptr<binder::BoundPatternComprehensionForkOp>> {
    static constexpr OptNodeType kNodeType = OptNodeType::PatternComprehensionFork;
    // CBO-only alternative: leaving it out of RBO keeps the binder plan intact.
    static constexpr bool kRboEligible = false;

    static int childCount(const std::unique_ptr<binder::BoundPatternComprehensionForkOp>& val) {
        return val ? static_cast<int>(binder::BoundPatternComprehensionForkOp::childCountFor(val->branchCount())) : 0;
    }
    static void extractChildren(std::unique_ptr<binder::BoundPatternComprehensionForkOp>& val,
                                std::vector<LogicalOpPtr>& out) {
        if (!val)
            return;
        out.push_back(boxLogicalOp(std::move(val->left)));
        val->left = binder::BoundScanOp{};
        out.push_back(boxLogicalOp(std::move(val->anchor)));
        val->anchor = binder::BoundScanOp{};
        for (auto& branch : val->branches) {
            out.push_back(boxLogicalOp(std::move(branch)));
            branch = binder::BoundScanOp{};
        }
    }
    static void attachChildren(std::unique_ptr<binder::BoundPatternComprehensionForkOp>& val,
                               std::vector<LogicalOpPtr> children) {
        if (!val || children.size() < 2)
            return;
        if (children[0])
            val->left = std::move(*children[0]);
        if (children[1])
            val->anchor = std::move(*children[1]);
        val->branches.resize(children.size() - 2);
        for (size_t i = 2; i < children.size(); ++i) {
            if (children[i])
                val->branches[i - 2] = std::move(*children[i]);
        }
    }
};

// ============================================================
// Descriptor table construction — auto-generated from BoundLogicalOperator
// ============================================================

template <size_t Index> LogicalOpDescriptor makeDescriptorForIndex() {
    using AltT = std::variant_alternative_t<Index, binder::BoundLogicalOperator>;
    using Traits = LogicalOpTraits<AltT>;

    LogicalOpDescriptor desc;
    desc.node_type = Traits::kNodeType;
    desc.rbo_eligible = Traits::kRboEligible;
    desc.child_count = [](const binder::BoundLogicalOperator& op) -> int {
        return Traits::childCount(std::get<Index>(op));
    };
    desc.extract_children = [](binder::BoundLogicalOperator& op, std::vector<LogicalOpPtr>& out) {
        Traits::extractChildren(std::get<Index>(op), out);
    };
    desc.attach_children = [](binder::BoundLogicalOperator& op, std::vector<LogicalOpPtr> children) {
        Traits::attachChildren(std::get<Index>(op), std::move(children));
    };
    desc.clone_payload = [](const binder::BoundLogicalOperator& op) -> LogicalOpPtr {
        return boxLogicalOp(cloneBoundLogicalOperator(op));
    };
    desc.clone_payload_into = [](const binder::BoundLogicalOperator& src, binder::BoundLogicalOperator& dst) {
        dst = cloneBoundLogicalOperator(src);
    };
    desc.equals_payload = [](const binder::BoundLogicalOperator& a, const binder::BoundLogicalOperator& b) -> bool {
        return equalBoundLogicalOperator(a, b);
    };
    desc.hash_payload = [](const binder::BoundLogicalOperator& op) -> uint64_t { return hashBoundLogicalOperator(op); };
    desc.derive_log_prop = [](const binder::BoundLogicalOperator& op, const std::vector<LogProp>& inputs,
                              const catalog::Catalog* catalog) -> LogProp {
        LogPropDeriver deriver(catalog);
        return deriver.derive(op, inputs);
    };
    desc.derive_candidate_cardinality = [](const binder::BoundLogicalOperator& op, const LogProp& group_lp,
                                           const std::vector<double>& input_cards,
                                           const catalog::Catalog* catalog) -> double {
        LogPropDeriver deriver(catalog);
        return deriver.deriveCandidateCardinality(op, group_lp, input_cards);
    };
    desc.collect_requirements = [](const binder::BoundLogicalOperator& op,
                                   const catalog::Catalog* catalog) -> VarRequirements {
        return collectOpRequirements(op, catalog);
    };
    return desc;
}

template <size_t... Is> std::array<LogicalOpDescriptor, sizeof...(Is)> makeDescriptorTable(std::index_sequence<Is...>) {
    return {makeDescriptorForIndex<Is>()...};
}

constexpr size_t kLogicalOpVariantCount = std::variant_size_v<binder::BoundLogicalOperator>;

const std::array<LogicalOpDescriptor, kLogicalOpVariantCount>& descriptorTable() {
    static const auto kTable = makeDescriptorTable(std::make_index_sequence<kLogicalOpVariantCount>{});
    return kTable;
}

const LogicalOpDescriptor& unknownDescriptor() {
    static const LogicalOpDescriptor kUnknown{};
    return kUnknown;
}

} // namespace

// ============================================================
// Public registry lookup & boxed operator lifecycle
// ============================================================

void LogicalOpDeleter::operator()(binder::BoundLogicalOperator* op) const noexcept {
    delete op;
}

LogicalOpPtr boxLogicalOp(binder::BoundLogicalOperator op) {
    return LogicalOpPtr(new binder::BoundLogicalOperator(std::move(op)));
}

const LogicalOpDescriptor& logicalOpDescriptorForIndex(size_t variant_index) {
    const auto& table = descriptorTable();
    if (variant_index >= table.size())
        return unknownDescriptor();
    return table[variant_index];
}

const LogicalOpDescriptor& logicalOpDescriptorForOp(const binder::BoundLogicalOperator& op) {
    return logicalOpDescriptorForIndex(op.index());
}

const LogicalOpDescriptor* logicalOpDescriptorForType(OptNodeType type) {
    if (type == OptNodeType::Unknown)
        return nullptr;
    const auto& table = descriptorTable();
    static const auto kByType = [&]() {
        std::array<const LogicalOpDescriptor*, static_cast<size_t>(OptNodeType::Unknown)> map{};
        for (const auto& desc : table) {
            const auto idx = static_cast<size_t>(desc.node_type);
            if (idx < map.size())
                map[idx] = &desc;
        }
        return map;
    }();
    const auto idx = static_cast<size_t>(type);
    return idx < kByType.size() ? kByType[idx] : nullptr;
}

std::unique_ptr<GroupExpr> makeLogicalGroupExpr(ExprId id, GroupId group_id, binder::BoundLogicalOperator& move_from,
                                                std::vector<GroupId> child_groups) {
    return std::make_unique<GroupExpr>(id, group_id, std::move(move_from), std::move(child_groups));
}

std::unique_ptr<GroupExpr> makeLogicalGroupExprFromBox(ExprId id, GroupId group_id, LogicalOpPtr op,
                                                       std::vector<GroupId> child_groups) {
    return std::make_unique<GroupExpr>(id, group_id, std::move(*op), std::move(child_groups));
}

// ============================================================
// Out-of-line special members for framework types that store
// BoundLogicalOperator by value — keeps framework/ free of
// concrete Bound*Op headers.
// ============================================================

GroupExpr::GroupExpr(ExprId id, GroupId group_id, binder::BoundLogicalOperator op, std::vector<GroupId> child_groups)
    : id(id), group_id(group_id), op(std::move(op)), child_groups(std::move(child_groups)) {}

GroupExpr::GroupExpr(ExprId id, GroupId group_id, std::unique_ptr<PhysicalExpr> phys, std::vector<GroupId> child_groups)
    : id(id), group_id(group_id), child_groups(std::move(child_groups)), is_physical_(true), phys_op_(std::move(phys)) {
}

GroupExpr::~GroupExpr() = default;

PhysicalExpr::PhysicalExpr() = default;
PhysicalExpr::~PhysicalExpr() = default;
PhysicalExpr::PhysicalExpr(PhysicalExpr&&) noexcept = default;
PhysicalExpr& PhysicalExpr::operator=(PhysicalExpr&&) noexcept = default;

ChosenPlan::ChosenPlan() = default;
ChosenPlan::~ChosenPlan() = default;
ChosenPlan::ChosenPlan(ChosenPlan&&) noexcept = default;
ChosenPlan& ChosenPlan::operator=(ChosenPlan&&) noexcept = default;

// ============================================================
// By-value Memo helpers backed by framework/'s boxed core
// ============================================================

binder::BoundLogicalOperator Memo::copyOut(GroupId root_gid) {
    LogicalOpPtr boxed = copyOutBoxed(root_gid);
    return std::move(*boxed);
}

binder::BoundLogicalOperator Memo::copyOut(GroupId root_gid, const PhysProp& prop) {
    LogicalOpPtr boxed = copyOutBoxed(root_gid, prop);
    return std::move(*boxed);
}

GroupExpr* Memo::createGroupWithExpr(binder::BoundLogicalOperator op, std::vector<GroupId> child_groups) {
    return createGroupWithExprBoxed(boxLogicalOp(std::move(op)), std::move(child_groups));
}

// ============================================================
// Free-function child helpers delegating to LogicalOpDescriptor
// ============================================================

int getChildCount(const binder::BoundLogicalOperator& op) {
    return logicalOpDescriptorForOp(op).child_count(op);
}

void setChild(binder::BoundLogicalOperator& op, binder::BoundLogicalOperator child) {
    const auto& desc = logicalOpDescriptorForOp(op);
    if (desc.child_count(op) > 1 && desc.node_type != OptNodeType::IndexProbeJoin)
        return;
    // Preserve historical setChild behavior: attaches single child on unary
    // operators (including BoundCreateNodeOp where childCount starts at 0) and
    // BoundIndexJoinOp / BoundIndexProbeJoinOp::anchor; leaf/binary ops ignore.
    if (desc.node_type == OptNodeType::IndexProbeJoin) {
        auto* pj = std::get_if<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(&op);
        if (pj && *pj)
            (*pj)->anchor = std::move(child);
        return;
    }
    std::vector<LogicalOpPtr> children;
    children.push_back(boxLogicalOp(std::move(child)));
    desc.attach_children(op, std::move(children));
}

} // namespace optimizer
} // namespace eugraph
