#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

std::variant<PlanOperatorResult, std::string>
PhysicalPlanner::planIndexJoin(binder::BoundIndexJoinOp& ij, IAsyncGraphDataStore& store, IAsyncGraphMetaStore& meta,
                               PlanContext& ctx, Schema, const std::vector<binder::BoundType>&,
                               const DeferredSlotSet* deferred) {
    Schema empty;
    std::vector<binder::BoundType> et;
    auto lr_res = planBoundOperator(ij.left, store, meta, ctx, empty, et, deferred);
    if (std::holds_alternative<std::string>(lr_res))
        return std::get<std::string>(lr_res);
    auto lr = extractChildResult(std::move(lr_res));
    int lk = findColumn(lr.output_schema, ij.source_variable);
    if (lk < 0)
        return "IndexJoin: source missing";
    std::string alias = "index_join_source";
    while (findColumn(lr.output_schema, alias) >= 0)
        alias += "_";
    auto rd = [](cypher::RelationshipDirection d) {
        if (d == cypher::RelationshipDirection::LEFT_TO_RIGHT)
            return cypher::RelationshipDirection::RIGHT_TO_LEFT;
        if (d == cypher::RelationshipDirection::RIGHT_TO_LEFT)
            return cypher::RelationshipDirection::LEFT_TO_RIGHT;
        return cypher::RelationshipDirection::UNDIRECTED;
    };

    std::unique_ptr<PhysicalOperator> rev;
    Schema rs{ij.target_variable};
    std::vector<binder::BoundType> rt{binder::BoundType::VertexRef()};
    IndexScanValuesPhysicalOp* dynamic_scan = nullptr;
    uint32_t dynamic_key_col = 0;

    if (ij.dynamic_key) {
        int kc = findColumn(lr.output_schema, ij.dynamic_key_variable);
        if (kc < 0 || static_cast<size_t>(kc) >= lr.output_types.size())
            return "IndexJoin: key missing";
        dynamic_key_col = static_cast<uint32_t>(kc);

        auto scan = std::make_unique<IndexScanValuesPhysicalOp>(
            ij.target_variable, ij.index_id, store, std::vector<binder::BoundType>{binder::BoundType::VertexRef()},
            Schema{ij.target_variable}, ctx.schema);
        scan->setOutputSchema(Schema{ij.target_variable},
                              std::vector<binder::BoundType>{binder::BoundType::VertexRef()});
        dynamic_scan = scan.get();
        std::unique_ptr<PhysicalOperator> ch = std::move(scan);
        Schema cs{ij.target_variable};
        std::vector<binder::BoundType> ct{binder::BoundType::VertexRef()};
        std::string cv = ij.target_variable;
        for (size_t i = 0; i < ij.chain.size(); ++i) {
            const auto& e = ij.chain[i];
            std::string nx = (i + 1 == ij.chain.size()) ? alias : e.src_variable;
            Schema in = cs;
            std::vector<LabelId> dl;
            if (i + 1 < ij.chain.size())
                dl = ij.chain[i + 1].dst_label_ids;
            if (!e.edge_variable.empty()) {
                cs.push_back(e.edge_variable);
                ct.push_back(binder::BoundType::EdgeKey());
            }
            cs.push_back(nx);
            ct.push_back(binder::BoundType::VertexRef());
            // Synthesized reverse-chain Expand: no logical-plan node exists,
            // so keep the unknown-cardinality fetch budget (pre-V4 behavior).
            ch = std::make_unique<ExpandPhysicalOp>(
                cv, nx, e.edge_variable, e.edge_label_ids, rd(e.direction), store, std::move(in), ct, std::move(ch),
                std::unordered_map<LabelId, std::vector<uint16_t>>{}, std::vector<uint16_t>{}, dl, false, false, -1, -1,
                std::vector<EdgeLabelId>{}, false, false, false, false, optimizer::kUnknownDstLabelFetchBudget,
                ctx.read_only);
            cv = std::move(nx);
        }
        ch->setOutputSchema(cs, ct);
        rev = std::move(ch);
        rs = std::move(cs);
        rt = std::move(ct);
    } else {
        auto mode = ij.equality ? IndexScanPhysicalOp::ScanMode::EQUALITY : IndexScanPhysicalOp::ScanMode::RANGE;
        std::vector<PropertyValue> eq;
        if (ij.equality)
            eq.push_back(*ij.equality);
        std::optional<std::vector<PropertyValue>> lo, hi;
        if (ij.lower)
            lo = std::vector<PropertyValue>{*ij.lower};
        if (ij.upper)
            hi = std::vector<PropertyValue>{*ij.upper};
        auto scan = std::make_unique<IndexScanPhysicalOp>(
            ij.target_variable, ij.index_id, std::vector<uint16_t>{ij.index_prop}, mode, std::move(eq), lo, hi,
            std::vector<binder::BoundType>{binder::BoundType::VertexRef()}, store, ctx.schema, 0, ij.lower_inclusive,
            ij.upper_inclusive);
        scan->setOutputSchema(Schema{ij.target_variable},
                              std::vector<binder::BoundType>{binder::BoundType::VertexRef()});
        std::unique_ptr<PhysicalOperator> ch = std::move(scan);
        Schema cs{ij.target_variable};
        std::vector<binder::BoundType> ct{binder::BoundType::VertexRef()};
        std::string cv = ij.target_variable;
        for (size_t i = 0; i < ij.chain.size(); ++i) {
            const auto& e = ij.chain[i];
            std::string nx = (i + 1 == ij.chain.size()) ? alias : e.src_variable;
            Schema in = cs;
            std::vector<LabelId> dl;
            if (i + 1 < ij.chain.size())
                dl = ij.chain[i + 1].dst_label_ids;
            if (!e.edge_variable.empty()) {
                cs.push_back(e.edge_variable);
                ct.push_back(binder::BoundType::EdgeKey());
            }
            cs.push_back(nx);
            ct.push_back(binder::BoundType::VertexRef());
            // Synthesized reverse-chain Expand: no logical-plan node exists,
            // so keep the unknown-cardinality fetch budget (pre-V4 behavior).
            ch = std::make_unique<ExpandPhysicalOp>(
                cv, nx, e.edge_variable, e.edge_label_ids, rd(e.direction), store, std::move(in), ct, std::move(ch),
                std::unordered_map<LabelId, std::vector<uint16_t>>{}, std::vector<uint16_t>{}, dl, false, false, -1, -1,
                std::vector<EdgeLabelId>{}, false, false, false, false, optimizer::kUnknownDstLabelFetchBudget,
                ctx.read_only);
            cv = std::move(nx);
        }
        ch->setOutputSchema(cs, ct);
        rev = std::move(ch);
        rs = std::move(cs);
        rt = std::move(ct);
    }

    int rk = findColumn(rs, alias);
    if (rk < 0)
        return "IndexJoin: reverse key missing";
    Schema js = lr.output_schema;
    js.insert(js.end(), rs.begin(), rs.end());
    auto jt = lr.output_types;
    jt.insert(jt.end(), rt.begin(), rt.end());
    TupleSlotLayout lay = lr.slot_layout;
    lay.merge(makeSlotLayout(rs, ctx));

    if (ij.dynamic_key) {
        auto op = std::make_unique<DynamicIndexJoinPhysicalOp>(
            std::move(lr.op), std::move(rev), dynamic_scan, static_cast<uint32_t>(lk), dynamic_key_col,
            static_cast<uint32_t>(rk), lr.output_schema, rs, std::vector<binder::BoundType>(jt), js,
            optimizer::joinBuildRowBudget());
        op->setEvalContext(ctx.eval_ctx);
        op->setSlotLayout(lay);
        auto result = PlanOperatorResult{std::move(op), std::move(js), std::move(jt), std::move(lay)};
        return dispatchProjectionExtract(std::move(result), store, ctx, false, deferred);
    }

    auto join = std::make_unique<HashJoinPhysicalOp>(
        std::move(lr.op), std::move(rev), std::vector<uint32_t>{static_cast<uint32_t>(lk)},
        std::vector<uint32_t>{static_cast<uint32_t>(rk)}, std::vector<binder::BoundType>(jt), js, ij.build_left,
        optimizer::joinBuildRowBudget());
    join->setEvalContext(ctx.eval_ctx);
    auto result = PlanOperatorResult{std::move(join), std::move(js), std::move(jt), std::move(lay)};
    return dispatchProjectionExtract(std::move(result), store, ctx, false, deferred);
}

/// Traversal direction of the edge step when walking from the probe's scanned
/// destination vertex back to the join variable. `BoundIndexProbeOp::direction`
/// is expressed in the original pattern's (source -> target) orientation, so the
/// reverse traversal flips it.
static cypher::RelationshipDirection reverseProbeDirection(cypher::RelationshipDirection direction) {
    switch (direction) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        return cypher::RelationshipDirection::RIGHT_TO_LEFT;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        return cypher::RelationshipDirection::LEFT_TO_RIGHT;
    case cypher::RelationshipDirection::UNDIRECTED:
        return cypher::RelationshipDirection::UNDIRECTED;
    }
    return cypher::RelationshipDirection::UNDIRECTED;
}

std::variant<PlanOperatorResult, std::string>
PhysicalPlanner::planIndexProbeJoin(binder::BoundIndexProbeJoinOp& probe_join, IAsyncGraphDataStore& store,
                                    IAsyncGraphMetaStore& meta, PlanContext& ctx, Schema input_schema,
                                    const std::vector<binder::BoundType>& input_types,
                                    const DeferredSlotSet* deferred) {
    const binder::BoundIndexProbeOp& probe = probe_join.probe;
    if (probe.index_id == 0 || probe.index_property_name.empty())
        return std::string("IndexProbeJoin: probe descriptor has no resolved index");
    if (probe.target_label_ids.size() != 1)
        return std::string("IndexProbeJoin: probe needs exactly one destination label");

    // 1. Anchor: the complete pre-existing left pipeline, planned verbatim.
    auto anchor_result = planBoundOperator(probe_join.anchor, store, meta, ctx, input_schema, input_types, deferred);
    if (std::holds_alternative<std::string>(anchor_result))
        return std::get<std::string>(anchor_result);
    auto anchor = extractChildResult(std::move(anchor_result));
    ensureSlotLayout(anchor, ctx);

    const int left_key = findColumn(anchor.output_schema, probe.source_variable);
    if (left_key < 0)
        return std::string("IndexProbeJoin: anchor does not produce '") + probe.source_variable + "'";

    // 2. Probe: index range scan of the destination label followed by one edge
    //    step back to the join variable. Reusing the normal operator tree keeps
    //    label filtering, direction handling, layout and property-extract
    //    dispatch in the existing lowering instead of duplicating them here.
    binder::BoundLabelScanOp index_scan;
    index_scan.variable = probe.target_variable;
    index_scan.column_index = 0;
    index_scan.slot_id = probe.target_slot_id;
    index_scan.label_ids = {probe.target_label_ids.front()};
    index_scan.index_scan = true;
    index_scan.index_id = probe.index_id;
    if (probe.index_prop != 0)
        index_scan.index_prop_ids = {probe.index_prop};
    if (probe.equality)
        index_scan.index_eq_values = {*probe.equality};
    index_scan.index_lower = probe.lower;
    index_scan.index_upper = probe.upper;
    index_scan.index_lower_inclusive = probe.lower_inclusive;
    index_scan.index_upper_inclusive = probe.upper_inclusive;
    index_scan.reverse_scan = probe.reverse_scan;

    // The probe stream re-derives the join variable; give it a private column
    // name so the join output does not contain two columns for one SlotId.
    std::string source_alias = "index_probe_source";
    while (findColumn(anchor.output_schema, source_alias) >= 0)
        source_alias += "_";

    auto expand = std::make_unique<binder::BoundExpandOp>();
    expand->src_variable = probe.target_variable;
    expand->src_column_index = 0;
    expand->edge_variable = probe.edge_variable;
    expand->edge_column_index = 0;
    expand->dst_variable = source_alias;
    expand->dst_column_index = 0;
    expand->edge_label_ids = probe.edge_label_ids;
    expand->direction = reverseProbeDirection(probe.direction);
    expand->child = std::move(index_scan);

    Schema probe_input_schema;
    std::vector<binder::BoundType> probe_input_types;
    binder::BoundLogicalOperator probe_tree = std::move(expand);
    auto probe_result =
        planBoundOperator(probe_tree, store, meta, ctx, probe_input_schema, probe_input_types, deferred);
    if (std::holds_alternative<std::string>(probe_result))
        return std::get<std::string>(probe_result);
    auto probe_plan = extractChildResult(std::move(probe_result));
    ensureSlotLayout(probe_plan, ctx);

    const int right_key = findColumn(probe_plan.output_schema, source_alias);
    if (right_key < 0)
        return std::string("IndexProbeJoin: probe did not produce its join column");

    // 3. Hash join on the source variable. Which side feeds the hash table is
    //    the optimizer's candidate decision (build_left); lowering only
    //    forwards it. The anchor is not necessarily small (e.g. a label scan of
    //    every message), so this must not be re-decided here.
    Schema output_schema = anchor.output_schema;
    output_schema.insert(output_schema.end(), probe_plan.output_schema.begin(), probe_plan.output_schema.end());
    auto output_types = anchor.output_types;
    output_types.insert(output_types.end(), probe_plan.output_types.begin(), probe_plan.output_types.end());
    TupleSlotLayout layout = anchor.slot_layout;
    layout.merge(probe_plan.slot_layout);

    bool build_left = true;
    if (auto it = ctx.chosen_probe_join_build_left.find(&probe_join); it != ctx.chosen_probe_join_build_left.end())
        build_left = it->second;
    auto join = std::make_unique<HashJoinPhysicalOp>(
        std::move(anchor.op), std::move(probe_plan.op), std::vector<uint32_t>{static_cast<uint32_t>(left_key)},
        std::vector<uint32_t>{static_cast<uint32_t>(right_key)}, output_types, output_schema, build_left,
        optimizer::joinBuildRowBudget());
    join->setEvalContext(ctx.eval_ctx);
    PlanOperatorResult result{std::move(join), std::move(output_schema), std::move(output_types), std::move(layout)};
    return dispatchProjectionExtract(std::move(result), store, ctx, false, deferred);
}

} // namespace compute
} // namespace eugraph
