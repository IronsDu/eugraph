#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/scope_id.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace binder {

// Forward declarations only: these plans are referenced by pointer and the
// data contracts below never dereference them. Keeping them incomplete avoids
// pulling the logical-operator headers into every plan-data consumer.
struct BoundAggregateOp;
struct BoundBinaryJoinOp;
struct BoundFilterOp;
struct BoundLeftJoinOp;
struct BoundLimitOp;
struct BoundProjectOp;

} // namespace binder

namespace optimizer {

// ==================== Extraction data contracts ====================
//
// This header is the data-only boundary of the extraction layer (R12-1): it
// declares what extraction decides, never how it is computed. Consumers such
// as explain/ and physical_plan/ may include it without depending on the
// lowering passes in slot_lowering.hpp.

/// Per-variable extraction plan. One entry per canonical source slot.
/// Replaces the old PropertyExtractionInfo; carries enough structure for
/// dispatchProjectionExtract to act as a pure consumer.
struct PEPlan {
    /// Canonical source slot of the variable (LabelScan/Expand/Create*).
    binder::SlotId source_slot_id = binder::INVALID_SLOT_ID;

    /// Slot of the appended full-object column. INVALID if no whole-object
    /// demand. Covering principle: when set, prop_*_slot_ids are unused —
    /// the runtime evaluator reads properties out of the constructed object.
    ///
    /// When the source column is already a constructed VERTEX/EDGE (e.g.
    /// CreateNode / Merge output), object_slot_id aliases source_slot_id —
    /// no new column is appended and dispatchProjectionExtract skips the
    /// Construct emit. The Lower stage still routes PropertyRef through
    /// this slot, which transparently hits the source column.
    binder::SlotId object_slot_id = binder::INVALID_SLOT_ID;

    /// Flat vertex property columns appended by PE. prop_order and
    /// prop_slot_ids are parallel: prop_slot_ids[i] is the slot for
    /// prop_order[i] = (label_id, prop_id).
    std::vector<std::pair<LabelId, uint16_t>> prop_order;
    std::vector<binder::SlotId> prop_slot_ids;
    /// Parallel metadata for prop_order: access mode and declaring-label count.
    std::vector<bool> prop_strong;
    std::vector<int> prop_declared_count;

    /// Flat edge property columns appended by PE (parallel arrays).
    std::vector<std::pair<EdgeLabelId, uint16_t>> edge_prop_order;
    std::vector<binder::SlotId> edge_prop_slot_ids;

    /// Slot id for LoadVertexLabels column (need_vertex_labels).
    binder::SlotId labels_slot_id = binder::INVALID_SLOT_ID;
    /// Slot id for LoadEdgeType column (need_edge_type).
    binder::SlotId type_slot_id = binder::INVALID_SLOT_ID;

    /// Multi-candidate vertex properties lowered to one coalesced flat
    /// column per property name. The PE operator fetches all candidates and
    /// returns a scalar when exactly one present label has the property, or
    /// a list when multiple present labels define it.
    struct CoalesceVertex {
        std::vector<std::pair<LabelId, uint16_t>> candidates;
        binder::SlotId slot_id = binder::INVALID_SLOT_ID;
        binder::BoundType type;
    };
    std::map<std::string, CoalesceVertex> coalesce_vertices;
};

/// Per-variable requirement collected by scanning downstream operators.
/// Determines which ColumnSpec list ProjectionExtractPhysicalOp must emit.
struct VariableRequirement {
    /// True object consumers only (RETURN n as the statement output, SET /
    /// REMOVE / DELETE, dynamic property access, labels()/type(), ...).
    /// Forwarding through WITH or grouping by the entity raises only identity
    /// demand and must NOT set this; otherwise the whole VertexValue is built
    /// at the lowest PE for every row (LDBC c5: 538k forum rows for 72k
    /// forums). See collectTerminalEntitySlots for the statement-output mark.
    bool need_whole_vertex = false;
    /// RETURN r / BoundDynamicPropertyRef on edge: extract must append a
    /// full EdgeValue column.
    bool need_whole_edge = false;
    /// labels(n) / n::Label: extract appends a List<String> column.
    bool need_vertex_labels = false;
    /// type(r): extract appends a String column with the edge type name.
    bool need_edge_type = false;
    /// (label_id, prop_id) list for vertex property access. De-duplicated.
    std::vector<std::pair<LabelId, uint16_t>> vertex_props;
    /// Access mode for a flat property slot: true only when every access to
    /// this (label_id, prop_id) was strong (`n::L.p`). Mixed/weak -> false.
    std::map<std::pair<LabelId, uint16_t>, bool> prop_strong;
    /// Number of labels declaring the slot's property (weak-space excluded).
    /// Carried through lowering so index selection knows whether a weak access
    /// is unambiguous (single declarer).
    std::map<std::pair<LabelId, uint16_t>, int> prop_declared_count;
    /// Multi-candidate vertex properties grouped by property name.
    std::map<std::string, std::vector<std::pair<LabelId, uint16_t>>> coalesce_vertex_props;
    /// (edge_label_id, prop_id) list for edge property access. De-duplicated.
    std::vector<std::pair<EdgeLabelId, uint16_t>> edge_props;

    bool empty() const {
        return !need_whole_vertex && !need_whole_edge && !need_vertex_labels && !need_edge_type &&
               vertex_props.empty() && edge_props.empty() && coalesce_vertex_props.empty();
    }
};

using PlanRequirements = std::unordered_map<binder::SlotId, VariableRequirement>;
using PEPlans = std::unordered_map<binder::SlotId, PEPlan>;
using AliasSlotMap = std::unordered_map<binder::SlotId, binder::SlotId>;
/// Per-Project output carrier slots (Q2), parallel to BoundProjectOp::items.
/// Produced by lowerAliasPassthrough and consumed by physical lowering; this is
/// execution layout state, never stored in the logical tree.
using ProjectionCarriers = std::unordered_map<const binder::BoundProjectOp*, std::vector<binder::SlotId>>;
using NameSlotMap = std::unordered_map<std::string, binder::SlotId>;
using ScopedSlotMap = std::map<binder::ScopeId, std::map<std::string, binder::SlotId>>;
using SourceTypes = std::unordered_map<binder::SlotId, binder::BoundTypeKind>;

/// Extraction-owned split between columns needed before LIMIT and columns
/// that can be materialized after it. The physical planner must not infer this
/// split locally.
struct SplitPEPlans {
    /// Complete extraction plan; pre_limit + deferred are filtered views.
    PEPlans all;
    PEPlans pre_limit;
    PEPlans deferred;
    /// Per-LIMIT late-materialisation split, keyed by the LIMIT node of the tree
    /// the plans were built from (same lifetime contract as
    /// PlanContext::chosen_join_attrs). The statement-wide `deferred` view is not
    /// precise enough per boundary: a column needed below some other LIMIT can
    /// still be output-only for this one. Lowering looks the boundary up here
    /// instead of re-deriving demand.
    std::unordered_map<const binder::BoundLimitOp*, std::unordered_set<binder::SlotId>> limit_deferrals;
    /// Per-Filter boundary: PE columns that neither the predicate nor anything
    /// below the Filter reads, so they may be materialised after the Filter.
    /// Same keying/lifetime contract as `limit_deferrals`.
    std::unordered_map<const binder::BoundFilterOp*, std::unordered_set<binder::SlotId>> filter_deferrals;
    /// Flat property columns that a group key forwards but the Aggregate does
    /// not read: materialise them only above the Aggregate (one row per group)
    /// instead of at every input row.
    std::unordered_map<const binder::BoundAggregateOp*, std::unordered_set<binder::SlotId>> aggregate_deferrals;
    /// PE output slots that a LeftJoin's correlated right side must not
    /// materialise: the right side only consumes the binding's identity, and
    /// the left/outer side already produces its properties. Lowering forwards
    /// this set as the right sub-plan's deferred set. Without it the right side
    /// repeats the outer PE once per right row (c5: forum.title/id on 832k post
    /// rows).
    std::unordered_map<const binder::BoundLeftJoinOp*, std::unordered_set<binder::SlotId>> left_join_suppressed_pe;
    /// CorrelatedVertexProbe right-side anchor: flat/coalesced property PE
    /// columns that the probe does not consume for matching, but a Filter above
    /// the probe needs. Lowering passes them to the right sub-plan as deferred
    /// and materialises them immediately above the CVP. This is the extraction
    /// decision for late `a.id`-style loads; the physical planner only looks it
    /// up and does not decide the boundary.
    std::unordered_map<const binder::BoundBinaryJoinOp*, std::unordered_set<binder::SlotId>> endpoint_probe_deferrals;
};

} // namespace optimizer
} // namespace eugraph
