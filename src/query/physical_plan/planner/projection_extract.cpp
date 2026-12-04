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
                                             PlanContext& ctx, bool as_late_materialize,
                                             const DeferredSlotSet* deferred) {
    // A PE-wrapped child never travels back through extractChildResult, so its
    // physical operator would keep an empty schema/layout and compile-time
    // slot resolution above it would fall back to the global name map. Publish
    // the planned identity on the child before wrapping it.
    child_result = extractChildResult(std::move(child_result));
    const auto& info = ctx.extraction_info;
    if (info.empty())
        return std::move(child_result);

    auto is_deferred = [&ctx, deferred](binder::SlotId sid) {
        if (deferred == nullptr)
            return false;
        if (deferred->contains(sid))
            return true;
        auto canonical = optimizer::getCanonicalSlot(ctx.alias_map, sid);
        return canonical != binder::INVALID_SLOT_ID && deferred->contains(canonical);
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

    // The identity of an input column is the slot the child published for its
    // physical position. Falling back to the name map here re-introduces the
    // shadowed-name bug the plan just got rid of (two bindings named `tag`
    // share one global name→slot entry). Name lookup is only a fallback for
    // children that do not publish an aligned layout.
    const bool layout_aligned = child_result.slot_layout.size() == input_cols;
    auto inputSlotAt = [&](size_t col) -> binder::SlotId {
        if (layout_aligned) {
            binder::SlotId sid = child_result.slot_layout.slotAt(col);
            if (sid != binder::INVALID_SLOT_ID)
                return sid;
        }
        return slotForName(child_result.output_schema[col]);
    };

    // dedup across multiple PE calls in same pipeline — keyed by slot_id
    std::set<binder::SlotId> emitted_slots;
    for (size_t col = 0; col < input_cols; ++col) {
        binder::SlotId sid = inputSlotAt(col);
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
        binder::SlotId passthrough_slot = inputSlotAt(col);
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
    }

    if (!any_load)
        return std::move(child_result);

    std::unordered_map<EdgeLabelId, std::size_t> edge_prop_counts;
    edge_prop_counts.reserve(ctx.edge_label_defs.size());
    for (const auto& [eid, def] : ctx.edge_label_defs)
        edge_prop_counts.emplace(eid, def.properties.size());
    // The output layout is exactly the per-spec slot list: passthrough keeps
    // the child's binder slot, appended columns carry the PEPlan slots. Going
    // back through makeSlotLayout (name → global slot) would re-key the
    // passthrough column to whichever binding owns the name last.
    // Build it BEFORE `specs` is moved into the operator.
    TupleSlotLayout pe_layout;
    for (const auto& spec : specs)
        pe_layout.append(spec.slot_id);
    auto op = as_late_materialize
                  ? std::unique_ptr<PhysicalOperator>(std::make_unique<LateMaterializePhysicalOp>(
                        std::move(specs), store, std::move(vertex_label_names), std::move(edge_label_names),
                        Schema(child_result.output_schema), std::vector<binder::BoundType>(child_result.output_types),
                        std::move(child_result.op), anon_label_id, std::move(edge_prop_counts)))
                  : std::unique_ptr<PhysicalOperator>(std::make_unique<ProjectionExtractPhysicalOp>(
                        std::move(specs), store, std::move(vertex_label_names), std::move(edge_label_names),
                        Schema(child_result.output_schema), std::vector<binder::BoundType>(child_result.output_types),
                        std::move(child_result.op), anon_label_id, std::move(edge_prop_counts)));
    if (auto* pe = dynamic_cast<ProjectionExtractPhysicalOp*>(op.get()))
        pe->setReadOnly(ctx.read_only);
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
    ctx.extraction_info = std::move(subset);
    // Materialize exactly this deferred subset: dispatch with no active
    // boundary, otherwise it would skip the columns we are emitting.
    auto result = dispatchProjectionExtract(std::move(input), store, ctx, as_late_materialize, nullptr);
    ctx.extraction_info = std::move(saved_info);
    return result;
}

PlanOperatorResult materializeDeferredAfterLimit(PlanOperatorResult&& limit_result, PlanContext& ctx,
                                                 const std::unordered_set<binder::SlotId>& deferred,
                                                 IAsyncGraphDataStore& store) {
    return materializeDeferred(std::move(limit_result), ctx, deferred, store, /*as_late_materialize=*/true);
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

} // namespace compute
} // namespace eugraph
