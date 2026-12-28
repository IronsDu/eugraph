#include "query/optimizer/analysis/fixed_chain_direction.hpp"

#include "query/catalog/catalog.hpp"

#include <cstddef>

namespace eugraph {
namespace optimizer {

namespace {

bool isPlainSingleLabelScan(const binder::BoundLabelScanOp& scan) {
    return scan.label_ids.size() == 1 && !scan.index_scan && !scan.index_scan_values && scan.index_id == 0 &&
           scan.index_prop_ids.empty() && scan.index_eq_values.empty() && !scan.index_lower && !scan.index_upper &&
           !scan.reverse_scan && !scan.index_prefix && scan.cost_cardinality_hint < 0.0;
}

bool usableExpand(const binder::BoundExpandOp& expand) {
    if (expand.src_variable.empty() || expand.dst_variable.empty() || expand.edge_variable.empty())
        return false;
    if (expand.all_edge_labels || expand.edge_label_ids.empty())
        return false;
    if (expand.direction == cypher::RelationshipDirection::UNDIRECTED)
        return false;
    if (expand.probe_bound_dst)
        return false;
    if (expand.dst_label_ids.size() != 1)
        return false;
    if (expand.src_slot_id == binder::INVALID_SLOT_ID || expand.dst_slot_id == binder::INVALID_SLOT_ID ||
        expand.edge_slot_id == binder::INVALID_SLOT_ID)
        return false;
    return true;
}

const binder::BoundExpandOp* expandOf(const GroupExpr& expr) {
    const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expr.op);
    if (expand == nullptr || !*expand || expr.child_groups.size() != 1)
        return nullptr;
    return expand->get();
}

} // namespace

std::optional<FixedChainDirectionFact> analyzeFixedChainDirection(Memo& memo, GroupExpr& expr) {
    const binder::BoundExpandOp* top = expandOf(expr);
    if (top == nullptr || !usableExpand(*top))
        return std::nullopt;

    std::vector<const binder::BoundExpandOp*> expands;
    expands.push_back(top);

    GroupId child_gid = expr.child_groups.front();
    for (size_t depth = 0; depth < 32; ++depth) {
        Group& group = memo.getGroup(child_gid);
        const binder::BoundExpandOp* next_expand = nullptr;
        GroupId next_child_gid = INVALID_GROUP_ID;
        for (ExprId eid : group.logical_exprs) {
            GroupExpr& candidate = memo.getExpr(eid);
            const binder::BoundExpandOp* expand = expandOf(candidate);
            if (expand != nullptr && usableExpand(*expand)) {
                next_expand = expand;
                next_child_gid = candidate.child_groups.front();
                break;
            }
        }
        if (next_expand != nullptr) {
            expands.push_back(next_expand);
            child_gid = next_child_gid;
            continue;
        }

        const binder::BoundLabelScanOp* scan = nullptr;
        for (ExprId eid : group.logical_exprs) {
            GroupExpr& candidate = memo.getExpr(eid);
            const auto* candidate_scan = std::get_if<binder::BoundLabelScanOp>(&candidate.op);
            if (candidate_scan != nullptr && candidate.child_groups.empty() &&
                isPlainSingleLabelScan(*candidate_scan) && candidate_scan->slot_id != binder::INVALID_SLOT_ID) {
                scan = candidate_scan;
                break;
            }
        }
        if (scan == nullptr)
            return std::nullopt;

        for (size_t i = 0; i + 1 < expands.size(); ++i) {
            if (expands[i]->src_variable != expands[i + 1]->dst_variable)
                return std::nullopt;
        }
        if (expands.back()->src_variable != scan->variable)
            return std::nullopt;

        // Keep this candidate to multi-hop chains: for a single Expand the
        // destination-bound and edge-scan candidates already own the plan
        // choice, and reversing one step adds a schema-restoring Project with
        // no general win. A reversed single-hop Expand can also scan a much
        // broader neighbor label before applying its label filter.
        if (expands.size() < 2)
            return std::nullopt;

        const catalog::Catalog* catalog = memo.getCatalog();
        if (catalog == nullptr)
            return std::nullopt;
        const LabelId source_label = scan->label_ids.front();
        const LabelId destination_label = top->dst_label_ids.front();
        const uint64_t destination_rows = catalog->getVertexCount(destination_label);
        const uint64_t source_rows = catalog->getVertexCount(source_label);
        if (source_rows == 0 || destination_rows == 0 || destination_rows >= source_rows)
            return std::nullopt;

        FixedChainDirectionFact fact;
        fact.source_variable = scan->variable;
        fact.expands = std::move(expands);
        fact.source_label = source_label;
        fact.destination_label = destination_label;
        fact.source_slot = scan->slot_id;
        fact.destination_slot = top->dst_slot_id;
        return fact;
    }
    return std::nullopt;
}

} // namespace optimizer
} // namespace eugraph
