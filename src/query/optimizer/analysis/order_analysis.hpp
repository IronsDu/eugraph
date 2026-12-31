#pragma once

#include "query/catalog/catalog.hpp"
#include "query/optimizer/framework/cost_model.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/order_key.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_semantics.hpp"

#include <vector>

namespace eugraph {
namespace optimizer {

/// Physical order is only meaningful for integer/float/bool/string index
/// encodings; temporal/array encodings do not preserve value order.
bool orderablePropertyType(PropertyType type);

/// Ordered properties of an index scan (accessor order), skipping the leading
/// equality components. Empty when the descriptor cannot provide value order.
std::vector<OrderKey> indexProvidedOrder(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog);

/// Provided order of a specific index definition for `slot`, starting at key
/// component `start` (the first component not pinned by equality). Weak
/// accessors on labels that do not declare the property yield weak keys so
/// derived labels (Message) keep working. Empty when a component is not
/// orderable / not resolvable.
std::vector<OrderKey> indexAccessorOrder(const LabelDef& label, const LabelDef::IndexDef& index, binder::SlotId slot,
                                         size_t start = 0);

/// Resolve a logical Sort's items to OrderKeys. Property refs use their
/// property identity; aliases/columns use the slot only. With `child_order`
/// supplied, ambiguous weak property refs pick the candidate matching the
/// child's provided key at that position.
std::vector<OrderKey> sortKeysOf(const binder::BoundSortOp& sort, const std::vector<OrderKey>* child_order = nullptr,
                                 const binder::SlotSemanticMap* semantics = nullptr);

/// True for operators whose output is the input rows in the same order: the
/// parent's required order can be passed to the (left/anchor) input.
bool isOrderPreservingTag(PhysicalOpTag tag);

/// True for joins/expands where the left/anchor side is streamed per row and
/// its order survives. HashJoin is handled separately because its probe side
/// depends on build_left.
bool isLeftOrderPreservingJoinTag(PhysicalOpTag tag);

/// Whether every order key's slot is present in the input schema. Used by
/// InputReqdProp's `possible` check: an operator cannot promise order on a
/// column it does not output.
bool orderKeysInSchema(const std::vector<OrderKey>& keys, const LogProp& input_lp,
                       const binder::SlotSemanticMap* semantics);

/// Like `orderCovers`, but normalize alias/column keys through SlotSemantics:
/// a column whose source slot + property name identify `message.creationDate`
/// can satisfy a weak property key with the same identity, even though the
/// alias has a different SlotId.
bool orderCoversResolved(const std::vector<OrderKey>& provided, const std::vector<OrderKey>& required,
                         const binder::SlotSemanticMap* semantics);

} // namespace optimizer
} // namespace eugraph
