#pragma once

#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace eugraph {
namespace optimizer {

/// True when `expr` is `nodes(path)` or a slice whose list is `nodes(path)`.
bool nodesPathVariable(const binder::BoundExpression& expr, std::string& path_var);

/// True when `expr` is a boolean quantifier over `nodes(path)` (optionally
/// sliced) whose `where` predicate only observes the loop vertex through
/// identity/property reads supported by the path-topology prefetch path.
bool safeNodesQuantifierPath(const binder::BoundExpression& expr, std::string& path_var);

/// Fact extracted from `Filter(ALL(v IN nodes(path)[1..-1]/nodes(path) WHERE ...))`
/// directly above a VLE. `predicate` is a private copy of the `where` expression;
/// it references the loop variable at `loop_column_index` and no other column.
struct VarlenPathNodeFilter {
    enum class Scope : uint8_t {
        AllNodes,
        IntermediateNodes,
    };

    std::shared_ptr<binder::BoundExpression> predicate;
    uint32_t loop_column_index = 0;
    Scope scope = Scope::AllNodes;
};

/// Read-only extraction of a pushable path-node predicate. Returns nullopt for
/// any shape that is not provably equivalent to evaluating the same `ALL`
/// during traversal.
std::optional<VarlenPathNodeFilter> extractVarlenPathNodeFilter(const binder::BoundFilterOp& filter,
                                                                const binder::BoundVarLenExpandOp& vle);

} // namespace optimizer
} // namespace eugraph
