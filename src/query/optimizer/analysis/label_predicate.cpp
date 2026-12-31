#include "query/optimizer/analysis/label_predicate.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"

#include "query/catalog/catalog.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"

#include <algorithm>
#include <memory>

namespace eugraph {
namespace optimizer {

namespace {

void splitAndLeaves(const binder::BoundExpression& expr, std::vector<const binder::BoundExpression*>& out) {
    const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (binop != nullptr && *binop && (*binop)->op == cypher::BinaryOperator::AND) {
        splitAndLeaves((*binop)->left, out);
        splitAndLeaves((*binop)->right, out);
        return;
    }
    out.push_back(&expr);
}

bool isVertexKind(binder::BoundTypeKind kind) {
    return kind == binder::BoundTypeKind::VERTEX || kind == binder::BoundTypeKind::VERTEX_REF;
}

bool parseMembership(const binder::BoundExpression& expr, const catalog::Catalog& catalog, LabelMembership& out) {
    const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (binop == nullptr || !*binop || (*binop)->op != cypher::BinaryOperator::IN)
        return false;

    const auto* literal = std::get_if<binder::BoundLiteral>(&(*binop)->left);
    if (literal == nullptr)
        return false;
    const auto* label_name = std::get_if<std::string>(&literal->value);
    if (label_name == nullptr)
        return false;

    const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&(*binop)->right);
    if (call == nullptr || !*call || (*call)->func_def == nullptr || (*call)->func_def->name != "labels" ||
        (*call)->args.size() != 1)
        return false;

    const binder::BoundExpression& arg = (*call)->args[0];
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&arg)) {
        if (!isVertexKind(ref->type.kind))
            return false;
        out.variable = ref->name;
        out.slot = ref->slot_id;
    } else if (const auto* ref = std::get_if<binder::BoundVariableRef>(&arg)) {
        if (!isVertexKind(ref->type.kind))
            return false;
        out.variable = ref->name;
        out.slot = binder::INVALID_SLOT_ID;
    } else {
        return false;
    }

    out.label = catalog.labelNameToId(*label_name);
    return out.label != INVALID_LABEL_ID;
}

bool matchesBinding(const LabelMembership& membership, const std::string& variable, binder::SlotId slot) {
    if (membership.slot != binder::INVALID_SLOT_ID && slot != binder::INVALID_SLOT_ID)
        return membership.slot == slot;
    return !membership.variable.empty() && membership.variable == variable;
}

} // namespace

std::vector<LabelMembership> collectPositiveLabelMemberships(const binder::BoundExpression& predicate,
                                                             const catalog::Catalog& catalog) {
    std::vector<const binder::BoundExpression*> leaves;
    splitAndLeaves(predicate, leaves);
    std::vector<LabelMembership> memberships;
    for (const binder::BoundExpression* leaf : leaves) {
        LabelMembership membership;
        if (parseMembership(*leaf, catalog, membership))
            memberships.push_back(std::move(membership));
    }
    return memberships;
}

std::optional<LabelPredicateFact> extractLabelPredicates(const binder::BoundExpression& predicate,
                                                         const catalog::Catalog& catalog, const std::string& variable,
                                                         binder::SlotId slot) {
    std::vector<const binder::BoundExpression*> leaves;
    splitAndLeaves(predicate, leaves);

    LabelPredicateFact fact;
    std::vector<const binder::BoundExpression*> residual_leaves;
    for (const binder::BoundExpression* leaf : leaves) {
        LabelMembership membership;
        if (parseMembership(*leaf, catalog, membership) && matchesBinding(membership, variable, slot)) {
            if (std::find(fact.labels.begin(), fact.labels.end(), membership.label) == fact.labels.end())
                fact.labels.push_back(membership.label);
        } else {
            residual_leaves.push_back(leaf);
        }
    }
    if (fact.labels.empty())
        return std::nullopt;

    for (const binder::BoundExpression* leaf : residual_leaves) {
        binder::BoundExpression cloned = cloneBoundExpression(*leaf);
        if (!fact.residual) {
            fact.residual = std::move(cloned);
            continue;
        }
        auto conjunction = std::make_unique<binder::BoundBinaryOp>();
        conjunction->op = cypher::BinaryOperator::AND;
        conjunction->left = std::move(*fact.residual);
        conjunction->right = std::move(cloned);
        conjunction->result_type = binder::BoundType::Bool();
        fact.residual = binder::BoundExpression(std::move(conjunction));
    }
    return fact;
}

} // namespace optimizer
} // namespace eugraph
