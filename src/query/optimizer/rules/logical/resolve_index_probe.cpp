#include "query/optimizer/rules/logical/resolve_index_probe.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"

#include <cstdlib>
#include <limits>
#include <spdlog/spdlog.h>

namespace eugraph {
namespace optimizer {

namespace {

/// Resolve the property id of `name` on `label`, or INVALID_PROPERTY id when the
/// label does not declare it.
std::optional<uint16_t> propertyIdOf(const LabelDef& label, const std::string& name) {
    for (const auto& property : label.properties) {
        if (property.name == name)
            return property.id;
    }
    return std::nullopt;
}

/// Pick the single accessor index on `probe.index_property_name` that a weak
/// property access may use. Same constraints as the explicit single-label path.
const LabelDef::IndexDef* resolveAccessorIndex(const LabelDef& label, const std::string& property_name) {
    for (const auto& index : label.indexes) {
        if (index.index_id == 0 || index.state != IndexState::PUBLIC || index.encoding_version != 2 ||
            index.accessors.size() != 1)
            continue;
        const auto& accessor = index.accessors.front();
        if (accessor.property_name != property_name)
            continue;
        // Weak property access is served by weak accessors; a strong accessor
        // indexes only its declared label's column (strong-weak-hybrid.md §7).
        if (accessor.is_strong)
            continue;
        return &index;
    }
    return nullptr;
}

std::vector<std::unique_ptr<GroupExpr>> makeResolvedProbe(GroupExpr& expr, const binder::BoundIndexProbeOp& probe,
                                                          LabelId label_id, const LabelDef& label,
                                                          const LabelDef::IndexDef& index, uint16_t prop_id) {
    auto resolved = std::make_unique<binder::BoundIndexProbeOp>(probe);
    resolved->index_id = index.index_id;
    resolved->target_label_ids = {label_id};
    resolved->index_prop = prop_id;
    // Keep the inferred candidate set as provenance for EXPLAIN/debug; it no
    // longer drives resolution and must not affect descriptor equality of two
    // resolved plans that point at the same index.
    resolved->target_candidate_labels.clear();
    (void)label;
    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(
        std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(resolved), std::vector<GroupId>{}));
    return result;
}

} // namespace

PatternNode ResolveIndexProbeRule::pattern() const {
    return {OptNodeType::IndexProbe, {}};
}

std::vector<std::unique_ptr<GroupExpr>> ResolveIndexProbeRule::substitute(GroupExpr& expr, Memo& memo) const {
    const auto* probe_ptr = std::get_if<std::unique_ptr<binder::BoundIndexProbeOp>>(&expr.op);
    if (!probe_ptr || !*probe_ptr)
        return {};
    const binder::BoundIndexProbeOp& probe = **probe_ptr;
    if (probe.index_id != 0 || probe.index_property_name.empty())
        return {};

    const catalog::Catalog* catalog = memo.getCatalog();
    if (catalog == nullptr)
        return {};

    // Existing path: an explicit single target label.
    if (probe.target_label_ids.size() == 1) {
        const LabelId target_label = probe.target_label_ids.front();
        auto label_it = catalog->allLabels().find(target_label);
        if (label_it == catalog->allLabels().end())
            return {};
        const auto* index = resolveAccessorIndex(label_it->second, probe.index_property_name);
        if (index == nullptr)
            return {};
        // A derived parent label may not redeclare the property in its own
        // property list (Message vs Post/Comment). index_prop == 0 tells
        // lowering to use the index accessor's own property id, which is what
        // the pre-derived-label explicit path effectively did.
        const uint16_t prop_id = propertyIdOf(label_it->second, probe.index_property_name).value_or(0);
        return makeResolvedProbe(expr, probe, target_label, label_it->second, *index, prop_id);
    }

    // Derived-label path: the binder inferred a set of possible labels from the
    // pattern's typed edge endpoints. Resolve when one indexed parent label
    // covers every candidate (the imported derived-label contract). We never
    // guess a label that is not an ancestor of the whole candidate set.
    static const bool probe_debug = std::getenv(config::kEnvPlanDebug) != nullptr;
    if (probe.target_candidate_labels.empty() || !catalog->hasDerivedLabels()) {
        if (probe_debug)
            spdlog::info("[PROBE] unresolved target={} candidates={} derived={}", probe.target_variable,
                         probe.target_candidate_labels.size(), catalog->hasDerivedLabels());
        return {};
    }

    if (probe_debug) {
        std::string names;
        for (LabelId candidate : probe.target_candidate_labels) {
            const LabelDef* def = catalog->lookupLabel(candidate);
            names += " " + (def ? def->name : std::to_string(candidate));
        }
        spdlog::info("[PROBE] coverage start target={} candidates=[{}]", probe.target_variable, names);
    }

    LabelId best_label = INVALID_LABEL_ID;
    const LabelDef* best_def = nullptr;
    const LabelDef::IndexDef* best_index = nullptr;
    uint16_t best_prop_id = 0;
    uint64_t best_count = std::numeric_limits<uint64_t>::max();
    for (const auto& [label_id, label_def] : catalog->allLabels()) {
        bool covers = true;
        for (LabelId candidate : probe.target_candidate_labels) {
            if (candidate == label_id)
                continue;
            if (!catalog->isDerivedFrom(candidate, label_id)) {
                covers = false;
                break;
            }
        }
        if (probe_debug) {
            std::string covered;
            for (LabelId candidate : probe.target_candidate_labels)
                covered += " " + std::to_string(catalog->isDerivedFrom(candidate, label_id) ? 1 : 0);
            spdlog::info("[PROBE] label={} covers={} per_candidate=[{}]", label_def.name, covers, covered);
        }
        if (!covers)
            continue;
        const auto* index = resolveAccessorIndex(label_def, probe.index_property_name);
        if (index == nullptr)
            continue;
        const uint16_t prop_id = propertyIdOf(label_def, probe.index_property_name).value_or(0);
        // Prefer the tightest covering label (smallest vertex count); ties go
        // to the smallest label id for deterministic plans.
        const uint64_t count = catalog->getVertexCount(label_id);
        if (best_index == nullptr || count < best_count || (count == best_count && label_id < best_label)) {
            best_label = label_id;
            best_def = &label_def;
            best_index = index;
            best_prop_id = prop_id;
            best_count = count;
        }
    }
    if (best_index == nullptr || best_def == nullptr) {
        if (probe_debug)
            spdlog::info("[PROBE] no covering index target={} candidates={}", probe.target_variable,
                         probe.target_candidate_labels.size());
        return {};
    }
    if (probe_debug)
        spdlog::info("[PROBE] resolved target={} label={} index_id={} prop={}", probe.target_variable, best_label,
                     best_index->index_id, best_prop_id);
    return makeResolvedProbe(expr, probe, best_label, *best_def, *best_index, best_prop_id);
}

} // namespace optimizer
} // namespace eugraph
