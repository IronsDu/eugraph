#pragma once

#include "query/optimizer/analysis/materialization_req.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/opt_node_type.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace eugraph {
namespace catalog {
class Catalog;
}

namespace optimizer {

using GroupId = uint32_t;
using ExprId = uint32_t;

class GroupExpr;

/// Out-of-line deleter for a boxed BoundLogicalOperator so framework/ translation
/// units never need complete definitions of concrete Bound*Op types.
struct LogicalOpDeleter {
    void operator()(binder::BoundLogicalOperator* op) const noexcept;
};

using LogicalOpPtr = std::unique_ptr<binder::BoundLogicalOperator, LogicalOpDeleter>;

/// Type-erased descriptor for one concrete BoundLogicalOperator alternative.
///
/// The Cascades search core (Memo, Group, GroupExpr, Task, OptRule) interacts
/// with logical operators exclusively through this descriptor table rather than
/// visiting concrete Bound*Op variants directly (Issue #293).
///
/// The table is built automatically at compile time in
/// `logical_model/logical_op_registry.cpp` from exhaustive `LogicalOpTraits<T>`
/// specializations; adding a new Bound*Op without specializing its trait is a
/// compile error.
struct LogicalOpDescriptor {
    OptNodeType node_type = OptNodeType::Unknown;
    /// Whether the RBO copyOut fallback may select this operator. CBO-only
    /// access-path/fork alternatives (IndexProbeJoin, PatternComprehensionFork)
    /// set this to false.
    bool rbo_eligible = true;

    int (*child_count)(const binder::BoundLogicalOperator& op) = nullptr;
    void (*extract_children)(binder::BoundLogicalOperator& op, std::vector<LogicalOpPtr>& out) = nullptr;
    void (*attach_children)(binder::BoundLogicalOperator& op, std::vector<LogicalOpPtr> children) = nullptr;

    LogicalOpPtr (*clone_payload)(const binder::BoundLogicalOperator& op) = nullptr;
    void (*clone_payload_into)(const binder::BoundLogicalOperator& src, binder::BoundLogicalOperator& dst) = nullptr;
    bool (*equals_payload)(const binder::BoundLogicalOperator& a, const binder::BoundLogicalOperator& b) = nullptr;
    uint64_t (*hash_payload)(const binder::BoundLogicalOperator& op) = nullptr;

    LogProp (*derive_log_prop)(const binder::BoundLogicalOperator& op, const std::vector<LogProp>& inputs,
                               const catalog::Catalog* catalog) = nullptr;
    double (*derive_candidate_cardinality)(const binder::BoundLogicalOperator& op, const LogProp& group_lp,
                                           const std::vector<double>& input_cards,
                                           const catalog::Catalog* catalog) = nullptr;
    VarRequirements (*collect_requirements)(const binder::BoundLogicalOperator& op,
                                            const catalog::Catalog* catalog) = nullptr;
};

/// Descriptor lookup by BoundLogicalOperator variant index (O(1)).
const LogicalOpDescriptor& logicalOpDescriptorForIndex(size_t variant_index);

/// Descriptor lookup for an operator instance (O(1)).
const LogicalOpDescriptor& logicalOpDescriptorForOp(const binder::BoundLogicalOperator& op);

/// Descriptor lookup by OptNodeType (O(1); nullptr for OptNodeType::Unknown).
const LogicalOpDescriptor* logicalOpDescriptorForType(OptNodeType type);

/// Construct a logical GroupExpr by moving from a BoundLogicalOperator without
/// requiring complete Bound*Op definitions in framework/ translation units.
std::unique_ptr<GroupExpr> makeLogicalGroupExpr(ExprId id, GroupId group_id, binder::BoundLogicalOperator& move_from,
                                                std::vector<GroupId> child_groups);

/// Construct a logical GroupExpr from a boxed LogicalOpPtr.
std::unique_ptr<GroupExpr> makeLogicalGroupExprFromBox(ExprId id, GroupId group_id, LogicalOpPtr op,
                                                       std::vector<GroupId> child_groups);

/// Box a BoundLogicalOperator into a LogicalOpPtr (implemented in logical_model/).
LogicalOpPtr boxLogicalOp(binder::BoundLogicalOperator op);

} // namespace optimizer
} // namespace eugraph
