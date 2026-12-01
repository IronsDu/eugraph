#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

///   - need_whole_vertex  → Passthrough source + APPEND ConstructVertex column
///   - need_whole_edge    → Passthrough source + APPEND ConstructEdge column
///   - vertex_props(p)    → Passthrough source + APPEND LoadVertexProp column per p
///   - edge_props(p)      → Passthrough source + APPEND LoadEdgeProp column per p
///   - need_vertex_labels → Passthrough source + APPEND LoadVertexLabels column
///   - need_edge_type     → Passthrough source + APPEND LoadEdgeType column
///
/// Per the demand-pull-lowering design: PE NEVER overwrites an upstream
/// column. The source VertexRef / EdgeKey column is always preserved so
/// topology-reading operators (Expand, etc.) keep working unchanged.
///
/// Slot ids for appended columns come straight from the PEPlan (allocated
/// by buildExtractionInfo). Output column names are derived from the
/// canonical slot id — no string naming convention, slot ids are the
/// single source of truth.
///
/// Returns the input untouched when no PEPlan exists for any input column.
PlanOperatorResult dispatchProjectionExtract(PlanOperatorResult&& child_result, IAsyncGraphDataStore& store,
                                             PlanContext& ctx, bool as_late_materialize) {
    const auto& info = ctx.extraction_info;
    if (info.empty())
        return std::move(child_result);

    auto is_deferred = [&ctx](binder::SlotId sid) {
        if (!ctx.deferred_slots)
            return false;
        if (ctx.deferred_slots->contains(sid))
            return true;
        auto canonical = optimizer::getCanonicalSlot(ctx.alias_map, sid);
        return canonical != binder::INVALID_SLOT_ID && ctx.deferred_slots->contains(canonical);
    };

    std::vector<ColumnSpec> specs;
    Schema output_schema;
    std::vector<binder::BoundType> output_types;
    const size_t input_cols = child_result.output_schema.size();

    std::unordered_map<LabelId, std::string> vertex_label_names;
    LabelId anon_label_id = INVALID_LABEL_ID;
    for (const auto& [lid, ldef] : ctx.label_defs) {
        if (ldef.name == kAnonLabelName) {
            anon_label_id = lid;
            continue;
        }
        vertex_label_names[lid] = ldef.name;
    }
    std::unordered_map<EdgeLabelId, std::string> edge_label_names;
    for (const auto& [elid, eldef] : ctx.edge_label_defs)
        edge_label_names[elid] = eldef.name;

    bool any_load = false;

    auto slotForName = [&ctx](const std::string& name) -> binder::SlotId { return ctx.resolver().slotForName(name); };

    /// Build a stable output name for an appended PE column. Slot id is
    /// unique, so the name is purely diagnostic.
    auto peName = [](binder::SlotId sid) { return std::string("__pe_") + std::to_string(sid); };

    auto emitSpec = [&](ColumnSpec s) {
        output_schema.push_back(s.output_name);
        output_types.push_back(s.output_type);
        specs.push_back(std::move(s));
    };

    // dedup across multiple PE calls in same pipeline — keyed by slot_id
    std::set<binder::SlotId> emitted_slots;
    for (const auto& s : child_result.output_schema) {
        binder::SlotId sid = slotForName(s);
        if (sid != binder::INVALID_SLOT_ID)
            emitted_slots.insert(sid);
    }

    for (size_t col = 0; col < input_cols; ++col) {
        const std::string& var = child_result.output_schema[col];

        // Always passthrough the source column. PE is append-only.
        ColumnSpec pasm;
        pasm.kind = ColumnSpec::Kind::Passthrough;
        pasm.output_name = var;
        pasm.output_type = child_result.output_types[col];
        pasm.source_col = col;
        binder::SlotId passthrough_slot = slotForName(var);
        pasm.slot_id = passthrough_slot;
        emitSpec(std::move(pasm));

        if (passthrough_slot == binder::INVALID_SLOT_ID)
            continue;
        binder::SlotId canon = optimizer::getCanonicalSlot(ctx.alias_map, passthrough_slot);
        auto it = info.find(canon);
        if (it == info.end())
            continue;
        const auto& pi = it->second;

        // Object column (Construct). Emitted iff Decide allocated a fresh
        // slot (object_slot_id != source_slot_id). When source is already
        // a constructed VERTEX/EDGE, Decide aliased object_slot_id to
        // source_slot_id and we skip — the source column itself satisfies
        // the whole-object demand.
        if (pi.object_slot_id != binder::INVALID_SLOT_ID && pi.object_slot_id != pi.source_slot_id &&
            !is_deferred(pi.object_slot_id)) {
            if (!emitted_slots.count(pi.object_slot_id)) {
                bool col_is_edge = child_result.output_types[col].kind == binder::BoundTypeKind::EDGE ||
                                   child_result.output_types[col].kind == binder::BoundTypeKind::EDGE_KEY;
                ColumnSpec s;
                s.kind = col_is_edge ? ColumnSpec::Kind::ConstructEdge : ColumnSpec::Kind::ConstructVertex;
                s.output_name = peName(pi.object_slot_id);
                s.output_type = col_is_edge ? binder::BoundType::Edge() : binder::BoundType::Vertex();
                s.source_col = col;
                s.slot_id = pi.object_slot_id;
                ctx.var_slots[s.output_name] = pi.object_slot_id;
                emitSpec(std::move(s));
                emitted_slots.insert(pi.object_slot_id);
                any_load = true;
            }
        }

        // Vertex prop loads — slot_ids come straight from PEPlan.
        for (size_t i = 0; i < pi.prop_order.size(); ++i) {
            auto [lid, pid] = pi.prop_order[i];
            binder::SlotId pslot = pi.prop_slot_ids[i];
            if (emitted_slots.count(pslot) || is_deferred(pslot))
                continue;
            ColumnSpec s;
            s.kind = ColumnSpec::Kind::LoadVertexProp;
            s.label_id = lid;
            s.prop_id = pid;
            s.source_col = col;
            s.output_name = peName(pslot);
            s.slot_id = pslot;
            binder::BoundType pt = binder::BoundType::Any();
            auto def_it = ctx.label_defs.find(lid);
            if (def_it != ctx.label_defs.end()) {
                for (const auto& pd : def_it->second.properties) {
                    if (pd.id == pid) {
                        pt = propertyTypeToBoundType(pd.type);
                        break;
                    }
                }
            }
            s.output_type = pt;
            ctx.var_slots[s.output_name] = pslot;
            emitSpec(std::move(s));
            emitted_slots.insert(pslot);
            any_load = true;
        }

        // Coalesced multi-candidate vertex property loads.
        for (const auto& [prop, co] : pi.coalesce_vertices) {
            if (emitted_slots.count(co.slot_id) || is_deferred(co.slot_id))
                continue;
            ColumnSpec s;
            s.kind = ColumnSpec::Kind::LoadVertexPropCoalesce;
            s.source_col = col;
            s.output_name = peName(co.slot_id);
            s.slot_id = co.slot_id;
            s.output_type = co.type;
            s.coalesce_candidates = co.candidates;
            s.property_name = prop;
            ctx.var_slots[s.output_name] = co.slot_id;
            emitSpec(std::move(s));
            emitted_slots.insert(co.slot_id);
            any_load = true;
        }

        // Edge prop loads.
        for (size_t i = 0; i < pi.edge_prop_order.size(); ++i) {
            auto [elid, pid] = pi.edge_prop_order[i];
            binder::SlotId pslot = pi.edge_prop_slot_ids[i];
            if (emitted_slots.count(pslot) || is_deferred(pslot))
                continue;
            ColumnSpec s;
            s.kind = ColumnSpec::Kind::LoadEdgeProp;
            s.edge_label_id = elid;
            s.prop_id = pid;
            s.source_col = col;
            s.output_name = peName(pslot);
            s.slot_id = pslot;
            binder::BoundType pt = binder::BoundType::Any();
            auto def_it = ctx.edge_label_defs.find(elid);
            if (def_it != ctx.edge_label_defs.end()) {
                for (const auto& pd : def_it->second.properties) {
                    if (pd.id == pid) {
                        pt = propertyTypeToBoundType(pd.type);
                        break;
                    }
                }
            }
            s.output_type = pt;
            ctx.var_slots[s.output_name] = pslot;
            emitSpec(std::move(s));
            emitted_slots.insert(pslot);
            any_load = true;
        }

        // Vertex labels.
        if (pi.labels_slot_id != binder::INVALID_SLOT_ID && !emitted_slots.count(pi.labels_slot_id) &&
            !is_deferred(pi.labels_slot_id)) {
            ColumnSpec s;
            s.kind = ColumnSpec::Kind::LoadVertexLabels;
            s.output_name = peName(pi.labels_slot_id);
            s.output_type = binder::BoundType::List(binder::BoundType::String());
            s.source_col = col;
            s.slot_id = pi.labels_slot_id;
            ctx.var_slots[s.output_name] = pi.labels_slot_id;
            emitSpec(std::move(s));
            emitted_slots.insert(pi.labels_slot_id);
            any_load = true;
        }

        // Edge type.
        if (pi.type_slot_id != binder::INVALID_SLOT_ID && !emitted_slots.count(pi.type_slot_id) &&
            !is_deferred(pi.type_slot_id)) {
            ColumnSpec s;
            s.kind = ColumnSpec::Kind::LoadEdgeType;
            s.output_name = peName(pi.type_slot_id);
            s.output_type = binder::BoundType::String();
            s.source_col = col;
            s.slot_id = pi.type_slot_id;
            ctx.var_slots[s.output_name] = pi.type_slot_id;
            emitSpec(std::move(s));
            emitted_slots.insert(pi.type_slot_id);
            any_load = true;
        }

        // If a descendant Expand reintroduced `var` as a fresh binding,
        // the name-based slotForName above may have returned the alias-
        // chain slot. The fresh slot has its own PEPlan (from
        // collectPlanRequirements) — also emit a Construct column here
        // so RETURN-level consumers get a fully constructed object from
        // the correct source column (§6.2).
        auto fresh_it = ctx.fresh_expands.find(var);
        if (fresh_it != ctx.fresh_expands.end()) {
            binder::SlotId fresh_slot = fresh_it->second;
            binder::SlotId fresh_canon = optimizer::getCanonicalSlot(ctx.alias_map, fresh_slot);
            if (fresh_canon != passthrough_slot && fresh_canon != binder::INVALID_SLOT_ID) {
                auto fi = info.find(fresh_canon);
                if (fi != info.end() && fi->second.object_slot_id != binder::INVALID_SLOT_ID &&
                    fi->second.object_slot_id != fi->second.source_slot_id &&
                    !emitted_slots.count(fi->second.object_slot_id) && !is_deferred(fi->second.object_slot_id)) {
                    ColumnSpec s;
                    s.kind = ColumnSpec::Kind::ConstructVertex;
                    s.output_name = peName(fi->second.object_slot_id);
                    s.output_type = binder::BoundType::Vertex();
                    s.source_col = col;
                    s.slot_id = fi->second.object_slot_id;
                    ctx.var_slots[s.output_name] = fi->second.object_slot_id;
                    emitSpec(std::move(s));
                    emitted_slots.insert(fi->second.object_slot_id);
                    any_load = true;
                }
            }
        }
    }

    if (!any_load)
        return std::move(child_result);

    std::unordered_map<EdgeLabelId, std::size_t> edge_prop_counts;
    edge_prop_counts.reserve(ctx.edge_label_defs.size());
    for (const auto& [eid, def] : ctx.edge_label_defs)
        edge_prop_counts.emplace(eid, def.properties.size());
    auto op = as_late_materialize
                  ? std::unique_ptr<PhysicalOperator>(std::make_unique<LateMaterializePhysicalOp>(
                        std::move(specs), store, std::move(vertex_label_names), std::move(edge_label_names),
                        Schema(child_result.output_schema), std::vector<binder::BoundType>(child_result.output_types),
                        std::move(child_result.op), anon_label_id, std::move(edge_prop_counts)))
                  : std::unique_ptr<PhysicalOperator>(std::make_unique<ProjectionExtractPhysicalOp>(
                        std::move(specs), store, std::move(vertex_label_names), std::move(edge_label_names),
                        Schema(child_result.output_schema), std::vector<binder::BoundType>(child_result.output_types),
                        std::move(child_result.op), anon_label_id, std::move(edge_prop_counts)));
    // NB: build the layout in a local BEFORE moving output_schema into the
    // result. A braced-init-list evaluates left-to-right, so passing
    // makeSlotLayout(output_schema) after std::move(output_schema) would read
    // a moved-from (empty) schema.
    if (auto* pe = dynamic_cast<ProjectionExtractPhysicalOp*>(op.get()))
        pe->setReadOnly(ctx.read_only);
    TupleSlotLayout pe_layout = makeSlotLayout(output_schema, ctx);
    return PlanOperatorResult{std::move(op), std::move(output_schema), std::move(output_types), std::move(pe_layout)};
}

// ==================== LIMIT-boundary late materialization ====================

/// Collect every slot referenced by an expression (recursively).

/// Collect slots consumed anywhere in a logical subtree (expressions plus
/// child operators). Used to decide which slots the LIMIT's Sort/Filter side
/// still needs before the limit.

/// True when `slot` is an appended column produced by a PEPlan.
/// True when two slot ids denote the same binding through the alias chain.

/// True when a Project/Aggregate item forwards a whole graph entity. Such an
/// alias is the case a filter-boundary deferral cannot cross: the Project
/// outputs the (renamed) source slot, while the deferred Construct column is
/// re-appended under the original slot and the alias reads NULL.

/// PE columns a Filter does not read and no operator below it reads.
///
/// A Filter never increases the row count and never rewrites the passthrough
/// (VertexRef / EdgeKey) columns a PE plan sources from, so loading these
/// columns after the Filter is semantics-preserving. This is what turns
/// "expand 89k rows, materialize every pattern output, keep 262" into
/// "expand 89k rows, keep 262, materialize 262" -- or, for a sort key that the
/// Filter does not read, "read it for 7.7k instead of 53k rows".
///
/// The materialization point is installed by the caller *before* the parent
/// operator is planned, so the parent compiles against the appended layout.
/// (The 2026-10-25 filter-boundary attempt deferred the sort key but left the
/// Sort compiled against a layout without it, which sorted placeholders.)

/// True when a slot is deferred either by raw id or through its alias chain.
/// PE plans may keep the original coalesce/prop slot while the Project carries
/// its canonical slot (or vice versa); a raw set lookup alone silently keeps
/// materializing the column at the wrong boundary.
static bool isSlotInDeferredSet(const PlanContext& ctx, const std::unordered_set<binder::SlotId>& deferred,
                                binder::SlotId slot) {
    if (deferred.contains(slot))
        return true;
    const auto canonical = optimizer::getCanonicalSlot(ctx.alias_map, slot);
    return canonical != binder::INVALID_SLOT_ID && deferred.contains(canonical);
}

/// Copy the extraction plans but keep only the deferred output slots, so a
/// second dispatchProjectionExtract pass emits exactly those columns.
static optimizer::PEPlans buildDeferredPlans(const PlanContext& ctx, const optimizer::PEPlans& info,
                                             const std::unordered_set<binder::SlotId>& deferred) {
    optimizer::PEPlans subset;
    for (const auto& [canon, pi] : info) {
        optimizer::PEPlan cp = pi;
        cp.prop_order.clear();
        cp.prop_slot_ids.clear();
        for (size_t i = 0; i < pi.prop_slot_ids.size(); ++i) {
            if (!isSlotInDeferredSet(ctx, deferred, pi.prop_slot_ids[i]))
                continue;
            cp.prop_order.push_back(pi.prop_order[i]);
            cp.prop_slot_ids.push_back(pi.prop_slot_ids[i]);
        }
        cp.edge_prop_order.clear();
        cp.edge_prop_slot_ids.clear();
        for (size_t i = 0; i < pi.edge_prop_slot_ids.size(); ++i) {
            if (!isSlotInDeferredSet(ctx, deferred, pi.edge_prop_slot_ids[i]))
                continue;
            cp.edge_prop_order.push_back(pi.edge_prop_order[i]);
            cp.edge_prop_slot_ids.push_back(pi.edge_prop_slot_ids[i]);
        }
        for (auto it = cp.coalesce_vertices.begin(); it != cp.coalesce_vertices.end();) {
            if (isSlotInDeferredSet(ctx, deferred, it->second.slot_id))
                ++it;
            else
                it = cp.coalesce_vertices.erase(it);
        }
        if (!isSlotInDeferredSet(ctx, deferred, cp.object_slot_id))
            cp.object_slot_id = binder::INVALID_SLOT_ID;
        if (!isSlotInDeferredSet(ctx, deferred, cp.labels_slot_id))
            cp.labels_slot_id = binder::INVALID_SLOT_ID;
        if (!isSlotInDeferredSet(ctx, deferred, cp.type_slot_id))
            cp.type_slot_id = binder::INVALID_SLOT_ID;
        if (cp.prop_slot_ids.empty() && cp.edge_prop_slot_ids.empty() && cp.coalesce_vertices.empty() &&
            cp.object_slot_id == binder::INVALID_SLOT_ID && cp.labels_slot_id == binder::INVALID_SLOT_ID &&
            cp.type_slot_id == binder::INVALID_SLOT_ID)
            continue;
        subset.emplace(canon, std::move(cp));
    }
    return subset;
}

PlanOperatorResult materializeDeferred(PlanOperatorResult&& input, PlanContext& ctx,
                                       const std::unordered_set<binder::SlotId>& deferred, IAsyncGraphDataStore& store,
                                       bool as_late_materialize) {
    auto subset = buildDeferredPlans(ctx, ctx.extraction_info, deferred);
    auto saved_info = std::move(ctx.extraction_info);
    auto saved_deferred = std::move(ctx.deferred_slots);
    ctx.extraction_info = std::move(subset);
    ctx.deferred_slots.reset();
    auto result = dispatchProjectionExtract(std::move(input), store, ctx, as_late_materialize);
    ctx.extraction_info = std::move(saved_info);
    ctx.deferred_slots = std::move(saved_deferred);
    return result;
}

PlanOperatorResult materializeDeferredAfterLimit(PlanOperatorResult&& limit_result, PlanContext& ctx,
                                                 const std::unordered_set<binder::SlotId>& deferred,
                                                 IAsyncGraphDataStore& store) {
    return materializeDeferred(std::move(limit_result), ctx, deferred, store, /*as_late_materialize=*/true);
}

/// Resolve the runtime representation kind of a direct entity reference from
/// the already-planned child. Forwarded entities may still be VERTEX_REF /
/// EDGE_KEY when no whole-object demand forced construction; carrying the
/// semantic VERTEX/EDGE type in the output metadata would make downstream
/// operators store a ref into a VertexValue column (and silently lose it).
std::optional<binder::BoundTypeKind> actualRefKind(const binder::BoundExpression& expr,
                                                   const PlanOperatorResult& child) {
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string name;
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr)) {
        slot = cr->slot_id;
        name = cr->name;
    } else if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr)) {
        name = vr->name;
    } else {
        return std::nullopt;
    }
    if (slot != binder::INVALID_SLOT_ID) {
        int idx = child.slot_layout.getColumnIndex(slot);
        if (idx >= 0 && static_cast<size_t>(idx) < child.output_types.size())
            return child.output_types[idx].kind;
    }
    if (!name.empty()) {
        for (size_t i = 0; i < child.output_schema.size() && i < child.output_types.size(); ++i) {
            if (child.output_schema[i] == name)
                return child.output_types[i].kind;
        }
    }
    return std::nullopt;
}

/// Slot of a direct entity reference, if it carries one.
binder::SlotId directRefSlot(const binder::BoundExpression& expr, const PlanContext& ctx) {
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr))
        return cr->slot_id;
    if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr)) {
        if (vr->name.empty())
            return binder::INVALID_SLOT_ID;
        return ctx.resolver().canonicalForName(vr->name);
    }
    return binder::INVALID_SLOT_ID;
}

/// True when `slot` is a ProjectionExtract-constructed object column. Such a
/// column holds a VertexValue/EdgeValue even if an upstream operator's stale
/// output_types still says VERTEX_REF; downgrading its metadata would make the
/// next operator store the object into a topology column and lose it.
bool isConstructedObjectSlot(const PlanContext& ctx, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return false;
    for (const auto& [canon, plan] : ctx.extraction_info) {
        (void)canon;
        if (plan.object_slot_id == slot)
            return true;
    }
    return false;
}

/// Keep a semantic graph type only when the column still holds a constructed
/// object. A topology-stage source (or ANY) is the accurate metadata.
binder::BoundType representationType(const binder::BoundType& declared, binder::BoundTypeKind actual) {
    if (declared.kind == actual || !binder::isSemanticGraphKind(declared.kind))
        return declared;
    switch (actual) {
    case binder::BoundTypeKind::VERTEX:
        return binder::BoundType::Vertex();
    case binder::BoundTypeKind::VERTEX_REF:
        return binder::BoundType::VertexRef();
    case binder::BoundTypeKind::EDGE:
        return binder::BoundType::Edge();
    case binder::BoundTypeKind::EDGE_KEY:
        return binder::BoundType::EdgeKey();
    case binder::BoundTypeKind::PATH:
        return binder::BoundType::Path();
    case binder::BoundTypeKind::PATH_TOPOLOGY:
        return binder::BoundType::PathTopology();
    case binder::BoundTypeKind::ANY:
        return binder::BoundType::Any();
    default:
        return declared;
    }
}

} // namespace compute
} // namespace eugraph
