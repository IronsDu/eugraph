#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/slot_id.hpp"

#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace catalog {
class Catalog;
} // namespace catalog

namespace optimizer {

/// Positive label-membership conjuncts extracted from a Filter predicate:
/// parser-generated `'Label' IN labels(var)` (the bound form of `var:Label`)
/// for one vertex binding. `residual` is present when other conjuncts remain;
/// the caller must keep it as a Filter so no predicate is lost.
struct LabelPredicateFact {
    std::vector<LabelId> labels;
    std::optional<binder::BoundExpression> residual;

    bool fullyConsumed() const {
        return !residual.has_value();
    }
};

/// One parser-generated positive label membership (`'Label' IN labels(var)`).
struct LabelMembership {
    std::string variable;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    LabelId label = INVALID_LABEL_ID;
};

/// Collect all positive label memberships in the top-level AND conjuncts of
/// `predicate`, regardless of which binding they refer to. Used by the
/// normalization pass; unknown labels and negated/OR forms are skipped.
std::vector<LabelMembership> collectPositiveLabelMemberships(const binder::BoundExpression& predicate,
                                                             const catalog::Catalog& catalog);

/// Split top-level AND conjuncts and consume every positive label membership
/// on `variable`/`slot` whose label exists in `catalog`. Conjuncts on other
/// bindings, negated/OR label expressions, and unknown labels stay in
/// `residual`. Matching uses SlotId when both sides carry one; the name is
/// only a fallback for hand-built plans.
std::optional<LabelPredicateFact> extractLabelPredicates(const binder::BoundExpression& predicate,
                                                         const catalog::Catalog& catalog, const std::string& variable,
                                                         binder::SlotId slot);

} // namespace optimizer
} // namespace eugraph
