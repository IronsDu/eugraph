#include "query/optimizer/extraction/pe_plan_builder.hpp"
#include "query/optimizer/analysis/property_demand.hpp"
#include "query/optimizer/extraction/materialization_boundary.hpp"

namespace eugraph {
namespace optimizer {

PEPlans buildExtractionInfo(const PlanRequirements& reqs, const SourceTypes& source_types,
                            binder::SlotAllocator& alloc) {
    PEPlans plans;
    for (const auto& [slot, r] : reqs) {
        if (r.empty())
            continue;

        PEPlan pi;
        pi.source_slot_id = slot;
        // Created/Merged entities already arrive as VertexValue/EdgeValue; a
        // labels/type column is only needed for topology sources that would
        // otherwise have to construct the object. In particular, CREATE nodes
        // never get a ProjectionExtract above them, so allocating a labels slot
        // here would rewrite labels(n) to a column that does not exist.
        auto source_type_it = source_types.find(slot);
        const bool source_already_object =
            source_type_it != source_types.end() && (source_type_it->second == binder::BoundTypeKind::VERTEX ||
                                                     source_type_it->second == binder::BoundTypeKind::EDGE);

        // A created/merged entity arrives as a full VertexValue/EdgeValue and
        // never gets a ProjectionExtract above it, so every property access on
        // it must stay a runtime access on that object column. Publishing flat
        // per-label property slots here would point at columns that are never
        // emitted (e.g. `WITH m.id AS m` read NULL).
        if (source_already_object) {
            pi.object_slot_id = pi.source_slot_id;
            plans[slot] = std::move(pi);
            continue;
        }

        if (r.need_whole_vertex || r.need_whole_edge) {
            if (source_already_object) {
                pi.object_slot_id = pi.source_slot_id;
            } else {
                pi.object_slot_id = alloc.nextInternal();
            }
            // A whole-vertex Construct column must carry every property of the
            // entity (RETURN n, path elements, dynamic property access). The
            // precise property list in r.vertex_props is only for flat
            // per-label loads / coalesced property columns, not for limiting
            // full vertex construction.
            plans[slot] = std::move(pi);
            continue;
        }

        pi.prop_order = r.vertex_props;
        pi.prop_slot_ids.reserve(pi.prop_order.size());
        pi.prop_strong.reserve(pi.prop_order.size());
        pi.prop_declared_count.reserve(pi.prop_order.size());
        for (size_t i = 0; i < pi.prop_order.size(); ++i) {
            pi.prop_slot_ids.push_back(alloc.nextInternal());
            auto it = r.prop_strong.find(pi.prop_order[i]);
            pi.prop_strong.push_back(it != r.prop_strong.end() && it->second);
            auto cit = r.prop_declared_count.find(pi.prop_order[i]);
            pi.prop_declared_count.push_back(cit != r.prop_declared_count.end() ? cit->second : 0);
        }

        pi.edge_prop_order = r.edge_props;
        pi.edge_prop_slot_ids.reserve(pi.edge_prop_order.size());
        for (size_t i = 0; i < pi.edge_prop_order.size(); ++i)
            pi.edge_prop_slot_ids.push_back(alloc.nextInternal());

        for (const auto& [prop, candidates] : r.coalesce_vertex_props) {
            PEPlan::CoalesceVertex co;
            co.candidates = candidates;
            co.slot_id = alloc.nextInternal();
            co.type = binder::BoundType::Any();
            pi.coalesce_vertices[prop] = std::move(co);
        }

        if (r.need_vertex_labels && !source_already_object)
            pi.labels_slot_id = alloc.nextInternal();
        if (r.need_edge_type)
            pi.type_slot_id = alloc.nextInternal();

        plans[slot] = std::move(pi);
    }
    return plans;
}

SplitPEPlans buildExtractionPlans(const PlanRequirements& reqs, const SourceTypes& source_types,
                                  const PropertyDemand& demand, binder::SlotAllocator& alloc) {
    auto all = buildExtractionInfo(reqs, source_types, alloc);
    auto split = splitPEPlans(all, demand, {});
    split.all = std::move(all);
    return split;
}

} // namespace optimizer
} // namespace eugraph
