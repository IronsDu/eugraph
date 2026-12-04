#include "query/physical_plan/explain/explain_symbols.hpp"

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/physical_plan/explain/explain.hpp"

#include <string>
#include <utility>

namespace eugraph {
namespace compute {

ExplainSymbolMap buildExplainSymbols(const std::unordered_map<std::string, binder::SlotId>& var_slots,
                                     const optimizer::SplitPEPlans& split_pe_plans,
                                     const std::unordered_map<LabelId, LabelDef>& label_defs,
                                     const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs,
                                     const binder::SlotSemanticMap* slot_semantics) {
    std::unordered_map<binder::SlotId, std::string> owner;
    for (const auto& [name, slot] : var_slots)
        if (slot != binder::INVALID_SLOT_ID)
            owner.emplace(slot, name);
    auto propertyName = [&](LabelId label, uint16_t prop) -> std::string {
        auto it = label_defs.find(label);
        if (it != label_defs.end())
            for (const auto& pd : it->second.properties)
                if (pd.id == prop)
                    return pd.name;
        // Base-label properties are not repeated on every derived label. Fall
        // back to the whole label table before exposing an opaque <prop#N>.
        for (const auto& [_, def] : label_defs) {
            for (const auto& pd : def.properties)
                if (pd.id == prop)
                    return pd.name;
        }
        return "<prop#" + std::to_string(prop) + ">";
    };
    auto edgePropertyName = [&](EdgeLabelId label, uint16_t prop) -> std::string {
        auto it = edge_label_defs.find(label);
        if (it != edge_label_defs.end())
            for (const auto& pd : it->second.properties)
                if (pd.id == prop)
                    return pd.name;
        for (const auto& [_, def] : edge_label_defs) {
            for (const auto& pd : def.properties)
                if (pd.id == prop)
                    return pd.name;
        }
        return "<eprop#" + std::to_string(prop) + ">";
    };
    ExplainSymbolMap symbols;
    auto put = [&](binder::SlotId slot, ExplainSymbol sym) {
        if (slot != binder::INVALID_SLOT_ID)
            symbols.emplace(slot, std::move(sym));
    };
    for (const auto& [source_slot, plan] : split_pe_plans.all) {
        (void)source_slot;
        std::string var;
        auto oit = owner.find(plan.source_slot_id);
        if (oit != owner.end())
            var = explainVariableName(oit->second);
        // The global name map keeps only one slot per name, so a shadowed
        // binding loses its name here. Slot semantics is slot-keyed and keeps
        // the binder-assigned variable name for every binding.
        if (var.empty() && slot_semantics != nullptr) {
            auto sit = slot_semantics->find(plan.source_slot_id);
            if (sit != slot_semantics->end() && !sit->second.name.empty())
                var = explainVariableName(sit->second.name);
        }
        if (plan.object_slot_id != binder::INVALID_SLOT_ID && !var.empty()) {
            ExplainSymbol sym;
            sym.kind = ExplainSymbol::Kind::WholeObject;
            sym.display = var;
            sym.variable = var;
            sym.internal = plan.object_slot_id != plan.source_slot_id;
            put(plan.object_slot_id, std::move(sym));
        }
        for (size_t i = 0; i < plan.prop_slot_ids.size() && i < plan.prop_order.size(); ++i) {
            const auto& [label, prop] = plan.prop_order[i];
            std::string pname = propertyName(label, prop);
            ExplainSymbol sym;
            sym.kind = ExplainSymbol::Kind::Property;
            sym.property = pname;
            sym.variable = var;
            sym.label = label;
            sym.prop_id = prop;
            sym.display = var.empty() ? pname : var + "." + pname;
            sym.internal = true;
            put(plan.prop_slot_ids[i], std::move(sym));
        }
        for (size_t i = 0; i < plan.edge_prop_slot_ids.size() && i < plan.edge_prop_order.size(); ++i) {
            const auto& [label, prop] = plan.edge_prop_order[i];
            std::string pname = edgePropertyName(label, prop);
            ExplainSymbol sym;
            sym.kind = ExplainSymbol::Kind::Property;
            sym.property = pname;
            sym.variable = var;
            sym.label = INVALID_LABEL_ID;
            sym.prop_id = prop;
            sym.display = var.empty() ? sym.property : var + "." + sym.property;
            sym.internal = true;
            put(plan.edge_prop_slot_ids[i], std::move(sym));
        }
        if (plan.labels_slot_id != binder::INVALID_SLOT_ID) {
            ExplainSymbol sym;
            sym.kind = ExplainSymbol::Kind::VertexLabels;
            sym.display = var.empty() ? "labels" : "labels(" + var + ")";
            sym.variable = var;
            sym.internal = true;
            put(plan.labels_slot_id, std::move(sym));
        }
        if (plan.type_slot_id != binder::INVALID_SLOT_ID) {
            ExplainSymbol sym;
            sym.kind = ExplainSymbol::Kind::EdgeType;
            sym.display = var.empty() ? "type" : "type(" + var + ")";
            sym.variable = var;
            sym.internal = true;
            put(plan.type_slot_id, std::move(sym));
        }
        for (const auto& [pname, co] : plan.coalesce_vertices) {
            ExplainSymbol sym;
            sym.kind = ExplainSymbol::Kind::Coalesced;
            sym.property = pname;
            sym.variable = var;
            sym.display = var.empty() ? pname : var + "." + pname;
            sym.internal = true;
            put(co.slot_id, std::move(sym));
        }
    }
    return symbols;
}

} // namespace compute
} // namespace eugraph
