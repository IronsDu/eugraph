# Optimizer layout

This directory follows the Columbia/Cascades split between the search
framework, read-only analyses, extraction/lowering, and rules.

```text
framework/     Cascades search core (no concrete Bound*Op / analysis/ / PhysicalOpTag::* dispatch)
  memo.*                  Memo / Group / GroupExpr / Winner / copy-in/out
  task.*                  OGroupTask, EGroupTask, BuildDoneTask, CostContextTask,
                          OExprTask, OInputsTask, ApplyRuleTask
  opt_node_type.hpp       OptNodeType enum
  logical_op_descriptor.hpp  LogicalOpDescriptor table contract + LogicalOpPtr
  physical_op_descriptor.hpp PhysicalOpTag, PhysicalOpPayload variant, PhysicalOpDescriptor contract
  bindery.*               Bindery multi-level pattern binding enumerator (BoundMatch)
  opt_rule.*              OptRule pattern/wildcard/subsumption + RuleSet
  cbo.hpp                 Context, PhysProp (order), Cost, winner search helpers
  log_prop.hpp            LogProp / ColumnInfo data structures
  cost_model.hpp          thin findLocalCost dispatch + joinBuildRowBudget
  physical_expr.*         physical-expression representation (tag + typed payload)
  chosen_plan.hpp         CBO-extracted physical plan tree (tag + typed payload)

logical_model/ Concrete BoundLogicalOperator / BoundExpression model
  logical_op_registry.cpp Compile-time exhaustive LogicalOpTraits<T> + descriptor table
  operator_clone.*        deep payload clone + setChild / getChildCount
  operator_eq.*           structural payload equality (compile-time exhaustive)
  operator_hash.*         structural payload hashing (compile-time exhaustive)
  log_prop_deriver.*      cardinality & schema derivation per logical operator

physical_model/ Concrete PhysicalOpTag cost, property, and hook model
  physical_op_registry.cpp Compile-time exhaustive PhysicalOpTraits<Tag> + cost formulas +
                           child-cost hooks (correlated LeftJoin, PrefixStreaming Sort)
  physical_properties.*   InputReqdProp, FindPhysProp, Sort post-extract fallback

analysis/      Read-only passes that inspect the logical tree
  index_condition.*        indexable conditions / range merge / resolvers
  property_demand.*        output-only / required property demand
  plan_analysis.*          unified PlanAnalysis (property + label facts)
  plan_refs.*              PlanRefIndex / reference counting helpers
  slot_refs.*              slot-reference walk (shared by rules + extraction)
  expand_strategy.*        per-Expand execution strategies (neighbor cache,
                           dst-label deferral/budget, full edge scan) plus the
                           dst-property pushdown descriptor map
  expand_predicate_pushdown.* Filter -> single-hop Expand destination scalar
                           property comparisons: eligibility, candidates,
                           runtime-guard handoff; never mutates the plan
  label_predicate.*        positive `v:Label` membership extraction for
                           source LabelScan / destination Expand candidates;
                           residual conjuncts stay in the Filter
  varlen_endpoint_distinct.* endpoint-pruned VLE + grouped unique-key facts:
                           which count(DISTINCT ...) items are redundant;
                           never mutates the plan

normalization/ Pre-memo invariants/annotations; no Cascades alternatives
  normalization_pass.hpp   NormalizationPass/Pipeline/Context
  plan_normalizations.*    join conditions, endpoint-probe annotations, join safety,
                           positive label predicates into LabelScan/Expand

extraction/    Demand-pull extraction decisions (no expression lowering)
  plan_data.hpp            data contracts only (PEPlan/PEPlans, requirements,
                           SplitPEPlans, SourceTypes, ProjectionCarriers, aliases)
  plan_walk.hpp            extraction child traversal (IndexJoin is a boundary)
  slot_resolution.*        SlotResolver / canonical slots / alias map / name lookup
  requirement_normalization.* demand shaping before collection (normalize* refs)
  requirement_collection.* per-slot demand + source types + topology-only guard
  pe_plan_builder.*        PE columns and internal PE slot allocation
  materialization_boundary.* pre-LIMIT/deferred split + per-node boundaries
  slot_representation.*    slot -> runtime BoundType map consumed by lowering

lowering/      Mechanical rewriting of an already-decided plan (R12-3)
  slot_lowering.*          alias passthrough + column-index lowering; consumes
                           extraction PEPlans, produces slot-ref bound tree

rules/
  logical/     transformation rules (FilterPushdown, EdgeUniquenessPushdown,
               PathCountFusion, JoinCommute/Associate, GenerateIndexScan/Join/Probe,
               ResolveIndexProbe, PruneExpandEdgeLabels, PruneVarlenOrFilters)
  physical/    logical -> physical implementation rules (tags/attributes only)


query_optimizer.*  pipeline entry: copy-in, task queue, CBO extract, RBO fallback
```

## Contracts

- Binder must only bind semantics and record references. It must not insert
  physical/plan-shape choices such as per-hop uniqueness filters or scan
  property lists.
- `analysis/` never mutates a plan.
- `normalization/` mutates/annotates the logical plan before memoization; it
  must be idempotent and must not produce alternatives or read CBO cost.
- `rules/` receive a `GroupExpr` and return equivalent alternatives. A rule
  must not assume it is the only plan: CBO may keep the original expression.
- Post-CBO plan rewriting is gone (2026-11-28, P4): the shared-anchor fork
  rewrite and its `post_cbo/` directory were deleted. The original “0 ms” A/B
  was measured on an already-degraded build; the same-machine comparison now
  shows c14 586.7 → 863.1 ms (1.47×, Issue #338). The fix is a rule-based
  shared-anchor candidate under `rules/`, not a returning post-CBO rewrite.
  Optimizer-owned rewrites belong in `normalization/` (semantics) or `rules/`
  (alternatives).
- `extraction/` consumes the chosen/RBO logical plan and produces PE plans and
  requirements. It is not a rule layer and no longer contains expression lowering.
- `lowering/` rewrites a plan whose decisions are already made (PE plans, alias
  map, materialization boundaries) into slot references. It produces no
  candidate, reads no cost, and must not be included by `optimizer/`.
- Property materialization and LateMaterialize boundaries are owned exclusively
  by the SlotId-based `optimizer/extraction/` pipeline (the legacy variable-name
  Enricher/VarRequirements path in CBO has been retired).

## Adding a normalization

1. Add a `NormalizationPass` subclass under `normalization/`.
2. Make it idempotent and independent of cost/statistics.
3. Register it in `QueryOptimizer::optimize()`'s pipeline.
4. Add a focused test; normalizations do not need a CBO alternative test.

## Adding a rule

1. Add a `OptRule` subclass under `rules/logical` or `rules/physical`.
2. Implement `pattern()`/`condition()`/`substitute()`; keep `substitute`
   purely functional (do not mutate the source expression).
3. Register it in `QueryOptimizer::initRules()`, or pass it through
   `QueryOptimizer::addRule()` for an extension experiment.
4. Add a plan-shape test and an execution/result test. Transformation rules
   must produce an equivalent plan; CBO chooses between alternatives.

`EUGRAPH_OPTIMIZER_FORCE_RBO=1` forces the RBO path for A/B diagnostics.
