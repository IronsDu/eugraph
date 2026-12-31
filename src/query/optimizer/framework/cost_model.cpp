#include "query/optimizer/framework/cost_model.hpp"

#include "common/config/env_vars.hpp"

#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/optimizer/logical_model/log_prop_deriver.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace eugraph {
namespace optimizer {

namespace {

/// Expand accesses the source adjacency once per input row (batched, but still
/// a WT search_near per distinct source). The row cost model previously charged
/// only output rows, which underprices expanding from a large label and hides
/// the difference between a 65K-source chain and a 1K-source chain. The factor
/// is the measured search_near/row-scan ratio (≈0.41 µs / ≈0.08 µs); keep it
/// conservative because the physical operator batches sources per chunk.
constexpr double kExpandSourceAccessRowCost = 5.0;

/// `allow_build_spill` is an optimizer descriptor on the logical join: the
/// candidate is explicitly allowed to exceed the fail-fast build-row budget
/// and let the physical HashJoin rely on query memory/spill. It does not change
/// the per-row cost model; spill pricing is a separate memory-aware CBO step.
bool joinAllowsBuildSpill(const PhysicalExpr* phys) {
    if (phys == nullptr)
        return false;
    const auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&phys->source);
    return join != nullptr && *join != nullptr && (*join)->allow_build_spill;
}

} // namespace

Cost findLocalCost(PhysicalOpTag tag, const LogProp& group_lp, const std::vector<LogProp>& input_lps,
                   const PhysicalExpr* phys) {
    auto input0Card = [&]() -> double { return input_lps.empty() ? 0.0 : input_lps[0].cardinality; };
    auto input1Card = [&]() -> double { return input_lps.size() < 2 ? 0.0 : input_lps[1].cardinality; };

    switch (tag) {
    // Scans: cost proportional to rows scanned
    case PhysicalOpTag::NodeScan:
    case PhysicalOpTag::LabelScan:
    case PhysicalOpTag::EdgeIndexScan:
        return Cost(group_lp.cardinality);
    case PhysicalOpTag::IndexScan: {
        // Index access has a descriptor-driven selectivity. Until P3 stats are
        // available, use the same conventions as LogProp's index estimates so a
        // range access path costs the same on both sides of the comparison.
        double selectivity = 1.0;
        if (phys != nullptr) {
            if (const auto* scan = std::get_if<binder::BoundLabelScanOp>(&phys->source); scan && scan->index_scan) {
                if (!scan->index_eq_values.empty())
                    selectivity = LogPropDeriver::kIndexedSelectivity;
                else if (scan->index_lower || scan->index_upper)
                    selectivity = LogPropDeriver::kIndexRangeSelectivity;
            }
        }
        return Cost(group_lp.cardinality * selectivity);
    }

    // Leaf sources
    case PhysicalOpTag::Singleton:
        return Cost(1.0);
    case PhysicalOpTag::CorrelatedSource:
        return Cost(1.0); // driven by outer scope

    // Unary operators that scan input and apply
    case PhysicalOpTag::Filter:
    case PhysicalOpTag::Project:
    case PhysicalOpTag::Distinct:
    case PhysicalOpTag::Aggregate:
        return Cost(input0Card());

    // Expand: output is input × degree; also pay for one adjacency access per
    // input row, otherwise a large-label source looks cheaper than a small
    // destination-anchored chain even though it performs far more seeks.
    case PhysicalOpTag::Expand:
        return Cost(group_lp.cardinality + input0Card() * kExpandSourceAccessRowCost);

    // VLE/MultiExpand keep their output-cardinality pricing; their expansion
    // strategies have separate candidate rules and cost refinements.
    case PhysicalOpTag::VarLenExpand:
    case PhysicalOpTag::MultiExpand:
        return Cost(group_lp.cardinality);

    // Nested loop join: left × right iterations.
    // Hash join: build the chosen side once, stream the other. The build side
    // carries a small memory premium so the optimizer prefers the smaller side
    // (the physical operator no longer chooses). kBuildMemoryPremium is a
    // placeholder until memory-aware cost (P3).
    case PhysicalOpTag::HashJoin: {
        constexpr double kBuildMemoryPremium = 1.1;
        const bool build_left = phys != nullptr && phys->build_left;
        const double build = build_left ? input0Card() : input1Card();
        const double probe = build_left ? input1Card() : input0Card();
        // Missing label statistics surface as a zero estimate; an empty side is
        // also never worth a hash table (CrossProduct is cheaper). Treat both as
        // infeasible so the optimizer never picks HashJoin on unknown estimates.
        if (build <= 0.0 || probe <= 0.0)
            return Cost::infinity();
        const size_t budget = joinBuildRowBudget();
        // A zero budget is the explicit "disable HashJoin" switch; keep it
        // authoritative even for spill-capable candidates.
        if (budget == 0)
            return Cost::infinity();
        if (build > static_cast<double>(budget) && !joinAllowsBuildSpill(phys))
            return Cost::infinity();
        return Cost(kBuildMemoryPremium * build + probe);
    }

    // IndexJoin replaces Filter(Expand(chain)) with index seek + reverse chain
    // + join. Local cost is deliberately lower than the forward filter so the
    // candidate is considered; the physical lowering still validates shape and
    // falls back when no usable index/chain exists.
    case PhysicalOpTag::PatternComprehensionApply:
        return Cost(group_lp.cardinality);
    case PhysicalOpTag::PatternComprehensionFork:
        // Per-left-row assembly overhead (spool/replay + output layout). The
        // duplicated prefix this candidate removes is priced in the child
        // costs: the two-Apply alternative pays the shared anchor twice, the
        // fork pays it once (child_groups[1]) plus one cheap branch per side.
        return Cost(group_lp.cardinality);
    case PhysicalOpTag::IndexJoin: {
        // Only the dynamic-key reverse path remains a candidate (static reverse
        // paths need index distribution statistics to be priced; see
        // physical-planner-residue-audit J8). That path is driven by the source
        // keys -- one IndexScanValues seek per key plus the reverse chain -- so
        // its cost scales with the key count, not with the index size.
        // kDynamicProbeSeekCost approximates a per-key seek against a forward
        // expansion; it must be replaced by key-count/index-cost statistics (P3).
        constexpr double kDynamicProbeSeekCost = 0.001;
        return Cost(input0Card() * kDynamicProbeSeekCost);
    }

    case PhysicalOpTag::IndexProbe:
        // Index range scan + one edge step: proportional to the probe's own
        // estimated output (label rows x range selectivity x degree).
        return Cost(group_lp.cardinality);
    case PhysicalOpTag::IndexProbeJoin: {
        // One side feeds the hash table, the other is the index stream. The
        // build side is a candidate attribute (like HashJoin): the smaller side
        // wins, with the same memory-budget feasibility. The old fixed
        // "anchor is the build side" assumption crashed on large anchors.
        const bool build_left = phys != nullptr && phys->build_left;
        const double build = build_left ? input0Card() : input1Card();
        const double probe = build_left ? input1Card() : input0Card();
        constexpr double kBuildMemoryPremium = 1.1;
        if (build <= 0.0 || probe <= 0.0)
            return Cost::infinity();
        if (build > static_cast<double>(joinBuildRowBudget()))
            return Cost::infinity();
        return Cost(kBuildMemoryPremium * build + probe);
    }

    case PhysicalOpTag::NestedLoopJoin:
    case PhysicalOpTag::CrossProduct:
        return Cost(input0Card() * input1Card());

    case PhysicalOpTag::CorrelatedVertexProbe:
        // The right side is correlation-invariant: one linear pass builds the
        // vertex map, then each left row probes the edge's two endpoints — linear
        // instead of left x right. The build pass is priced at half a
        // nested-loop pair: a sequential hash insert is cheaper per row than
        // pair generation, and `CorrelatedSource`'s LogProp is conservatively
        // one row, so a literal linear formula would tie with CrossProduct and
        // silently drop the probe for pattern-comprehension anchors whose left
        // side really runs once per outer row. The operator caps the cache at
        // runtime and falls back to per-left-row scans if the right side is
        // larger than the budget.
        return Cost(input1Card() * 0.5 + input0Card());

    // Correlated EXISTS probe: one adjacency probe per left row, stopping at the
    // first matching destination. The ordinary SemiJoin pays for the whole
    // right side; the probe is therefore priced at the left cardinality. P3
    // degree/selectivity statistics will refine the expected first-match cost.
    case PhysicalOpTag::ExistsProbe:
        return Cost(input0Card());

    // Semi/left join: dominated by probe
    case PhysicalOpTag::SemiJoin:
    case PhysicalOpTag::LeftJoin:
        return Cost(input0Card() + input1Card());

    // Union: concatenate both inputs
    case PhysicalOpTag::Union:
        return Cost(input0Card() + input1Card());

    // Sort: n log n
    case PhysicalOpTag::Sort: {
        if (phys != nullptr && (phys->sort_streaming || phys->sort_prefix_streaming))
            return Cost(0.0);
        double n = input0Card();
        if (n <= 1.0)
            return Cost(1.0);
        return Cost(n * std::log2(n));
    }

    // Limit/Skip: cheap, proportional to output
    case PhysicalOpTag::Limit:
    case PhysicalOpTag::Skip:
        return Cost(group_lp.cardinality);

    // PathBuild/Unwind: proportional to output
    case PhysicalOpTag::PathBuild:
    case PhysicalOpTag::Unwind:
        return Cost(group_lp.cardinality);

    // Enrichers (Phase B): per-row materialisation cost. Full object construction
    // costs more than flat extraction because of map/heap allocation overhead.
    case PhysicalOpTag::VertexEnrich:
    case PhysicalOpTag::EdgeEnrich:
    case PhysicalOpTag::PathEnrich:
        return Cost(input0Card() * 1.5);

    // Property extractors (Phase F): flat columnar output, no heap allocation.
    // Cheaper than Enrichers — just sequential typed vector writes.
    case PhysicalOpTag::VertexPropertyExtract:
    case PhysicalOpTag::EdgePropertyExtract:
        return Cost(input0Card() * 1.1);
    case PhysicalOpTag::PathPropertyExtract:
        return Cost(input0Card() * 1.2); // extra cost for flatten+dedup
    case PhysicalOpTag::PathCount:
        // One pass over the prefix rows; final adjacency is counted, not
        // materialised. Keep it attractive versus Expand -> Filter -> Aggregate.
        return Cost(input0Card() * 1.05);
    }
    return Cost(0.0);
}

size_t joinBuildRowBudget() {
    const char* env = std::getenv(config::kEnvHashJoinMaxBuildRows);
    if (env == nullptr || *env == '\0')
        return 1'000'000;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0')
        return 1'000'000;
    return static_cast<size_t>(parsed);
}

} // namespace optimizer
} // namespace eugraph
