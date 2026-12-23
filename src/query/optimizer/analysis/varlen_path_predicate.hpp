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

/// Fact proving that a Filter conjunct over a VLE-hosted named path is a
/// tautology:
///
///   size(hoisted_list) = size(nodes(path))
///   hoisted_list = [p IN nodes(path)[1..-1] WHERE <existence pattern> | true]
///
/// The binder hoists a pattern predicate inside a boolean quantifier into a
/// correlated PatternComprehensionApply list comprehension. This fact is
/// produced only when the relationship pattern is a single fixed-length
/// unconstrained hop whose type is covered by the VLE's edge labels, and the
/// selected path nodes are guaranteed to be incident to a matching edge.
///
/// The returned pointer refers into `filter.predicate`; the rewrite removes
/// that top-level conjunct and then the Apply whose only consumer it was.
/// Callers must also verify (via PlanRefIndex) that the internal list column
/// has exactly one consumer; this function deliberately does not inspect the
/// rest of the plan.
struct VarlenPathPatternQuantifierTautology {
    /// The `size(list) = size(nodes(path))` top-level conjunct that is true.
    const binder::BoundExpression* tautological_conjunct = nullptr;
    /// Internal list column emitted by the PatternComprehensionApply.
    std::string list_column;
    binder::SlotId list_slot = binder::INVALID_SLOT_ID;
    std::string path_variable;
    binder::SlotId path_slot = binder::INVALID_SLOT_ID;
    /// `nodes(path)[1..-1]` rather than all of `nodes(path)`.
    bool intermediate_nodes = false;
};

/// Read-only proof for the binder-hoisted
/// `ALL(p IN nodes(path)[...] WHERE <existence pattern>)` shape directly above
/// a VLE. Returns nullopt for every shape not proven tautological.
std::optional<VarlenPathPatternQuantifierTautology>
proveVarlenPathPatternQuantifierTautology(const binder::BoundFilterOp& filter,
                                          const binder::BoundLogicalOperator& child);

} // namespace optimizer
} // namespace eugraph
