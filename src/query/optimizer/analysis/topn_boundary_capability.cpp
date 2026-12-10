#include "query/optimizer/analysis/topn_boundary_capability.hpp"

#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"

#include <array>
#include <optional>
#include <set>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

using CandidateSet = std::set<std::pair<LabelId, uint16_t>>;

/// The pushed predicate resolved the same property candidates as the sort key.
bool sameCandidates(const binder::BoundPropertyRef& property,
                    const std::vector<std::pair<LabelId, uint16_t>>& pushed_candidates) {
    if (property.candidates.empty() || pushed_candidates.empty())
        return false;
    CandidateSet key_candidates;
    for (const auto& candidate : property.candidates) {
        if (candidate.label_id == INVALID_LABEL_ID)
            return false;
        key_candidates.emplace(candidate.label_id, candidate.prop_id);
    }
    CandidateSet pushed(pushed_candidates.begin(), pushed_candidates.end());
    return key_candidates == pushed;
}

/// Expand capability: the destination binding must be the key's binding, and
/// the Expand must already read the same property through its pushed predicate.
/// That property read is the current operator's only shared-access path, so it
/// is a capability fact here; cost/policy lives in the analysis.
std::optional<TopKBoundaryCapabilityResult> tryExpandTopKBoundary(const binder::BoundLogicalOperator& producer,
                                                                  const TopKBoundaryRequirement& requirement,
                                                                  const TopKBoundaryContext& context) {
    const auto* expand_ptr = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&producer);
    if (expand_ptr == nullptr || !*expand_ptr)
        return std::nullopt;
    const binder::BoundExpandOp& expand = **expand_ptr;
    if (requirement.property == nullptr || expand.dst_variable != requirement.variable)
        return std::nullopt;
    if (expand.dst_slot_id != binder::INVALID_SLOT_ID && requirement.slot != binder::INVALID_SLOT_ID &&
        expand.dst_slot_id != requirement.slot)
        return std::nullopt;
    if (expand.probe_bound_dst)
        return std::nullopt;

    auto pushed = context.pushed_predicates.find(&expand);
    if (pushed == context.pushed_predicates.end())
        return std::nullopt;
    const ExpandPushedPredicate& descriptor = pushed->second;
    if (descriptor.comparisons.empty() || descriptor.candidates.empty())
        return std::nullopt;
    if (descriptor.dst_slot != binder::INVALID_SLOT_ID && expand.dst_slot_id != binder::INVALID_SLOT_ID &&
        descriptor.dst_slot != expand.dst_slot_id)
        return std::nullopt;
    if (descriptor.property_name != requirement.property->property_name)
        return std::nullopt;
    if (!sameCandidates(*requirement.property, descriptor.candidates))
        return std::nullopt;

    TopKBoundaryCapabilityResult result;
    result.producer = &expand;
    result.dst_slot = expand.dst_slot_id;
    result.access = TopKBoundaryPropertyAccess::SharedWithPushedPredicate;
    return result;
}

using CapabilityFn = std::optional<TopKBoundaryCapabilityResult> (*)(const binder::BoundLogicalOperator& producer,
                                                                     const TopKBoundaryRequirement& requirement,
                                                                     const TopKBoundaryContext& context);

/// Producer capability registry. Adding a producer is one entry here plus the
/// matching lowering lookup; the TopN -> row-preserving walk and descriptor
/// construction stay unchanged.
const std::array<CapabilityFn, 1>& topKBoundaryCapabilities() {
    static const std::array<CapabilityFn, 1> kCapabilities = {{&tryExpandTopKBoundary}};
    return kCapabilities;
}

} // namespace

std::optional<TopKBoundaryCapabilityResult> tryEnforceTopKBoundary(const binder::BoundLogicalOperator& producer,
                                                                   const TopKBoundaryRequirement& requirement,
                                                                   const TopKBoundaryContext& context) {
    for (const auto& capability : topKBoundaryCapabilities()) {
        if (auto result = capability(producer, requirement, context))
            return result;
    }
    return std::nullopt;
}

} // namespace optimizer
} // namespace eugraph
