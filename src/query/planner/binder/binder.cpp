#include "query/planner/binder.hpp"
#include "query/planner/binder/join_equality.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_call_op.hpp"

#include "query/planner/binder/bind_binary_op.hpp"
#include "query/planner/binder/bind_unary_op.hpp"

#include <spdlog/spdlog.h>

#include <functional>

namespace eugraph {
namespace binder {

// ==================== Public Expression Binding API ====================

namespace {

/// Extract BoundCallOp from plan root, supporting both direct CallOp and
/// CrossJoin(CallOp) wrapping (when CALL follows a prior clause without RETURN).
BoundCallOp* tryExtractCallOp(BoundLogicalOperator& op) {
    // Direct: BoundCallOp
    if (auto* call = std::get_if<std::unique_ptr<BoundCallOp>>(&op))
        return call->get();
    // CrossJoin wrapping: left=..., right=BoundCallOp
    if (auto* join = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&op)) {
        if (*join && (*join)->join_type == JoinType::Cross)
            return tryExtractCallOp((*join)->right);
    }
    return nullptr;
}

/// Clone the subset of AST expressions used in inline pattern property
/// filters (deferred binding above a cross join needs owned copies).
cypher::Expression cloneInlineExpr(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> cypher::Expression {
            using T = std::decay_t<decltype(ptr)>;
            using Elem = typename T::element_type;
            if constexpr (std::is_same_v<Elem, cypher::Literal>) {
                return std::make_unique<cypher::Literal>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::Parameter>) {
                return std::make_unique<cypher::Parameter>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                return std::make_unique<cypher::Variable>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                auto c = std::make_unique<cypher::PropertyAccess>();
                c->object = cloneInlineExpr(ptr->object);
                c->property = ptr->property;
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                auto c = std::make_unique<cypher::BinaryOp>();
                c->op = ptr->op;
                c->left = cloneInlineExpr(ptr->left);
                c->right = cloneInlineExpr(ptr->right);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                auto c = std::make_unique<cypher::UnaryOp>();
                c->op = ptr->op;
                c->operand = cloneInlineExpr(ptr->operand);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                auto c = std::make_unique<cypher::FunctionCall>();
                c->name = ptr->name;
                c->distinct = ptr->distinct;
                for (const auto& arg : ptr->args)
                    c->args.push_back(cloneInlineExpr(arg));
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                auto c = std::make_unique<cypher::ListExpr>();
                for (const auto& e : ptr->elements)
                    c->elements.push_back(cloneInlineExpr(e));
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                auto c = std::make_unique<cypher::MapExpr>();
                for (const auto& [k, v] : ptr->entries)
                    c->entries.emplace_back(k, cloneInlineExpr(v));
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                auto c = std::make_unique<cypher::SubscriptExpr>();
                c->list = cloneInlineExpr(ptr->list);
                c->index = cloneInlineExpr(ptr->index);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                auto c = std::make_unique<cypher::SliceExpr>();
                c->list = cloneInlineExpr(ptr->list);
                if (ptr->from)
                    c->from = cloneInlineExpr(*ptr->from);
                if (ptr->to)
                    c->to = cloneInlineExpr(*ptr->to);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                auto c = std::make_unique<cypher::ParenExpr>();
                c->inner = cloneInlineExpr(ptr->inner);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                auto c = std::make_unique<cypher::CaseExpr>();
                if (ptr->subject)
                    c->subject = cloneInlineExpr(*ptr->subject);
                for (const auto& [w, t] : ptr->when_thens)
                    c->when_thens.emplace_back(cloneInlineExpr(w), cloneInlineExpr(t));
                if (ptr->else_expr)
                    c->else_expr = cloneInlineExpr(*ptr->else_expr);
                return c;
            }
            return std::make_unique<cypher::Variable>("");
        },
        expr);
}

} // namespace

namespace {

cypher::PatternPart cloneExistsPatternPart(const cypher::PatternPart& pp) {
    cypher::PatternPart out;
    out.variable = pp.variable;
    out.element.node.variable = pp.element.node.variable;
    out.element.node.labels = pp.element.node.labels;
    if (pp.element.node.properties) {
        out.element.node.properties = cypher::PropertiesMap{};
        for (const auto& [k, v] : pp.element.node.properties->entries)
            out.element.node.properties->entries.emplace_back(k, cloneInlineExpr(v));
    }
    for (const auto& [rel_pat, node_pat] : pp.element.chain) {
        cypher::RelationshipPattern rel;
        rel.variable = rel_pat.variable;
        rel.rel_types = rel_pat.rel_types;
        rel.direction = rel_pat.direction;
        if (rel_pat.range)
            rel.range = std::make_pair(cloneInlineExpr(rel_pat.range->first), cloneInlineExpr(rel_pat.range->second));
        if (rel_pat.properties) {
            rel.properties = cypher::PropertiesMap{};
            for (const auto& [k, v] : rel_pat.properties->entries)
                rel.properties->entries.emplace_back(k, cloneInlineExpr(v));
        }
        cypher::NodePattern node;
        node.variable = node_pat.variable;
        node.labels = node_pat.labels;
        if (node_pat.properties) {
            node.properties = cypher::PropertiesMap{};
            for (const auto& [k, v] : node_pat.properties->entries)
                node.properties->entries.emplace_back(k, cloneInlineExpr(v));
        }
        out.element.chain.emplace_back(std::move(rel), std::move(node));
    }
    return out;
}

cypher::PatternComprehension existsToPatternComprehension(const cypher::ExistsExpr& ex) {
    cypher::PatternComprehension pc;
    for (const auto& pp : ex.patterns)
        pc.patterns.push_back(cloneExistsPatternPart(pp));
    if (ex.where_pred)
        pc.where_pred = cloneInlineExpr(*ex.where_pred);
    return pc;
}

void collectExistsExprs(const cypher::Expression& expr, std::vector<const cypher::ExistsExpr*>& out) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                out.push_back(ptr.get());
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                collectExistsExprs(ptr->left, out);
                collectExistsExprs(ptr->right, out);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                collectExistsExprs(ptr->operand, out);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    collectExistsExprs(arg, out);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                collectExistsExprs(ptr->object, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                collectExistsExprs(ptr->inner, out);
            }
        },
        expr);
}

} // namespace

BoundExpression Binder::makeEqualityExpr(const BoundColumnRef& left, const BoundColumnRef& right) {
    auto isGraphEntity = [](BoundTypeKind kind) {
        return kind == BoundTypeKind::VERTEX || kind == BoundTypeKind::EDGE || kind == BoundTypeKind::PATH ||
               kind == BoundTypeKind::VERTEX_REF || kind == BoundTypeKind::EDGE_KEY ||
               kind == BoundTypeKind::PATH_TOPOLOGY;
    };

    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::EQ;
    bin->result_type = BoundType::Bool();

    if (isGraphEntity(left.type.kind) || isGraphEntity(right.type.kind)) {
        auto wrapId = [&](const BoundColumnRef& ref) -> BoundExpression {
            const function::FunctionDef* def = func_registry_.lookup("id", {ref.type});
            if (!def) {
                spdlog::warn("[binder] no id() overload for type {}; falling back to direct equality",
                             ref.type.toString());
                return BoundExpression(ref);
            }
            auto call = std::make_unique<BoundFunctionCall>();
            call->func_def = def;
            call->args.push_back(ref);
            call->return_type = BoundType::Int64();
            return BoundExpression(std::move(call));
        };
        bin->left = wrapId(left);
        bin->right = wrapId(right);
        bin->fallback_fn =
            resolveBinaryFallbackFn(cypher::BinaryOperator::EQ, BoundTypeKind::INT64, BoundTypeKind::INT64);
    } else {
        bin->left = BoundExpression(left);
        bin->right = BoundExpression(right);
        bin->fallback_fn = resolveBinaryFallbackFn(cypher::BinaryOperator::EQ, left.type.kind, right.type.kind);
    }
    return BoundExpression(std::move(bin));
}

const cypher::PatternComprehension* Binder::internProjectionExistsPattern(const cypher::ExistsExpr& ex) {
    auto it = projection_exists_patterns_.find(&ex);
    if (it != projection_exists_patterns_.end())
        return it->second;

    auto pc = std::make_unique<cypher::PatternComprehension>();
    if (ex.full_query) {
        // Projection EXISTS only needs row existence.  The common
        // `EXISTS { MATCH <pattern> [WHERE ...] RETURN ... }` shape is
        // equivalent to a pattern comprehension used as a boolean list;
        // more complex forms (WITH, aggregation, multiple non-MATCH clauses)
        // still fall back to an explicit binder error.
        for (const auto& clause : ex.full_query->clauses) {
            if (const auto* mc = std::get_if<std::unique_ptr<cypher::MatchClause>>(&clause)) {
                for (const auto& pp : (*mc)->patterns)
                    pc->patterns.push_back(cloneExistsPatternPart(pp));
                if ((*mc)->where_pred) {
                    if (pc->where_pred) {
                        auto both = std::make_unique<cypher::BinaryOp>();
                        both->op = cypher::BinaryOperator::AND;
                        both->left = std::move(*pc->where_pred);
                        both->right = cloneInlineExpr(*(*mc)->where_pred);
                        pc->where_pred = cypher::Expression(std::move(both));
                    } else {
                        pc->where_pred = cloneInlineExpr(*(*mc)->where_pred);
                    }
                }
            } else if (std::holds_alternative<std::unique_ptr<cypher::ReturnClause>>(clause)) {
                // The returned value is irrelevant to EXISTS.
            } else {
                return nullptr;
            }
        }
        if (pc->patterns.empty())
            return nullptr;
        // A pattern comprehension needs a projection to produce list elements.
        // The value is irrelevant; only the list length is used for EXISTS.
        pc->projection = std::make_unique<cypher::Literal>(cypher::Literal{true});
    } else {
        for (const auto& pp : ex.patterns)
            pc->patterns.push_back(cloneExistsPatternPart(pp));
        if (ex.where_pred)
            pc->where_pred = cloneInlineExpr(*ex.where_pred);
    }
    const cypher::PatternComprehension* raw = pc.get();
    projection_exists_patterns_[&ex] = raw;
    projection_exists_storage_.push_back(std::move(pc));
    return raw;
}

std::optional<BoundExpression> Binder::makePatternExistsExpression(SlotId slot, const std::string& name,
                                                                   const BoundType& pattern_type) const {
    if (slot == INVALID_SLOT_ID)
        return std::nullopt;

    BoundType list_type = pattern_type;
    if (list_type.kind != BoundTypeKind::LIST)
        list_type = BoundType::List(BoundType::Any());

    const function::FunctionDef* size_def = func_registry_.lookup("size", {list_type});
    if (!size_def)
        size_def = func_registry_.lookup("size", {BoundType::Any()});
    if (!size_def)
        return std::nullopt;

    auto size_call = std::make_unique<BoundFunctionCall>();
    size_call->func_def = size_def;
    size_call->args.push_back(BoundExpression(BoundColumnRef{0, list_type, name, slot}));
    size_call->return_type = BoundType::Int64();

    auto gt = std::make_unique<BoundBinaryOp>();
    gt->op = cypher::BinaryOperator::GT;
    gt->left = BoundExpression(std::move(size_call));
    gt->right = BoundExpression(BoundLiteral(int64_t{0}));
    gt->result_type = BoundType::Bool();
    gt->fallback_fn = resolveBinaryFallbackFn(cypher::BinaryOperator::GT, BoundTypeKind::INT64, BoundTypeKind::INT64);
    return BoundExpression(std::move(gt));
}

std::optional<BoundExpression> Binder::makePatternExistsExpression(const BoundPatternComprehension& placeholder) const {
    return makePatternExistsExpression(placeholder.output_slot, placeholder.output_name, placeholder.result_type);
}

SlotId Binder::projectionSlotFor(const BoundExpression& expr, const std::string& alias) {
    // Same variable, same name -> same identity (RETURN n / WITH n / RETURN *).
    if (!alias.empty()) {
        if (const auto* ref = std::get_if<BoundColumnRef>(&expr);
            ref != nullptr && ref->slot_id != INVALID_SLOT_ID && ref->name == alias)
            return ref->slot_id;
        if (const auto* vref = std::get_if<BoundVariableRef>(&expr); vref != nullptr && vref->name == alias) {
            auto it = ctx_.symbols.find(alias);
            if (it != ctx_.symbols.end() && it->second.slot_id != INVALID_SLOT_ID)
                return it->second.slot_id;
        }
    }
    // New binding: a renamed forward (`n AS m`) or a derived value.
    return allocateNamedSlot(alias);
}

std::optional<BoundLogicalOperator> Binder::bindCrossWithEqualities(BoundLogicalOperator left,
                                                                    BoundLogicalOperator right,
                                                                    const BindContext::Snapshot& left_scope,
                                                                    const BindContext::Snapshot& right_scope) {
    auto category = [](BoundTypeKind kind) -> int {
        switch (kind) {
        case BoundTypeKind::VERTEX:
        case BoundTypeKind::VERTEX_REF:
            return 1;
        case BoundTypeKind::EDGE:
        case BoundTypeKind::EDGE_KEY:
            return 2;
        case BoundTypeKind::PATH:
        case BoundTypeKind::PATH_TOPOLOGY:
            return 3;
        default:
            return 0;
        }
    };

    std::vector<BoundExpression> equalities;
    for (const auto& [name, right_info] : right_scope.symbols) {
        auto left_it = left_scope.symbols.find(name);
        if (left_it == left_scope.symbols.end())
            continue;
        const ColumnInfo& left_info = left_it->second;

        int left_cat = category(left_info.type.kind);
        int right_cat = category(right_info.type.kind);
        if (left_cat != right_cat || (left_cat == 0 && left_info.type.kind != right_info.type.kind)) {
            if (right_cat == 3) {
                error("VariableAlreadyBound: variable '" + name + "' already defined as " + left_info.type.toString() +
                      " but used as path");
            } else {
                error("VariableTypeConflict: variable '" + name + "' already defined as " + left_info.type.toString() +
                      " but used as " + right_info.type.toString());
            }
            return std::nullopt;
        }

        BoundColumnRef left_ref{left_info.column_index, left_info.type, std::string(kJoinEqualityLeft) + name,
                                left_info.slot_id};
        BoundColumnRef right_ref{right_info.column_index, right_info.type, std::string(kJoinEqualityRight) + name,
                                 right_info.slot_id};
        equalities.push_back(makeEqualityExpr(left_ref, right_ref));
    }

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = std::move(left);
    join->right = std::move(right);

    BoundLogicalOperator result = std::move(join);
    if (equalities.empty())
        return result;

    BoundExpression predicate;
    if (equalities.size() == 1) {
        predicate = std::move(equalities.front());
    } else {
        BoundExpression acc = std::move(equalities.front());
        for (size_t i = 1; i < equalities.size(); ++i) {
            auto and_op = std::make_unique<BoundBinaryOp>();
            and_op->op = cypher::BinaryOperator::AND;
            and_op->left = std::move(acc);
            and_op->right = std::move(equalities[i]);
            and_op->result_type = BoundType::Bool();
            and_op->fallback_fn =
                resolveBinaryFallbackFn(cypher::BinaryOperator::AND, BoundTypeKind::BOOL, BoundTypeKind::BOOL);
            acc = BoundExpression(std::move(and_op));
        }
        predicate = std::move(acc);
    }

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = std::move(predicate);
    filter->child = std::move(result);
    return BoundLogicalOperator(std::move(filter));
}

void Binder::registerColumn(const std::string& name, BoundType type) {
    uint32_t idx = static_cast<uint32_t>(ctx_.symbols.size());
    ColumnInfo info;
    info.name = name;
    info.type = std::move(type);
    info.column_index = idx;
    ctx_.symbols[name] = std::move(info);
    ctx_.next_column_index = idx + 1;
}

bool Binder::registerPatternVariable(const std::string& name, BoundType type, bool as_path) {
    auto* existing = ctx_.lookup(name);
    if (!existing) {
        nextColumnIndex(); // allocate the next column index
        ctx_.symbols[name] = makeColumnInfo(name, std::move(type));
        return true;
    }

    if (isCompatibleForPatternUse(existing->type, type))
        return true;

    const char* error_code = as_path ? "VariableAlreadyBound" : "VariableTypeConflict";
    error(std::string(error_code) + ": variable '" + name + "' already defined as " + existing->type.toString() +
          " but used as " + type.toString());
    return false;
}

// ==================== Statement Binding ====================

std::optional<BoundStatement> Binder::bind(const cypher::Statement& stmt) {
    errors_.clear();
    ctx_ = BindContext{};
    union_var_slots_.clear();
    quantifier_pattern_lists_.clear();

    auto bound_result = std::visit(
        [this](const auto& ptr) -> std::optional<BoundStatement> {
            using T = std::decay_t<decltype(ptr)>;
            using Elem = typename T::element_type;

            if constexpr (std::is_same_v<Elem, cypher::RegularQuery>) {
                BoundStatement result;
                if (bindRegularQuery(*ptr, result))
                    return std::make_optional(std::move(result));
                return std::nullopt;
            } else if constexpr (std::is_same_v<Elem, cypher::ExplainStatement>) {
                if (ptr->query) {
                    BoundStatement result;
                    if (bindRegularQuery(*ptr->query, result))
                        return std::make_optional(std::move(result));
                }
                error("EXPLAIN with no query");
                return std::nullopt;
            } else if constexpr (std::is_same_v<Elem, cypher::StandaloneCall>) {
                spdlog::info("[Binder] StandaloneCall: procedure={}", ptr->procedure_name);
                BoundStatement result;
                cypher::CallClause call_clause;
                call_clause.procedure_name = std::move(ptr->procedure_name);
                call_clause.args = std::move(ptr->args);
                call_clause.yield_items = std::move(ptr->yield_items);
                call_clause.where_pred = std::move(ptr->where_pred);
                auto call_op = bindCall(call_clause, std::nullopt);
                if (!call_op)
                    return std::nullopt;
                result.plan.root = std::move(*call_op);
                if (!ctx_.return_columns.empty())
                    result.plan.output_schema = std::move(ctx_.return_columns);
                else {
                    auto bound_call = std::get_if<std::unique_ptr<BoundCallOp>>(&result.plan.root);
                    if (bound_call && *bound_call) {
                        for (size_t i = 0; i < (*bound_call)->output_names.size(); ++i)
                            result.plan.output_schema.push_back(
                                makeColumnInfo((*bound_call)->output_names[i], (*bound_call)->output_types[i]));
                    }
                }
                return std::make_optional(std::move(result));
            } else {
                error("Unsupported statement type");
                return std::nullopt;
            }
        },
        stmt);

    if (!bound_result.has_value())
        return std::nullopt;

    // Slot assignment is logical identity, not optimization: finalize all user
    // slots before returning the bound plan.
    ctx_.var_slots.clear();
    for (const auto& [name, info] : ctx_.symbols) {
        if (info.slot_id != INVALID_SLOT_ID)
            ctx_.var_slots.emplace(name, info.slot_id);
    }
    for (const auto& binding : ctx_.binding_order) {
        if (binding.slot != INVALID_SLOT_ID)
            ctx_.var_slots.emplace(binding.name, binding.slot);
    }
    // UNION branches were bound under a temporary context. Their ops carry
    // bind-time slot_ids, but name-based planning fallbacks (requirements,
    // PE slot resolution) still need the names in var_slots.
    for (const auto& [name, slot] : union_var_slots_)
        ctx_.var_slots.emplace(name, slot);
    // The final symbol table reflects the latest scope. Re-assert it over the
    // name map after allocation, which may have retained an earlier alias slot.
    for (const auto& [name, info] : ctx_.symbols) {
        if (info.slot_id != INVALID_SLOT_ID)
            ctx_.var_slots[name] = info.slot_id;
    }
    return bound_result;
}

bool Binder::bindRegularQuery(const cypher::RegularQuery& query, BoundStatement& result) {
    // Bind the first query
    BoundLogicalPlan first_plan;
    if (!bindSingleQuery(query.first, first_plan))
        return false;

    if (query.unions.empty()) {
        result.plan = std::move(first_plan);
        return true;
    }

    // All UNION clauses in a query must be consistently UNION or UNION ALL
    bool first_all = query.unions.front().first.all;
    for (const auto& [ucl, sq] : query.unions) {
        if (ucl.all != first_all) {
            error("InvalidClauseComposition: Cannot mix UNION and UNION ALL in the same query");
            return false;
        }
    }

    // Bind each UNION sub-query and chain them
    BoundLogicalOperator current = std::move(first_plan.root);
    std::vector<ColumnInfo> first_schema = std::move(first_plan.output_schema);

    // Each UNION sub-query is its own scope, but SlotId is the *global* variable
    // identity (`VariableId = SlotId`). A fresh BindContext starts its allocator
    // at 0, so `a` in the first branch and `b` in the second would both get slot
    // 1; the PE-plan table and the UNION's slot-keyed value layout then resolve
    // the second branch to the first branch's column (the value becomes null).
    // Continue the allocator across branches.
    SlotId next_slot = ctx_.slot_allocator.current();

    for (const auto& [ucl, sq] : query.unions) {
        // Create a fresh BindContext for each UNION sub-query, seeded with the
        // globally unique slot counter.
        BindContext union_ctx;
        union_ctx.slot_allocator.seed(next_slot);
        BindContext saved_ctx = std::move(ctx_);
        ctx_ = std::move(union_ctx);

        BoundLogicalPlan sub_plan;
        bool ok = bindSingleQuery(sq, sub_plan);
        next_slot = std::max(next_slot, ctx_.slot_allocator.current());
        for (const auto& [name, info] : ctx_.symbols) {
            if (info.slot_id != INVALID_SLOT_ID)
                union_var_slots_.emplace(name, info.slot_id);
        }
        for (const auto& binding : ctx_.binding_order) {
            if (binding.slot != INVALID_SLOT_ID)
                union_var_slots_.emplace(binding.name, binding.slot);
        }

        // Restore the original context (UNION sub-queries don't share scope).
        // Keep the global slot high-water mark across branches so auditUserSlots
        // sees branch-allocated user slots as binder-owned.
        ctx_ = std::move(saved_ctx);
        ctx_.slot_allocator.seed(next_slot);

        if (!ok)
            return false;

        if (sub_plan.output_schema.size() != first_schema.size()) {
            error(
                "DifferentColumnsInUnion: All sub queries in a UNION must have the same number of columns (expected " +
                std::to_string(first_schema.size()) + ", got " + std::to_string(sub_plan.output_schema.size()) + ")");
            return false;
        }
        for (size_t ci = 0; ci < first_schema.size(); ++ci) {
            if (sub_plan.output_schema[ci].name != first_schema[ci].name) {
                error(
                    "DifferentColumnsInUnion: All sub queries in a UNION must have the same column names (expected '" +
                    first_schema[ci].name + "', got '" + sub_plan.output_schema[ci].name + "')");
                return false;
            }
        }

        auto union_op = std::make_unique<BoundUnionOp>();
        union_op->all = ucl.all;
        union_op->left = std::move(current);
        union_op->right = std::move(sub_plan.root);
        current = BoundLogicalOperator(std::move(union_op));
    }

    result.plan.root = std::move(current);
    result.plan.output_schema = std::move(first_schema);
    return true;
}

bool Binder::bindSingleQuery(const cypher::SingleQuery& query, BoundLogicalPlan& plan) {
    bool first_clause = true;
    std::optional<BoundLogicalOperator> current;

    for (size_t ci = 0; ci < query.clauses.size(); ++ci) {
        const auto& clause = query.clauses[ci];
        std::optional<BoundLogicalOperator> op = std::visit(
            [this, &current, &first_clause](const auto& ptr) -> std::optional<BoundLogicalOperator> {
                using T = std::decay_t<decltype(ptr)>;
                using Elem = typename T::element_type;

                if constexpr (std::is_same_v<Elem, cypher::CreateClause> || std::is_same_v<Elem, cypher::MergeClause> ||
                              std::is_same_v<Elem, cypher::SetClause> || std::is_same_v<Elem, cypher::RemoveClause> ||
                              std::is_same_v<Elem, cypher::DeleteClause> ||
                              // FOREACH is an updating clause too: its body is
                              // updating-only, so the statement writes.
                              std::is_same_v<Elem, cypher::ForeachClause>) {
                    ctx_.has_mutation = true;
                }

                if constexpr (std::is_same_v<Elem, cypher::MatchClause>) {
                    if (!first_clause && !current) {
                        error("Cannot have MATCH without preceding context");
                        return std::nullopt;
                    }

                    // OPTIONAL MATCH: create a LeftJoin
                    if (ptr->optional) {
                        if (!current) {
                            current = BoundSingletonOp{};
                        }
                        auto result = bindOptionalMatch(*ptr, std::move(*current));
                        first_clause = false;
                        return result;
                    }

                    // Check if this MATCH needs CrossProduct: preceding context exists
                    // but the start variable is not in scope (independent scan after WITH).
                    bool needs_cross = false;
                    if (current.has_value() && !ptr->patterns.empty()) {
                        const auto& node = ptr->patterns[0].element.node;
                        if (!node.variable || !ctx_.lookup(*node.variable)) {
                            needs_cross = true;
                        }
                    }

                    if (needs_cross) {
                        auto left = std::move(*current);
                        BindContext::Snapshot left_scope = ctx_.save();

                        // Preserve scalar bindings for inline pattern property
                        // expressions (e.g. MATCH (n {x: outer})); graph-typed
                        // variables stay fresh and join via equalities. Names
                        // that occur in the pattern graph are excluded so the
                        // pattern binder still allocates fresh right slots.
                        std::unordered_set<std::string> pattern_vars;
                        for (const auto& pp : ptr->patterns) {
                            const auto& el = pp.element;
                            if (el.node.variable)
                                pattern_vars.insert(*el.node.variable);
                            for (const auto& [rel_pat, node_pat] : el.chain) {
                                if (rel_pat.variable)
                                    pattern_vars.insert(*rel_pat.variable);
                                if (node_pat.variable)
                                    pattern_vars.insert(*node_pat.variable);
                            }
                        }
                        auto is_scalar_for_inline = [&](const BoundType& type) {
                            if (isSemanticGraphKind(type.kind) || isTopologyKind(type.kind))
                                return false;
                            if (type.kind == BoundTypeKind::LIST && type.element_type &&
                                (isSemanticGraphKind(type.element_type->kind) ||
                                 isTopologyKind(type.element_type->kind)))
                                return false;
                            return true;
                        };
                        std::vector<std::pair<std::string, ColumnInfo>> outer_scalars;
                        for (const auto& [name, info] : ctx_.symbols) {
                            if (pattern_vars.count(name) == 0 && is_scalar_for_inline(info.type))
                                outer_scalars.emplace_back(name, info);
                        }

                        ctx_.beginSubScope();
                        for (const auto& [name, info] : outer_scalars)
                            ctx_.symbols[name] = info;
                        auto right = bindMatch(*ptr, std::nullopt, /*skip_where=*/true, /*defer_inline_filters=*/true);
                        if (!right)
                            return std::nullopt;

                        auto apply_prop_filters =
                            [&](const std::string& var, const cypher::PropertiesMap& props,
                                BoundLogicalOperator child) -> std::optional<BoundLogicalOperator> {
                            for (const auto& [prop_name, prop_expr] : props.entries) {
                                auto var_expr = std::make_unique<cypher::Variable>();
                                var_expr->name = var;
                                auto prop_access = std::make_unique<cypher::PropertyAccess>();
                                prop_access->object = std::move(var_expr);
                                prop_access->property = prop_name;

                                auto eq = std::make_unique<cypher::BinaryOp>();
                                eq->op = cypher::BinaryOperator::EQ;
                                eq->left = std::move(prop_access);
                                eq->right = cloneInlineExpr(prop_expr);

                                auto filter_pred = bindExpression(cypher::Expression(std::move(eq)));
                                if (!filter_pred)
                                    return std::nullopt;
                                BoundFilterOp filter;
                                filter.predicate = std::move(*filter_pred);
                                filter.child = std::move(child);
                                child = std::make_unique<BoundFilterOp>(std::move(filter));
                            }
                            return child;
                        };

                        auto resolve_start_var = [&](const cypher::NodePattern& node) -> std::optional<std::string> {
                            if (node.variable)
                                return *node.variable;
                            for (const auto& [name, info] : ctx_.symbols) {
                                if (info.column_index == 0 && info.type.kind == BoundTypeKind::VERTEX &&
                                    name.starts_with("__anon_")) {
                                    return name;
                                }
                            }
                            return std::nullopt;
                        };

                        // Literal / parameter-valued start filters do not need
                        // any column from the left side. Push them below the
                        // cross join so Filter(LabelScan) can be lowered to an
                        // IndexScan. Filters referencing outer variables must
                        // stay above the join.
                        std::vector<bool> start_props_pushed_down(ptr->patterns.size(), false);
                        for (size_t pi = 0; pi < ptr->patterns.size(); ++pi) {
                            const auto& node = ptr->patterns[pi].element.node;
                            if (!node.properties)
                                continue;
                            bool can_push_down = true;
                            for (const auto& [_, prop_expr] : node.properties->entries) {
                                if (!std::holds_alternative<std::unique_ptr<cypher::Literal>>(prop_expr) &&
                                    !std::holds_alternative<std::unique_ptr<cypher::Parameter>>(prop_expr)) {
                                    can_push_down = false;
                                    break;
                                }
                            }
                            if (!can_push_down)
                                continue;
                            auto start_var = resolve_start_var(node);
                            if (!start_var) {
                                error("Internal binder error: anonymous MATCH start node after WITH "
                                      "could not be resolved for inline property filters");
                                return std::nullopt;
                            }
                            auto filtered = apply_prop_filters(*start_var, *node.properties, std::move(*right));
                            if (!filtered)
                                return std::nullopt;
                            right = std::move(*filtered);
                            start_props_pushed_down[pi] = true;
                        }

                        BindContext::Snapshot right_scope = ctx_.save();
                        // Outer scalar symbols were visible only for inline
                        // property binding; they are not right-side outputs and
                        // must not produce cross equalities.
                        for (const auto& [name, info] : outer_scalars)
                            right_scope.symbols.erase(name);
                        ctx_.restore(left_scope);

                        // Merge right-only variables into the outer scope with
                        // a column offset. Same-named variables keep the left
                        // (outer) column as the canonical one.
                        for (const auto& [name, info] : right_scope.symbols) {
                            if (!ctx_.lookup(name)) {
                                ColumnInfo merged = info;
                                merged.column_index += left_scope.next_column_index;
                                ctx_.symbols[name] = std::move(merged);
                            }
                        }
                        ctx_.next_column_index = left_scope.next_column_index + right_scope.next_column_index;

                        auto joined =
                            bindCrossWithEqualities(std::move(left), std::move(*right), left_scope, right_scope);
                        if (!joined)
                            return std::nullopt;
                        BoundLogicalOperator result = std::move(*joined);

                        // Re-apply any remaining inline property filters above
                        // the cross join: outer-scalar references resolve
                        // against the left side and fresh pattern variables
                        // against the right.
                        for (size_t pi = 0; pi < ptr->patterns.size(); ++pi) {
                            const auto& el = ptr->patterns[pi].element;
                            if (el.node.properties && !start_props_pushed_down[pi]) {
                                std::string start_var;
                                if (el.node.variable) {
                                    start_var = *el.node.variable;
                                } else {
                                    // Anonymous start nodes are assigned __anon_N by
                                    // bindMatch in the isolated right scope. After the
                                    // cross join the right-side start column is column 0
                                    // in right_scope.
                                    for (const auto& [name, info] : right_scope.symbols) {
                                        if (info.column_index == 0 && info.type.kind == BoundTypeKind::VERTEX &&
                                            name.starts_with("__anon_")) {
                                            start_var = name;
                                            break;
                                        }
                                    }
                                    if (start_var.empty()) {
                                        error("Internal binder error: anonymous MATCH start node after WITH "
                                              "could not be resolved for inline property filters");
                                        return std::nullopt;
                                    }
                                }
                                auto next = apply_prop_filters(start_var, *el.node.properties, std::move(result));
                                if (!next)
                                    return std::nullopt;
                                result = std::move(*next);
                            }
                            for (const auto& [rel_pat, node_pat] : el.chain) {
                                if (rel_pat.properties && rel_pat.variable) {
                                    auto next =
                                        apply_prop_filters(*rel_pat.variable, *rel_pat.properties, std::move(result));
                                    if (!next)
                                        return std::nullopt;
                                    result = std::move(*next);
                                }
                                if (node_pat.properties) {
                                    if (!node_pat.variable) {
                                        error("Internal binder error: anonymous MATCH node with inline properties "
                                              "after WITH is not yet supported");
                                        return std::nullopt;
                                    }
                                    auto next =
                                        apply_prop_filters(*node_pat.variable, *node_pat.properties, std::move(result));
                                    if (!next)
                                        return std::nullopt;
                                    result = std::move(*next);
                                }
                            }
                        }

                        if (ptr->where_pred) {
                            auto where_op = bindWhere(*ptr->where_pred, std::move(result));
                            if (!where_op)
                                return std::nullopt;
                            result = std::move(*where_op);
                        }

                        first_clause = false;
                        return result;
                    }

                    auto match_op = bindMatch(*ptr, std::move(current));
                    first_clause = false;
                    return match_op;
                } else if constexpr (std::is_same_v<Elem, cypher::ReturnClause>) {
                    if (!current) {
                        current = BoundSingletonOp{};
                    }
                    return bindReturn(*ptr, std::move(*current));
                } else if constexpr (std::is_same_v<Elem, cypher::WithClause>) {
                    if (!current) {
                        // WITH as first clause: create a singleton source
                        current = BoundSingletonOp{};
                    }
                    return bindWith(*ptr, std::move(*current));
                } else if constexpr (std::is_same_v<Elem, cypher::CreateClause>) {
                    return bindCreate(*ptr, std::move(current));
                } else if constexpr (std::is_same_v<Elem, cypher::SetClause>) {
                    if (!current) {
                        error("SET without preceding clause");
                        return std::nullopt;
                    }
                    return bindSet(*ptr, std::move(*current));
                } else if constexpr (std::is_same_v<Elem, cypher::RemoveClause>) {
                    if (!current) {
                        error("REMOVE without preceding clause");
                        return std::nullopt;
                    }
                    return bindRemove(*ptr, std::move(*current));
                } else if constexpr (std::is_same_v<Elem, cypher::DeleteClause>) {
                    if (!current) {
                        error("DELETE without preceding clause");
                        return std::nullopt;
                    }
                    return bindDelete(*ptr, std::move(*current));
                } else if constexpr (std::is_same_v<Elem, cypher::UnwindClause>) {
                    return bindUnwind(*ptr, std::move(current));
                } else if constexpr (std::is_same_v<Elem, cypher::MergeClause>) {
                    return bindMerge(*ptr, std::move(current));
                } else if constexpr (std::is_same_v<Elem, cypher::ForeachClause>) {
                    return bindForeach(*ptr, std::move(current));
                } else if constexpr (std::is_same_v<Elem, cypher::CallClause>) {
                    return bindCall(*ptr, std::move(current));
                } else {
                    error("Clause type not yet supported in binder");
                    return std::nullopt;
                }
            },
            clause);

        if (errors_.empty()) {
            current = std::move(op);
        } else {
            break; // stop processing clauses after first binding error
        }
    }

    if (errors_.empty() && current) {
        plan.root = std::move(*current);

        if (!ctx_.return_columns.empty()) {
            plan.output_schema = std::move(ctx_.return_columns);
        } else if (auto* call_op = tryExtractCallOp(plan.root)) {
            // CALL clause without RETURN: use the procedure's output columns
            for (size_t i = 0; i < call_op->output_names.size(); ++i)
                plan.output_schema.push_back(makeColumnInfo(call_op->output_names[i], call_op->output_types[i]));
        } else {
            // No RETURN clause: wrap root in an empty BoundProjectOp → 0 output columns
            auto proj = std::make_unique<BoundProjectOp>();
            proj->child = std::move(plan.root);
            plan.root = std::move(proj);
        }
        return true;
    }
    return false;
}

std::optional<BoundLogicalOperator> Binder::bindWhere(const cypher::Expression& pred, BoundLogicalOperator child,
                                                      std::optional<BoundLogicalOperator> /*extra_filter_child*/) {
    // EXISTS disjunctions (E1 OR E2): every leaf must be an EXISTS term,
    // optionally wrapped in NOT. Anything else falls through to the
    // expression binder, which reports the existing UnexpectedSyntax error.
    std::vector<std::pair<const cypher::ExistsExpr*, bool>> or_terms;
    std::function<bool(const cypher::Expression&)> collectExistsOrTerms;
    collectExistsOrTerms = [&](const cypher::Expression& expr) -> bool {
        return std::visit(
            [&](const auto& ptr) -> bool {
                using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                    or_terms.emplace_back(ptr.get(), false);
                    return true;
                } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                    if (ptr->op != cypher::UnaryOperator::NOT)
                        return false;
                    bool found = false;
                    std::visit(
                        [&](const auto& inner) {
                            if constexpr (std::is_same_v<typename std::decay_t<decltype(inner)>::element_type,
                                                         cypher::ExistsExpr>) {
                                or_terms.emplace_back(inner.get(), true);
                                found = true;
                            }
                        },
                        ptr->operand);
                    return found;
                } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                    if (ptr->op != cypher::BinaryOperator::OR)
                        return false;
                    return collectExistsOrTerms(ptr->left) && collectExistsOrTerms(ptr->right);
                } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                    return collectExistsOrTerms(ptr->inner);
                }
                return false;
            },
            expr);
    };
    if (collectExistsOrTerms(pred) && or_terms.size() >= 2)
        return bindExistsOrAsSemiJoin(or_terms, std::move(child));

    // Check for EXISTS subqueries in the top-level AND chain.
    std::vector<std::pair<const cypher::ExistsExpr*, bool>> exists_list;
    collectExistsFromAnd(pred, exists_list);

    if (!exists_list.empty()) {
        // Wrap each EXISTS as a SemiJoin operator.
        auto current = std::move(child);
        for (auto& [ex, anti] : exists_list) {
            auto sj = bindExistsAsSemiJoin(*ex, std::move(current), anti);
            if (!sj) {
                return std::nullopt;
            }
            current = std::move(*sj);
        }

        // Bind remaining (non-EXISTS) WHERE conditions as a Filter above the SemiJoin chain.
        auto remaining = removeExistsFromWhere(pred);
        if (remaining) {
            if (!hoistQuantifierPatternPredicates(*remaining, current))
                return std::nullopt;
            auto bound_rem = bindExpression(*remaining);
            if (!bound_rem)
                return std::nullopt;
            auto filter = std::make_unique<BoundFilterOp>();
            filter->predicate = std::move(*bound_rem);
            filter->child = std::move(current);
            return filter;
        }
        return current;
    }

    // No EXISTS: original behavior, with one extension — bare pattern
    // predicates inside a mixed OR are hoisted as PatternComprehension list
    // columns and bind as size(list) > 0.
    if (!hoistQuantifierPatternPredicates(pred, child))
        return std::nullopt;
    {
        std::vector<const cypher::ExistsExpr*> exists_exprs;
        collectExistsExprs(pred, exists_exprs);
        for (const auto* ex : exists_exprs) {
            if (exists_as_list_.count(ex))
                continue;
            cypher::PatternComprehension pc = existsToPatternComprehension(*ex);
            std::vector<BoundPatternComprehensionApplyOp::Correlation> corr;
            SlotId out_slot = INVALID_SLOT_ID;
            std::string out_name;
            BoundType out_elem_type;
            auto apply = bindPatternComprehension(pc, std::move(child), corr, out_slot, out_name, out_elem_type);
            if (!apply)
                return std::nullopt;
            child = std::move(*apply);
            exists_as_list_[ex] = std::make_tuple(out_slot, out_name, BoundType::List(std::move(out_elem_type)));
        }
    }
    auto bound_pred = bindExpression(pred);
    if (!bound_pred)
        return std::nullopt;

    // WHERE predicate must be boolean. A bare node/edge variable like
    // `WHERE (n)` or `WHERE n` resolves to a vertex column and is not a
    // valid predicate — reject at compile time as InvalidArgumentType.
    if (auto* ref = std::get_if<BoundColumnRef>(&*bound_pred)) {
        if (ref->type.kind != BoundTypeKind::BOOL && ref->type.kind != BoundTypeKind::ANY) {
            error("InvalidArgumentType: bare node pattern is not a valid predicate");
            return std::nullopt;
        }
    }

    // Collect property requirements from WHERE predicate so that
    // scan operators fetch the properties needed for filter evaluation.
    // Without this, filters after cross-joins fail when no RETURN
    // clause triggers projection pushdown (e.g. MATCH+CREATE).
    {
        std::function<void(const BoundExpression&)> collectVars = [&](const BoundExpression& expr) {
            std::visit(
                [&](const auto& e) {
                    using T = std::decay_t<decltype(e)>;
                    if constexpr (std::is_same_v<T, BoundColumnRef>) {
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundBinaryOp>>) {
                        collectVars(e->left);
                        collectVars(e->right);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundUnaryOp>>) {
                        collectVars(e->operand);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundPropertyRef>>) {
                        // Binding a property access already registered precise
                        // per-(label, prop) requirements. Walking into its
                        // object here would add every property of every vertex
                        // label to the variable; applyProjectionPushdown then
                        // misattributes those label ids to an edge variable,
                        // materializing bogus edge property columns.
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundDynamicPropertyRef>>) {
                        // Dynamic refs rely on whole-vertex/edge construction
                        // via collectPlanRequirements, not on this pass.
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundLabelCast>>) {
                        collectVars(e->object);
                    }
                },
                expr);
        };
        collectVars(*bound_pred);
    }

    // Split top-level AND conjuncts into nested Filters when the WHERE is
    // applied directly above an Expand/VarLenExpand. This gives the optimizer
    // one predicate per Filter, so a variable-local predicate
    // (e.g. `message.creationDate >= t1`) can be pushed below a downstream
    // Expand even when another conjunct (e.g. `country IN [x, y]`)
    // references a variable introduced by that Expand.
    //
    // Do not split in front of a plain LabelScan: composite index selection
    // matches all indexed accessors on a single Filter, and splitting would
    // break the existing Filter(LabelScan) → IndexScan rewrite.
    std::function<bool(const BoundLogicalOperator&)> has_expand_below = [&](const BoundLogicalOperator& op) -> bool {
        return std::visit(
            [&](const auto& ptr) -> bool {
                using T = std::decay_t<decltype(ptr)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<BoundExpandOp>> ||
                              std::is_same_v<T, std::unique_ptr<BoundVarLenExpandOp>>) {
                    return ptr != nullptr;
                } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundFilterOp>> ||
                                     std::is_same_v<T, std::unique_ptr<BoundProjectOp>> ||
                                     std::is_same_v<T, std::unique_ptr<BoundDistinctOp>> ||
                                     std::is_same_v<T, std::unique_ptr<BoundSortOp>> ||
                                     std::is_same_v<T, std::unique_ptr<BoundSkipOp>> ||
                                     std::is_same_v<T, std::unique_ptr<BoundLimitOp>> ||
                                     std::is_same_v<T, std::unique_ptr<BoundPathBuildOp>>) {
                    return ptr && has_expand_below(ptr->child);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundBinaryJoinOp>>) {
                    return ptr && (has_expand_below(ptr->left) || has_expand_below(ptr->right));
                } else {
                    return false;
                }
            },
            op);
    };
    const bool split_conjuncts = has_expand_below(child);
    if (!split_conjuncts) {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(*bound_pred);
        filter->child = std::move(child);
        return filter;
    }

    std::vector<BoundExpression> conjuncts;
    std::function<void(BoundExpression)> collectConjuncts = [&](BoundExpression expr) {
        auto* and_op = std::get_if<std::unique_ptr<BoundBinaryOp>>(&expr);
        if (and_op && *and_op && (*and_op)->op == cypher::BinaryOperator::AND) {
            auto left = std::move((*and_op)->left);
            auto right = std::move((*and_op)->right);
            collectConjuncts(std::move(left));
            collectConjuncts(std::move(right));
            return;
        }
        conjuncts.push_back(std::move(expr));
    };
    collectConjuncts(std::move(*bound_pred));
    if (conjuncts.size() > 1) {
        // Do not split a conjunction that references the same variable set into
        // separate Filters. Range predicates such as
        // `$end > m.date AND m.date >= $start` must stay together so composite
        // index selection sees both bounds; physically splitting them made the
        // scan consume only one bound.
        auto referencedVars = [](const BoundExpression& expr) {
            std::set<std::string> vars;
            std::function<void(const BoundExpression&)> walk = [&](const BoundExpression& e) {
                std::visit(
                    [&](const auto& value) {
                        using T = std::decay_t<decltype(value)>;
                        if constexpr (std::is_same_v<T, BoundColumnRef> || std::is_same_v<T, BoundVariableRef>) {
                            vars.insert(value.name);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundBinaryOp>>) {
                            if (value) {
                                walk(value->left);
                                walk(value->right);
                            }
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundUnaryOp>>) {
                            if (value)
                                walk(value->operand);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundPropertyRef>>) {
                            if (value)
                                walk(value->object);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundDynamicPropertyRef>>) {
                            if (value)
                                walk(value->object);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundLabelCast>>) {
                            if (value)
                                walk(value->object);
                        }
                    },
                    e);
            };
            walk(expr);
            return vars;
        };
        auto referencedProperties = [](const BoundExpression& expr) {
            std::set<std::string> properties;
            std::function<void(const BoundExpression&)> walk = [&](const BoundExpression& e) {
                std::visit(
                    [&](const auto& value) {
                        using T = std::decay_t<decltype(value)>;
                        if constexpr (std::is_same_v<T, std::unique_ptr<BoundPropertyRef>>) {
                            if (value)
                                properties.insert(value->property_name);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundBinaryOp>>) {
                            if (value) {
                                walk(value->left);
                                walk(value->right);
                            }
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundUnaryOp>>) {
                            if (value)
                                walk(value->operand);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundDynamicPropertyRef>>) {
                            if (value)
                                walk(value->object);
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundLabelCast>>) {
                            if (value)
                                walk(value->object);
                        }
                    },
                    e);
            };
            walk(expr);
            return properties;
        };
        std::vector<BoundExpression> merged;
        for (auto& conjunct : conjuncts) {
            auto vars = referencedVars(conjunct);
            auto props = referencedProperties(conjunct);
            // Only keep same-variable AND same-property range conjuncts
            // together. Merging arbitrary same-variable predicates would undo
            // property-level pushdown.
            if (!merged.empty() && !vars.empty() && !props.empty() && referencedVars(merged.back()) == vars &&
                referencedProperties(merged.back()) == props) {
                auto lhs = std::move(merged.back());
                auto and_expr = std::make_unique<BoundBinaryOp>();
                and_expr->op = cypher::BinaryOperator::AND;
                and_expr->left = std::move(lhs);
                and_expr->right = std::move(conjunct);
                and_expr->result_type = BoundType::Bool();
                merged.back() = BoundExpression{std::move(and_expr)};
            } else {
                merged.push_back(std::move(conjunct));
            }
        }
        conjuncts = std::move(merged);
    }
    if (conjuncts.size() == 1) {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(conjuncts.front());
        filter->child = std::move(child);
        return filter;
    }

    BoundLogicalOperator current = std::move(child);
    for (auto& conjunct : conjuncts) {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(conjunct);
        filter->child = std::move(current);
        current = std::move(filter);
    }
    return current;
}

} // namespace binder
} // namespace eugraph
