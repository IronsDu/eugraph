#include "query/optimizer/extraction/requirement_normalization.hpp"

#include "query/optimizer/extraction/plan_walk.hpp"

namespace eugraph {
namespace optimizer {

void normalizeEdgeUniquenessRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!v)
                    return;
                auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&v->predicate);
                if (!call || !*call || !(*call)->func_def || (*call)->func_def->name != "__edge_unique")
                    return;
                for (auto& arg : (*call)->args) {
                    auto* ref = std::get_if<binder::BoundColumnRef>(&arg);
                    if (!ref || ref->type.kind != binder::BoundTypeKind::EDGE)
                        continue;
                    auto it = var_slots.find(ref->name);
                    if (it == var_slots.end())
                        continue;
                    ref->slot_id = it->second;
                    ref->type = binder::BoundType::EdgeKey();
                }
            }
        },
        op);
    forEachExtractionChild(op, [&](auto& child) { normalizeEdgeUniquenessRefs(child, var_slots); });
}

void normalizePredicateRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!v)
                    return;
                auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&v->predicate);
                if (!bin || !*bin || (*bin)->op != cypher::BinaryOperator::IN)
                    return;
                auto* ref = std::get_if<binder::BoundColumnRef>(&(*bin)->left);
                if (!ref)
                    return;
                binder::BoundType lowered;
                if (ref->type.kind == binder::BoundTypeKind::VERTEX)
                    lowered = binder::BoundType::VertexRef();
                else if (ref->type.kind == binder::BoundTypeKind::EDGE)
                    lowered = binder::BoundType::EdgeKey();
                else
                    return;
                auto it = var_slots.find(ref->name);
                if (it == var_slots.end())
                    return;
                ref->slot_id = it->second;
                ref->type = lowered;
            }
        },
        op);
    forEachExtractionChild(op, [&](auto& child) { normalizePredicateRefs(child, var_slots); });
}

} // namespace optimizer
} // namespace eugraph
