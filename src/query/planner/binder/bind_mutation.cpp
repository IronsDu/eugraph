#include "query/planner/binder.hpp"

#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace eugraph {
namespace binder {

namespace {

/// Forward declaration; definition lives at the end of the file.
bool isDeleteLabelPredicate(const cypher::Expression& expr);

/// Bind inline properties for a multi-label CREATE node.
/// Returns (label_properties, pending_props). Sets error_out on ambiguous property names.
std::pair<std::vector<std::pair<LabelId, std::vector<std::pair<uint16_t, BoundExpression>>>>,
          std::vector<std::pair<std::string, BoundExpression>>>
bindCreateNodeProperties(const cypher::NodePattern& node, const std::vector<LabelId>& label_ids,
                         const catalog::Catalog& catalog, Binder& binder, std::string* error_out) {
    std::vector<std::pair<LabelId, std::vector<std::pair<uint16_t, BoundExpression>>>> label_properties;
    std::vector<std::pair<std::string, BoundExpression>> pending_props;

    // Initialize per-label property vectors for each label
    for (auto lid : label_ids) {
        label_properties.emplace_back(lid, std::vector<std::pair<uint16_t, BoundExpression>>{});
    }

    if (!node.properties)
        return {std::move(label_properties), std::move(pending_props)};

    // __anon__ is the weak-space fallback, never a declaring scope: a key it
    // happens to have registered must still be treated as pending on the node
    // (otherwise a CREATE with an auto-created label would silently drop it).
    const LabelId anon_lid = catalog.getAnonLabelId();
    for (const auto& [prop_name, prop_expr] : node.properties->entries) {
        // Count how many specified labels define this property (without binding yet).
        LabelId matched_lid = INVALID_LABEL_ID;
        int match_count = 0;
        for (const auto& [lid, props_vec] : label_properties) {
            if (lid == anon_lid)
                continue;
            if (catalog.lookupProperty(lid, prop_name)) {
                if (match_count == 0)
                    matched_lid = lid;
                match_count++;
            }
        }

        if (match_count > 1) {
            // One value cannot be written to two label scopes unambiguously.
            // The old fan-out wrote a copy into every declaring label, which
            // made `RETURN n.p` come back as [v, v]. Require the user to split
            // the statement / use per-label writes instead.
            if (error_out) {
                std::vector<std::string> names;
                for (const auto& [lid, props_vec] : label_properties) {
                    if (lid == anon_lid || !catalog.lookupProperty(lid, prop_name))
                        continue;
                    const auto* ldef = catalog.lookupLabel(lid);
                    names.push_back(ldef ? ldef->name : std::to_string(lid));
                }
                std::string labels;
                for (const auto& name : names) {
                    if (!labels.empty())
                        labels += ", ";
                    labels += name;
                }
                *error_out = "AmbiguousProperty: property '" + prop_name + "' is declared by multiple labels (" +
                             labels + ") of the same CREATE node; cannot tell which label scope owns the value. " +
                             "Create the node with one label and write the other scope explicitly, e.g. SET n::" +
                             (names.empty() ? std::string("Label") : names.front()) + "." + prop_name + " = ...";
            }
            continue;
        }

        auto bound_val = binder.bindExpression(prop_expr);
        if (!bound_val)
            continue;

        if (match_count == 1) {
            for (auto& [lid, props_vec] : label_properties) {
                if (lid == matched_lid) {
                    auto* pd = catalog.lookupProperty(lid, prop_name);
                    props_vec.emplace_back(pd->id, std::move(*bound_val));
                    break;
                }
            }
        } else {
            pending_props.emplace_back(prop_name, std::move(*bound_val));
        }
    }

    return {std::move(label_properties), std::move(pending_props)};
}

} // namespace

// ==================== CREATE Binding ====================

namespace {

/// Cypher 语义守卫：检查 CREATE pattern element 是否满足语义约束。
/// 与 bind_merge.cpp 中 bindMerge 的守卫保持错误码与措辞一致（VariableAlreadyBound /
/// CreatingVarLength / NoSingleRelationshipType / RequiresDirectedRelationship）。
/// @p intra_clause_vars  当前 CREATE 子句中已创建的变量（允许复用但不能加 labels/props）
/// @p prior_create_vars  之前 CREATE 子句创建的变量（允许复用但不能加 labels/props）
bool validateCreatePattern(const cypher::PatternElement& element, Binder& binder,
                           const std::unordered_set<std::string>& intra_clause_vars,
                           const std::unordered_set<std::string>& prior_create_vars) {
    // Helper: check a variable for re-creation.
    // - Variables from MATCH/WITH: only allowed as edge endpoints in a chain;
    //   bare re-creation (no chain) is VariableAlreadyBound.
    // - Variables from prior CREATEs: reuse is OK without labels/props; adding
    //   labels/props is VariableAlreadyBound.
    auto checkNodeVar = [&](const cypher::NodePattern& node_pat, bool has_chain) {
        if (!node_pat.variable)
            return true;
        const auto& var_opt = *node_pat.variable;
        auto* sym = binder.lookupVariable(var_opt);
        if (!sym)
            return true;
        if (intra_clause_vars.count(var_opt) || prior_create_vars.count(var_opt)) {
            // Created by another CREATE — reuse is OK, labels/props are not.
            if (!node_pat.labels.empty() || node_pat.properties.has_value()) {
                binder.error("VariableAlreadyBound: variable '" + var_opt + "' is already defined in this scope");
                return false;
            }
            return true;
        }
        // Bound by MATCH/WITH — allowed only as edge endpoint (has_chain).
        if (has_chain)
            return true;
        binder.error("VariableAlreadyBound: variable '" + var_opt + "' is already defined in this scope");
        return false;
    };

    bool has_chain = !element.chain.empty();
    if (!checkNodeVar(element.node, has_chain))
        return false;

    for (const auto& [rel_pat, node_pat] : element.chain) {
        if (rel_pat.range.has_value()) {
            binder.error("CreatingVarLength: CREATE does not support variable-length relationships");
            return false;
        }
        if (rel_pat.variable.has_value() && binder.lookupVariable(*rel_pat.variable)) {
            binder.error("VariableAlreadyBound: variable '" + *rel_pat.variable + "' is already defined in this scope");
            return false;
        }
        if (rel_pat.rel_types.size() != 1) {
            binder.error("NoSingleRelationshipType: CREATE requires exactly one relationship type");
            return false;
        }
        if (rel_pat.direction == cypher::RelationshipDirection::UNDIRECTED) {
            binder.error("RequiresDirectedRelationship: CREATE requires a directed relationship");
            return false;
        }
        // End node in chain: always a "has_chain" context (it's part of a path)
        if (!checkNodeVar(node_pat, true))
            return false;
    }
    return true;
}

} // namespace

std::optional<BoundLogicalOperator> Binder::bindCreate(const cypher::CreateClause& create,
                                                       std::optional<BoundLogicalOperator> child) {
    std::optional<BoundLogicalOperator> current;
    std::unordered_set<std::string> intra_clause_vars;

    for (size_t pi = 0; pi < create.patterns.size(); ++pi) {
        const auto& pp = create.patterns[pi];
        const auto& element = pp.element;

        // 语义守卫
        if (!validateCreatePattern(element, *this, intra_clause_vars, create_scope_vars_))
            return std::nullopt;

        // Create start node
        std::string start_var;
        uint32_t start_col;
        std::vector<LabelId> start_labels;
        std::vector<uint16_t> start_prop_ids;
        bool start_exists = element.node.variable.has_value() && ctx_.lookup(*element.node.variable) != nullptr;
        if (!bindNodePattern(element.node, start_var, start_col, start_labels, start_prop_ids, start_exists))
            return std::nullopt;

        if (start_exists) {
            // Variable already bound (e.g. from MATCH) — don't create a new node,
            // just pass through the existing child data.
            if (pi == 0 && child) {
                current = std::move(*child);
            }
            // If pi > 0, current is already set from previous pattern
        } else {
            auto create_node = std::make_unique<BoundCreateNodeOp>();
            create_node->variable = start_var;
            if (auto* slot_info = ctx_.lookup(start_var))
                create_node->variable_slot = slot_info->slot_id;
            create_node->label_names = element.node.labels;
            spdlog::info("[Binder] BoundCreateNodeOp start node var='{}', label_names.size()={}", start_var,
                         create_node->label_names.size());
            if (start_labels.empty()) {
                auto anon_id = catalog_.getAnonLabelId();
                if (anon_id != INVALID_LABEL_ID)
                    create_node->label_ids.push_back(anon_id);
            } else {
                create_node->label_ids = start_labels;
            }

            std::string prop_error;
            auto [label_props, pending] =
                bindCreateNodeProperties(element.node, create_node->label_ids, catalog_, *this, &prop_error);
            if (!prop_error.empty()) {
                error(prop_error);
                return std::nullopt;
            }
            create_node->label_properties = std::move(label_props);
            create_node->pending_props = std::move(pending);

            if (pi == 0 && child) {
                create_node->child = std::move(*child);
            } else if (pi > 0 && current) {
                create_node->child = std::move(*current);
            }
            current = std::move(create_node);
            intra_clause_vars.insert(start_var);
            create_scope_vars_.insert(start_var);
        }

        // Mark as CREATE variable so property resolution uses source_labels
        auto* sym = ctx_.lookup(start_var);
        if (sym)
            ctx_.symbols[start_var].is_create_variable = true;
        for (const auto& [rel_pat, node_pat] : element.chain) {
            if (!current)
                break;

            // Bind target node FIRST so column indices match physical plan order:
            // (start_node, dst_node, edge) — the edge column is always appended last.
            std::string dst_var;
            uint32_t dst_col;
            std::vector<LabelId> dst_labels;
            std::vector<uint16_t> dst_prop_ids;
            bool dst_exists = node_pat.variable.has_value() && ctx_.lookup(*node_pat.variable) != nullptr;
            if (!bindNodePattern(node_pat, dst_var, dst_col, dst_labels, dst_prop_ids, dst_exists))
                return std::nullopt;

            // Bind relationship AFTER dst node (CREATE context: allow unknown edge types)
            std::string edge_var;
            uint32_t edge_col;
            std::vector<EdgeLabelId> edge_label_ids;
            std::vector<uint16_t> edge_prop_ids;
            if (!bindRelationshipPattern(rel_pat, edge_var, edge_col, edge_label_ids, edge_prop_ids))
                return std::nullopt;

            // Create edge
            auto create_edge = std::make_unique<BoundCreateEdgeOp>();
            create_edge->variable = edge_var;
            if (auto* slot_info = ctx_.lookup(edge_var))
                create_edge->variable_slot = slot_info->slot_id;
            create_edge->label_id = edge_label_ids.empty() ? std::nullopt : std::make_optional(edge_label_ids[0]);
            create_edge->label_name = (!rel_pat.rel_types.empty() && edge_label_ids.empty())
                                          ? std::make_optional(rel_pat.rel_types[0])
                                          : std::nullopt;
            // 按关系方向赋值 src/dst 变量：
            //   LEFT_TO_RIGHT (a-[]->b): start -> dst
            //   RIGHT_TO_LEFT (a<-[]-b): dst  -> start
            //   UNDIRECTED 已由 validateCreatePattern 拦截
            if (rel_pat.direction == cypher::RelationshipDirection::RIGHT_TO_LEFT) {
                create_edge->src_variable = dst_var;
                create_edge->dst_variable = start_var;
            } else {
                create_edge->src_variable = start_var;
                create_edge->dst_variable = dst_var;
            }
            if (rel_pat.properties) {
                for (const auto& [prop_name, prop_expr] : rel_pat.properties->entries) {
                    auto bound_val = bindExpression(prop_expr);
                    if (!bound_val)
                        continue;
                    if (create_edge->label_id.has_value()) {
                        auto* pd = catalog_.lookupEdgeLabelProperty(*create_edge->label_id, prop_name);
                        if (pd) {
                            create_edge->properties.emplace_back(pd->id, std::move(*bound_val));
                            continue;
                        }
                    }
                    create_edge->pending_props.emplace_back(prop_name, std::move(*bound_val));
                }
            }

            if (dst_var == start_var) {
                // Self-loop: reuse the existing start node, don't create a duplicate.
                create_edge->child = std::move(*current);
            } else if (dst_exists) {
                // Variable already bound — don't create a new node.
                create_edge->child = std::move(*current);
            } else {
                // Create target node
                intra_clause_vars.insert(dst_var);
                create_scope_vars_.insert(dst_var);
                auto create_dst = std::make_unique<BoundCreateNodeOp>();
                create_dst->variable = dst_var;
                if (auto* slot_info = ctx_.lookup(dst_var))
                    create_dst->variable_slot = slot_info->slot_id;
                create_dst->label_names = node_pat.labels;
                if (dst_labels.empty()) {
                    auto anon_id = catalog_.getAnonLabelId();
                    if (anon_id != INVALID_LABEL_ID)
                        create_dst->label_ids.push_back(anon_id);
                } else {
                    create_dst->label_ids = dst_labels;
                }

                std::string dst_prop_error;
                auto [dst_label_props, dst_pending] =
                    bindCreateNodeProperties(node_pat, create_dst->label_ids, catalog_, *this, &dst_prop_error);
                if (!dst_prop_error.empty()) {
                    error(dst_prop_error);
                    return std::nullopt;
                }
                create_dst->label_properties = std::move(dst_label_props);
                create_dst->pending_props = std::move(dst_pending);

                create_dst->child = std::move(*current);
                BoundLogicalOperator dst_node_op = std::move(create_dst);
                create_edge->child = std::move(dst_node_op);
            }
            current = std::move(create_edge);
            intra_clause_vars.insert(edge_var);
            create_scope_vars_.insert(edge_var);

            start_var = dst_var;
        }
    }

    return current;
}

// ==================== SET Binding ====================

std::optional<BoundLogicalOperator> Binder::bindSet(const cypher::SetClause& set, BoundLogicalOperator child) {
    auto set_op = std::make_unique<BoundSetOp>();

    for (const auto& item : set.items) {
        BoundSetOp::SetItem bound_item;
        switch (item.kind) {
        case cypher::SetItemKind::SET_PROPERTY: {
            // Extract variable name from target expression
            std::string var_name;
            std::string prop_name;
            std::optional<std::string> label_name; // for ::Label syntax

            std::visit(
                [&](const auto& ptr) {
                    using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                    if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                        // 剥离 ParenExpr 包装（处理 `(n).p` 形式）。stripParens 是死代码，
                        // ParenExpr 会到达 binder，这里手动展开一层。
                        const cypher::Expression* obj = &ptr->object;
                        while (auto* paren = std::get_if<std::unique_ptr<cypher::ParenExpr>>(obj)) {
                            if (!*paren)
                                return;
                            obj = &(*paren)->inner;
                        }
                        if (auto* var = std::get_if<std::unique_ptr<cypher::Variable>>(obj)) {
                            var_name = (*var)->name;
                            prop_name = ptr->property;
                        } else if (auto* lc = std::get_if<std::unique_ptr<cypher::LabelCastExpr>>(obj)) {
                            if (auto* v = std::get_if<std::unique_ptr<cypher::Variable>>(&(*lc)->object)) {
                                var_name = (*v)->name;
                                label_name = (*lc)->label;
                                prop_name = ptr->property;
                            }
                        }
                    }
                },
                item.target);

            if (var_name.empty()) {
                error("Cannot resolve SET target variable");
                continue;
            }

            bound_item.kind = BoundSetOp::ItemKind::SET_PROPERTY;
            bound_item.target_variable = var_name;

            if (label_name) {
                // Strong mode (::Label): validate at compile time
                LabelId lid = catalog_.labelNameToId(*label_name);
                if (lid == INVALID_LABEL_ID) {
                    error("Label '" + *label_name + "' not found.");
                    continue;
                }
                auto* pd = catalog_.lookupProperty(lid, prop_name);
                if (!pd) {
                    error("Property '" + prop_name + "' does not exist in label '" + *label_name +
                          "'. Use DDL to add the property, or use " + var_name + "." + prop_name +
                          " (without ::) to write to the weak mode space.");
                    continue;
                }
                bound_item.prop_id = pd->id;
                bound_item.label_id = lid;
                bound_item.strong_mode = true;
            } else {
                // Convenience mode: runtime inference, don't resolve at bind time
                bound_item.strong_mode = false;
            }
            bound_item.prop_name = prop_name;

            if (item.value) {
                auto bound_val = bindExpression(*item.value);
                if (bound_val)
                    bound_item.value_expr = std::move(*bound_val);
            }
            break;
        }
        case cypher::SetItemKind::SET_LABELS: {
            bound_item.kind = BoundSetOp::ItemKind::SET_LABELS;
            bound_item.label = item.label;
            LabelId lid = catalog_.labelNameToId(item.label);
            if (lid != INVALID_LABEL_ID)
                bound_item.label_id = lid;
            std::visit(
                [&](const auto& ptr) {
                    using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                    if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                        bound_item.target_variable = ptr->name;
                    }
                },
                item.target);
            break;
        }
        case cypher::SetItemKind::SET_PROPERTIES: {
            bound_item.kind = BoundSetOp::ItemKind::SET_PROPERTIES;
            bound_item.is_add_assign = item.is_add_assign;
            // Extract variable name from target
            std::visit(
                [&](const auto& ptr) {
                    using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                    if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                        bound_item.target_variable = ptr->name;
                    }
                },
                item.target);
            if (bound_item.target_variable.empty()) {
                error("Cannot resolve SET target variable");
                continue;
            }
            // Bind the map expression
            if (item.value) {
                auto bound_val = bindExpression(*item.value);
                if (bound_val)
                    bound_item.value_expr = std::move(*bound_val);
            }
            break;
        }
        case cypher::SetItemKind::SET_DYNAMIC_PROPERTY:
            error("SET dynamic property not yet supported in binder");
            continue;
        }
        if (auto* info = ctx_.lookup(bound_item.target_variable))
            bound_item.target_slot = info->slot_id;
        set_op->items.push_back(std::move(bound_item));
    }

    set_op->child = std::move(child);
    return set_op;
}

// ==================== REMOVE Binding ====================

std::optional<BoundLogicalOperator> Binder::bindRemove(const cypher::RemoveClause& rem, BoundLogicalOperator child) {
    auto rem_op = std::make_unique<BoundRemoveOp>();

    for (const auto& item : rem.items) {
        BoundRemoveOp::RemoveItem bound_item;
        if (item.kind == cypher::RemoveItem::Kind::LABEL) {
            bound_item.kind = BoundRemoveOp::ItemKind::REMOVE_LABEL;
            bound_item.prop_name = item.name;
            LabelId lid = catalog_.labelNameToId(item.name);
            if (lid != INVALID_LABEL_ID)
                bound_item.label_id = lid;
            std::visit(
                [&](const auto& ptr) {
                    using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                    if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                        bound_item.target_variable = ptr->name;
                    }
                },
                item.target);
        } else {
            bound_item.kind = BoundRemoveOp::ItemKind::REMOVE_PROPERTY;
            bound_item.prop_name = item.name;
            // Handle PropertyAccess(Variable, prop) or PropertyAccess(LabelCastExpr(Variable, label), prop)
            std::visit(
                [&](const auto& ptr) {
                    using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                    if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                        // Extract variable name from object (Variable or LabelCastExpr)
                        std::visit(
                            [&](const auto& obj) {
                                using ObjElem = typename std::decay_t<decltype(obj)>::element_type;
                                if constexpr (std::is_same_v<ObjElem, cypher::Variable>) {
                                    bound_item.target_variable = obj->name;
                                    bound_item.strong_mode = false;
                                } else if constexpr (std::is_same_v<ObjElem, cypher::LabelCastExpr>) {
                                    if (auto* inner_var =
                                            std::get_if<std::unique_ptr<cypher::Variable>>(&obj->object)) {
                                        bound_item.target_variable = (*inner_var)->name;
                                    }
                                    // Strong mode: resolve label_id and prop_id
                                    LabelId lid = catalog_.labelNameToId(obj->label);
                                    if (lid != INVALID_LABEL_ID) {
                                        auto* pd = catalog_.lookupProperty(lid, item.name);
                                        if (pd) {
                                            bound_item.prop_id = pd->id;
                                            bound_item.label_id = lid;
                                            bound_item.strong_mode = true;
                                        } else {
                                            error("Property '" + item.name + "' does not exist in label '" +
                                                  obj->label + "'.");
                                        }
                                    } else {
                                        error("Label '" + obj->label + "' not found.");
                                    }
                                }
                            },
                            ptr->object);
                    } else if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                        bound_item.target_variable = ptr->name;
                    }
                },
                item.target);
        }
        if (auto* info = ctx_.lookup(bound_item.target_variable))
            bound_item.target_slot = info->slot_id;
        rem_op->items.push_back(std::move(bound_item));
    }

    rem_op->child = std::move(child);
    return rem_op;
}

// ==================== DELETE Binding ====================

std::optional<BoundLogicalOperator> Binder::bindDelete(const cypher::DeleteClause& del, BoundLogicalOperator child) {
    auto del_op = std::make_unique<BoundDeleteOp>();
    del_op->detach = del.detach;

    auto isDeleteAllowedType = [](BoundTypeKind kind) {
        return kind == BoundTypeKind::VERTEX || kind == BoundTypeKind::EDGE || kind == BoundTypeKind::PATH ||
               kind == BoundTypeKind::LIST || kind == BoundTypeKind::MAP || kind == BoundTypeKind::ANY ||
               kind == BoundTypeKind::VERTEX_REF || kind == BoundTypeKind::EDGE_KEY ||
               kind == BoundTypeKind::PATH_TOPOLOGY;
    };

    for (const auto& expr : del.expressions) {
        BoundDeleteOp::DeleteTarget target;

        // Simple variable fast path: DELETE n / DELETE r. The physical
        // planner resolves these to the constructed VertexValue/EdgeValue
        // column, which is cheaper than evaluating an expression per row.
        if (auto* var = std::get_if<std::unique_ptr<cypher::Variable>>(&expr)) {
            if (!var || !*var)
                continue;
            const std::string& var_name = (*var)->name;
            auto* col = ctx_.lookup(var_name);
            if (!col) {
                error("UndefinedVariable: variable '" + var_name + "' not defined");
                continue;
            }
            switch (col->type.kind) {
            case BoundTypeKind::VERTEX:
                target.kind = BoundDeleteOp::TargetKind::VERTEX;
                target.variable_name = var_name;
                target.variable_slot = col->slot_id;
                del_op->targets.push_back(std::move(target));
                continue;
            case BoundTypeKind::EDGE:
                target.kind = BoundDeleteOp::TargetKind::EDGE;
                target.variable_name = var_name;
                target.variable_slot = col->slot_id;
                del_op->targets.push_back(std::move(target));
                continue;
            case BoundTypeKind::PATH:
            case BoundTypeKind::PATH_TOPOLOGY:
            case BoundTypeKind::LIST:
            case BoundTypeKind::MAP:
            case BoundTypeKind::ANY:
                // Path variables and entity collections must go through the
                // expression path so the physical operator can expand them.
                target.expr = BoundColumnRef(col->column_index, col->type, var_name, col->slot_id, col->scope_id);
                del_op->targets.push_back(std::move(target));
                continue;
            default:
                error("SyntaxError: InvalidArgumentType: DELETE expression must evaluate to a node, "
                      "relationship, path, list, or map");
                continue;
            }
        }

        if (isDeleteLabelPredicate(expr)) {
            error("InvalidDelete: DELETE does not accept label or relationship type predicates");
            continue;
        }

        auto bound = bindExpression(expr);
        if (!bound)
            continue;
        BoundType type = getBoundExprType(*bound);
        if (!isDeleteAllowedType(type.kind)) {
            error("SyntaxError: InvalidArgumentType: DELETE expression must evaluate to a node, "
                  "relationship, path, list, or map");
            continue;
        }
        target.expr = std::move(*bound);
        del_op->targets.push_back(std::move(target));
    }

    if (del_op->targets.empty()) {
        return std::nullopt;
    }

    del_op->child = std::move(child);
    return del_op;
}

// ==================== UNWIND Binding ====================

std::optional<BoundLogicalOperator> Binder::bindUnwind(const cypher::UnwindClause& unwind,
                                                       std::optional<BoundLogicalOperator> child) {
    // Bind the list expression
    auto bound_list = bindExpression(unwind.list_expr);
    if (!bound_list)
        return std::nullopt;

    // Create singleton source if no preceding clause
    if (!child) {
        child = BoundSingletonOp{};
    }

    // Determine element type from list expression type
    const BoundType& list_type = getBoundExprType(*bound_list);
    BoundType elem_type = (list_type.kind == BoundTypeKind::LIST && list_type.element_type)
                              ? BoundType::clone(*list_type.element_type)
                              : BoundType::Any();

    // Register the UNWIND variable in BindContext
    uint32_t var_col = nextColumnIndex();
    ctx_.symbols[unwind.variable] = makeColumnInfo(unwind.variable, BoundType::clone(elem_type));

    auto unwind_op = std::make_unique<BoundUnwindOp>();
    unwind_op->list_expr = std::move(*bound_list);
    unwind_op->variable = unwind.variable;
    unwind_op->variable_column_index = var_col;
    unwind_op->variable_slot_id = ctx_.symbols[unwind.variable].slot_id;
    unwind_op->child = std::move(*child);
    return unwind_op;
}

std::optional<BoundLogicalOperator> Binder::bindForeach(const cypher::ForeachClause& foreach_clause,
                                                        std::optional<BoundLogicalOperator> child) {
    // The list expression is evaluated in the *outer* scope: `FOREACH (x IN
    // [p.id] | ...)` reads p from the row that entered the clause.
    auto bound_list = bindExpression(foreach_clause.list_expr);
    if (!bound_list)
        return std::nullopt;

    // A FOREACH with no preceding clause still runs once (over the empty list it
    // is a no-op), matching neo4j.
    if (!child)
        child = BoundSingletonOp{};

    // The body is updating-only (the grammar guarantees it), so the statement is a
    // mutation exactly like a bare CREATE: static schema pruning must stay off.
    ctx_.has_mutation = true;

    // Element type: the list's element type when known, otherwise ANY. A non-list
    // value is treated as a one-element list at execution time (neo4j does the
    // same), so ANY is the honest type for the fallback.
    const BoundType& list_type = getBoundExprType(*bound_list);
    BoundType element_type = (list_type.kind == BoundTypeKind::LIST && list_type.element_type)
                                 ? BoundType::clone(*list_type.element_type)
                                 : BoundType::Any();

    auto saved = ctx_.save();

    // Body scope: independent of the outer one (so the element and anything the
    // body creates stay local), fed only by the correlated source.
    ctx_.beginSubScope();

    // Correlated columns: every variable the outer scope can see, except a
    // shadowed name, plus the element as the last column. Sorted by name so the
    // sub-plan layout is deterministic across runs (ctx_.symbols is unordered).
    std::vector<std::pair<std::string, ColumnInfo>> outer;
    outer.reserve(saved.symbols.size());
    for (const auto& [name, info] : saved.symbols) {
        if (name == foreach_clause.variable)
            continue; // the element shadows it inside the body
        outer.emplace_back(name, info);
    }
    std::sort(outer.begin(), outer.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    BoundCorrelatedSourceOp source;
    std::vector<uint32_t> input_columns;
    source.variables.reserve(outer.size() + 1);
    source.types.reserve(outer.size() + 1);
    source.column_indices.reserve(outer.size() + 1);
    source.slot_ids.reserve(outer.size() + 1);
    input_columns.reserve(outer.size());

    uint32_t sub_column = 0;
    for (const auto& [name, info] : outer) {
        input_columns.push_back(info.column_index); // where the value lives in the input row

        ColumnInfo ci = info;
        ci.column_index = sub_column++;
        ctx_.symbols[name] = ci;

        source.variables.push_back(name);
        // The *semantic* type, deliberately not the topology counterpart EXISTS
        // uses: the body writes to these entities (`SET p.x = ...`, `REMOVE p:Q`),
        // and a write needs the materialised entity, not a bare reference. Reads
        // alone would be happy with the topology form. Keeping the semantic type
        // here is also what makes the outer chain materialise these variables:
        // the body's requirements are collected, so the enforcer wraps the input
        // with a vertex/edge/path enrichment before FOREACH runs.
        source.types.push_back(BoundType::clone(ci.type));
        source.column_indices.push_back(ci.column_index);
        source.slot_ids.push_back(ci.slot_id);
    }

    const uint32_t element_column = sub_column;
    ColumnInfo element = makeColumnInfo(foreach_clause.variable, BoundType::clone(element_type));
    element.column_index = element_column;
    ctx_.symbols[foreach_clause.variable] = element;

    // The correlated columns occupy 0..element_column; anything the body introduces
    // (a CREATE'd node, for instance) must continue after them, or it would collide
    // with a correlated column.
    ctx_.next_column_index = element_column + 1;

    source.variables.push_back(foreach_clause.variable);
    // Same reasoning as above: `FOREACH (n IN nodes(p) | SET n.marked = true)`
    // writes to the element, so it is injected as the semantic value.
    source.types.push_back(BoundType::clone(element.type));
    source.column_indices.push_back(element.column_index);
    source.slot_ids.push_back(element.slot_id);

    // Body chain, rooted at the correlated source.
    std::optional<BoundLogicalOperator> body = BoundLogicalOperator(std::move(source));
    for (const auto& body_clause : foreach_clause.body) {
        auto next = bindUpdatingClause(body_clause, std::move(body));
        if (!next) {
            ctx_.restore(saved);
            return std::nullopt;
        }
        body = std::move(*next);
    }

    ctx_.restore(saved);

    auto op = std::make_unique<BoundForeachOp>();
    op->list_expr = std::move(*bound_list);
    op->variable = foreach_clause.variable;
    op->element_type = std::move(element_type);
    op->element_column = element_column;
    op->input_columns = std::move(input_columns);
    op->body = std::move(*body);
    op->child = std::move(*child);
    return op;
}

std::optional<BoundLogicalOperator> Binder::bindUpdatingClause(const cypher::Clause& clause,
                                                               std::optional<BoundLogicalOperator> current) {
    if (!current) {
        error("FOREACH body needs a preceding context");
        return std::nullopt;
    }
    return std::visit(
        [this, &current](const auto& ptr) -> std::optional<BoundLogicalOperator> {
            using T = std::decay_t<decltype(ptr)>;
            using Elem = typename T::element_type;
            if constexpr (std::is_same_v<Elem, cypher::CreateClause>) {
                return bindCreate(*ptr, std::move(current));
            } else if constexpr (std::is_same_v<Elem, cypher::MergeClause>) {
                return bindMerge(*ptr, std::move(current));
            } else if constexpr (std::is_same_v<Elem, cypher::SetClause>) {
                return bindSet(*ptr, std::move(*current));
            } else if constexpr (std::is_same_v<Elem, cypher::RemoveClause>) {
                return bindRemove(*ptr, std::move(*current));
            } else if constexpr (std::is_same_v<Elem, cypher::DeleteClause>) {
                return bindDelete(*ptr, std::move(*current));
            } else if constexpr (std::is_same_v<Elem, cypher::ForeachClause>) {
                return bindForeach(*ptr, std::move(current));
            } else {
                // Unreachable through the grammar (the body rule is updatingClause+),
                // kept so a future grammar change cannot bind one silently.
                error("FOREACH body accepts updating clauses only");
                return std::nullopt;
            }
        },
        clause);
}

namespace {

/// Detect parser-produced label/type predicate used as a DELETE target,
/// e.g. `DELETE n:Person` or `DELETE r:T`. These are represented as
/// `IN('Label', labels(n))` / `IN('T', type(r))` and must be rejected as
/// InvalidDelete rather than InvalidArgumentType.
bool isDeleteLabelPredicate(const cypher::Expression& expr) {
    const auto* bin = std::get_if<std::unique_ptr<cypher::BinaryOp>>(&expr);
    if (!bin || !*bin || (*bin)->op != cypher::BinaryOperator::IN)
        return false;
    if (!std::holds_alternative<std::unique_ptr<cypher::Literal>>((*bin)->left))
        return false;
    const auto& lit = std::get<std::unique_ptr<cypher::Literal>>((*bin)->left);
    if (!lit || !std::holds_alternative<std::string>(lit->value))
        return false;
    const auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&(*bin)->right);
    if (!fc || !*fc)
        return false;
    std::string lower = (*fc)->name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower == "labels" || lower == "type";
}

} // namespace

} // namespace binder
} // namespace eugraph
