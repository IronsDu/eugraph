#include "query/physical_plan/planner/bound_expression_debug.hpp"

#include "query/planner/bound_expression/bound_expression.hpp"

namespace eugraph {
namespace compute {

std::string describeBoundExpression(const binder::BoundExpression& expr) {
    std::string out;
    std::visit(
        [&](const auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                out = "ColRef(" + ptr.name + " slot=" + std::to_string(ptr.slot_id) +
                      " kind=" + std::to_string(static_cast<int>(ptr.type.kind)) + ")";
            } else if constexpr (std::is_same_v<T, binder::BoundLiteral>) {
                out = "Literal";
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                out = "PropRef(" + (ptr ? ptr->property_name : std::string("?")) +
                      " cands=" + std::to_string(ptr ? ptr->candidates.size() : 0) +
                      " obj=" + (ptr ? describeBoundExpression(ptr->object) : std::string("?")) + ")";
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                out = "Binary(" + std::to_string(ptr ? static_cast<int>(ptr->op) : -1) + ", " +
                      (ptr ? describeBoundExpression(ptr->left) : std::string("?")) + ", " +
                      (ptr ? describeBoundExpression(ptr->right) : std::string("?")) + ")";
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                out = "Func(" + (ptr && ptr->func_def ? ptr->func_def->name : std::string("?")) + ")";
            } else {
                out = "expr#" + std::to_string(expr.index());
            }
        },
        expr);
    return out;
}

} // namespace compute
} // namespace eugraph
