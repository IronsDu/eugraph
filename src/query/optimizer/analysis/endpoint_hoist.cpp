#include "query/optimizer/analysis/endpoint_hoist.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"

#include <functional>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

/// Static type of the operand paired with the endpoint expression.
binder::BoundType pairedOperandType(const binder::BoundExpression& expr) {
    if (auto* p = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr); p != nullptr && *p)
        return binder::BoundType::clone((*p)->result_type);
    if (auto* d = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr); d != nullptr && *d)
        return binder::BoundType::clone((*d)->result_type);
    if (auto* c = std::get_if<binder::BoundColumnRef>(&expr))
        return binder::BoundType::clone(c->type);
    if (auto* l = std::get_if<binder::BoundLiteral>(&expr))
        return binder::BoundType::clone(l->type);
    return binder::BoundType::Any();
}

/// The endpoint expression is moved to the driving pipeline, whose UNWIND
/// column has the same SlotId but a different local index/scope.
void rebindEndpointArg(binder::BoundExpression& expr, const std::string& variable, binder::SlotId slot,
                       uint32_t column_index) {
    auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr);
    if (dyn == nullptr || !*dyn)
        return;
    auto* fn = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&(*dyn)->object);
    if (fn == nullptr || !*fn || (*fn)->args.size() != 1)
        return;
    auto* arg = std::get_if<binder::BoundColumnRef>(&(*fn)->args[0]);
    if (arg == nullptr)
        return;
    arg->name = variable;
    arg->slot_id = slot;
    arg->column_index = column_index;
    arg->scope_id = binder::INVALID_SCOPE_ID;
}

/// Find the pattern's CorrelatedSource without crossing a nested comprehension.
const binder::BoundCorrelatedSourceOp* findPatternSource(const binder::BoundLogicalOperator& root) {
    if (auto* source = std::get_if<binder::BoundCorrelatedSourceOp>(&root))
        return source;
    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(root))
        return nullptr;
    const binder::BoundCorrelatedSourceOp* found = nullptr;
    forEachLogicalChild(root, [&](const binder::BoundLogicalOperator& child) {
        if (found == nullptr)
            found = findPatternSource(child);
    });
    return found;
}

/// Visit the Filters of a pattern sub-plan (no nested comprehension crosses).
template <typename Visit> void forEachFilter(const binder::BoundLogicalOperator& root, Visit&& visit) {
    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(root))
        return;
    if (auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&root); filter != nullptr && *filter)
        visit(**filter);
    forEachLogicalChild(root, [&](const binder::BoundLogicalOperator& child) { forEachFilter(child, visit); });
}

/// Discover both endpoint expressions of one comprehension and fill the parts
/// of the fact that depend on the driving pipeline.
bool detectHoist(const binder::BoundLogicalOperator& container_left, const binder::BoundLogicalOperator& pattern,
                 const std::string& batch_var, EndpointHoistFact& fact) {
    const auto* unwind = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&container_left);
    if (unwind == nullptr || !*unwind)
        return false;
    const auto* driving_source = std::get_if<binder::BoundCorrelatedSourceOp>(&(*unwind)->child);
    if (driving_source == nullptr)
        return false;
    if (driving_source->variables.size() != driving_source->slot_ids.size() ||
        driving_source->variables.size() != driving_source->types.size())
        return false;
    const auto* pattern_source = findPatternSource(pattern);
    if (pattern_source == nullptr || pattern_source->variables.empty() ||
        pattern_source->variables.size() != pattern_source->slot_ids.size() ||
        pattern_source->variables.size() != pattern_source->types.size())
        return false;

    size_t batch_index = pattern_source->variables.size();
    for (size_t i = 0; i < pattern_source->variables.size(); ++i) {
        if (pattern_source->variables[i] == batch_var) {
            batch_index = i;
            break;
        }
    }
    if (batch_index == pattern_source->variables.size())
        return false;

    auto patternIndex = [&](const std::string& name) -> size_t {
        for (size_t i = 0; i < pattern_source->variables.size(); ++i)
            if (pattern_source->variables[i] == name)
                return i;
        return SIZE_MAX;
    };

    std::string variable;
    binder::BoundType unwind_type = binder::BoundType::Any();
    EndpointHoistColumnFact start_col;
    EndpointHoistColumnFact end_col;
    bool have_start = false;
    bool have_end = false;
    forEachFilter(pattern, [&](const binder::BoundFilterOp& filter) {
        auto tryPair = [&](const binder::BoundExpression& endpoint, const binder::BoundExpression& other) {
            std::string fn;
            const auto* arg = endpointCallArg(endpoint, fn, nullptr);
            if (arg == nullptr || arg->name.empty() || patternIndex(arg->name) == SIZE_MAX)
                return;
            if (variable.empty()) {
                variable = arg->name;
                unwind_type = binder::BoundType::clone(arg->type);
            }
            if (arg->name != variable)
                return;
            binder::BoundType type = pairedOperandType(other);
            if (type.kind == binder::BoundTypeKind::ANY || type.kind == binder::BoundTypeKind::NULL_TYPE)
                return;
            if (fn == "startNode" && !have_start) {
                auto expr = cloneBoundExpression(endpoint);
                rebindEndpointArg(expr, (*unwind)->variable, (*unwind)->variable_slot_id,
                                  static_cast<uint32_t>(driving_source->variables.size()));
                if (auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr);
                    dyn != nullptr && *dyn)
                    (*dyn)->result_type = binder::BoundType::clone(type);
                start_col = EndpointHoistColumnFact{std::move(expr), std::move(type)};
                have_start = true;
            } else if (fn == "endNode" && !have_end) {
                auto expr = cloneBoundExpression(endpoint);
                rebindEndpointArg(expr, (*unwind)->variable, (*unwind)->variable_slot_id,
                                  static_cast<uint32_t>(driving_source->variables.size()));
                if (auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr);
                    dyn != nullptr && *dyn)
                    (*dyn)->result_type = binder::BoundType::clone(type);
                end_col = EndpointHoistColumnFact{std::move(expr), std::move(type)};
                have_end = true;
            }
        };
        std::function<void(const binder::BoundExpression&)> scan = [&](const binder::BoundExpression& expr) {
            if (auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
                bin != nullptr && *bin && (*bin)->op == cypher::BinaryOperator::EQ) {
                tryPair((*bin)->left, (*bin)->right);
                tryPair((*bin)->right, (*bin)->left);
            }
            binder::forEachSubExpr(expr, scan);
        };
        scan(filter.predicate);
    });
    if (!have_start || !have_end)
        return false;
    if (variable != (*unwind)->variable || (*unwind)->variable_slot_id == binder::INVALID_SLOT_ID)
        return false;

    fact.unwind = unwind->get();
    fact.driving_source = driving_source;
    fact.pattern_source = pattern_source;
    fact.variable = variable;
    fact.variable_slot = (*unwind)->variable_slot_id;
    fact.batch_index = batch_index;
    fact.unwind_type = std::move(unwind_type);
    fact.start = std::move(start_col);
    fact.end = std::move(end_col);
    return true;
}

void walk(const binder::BoundLogicalOperator& op, std::vector<EndpointHoistFact>& facts) {
    if (const auto* apply = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&op);
        apply != nullptr && *apply) {
        if ((*apply)->batch_enabled) {
            EndpointHoistFact fact;
            fact.container = &op;
            if (detectHoist((*apply)->left, (*apply)->right, (*apply)->batch_var, fact))
                facts.push_back(std::move(fact));
        }
    } else if (const auto* fork = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(&op);
               fork != nullptr && *fork) {
        EndpointHoistFact fact;
        fact.container = &op;
        if (detectHoist((*fork)->left, (*fork)->anchor, (*fork)->batch_var, fact))
            facts.push_back(std::move(fact));
    }
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) { walk(child, facts); });
}

} // namespace

const binder::BoundColumnRef* endpointCallArg(const binder::BoundExpression& expr, std::string& fn_name,
                                              const binder::BoundType** out_type) {
    auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr);
    if (dyn == nullptr || !*dyn || (*dyn)->property != "id")
        return nullptr;
    auto* fn = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&(*dyn)->object);
    if (fn == nullptr || !*fn || !(*fn)->func_def || (*fn)->args.size() != 1)
        return nullptr;
    const std::string& name = (*fn)->func_def->name;
    if (name != "startNode" && name != "endNode")
        return nullptr;
    auto* arg = std::get_if<binder::BoundColumnRef>(&(*fn)->args[0]);
    if (arg == nullptr)
        return nullptr;
    fn_name = name;
    if (out_type != nullptr)
        *out_type = &(*dyn)->result_type;
    return arg;
}

std::vector<EndpointHoistFact> collectEndpointHoistFacts(const binder::BoundLogicalOperator& root) {
    std::vector<EndpointHoistFact> facts;
    walk(root, facts);
    return facts;
}

} // namespace optimizer
} // namespace eugraph
