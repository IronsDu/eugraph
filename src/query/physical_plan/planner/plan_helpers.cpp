#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

#include <spdlog/spdlog.h>

namespace eugraph {
namespace compute {

// ==================== Helpers ====================

binder::BoundType propertyTypeToBoundType(PropertyType pt) {
    switch (pt) {
    case PropertyType::BOOL:
        return binder::BoundType::Bool();
    case PropertyType::INT64:
        return binder::BoundType::Int64();
    case PropertyType::DOUBLE:
        return binder::BoundType::Double();
    case PropertyType::STRING:
        return binder::BoundType::String();
    case PropertyType::DATETIME:
        return binder::BoundType::DateTime();
    case PropertyType::TIME:
        return binder::BoundType::Time();
    case PropertyType::DURATION:
        return binder::BoundType::Duration();
    case PropertyType::INT64_ARRAY:
    case PropertyType::DOUBLE_ARRAY:
    case PropertyType::STRING_ARRAY:
        return binder::BoundType::List(binder::BoundType::Any());
    case PropertyType::DATETIME_ARRAY:
        return binder::BoundType::List(binder::BoundType::DateTime());
    case PropertyType::TIME_ARRAY:
        return binder::BoundType::List(binder::BoundType::Time());
    case PropertyType::DURATION_ARRAY:
        return binder::BoundType::List(binder::BoundType::Duration());
    default:
        return binder::BoundType::Any();
    }
}

/// Build a TupleSlotLayout from an output_schema + the var_slots map
/// populated from the bound plan.  Uses the actual globally-unique
/// slot_ids assigned by the Binder rather than sequential numbers.
/// For anonymous ProjectionExtract columns (a.name, etc.), allocates
/// fresh slot_ids from the planner's SlotAllocator and writes them back
/// to ctx.var_slots so subsequent operators see the same slot_id for
/// the same column name.
/// Resolve the user SlotId a physical output column is registered under.
/// Lowering never invents user identities (they are binder-owned); a miss means
/// the binder did not assign one, so report it loudly and degrade to a fresh
/// internal slot to keep the layout unique while tests catch the gap.
binder::SlotId userSlotForColumn(PlanContext& ctx, const std::string& name) {
    auto it = ctx.var_slots.find(name);
    if (it != ctx.var_slots.end())
        return it->second;
    spdlog::error("[slot] no user SlotId registered for output column '{}'", name);
    return ctx.slot_allocator.nextInternal();
}

/// Layout for a column whose Binder SlotId is known on the operator itself
/// (Scan / LabelScan). Falls back to the name map only for pre-identity walkers
/// that leave the field INVALID.
TupleSlotLayout slotLayoutForVariable(binder::SlotId slot, const Schema& output_schema, PlanContext& ctx) {
    TupleSlotLayout layout;
    if (output_schema.empty())
        return layout;
    if (slot != binder::INVALID_SLOT_ID && output_schema.size() == 1) {
        layout.append(slot);
        return layout;
    }
    return makeSlotLayout(output_schema, ctx);
}

TupleSlotLayout makeSlotLayout(const Schema& output_schema, PlanContext& ctx) {
    TupleSlotLayout layout;
    for (size_t i = 0; i < output_schema.size(); ++i) {
        layout.append(userSlotForColumn(ctx, output_schema[i]));
    }
    return layout;
}

/// Resolve the physical column that holds a mutation target's constructed
/// VertexValue / EdgeValue. Append-only ProjectionExtract keeps the source
/// VertexRef/EdgeKey in the variable's own column and appends the constructed
/// object as a separate column (object_slot_id in the PEPlan). SET / REMOVE /
/// DELETE need the object, so we resolve object_slot_id → column via the
/// child's slot layout. Falls back to the variable's own slot when no PEPlan
/// exists for the canonical slot (e.g. CREATE outputs a fully constructed
/// VERTEX/EDGE column under the variable's own slot, so no append was needed).
/// Returns -1 when the variable is unknown, letting the op fall back to
/// name-based lookup. Emits spdlog::warn on the two bug-signal paths
/// (PEPlan present but object_slot_id invalid; resolved slot missing from the
/// child layout) so silent regressions of the append-only / mutation
/// integration contract are observable.
int resolveMutationColumn(PlanContext& ctx, const TupleSlotLayout& layout, binder::SlotId slot,
                          const std::string& var) {
    auto resolver = ctx.resolver();
    binder::SlotId target_slot = slot != binder::INVALID_SLOT_ID ? slot : resolver.slotForName(var);
    if (target_slot == binder::INVALID_SLOT_ID)
        return -1;
    binder::SlotId canon = resolver.canonicalOf(target_slot);
    auto pe = ctx.extraction_info.find(canon);
    if (pe != ctx.extraction_info.end()) {
        if (pe->second.object_slot_id == binder::INVALID_SLOT_ID) {
            spdlog::warn("[resolveMutationColumn] PEPlan for var '{}' (canonical slot {}) exists but "
                         "object_slot_id is INVALID — mutation will fall back to the variable's own slot "
                         "and likely read VertexRef instead of VertexValue",
                         var, canon);
        } else {
            target_slot = pe->second.object_slot_id;
        }
    }
    int col = layout.getColumnIndex(target_slot);
    if (col < 0) {
        spdlog::warn("[resolveMutationColumn] resolved slot {} for var '{}' is not present in the child "
                     "slot layout (size {}) — mutation will fall back to name-based lookup and may no-op",
                     target_slot, var, layout.size());
    }
    return col;
}

/// Shared Project materialization used both by the ordinary BoundProjectOp
/// branch and by the LIMIT rewrite (Project moved above LIMIT).
PlanOperatorResult planProjectOperator(binder::BoundProjectOp& v, PlanOperatorResult&& child_result, PlanContext& ctx) {
    auto child_op = std::move(child_result.op);

    std::vector<ProjectPhysicalOp::ProjectItem> items;
    Schema output_schema;
    std::vector<binder::BoundType> output_types;
    for (auto& item : v.items) {
        ProjectPhysicalOp::ProjectItem pi;
        const binder::SlotId ref_slot = directRefSlot(item.expr, ctx);
        pi.expr = std::move(item.expr);
        pi.name = std::move(item.alias);
        items.push_back(std::move(pi));
        output_schema.push_back(items.back().name);
        binder::BoundType out_type = item.result_type;
        if (binder::isSemanticGraphKind(out_type.kind)) {
            if (auto rep = ctx.slot_representations.find(ref_slot); rep != ctx.slot_representations.end())
                out_type = rep->second;
        }
        output_types.push_back(std::move(out_type));
    }

    TupleSlotLayout proj_layout;
    const auto carriers_it = ctx.projection_carriers.find(&v);
    for (size_t i = 0; i < output_schema.size(); ++i) {
        binder::SlotId sid = binder::INVALID_SLOT_ID;
        if (carriers_it != ctx.projection_carriers.end() && i < carriers_it->second.size())
            sid = carriers_it->second[i];
        if (sid == binder::INVALID_SLOT_ID) {
            // Lowering-appended internal forwarding column (`__fwd_*`): the
            // carrier slot is the one carried by the expression.
            if (auto* ref = std::get_if<binder::BoundColumnRef>(&v.items[i].expr);
                ref != nullptr && binder::isInternalSlot(ref->slot_id))
                sid = ref->slot_id;
        }
        if (sid == binder::INVALID_SLOT_ID)
            sid = userSlotForColumn(ctx, output_schema[i]);
        proj_layout.append(sid);
    }

    auto result = std::make_unique<ProjectPhysicalOp>(std::move(items), std::move(child_result.output_schema),
                                                      std::move(child_op));
    result->setEvalContext(ctx.eval_ctx);
    return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                              std::move(proj_layout)};
}

// ==================== Path Element Property Read ====================

PlanOperatorResult wrapPathElementPropertyRead(PlanOperatorResult&& child_result, const std::string& path_variable,
                                               IAsyncGraphDataStore& store) {
    if (path_variable.empty())
        return std::move(child_result);
    size_t col_idx = SIZE_MAX;
    for (size_t i = child_result.output_schema.size(); i-- > 0;) {
        if (child_result.output_schema[i] == path_variable) {
            col_idx = i;
            break;
        }
    }
    if (col_idx == SIZE_MAX)
        return std::move(child_result);
    // Phase D: upgrade output type from topology (PATH_TOPOLOGY) to semantic (PATH).
    auto ppr_output_types = std::vector<binder::BoundType>(child_result.output_types);
    ppr_output_types[col_idx] = binder::BoundType::Path();
    child_result.output_types[col_idx] = binder::BoundType::Path();
    auto read_op = std::make_unique<PathElementPropertyReadPhysicalOp>(
        path_variable, col_idx, store, Schema(child_result.output_schema), std::move(ppr_output_types),
        std::move(child_result.op));
    return PlanOperatorResult{std::move(read_op), std::move(child_result.output_schema),
                              std::move(child_result.output_types), std::move(child_result.slot_layout)};
}

// ==================== Column Index Remapping for CrossProduct ====================
// When a CrossProduct's right child uses global column indices (assigned by the
// binder starting from 0 for the left child), those indices need to be shifted
// so they're relative to the right child's own output (which starts at column 0).

static void remapExprColumnIndices(binder::BoundExpression& expr, uint32_t offset) {
    std::visit(
        [&offset](auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                if (val.column_index >= offset)
                    val.column_index -= offset;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                remapExprColumnIndices(val->left, offset);
                remapExprColumnIndices(val->right, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                remapExprColumnIndices(val->operand, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                remapExprColumnIndices(val->object, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                remapExprColumnIndices(val->object, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                for (auto& arg : val->args)
                    remapExprColumnIndices(arg, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                for (auto& elem : val->elements)
                    remapExprColumnIndices(elem, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                remapExprColumnIndices(val->object, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (val->subject.has_value())
                    remapExprColumnIndices(*val->subject, offset);
                for (auto& [w, t] : val->when_thens) {
                    remapExprColumnIndices(w, offset);
                    remapExprColumnIndices(t, offset);
                }
                if (val->else_expr.has_value())
                    remapExprColumnIndices(*val->else_expr, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                remapExprColumnIndices(val->list, offset);
                remapExprColumnIndices(val->index, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                remapExprColumnIndices(val->list, offset);
                if (val->from.has_value())
                    remapExprColumnIndices(*val->from, offset);
                if (val->to.has_value())
                    remapExprColumnIndices(*val->to, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                for (auto& [k, v] : val->entries)
                    remapExprColumnIndices(v, offset);
            }
        },
        expr);
}

/// Add `offset` to every anonymous BoundColumnRef inside expr. Used for
/// cross-product equality predicates: their right refs are anonymous with
/// binder-local column indices, and the physical left child may contain extra
/// ProjectionExtract-appended columns the binder could not count.
void offsetAnonymousColumnRefs(binder::BoundExpression& expr, uint32_t offset) {
    std::visit(
        [&offset](auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                if (val.name.empty())
                    val.column_index += offset;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                offsetAnonymousColumnRefs(val->left, offset);
                offsetAnonymousColumnRefs(val->right, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                offsetAnonymousColumnRefs(val->operand, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                offsetAnonymousColumnRefs(val->object, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                offsetAnonymousColumnRefs(val->object, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                for (auto& arg : val->args)
                    offsetAnonymousColumnRefs(arg, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                for (auto& elem : val->elements)
                    offsetAnonymousColumnRefs(elem, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                offsetAnonymousColumnRefs(val->object, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (val->subject.has_value())
                    offsetAnonymousColumnRefs(*val->subject, offset);
                for (auto& [w, t] : val->when_thens) {
                    offsetAnonymousColumnRefs(w, offset);
                    offsetAnonymousColumnRefs(t, offset);
                }
                if (val->else_expr.has_value())
                    offsetAnonymousColumnRefs(*val->else_expr, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                offsetAnonymousColumnRefs(val->list, offset);
                offsetAnonymousColumnRefs(val->index, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                offsetAnonymousColumnRefs(val->list, offset);
                if (val->from.has_value())
                    offsetAnonymousColumnRefs(*val->from, offset);
                if (val->to.has_value())
                    offsetAnonymousColumnRefs(*val->to, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                for (auto& [k, v] : val->entries)
                    offsetAnonymousColumnRefs(v, offset);
            }
        },
        expr);
}

void remapLogicalOpColumnIndices(binder::BoundLogicalOperator& op, uint32_t offset);

static void remapChildOps(binder::BoundLogicalOperator& op, uint32_t offset) {
    std::visit(
        [&offset](auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                if (val.column_index >= offset)
                    val.column_index -= offset;
            } else if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                if (val.column_index >= offset)
                    val.column_index -= offset;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                remapExprColumnIndices(val->predicate, offset);
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                for (auto& item : val->items)
                    remapExprColumnIndices(item.expr, offset);
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (val->src_column_index >= offset)
                    val->src_column_index -= offset;
                if (val->edge_column_index >= offset)
                    val->edge_column_index -= offset;
                if (val->dst_column_index >= offset)
                    val->dst_column_index -= offset;
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                for (auto& item : val->items)
                    remapExprColumnIndices(item.expr, offset);
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                for (auto& expr : val->group_keys)
                    remapExprColumnIndices(expr, offset);
                for (auto& item : val->aggregates)
                    for (auto& arg : item.arguments)
                        remapExprColumnIndices(arg, offset);
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                remapLogicalOpColumnIndices(val->left, offset);
                remapLogicalOpColumnIndices(val->right, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                remapLogicalOpColumnIndices(val->left, offset);
                remapLogicalOpColumnIndices(val->right, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                remapLogicalOpColumnIndices(val->left, offset);
                remapLogicalOpColumnIndices(val->right, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                remapLogicalOpColumnIndices(val->left, offset);
                remapLogicalOpColumnIndices(val->right, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                remapExprColumnIndices(val->list_expr, offset);
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                // Only the outer side is remapped: the body sub-plan is planned with
                // an empty input schema and numbers its own columns from 0 (the
                // correlated source's columns first), so an outer offset must not be
                // applied to it.
                remapExprColumnIndices(val->list_expr, offset);
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                remapLogicalOpColumnIndices(val->child, offset);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (val->src_column_index >= offset)
                    val->src_column_index -= offset;
                if (val->edge_column_index >= offset)
                    val->edge_column_index -= offset;
                if (val->dst_column_index >= offset)
                    val->dst_column_index -= offset;
                if (val->path_column_index >= offset)
                    val->path_column_index -= offset;
                remapLogicalOpColumnIndices(val->child, offset);
            }
        },
        op);
}

void remapLogicalOpColumnIndices(binder::BoundLogicalOperator& op, uint32_t offset) {
    remapChildOps(op, offset);
}

// Convert a Value (runtime literal) to PropertyValue for storage.

/// Infer PropertyType from a BoundExpression's result type.
PropertyType boundExprToPropertyType(const binder::BoundExpression& expr) {
    const auto& bt = binder::getBoundExprType(expr);
    switch (bt.kind) {
    case binder::BoundTypeKind::BOOL:
        return PropertyType::BOOL;
    case binder::BoundTypeKind::INT64:
        return PropertyType::INT64;
    case binder::BoundTypeKind::DOUBLE:
        return PropertyType::DOUBLE;
    case binder::BoundTypeKind::STRING:
        return PropertyType::STRING;
    case binder::BoundTypeKind::DATETIME:
        return PropertyType::DATETIME;
    case binder::BoundTypeKind::TIME:
        return PropertyType::TIME;
    case binder::BoundTypeKind::DURATION:
        return PropertyType::DURATION;
    default:
        return PropertyType::ANY;
    }
}

/// Extract the variable name from a property object expression (`n.prop`).
static std::string expressionVariableName(const binder::BoundExpression& expr) {
    if (auto* ref = std::get_if<binder::BoundColumnRef>(&expr))
        return ref->name;
    if (auto* ref = std::get_if<binder::BoundVariableRef>(&expr))
        return ref->name;
    if (auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (prop && *prop)
            return expressionVariableName((*prop)->object);
    }
    if (auto* cast = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&expr)) {
        if (cast && *cast)
            return expressionVariableName((*cast)->object);
    }
    return {};
}

// ==================== Bound Plan Pipeline ====================

int findColumn(const Schema& schema, const std::string& name) {
    for (size_t i = 0; i < schema.size(); ++i) {
        if (schema[i] == name)
            return static_cast<int>(i);
    }
    return -1;
}

PlanOperatorResult extractChildResult(PlanOperatorResult&& cr) {
    if (cr.op) {
        cr.op->setOutputSchema(Schema(cr.output_schema), std::vector<binder::BoundType>(cr.output_types));
        cr.op->setSlotLayout(TupleSlotLayout(cr.slot_layout));
    }
    return std::move(cr);
}

PlanOperatorResult extractChildResult(std::variant<PlanOperatorResult, std::string>&& child_result) {
    return extractChildResult(std::move(std::get<PlanOperatorResult>(child_result)));
}

/// Also propagate the slot layout from the result to the physical operator.
std::unique_ptr<PhysicalOperator> finalizePlanResult(PlanOperatorResult&& result) {
    if (!result.op)
        return nullptr;
    result.op->setOutputSchema(std::move(result.output_schema), std::move(result.output_types));
    result.op->setSlotLayout(std::move(result.slot_layout));
    return std::move(result.op);
}

/// Operators that append columns without publishing a layout (Expand,
/// VarLenExpand, ...) return an empty TupleSlotLayout and get one from
/// deriveOutputLayout only at the end of planning. A join planned above them
/// needs the slots earlier -- and a filter-boundary deferral can remove the PE
/// that used to supply the layout -- so derive it from the schema when missing.
void ensureSlotLayout(PlanOperatorResult& result, PlanContext& ctx) {
    if (result.slot_layout.size() != result.output_schema.size())
        result.slot_layout = makeSlotLayout(result.output_schema, ctx);
}

namespace {

/// 把 join key 表达式解析成某一侧输出列。只支持能直接落到已有列的单列表达式：
/// ColumnRef、VariableRef、已解析的 PropertyRef/coalesced property。其它表达式
/// 保持 CrossProduct+Filter（语义正确，避免错误地“猜”key）。
std::optional<uint32_t> joinKeyColumn(const binder::BoundExpression& expr, const Schema& schema,
                                      const TupleSlotLayout& layout, PlanContext& ctx) {
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr)) {
        // Lowered property refs keep the object's display name but carry the
        // property column's slot_id; prefer the slot to avoid reading `a`
        // instead of `a.name`.
        if (cr->slot_id != binder::INVALID_SLOT_ID) {
            int col = layout.getColumnIndex(cr->slot_id);
            if (col >= 0)
                return static_cast<uint32_t>(col);
        }
        int col = findColumn(schema, cr->name);
        if (col >= 0)
            return static_cast<uint32_t>(col);
        return std::nullopt;
    }
    if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr)) {
        int col = findColumn(schema, vr->name);
        return col >= 0 ? std::optional<uint32_t>(static_cast<uint32_t>(col)) : std::nullopt;
    }
    const auto* pr = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr);
    if (!pr || !*pr || (*pr)->property_name.empty())
        return std::nullopt;
    std::string var;
    if (const auto* obj = std::get_if<binder::BoundColumnRef>(&(*pr)->object))
        var = obj->name;
    else if (const auto* obj = std::get_if<binder::BoundVariableRef>(&(*pr)->object))
        var = obj->name;
    if (var.empty())
        return std::nullopt;
    auto source_slot = ctx.resolver().slotForName(var);
    if (source_slot == binder::INVALID_SLOT_ID)
        return std::nullopt;
    auto canonical = optimizer::getCanonicalSlot(ctx.alias_map, source_slot);
    auto plan_it = ctx.extraction_info.find(canonical);
    if (plan_it == ctx.extraction_info.end())
        return std::nullopt;
    const auto& pe = plan_it->second;
    for (size_t i = 0; i < pe.prop_order.size(); ++i) {
        auto def_it = ctx.label_defs.find(pe.prop_order[i].first);
        if (def_it == ctx.label_defs.end())
            continue;
        for (const auto& pd : def_it->second.properties) {
            if (pd.id == pe.prop_order[i].second && pd.name == (*pr)->property_name) {
                int col = layout.getColumnIndex(pe.prop_slot_ids[i]);
                if (col >= 0)
                    return static_cast<uint32_t>(col);
            }
        }
    }
    auto co_it = pe.coalesce_vertices.find((*pr)->property_name);
    if (co_it != pe.coalesce_vertices.end()) {
        int col = layout.getColumnIndex(co_it->second.slot_id);
        if (col >= 0)
            return static_cast<uint32_t>(col);
    }
    return std::nullopt;
}

} // namespace

/// Instantiates the CBO's chosen HashJoin tag for a bare BinaryJoin.
///
/// The descriptor is the optimizer's `join_conditions` (a list of equality
/// semantics; ImplHashJoinRule refuses any non-EQ condition, so the shape is
/// guaranteed before lowering). Lowering only resolves the key *columns* from the
/// child layouts — a column lookup, never label/property re-inference from a
/// column — and places the build side.
///
/// Keys that do not resolve to one output column per side are a **contract
/// violation**, not a plan choice: the CBO already selected this tag, and the
/// physical planner must not silently rewrite the chosen plan into CrossProduct
/// (module boundary; see module-responsibilities.md). Fail fast with the reason
/// so the bug surfaces instead of hiding behind a slower plan.
std::variant<PlanOperatorResult, std::string> planHonoredHashJoin(const binder::BoundBinaryJoinOp& join,
                                                                  PlanOperatorResult& lr, PlanOperatorResult& rr,
                                                                  PlanContext& ctx, bool build_left) {
    ensureSlotLayout(lr, ctx);
    ensureSlotLayout(rr, ctx);

    auto fail = [](std::string why) -> std::variant<PlanOperatorResult, std::string> {
        return "HashJoin: chosen by CBO but lowering cannot instantiate it (" + std::move(why) +
               "); planner/lowering contract violation";
    };

    std::vector<uint32_t> left_keys;
    std::vector<uint32_t> right_keys;
    for (const auto& cond : join.join_conditions) {
        const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&cond);
        if (!binop || !*binop || (*binop)->op != cypher::BinaryOperator::EQ)
            return fail("non-equality condition");
        auto ll = joinKeyColumn((*binop)->left, lr.output_schema, lr.slot_layout, ctx);
        auto lr_col = joinKeyColumn((*binop)->right, lr.output_schema, lr.slot_layout, ctx);
        auto rl = joinKeyColumn((*binop)->left, rr.output_schema, rr.slot_layout, ctx);
        auto rr_col = joinKeyColumn((*binop)->right, rr.output_schema, rr.slot_layout, ctx);
        if (ll && rr_col && !lr_col && !rl) {
            left_keys.push_back(*ll);
            right_keys.push_back(*rr_col);
        } else if (lr_col && rl && !ll && !rr_col) {
            left_keys.push_back(*lr_col);
            right_keys.push_back(*rl);
        } else {
            return fail("join key does not resolve to one column per side");
        }
    }
    if (left_keys.empty())
        return fail("empty key list");

    // Build side and budget feasibility came with the CBO descriptor; lowering
    // only forwards them (the operator still enforces the row budget at runtime).
    const size_t max_build_rows = join.allow_build_spill ? 0 : optimizer::joinBuildRowBudget();

    Schema output_schema = lr.output_schema;
    output_schema.insert(output_schema.end(), rr.output_schema.begin(), rr.output_schema.end());
    auto output_types = lr.output_types;
    output_types.insert(output_types.end(), rr.output_types.begin(), rr.output_types.end());
    TupleSlotLayout layout = lr.slot_layout;
    layout.merge(rr.slot_layout);

    auto join_op = std::make_unique<HashJoinPhysicalOp>(std::move(lr.op), std::move(rr.op), std::move(left_keys),
                                                        std::move(right_keys), output_types, output_schema, build_left,
                                                        max_build_rows);
    join_op->setEvalContext(ctx.eval_ctx);
    return PlanOperatorResult{std::move(join_op), std::move(output_schema), std::move(output_types), std::move(layout)};
}

} // namespace compute
} // namespace eugraph
