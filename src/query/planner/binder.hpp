#pragma once

#include "query/catalog/catalog.hpp"
#include "query/dataset/row.hpp"
#include "query/function/function_registry.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bind_context.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_pattern_comprehension.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace binder {

/// Result of binding a SKIP / LIMIT argument.
/// - is_constant: the value was a literal validated at compile time.
/// - otherwise runtime_expr holds a variable-free expression (parameter or
///   constant expression) validated for type/sign at runtime.
struct SkipLimitValue {
    bool is_constant = false;
    int64_t constant = 0;
    BoundExpression runtime_expr;
};

/// Check whether two BoundTypes are compatible when reusing a pattern variable.
/// Graph types (VERTEX, EDGE, PATH) are mutually exclusive.
/// Scalar types are compatible via implicit conversion.
/// NULL is compatible with everything (like implicitCastCost).
inline bool isCompatibleForPatternUse(const BoundType& existing, const BoundType& desired) {
    if (existing.kind == desired.kind)
        return true;
    // NULL and ANY are compatible with everything (like implicitCastCost)
    if (existing.kind == BoundTypeKind::NULL_TYPE || desired.kind == BoundTypeKind::NULL_TYPE ||
        existing.kind == BoundTypeKind::ANY || desired.kind == BoundTypeKind::ANY)
        return true;
    auto isGraph = [](BoundTypeKind k) {
        return k == BoundTypeKind::VERTEX || k == BoundTypeKind::EDGE || k == BoundTypeKind::PATH;
    };
    if (!isGraph(existing.kind) && !isGraph(desired.kind))
        return desired.implicitCastCost(existing) >= 0;
    return false;
}

/// Semantic analyzer: binds AST → BoundStatement with type resolution.
///
/// Responsibilities:
/// 1. Resolve all symbol references (variables, labels, properties, functions)
/// 2. Infer result types for every expression
/// 3. Type-check operations and report errors
/// 4. Collect property requirements for projection pushdown
/// 5. Produce a BoundLogicalPlan with typed output schema
class Binder {
public:
    Binder(const catalog::Catalog& catalog, const function::FunctionRegistry& func_registry,
           const std::unordered_map<std::string, Value>& params = {})
        : catalog_(catalog), func_registry_(func_registry), params_(params) {}

    /// Bind a top-level Cypher statement. Returns errors on failure.
    std::optional<BoundStatement> bind(const cypher::Statement& stmt);

    /// Accumulated binding errors.
    const std::vector<std::string>& errors() const {
        return errors_;
    }

    /// Bind a single expression to a BoundExpression.
    /// Requires the BindContext to be populated with the input schema columns
    /// (via registerColumn) before calling.
    std::optional<BoundExpression> bindExpression(const cypher::Expression& expr);

    /// Register an input schema column for expression variable resolution.
    void registerColumn(const std::string& name, BoundType type);

    /// Look up a variable in the current binding context. Returns nullptr if not found.
    const ColumnInfo* lookupVariable(const std::string& name) const {
        return ctx_.lookup(name);
    }

private:
    const catalog::Catalog& catalog_;
    const function::FunctionRegistry& func_registry_;
    const std::unordered_map<std::string, Value>& params_;
    BindContext ctx_;
    std::vector<std::string> errors_;
    /// Variables created by (prior) CREATE clauses within the same query.
    /// Used by validateCreatePattern to distinguish MATCH-bound variables
    /// (which cannot be re-created) from CREATE-created variables (which
    /// can be reused without labels/props by subsequent CREATEs).
    std::unordered_set<std::string> create_scope_vars_;
    /// UNION sub-queries bind in a fresh BindContext that is restored before
    /// `bind()` finalizes var_slots; collect their bindings here so every
    /// branch's variable names still resolve during later planning. First
    /// branch wins on name collisions (each branch's ops carry their own
    /// slot_id; this map is the name fallback, not the identity).
    std::unordered_map<std::string, SlotId> union_var_slots_;
    /// Owns synthetic PatternComprehension ASTs created for projection-context
    /// bare pattern expressions; keyed by the original ExistsExpr AST node.
    std::vector<std::unique_ptr<cypher::PatternComprehension>> projection_exists_storage_;
    std::unordered_map<const cypher::ExistsExpr*, const cypher::PatternComprehension*> projection_exists_patterns_;

public:
    bool isReducePcLowered(const cypher::PatternComprehension* pc) const {
        return reduce_pc_lists_.count(pc) != 0;
    }
    const BindContext& ctx() const {
        return ctx_;
    }
    BindContext& ctx() {
        return ctx_;
    }
    const catalog::Catalog& catalog() const {
        return catalog_;
    }
    uint32_t anon_id_ = 0;

    /// Alias substitutions for non-aggregating WITH ORDER BY binding.
    /// Maps projected alias name → original projection AST expression.
    /// When bindExpression encounters a Variable matching an alias, it
    /// re-binds the original expression against the input scope so ORDER BY
    /// sees the projected value even though Sort is placed before Project.
    std::unordered_map<std::string, const cypher::Expression*> order_by_alias_subs_;
    std::unordered_map<const cypher::ExistsExpr*, std::tuple<SlotId, std::string, BoundType>> exists_as_list_;

    /// A quantifier whose WHERE predicate is a pure pattern-boolean expression
    /// is lowered to a per-row filtered list column. bindExpression resolves
    /// the quantifier AST through this map into the matching size comparison.
    struct QuantifierPatternList {
        SlotId slot = INVALID_SLOT_ID;
        std::string name;
        BoundType list_type = BoundType::Any();
    };
    std::unordered_map<const void*, QuantifierPatternList> quantifier_pattern_lists_;

    /// Output columns of synthetic PatternComprehensions hoisted for bare
    /// pattern expressions in projections, keyed by the synthetic AST node.
    /// bindExpression consults this to turn an ExistsExpr placeholder into a
    /// boolean `size(list) > 0` during the normal bind walk.
    std::unordered_map<const cypher::PatternComprehension*, std::tuple<SlotId, std::string, BoundType>>
        projection_exists_outputs_;

    /// Projection-context interning for bare pattern expressions
    /// (`RETURN not((n)-->(m))`). The synthetic PatternComprehension AST is
    /// hoisted through the normal PCApply path; bindExpression resolves the
    /// original ExistsExpr* through this map into a boolean expression.
    const cypher::PatternComprehension* internProjectionExistsPattern(const cypher::ExistsExpr& ex);

    /// Build `size(list) > 0` from one hoisted pattern-comprehension output.
    std::optional<BoundExpression> makePatternExistsExpression(SlotId slot, const std::string& name,
                                                               const BoundType& list_type) const;

    /// Build `size(list) > 0` for a patched, as_boolean pattern placeholder.
    std::optional<BoundExpression> makePatternExistsExpression(const BoundPatternComprehension& placeholder) const;

    void error(const std::string& msg) {
        errors_.push_back(msg);
    }

    // ── Statement ──
    bool bindRegularQuery(const cypher::RegularQuery& query, BoundStatement& result);
    bool bindSingleQuery(const cypher::SingleQuery& query, BoundLogicalPlan& plan);

    // ── Clause binding ──
    std::optional<BoundLogicalOperator> bindMatch(const cypher::MatchClause& match,
                                                  std::optional<BoundLogicalOperator> parent = std::nullopt,
                                                  bool skip_where = false, bool defer_inline_filters = false);
    std::optional<BoundLogicalOperator> bindReturn(const cypher::ReturnClause& ret, BoundLogicalOperator child);
    std::optional<BoundLogicalOperator>
    bindWhere(const cypher::Expression& pred, BoundLogicalOperator child,
              std::optional<BoundLogicalOperator> extra_filter_child = std::nullopt);
    /// Hoist quantifiers whose WHERE is a pure pattern-boolean expression into
    /// filtered-list columns above `child`; bindExpression then rewrites those
    /// quantifiers to the corresponding size comparison.
    bool hoistQuantifierPatternPredicates(const cypher::Expression& pred, BoundLogicalOperator& child);
    std::optional<BoundLogicalOperator> bindWith(const cypher::WithClause& with_clause, BoundLogicalOperator child);
    std::optional<BoundLogicalOperator> bindCreate(const cypher::CreateClause& create,
                                                   std::optional<BoundLogicalOperator> child);
    std::optional<BoundLogicalOperator> bindSet(const cypher::SetClause& set, BoundLogicalOperator child);
    std::optional<BoundLogicalOperator> bindRemove(const cypher::RemoveClause& rem, BoundLogicalOperator child);
    std::optional<BoundLogicalOperator> bindDelete(const cypher::DeleteClause& del, BoundLogicalOperator child);
    std::optional<BoundLogicalOperator> bindUnwind(const cypher::UnwindClause& unwind,
                                                   std::optional<BoundLogicalOperator> child);
    std::optional<BoundLogicalOperator> bindMerge(const cypher::MergeClause& merge,
                                                  std::optional<BoundLogicalOperator> child);
    /// FOREACH (variable IN list | body...): binds the body into a correlated
    /// sub-plan rooted at a BoundCorrelatedSourceOp and wraps it in a
    /// BoundForeachOp. The element variable is scoped to the body.
    std::optional<BoundLogicalOperator> bindForeach(const cypher::ForeachClause& foreach_clause,
                                                    std::optional<BoundLogicalOperator> child);
    /// Bind one clause of a FOREACH body. The grammar restricts the body to
    /// updating clauses, so this forwards to the same bind* implementations the
    /// main clause chain uses (see bindSingleQuery); the body differs only in
    /// being rooted at the correlated source rather than at the previous clause.
    std::optional<BoundLogicalOperator> bindUpdatingClause(const cypher::Clause& clause,
                                                           std::optional<BoundLogicalOperator> current);
    std::optional<BoundLogicalOperator> bindCall(const cypher::CallClause& call,
                                                 std::optional<BoundLogicalOperator> current);

    // ── Expression binding helpers ──
    BoundType inferBinaryOpType(cypher::BinaryOperator op, const BoundType& left_type, const BoundType& right_type,
                                std::string& error_msg);
    BoundType inferUnaryOpType(cypher::UnaryOperator op, const BoundType& operand_type, std::string& error_msg);

    // ── Pattern binding ──
    bool bindNodePattern(const cypher::NodePattern& node, std::string& var_name, uint32_t& col_idx,
                         std::vector<LabelId>& label_ids, std::vector<uint16_t>& default_prop_ids,
                         bool skip_register = false);
    bool bindRelationshipPattern(const cypher::RelationshipPattern& rel, std::string& var_name, uint32_t& col_idx,
                                 std::vector<EdgeLabelId>& edge_label_ids, std::vector<uint16_t>& default_prop_ids);

    // ── OPTIONAL MATCH binding ──
    std::optional<BoundLogicalOperator> bindOptionalMatch(const cypher::MatchClause& match,
                                                          BoundLogicalOperator current);

    // ── EXISTS subquery binding ──
    /// Bind an EXISTS pattern as a SemiJoin operator. Returns the SemiJoin wrapping the given child.
    std::optional<BoundLogicalOperator> bindExistsAsSemiJoin(const cypher::ExistsExpr& exists,
                                                             BoundLogicalOperator child, bool anti = false);
    /// Bind the pattern inside an EXISTS subquery, producing a logical sub-plan.
    /// The sub-plan uses an independent column space; correlated variables are registered
    /// as columns 0, 1, ... in a BoundCorrelatedSourceOp leaf.
    std::optional<BoundLogicalOperator> bindExistsSubPlan(const cypher::ExistsExpr& exists,
                                                          std::vector<std::pair<uint32_t, uint32_t>>& correlation,
                                                          const std::vector<std::string>& preset_corr_vars = {},
                                                          const std::string& extra_corr_var = "",
                                                          SlotId extra_corr_slot = INVALID_SLOT_ID);
    /// Collect EXISTS expressions from the top-level AND chain of a WHERE predicate.
    /// Each entry is (ExistsExpr pointer, is_anti). is_anti=true means the EXISTS
    /// was wrapped in a NOT, i.e. NOT EXISTS { ... }.
    static void collectExistsFromAnd(const cypher::Expression& expr,
                                     std::vector<std::pair<const cypher::ExistsExpr*, bool>>& out);
    /// Remove EXISTS expressions (and their wrapping NOT, if any) from the top-level
    /// AND chain. Returns nullopt if the entire expression was EXISTS-related.
    static std::optional<cypher::Expression> removeExistsFromWhere(const cypher::Expression& expr);
    /// Bind `term0 OR term1 OR ...` where every term is EXISTS (optionally
    /// wrapped in NOT). Implemented as an outer AntiSemiJoin over a right
    /// sub-plan that first applies the inverted term filters to a correlated
    /// source: the right sub-plan produces a row only when every term is
    /// false, so the outer AntiSemiJoin keeps exactly the rows where at least
    /// one term is true.
    std::optional<BoundLogicalOperator>
    bindExistsOrAsSemiJoin(const std::vector<std::pair<const cypher::ExistsExpr*, bool>>& terms,
                           BoundLogicalOperator child);

    // ── Pattern comprehension binding ──
    /// Bind a PatternComprehension AST node as a BoundPatternComprehensionApplyOp
    /// wrapping the given left child. The output list column slot is allocated
    /// and returned via `out_slot` / `out_name` so the caller can rewrite the
    /// original placeholder to a BoundColumnRef pointing at it. `correlation`
    /// carries (outer_slot, sub_slot) pairs (same semantics as bindExistsSubPlan).
    /// `out_element_type` is the projection's element type; the full result type
    /// is LIST(out_element_type).
    std::optional<BoundLogicalOperator>
    bindPatternComprehension(const cypher::PatternComprehension& pc, BoundLogicalOperator child,
                             std::vector<BoundPatternComprehensionApplyOp::Correlation>& correlation, SlotId& out_slot,
                             std::string& out_name, BoundType& out_element_type,
                             const std::vector<std::string>& preset_corr_vars = {});
    /// Lower a top-level list comprehension whose projection / WHERE contains
    /// pattern comprehensions. The list comprehension is compiled into an
    /// outer PatternComprehensionApplyOp whose right sub-plan UNWINDs the
    /// iteration list, applies the inner pattern comprehensions per element,
    /// and collects the projection back into a single list. Returns false
    /// after recording a binder error.
    bool lowerListComprehensionWithPatternComprehension(const cypher::ListComprehension& lc,
                                                        BoundLogicalOperator& child, SlotId& out_slot,
                                                        std::string& out_name, BoundType& out_elem_type,
                                                        bool size_only_output = false);

    /// A pattern comprehension in a reduce body depends on the current list
    /// element, so it cannot be hoisted above the reduce. Precompute one list
    /// column per element with the same UNWIND + PCApply + collect machinery
    /// used by list comprehensions; bindExpression then rewrites the PC to
    /// `list[index]`.
    struct ReducePcList {
        SlotId slot = INVALID_SLOT_ID;
        std::string name;
        BoundType element_type = BoundType::Any();
    };
    bool lowerReducePatternComprehensions(BoundLogicalOperator& child,
                                          const std::vector<const cypher::Expression*>& exprs);
    bool lowerPatternComprehensionOverList(const cypher::ReduceExpr& reduce, const cypher::PatternComprehension& pc,
                                           BoundLogicalOperator& child, SlotId& out_slot, std::string& out_name,
                                           BoundType& out_element_type);
    std::unordered_map<const cypher::PatternComprehension*, ReducePcList> reduce_pc_lists_;
    uint32_t active_reduce_index_slot_ = 0;

    // ── Variable registration ──

    /// Register a pattern variable or check type compatibility with an existing binding.
    /// Pattern variables (nodes, relationships, paths) are exclusive:
    /// a variable cannot be both a VERTEX and an EDGE, for example.
    /// Scalar types (INT64, DOUBLE, STRING, etc.) are compatible among themselves
    /// (implicit conversion) but incompatible with graph types (VERTEX, EDGE, PATH).
    ///
    /// @param name    Variable name
    /// @param type    Expected type
    /// @param as_path If true, conflict is reported as VariableAlreadyBound
    ///                (for path assignment p = ...).
    ///                If false, conflict is reported as VariableTypeConflict
    ///                (for node/relationship positions).
    /// @return true if OK, false if type conflict (error already reported).
    bool registerPatternVariable(const std::string& name, BoundType type, bool as_path);

    // ── Helpers ──
    std::optional<SkipLimitValue> bindSkipLimit(const cypher::Expression& expr, const char* clause_name);
    /// Build a Filter(CrossProduct(left, right)) with explicit equality
    /// predicates for variables present in both scopes. The caller must have
    /// restored the outer scope and merged right-only variables before calling.
    std::optional<BoundLogicalOperator> bindCrossWithEqualities(BoundLogicalOperator left, BoundLogicalOperator right,
                                                                const BindContext::Snapshot& left_scope,
                                                                const BindContext::Snapshot& right_scope);
    /// Build `left = right`, comparing graph entities by id() when necessary.
    BoundExpression makeEqualityExpr(const BoundColumnRef& left, const BoundColumnRef& right);
    uint32_t nextColumnIndex() {
        return ctx_.next_column_index++;
    }
    /// Allocate the next globally-unique SlotId (survives sub-scope resets).
    SlotId nextSlotId() {
        return ctx_.slot_allocator.next();
    }
    /// Allocate a fresh SlotId for `name` and record it in the current scope.
    /// A new binding must never reuse an existing slot; carry-forward paths
    /// copy the existing ColumnInfo instead of calling this function.
    SlotId allocateNamedSlot(const std::string& name) {
        SlotId sid = nextSlotId();
        ctx_.registerBinding(name, sid);
        return sid;
    }
    /// SlotId of a projection output binding (RETURN / WITH item).
    ///
    /// An item whose alias renames the very variable it reads (`RETURN n`,
    /// `WITH n`, `RETURN *`) *is* that variable, so it keeps the variable's
    /// SlotId. Anything else (renamed forward `WITH n AS m`, derived value
    /// `n.name AS name`) introduces a new binding and gets its own id.
    /// This is the single place where a Project output identity is decided.
    SlotId projectionSlotFor(const BoundExpression& expr, const std::string& alias);
    /// Allocate both column_index and slot_id atomically.
    std::pair<uint32_t, SlotId> nextColumnSlot() {
        return {ctx_.next_column_index++, ctx_.slot_allocator.next()};
    }
    uint32_t nextAnonId() {
        return anon_id_++;
    }
    BoundType propertyTypeToBoundType(PropertyType pt);
    ColumnInfo makeColumnInfo(const std::string& name, BoundType type, std::vector<LabelId> source_labels = {},
                              std::optional<uint16_t> source_prop_id = std::nullopt, bool strong_typed = false);

    // ── Projection pushdown ──
};

} // namespace binder
} // namespace eugraph
