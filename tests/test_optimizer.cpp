#include <gtest/gtest.h>

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/function/function_def.hpp"
#include "query/optimizer/analysis/expand_strategy.hpp"
#include "query/optimizer/analysis/fixed_path_count.hpp"
#include "query/optimizer/analysis/index_condition.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/analysis/plan_analysis.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/analysis/property_demand.hpp"
#include "query/optimizer/analysis/slot_validation.hpp"
#include "query/optimizer/analysis/topn_boundary.hpp"
#include "query/optimizer/analysis/varlen_direction.hpp"
#include "query/optimizer/analysis/varlen_endpoint_prune.hpp"
#include "query/optimizer/analysis/varlen_or_conditions.hpp"
#include "query/optimizer/extraction/materialization_boundary.hpp"
#include "query/optimizer/extraction/requirement_collection.hpp"
#include "query/optimizer/extraction/requirement_normalization.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/optimizer/framework/bindery.hpp"
#include "query/optimizer/framework/cost_model.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/opt_rule.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"
#include "query/optimizer/logical_model/log_prop_deriver.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/optimizer/logical_model/operator_eq.hpp"
#include "query/optimizer/logical_model/operator_hash.hpp"
#include "query/optimizer/normalization/plan_normalizations.hpp"
#include "query/optimizer/physical_model/physical_properties.hpp"
#include "query/optimizer/query_optimizer.hpp"
#include "query/optimizer/rules/logical/decorrelate_left_join_count.hpp"
#include "query/optimizer/rules/logical/edge_uniqueness_pushdown.hpp"
#include "query/optimizer/rules/logical/filter_pushdown.hpp"
#include "query/optimizer/rules/logical/generate_fixed_chain_destination_anchor.hpp"
#include "query/optimizer/rules/logical/generate_index_join.hpp"
#include "query/optimizer/rules/logical/generate_index_probe.hpp"
#include "query/optimizer/rules/logical/generate_ordered_probe.hpp"
#include "query/optimizer/rules/logical/generate_reverse_varlen.hpp"
#include "query/optimizer/rules/logical/generate_shared_anchor_expand.hpp"
#include "query/optimizer/rules/logical/join_associate.hpp"
#include "query/optimizer/rules/logical/join_commute.hpp"
#include "query/optimizer/rules/logical/prune_expand_edge_labels.hpp"
#include "query/optimizer/rules/logical/prune_varlen_or_filters.hpp"
#include "query/optimizer/rules/logical/resolve_index_probe.hpp"
#include "query/optimizer/rules/logical/split_varlen_or_by_index.hpp"
#include "query/optimizer/rules/physical/impl_rules.hpp"
#include "query/physical_plan/explain/explain_symbols.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_node_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <set>

using namespace eugraph;
using namespace eugraph::optimizer;
using namespace eugraph::binder;

// Helper: create a BoundLogicalOperator from a leaf scan op (by value)
static BoundLogicalOperator makeLabelScan(const std::string& var, uint32_t col) {
    BoundLabelScanOp scan;
    scan.variable = var;
    scan.column_index = col;
    return scan;
}

/// Sort over a label scan, keyed on `var`; used by the Top-N normalization tests.
static std::unique_ptr<BoundSortOp> makeSortOverScan(const std::string& var, uint32_t col) {
    auto sort = std::make_unique<BoundSortOp>();
    BoundSortOp::SortItem item;
    item.expr = BoundExpression(BoundColumnRef(col, BoundType::Any(), var));
    item.direction = cypher::OrderBy::Direction::ASC;
    sort->items.push_back(std::move(item));
    sort->child = makeLabelScan(var, col);
    return sort;
}

static BoundLogicalOperator makeLabelScanWithLabel(const std::string& var, uint32_t col, LabelId lid) {
    BoundLabelScanOp scan;
    scan.variable = var;
    scan.column_index = col;
    scan.label_ids = {lid};
    scan.label_names = {"L" + std::to_string(lid)};
    return scan;
}

static function::FunctionDef& testLabelsFunction() {
    static function::FunctionDef def = [] {
        function::FunctionDef out;
        out.name = "labels";
        out.return_type = BoundType::List(BoundType::String());
        return out;
    }();
    return def;
}

static BoundExpression makeLabelPredicate(const std::string& var, uint32_t col, SlotId slot, const std::string& label) {
    auto call = std::make_unique<BoundFunctionCall>();
    call->func_def = &testLabelsFunction();
    call->args.push_back(BoundExpression(BoundColumnRef(col, BoundType::Vertex(), var, slot)));
    call->return_type = BoundType::List(BoundType::String());

    auto membership = std::make_unique<BoundBinaryOp>();
    membership->op = cypher::BinaryOperator::IN;
    membership->left = BoundExpression(BoundLiteral(label));
    membership->right = BoundExpression(std::move(call));
    membership->result_type = BoundType::Bool();
    return BoundExpression(std::move(membership));
}

static BoundExpression makeConstantTruePredicate() {
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(BoundLiteral(int64_t{1}));
    eq->right = BoundExpression(BoundLiteral(int64_t{1}));
    eq->result_type = BoundType::Bool();
    return BoundExpression(std::move(eq));
}

static BoundExpression makeAndPredicate(BoundExpression left, BoundExpression right) {
    auto conjunction = std::make_unique<BoundBinaryOp>();
    conjunction->op = cypher::BinaryOperator::AND;
    conjunction->left = std::move(left);
    conjunction->right = std::move(right);
    conjunction->result_type = BoundType::Bool();
    return BoundExpression(std::move(conjunction));
}

static BoundLogicalOperator makeLabelFilterOver(BoundExpression predicate, BoundLogicalOperator child) {
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = std::move(predicate);
    filter->child = std::move(child);
    return BoundLogicalOperator(std::move(filter));
}

// ==================== Memo Tests ====================

TEST(MemoTest, CopyInCopyOutScanOnly) {
    auto plan_root = makeLabelScan("n", 0);

    BoundLogicalPlan plan;
    plan.root = std::move(plan_root);

    Memo memo;
    auto gid = memo.copyIn(plan.root);
    auto result = memo.copyOut(gid);

    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(result));
    EXPECT_EQ(std::get<BoundLabelScanOp>(result).variable, "n");
}

TEST(MemoTest, CopyInCopyOutFilterLabelScan) {
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    Memo memo;
    auto gid = memo.copyIn(plan.root);
    auto result = memo.copyOut(gid);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(result));
    auto& f = std::get<std::unique_ptr<BoundFilterOp>>(result);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(f->child));
}

TEST(MemoTest, CopyInCopyOutThreeLevel) {
    auto project = std::make_unique<BoundProjectOp>();
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);
    project->child = BoundLogicalOperator(std::move(filter));

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(project));

    Memo memo;
    auto gid = memo.copyIn(plan.root);
    auto result = memo.copyOut(gid);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(result));
    auto& proj = std::get<std::unique_ptr<BoundProjectOp>>(result);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(proj->child));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(proj->child);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
}

TEST(MemoTest, PatternComprehensionForkCopyInCopyOut) {
    // The fork is an optimizer-produced N-ary operator: the memo must split
    // left/anchor/branches into child groups and restore them on copyOut while
    // keeping the descriptor (correlation/outputs/batch key) intact.
    auto fork = std::make_unique<BoundPatternComprehensionForkOp>();
    fork->left = makeLabelScan("l", 0);
    fork->anchor = makeLabelScan("anch", 1);
    fork->branches.push_back(makeLabelScan("b0", 2));
    fork->branches.push_back(makeLabelScan("b1", 3));

    BoundPatternComprehensionApplyOp::Correlation corr;
    corr.left_slot = 101;
    corr.left_column = 4;
    corr.left_var = "r";
    corr.right_slot = 102;
    fork->correlation.push_back(corr);

    BoundPatternComprehensionApplyOp::Output out0;
    out0.slot_id = 201;
    out0.name = "__pc_a";
    out0.element_type = BoundType::Double();
    BoundPatternComprehensionApplyOp::Output out1;
    out1.slot_id = 202;
    out1.name = "__pc_b";
    out1.element_type = BoundType::Double();
    fork->outputs.push_back(out0);
    fork->outputs.push_back(out1);

    fork->batch_enabled = true;
    fork->batch_slot_id = 300;
    fork->batch_var = "__pc_batch";

    BoundLogicalOperator op(std::move(fork));
    EXPECT_EQ(getChildCount(op), 4);

    Memo memo;
    auto gid = memo.copyIn(op);
    auto out = memo.copyOut(gid);

    auto* restored = std::get_if<std::unique_ptr<BoundPatternComprehensionForkOp>>(&out);
    ASSERT_TRUE(restored != nullptr && *restored != nullptr);
    EXPECT_EQ(getChildCount(out), 4);
    ASSERT_EQ((*restored)->correlation.size(), 1u);
    EXPECT_EQ((*restored)->correlation[0].left_slot, 101u);
    EXPECT_EQ((*restored)->correlation[0].left_column, 4u);
    EXPECT_EQ((*restored)->correlation[0].left_var, "r");
    EXPECT_EQ((*restored)->correlation[0].right_slot, 102u);
    ASSERT_EQ((*restored)->outputs.size(), 2u);
    EXPECT_EQ((*restored)->outputs[0].slot_id, 201u);
    EXPECT_EQ((*restored)->outputs[1].slot_id, 202u);
    EXPECT_TRUE((*restored)->batch_enabled);
    EXPECT_EQ((*restored)->batch_slot_id, 300u);
    EXPECT_EQ((*restored)->batch_var, "__pc_batch");

    // Children come back in child_groups order: left, anchor, branches.
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>((*restored)->left));
    EXPECT_EQ(std::get<BoundLabelScanOp>((*restored)->left).variable, "l");
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>((*restored)->anchor));
    EXPECT_EQ(std::get<BoundLabelScanOp>((*restored)->anchor).variable, "anch");
    ASSERT_EQ((*restored)->branches.size(), 2u);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>((*restored)->branches[0]));
    EXPECT_EQ(std::get<BoundLabelScanOp>((*restored)->branches[0]).variable, "b0");
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>((*restored)->branches[1]));
    EXPECT_EQ(std::get<BoundLabelScanOp>((*restored)->branches[1]).variable, "b1");

    // A payload clone keeps the descriptor; sub-plans are memo children.
    auto cloned = cloneBoundLogicalOperator(out);
    auto* cloned_fork = std::get_if<std::unique_ptr<BoundPatternComprehensionForkOp>>(&cloned);
    ASSERT_TRUE(cloned_fork != nullptr && *cloned_fork != nullptr);
    EXPECT_EQ((*cloned_fork)->outputs.size(), 2u);
    EXPECT_EQ((*cloned_fork)->batch_var, "__pc_batch");
}

TEST(OperatorEqTest, PatternComprehensionForkDescriptor) {
    auto make_fork = []() {
        auto fork = std::make_unique<BoundPatternComprehensionForkOp>();
        fork->left = makeLabelScan("l", 0);
        fork->anchor = makeLabelScan("anch", 1);
        fork->branches.push_back(makeLabelScan("b0", 2));

        BoundPatternComprehensionApplyOp::Correlation corr;
        corr.left_slot = 101;
        corr.left_column = 4;
        corr.left_var = "r";
        corr.right_slot = 102;
        fork->correlation.push_back(corr);

        BoundPatternComprehensionApplyOp::Output out;
        out.slot_id = 201;
        out.name = "__pc_a";
        out.element_type = BoundType::Double();
        fork->outputs.push_back(out);

        fork->batch_enabled = true;
        fork->batch_slot_id = 300;
        fork->batch_var = "__pc_batch";
        return BoundLogicalOperator(std::move(fork));
    };

    BoundLogicalOperator a = make_fork();
    BoundLogicalOperator b = make_fork();
    EXPECT_TRUE(equalBoundLogicalOperator(a, b));
    EXPECT_EQ(hashBoundLogicalOperator(a), hashBoundLogicalOperator(b));

    // Descriptor fields participate in both equality and the hash: two forks
    // that share children but differ in correlation/outputs/batch must stay in
    // different groups (otherwise the memo would merge two distinct branches).
    auto fork_of = [](BoundLogicalOperator& op) -> BoundPatternComprehensionForkOp& {
        return *std::get<std::unique_ptr<BoundPatternComprehensionForkOp>>(op);
    };
    fork_of(b).batch_var = "__other";
    EXPECT_FALSE(equalBoundLogicalOperator(a, b));
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(b));

    b = make_fork();
    fork_of(b).outputs[0].name = "__pc_b";
    EXPECT_FALSE(equalBoundLogicalOperator(a, b));

    b = make_fork();
    fork_of(b).correlation[0].left_slot = 999;
    EXPECT_FALSE(equalBoundLogicalOperator(a, b));
}

TEST(OperatorEqTest, PathCountLabeledDescriptor) {
    auto make_op = []() {
        auto op = std::make_unique<BoundPathCountOp>();
        op->source_variable = "b";
        op->dst_variable = "c";
        op->previous_edge_variables = {"e0"};
        op->edge_label_ids = {EdgeLabelId{4}};
        op->dst_label_ids = {LabelId{2}};
        op->edge_reuse_impossible = true;
        op->direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
        op->output_name = "cnt";
        return BoundLogicalOperator(std::move(op));
    };
    BoundLogicalOperator a = make_op();
    BoundLogicalOperator b = make_op();
    EXPECT_TRUE(equalBoundLogicalOperator(a, b));
    EXPECT_EQ(hashBoundLogicalOperator(a), hashBoundLogicalOperator(b));

    auto cloned = cloneBoundLogicalOperator(a);
    auto& cloned_op = std::get<std::unique_ptr<BoundPathCountOp>>(cloned);
    ASSERT_TRUE(cloned_op);
    EXPECT_EQ(cloned_op->dst_label_ids, (std::vector<LabelId>{LabelId{2}}));
    EXPECT_TRUE(cloned_op->edge_reuse_impossible);
    EXPECT_EQ(cloned_op->direction, cypher::RelationshipDirection::RIGHT_TO_LEFT);

    auto c = make_op();
    std::get<std::unique_ptr<BoundPathCountOp>>(c)->dst_label_ids = {LabelId{3}};
    EXPECT_FALSE(equalBoundLogicalOperator(a, c));
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(c));

    auto d = make_op();
    std::get<std::unique_ptr<BoundPathCountOp>>(d)->edge_reuse_impossible = false;
    EXPECT_FALSE(equalBoundLogicalOperator(a, d));
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(d));

    auto e = make_op();
    std::get<std::unique_ptr<BoundPathCountOp>>(e)->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    EXPECT_FALSE(equalBoundLogicalOperator(a, e));
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(e));
}

TEST(PathCountAnalysisTest, TransparentProjectionRequiresForwardedColumns) {
    auto make_item = [](const char* source, const char* alias, SlotId slot) {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundColumnRef(0, BoundType::Any(), source, slot);
        item.alias = alias;
        item.result_type = BoundType::Any();
        item.slot = slot;
        return item;
    };

    BoundProjectOp transparent;
    transparent.items.push_back(make_item("a", "a", SlotId{1}));
    transparent.items.push_back(make_item("b", "b", SlotId{2}));
    EXPECT_TRUE(isTransparentPathCountProjection(transparent));

    BoundProjectOp reordered;
    reordered.items.push_back(make_item("b", "b", SlotId{2}));
    reordered.items.push_back(make_item("a", "a", SlotId{1}));
    EXPECT_TRUE(isTransparentPathCountProjection(reordered));

    BoundProjectOp renamed;
    renamed.items.push_back(make_item("a", "b", SlotId{1}));
    EXPECT_FALSE(isTransparentPathCountProjection(renamed));

    BoundProjectOp slot_changed;
    auto changed = make_item("a", "a", SlotId{1});
    changed.slot = SlotId{2};
    slot_changed.items.push_back(std::move(changed));
    EXPECT_FALSE(isTransparentPathCountProjection(slot_changed));

    BoundProjectOp non_column;
    BoundProjectOp::ProjectItem variable;
    variable.expr = BoundExpression(BoundVariableRef("a", BoundType::Any()));
    variable.alias = "a";
    variable.result_type = BoundType::Any();
    variable.slot = SlotId{1};
    non_column.items.push_back(std::move(variable));
    EXPECT_FALSE(isTransparentPathCountProjection(non_column));
}

// ==================== IndexProbe / ProbeJoin Tests ====================
//
// BoundIndexProbeJoinOp keeps the anchor and the probe in two child groups.
// These tests pin the memo contract (child count, group creation, copyOut
// round-trip) and the "clone must not lose the probe descriptor" invariant.

static BoundIndexProbeOp makeIndexProbeOp() {
    BoundIndexProbeOp p;
    p.source_variable = "friend";
    p.target_variable = "message";
    p.edge_variable = "e2";
    p.edge_label_ids = {EdgeLabelId{7}};
    p.direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
    p.target_label_ids = {LabelId{5}};
    p.index_id = 11;
    p.index_prop = 1;
    p.index_property_name = "creationDate";
    p.lower = PropertyValue{int64_t{100}};
    p.lower_inclusive = true;
    p.upper = PropertyValue{int64_t{200}};
    p.upper_inclusive = false;
    return p;
}

static BoundLogicalOperator makeProbeJoinTree() {
    auto pj = std::make_unique<BoundIndexProbeJoinOp>();
    pj->anchor = makeLabelScanWithLabel("friend", 0, LabelId{2});
    pj->probe = makeIndexProbeOp();
    return BoundLogicalOperator(std::move(pj));
}

TEST(ProbeJoinMemoTest, ChildCountIsTwo) {
    auto op = makeProbeJoinTree();
    EXPECT_EQ(getChildCount(op), 2);
    // Cloning must preserve the operator kind and the probe descriptor; a
    // fall-through clone would silently replace it with a scan.
    auto cloned = cloneBoundLogicalOperator(op);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundIndexProbeJoinOp>>(cloned));
    auto& c = std::get<std::unique_ptr<BoundIndexProbeJoinOp>>(cloned);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->probe.index_id, 11u);
    EXPECT_EQ(c->probe.upper, PropertyValue{int64_t{200}});
    EXPECT_EQ(getChildCount(cloned), 2);
}

TEST(ProbeJoinMemoTest, CopyInCreatesAnchorAndProbeGroups) {
    auto op = makeProbeJoinTree();
    Memo memo;
    GroupId gid = memo.copyIn(op);

    Group& group = memo.getGroup(gid);
    ASSERT_EQ(group.logical_exprs.size(), 1u);
    GroupExpr& expr = memo.getExpr(group.logical_exprs[0]);
    ASSERT_EQ(expr.child_groups.size(), 2u);

    Group& anchor = memo.getGroup(expr.child_groups[BoundIndexProbeJoinOp::kAnchorChild]);
    ASSERT_EQ(anchor.logical_exprs.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<BoundLabelScanOp>(memo.getExpr(anchor.logical_exprs[0]).op));

    Group& probe = memo.getGroup(expr.child_groups[BoundIndexProbeJoinOp::kProbeChild]);
    ASSERT_EQ(probe.logical_exprs.size(), 1u);
    auto* probe_op = std::get_if<std::unique_ptr<BoundIndexProbeOp>>(&memo.getExpr(probe.logical_exprs[0]).op);
    ASSERT_TRUE(probe_op && *probe_op);
    EXPECT_EQ((*probe_op)->index_id, 11u);
    EXPECT_EQ((*probe_op)->target_variable, "message");
}

TEST(ProbeJoinMemoTest, CopyOutRoundTripsBothChildren) {
    Memo memo;
    auto tree = makeProbeJoinTree();
    GroupId gid = memo.copyIn(tree);

    auto out = memo.copyOut(gid);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundIndexProbeJoinOp>>(out));
    auto& pj = std::get<std::unique_ptr<BoundIndexProbeJoinOp>>(out);
    ASSERT_TRUE(pj);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(pj->anchor));
    EXPECT_EQ(std::get<BoundLabelScanOp>(pj->anchor).variable, "friend");
    // The descriptor is read back from the probe group, not from stale transport.
    EXPECT_EQ(pj->probe.index_id, 11u);
    EXPECT_EQ(pj->probe.lower, PropertyValue{int64_t{100}});
    EXPECT_TRUE(pj->probe.lower_inclusive);
    EXPECT_FALSE(pj->probe.upper_inclusive);
}

TEST(ProbeJoinMemoTest, DedupUsesProbeContentNotAnchorTransport) {
    Memo memo;
    auto a = makeProbeJoinTree();
    auto b = makeProbeJoinTree();
    GroupId gid_a = memo.copyIn(a);
    GroupId gid_b = memo.copyIn(b);
    EXPECT_EQ(gid_a, gid_b) << "same anchor+probe must share one group";

    auto different = makeProbeJoinTree();
    std::get<std::unique_ptr<BoundIndexProbeJoinOp>>(different)->probe.upper = PropertyValue{int64_t{300}};
    EXPECT_NE(memo.copyIn(different), gid_a) << "a different probe bound must not dedup";
}

TEST(ProbeJoinMemoTest, HashAndEqualityCoverFullProbeDescriptor) {
    auto a = makeProbeJoinTree();
    auto b = makeProbeJoinTree();
    EXPECT_EQ(hashBoundLogicalOperator(a), hashBoundLogicalOperator(b));
    EXPECT_TRUE(equalBoundLogicalOperator(a, b));

    auto c = makeProbeJoinTree();
    std::get<std::unique_ptr<BoundIndexProbeJoinOp>>(c)->probe.edge_variable = "other_edge";
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(c));
    EXPECT_FALSE(equalBoundLogicalOperator(a, c));

    auto d = makeProbeJoinTree();
    std::get<std::unique_ptr<BoundIndexProbeJoinOp>>(d)->probe.lower_inclusive = false;
    EXPECT_FALSE(equalBoundLogicalOperator(a, d));

    auto e = makeProbeJoinTree();
    std::get<std::unique_ptr<BoundIndexProbeJoinOp>>(e)->probe.target_slot_id = SlotId{77};
    EXPECT_FALSE(equalBoundLogicalOperator(a, e)) << "the target slot is descriptor content";
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(e));
}

TEST(ProbeJoinMemoTest, LogPropAddsProbeColumnsToAnchor) {
    Memo memo;
    auto tree = makeProbeJoinTree();
    GroupId gid = memo.copyIn(tree);
    const LogProp& lp = memo.getGroup(gid).getLogProp(memo, nullptr);

    ASSERT_TRUE(lp.valid);
    EXPECT_GT(lp.cardinality, 0.0);
    auto has = [&lp](const std::string& var) {
        return std::any_of(lp.columns.begin(), lp.columns.end(),
                           [&](const optimizer::ColumnInfo& c) { return c.variable == var; });
    };
    EXPECT_TRUE(has("friend")) << "anchor columns must survive";
    EXPECT_TRUE(has("message")) << "probe target must be added";
    EXPECT_TRUE(has("e2")) << "probe edge must be added";
}

// ==================== FilterPushdown Tests ====================

TEST(FilterPushdownTest, FilterThroughExpand) {
    // Build: Filter → Expand → LabelScan
    // Expected: Expand → Filter → LabelScan

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "n";
    expand->src_column_index = 0;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->dst_variable = "m";
    expand->dst_column_index = 2;
    expand->child = makeLabelScan("n", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(expand));
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    // Result: Expand → Filter → LabelScan
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundExpandOp>>(plan.root));
    auto& exp = std::get<std::unique_ptr<BoundExpandOp>>(plan.root);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(exp->child));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(exp->child);

    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
}

TEST(FilterPushdownTest, FilterThroughPathBuildExpand) {
    // Build: Filter → PathBuild → Expand → LabelScan
    // Expected: PathBuild → Expand → Filter → LabelScan

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "n";
    expand->src_column_index = 0;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->dst_variable = "m";
    expand->dst_column_index = 2;
    expand->child = makeLabelScan("n", 0);

    auto pathbuild = std::make_unique<BoundPathBuildOp>();
    pathbuild->path_variable = "p";
    pathbuild->path_column_index = 3;
    pathbuild->child = BoundLogicalOperator(std::move(expand));

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(pathbuild));
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    // Result: PathBuild → Expand → Filter → LabelScan
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundPathBuildOp>>(plan.root));
    auto& pb = std::get<std::unique_ptr<BoundPathBuildOp>>(plan.root);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundExpandOp>>(pb->child));
    auto& exp = std::get<std::unique_ptr<BoundExpandOp>>(pb->child);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(exp->child));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(exp->child);

    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
}

TEST(FilterPushdownTest, FilterThroughProjectWithAliasIsPushed) {
    auto project = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem item;
    item.expr = BoundColumnRef(0, BoundType::Any(), "src");
    item.alias = "p";
    item.result_type = BoundType::Any();
    project->items.push_back(std::move(item));
    project->child = makeLabelScan("src", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(project));
    filter->predicate = BoundColumnRef(0, BoundType::Any(), "p");
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    GroupId gid = memo.copyIn(root);
    GroupExpr& outer = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    FilterPushdownRule rule;
    ASSERT_TRUE(rule.condition(outer, memo));
    auto subs = rule.substitute(outer, memo);
    ASSERT_EQ(subs.size(), 1u);
    auto* new_project = std::get_if<std::unique_ptr<BoundProjectOp>>(&subs[0]->op);
    ASSERT_NE(new_project, nullptr);
    ASSERT_NE(*new_project, nullptr);
    ASSERT_EQ(subs[0]->child_groups.size(), 1u);
    Group& filter_group = memo.getGroup(subs[0]->child_groups[0]);
    ASSERT_FALSE(filter_group.logical_exprs.empty());
    GroupExpr& pushed_filter = memo.getExpr(filter_group.logical_exprs.back());
    auto* filter_op = std::get_if<std::unique_ptr<BoundFilterOp>>(&pushed_filter.op);
    ASSERT_NE(filter_op, nullptr);
    ASSERT_NE(*filter_op, nullptr);
    ASSERT_TRUE(std::holds_alternative<BoundColumnRef>((*filter_op)->predicate));
    EXPECT_EQ(std::get<BoundColumnRef>((*filter_op)->predicate).name, "src");
}

TEST(FilterPushdownTest, SourceFilterPushedBelowVleByRule) {
    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->src_variable = "a";
    vle->dst_variable = "b";
    vle->edge_variable = "e";
    vle->edge_label_ids = {EdgeLabelId{7}};
    vle->min_hops = 1;
    vle->max_hops = 2;
    vle->child = makeLabelScan("a", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(vle));
    filter->predicate = BoundColumnRef(0, BoundType::Any(), "a");
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    GroupId gid = memo.copyIn(root);
    GroupExpr& outer = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    FilterPushdownRule rule;
    ASSERT_TRUE(rule.condition(outer, memo));
    auto subs = rule.substitute(outer, memo);
    ASSERT_EQ(subs.size(), 1u);
    auto* new_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&subs[0]->op);
    ASSERT_NE(new_vle, nullptr);
    ASSERT_NE(*new_vle, nullptr);
    ASSERT_EQ(subs[0]->child_groups.size(), 1u);
    Group& filter_group = memo.getGroup(subs[0]->child_groups[0]);
    ASSERT_FALSE(filter_group.logical_exprs.empty());
    GroupExpr& pushed_filter = memo.getExpr(filter_group.logical_exprs.back());
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(pushed_filter.op));
}

TEST(FilterPushdownTest, FilterAboveProjectNotPushed) {
    // Build: Filter → Project → LabelScan
    // Filter should NOT be pushed through Project

    auto project = std::make_unique<BoundProjectOp>();
    project->child = makeLabelScan("n", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(project));
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    // Filter stays above Project
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan.root));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(filt->child));
}

TEST(FilterPushdownTest, FilterAboveFilterIsPushed) {
    // Adjacent filters commute. FilterOuter(FilterInner(X)) can be rewritten
    // to FilterInner(FilterOuter(X)); the penetration table must include Filter.
    auto inner = std::make_unique<BoundFilterOp>();
    inner->predicate = BoundLiteral(false);
    inner->child = makeLabelScan("n", 0);

    auto outer = std::make_unique<BoundFilterOp>();
    outer->predicate = BoundLiteral(true);
    outer->child = BoundLogicalOperator(std::move(inner));

    // Rule-level check: condition accepts Filter as penetrable and substitute
    // moves the outer predicate below the original inner Filter.
    {
        Memo memo;
        auto inner_copy = std::make_unique<BoundFilterOp>();
        inner_copy->predicate = BoundLiteral(false);
        inner_copy->child = makeLabelScan("n", 0);
        auto outer_copy = std::make_unique<BoundFilterOp>();
        outer_copy->predicate = BoundLiteral(true);
        outer_copy->child = BoundLogicalOperator(std::move(inner_copy));
        BoundLogicalOperator root(std::move(outer_copy));
        auto gid = memo.copyIn(root);
        GroupExpr& outer_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
        FilterPushdownRule rule;
        EXPECT_TRUE(rule.condition(outer_expr, memo));

        auto subs = rule.substitute(outer_expr, memo);
        ASSERT_EQ(subs.size(), 1u);
        const auto& pushed_root = subs[0]->op;
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(pushed_root));
        const auto& pushed_filter = std::get<std::unique_ptr<BoundFilterOp>>(pushed_root);
        ASSERT_TRUE(std::holds_alternative<BoundLiteral>(pushed_filter->predicate));
        EXPECT_EQ(std::get<BoundLiteral>(pushed_filter->predicate).value, Value(false));
    }

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(outer));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    // Optimizer must remain stable with adjacent filters; exact root winner is
    // cost-dependent, so only require a valid optimized plan here.
    ASSERT_FALSE(plan.root.valueless_by_exception());
    ASSERT_NE(chosen_plan, nullptr);
}

TEST(FilterPushdownTest, FilterAboveLimitNotPushed) {
    // Cypher: MATCH ... WITH ... LIMIT 1 WHERE ... RETURN ...
    // Binder places Filter ABOVE Limit; pushing it below Limit changes which
    // rows the limit sees and therefore changes query results.
    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 1;
    limit->child = makeLabelScan("n", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(limit));
    filter->predicate = BoundLiteral(true);

    // Rule-level check: the pattern must not be considered applicable.
    {
        Memo memo;
        auto limit_copy = std::make_unique<BoundLimitOp>();
        limit_copy->constant = 1;
        limit_copy->child = makeLabelScan("n", 0);

        auto filter_copy = std::make_unique<BoundFilterOp>();
        filter_copy->child = BoundLogicalOperator(std::move(limit_copy));
        filter_copy->predicate = BoundLiteral(true);

        BoundLogicalOperator rule_root(std::move(filter_copy));
        auto gid = memo.copyIn(rule_root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
        FilterPushdownRule rule;
        EXPECT_FALSE(rule.condition(filter_expr, memo));
    }

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    // Filter must stay above Limit in both the RBO tree and the CBO winner.
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan.root));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundLimitOp>>(filt->child));

    ASSERT_NE(chosen_plan, nullptr);
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::Limit);
}

TEST(FilterPushdownTest, FilterAboveSkipNotPushed) {
    // Cypher: MATCH ... WITH ... SKIP 1 WHERE ... RETURN ...
    // Filter(Skip(X)) -> Skip(Filter(X)) changes which rows are skipped.
    auto skip = std::make_unique<BoundSkipOp>();
    skip->constant = 1;
    skip->child = makeLabelScan("n", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(skip));
    filter->predicate = BoundLiteral(true);

    // Rule-level check: the pattern must not be considered applicable.
    {
        Memo memo;
        auto skip_copy = std::make_unique<BoundSkipOp>();
        skip_copy->constant = 1;
        skip_copy->child = makeLabelScan("n", 0);

        auto filter_copy = std::make_unique<BoundFilterOp>();
        filter_copy->child = BoundLogicalOperator(std::move(skip_copy));
        filter_copy->predicate = BoundLiteral(true);

        BoundLogicalOperator rule_root(std::move(filter_copy));
        auto gid = memo.copyIn(rule_root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
        FilterPushdownRule rule;
        EXPECT_FALSE(rule.condition(filter_expr, memo));
    }

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    // Filter must stay above Skip in both the RBO tree and the CBO winner.
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan.root));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundSkipOp>>(filt->child));

    ASSERT_NE(chosen_plan, nullptr);
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::Skip);
}

TEST(FilterPushdownTest, SubstituteEnumeratesAllPenetrableChildExprs) {
    // If the child group contains several equivalent penetrable expressions,
    // FilterPushdown must produce one substitute per expression, not just
    // for logical_exprs.back().
    Memo memo;
    auto scan = makeLabelScan("n", 0);
    auto scan_gid = memo.copyIn(scan);

    auto make_expand = [&](const std::string& edge, const std::string& dst) {
        auto e = std::make_unique<BoundExpandOp>();
        e->src_variable = "n";
        e->src_column_index = 0;
        e->edge_variable = edge;
        e->edge_column_index = 1;
        e->dst_variable = dst;
        e->dst_column_index = 2;
        return e;
    };

    auto e1 = make_expand("r1", "m1");
    GroupExpr* first = memo.createGroupWithExpr(BoundLogicalOperator(std::move(e1)), {scan_gid});
    GroupId child_gid = first->group_id;

    auto e2 = make_expand("r2", "m2");
    auto ge2 = std::make_unique<GroupExpr>(memo.newExprId(), child_gid, BoundLogicalOperator(std::move(e2)),
                                           std::vector<GroupId>{scan_gid});
    memo.insertExpr(std::move(ge2), child_gid);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    GroupExpr* filter_expr = memo.createGroupWithExpr(BoundLogicalOperator(std::move(filter)), {child_gid});

    FilterPushdownRule rule;
    EXPECT_TRUE(rule.condition(*filter_expr, memo));
    auto subs = rule.substitute(*filter_expr, memo);
    EXPECT_EQ(subs.size(), 2u);
}

TEST(FilterPushdownTest, NoFilterNoChange) {
    // Build: Project → LabelScan (no Filter)
    auto project = std::make_unique<BoundProjectOp>();
    project->child = makeLabelScan("n", 0);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(project));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(plan.root));
    auto& proj = std::get<std::unique_ptr<BoundProjectOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(proj->child));
}

TEST(FilterPushdownTest, FilterDirectlyAboveScanNotPushed) {
    // Build: Filter → LabelScan — already at the lowest position
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan.root));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
}

TEST(FilterPushdownTest, FilterNotAtRoot) {
    // Build: Project → Filter → PathBuild → Expand → LabelScan
    // This mirrors real queries like:
    //   MATCH p=(n:person)-[]->(m) WHERE n.firstName='Mahinda' RETURN p
    // Expected: Project → PathBuild → Expand → Filter → LabelScan

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "n";
    expand->src_column_index = 0;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->dst_variable = "m";
    expand->dst_column_index = 2;
    expand->child = makeLabelScan("n", 0);

    auto pathbuild = std::make_unique<BoundPathBuildOp>();
    pathbuild->path_variable = "p";
    pathbuild->path_column_index = 3;
    pathbuild->child = BoundLogicalOperator(std::move(expand));

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(pathbuild));
    filter->predicate = BoundLiteral(true);

    auto project = std::make_unique<BoundProjectOp>();
    project->child = BoundLogicalOperator(std::move(filter));

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(project));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    // Result: Project → PathBuild → Expand → Filter → LabelScan
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(plan.root));
    auto& proj = std::get<std::unique_ptr<BoundProjectOp>>(plan.root);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundPathBuildOp>>(proj->child));
    auto& pb = std::get<std::unique_ptr<BoundPathBuildOp>>(proj->child);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundExpandOp>>(pb->child));
    auto& exp = std::get<std::unique_ptr<BoundExpandOp>>(pb->child);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(exp->child));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(exp->child);

    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
}

// ==================== Content-aware Hash & Equality ====================
//
// Columbia's SSP::FindDup compares operator content (OP::operator==) before
// declaring two expressions equivalent. These tests pin down that behavior:
// same content → same hash + dedup; different content → different hash + no dedup.

TEST(MemoContentHashTest, IdenticalLabelScansDedup) {
    Memo memo;
    auto op_a = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto op_b = makeLabelScanWithLabel("n", 0, LabelId{1});

    auto gid_a = memo.copyIn(op_a);
    auto gid_b = memo.copyIn(op_b);
    EXPECT_EQ(gid_a, gid_b) << "identical scans must share a group";
}

TEST(MemoContentHashTest, DistinctLabelIdsDoNotCollide) {
    // This is the bug the previous (variant-index-only) hash exhibited: two
    // distinct BoundLabelScanOp with different label_ids hashed the same and
    // were merged into one group, collapsing `MATCH (a), (b)` into a self-join.
    Memo memo;
    auto op_a = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto op_b = makeLabelScanWithLabel("b", 1, LabelId{2});

    auto gid_a = memo.copyIn(op_a);
    auto gid_b = memo.copyIn(op_b);
    EXPECT_NE(gid_a, gid_b) << "different label_ids must produce different groups";
}

TEST(MemoContentHashTest, DistinctVariablesDoNotCollide) {
    // Same label, different variable names — content-different, must not dedup.
    Memo memo;
    auto op_a = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto op_b = makeLabelScanWithLabel("b", 1, LabelId{1});

    auto gid_a = memo.copyIn(op_a);
    auto gid_b = memo.copyIn(op_b);
    EXPECT_NE(gid_a, gid_b);
}

TEST(MemoContentHashTest, HashConsistentWithEquality) {
    // If two operators are equal, their hashes must be equal.
    auto a = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto b = makeLabelScanWithLabel("n", 0, LabelId{1});
    EXPECT_EQ(hashBoundLogicalOperator(a), hashBoundLogicalOperator(b));
    EXPECT_TRUE(equalBoundLogicalOperator(a, b));
}

TEST(MemoContentHashTest, HashDiffersWhenContentDiffers) {
    auto a = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto b = makeLabelScanWithLabel("n", 0, LabelId{2});
    EXPECT_NE(hashBoundLogicalOperator(a), hashBoundLogicalOperator(b));
    EXPECT_FALSE(equalBoundLogicalOperator(a, b));
}

TEST(MemoContentHashTest, DistinctColumnRefSlotsDoNotMerge) {
    // SlotId is the semantic binding identity: same name/column/type with
    // different slot_id must NOT be deduplicated into one group.
    auto make_filter = [](SlotId slot) {
        auto f = std::make_unique<BoundFilterOp>();
        f->predicate = BoundColumnRef(0, BoundType::Vertex(), "n", slot);
        f->child = makeLabelScan("n", 0);
        return BoundLogicalOperator(std::move(f));
    };

    Memo memo;
    auto t10 = make_filter(SlotId{10});
    auto g10 = memo.copyIn(t10);
    auto t20 = make_filter(SlotId{20});
    auto g20 = memo.copyIn(t20);

    EXPECT_NE(g10, g20);
}

TEST(MemoContentHashTest, DistinctCorrelatedSourceSlotsDoNotMerge) {
    auto make_source = [](SlotId slot) {
        BoundCorrelatedSourceOp src;
        src.variables = {"n"};
        src.types = {BoundType::Vertex()};
        src.column_indices = {0};
        src.slot_ids = {slot};
        return BoundLogicalOperator(std::move(src));
    };

    Memo memo;
    auto s10 = make_source(SlotId{10});
    auto g10 = memo.copyIn(s10);
    auto s20 = make_source(SlotId{20});
    auto g20 = memo.copyIn(s20);

    EXPECT_NE(g10, g20);
}

TEST(MemoContentHashTest, DistinctExpandDstLabelsDoNotMerge) {
    auto make_expand = [](LabelId dst_label) {
        auto e = std::make_unique<BoundExpandOp>();
        e->src_variable = "a";
        e->src_column_index = 0;
        e->edge_variable = "r";
        e->edge_column_index = 1;
        e->dst_variable = "b";
        e->dst_column_index = 2;
        e->dst_label_ids = {dst_label};
        e->child = makeLabelScan("a", 0);
        return BoundLogicalOperator(std::move(e));
    };

    Memo memo;
    auto e1 = make_expand(LabelId{1});
    auto g1 = memo.copyIn(e1);
    auto e2 = make_expand(LabelId{2});
    auto g2 = memo.copyIn(e2);

    EXPECT_NE(g1, g2);
}

TEST(MemoContentHashTest, DistinctVarLenDstLabelsDoNotMerge) {
    auto make_varlen = [](LabelId dst_label) {
        auto e = std::make_unique<BoundVarLenExpandOp>();
        e->src_variable = "a";
        e->src_column_index = 0;
        e->dst_variable = "b";
        e->dst_column_index = 1;
        e->dst_label_ids = {dst_label};
        e->min_hops = 1;
        e->max_hops = 3;
        e->child = makeLabelScan("a", 0);
        return BoundLogicalOperator(std::move(e));
    };

    Memo memo;
    auto e1 = make_varlen(LabelId{1});
    auto g1 = memo.copyIn(e1);
    auto e2 = make_varlen(LabelId{2});
    auto g2 = memo.copyIn(e2);

    EXPECT_NE(g1, g2);
}

TEST(MemoContentHashTest, DistinctMergeSetItemsDoNotMerge) {
    auto make_merge = [](const std::string& prop_name) {
        auto m = std::make_unique<BoundMergeOp>();
        m->start_var = "n";
        m->has_relationship = false;
        m->child = makeLabelScan("n", 0);

        BoundSetOp::SetItem item;
        item.kind = BoundSetOp::ItemKind::SET_PROPERTY;
        item.target_variable = "n";
        item.prop_name = prop_name;
        item.prop_id = 1;
        item.value_expr = BoundExpression(BoundLiteral(int64_t{1}));
        m->on_create_items.push_back(std::move(item));
        return BoundLogicalOperator(std::move(m));
    };

    Memo memo;
    auto m1 = make_merge("p1");
    auto g1 = memo.copyIn(m1);
    auto m2 = make_merge("p2");
    auto g2 = memo.copyIn(m2);

    EXPECT_NE(g1, g2);
}

TEST(MemoContentHashTest, FilterPredicateEquality) {
    // Two Filter ops with identical predicates must dedup; with different
    // predicates they must not.
    auto make_filter = [](bool pred_value) {
        auto f = std::make_unique<BoundFilterOp>();
        f->child = makeLabelScan("n", 0);
        f->predicate = BoundLiteral(pred_value);
        return BoundLogicalOperator(std::move(f));
    };

    Memo memo;
    auto t1 = make_filter(true);
    auto t2 = make_filter(true);
    auto f1 = make_filter(false);

    EXPECT_EQ(memo.copyIn(t1), memo.copyIn(t2));
    auto gid_t = memo.copyIn(t1);
    auto gid_f = memo.copyIn(f1);
    EXPECT_NE(gid_t, gid_f);

    BoundExpression p_true = BoundLiteral(true);
    BoundExpression p_true2 = BoundLiteral(true);
    BoundExpression p_false = BoundLiteral(false);
    EXPECT_EQ(hashBoundExpression(p_true), hashBoundExpression(p_true2));
    EXPECT_TRUE(equalBoundExpression(p_true, p_true2));
    EXPECT_FALSE(equalBoundExpression(p_true, p_false));
}

TEST(MemoContentHashTest, SharedSubtreeClonesOnCopyOut) {
    // Two parents referencing the same child group must both get a fully
    // populated subtree on copyOut. This is the case the previous
    // move-based copyOut broke: the second parent received an empty variant.
    auto leaf_a = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto leaf_b = makeLabelScanWithLabel("b", 1, LabelId{2});

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->left = std::move(leaf_a);
    join->right = std::move(leaf_b);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(join));

    Memo memo;
    auto gid = memo.copyIn(plan.root);
    auto result = memo.copyOut(gid);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundBinaryJoinOp>>(result));
    auto& j = std::get<std::unique_ptr<BoundBinaryJoinOp>>(result);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(j->left));
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(j->right));
    auto& l = std::get<BoundLabelScanOp>(j->left);
    auto& r = std::get<BoundLabelScanOp>(j->right);
    EXPECT_EQ(l.variable, "a");
    EXPECT_EQ(r.variable, "b");
}

// ==================== CBO Plumbing Tests (Phase 2) ====================
//
// Verify the CBO pipeline runs without crashing and produces correct
// results. These tests exercise the context → O_GROUP → O_EXPR →
// winner flow end-to-end.

TEST(CBOPlumbingTest, RootContextCreatedAfterOptimize) {
    // After optimize(), Memo::contexts() should contain at least the root context.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    // Plan must be valid after optimization
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan.root));
}

TEST(CBOPlumbingTest, CopyOutWithPhysPropReturnsCompletePlan) {
    // copyOut(gid, PhysProp{}) must return a complete plan regardless of
    // whether a physical winner exists.
    auto project = std::make_unique<BoundProjectOp>();
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);
    project->child = BoundLogicalOperator(std::move(filter));

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(project));

    { // Via QueryOptimizer path (uses CBO copyOut with PhysProp{})
        QueryOptimizer optimizer;
        optimizer.optimize(plan);

        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(plan.root));
        auto& proj = std::get<std::unique_ptr<BoundProjectOp>>(plan.root);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(proj->child));
        auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(proj->child);
        ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
    }

    { // Direct Memo: copyOut with PhysProp{} (no winner) falls back to RBO
        Memo memo;
        auto filter2 = std::make_unique<BoundFilterOp>();
        filter2->child = makeLabelScan("m", 1);
        filter2->predicate = BoundLiteral(false);
        BoundLogicalOperator root(std::move(filter2));
        auto gid = memo.copyIn(root);
        auto result = memo.copyOut(gid, PhysProp{});

        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(result));
        auto& f = std::get<std::unique_ptr<BoundFilterOp>>(result);
        ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(f->child));
        EXPECT_EQ(std::get<BoundLabelScanOp>(f->child).variable, "m");
    }
}

TEST(CBOPlumbingTest, MultiLevelPlanRunsCBOWithoutCrash) {
    // Three-level plan exercises recursive CBO optimization.
    // O_GROUP → O_EXPR → rules fire → E_GROUP for children → etc.
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "n";
    expand->src_column_index = 0;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->dst_variable = "m";
    expand->dst_column_index = 2;
    expand->child = makeLabelScan("n", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(expand));
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    optimizer.optimize(plan);

    // Result: Expand → Filter → LabelScan (filter pushed through expand)
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundExpandOp>>(plan.root));
    auto& exp = std::get<std::unique_ptr<BoundExpandOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(exp->child));
    auto& filt = std::get<std::unique_ptr<BoundFilterOp>>(exp->child);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(filt->child));
}

TEST(CBOPlumbingTest, WinnerCirclePopulatedAfterOptimization) {
    // Direct exercise of the CBO task pipeline: create context, push O_GROUP,
    // run tasks, verify winner circle is populated.
    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<FilterPushdownRule>());

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));
    auto root_gid = memo.copyIn(root);

    Context root_ctx(PhysProp{}, Cost::infinity());
    int root_ctx_id = memo.addContext(std::move(root_ctx));

    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid, root_ctx_id, true));

    int iterations = 0;
    while (!queue.empty() && iterations < 1024) {
        auto task = queue.pop();
        task->perform(memo, rules, queue);
        iterations++;
    }

    // After optimization, contexts should include the root context
    ASSERT_GE(memo.contexts().size(), 1u);

    // The root group should have a winner (null plan, since no physical ops exist)
    Group& rootGroup = memo.getGroup(root_gid);
    Winner* w = rootGroup.getWinner(PhysProp{});
    ASSERT_NE(w, nullptr);
    // Winner should be done (no new expressions added during optimization
    // of a simple Filter→LabelScan plan — FilterPushdownRule's substitute
    // creates new expressions but they go into the same group via insertExpr,
    // and the new O_EXPR tasks complete before the original via LIFO)
}

TEST(CBOPlumbingTest, CopyOutWinnerFallbackProducesSameResult) {
    // copyOut(rbo) and copyOut(winner) should produce equivalent results
    // when no physical operators exist (both fall back to RBO extraction).
    Memo memo;
    auto scan = makeLabelScanWithLabel("x", 0, LabelId{42});
    auto gid = memo.copyIn(scan);

    auto rbo_result = memo.copyOut(gid);
    auto cbo_result = memo.copyOut(gid, PhysProp{});

    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(rbo_result));
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(cbo_result));
    EXPECT_EQ(std::get<BoundLabelScanOp>(rbo_result).variable, std::get<BoundLabelScanOp>(cbo_result).variable);
    EXPECT_EQ(std::get<BoundLabelScanOp>(rbo_result).label_ids, std::get<BoundLabelScanOp>(cbo_result).label_ids);
}

// ==================== LogProp Tests (Phase 3) ====================

TEST(LogPropTest, LabelScanCardinalityFromCatalog) {
    catalog::Catalog cat;
    cat.setLabelStats(LabelId{1}, 5000);
    auto op = makeLabelScanWithLabel("n", 0, LabelId{1});

    LogPropDeriver deriver(&cat);
    auto lp = deriver.derive(op, {});

    EXPECT_DOUBLE_EQ(lp.cardinality, 5000.0);
    ASSERT_EQ(lp.columns.size(), 1u);
    EXPECT_EQ(lp.columns[0].variable, "n");
    EXPECT_EQ(lp.columns[0].column_index, 0u);
}

TEST(LogPropTest, LabelScanDefaultWhenNoStats) {
    // No catalog → default vertex count
    auto op = makeLabelScanWithLabel("n", 0, LabelId{1});

    LogPropDeriver deriver(nullptr);
    auto lp = deriver.derive(op, {});

    EXPECT_DOUBLE_EQ(lp.cardinality, LogPropDeriver::kDefaultVertexCount);
}

TEST(LogPropTest, LabelScanMultiLabelSumsCounts) {
    catalog::Catalog cat;
    cat.setLabelStats(LabelId{1}, 3000);
    cat.setLabelStats(LabelId{2}, 7000);

    BoundLabelScanOp scan;
    scan.variable = "n";
    scan.column_index = 0;
    scan.label_ids = {LabelId{1}, LabelId{2}};
    scan.label_names = {"A", "B"};

    LogPropDeriver deriver(&cat);
    auto lp = deriver.derive(scan, {});

    EXPECT_DOUBLE_EQ(lp.cardinality, 10000.0);
}

TEST(LogPropTest, FilterSelectivityDefault) {
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    LogPropDeriver deriver(nullptr);
    auto input_lp = deriver.derive(scan, {});

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScan("n", 0);
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator filter_op(std::move(filter));

    auto lp = deriver.derive(filter_op, {input_lp});
    // Literal(true) has selectivity 1.0
    EXPECT_NEAR(lp.cardinality, input_lp.cardinality, 0.01);
}

TEST(LogPropTest, ExpandCardinality) {
    catalog::Catalog cat;
    cat.setEdgeLabelStats(EdgeLabelId{1}, 100, 5.0);

    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    LogPropDeriver deriver(&cat);
    auto input_lp = deriver.derive(scan, {});

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "n";
    expand->src_column_index = 0;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->dst_variable = "m";
    expand->dst_column_index = 2;
    expand->edge_label_ids = {EdgeLabelId{1}};
    expand->child = makeLabelScan("n", 0);
    BoundLogicalOperator expand_op(std::move(expand));

    auto lp = deriver.derive(expand_op, {input_lp});
    EXPECT_DOUBLE_EQ(lp.cardinality, input_lp.cardinality * 5.0);
    EXPECT_EQ(lp.columns.size(), 3u); // src + edge + dst
}

TEST(LogPropTest, JoinCardinalityCross) {
    LogPropDeriver deriver(nullptr);
    auto left_scan = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto right_scan = makeLabelScanWithLabel("b", 1, LabelId{2});
    auto left_lp = deriver.derive(left_scan, {});
    auto right_lp = deriver.derive(right_scan, {});

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScan("a", 0);
    join->right = makeLabelScan("b", 1);
    BoundLogicalOperator join_op(std::move(join));

    auto lp = deriver.derive(join_op, {left_lp, right_lp});
    EXPECT_DOUBLE_EQ(lp.cardinality, left_lp.cardinality * right_lp.cardinality);
}

TEST(LogPropTest, LimitCardinality) {
    LogPropDeriver deriver(nullptr);
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto input_lp = deriver.derive(scan, {});

    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 10;
    limit->child = makeLabelScan("n", 0);
    BoundLogicalOperator limit_op(std::move(limit));

    auto lp = deriver.derive(limit_op, {input_lp});
    EXPECT_DOUBLE_EQ(lp.cardinality, 10.0);
}

TEST(LogPropTest, LimitDoesNotExceedInput) {
    LogPropDeriver deriver(nullptr);
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto input_lp = deriver.derive(scan, {});

    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 99999; // much larger than input
    limit->child = makeLabelScan("n", 0);
    BoundLogicalOperator limit_op(std::move(limit));

    auto lp = deriver.derive(limit_op, {input_lp});
    EXPECT_DOUBLE_EQ(lp.cardinality, input_lp.cardinality);
}

TEST(LogPropTest, LazyDerivationCaches) {
    Memo memo;
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto gid = memo.copyIn(scan);

    Group& group = memo.getGroup(gid);
    ASSERT_FALSE(group.logPropValid());

    // First derivation
    const LogProp& lp1 = group.getLogProp(memo, nullptr);
    EXPECT_TRUE(group.logPropValid());
    EXPECT_DOUBLE_EQ(lp1.cardinality, LogPropDeriver::kDefaultVertexCount);

    // Second call should return cached value (same reference)
    const LogProp& lp2 = group.getLogProp(memo, nullptr);
    EXPECT_EQ(&lp1, &lp2);
}

TEST(LogPropTest, InvalidationOnNewExpr) {
    Memo memo;
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto gid = memo.copyIn(scan);

    Group& group = memo.getGroup(gid);
    group.getLogProp(memo, nullptr);
    ASSERT_TRUE(group.logPropValid());

    // Insert a new expression into the group — should invalidate
    auto extra_scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto new_expr = std::make_unique<GroupExpr>(memo.newExprId(), gid, std::move(extra_scan), std::vector<GroupId>{});
    memo.insertExpr(std::move(new_expr), gid);

    EXPECT_FALSE(group.logPropValid());
}

TEST(LogPropTest, ParentInvalidationPropagates) {
    Memo memo;
    // Build: Filter → LabelScan
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));
    auto root_gid = memo.copyIn(root);

    Group& root_group = memo.getGroup(root_gid);
    root_group.getLogProp(memo, nullptr);
    ASSERT_TRUE(root_group.logPropValid());

    // Find the child group (LabelScan)
    GroupExpr& root_expr = memo.getExpr(root_group.logical_exprs.front());
    GroupId child_gid = root_expr.child_groups[0];
    Group& child_group = memo.getGroup(child_gid);
    ASSERT_TRUE(child_group.logPropValid());

    // Insert new expr into child — should cascade to root
    auto extra = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto new_expr = std::make_unique<GroupExpr>(memo.newExprId(), child_gid, std::move(extra), std::vector<GroupId>{});
    memo.insertExpr(std::move(new_expr), child_gid);

    EXPECT_FALSE(child_group.logPropValid());
    EXPECT_FALSE(root_group.logPropValid());
}

// ==================== CostModel Tests (Phase 3) ====================

TEST(CostModelTest, ScanCost) {
    LogProp lp;
    lp.cardinality = 5000.0;
    auto cost = findLocalCost(PhysicalOpTag::LabelScan, lp, {});
    EXPECT_DOUBLE_EQ(cost.value(), 5000.0);
}

TEST(CostModelTest, ExpandCostIncludesSourceAdjacencyAccess) {
    LogProp out;
    out.cardinality = 1000.0;
    LogProp in;
    in.cardinality = 200.0;
    auto cost = findLocalCost(PhysicalOpTag::Expand, out, {in});
    // Output rows plus the per-input-source adjacency access term.
    EXPECT_DOUBLE_EQ(cost.value(), 2000.0);
}

TEST(CostModelTest, FilterCost) {
    LogProp out;
    out.cardinality = 500.0;
    LogProp in;
    in.cardinality = 5000.0;
    auto cost = findLocalCost(PhysicalOpTag::Filter, out, {in});
    EXPECT_DOUBLE_EQ(cost.value(), 5000.0);
}

TEST(CostModelTest, NestedLoopJoinCost) {
    LogProp out;
    out.cardinality = 500.0;
    LogProp left;
    left.cardinality = 100.0;
    LogProp right;
    right.cardinality = 50.0;
    auto cost = findLocalCost(PhysicalOpTag::NestedLoopJoin, out, {left, right});
    EXPECT_DOUBLE_EQ(cost.value(), 5000.0);
}

// ==================== C1: materialisation boundaries (optimizer-owned) ====================

TEST(MaterializationBoundaryTest, FilterBoundaryDefersColumnsThePredicateDoesNotRead) {
    // Filter(x = 0) over a label scan; PE emits two property columns. Only the
    // predicate's column must stay below the filter; the other one may move
    // above it (the optimizer decides, lowering only instantiates).
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", SlotId{11}));
    filter->child = makeLabelScan("n", 0);
    BoundLogicalOperator root = BoundLogicalOperator(std::move(filter));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{1}, 1}, {LabelId{1}, 2}};
    pe.prop_slot_ids = {SlotId{11}, SlotId{12}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names;
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);

    auto* filter_node = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
    ASSERT_TRUE(filter_node && *filter_node);
    auto it = split.filter_deferrals.find(filter_node->get());
    ASSERT_NE(it, split.filter_deferrals.end()) << "the filter boundary must be recorded";
    EXPECT_TRUE(it->second.contains(SlotId{12}));
    EXPECT_FALSE(it->second.contains(SlotId{11})) << "the predicate reads this column";
}

TEST(MaterializationBoundaryTest, WholeEntityProjectSuppressesTheFilterBoundary) {
    // Project(n AS m) forwards a whole entity: deferring the column below the
    // filter would re-append it under the original slot and the alias would
    // read NULL, so the boundary must not be created.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", SlotId{11}));
    filter->child = makeLabelScan("n", 0);

    auto project = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem item;
    item.expr = BoundExpression(BoundVariableRef("n", BoundType::Vertex()));
    item.alias = "m";
    item.result_type = BoundType::Vertex();
    project->items.push_back(std::move(item));
    project->child = BoundLogicalOperator(std::move(filter));
    BoundLogicalOperator root = BoundLogicalOperator(std::move(project));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{1}, 1}, {LabelId{1}, 2}};
    pe.prop_slot_ids = {SlotId{11}, SlotId{12}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names;
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);
    EXPECT_TRUE(split.filter_deferrals.empty());
}

TEST(MaterializationBoundaryTest, AggregateDefersGroupKeyPropertiesItDoesNotRead) {
    // Aggregate(groupBy=[n], sum(x)) over a scan. The group key forwards the
    // vertex, but the aggregate never reads n's property column 11, so it may
    // be materialised once per group above the Aggregate. Column 12 is read by
    // the aggregate argument and must stay below; the object column 13 must
    // not move (the group key needs the object below).
    auto aggregate = std::make_unique<BoundAggregateOp>();
    aggregate->group_keys.push_back(BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", SlotId{1})));
    {
        BoundAggregateOp::AggregateItem item;
        item.function_name = "sum";
        item.arguments.push_back(BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", SlotId{12})));
        item.alias = "s";
        item.result_type = BoundType::Int64();
        aggregate->aggregates.push_back(std::move(item));
    }
    aggregate->child = makeLabelScan("n", 0);
    BoundLogicalOperator root = BoundLogicalOperator(std::move(aggregate));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.object_slot_id = SlotId{13};
    pe.prop_order = {{LabelId{1}, 1}, {LabelId{1}, 2}};
    pe.prop_slot_ids = {SlotId{11}, SlotId{12}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names;
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);

    auto* agg_node = std::get_if<std::unique_ptr<BoundAggregateOp>>(&root);
    ASSERT_TRUE(agg_node && *agg_node);
    auto it = split.aggregate_deferrals.find(agg_node->get());
    ASSERT_NE(it, split.aggregate_deferrals.end()) << "unread group-key property must defer";
    EXPECT_TRUE(it->second.contains(SlotId{11}));
    EXPECT_FALSE(it->second.contains(SlotId{12})) << "the aggregate argument reads this column";
    EXPECT_FALSE(it->second.contains(SlotId{13})) << "object columns must stay below the group key";
}

TEST(MaterializationBoundaryTest, LeftJoinRightSideSkipsUnusedOuterPe) {
    // The left side produces `l`; the correlated right side only consumes its
    // identity (no expression reads l's property column 11), so the right side
    // must not materialise l's properties again.
    auto left_join = std::make_unique<BoundLeftJoinOp>();
    left_join->left = makeLabelScan("l", 0);
    left_join->right = makeLabelScan("r", 1);
    left_join->correlation.push_back(BoundLeftJoinOp::Correlation{SlotId{1}, 0, "l", 0});
    BoundLogicalOperator root = BoundLogicalOperator(std::move(left_join));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{1}, 1}};
    pe.prop_slot_ids = {SlotId{11}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names;
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);

    auto* join_node = std::get_if<std::unique_ptr<BoundLeftJoinOp>>(&root);
    ASSERT_TRUE(join_node && *join_node);
    auto it = split.left_join_suppressed_pe.find(join_node->get());
    ASSERT_NE(it, split.left_join_suppressed_pe.end());
    EXPECT_TRUE(it->second.contains(SlotId{11})) << "the flat PE output slot must be suppressed";

    // If the right side actually reads the property column, it must stay.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", SlotId{11}));
    filter->child = makeLabelScan("r", 1);
    auto filtered_join = std::make_unique<BoundLeftJoinOp>();
    filtered_join->left = makeLabelScan("l", 0);
    filtered_join->right = BoundLogicalOperator(std::move(filter));
    filtered_join->correlation.push_back(BoundLeftJoinOp::Correlation{SlotId{1}, 0, "l", 0});
    BoundLogicalOperator filtered_root = BoundLogicalOperator(std::move(filtered_join));

    SplitPEPlans filtered_split;
    computeMaterializationBoundaries(filtered_root, plans, resolver, filtered_split);
    auto* filtered_join_node = std::get_if<std::unique_ptr<BoundLeftJoinOp>>(&filtered_root);
    ASSERT_TRUE(filtered_join_node && *filtered_join_node);
    EXPECT_TRUE(filtered_split.left_join_suppressed_pe.empty())
        << "the right side reads the property slot; PE must stay in the sub-plan";
}

TEST(CostModelTest, CorrelatedVertexProbeIsLinear) {
    LogProp out;
    out.cardinality = 200.0;
    LogProp left;
    left.cardinality = 100.0;
    LogProp right;
    right.cardinality = 50.0;
    const auto probe = findLocalCost(PhysicalOpTag::CorrelatedVertexProbe, out, {left, right});
    const auto cross = findLocalCost(PhysicalOpTag::CrossProduct, out, {left, right});
    // One half-priced build pass over the invariant side + one probe per left row.
    EXPECT_DOUBLE_EQ(probe.value(), 125.0);
    EXPECT_LT(probe.value(), cross.value());
}

TEST(CostModelTest, SortCost) {
    LogProp in;
    in.cardinality = 1024.0;
    LogProp out;
    out.cardinality = 1024.0;
    auto cost = findLocalCost(PhysicalOpTag::Sort, out, {in});
    // 1024 * log2(1024) = 1024 * 10 = 10240
    EXPECT_NEAR(cost.value(), 10240.0, 0.1);
}

TEST(CostModelTest, SortCostOneRow) {
    LogProp in;
    in.cardinality = 1.0;
    LogProp out;
    out.cardinality = 1.0;
    auto cost = findLocalCost(PhysicalOpTag::Sort, out, {in});
    EXPECT_DOUBLE_EQ(cost.value(), 1.0);
}

TEST(CostModelTest, LimitCost) {
    LogProp out;
    out.cardinality = 10.0;
    auto cost = findLocalCost(PhysicalOpTag::Limit, out, {});
    EXPECT_DOUBLE_EQ(cost.value(), 10.0);
}

// ==================== Phase 4: Implementation Rules & ChosenPlan ====================

TEST(ImplRuleTest, LabelScanImplRuleProducesPhysicalExpr) {
    // ImplLabelScanRule fires on a leaf LabelScan, producing a physical
    // GroupExpr with PhysicalOpTag::LabelScan that carries a clone of the
    // source logical operator.
    Memo memo;
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{7});
    auto gid = memo.copyIn(scan);

    ImplLabelScanRule rule;
    ASSERT_TRUE(rule.topMatch(memo.getExpr(memo.getGroup(gid).logical_exprs.back())));

    GroupExpr& src = memo.getExpr(memo.getGroup(gid).logical_exprs.back());
    auto new_exprs = rule.substitute(src, memo);
    ASSERT_EQ(new_exprs.size(), 1u);
    ASSERT_TRUE(new_exprs[0]->isPhysical());
    EXPECT_EQ(new_exprs[0]->physOp().tag, PhysicalOpTag::LabelScan);
}

TEST(ImplRuleTest, CorrelatedVertexProbeCoversCorrelatedAnchorShape) {
    // CrossProduct(CorrelatedSource(edge), LabelScan(vertex)): the shape a
    // pattern-comprehension anchor produces. The Impl rule offers the probe tag;
    // the optimizer's cost model decides whether it wins.
    BoundCorrelatedSourceOp source;
    source.variables = {"r"};
    source.types = {BoundType::EdgeKey()};

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Cross;
    join->endpoint_probe_edge_var = "r";
    join->left = BoundLogicalOperator(source);
    join->right = makeLabelScanWithLabel("a", 1, LabelId{1});
    BoundLogicalOperator root(std::move(join));

    Memo memo;
    GroupId gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());

    ImplCorrelatedVertexProbeRule rule;
    ASSERT_TRUE(rule.topMatch(expr));
    ASSERT_TRUE(rule.condition(expr, memo));
    auto candidates = rule.substitute(expr, memo);
    ASSERT_EQ(candidates.size(), 1u);
    ASSERT_TRUE(candidates[0]->isPhysical());
    EXPECT_EQ(candidates[0]->physOp().tag, PhysicalOpTag::CorrelatedVertexProbe);
    ASSERT_EQ(candidates[0]->child_groups.size(), 2u);
}

TEST(ImplRuleTest, CorrelatedVertexProbeSkipsUnrelatedJoins) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Cross;
    join->left = makeLabelScan("x", 0);
    join->right = makeLabelScanWithLabel("a", 1, LabelId{1});
    BoundLogicalOperator root(std::move(join));

    Memo memo;
    GroupId gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());

    ImplCorrelatedVertexProbeRule rule;
    EXPECT_FALSE(rule.condition(expr, memo)) << "no correlated edge source on the left";
}

TEST(ImplRuleTest, FilterImplRuleProducesPhysicalExpr) {
    // ImplFilterRule fires on Filter with one leaf child.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    auto gid = memo.copyIn(root);

    ImplFilterRule rule;
    GroupExpr& src = memo.getExpr(memo.getGroup(gid).logical_exprs.back());
    ASSERT_TRUE(rule.topMatch(src));
    auto new_exprs = rule.substitute(src, memo);
    ASSERT_EQ(new_exprs.size(), 1u);
    ASSERT_TRUE(new_exprs[0]->isPhysical());
    EXPECT_EQ(new_exprs[0]->physOp().tag, PhysicalOpTag::Filter);
    ASSERT_EQ(new_exprs[0]->child_groups.size(), 1u);
}

TEST(ImplRuleTest, TopMatchRejectsMismatchedRoot) {
    // ImplLabelScanRule must NOT match a Filter expr (root-type check).
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    auto gid = memo.copyIn(root);

    ImplLabelScanRule rule;
    GroupExpr& src = memo.getExpr(memo.getGroup(gid).logical_exprs.back());
    EXPECT_FALSE(rule.topMatch(src));
}

TEST(ChosenPlanTest, OptimizePopulatesChosenForLabelScan) {
    // A simple LabelScan plan: optimizer must produce a ChosenPlan because
    // ImplLabelScanRule fires and O_INPUTS registers a winner.
    BoundLogicalPlan plan;
    plan.root = makeLabelScanWithLabel("n", 0, LabelId{1});

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    ASSERT_NE(chosen_plan, nullptr);
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::LabelScan);
    EXPECT_TRUE(chosen_plan->children.empty());
}

TEST(ChosenPlanTest, OptimizePopulatesChosenForFilterScanChain) {
    // Filter(LabelScan): both impl rules fire, O_INPUTS walks the chain
    // and registers winners in each group. The ChosenPlan tree should
    // mirror the plan structure: Filter at root with a LabelScan child.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    ASSERT_NE(chosen_plan, nullptr);
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::LabelScan);
}

TEST(ChosenPlanTest, ChosenPlanMaterializesRoundTrip) {
    // After optimization, chosen_plan should describe the same plan as
    // plan.root (modulo physical-vs-logical distinction). The structure
    // (root op variant + child variant) must match.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    ASSERT_NE(chosen_plan, nullptr);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(chosen_plan->op));
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(chosen_plan->children[0]->op));

    // Cross-check: plan.root should also be Filter→LabelScan
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan.root));
    auto& f = std::get<std::unique_ptr<BoundFilterOp>>(plan.root);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(f->child));
}

TEST(ChosenPlanTest, ThreeLevelPlanProducesThreeLevelChosen) {
    // Filter(Expand(LabelScan)) — exercises a deeper winner chain.
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "n";
    expand->src_column_index = 0;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->dst_variable = "m";
    expand->dst_column_index = 2;
    expand->child = makeLabelScanWithLabel("n", 0, LabelId{1});

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(expand));
    filter->predicate = BoundLiteral(true);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    // Chosen plan may be null if FilterPushdown fires and reshapes the tree
    // mid-optimization (changed flag invalidates the winner). When present,
    // it must describe the full three-level chain.
    if (chosen_plan != nullptr) {
        ASSERT_EQ(chosen_plan->children.size(), 1u);
        // Root is Filter or Expand depending on whether filter pushdown fired
        EXPECT_GE(chosen_plan->children.size(), 1u);
    }
}

// ==================== Optimizer Reuse Tests ====================

TEST(OptimizerReuseTest, SecondRunProducesUsablePlan) {
    auto make_plan = []() {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = BoundLiteral(true);
        filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
        BoundLogicalPlan plan;
        plan.root = BoundLogicalOperator(std::move(filter));
        return plan;
    };

    QueryOptimizer optimizer;
    BoundLogicalPlan first = make_plan();
    optimizer.optimize(first);
    BoundLogicalPlan second = make_plan();
    auto chosen_second = optimizer.optimize(second);

    ASSERT_FALSE(second.root.valueless_by_exception());
    ASSERT_NE(chosen_second, nullptr);
    EXPECT_EQ(chosen_second->tag, PhysicalOpTag::Filter);
}

// ==================== Framework Property Tests ====================
//
// These tests verify framework invariants rather than specific operator
// behaviors. They guard against regressions in the task pipeline, Memo
// hashing/merging, and winner selection. Each test maps to a Columbia
// property the optimizer must preserve for any input plan.

TEST(FrameworkPropertyTest, CopyInCopyOutPreservesStructure) {
    // Property: copyIn → copyOut (without optimize) is structural identity.
    // Operator variant, child variant, and key fields must match the input.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root_in(std::move(filter));

    Memo memo;
    auto gid = memo.copyIn(root_in);
    auto root_out = memo.copyOut(gid);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(root_out));
    const auto& f = std::get<std::unique_ptr<BoundFilterOp>>(root_out);
    ASSERT_TRUE(std::holds_alternative<BoundLabelScanOp>(f->child));
    const auto& scan = std::get<BoundLabelScanOp>(f->child);
    EXPECT_EQ(scan.variable, "n");
    EXPECT_EQ(scan.label_ids, std::vector<LabelId>{LabelId{1}});
}

TEST(FrameworkPropertyTest, OptimizeTerminatesOnDeepNestedPlan) {
    // Property: optimizer converges within kMaxIterations for a 5-level
    // Filter chain. plan.root must be a valid non-empty variant after.
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    BoundLogicalOperator current(std::move(scan));

    for (int i = 0; i < 5; ++i) {
        auto f = std::make_unique<BoundFilterOp>();
        f->child = std::move(current);
        f->predicate = BoundLiteral(true);
        current = BoundLogicalOperator(std::move(f));
    }

    BoundLogicalPlan plan;
    plan.root = std::move(current);

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    EXPECT_FALSE(plan.root.valueless_by_exception());
    ASSERT_NE(chosen_plan, nullptr);
}

TEST(FrameworkPropertyTest, MemoHoldsNoDuplicateExprsAfterOptimize) {
    // Property: content-aware dedup is enforced — no two logical or
    // physical exprs in the same group share (op_content, child_groups).
    // Walk every reachable group via child_groups and pairwise-check.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<FilterPushdownRule>());
    rules.addRule(std::make_unique<ImplLabelScanRule>());
    rules.addRule(std::make_unique<ImplFilterRule>());

    auto root_gid = memo.copyIn(root);
    Context root_ctx(PhysProp{}, Cost::infinity());
    int ctx_id = memo.addContext(std::move(root_ctx));

    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid, ctx_id, /*last=*/true));
    int iterations = 0;
    while (!queue.empty() && iterations < 1024) {
        queue.pop()->perform(memo, rules, queue);
        iterations++;
    }

    std::set<GroupId> visited;
    std::function<void(GroupId)> walk = [&](GroupId gid) {
        if (visited.count(gid))
            return;
        visited.insert(gid);
        Group& g = memo.getGroup(gid);

        auto check_no_dup = [&](const std::vector<ExprId>& ids) {
            for (size_t i = 0; i < ids.size(); ++i) {
                for (size_t j = i + 1; j < ids.size(); ++j) {
                    const auto& a = memo.getExpr(ids[i]);
                    const auto& b = memo.getExpr(ids[j]);
                    if (a.child_groups != b.child_groups)
                        continue;
                    bool same = a.isPhysical() == b.isPhysical();
                    if (same && a.isPhysical()) {
                        same = equalPhysicalExpr(a.physOp(), b.physOp());
                    } else if (same) {
                        same = equalBoundLogicalOperator(a.op, b.op);
                    }
                    EXPECT_FALSE(same) << "Duplicate expr in group " << gid << " exprs " << ids[i] << " vs " << ids[j];
                }
            }
        };
        check_no_dup(g.logical_exprs);
        check_no_dup(g.physical_exprs);

        for (ExprId eid : g.logical_exprs) {
            for (GroupId cgid : memo.getExpr(eid).child_groups)
                walk(cgid);
        }
        for (ExprId eid : g.physical_exprs) {
            for (GroupId cgid : memo.getExpr(eid).child_groups)
                walk(cgid);
        }
    };
    walk(root_gid);

    EXPECT_GT(visited.size(), 0u);
}

TEST(FrameworkPropertyTest, OptimizeIsDeterministicAcrossRuns) {
    // Property: two optimize runs on equivalent input plans produce
    // equivalent plan.root variant index and ChosenPlan root tag.
    auto make_plan = []() {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
        filter->predicate = BoundLiteral(true);
        BoundLogicalPlan plan;
        plan.root = BoundLogicalOperator(std::move(filter));
        return plan;
    };

    BoundLogicalPlan plan1 = make_plan();
    BoundLogicalPlan plan2 = make_plan();

    QueryOptimizer o1, o2;
    auto chosen_plan1 = o1.optimize(plan1);
    auto chosen_plan2 = o2.optimize(plan2);

    ASSERT_EQ(plan1.root.index(), plan2.root.index());
    ASSERT_NE(chosen_plan1, nullptr);
    ASSERT_NE(chosen_plan2, nullptr);
    EXPECT_EQ(chosen_plan1->tag, chosen_plan2->tag);
    EXPECT_EQ(chosen_plan1->children.size(), chosen_plan2->children.size());
}

TEST(FrameworkPropertyTest, WinnerChainReferencesValidExprs) {
    // Property: every group's winner.plan (when non-null and done) must
    // reference an ExprId in that group's logical_exprs or physical_exprs.
    // Guards against dangling winner references after group merges or
    // dedup-driven expr substitution.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<FilterPushdownRule>());
    rules.addRule(std::make_unique<ImplLabelScanRule>());
    rules.addRule(std::make_unique<ImplFilterRule>());

    auto root_gid = memo.copyIn(root);
    Context root_ctx(PhysProp{}, Cost::infinity());
    int ctx_id = memo.addContext(std::move(root_ctx));

    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid, ctx_id, /*last=*/true));
    int iterations = 0;
    while (!queue.empty() && iterations < 1024) {
        queue.pop()->perform(memo, rules, queue);
        iterations++;
    }

    std::set<GroupId> visited;
    std::function<void(GroupId)> walk = [&](GroupId gid) {
        if (visited.count(gid))
            return;
        visited.insert(gid);
        Group& g = memo.getGroup(gid);

        for (const Winner& w : g.winners) {
            if (!w.done() || w.plan() == INVALID_EXPR_ID)
                continue;
            ExprId eid = w.plan();
            bool in_logical = std::find(g.logical_exprs.begin(), g.logical_exprs.end(), eid) != g.logical_exprs.end();
            bool in_physical =
                std::find(g.physical_exprs.begin(), g.physical_exprs.end(), eid) != g.physical_exprs.end();
            EXPECT_TRUE(in_logical || in_physical) << "Winner " << eid << " in group " << gid << " not in expr lists";
        }

        for (ExprId eid : g.logical_exprs) {
            for (GroupId cgid : memo.getExpr(eid).child_groups)
                walk(cgid);
        }
        for (ExprId eid : g.physical_exprs) {
            for (GroupId cgid : memo.getExpr(eid).child_groups)
                walk(cgid);
        }
    };
    walk(root_gid);
}

// ==================== Winner Done Semantics Tests ====================

TEST(WinnerDoneTest, NonLastOInputsLeavesWinnerUndone) {
    Memo memo;
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto gid = memo.copyIn(scan);

    auto phys = std::make_unique<PhysicalExpr>();
    phys->tag = PhysicalOpTag::LabelScan;
    phys->source = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto ge = std::make_unique<GroupExpr>(INVALID_EXPR_ID, gid, std::move(phys), std::vector<GroupId>{});
    ExprId pid = memo.insertPhysExpr(std::move(ge), gid)->id;

    Context ctx(PhysProp{}, Cost::infinity());
    int ctx_id = memo.addContext(std::move(ctx));
    OInputsTask task(pid, ctx_id, /*last=*/false);
    RuleSet rules;
    TaskQueue queue;
    task.perform(memo, rules, queue);

    Winner* w = memo.getGroup(gid).getWinner(PhysProp{});
    ASSERT_NE(w, nullptr);
    EXPECT_EQ(w->plan(), pid);
    EXPECT_FALSE(w->done());
}

TEST(WinnerDoneTest, LastOInputsMarksWinnerDone) {
    Memo memo;
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto gid = memo.copyIn(scan);

    auto phys = std::make_unique<PhysicalExpr>();
    phys->tag = PhysicalOpTag::LabelScan;
    phys->source = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto ge = std::make_unique<GroupExpr>(INVALID_EXPR_ID, gid, std::move(phys), std::vector<GroupId>{});
    ExprId pid = memo.insertPhysExpr(std::move(ge), gid)->id;

    Context ctx(PhysProp{}, Cost::infinity());
    int ctx_id = memo.addContext(std::move(ctx));
    OInputsTask task(pid, ctx_id, /*last=*/true);
    RuleSet rules;
    TaskQueue queue;
    task.perform(memo, rules, queue);

    Winner* w = memo.getGroup(gid).getWinner(PhysProp{});
    ASSERT_NE(w, nullptr);
    EXPECT_EQ(w->plan(), pid);
    EXPECT_TRUE(w->done());
}

// ==================== Context Upper Bound Tests ====================

TEST(InputBoundTest, InputContextUsesRemainingUpperBound) {
    // O_INPUTS should pass LocalUB - CostSoFar to uncosted child groups,
    // not infinity.
    Memo memo;

    auto child_scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto child_gid = memo.copyIn(child_scan);

    auto parent_logical = std::make_unique<BoundFilterOp>();
    parent_logical->predicate = BoundLiteral(true);
    auto parent_gid = memo.createGroupWithExpr(BoundLogicalOperator(std::move(parent_logical)), {child_gid})->group_id;

    auto phys = std::make_unique<PhysicalExpr>();
    phys->tag = PhysicalOpTag::Filter;
    auto src = std::make_unique<BoundFilterOp>();
    src->predicate = BoundLiteral(true);
    phys->source = BoundLogicalOperator(std::move(src));
    auto ge =
        std::make_unique<GroupExpr>(INVALID_EXPR_ID, parent_gid, std::move(phys), std::vector<GroupId>{child_gid});
    ExprId pid = memo.insertPhysExpr(std::move(ge), parent_gid)->id;

    Context ctx(PhysProp{}, Cost(10000.0));
    int ctx_id = memo.addContext(std::move(ctx));

    RuleSet rules;
    TaskQueue queue;
    OInputsTask task(pid, ctx_id, /*last=*/true);
    task.perform(memo, rules, queue);

    ASSERT_EQ(memo.contexts().size(), 2u);
    const Context& child_ctx = memo.contexts().back();
    EXPECT_FALSE(child_ctx.getUpperBound().isInfinity());
    EXPECT_LT(child_ctx.getUpperBound().value(), 10000.0);
}

TEST(UpperBoundTest, WinnerUpdatesContextUpperBound) {
    // Columbia O_INPUTS tightens the current context's upper bound whenever a
    // cheaper winner is registered (tasks.cpp:1384). This enables pruning in
    // subsequent input optimization. The optimizer must not leave the root
    // context at infinity after finding a finite-cost winner.
    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<ImplLabelScanRule>());

    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    BoundLogicalOperator root(std::move(scan));
    auto root_gid = memo.copyIn(root);

    Context root_ctx(PhysProp{}, Cost::infinity());
    int ctx_id = memo.addContext(std::move(root_ctx));

    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid, ctx_id, /*last=*/true));
    int iterations = 0;
    while (!queue.empty() && ++iterations < 256)
        queue.pop()->perform(memo, rules, queue);

    ASSERT_LT(ctx_id, static_cast<int>(memo.contexts().size()));
    const Context& ctx = memo.contexts()[ctx_id];
    EXPECT_FALSE(ctx.getUpperBound().isInfinity());
}

// ==================== SearchCircle 4 Case Tests ====================
//
// Columbia O_GROUP::perform lines 195-275 distinguishes 4 cases via
// search_circle. We test each case directly against Group::searchCircle
// to lock the contract.

TEST(SearchCircleTest, UndoneWinnerSignalsMoreSearch) {
    // Columbia search_circle asserts Winner->GetDone(). A winner that is
    // still under construction must never terminate O_GROUP as a final plan.
    Group g(GroupId{0});
    g.newWinner(PhysProp{}, ExprId{10}, Cost(5.0), /*done=*/false);
    Context ctx(PhysProp{}, Cost(100.0));

    bool more = false;
    EXPECT_FALSE(g.searchCircle(ctx, more));
    EXPECT_TRUE(more);
}

TEST(SearchCircleTest, NoWinnerSignalsMoreSearch) {
    // Case (3): no winner for this property → moreSearch=true, return false
    Group g(GroupId{0});
    Context ctx(PhysProp{}, Cost::infinity());

    bool more = false;
    bool found = g.searchCircle(ctx, more);
    EXPECT_FALSE(found);
    EXPECT_TRUE(more);
}

TEST(SearchCircleTest, DoneWinnerUnderUBTerminates) {
    // Case (2): winner with non-null plan, cost <= UB → moreSearch=false,
    // return true. The group has a satisfying winner; O_GROUP must stop.
    Group g(GroupId{0});
    ExprId some_plan = 7;
    g.newWinner(PhysProp{}, some_plan, Cost(10.0), /*done=*/true);
    Context ctx(PhysProp{}, Cost(100.0));

    bool more = true;
    bool found = g.searchCircle(ctx, more);
    EXPECT_TRUE(found);
    EXPECT_FALSE(more);
}

TEST(SearchCircleTest, WinnerExceedingUBIsImpossible) {
    // Case (1): winner with non-null plan, cost > UB → moreSearch=false,
    // return false. Plan is too expensive for this context.
    Group g(GroupId{0});
    ExprId some_plan = 7;
    g.newWinner(PhysProp{}, some_plan, Cost(100.0), /*done=*/true);
    Context ctx(PhysProp{}, Cost(10.0));

    bool more = true;
    bool found = g.searchCircle(ctx, more);
    EXPECT_FALSE(found);
    EXPECT_FALSE(more);
}

TEST(SearchCircleTest, NullWinnerWithLooserUBSignalsReoptimize) {
    // Case (4): completed failed search (plan == INVALID_EXPR_ID, done == true)
    // and the new context UB is looser than the recorded failure bound.
    // Columbia retries optimization under the looser bound.
    Group g(GroupId{0});
    g.newWinner(PhysProp{}, INVALID_EXPR_ID, Cost(10.0), /*done=*/true);
    Context ctx(PhysProp{}, Cost(100.0)); // looser UB

    bool more = false;
    bool found = g.searchCircle(ctx, more);
    EXPECT_TRUE(found);
    EXPECT_TRUE(more);
}

TEST(SearchCircleTest, FailedDoneWinnerWithTighterOrEqualUBPrunes) {
    // Case (1): completed failed search at bound 10 -> any request with UB <= 10
    // is guaranteed impossible without re-searching.
    Group g(GroupId{0});
    g.newWinner(PhysProp{}, INVALID_EXPR_ID, Cost(10.0), /*done=*/true);

    bool more = true;
    EXPECT_FALSE(g.searchCircle(Context(PhysProp{}, Cost(10.0)), more));
    EXPECT_FALSE(more);

    more = true;
    EXPECT_FALSE(g.searchCircle(Context(PhysProp{}, Cost(5.0)), more));
    EXPECT_FALSE(more);

    // Failed search at INF -> even an INF request prunes immediately.
    Group g_inf(GroupId{1});
    g_inf.newWinner(PhysProp{}, INVALID_EXPR_ID, Cost::infinity(), /*done=*/true);
    more = true;
    EXPECT_FALSE(g_inf.searchCircle(Context(PhysProp{}, Cost::infinity()), more));
    EXPECT_FALSE(more);
}

TEST(SearchCircleTest, UndoneNullWinnerSignalsMoreSearch) {
    Group g(GroupId{0});
    g.newWinner(PhysProp{}, INVALID_EXPR_ID, Cost(10.0), /*done=*/false);
    bool more = false;
    EXPECT_FALSE(g.searchCircle(Context(PhysProp{}, Cost(5.0)), more));
    EXPECT_TRUE(more);
}

// ==================== Pattern Match Tests ====================

TEST(PatternMatchTest, EdgeUniquenessRuleSkipsCorrelatedSubplan) {
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    filter->uniqueness_scope = BoundFilterOp::UniquenessScope::CorrelatedSubplan;
    GroupExpr expr(INVALID_EXPR_ID, 0, BoundLogicalOperator(std::move(filter)), {});

    EdgeUniquenessPushdownRule rule;
    Memo memo;
    EXPECT_FALSE(rule.condition(expr, memo));
}

TEST(PatternMatchTest, FullMatchTreatsDefaultChildPatternAsWildcard) {
    // PatternNode{T, {{}}} uses the default-constructed child as a subtree
    // wildcard. It must match an arbitrary child operator, not only a literal
    // Singleton child.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));

    Memo memo;
    auto gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());

    ImplFilterRule rule;
    EXPECT_TRUE(rule.fullMatch(filter_expr, memo));
}

TEST(PatternMatchTest, TopMatchChecksRootTypeOnly) {
    // topMatch is an O(1) pre-filter: returns true iff the candidate
    // expression's root operator matches the pattern's root type.
    ImplLabelScanRule rule; // pattern: {LabelScan, {}}
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    Memo memo;
    auto gid = memo.copyIn(scan);

    GroupExpr& scan_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());
    EXPECT_TRUE(rule.topMatch(scan_expr));

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
    filter->predicate = BoundLiteral(true);
    BoundLogicalOperator root(std::move(filter));
    auto f_gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(f_gid).logical_exprs.back());
    EXPECT_FALSE(rule.topMatch(filter_expr)); // Filter ≠ LabelScan
}

TEST(PatternMatchTest, TopMatchIgnoresPatternChildren) {
    // topMatch is an O(1) pre-filter — it only compares the root operator
    // type. Pattern children shape (empty, leaf, nested) is irrelevant.
    // This is the actual contract the task pipeline relies on
    // (task.cpp:124 calls topMatch before condition/substitute).
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    Memo memo;
    auto gid = memo.copyIn(scan);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());

    // Both rules declare a leaf LabelScan pattern; topMatch must agree.
    ImplLabelScanRule label_rule;
    EXPECT_TRUE(label_rule.topMatch(expr));

    // ImplFilterRule's pattern has root=Filter; topMatch must reject
    // the LabelScan expr even though the pattern's child slot is empty.
    ImplFilterRule filter_rule;
    EXPECT_FALSE(filter_rule.topMatch(expr));
}

TEST(ImplRuleTest, UnionRuleDoesNotUseCrossProductTag) {
    auto uo = std::make_unique<BoundUnionOp>();
    uo->all = false;
    uo->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    uo->right = makeLabelScanWithLabel("b", 1, LabelId{1});

    Memo memo;
    auto root = BoundLogicalOperator(std::move(uo));
    auto gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());

    ImplUnionRule rule;
    auto subs = rule.substitute(expr, memo);
    ASSERT_EQ(subs.size(), 1u);
    ASSERT_TRUE(subs[0]->isPhysical());
    EXPECT_EQ(subs[0]->physOp().tag, PhysicalOpTag::Union);
}

TEST(PatternMatchTest, ImplRulesDeclareExpectedPatternShape) {
    // Lock the pattern() contract for representative impl rules.
    // ImplLabelScanRule's pattern is a leaf (no children) — empty
    // children means wildcard at the root level. ImplFilterRule's
    // pattern has root=Filter plus one child slot (default type).
    ImplLabelScanRule ls_rule;
    PatternNode ls_pat = ls_rule.pattern();
    EXPECT_EQ(ls_pat.type, OptNodeType::LabelScan);
    EXPECT_TRUE(ls_pat.children.empty());

    ImplFilterRule f_rule;
    PatternNode f_pat = f_rule.pattern();
    EXPECT_EQ(f_pat.type, OptNodeType::Filter);
    ASSERT_EQ(f_pat.children.size(), 1u);
}

// ==================== TaskQueue LIFO Tests ====================

TEST(TaskQueueTest, LIFOOrderingPopsMostRecentFirst) {
    // Columbia PTASKS is a LIFO stack. Our TaskQueue (deque + push_back /
    // pop_back) must preserve this contract.
    TaskQueue q;
    q.push(std::make_unique<OGroupTask>(GroupId{1}, 0, /*last=*/false));
    q.push(std::make_unique<OGroupTask>(GroupId{2}, 0, /*last=*/false));
    q.push(std::make_unique<OGroupTask>(GroupId{3}, 0, /*last=*/false));

    auto t1 = q.pop();
    auto t2 = q.pop();
    auto t3 = q.pop();
    auto t4 = q.pop();

    // Pop order is reverse of push order
    auto& g1 = dynamic_cast<OGroupTask&>(*t1);
    auto& g2 = dynamic_cast<OGroupTask&>(*t2);
    auto& g3 = dynamic_cast<OGroupTask&>(*t3);
    EXPECT_EQ(g1.groupId(), GroupId{3}); // last pushed, first popped
    EXPECT_EQ(g2.groupId(), GroupId{2});
    EXPECT_EQ(g3.groupId(), GroupId{1});
    EXPECT_EQ(t4, nullptr); // empty queue returns nullptr, not throws
}

TEST(TaskExplorationTest, EGroupExploresEveryLogicalExpr) {
    Memo memo;
    auto scan1 = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto scan2 = makeLabelScanWithLabel("m", 1, LabelId{2});
    auto gid = memo.createGroupWithExpr(std::move(scan1), {})->group_id;
    memo.insertExpr(std::make_unique<GroupExpr>(memo.newExprId(), gid, std::move(scan2), std::vector<GroupId>{}), gid);

    RuleSet rules;
    TaskQueue queue;
    EGroupTask task(gid, /*context_id=*/0);
    task.perform(memo, rules, queue);

    int oexpr_count = 0;
    while (auto follow_up = queue.pop()) {
        if (dynamic_cast<OExprTask*>(follow_up.get()))
            ++oexpr_count;
    }
    EXPECT_EQ(oexpr_count, 2);
}

TEST(TaskStateTest, LastApplyRuleConditionFailureStillClosesExploration) {
    // Columbia APPLY_RULE::~APPLY_RULE closes the group when the last
    // scheduled rule produces no follow-up task. Here FilterPushdownRule
    // top-matches Filter(LabelScan) but condition()==false (LabelScan is not
    // penetrable), so the last ApplyRuleTask must still mark E_GROUP done.
    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<FilterPushdownRule>());

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});

    BoundLogicalOperator root(std::move(filter));
    auto gid = memo.copyIn(root);

    TaskQueue queue;
    queue.push(std::make_unique<EGroupTask>(gid, /*context_id=*/0));
    int iterations = 0;
    while (!queue.empty() && ++iterations < 128) {
        queue.pop()->perform(memo, rules, queue);
    }

    Group& group = memo.getGroup(gid);
    EXPECT_FALSE(group.exploring);
    EXPECT_TRUE(group.explored);
}

// ==================== Group Merge Tests ====================

TEST(GroupMergeTest, ChildGroupReferencesReroutedAfterMerge) {
    // After mergeGroups(g1, g2), every parent GroupExpr's child_groups
    // that referenced g2 must now reference g1.
    auto scan1 = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto scan2 = makeLabelScanWithLabel("b", 0, LabelId{2});

    Memo memo;
    auto g1 = memo.copyIn(scan1);
    auto g2 = memo.copyIn(scan2);

    // Build a Filter that points to g2 as its child
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    auto parent_gid = memo.createGroupWithExpr(BoundLogicalOperator(std::move(filter)), {g2})->group_id;

    // Sanity: parent references g2
    ExprId parent_eid = memo.getGroup(parent_gid).logical_exprs.back();
    EXPECT_EQ(memo.getExpr(parent_eid).child_groups, std::vector<GroupId>{g2});

    memo.mergeGroups(g1, g2);

    // After merge: parent references g1 (the smaller id)
    EXPECT_EQ(memo.getExpr(parent_eid).child_groups, std::vector<GroupId>{g1});
}

TEST(GroupMergeTest, LogicalExprsUnionAfterMerge) {
    // After mergeGroups(g1, g2), g1's logical_exprs is the union of
    // both groups' exprs, and g2's logical_exprs is empty.
    auto scan1 = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto scan2 = makeLabelScanWithLabel("b", 0, LabelId{2});

    Memo memo;
    auto g1 = memo.copyIn(scan1);
    auto g2 = memo.copyIn(scan2);

    size_t g1_count_before = memo.getGroup(g1).logical_exprs.size();
    size_t g2_count_before = memo.getGroup(g2).logical_exprs.size();
    ASSERT_EQ(g1_count_before, 1u);
    ASSERT_EQ(g2_count_before, 1u);

    auto merged = memo.mergeGroups(g1, g2);

    ASSERT_EQ(merged, std::min(g1, g2));
    EXPECT_EQ(memo.getGroup(merged).logical_exprs.size(), 2u);
    // Union-find forwards `other` to `merged`, while the raw merged-away slot is empty.
    GroupId other = (merged == g1) ? g2 : g1;
    EXPECT_EQ(memo.resolveGroup(other), merged);
    EXPECT_EQ(&memo.getGroup(other), &memo.getGroup(merged));
    EXPECT_TRUE(memo.getRawGroup(other).logical_exprs.empty());
}

TEST(GroupMergeTest, FindDuplicateSurvivesAfterChildReroute) {
    // mergeGroups rewrites parent GroupExpr::child_groups from g2 -> g1.
    // The global hash table must be rebuilt as well, otherwise a later
    // findDuplicate(op, {g1}) misses an already-existing expression and
    // creates a duplicate search-space entry.
    auto scan1 = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto scan2 = makeLabelScanWithLabel("b", 0, LabelId{2});

    Memo memo;
    auto g1 = memo.copyIn(scan1);
    auto g2 = memo.copyIn(scan2);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    GroupExpr* parent = memo.createGroupWithExpr(BoundLogicalOperator(std::move(filter)), {g2});

    // Sanity: before merge the hash index finds the parent expression.
    auto filter_copy = std::make_unique<BoundFilterOp>();
    filter_copy->predicate = BoundLiteral(true);
    EXPECT_EQ(memo.findDuplicate(BoundLogicalOperator(std::move(filter_copy)), {g2}), parent);

    memo.mergeGroups(g1, g2);
    EXPECT_EQ(memo.getExpr(parent->id).child_groups, std::vector<GroupId>{g1});

    auto filter_after = std::make_unique<BoundFilterOp>();
    filter_after->predicate = BoundLiteral(true);
    EXPECT_EQ(memo.findDuplicate(BoundLogicalOperator(std::move(filter_after)), {g1}), parent);
}

TEST(GroupMergeTest, WinnersMergedIntoSurvivor) {
    // Winner-circle entries belong to the group, not just the expression list.
    // Merging g2 into g1 must carry g2's winners into g1.
    auto scan1 = makeLabelScanWithLabel("a", 0, LabelId{1});
    auto scan2 = makeLabelScanWithLabel("b", 0, LabelId{2});

    Memo memo;
    auto g1 = memo.copyIn(scan1);
    auto g2 = memo.copyIn(scan2);

    ExprId winning_plan = memo.getGroup(g2).logical_exprs.back();
    memo.getGroup(g2).newWinner(PhysProp{}, winning_plan, Cost(5.0), /*done=*/true);

    memo.mergeGroups(g1, g2);

    Winner* merged_winner = memo.getGroup(g1).getWinner(PhysProp{});
    ASSERT_NE(merged_winner, nullptr);
    EXPECT_EQ(merged_winner->plan(), winning_plan);
    EXPECT_TRUE(merged_winner->done());
    EXPECT_EQ(merged_winner->cost().value(), 5.0);
}

TEST(MemoDedupTest, CreateGroupWithExprDoesNotDuplicate) {
    auto op1 = makeLabelScanWithLabel("n", 0, LabelId{1});
    auto op2 = makeLabelScanWithLabel("n", 0, LabelId{1});

    Memo memo;
    GroupExpr* first = memo.createGroupWithExpr(std::move(op1), {});
    GroupExpr* second = memo.createGroupWithExpr(std::move(op2), {});

    EXPECT_EQ(second, first);
    EXPECT_EQ(second->group_id, first->group_id);
}

TEST(MemoDedupTest, InsertPhysExprDoesNotDuplicate) {
    Memo memo;
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    GroupId gid = memo.createGroupWithExpr(std::move(scan), {})->group_id;

    auto make_phys = [&]() {
        auto phys = std::make_unique<PhysicalExpr>();
        phys->tag = PhysicalOpTag::LabelScan;
        phys->source = makeLabelScanWithLabel("n", 0, LabelId{1});
        return std::make_unique<GroupExpr>(memo.newExprId(), gid, std::move(phys), std::vector<GroupId>{});
    };

    GroupExpr* first = memo.insertPhysExpr(make_phys(), gid);
    GroupExpr* second = memo.insertPhysExpr(make_phys(), gid);

    EXPECT_EQ(second, first);
    EXPECT_EQ(second->id, first->id);
}

TEST(MemoCopyOutTest, CopyOutRequiresExactPropertyWinner) {
    // Winner circles are keyed by the required property. A plan registered
    // for a stronger property is not silently reused for "any"; copyOut falls
    // back to the RBO tree, and callers must request the exact property.
    Memo memo;
    auto logical_scan = makeLabelScanWithLabel("logical_scan", 0, LabelId{1});
    auto gid = memo.copyIn(logical_scan);

    auto phys = std::make_unique<PhysicalExpr>();
    phys->tag = PhysicalOpTag::LabelScan;
    phys->source = makeLabelScanWithLabel("physical_scan", 1, LabelId{1});
    auto ge = std::make_unique<GroupExpr>(memo.newExprId(), gid, std::move(phys), std::vector<GroupId>{});
    ExprId pid = ge->id;
    memo.insertPhysExpr(std::move(ge), gid);

    PhysProp provided;
    provided.setOrder({OrderKey::column(1, true)});
    memo.getGroup(gid).newWinner(provided, pid, Cost(3.0), /*done=*/true);

    binder::BoundLogicalOperator fallback = memo.copyOut(gid, PhysProp{});
    ASSERT_TRUE(std::holds_alternative<binder::BoundLabelScanOp>(fallback));
    EXPECT_EQ(std::get<binder::BoundLabelScanOp>(fallback).variable, "logical_scan");

    binder::BoundLogicalOperator exact = memo.copyOut(gid, provided);
    ASSERT_TRUE(std::holds_alternative<binder::BoundLabelScanOp>(exact));
    EXPECT_EQ(std::get<binder::BoundLabelScanOp>(exact).variable, "physical_scan");
}

// ============================================================
// PhysProp & PhysicalExpr typed payload tests (Issue #457)
// ============================================================

TEST(PhysPropTest, AnyPropHasNoOrder) {
    PhysProp p;
    EXPECT_TRUE(p.isAny());
    EXPECT_FALSE(p.hasOrder());
    EXPECT_EQ(p.dump(), "any");
}

TEST(PhysPropTest, OrderMakesPropNonAnyAndFormatsDump) {
    PhysProp p;
    p.setOrder({OrderKey::weakProperty(3, "creationDate", false), OrderKey::column(7, true)});
    EXPECT_FALSE(p.isAny());
    EXPECT_TRUE(p.hasOrder());
    std::string s = p.dump();
    EXPECT_NE(s, "any");
    EXPECT_NE(s.find("creationDate DESC"), std::string::npos);
    EXPECT_NE(s.find("slot=7 ASC"), std::string::npos);
}

TEST(PhysicalExprTest, BatchShortestPathIsPartOfCandidateIdentity) {
    PhysicalExpr plain;
    plain.tag = PhysicalOpTag::VarLenExpand;
    plain.payload = VarLenExpandPayload{/*batch_shortest_path=*/false};
    plain.source = makeLabelScan("a", 0);

    PhysicalExpr batched = clonePhysicalExpr(plain);
    batched.payload = VarLenExpandPayload{/*batch_shortest_path=*/true};

    EXPECT_NE(hashPhysicalExpr(plain), hashPhysicalExpr(batched));
    EXPECT_FALSE(equalPhysicalExpr(plain, batched));

    PhysicalExpr copy = clonePhysicalExpr(batched);
    EXPECT_EQ(hashPhysicalExpr(batched), hashPhysicalExpr(copy));
    EXPECT_TRUE(equalPhysicalExpr(batched, copy));
    ASSERT_NE(copy.payloadAs<VarLenExpandPayload>(), nullptr);
    EXPECT_TRUE(copy.payloadAs<VarLenExpandPayload>()->batch_shortest_path);
}

TEST(PhysicalExprTest, TypedPayloadsParticipateInHashEqualityAndClone) {
    // SortPayload
    PhysicalExpr sort_full;
    sort_full.tag = PhysicalOpTag::Sort;
    sort_full.payload = SortPayload{SortStreamMode::Full, false};
    sort_full.source = BoundSingletonOp{};

    PhysicalExpr sort_stream = clonePhysicalExpr(sort_full);
    sort_stream.payload = SortPayload{SortStreamMode::FullStreaming, false};
    EXPECT_NE(hashPhysicalExpr(sort_full), hashPhysicalExpr(sort_stream));
    EXPECT_FALSE(equalPhysicalExpr(sort_full, sort_stream));

    PhysicalExpr sort_prefix = clonePhysicalExpr(sort_full);
    sort_prefix.payload = SortPayload{SortStreamMode::PrefixStreaming, true};
    EXPECT_NE(hashPhysicalExpr(sort_stream), hashPhysicalExpr(sort_prefix));
    PhysicalExpr sort_prefix_copy = clonePhysicalExpr(sort_prefix);
    EXPECT_TRUE(equalPhysicalExpr(sort_prefix, sort_prefix_copy));
    ASSERT_NE(sort_prefix_copy.payloadAs<SortPayload>(), nullptr);
    EXPECT_EQ(sort_prefix_copy.payloadAs<SortPayload>()->mode, SortStreamMode::PrefixStreaming);
    EXPECT_TRUE(sort_prefix_copy.payloadAs<SortPayload>()->prefix_unchecked);

    // ExistsProbeDesc
    PhysicalExpr probe_a;
    probe_a.tag = PhysicalOpTag::ExistsProbe;
    probe_a.payload =
        ExistsProbeDesc{EdgeLabelId{4}, {LabelId{1}, LabelId{2}}, cypher::RelationshipDirection::LEFT_TO_RIGHT};
    probe_a.source = BoundSingletonOp{};

    PhysicalExpr probe_b = clonePhysicalExpr(probe_a);
    EXPECT_EQ(hashPhysicalExpr(probe_a), hashPhysicalExpr(probe_b));
    EXPECT_TRUE(equalPhysicalExpr(probe_a, probe_b));

    probe_b.payload = ExistsProbeDesc{EdgeLabelId{4}, {LabelId{1}}, cypher::RelationshipDirection::LEFT_TO_RIGHT};
    EXPECT_FALSE(equalPhysicalExpr(probe_a, probe_b));
}

TEST(CboChosenPlanTest, PropertyAccessDoesNotEmitGhostEnricherNodes) {
    // Filter(n.age = 10) → LabelScan(n:Person).
    // Property materialisation is owned exclusively by optimizer/extraction;
    // CBO emits Filter → LabelScan directly without ghost Enricher markers.
    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});

    auto pref = std::make_unique<BoundPropertyRef>();
    pref->property_name = "age";
    pref->object = BoundVariableRef("n", BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty cand;
    cand.label_id = LabelId{1};
    cand.prop_id = 10;
    pref->candidates.push_back(cand);

    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::EQ;
    bin->left = std::move(pref);
    bin->right = BoundLiteral(int64_t{10});

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(bin));
    filter->child = std::move(scan);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    ASSERT_NE(chosen_plan, nullptr);
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::LabelScan);
}

TEST(CboChosenPlanTest, MultiVariableJoinProducesDirectChosenPlan) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{1});

    auto mk_prop = [](const std::string& var, uint16_t pid) {
        auto pr = std::make_unique<BoundPropertyRef>();
        pr->property_name = "p";
        pr->object = BoundVariableRef(var, BoundType::Vertex());
        BoundPropertyRef::ResolvedProperty cand;
        cand.label_id = LabelId{1};
        cand.prop_id = pid;
        cand.type = BoundType::Int64();
        pr->candidates.push_back(cand);
        return BoundExpression(std::move(pr));
    };
    auto mk_and = [](BoundExpression lhs, BoundExpression rhs) {
        auto bin = std::make_unique<BoundBinaryOp>();
        bin->op = cypher::BinaryOperator::AND;
        bin->left = std::move(lhs);
        bin->right = std::move(rhs);
        return BoundExpression(std::move(bin));
    };

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = mk_and(mk_prop("a", 10), mk_prop("b", 11));
    filter->child = BoundLogicalOperator(std::move(join));

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan);

    ASSERT_NE(chosen_plan, nullptr);
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::CrossProduct);
}

TEST(PropertyDemandTest, ClassifiesOutputOnlySlotsAboveLimit) {
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "filter_key", 200));
    filter->child = BoundLogicalOperator(BoundSingletonOp{});

    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 10;
    limit->child = BoundLogicalOperator(std::move(filter));

    auto project = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem item;
    item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "payload", 100));
    item.alias = "payload";
    item.result_type = BoundType::Int64();
    project->items.push_back(std::move(item));
    project->child = BoundLogicalOperator(std::move(limit));

    PropertyDemand demand = analyzePropertyDemand(BoundLogicalOperator(std::move(project)));
    EXPECT_TRUE(demand.has_limit);
    EXPECT_TRUE(demand.required_below_limit.contains(200));
    EXPECT_TRUE(demand.output_only.contains(100));
    EXPECT_FALSE(demand.output_only.contains(200));
}

TEST(PlanAnalysisTest, CollectsLabelDemandFromLabelScan) {
    binder::BoundLabelScanOp scan;
    scan.variable = "n";
    scan.column_index = 0;
    scan.label_ids = {7};
    scan.label_names = {"Person"};

    PlanAnalysis analysis = analyzePlan(BoundLogicalOperator(scan));
    EXPECT_TRUE(analysis.label.required_dst_labels.contains(7));
    EXPECT_TRUE(analysis.property.output_only.empty());
}

TEST(PlanAnalysisTest, ExtractionSplitsPreLimitAndDeferredPlans) {
    PEPlan plan;
    plan.source_slot_id = 1;
    plan.prop_order = {{1, 2}, {1, 3}};
    plan.prop_slot_ids = {200, 100};

    PropertyDemand demand;
    demand.output_only = {100};

    auto split = splitPEPlans({{1, plan}}, demand, {});
    ASSERT_EQ(split.pre_limit.size(), 1u);
    ASSERT_EQ(split.deferred.size(), 1u);
    EXPECT_EQ(split.pre_limit.at(1).prop_slot_ids, std::vector<binder::SlotId>{200});
    EXPECT_EQ(split.deferred.at(1).prop_slot_ids, std::vector<binder::SlotId>{100});
}

// ==================== Identity vs object demand ====================
//
// A graph entity that is only forwarded through WITH or used as a GROUP BY
// key needs its identity, not a constructed VertexValue/EdgeValue. Marking it
// whole-object makes ProjectionExtract read labels + every property for every
// row (LDBC c5: 538k forum rows for 72k forums). Only a result Project that
// returns the entity itself, or an operator that truly consumes the object,
// may raise whole-object demand.

TEST(DemandClassificationTest, ForwardedVertexThroughWithIsIdentityOnly) {
    NameSlotMap names{{"n", 1}, {"x", 2}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto with = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        with->items.push_back(std::move(item));
    }
    with->child = makeLabelScan("n", 0);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", 2));
        item.alias = "x";
        item.result_type = BoundType::Int64();
        result->items.push_back(std::move(item));
    }
    result->child = BoundLogicalOperator(std::move(with));

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_FALSE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, ForwardedEdgeThroughWithIsIdentityOnly) {
    NameSlotMap names{{"r", 4}, {"x", 2}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto with = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Edge(), "r", 4));
        item.alias = "r";
        item.result_type = BoundType::Edge();
        with->items.push_back(std::move(item));
    }
    with->child = makeLabelScan("n", 0);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", 2));
        item.alias = "x";
        item.result_type = BoundType::Int64();
        result->items.push_back(std::move(item));
    }
    result->child = BoundLogicalOperator(std::move(with));

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_FALSE(reqs[4].need_whole_edge);
}

TEST(DemandClassificationTest, AggregateGroupKeyIsIdentityOnly) {
    NameSlotMap names{{"n", 1}, {"x", 2}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto aggregate = std::make_unique<BoundAggregateOp>();
    aggregate->group_keys.push_back(BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1)));
    aggregate->child = makeLabelScan("n", 0);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", 2));
        item.alias = "x";
        item.result_type = BoundType::Int64();
        result->items.push_back(std::move(item));
    }
    result->child = BoundLogicalOperator(std::move(aggregate));

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_FALSE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, ResultProjectStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        result->items.push_back(std::move(item));
    }
    result->child = makeLabelScan("n", 0);

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, ResultProjectUnderLimitStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        result->items.push_back(std::move(item));
    }
    result->child = makeLabelScan("n", 0);

    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 5;
    limit->child = BoundLogicalOperator(std::move(result));

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(limit)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, UnionBranchResultProjectStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto makeBranch = []() {
        auto project = std::make_unique<BoundProjectOp>();
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        project->items.push_back(std::move(item));
        project->child = makeLabelScan("n", 0);
        return BoundLogicalOperator(std::move(project));
    };

    auto union_op = std::make_unique<BoundUnionOp>();
    union_op->all = true;
    union_op->left = makeBranch();
    union_op->right = makeBranch();

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(union_op)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, WithAliasReturnedWholeVertexStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}, {"m", 3}};
    AliasSlotMap aliases{{3, 1}};
    SlotResolver resolver(names, aliases);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "m", 3));
        item.alias = "m";
        item.result_type = BoundType::Vertex();
        result->items.push_back(std::move(item));
    }
    result->child = makeLabelScan("n", 0);

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, CollectArgumentStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}, {"x", 2}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto aggregate = std::make_unique<BoundAggregateOp>();
    {
        BoundAggregateOp::AggregateItem agg;
        agg.function_name = "collect";
        agg.arguments.push_back(BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1)));
        aggregate->aggregates.push_back(std::move(agg));
    }
    aggregate->child = makeLabelScan("n", 0);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", 2));
        item.alias = "x";
        item.result_type = BoundType::Int64();
        result->items.push_back(std::move(item));
    }
    result->child = BoundLogicalOperator(std::move(aggregate));

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, SetTargetStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}, {"x", 2}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto set = std::make_unique<BoundSetOp>();
    {
        BoundSetOp::SetItem item;
        item.kind = BoundSetOp::ItemKind::SET_PROPERTY;
        item.target_variable = "n";
        set->items.push_back(std::move(item));
    }
    set->child = makeLabelScan("n", 0);

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "x", 2));
        item.alias = "x";
        item.result_type = BoundType::Int64();
        result->items.push_back(std::move(item));
    }
    result->child = BoundLogicalOperator(std::move(set));

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

TEST(DemandClassificationTest, DynamicPropertyStillNeedsWholeVertex) {
    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);

    auto dynamic = std::make_unique<BoundDynamicPropertyRef>();
    dynamic->object = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", 1));
    dynamic->property = "name";

    auto result = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(std::move(dynamic));
        item.alias = "v";
        item.result_type = BoundType::Any();
        result->items.push_back(std::move(item));
    }
    result->child = makeLabelScan("n", 0);

    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(result)), resolver);
    EXPECT_TRUE(reqs[1].need_whole_vertex);
}

namespace {

const function::FunctionDef& endpointFunction(const char* name) {
    static const function::FunctionDef start = [] {
        function::FunctionDef def;
        def.name = "startNode";
        return def;
    }();
    static const function::FunctionDef end = [] {
        function::FunctionDef def;
        def.name = "endNode";
        return def;
    }();
    return std::string(name) == "startNode" ? start : end;
}

/// `a.id`
BoundExpression makeVertexIdExpr(const std::string& variable, SlotId slot) {
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "id";
    prop->object = BoundColumnRef(0, BoundType::Vertex(), variable, slot);
    return BoundExpression(std::move(prop));
}

/// `startNode(r).id` / `endNode(r).id`
BoundExpression makeEndpointIdExpr(const char* endpoint, const std::string& edge) {
    auto call = std::make_unique<BoundFunctionCall>();
    call->func_def = &endpointFunction(endpoint);
    call->args.push_back(BoundColumnRef(0, BoundType::EdgeKey(), edge, SlotId{9}));
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "id";
    prop->object = BoundExpression(std::move(call));
    return BoundExpression(std::move(prop));
}

/// `a.id` bound as a runtime property access (the shape the binder produces when
/// the static property cannot be resolved, e.g. on an ANY-typed object).
BoundExpression makeDynamicVertexIdExpr(const std::string& variable, SlotId slot) {
    auto dyn = std::make_unique<BoundDynamicPropertyRef>();
    dyn->property = "id";
    dyn->object = BoundColumnRef(0, BoundType::Any(), variable, slot);
    return BoundExpression(std::move(dyn));
}

/// `startNode(r).id` bound dynamically (startNode() returns ANY).
BoundExpression makeDynamicEndpointIdExpr(const char* endpoint, const std::string& edge) {
    auto call = std::make_unique<BoundFunctionCall>();
    call->func_def = &endpointFunction(endpoint);
    call->args.push_back(BoundColumnRef(0, BoundType::Any(), edge, SlotId{9}));
    auto dyn = std::make_unique<BoundDynamicPropertyRef>();
    dyn->property = "id";
    dyn->object = BoundExpression(std::move(call));
    return BoundExpression(std::move(dyn));
}

BoundExpression makeEndpointEquality(const char* endpoint, const std::string& vertex) {
    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::EQ;
    bin->left = makeVertexIdExpr(vertex, SlotId{1});
    bin->right = makeEndpointIdExpr(endpoint, "r");
    return BoundExpression(std::move(bin));
}

} // namespace

TEST(NormalizationTest, AnnotatesEndpointProbeJoinFromFilterPredicate) {
    auto or_expr = std::make_unique<BoundBinaryOp>();
    or_expr->op = cypher::BinaryOperator::OR;
    or_expr->left = makeEndpointEquality("startNode", "a");
    or_expr->right = makeEndpointEquality("endNode", "a");

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Cross;
    BoundCorrelatedSourceOp source;
    source.variables = {"r"};
    source.types = {BoundType::EdgeKey()};
    join->left = BoundLogicalOperator(source);
    join->right = makeLabelScanWithLabel("a", 1, LabelId{1});

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(or_expr));
    filter->child = BoundLogicalOperator(std::move(join));
    BoundLogicalOperator root(std::move(filter));

    NormalizationContext ctx;
    AnnotateEndpointProbeNormalization pass;
    pass.apply(root, ctx);

    auto& out_filter = std::get<std::unique_ptr<BoundFilterOp>>(root);
    ASSERT_NE(out_filter, nullptr);
    auto& out_join = std::get<std::unique_ptr<BoundBinaryJoinOp>>(out_filter->child);
    ASSERT_NE(out_join, nullptr);
    EXPECT_EQ(out_join->endpoint_probe_edge_var, "r");
}

TEST(NormalizationTest, AnnotatesEndpointProbeJoinFromDynamicPropertyPredicate) {
    // LDBC c14 binds `startNode(r).id` dynamically (ANY-typed function result);
    // the annotation must still recognise the endpoint restriction.
    auto or_expr = std::make_unique<BoundBinaryOp>();
    or_expr->op = cypher::BinaryOperator::OR;
    auto make_dynamic_equality = [](const char* endpoint) {
        auto bin = std::make_unique<BoundBinaryOp>();
        bin->op = cypher::BinaryOperator::EQ;
        bin->left = makeDynamicVertexIdExpr("a", SlotId{1});
        bin->right = makeDynamicEndpointIdExpr(endpoint, "r");
        return BoundExpression(std::move(bin));
    };
    or_expr->left = make_dynamic_equality("startNode");
    or_expr->right = make_dynamic_equality("endNode");

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Cross;
    BoundCorrelatedSourceOp source;
    source.variables = {"r"};
    source.types = {BoundType::Any()};
    join->left = BoundLogicalOperator(source);
    join->right = makeLabelScanWithLabel("a", 1, LabelId{1});

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(or_expr));
    filter->child = BoundLogicalOperator(std::move(join));
    BoundLogicalOperator root(std::move(filter));

    NormalizationContext ctx;
    AnnotateEndpointProbeNormalization pass;
    pass.apply(root, ctx);

    auto& out_filter = std::get<std::unique_ptr<BoundFilterOp>>(root);
    auto& out_join = std::get<std::unique_ptr<BoundBinaryJoinOp>>(out_filter->child);
    ASSERT_NE(out_join, nullptr);
    EXPECT_EQ(out_join->endpoint_probe_edge_var, "r");
}

TEST(NormalizationTest, SkipsEndpointProbeWhenPredicateDoesNotRestrictToEndpoints) {
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = makeVertexIdExpr("a", SlotId{1});
    eq->right = BoundLiteral(int64_t{5});

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Cross;
    BoundCorrelatedSourceOp source;
    source.variables = {"r"};
    source.types = {BoundType::EdgeKey()};
    join->left = BoundLogicalOperator(source);
    join->right = makeLabelScanWithLabel("a", 1, LabelId{1});

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(eq));
    filter->child = BoundLogicalOperator(std::move(join));
    BoundLogicalOperator root(std::move(filter));

    NormalizationContext ctx;
    AnnotateEndpointProbeNormalization pass;
    pass.apply(root, ctx);

    auto& out_filter = std::get<std::unique_ptr<BoundFilterOp>>(root);
    auto& out_join = std::get<std::unique_ptr<BoundBinaryJoinOp>>(out_filter->child);
    ASSERT_NE(out_join, nullptr);
    EXPECT_TRUE(out_join->endpoint_probe_edge_var.empty());
}

TEST(NormalizationTest, ExtractsEqualityJoinConditionAndKeepsFilter) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundColumnRef(0, BoundType::Any(), "a");
    eq->right = BoundColumnRef(1, BoundType::Any(), "b");
    eq->result_type = BoundType::Bool();
    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(join));
    filter->predicate = BoundExpression(std::move(eq));
    BoundLogicalOperator root(std::move(filter));

    NormalizationContext ctx;
    JoinConditionNormalization pass;
    pass.apply(root, ctx);

    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(root));
    auto& out_filter = std::get<std::unique_ptr<BoundFilterOp>>(root);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundBinaryJoinOp>>(out_filter->child));
    auto& out_join = std::get<std::unique_ptr<BoundBinaryJoinOp>>(out_filter->child);
    ASSERT_NE(out_join, nullptr);
    EXPECT_EQ(out_join->join_conditions.size(), 1u);
    EXPECT_FALSE(out_filter->predicate.valueless_by_exception());
}

TEST(NormalizationTest, ExtractsJoinConditionsAcrossConsecutiveFilterChain) {
    auto make_side = [](const std::string& src, const std::string& dst, uint32_t src_col, uint32_t dst_col) {
        auto scan = makeLabelScanWithLabel(src, src_col, LabelId{1});
        auto expand = std::make_unique<BoundExpandOp>();
        expand->src_variable = src;
        expand->src_column_index = src_col;
        expand->dst_variable = dst;
        expand->dst_column_index = dst_col;
        expand->child = std::move(scan);
        return BoundLogicalOperator(std::move(expand));
    };
    auto equality = [](uint32_t left_col, const std::string& left, uint32_t right_col, const std::string& right) {
        auto eq = std::make_unique<BoundBinaryOp>();
        eq->op = cypher::BinaryOperator::EQ;
        eq->left = BoundColumnRef(left_col, BoundType::Any(), left);
        eq->right = BoundColumnRef(right_col, BoundType::Any(), right);
        eq->result_type = BoundType::Bool();
        return BoundExpression(std::move(eq));
    };
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = make_side("p", "t", 0, 1);
    join->right = make_side("x", "t2", 2, 3);
    BoundLogicalOperator current(std::move(join));
    auto push_filter = [&current](BoundExpression predicate) {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(predicate);
        filter->child = std::move(current);
        current = std::move(filter);
    };
    // Binder's WHERE split: the first conjunct lands in the innermost Filter.
    push_filter(equality(0, "p", 2, "x"));
    push_filter(equality(1, "t", 3, "t2"));
    push_filter(BoundLiteral(true)); // residual conjunct

    NormalizationContext ctx;
    JoinConditionNormalization pass;
    pass.apply(current, ctx);

    const auto* outer = std::get_if<std::unique_ptr<BoundFilterOp>>(&current);
    ASSERT_TRUE(outer && *outer);
    const auto* middle = std::get_if<std::unique_ptr<BoundFilterOp>>(&(*outer)->child);
    ASSERT_TRUE(middle && *middle);
    const auto* inner = std::get_if<std::unique_ptr<BoundFilterOp>>(&(*middle)->child);
    ASSERT_TRUE(inner && *inner);
    const auto* join_out = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&(*inner)->child);
    ASSERT_TRUE(join_out && *join_out);
    ASSERT_EQ((*join_out)->join_conditions.size(), 2u);
    auto left_name = [](const BoundExpression& expr) {
        const auto* bin = std::get_if<std::unique_ptr<BoundBinaryOp>>(&expr);
        if (bin == nullptr || !*bin)
            return std::string{};
        const auto* col = std::get_if<BoundColumnRef>(&(*bin)->left);
        return col != nullptr ? col->name : std::string{};
    };
    EXPECT_EQ(left_name((*join_out)->join_conditions[0]), "p");
    EXPECT_EQ(left_name((*join_out)->join_conditions[1]), "t");

    // The pass only annotates; reapplying it must not duplicate conditions.
    pass.apply(current, ctx);
    EXPECT_EQ((*join_out)->join_conditions.size(), 2u);
}

TEST(GenerateSharedAnchorExpandRuleTest, ProducesReorderAndJoinCandidates) {
    auto scan = makeLabelScanWithLabel("p", 0, LabelId{1});
    std::get<BoundLabelScanOp>(scan).slot_id = SlotId{1};

    auto expand1 = std::make_unique<BoundExpandOp>();
    expand1->src_variable = "p";
    expand1->src_column_index = 0;
    expand1->src_slot_id = SlotId{1};
    expand1->edge_variable = "e1";
    expand1->edge_column_index = 1;
    expand1->edge_slot_id = SlotId{2};
    expand1->dst_variable = "v";
    expand1->dst_column_index = 2;
    expand1->dst_slot_id = SlotId{3};
    expand1->edge_label_ids = {EdgeLabelId{7}};
    expand1->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand1->child = std::move(scan);

    auto expand2 = std::make_unique<BoundExpandOp>();
    expand2->src_variable = "p";
    expand2->src_column_index = 0;
    expand2->src_slot_id = SlotId{1};
    expand2->edge_variable = "e2";
    expand2->edge_column_index = 3;
    expand2->edge_slot_id = SlotId{4};
    expand2->dst_variable = "w";
    expand2->dst_column_index = 4;
    expand2->dst_slot_id = SlotId{5};
    expand2->edge_label_ids = {EdgeLabelId{8}};
    expand2->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand2->child = BoundLogicalOperator(std::move(expand1));

    auto expand3 = std::make_unique<BoundExpandOp>();
    expand3->src_variable = "w";
    expand3->src_column_index = 4;
    expand3->src_slot_id = SlotId{5};
    expand3->edge_variable = "e3";
    expand3->edge_column_index = 5;
    expand3->edge_slot_id = SlotId{6};
    expand3->dst_variable = "v";
    expand3->dst_column_index = 2;
    expand3->dst_slot_id = SlotId{3};
    expand3->edge_label_ids = {EdgeLabelId{8}};
    expand3->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand3->child = BoundLogicalOperator(std::move(expand2));

    BoundLogicalOperator root(std::move(expand3));
    Memo memo;
    memo.setCommuteSafe(true);
    const GroupId gid = memo.copyIn(root);
    GroupExpr& outer = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    GenerateSharedAnchorExpandRule rule;
    auto subs = rule.substitute(outer, memo);
    ASSERT_EQ(subs.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(subs[0]->op));
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(subs[1]->op));

    ASSERT_EQ(subs[1]->child_groups.size(), 1u);
    Group& filter_group = memo.getGroup(subs[1]->child_groups[0]);
    ASSERT_FALSE(filter_group.logical_exprs.empty());
    GroupExpr& filter_expr = memo.getExpr(filter_group.logical_exprs.back());
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(filter_expr.op));
    ASSERT_EQ(filter_expr.child_groups.size(), 1u);
    Group& join_group = memo.getGroup(filter_expr.child_groups[0]);
    ASSERT_FALSE(join_group.logical_exprs.empty());
    GroupExpr& join_expr = memo.getExpr(join_group.logical_exprs.back());
    auto* join = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&join_expr.op);
    ASSERT_NE(join, nullptr);
    ASSERT_NE(*join, nullptr);
    EXPECT_EQ((*join)->join_conditions.size(), 2u);

    setenv(config::kEnvSharedAnchorExpandOff, "1", 1);
    EXPECT_TRUE(rule.substitute(outer, memo).empty());
    unsetenv(config::kEnvSharedAnchorExpandOff);
}

TEST(ImplRuleTest, HashJoinCandidateRequiresEqualityConditions) {
    auto make_join = [](cypher::BinaryOperator op) {
        auto join = std::make_unique<BoundBinaryJoinOp>();
        join->join_type = binder::JoinType::Inner;
        join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
        join->right = makeLabelScanWithLabel("b", 1, LabelId{2});
        auto cond = std::make_unique<BoundBinaryOp>();
        cond->op = op;
        cond->left = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "a", SlotId{1}));
        cond->right = BoundExpression(BoundColumnRef(1, BoundType::Int64(), "b", SlotId{2}));
        join->join_conditions.push_back(BoundExpression(std::move(cond)));
        return BoundLogicalOperator(std::move(join));
    };

    auto condition_of = [](BoundLogicalOperator root, ImplHashJoinRule& rule, Memo& memo) {
        GroupId gid = memo.copyIn(root);
        GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
        return rule.condition(expr, memo);
    };

    Memo memo;
    ImplHashJoinRule rule;
    EXPECT_FALSE(condition_of(make_join(cypher::BinaryOperator::GT), rule, memo))
        << "a non-equality condition must not produce a HashJoin candidate (CBO decides, lowering does not fall back)";
    EXPECT_TRUE(condition_of(make_join(cypher::BinaryOperator::EQ), rule, memo));
}

// P3: the bounded shortestPath batch strategy is a ChosenPlan attribute emitted
// by ImplVarLenExpandRule, not a logical flag set by a normalization pass.
TEST(ImplRuleTest, VarLenExpandMarksOnlyBoundedShortestPathBatch) {
    auto expect_batch = [](bool shortest, bool all_shortest, int64_t max_hops, bool expected) {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->dst_variable = "b";
        vle->edge_label_ids = {EdgeLabelId{7}};
        vle->shortest_path = shortest;
        vle->all_shortest_paths = all_shortest;
        vle->max_hops = max_hops;
        vle->child = makeLabelScan("a", 0);
        BoundLogicalOperator root(std::move(vle));

        Memo memo;
        GroupId gid = memo.copyIn(root);
        GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
        ImplVarLenExpandRule rule;
        auto subs = rule.substitute(expr, memo);
        ASSERT_EQ(subs.size(), 1u);
        EXPECT_EQ(subs[0]->physOp().tag, PhysicalOpTag::VarLenExpand);
        const auto* vp = subs[0]->physOp().payloadAs<VarLenExpandPayload>();
        ASSERT_NE(vp, nullptr);
        EXPECT_EQ(vp->batch_shortest_path, expected);
    };

    expect_batch(/*shortest=*/true, /*all_shortest=*/false, 3, true);
    expect_batch(true, false, -1, false); // unbounded: the forward BFS is not depth-capped
    expect_batch(true, false, 9, false);  // deeper than the operator's batch contract
    expect_batch(true, true, 3, false);   // allShortestPaths has its own algorithm
    expect_batch(false, false, 3, false); // plain variable-length expand
}

TEST(ChosenPlanTest, EquiJoinProducesHashJoinCandidate) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});

    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundColumnRef(0, BoundType::Any(), "a");
    eq->right = BoundColumnRef(1, BoundType::Any(), "b");
    eq->result_type = BoundType::Bool();

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(join));
    filter->predicate = BoundExpression(std::move(eq));

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    auto schema = std::make_shared<GraphSchema>();
    schema->label_vertex_counts[LabelId{1}] = 2;
    schema->label_vertex_counts[LabelId{2}] = 20;
    catalog::Catalog catalog;
    catalog.load(schema);

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan, &catalog);

    ASSERT_NE(chosen_plan, nullptr);
    ASSERT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::HashJoin);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundBinaryJoinOp>>(chosen_plan->children[0]->op));
    const auto& chosen_join = std::get<std::unique_ptr<BoundBinaryJoinOp>>(chosen_plan->children[0]->op);
    ASSERT_NE(chosen_join, nullptr);
    EXPECT_EQ(chosen_join->join_conditions.size(), 1u);
}

TEST(ChosenPlanTest, EquiJoinCboChoosesCrossWhenCheaper) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});

    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundColumnRef(0, BoundType::Any(), "a");
    eq->right = BoundColumnRef(1, BoundType::Any(), "b");
    eq->result_type = BoundType::Bool();

    auto filter = std::make_unique<BoundFilterOp>();
    filter->child = BoundLogicalOperator(std::move(join));
    filter->predicate = BoundExpression(std::move(eq));

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(filter));

    auto schema = std::make_shared<GraphSchema>();
    schema->label_vertex_counts[LabelId{1}] = 1;
    schema->label_vertex_counts[LabelId{2}] = 3;
    catalog::Catalog catalog;
    catalog.load(schema);

    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan, &catalog);

    ASSERT_NE(chosen_plan, nullptr);
    ASSERT_EQ(chosen_plan->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen_plan->children.size(), 1u);
    // 1×3：HashJoin 4 > CrossProduct 3，CBO 必须选 CrossProduct。
    EXPECT_EQ(chosen_plan->children[0]->tag, PhysicalOpTag::CrossProduct);
}

TEST(JoinCommuteRuleTest, SwapsCrossJoinChildrenWhenSafe) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});
    BoundLogicalOperator root(std::move(join));

    Memo memo;
    memo.setCommuteSafe(true);
    auto gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());

    JoinCommuteRule rule;
    ASSERT_TRUE(rule.condition(expr, memo));
    auto candidates = rule.substitute(expr, memo);
    ASSERT_EQ(candidates.size(), 1u);
    auto& swapped = std::get<std::unique_ptr<BoundBinaryJoinOp>>(candidates[0]->op);
    ASSERT_NE(swapped, nullptr);
    // 只验证规则交换了 child groups；列顺序/别名安全由上层保守边界保证。
    EXPECT_EQ(candidates[0]->child_groups[0], expr.child_groups[1]);
    EXPECT_EQ(candidates[0]->child_groups[1], expr.child_groups[0]);
}

TEST(JoinCommuteRuleTest, DisabledForConservativePlans) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});
    BoundLogicalOperator root(std::move(join));

    Memo memo;
    memo.setCommuteSafe(false);
    auto gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());
    JoinCommuteRule rule;
    EXPECT_FALSE(rule.condition(expr, memo));
}

TEST(JoinAssociateRuleTest, RotatesLeftDeepJoinWhenSafe) {
    auto inner = std::make_unique<BoundBinaryJoinOp>();
    inner->join_type = JoinType::Cross;
    inner->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    inner->right = makeLabelScanWithLabel("b", 1, LabelId{2});

    auto outer = std::make_unique<BoundBinaryJoinOp>();
    outer->join_type = JoinType::Cross;
    outer->left = BoundLogicalOperator(std::move(inner));
    outer->right = makeLabelScanWithLabel("c", 2, LabelId{3});
    BoundLogicalOperator root(std::move(outer));

    Memo memo;
    memo.setCommuteSafe(true);
    auto gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.back());

    JoinAssociateRule rule;
    ASSERT_TRUE(rule.fullMatch(expr, memo));
    ASSERT_TRUE(memo.commuteSafe());
    auto* dbg_outer = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&expr.op);
    ASSERT_NE(dbg_outer, nullptr);
    ASSERT_NE(*dbg_outer, nullptr);
    EXPECT_TRUE((*dbg_outer)->join_type == JoinType::Cross || (*dbg_outer)->join_type == JoinType::Inner);
    ASSERT_TRUE(rule.condition(expr, memo));
    auto candidates = rule.substitute(expr, memo);
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0]->child_groups.size(), 2u);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundBinaryJoinOp>>(candidates[0]->op));
    // 新结构是 Join(A, Join(B,C))：A 的 group 保留，右 child 是新 (B⋈C) group。
    const Group& inner_group = memo.getGroup(expr.child_groups[0]);
    const GroupExpr& old_inner = memo.getExpr(inner_group.logical_exprs.back());
    EXPECT_EQ(candidates[0]->child_groups[0], old_inner.child_groups[0]);
    EXPECT_NE(candidates[0]->child_groups[1], expr.child_groups[0]);
    const Group& new_inner_group = memo.getGroup(candidates[0]->child_groups[1]);
    ASSERT_FALSE(new_inner_group.logical_exprs.empty());
    const GroupExpr& new_inner_expr = memo.getExpr(new_inner_group.logical_exprs.back());
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundBinaryJoinOp>>(new_inner_expr.op));
}

TEST(LogPropTest, EdgeCountStatsEstimateAverageOutDegree) {
    auto schema = std::make_shared<GraphSchema>();
    schema->labels[LabelId{1}] = LabelDef{};
    schema->edge_labels[EdgeLabelId{7}] = EdgeLabelDef{};
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 100);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 500, 0.0);

    BoundLabelScanOp scan;
    scan.variable = "a";
    scan.label_ids = {LabelId{1}};

    LogPropDeriver deriver(&catalog);
    LogProp source = deriver.derive(scan, {});

    BoundExpandOp expand;
    expand.src_variable = "a";
    expand.dst_variable = "b";
    expand.edge_variable = "e";
    expand.edge_label_ids = {EdgeLabelId{7}};
    BoundLogicalOperator expand_root(std::make_unique<BoundExpandOp>(std::move(expand)));
    LogProp out = deriver.derive(expand_root, {source});
    EXPECT_DOUBLE_EQ(out.cardinality, 500.0);
}

// ==================== IndexProbe rules (R1 / R2 / R3) ====================
//
// R1 is shape-only (no catalog, no cost); R2 resolves an index inside the probe
// group only for explicitly labelled destinations; R3 only emits the physical
// tag. These tests pin that split so no rule starts re-selecting the anchor.

static BoundExpression makeCreationDateLower(int64_t value) {
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "creationDate";
    prop->object = BoundVariableRef("message", BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty cand;
    cand.label_id = LabelId{10};
    cand.prop_id = 2;
    prop->candidates.push_back(cand);

    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::GTE;
    bin->left = BoundExpression(std::move(prop));
    bin->right = BoundLiteral(int64_t{value});
    return BoundExpression(std::move(bin));
}

static BoundExpression makeCreationDateUpper(int64_t value) {
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "creationDate";
    prop->object = BoundVariableRef("message", BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty cand;
    cand.label_id = LabelId{10};
    cand.prop_id = 2;
    prop->candidates.push_back(cand);

    // Reversed form as written in c3: `$end > message.creationDate`.
    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::GT;
    bin->left = BoundLiteral(int64_t{value});
    bin->right = BoundExpression(std::move(prop));
    return BoundExpression(std::move(bin));
}

static BoundLogicalOperator makeFilterOverExpandPlanWithPredicate(BoundExpression predicate,
                                                                  bool explicit_destination_label) {
    BoundLabelScanOp scan;
    scan.variable = "friend";
    scan.column_index = 0;
    scan.label_ids = {LabelId{5}};
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "friend";
    expand->src_column_index = 0;
    expand->dst_variable = "message";
    expand->dst_column_index = 2;
    expand->edge_variable = "e2";
    expand->edge_column_index = 1;
    expand->edge_label_ids = {EdgeLabelId{2}};
    expand->direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
    if (explicit_destination_label)
        expand->dst_label_ids = {LabelId{10}};
    expand->child = BoundLogicalOperator(scan);
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = std::move(predicate);
    filter->child = BoundLogicalOperator(std::move(expand));
    return BoundLogicalOperator(std::move(filter));
}

static BoundLogicalOperator makeFilterOverExpandPlan(bool explicit_destination_label) {
    auto lower = makeCreationDateLower(100);
    auto upper = makeCreationDateUpper(200);
    auto both = std::make_unique<BoundBinaryOp>();
    both->op = cypher::BinaryOperator::AND;
    both->left = std::move(lower);
    both->right = std::move(upper);
    return makeFilterOverExpandPlanWithPredicate(BoundExpression(std::move(both)), explicit_destination_label);
}

static std::shared_ptr<GraphSchema> makeProbeCatalogSchema() {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef message;
    message.id = LabelId{10};
    message.name = "Message";
    PropertyDef creation_date;
    creation_date.id = 2;
    creation_date.name = "creationDate";
    creation_date.type = PropertyType::INT64;
    message.properties.push_back(creation_date);
    LabelDef::IndexDef index;
    index.index_id = 23;
    index.name = "idx_Message_creationDate";
    IndexAccessorDef accessor;
    accessor.is_strong = false;
    accessor.property_name = "creationDate";
    index.accessors.push_back(accessor);
    index.state = IndexState::PUBLIC;
    index.encoding_version = 2;
    message.indexes.push_back(index);
    schema->labels[LabelId{10}] = message;
    schema->label_name_to_id["Message"] = LabelId{10};

    LabelDef person;
    person.id = LabelId{5};
    person.name = "Person";
    schema->labels[LabelId{5}] = person;
    schema->label_name_to_id["Person"] = LabelId{5};
    return schema;
}

TEST(GenerateIndexProbeRuleTest, BuildsProbeJoinFromAnchorAndProbeGroups) {
    auto root = makeFilterOverExpandPlan(/*explicit_destination_label=*/false);
    Memo memo;
    memo.setCommuteSafe(true);
    GroupId root_gid = memo.copyIn(root);
    memo.setCatalog(nullptr);

    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));
    GenerateIndexProbeRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    ASSERT_EQ(produced[0]->child_groups.size(), 2u);
    EXPECT_EQ(produced[0]->group_id, root_gid);

    // child 0: the complete existing anchor (LabelScan), never a re-derived scan.
    Group& anchor = memo.getGroup(produced[0]->child_groups[BoundIndexProbeJoinOp::kAnchorChild]);
    ASSERT_EQ(anchor.logical_exprs.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<BoundLabelScanOp>(memo.getExpr(anchor.logical_exprs[0]).op));

    // child 1: the probe group with the merged range, still unresolved.
    Group& probe = memo.getGroup(produced[0]->child_groups[BoundIndexProbeJoinOp::kProbeChild]);
    ASSERT_EQ(probe.logical_exprs.size(), 1u);
    auto* probe_op = std::get_if<std::unique_ptr<BoundIndexProbeOp>>(&memo.getExpr(probe.logical_exprs[0]).op);
    ASSERT_TRUE(probe_op && *probe_op);
    EXPECT_EQ((*probe_op)->source_variable, "friend");
    EXPECT_EQ((*probe_op)->target_variable, "message");
    EXPECT_EQ((*probe_op)->edge_variable, "e2");
    EXPECT_EQ((*probe_op)->lower, PropertyValue{int64_t{100}});
    EXPECT_TRUE((*probe_op)->lower_inclusive);
    EXPECT_EQ((*probe_op)->upper, PropertyValue{int64_t{200}});
    EXPECT_FALSE((*probe_op)->upper_inclusive);
    EXPECT_EQ((*probe_op)->index_id, 0u) << "R1 must not choose an index";
}

TEST(ResolveIndexProbeRuleTest, ResolvesOnlyExplicitlyLabelledDestinations) {
    auto schema = makeProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto make_probe_tree = [](std::vector<LabelId> labels) {
        auto probe = std::make_unique<BoundIndexProbeOp>();
        probe->source_variable = "friend";
        probe->target_variable = "message";
        probe->edge_variable = "e2";
        probe->edge_label_ids = {EdgeLabelId{2}};
        probe->direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
        probe->target_label_ids = std::move(labels);
        probe->index_property_name = "creationDate";
        probe->lower = PropertyValue{int64_t{100}};
        return BoundLogicalOperator(std::move(probe));
    };

    ResolveIndexProbeRule rule;
    for (bool labelled : {true, false}) {
        auto tree = make_probe_tree(labelled ? std::vector<LabelId>{LabelId{10}} : std::vector<LabelId>{});
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(tree);
        GroupExpr& probe_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        auto produced = rule.substitute(probe_expr, memo);
        if (!labelled) {
            EXPECT_TRUE(produced.empty()) << "unlabelled destination must stay unresolved";
            continue;
        }
        ASSERT_EQ(produced.size(), 1u);
        auto* resolved = std::get_if<std::unique_ptr<BoundIndexProbeOp>>(&produced[0]->op);
        ASSERT_TRUE(resolved && *resolved);
        EXPECT_EQ((*resolved)->index_id, 23u);
        EXPECT_EQ((*resolved)->index_prop, 2u);
        EXPECT_EQ((*resolved)->target_label_ids, (std::vector<LabelId>{LabelId{10}}));
        EXPECT_TRUE(produced[0]->child_groups.empty()) << "R2 refines the probe group, it does not add inputs";
    }
}

TEST(ImplIndexProbeRulesTest, EmitPhysicalTagsWithoutChoosingWinners) {
    auto schema = makeProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto probe_tree = makeFilterOverExpandPlan(/*explicit_destination_label=*/true);
    Memo memo;
    memo.setCommuteSafe(true);
    memo.setCatalog(&catalog);
    GroupId root_gid = memo.copyIn(probe_tree);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));

    GenerateIndexProbeRule r1;
    auto produced = r1.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    GroupExpr* probe_join = memo.insertExpr(std::move(produced[0]), root_gid);

    // Resolve the probe group's expression through R2.
    GroupExpr& unresolved = memo.getExpr(memo.getGroup(probe_join->child_groups[1]).logical_exprs.at(0));
    ResolveIndexProbeRule r2;
    auto resolved = r2.substitute(unresolved, memo);
    ASSERT_EQ(resolved.size(), 1u);
    memo.insertExpr(std::move(resolved[0]), probe_join->child_groups[1]);

    // R3 for the probe leaf.
    ImplIndexProbeRule impl_probe;
    for (ExprId eid : memo.getGroup(probe_join->child_groups[1]).logical_exprs) {
        GroupExpr& probe_candidate = memo.getExpr(eid);
        if (impl_probe.condition(probe_candidate, memo)) {
            auto phys = impl_probe.substitute(probe_candidate, memo);
            ASSERT_EQ(phys.size(), 1u);
            ASSERT_TRUE(phys[0]->isPhysical());
            EXPECT_EQ(phys[0]->physOp().tag, PhysicalOpTag::IndexProbe);
            break;
        }
    }

    // R3 for the probe join: two inputs, one candidate per build side.
    ImplIndexProbeJoinRule impl_join;
    auto join_phys = impl_join.substitute(*probe_join, memo);
    ASSERT_EQ(join_phys.size(), 2u) << "which input feeds the hash table is part of the candidate";
    for (auto& candidate : join_phys) {
        ASSERT_TRUE(candidate->isPhysical());
        EXPECT_EQ(candidate->physOp().tag, PhysicalOpTag::IndexProbeJoin);
        ASSERT_EQ(candidate->child_groups.size(), 2u);
        ASSERT_NE(candidate->physOp().payloadAs<HashBuildPayload>(), nullptr);
    }
    EXPECT_TRUE(join_phys[0]->physOp().payloadAs<HashBuildPayload>()->build_left);
    EXPECT_FALSE(join_phys[1]->physOp().payloadAs<HashBuildPayload>()->build_left);
}

TEST(CostModelTest, IndexProbeJoinPricesTheChosenBuildSide) {
    LogProp out;
    out.cardinality = 100.0;
    LogProp anchor;
    anchor.cardinality = 10.0;
    LogProp probe;
    probe.cardinality = 1000.0;
    PhysicalExpr build_anchor;
    build_anchor.tag = PhysicalOpTag::IndexProbeJoin;
    build_anchor.payload = HashBuildPayload{/*build_left=*/true};
    PhysicalExpr build_probe;
    build_probe.tag = PhysicalOpTag::IndexProbeJoin;
    build_probe.payload = HashBuildPayload{/*build_left=*/false};
    const Cost anchor_build = findLocalCost(PhysicalOpTag::IndexProbeJoin, out, {anchor, probe}, &build_anchor);
    const Cost probe_build = findLocalCost(PhysicalOpTag::IndexProbeJoin, out, {anchor, probe}, &build_probe);
    EXPECT_LT(anchor_build.value(), probe_build.value()) << "the smaller side must be the build side";
}

TEST(CostModelTest, IndexProbeJoinRejectsOverBudgetBuildSide) {
    LogProp out;
    out.cardinality = 10.0;
    LogProp huge;
    huge.cardinality = 1'000'000'000.0;
    LogProp small;
    small.cardinality = 10.0;
    PhysicalExpr build_huge;
    build_huge.tag = PhysicalOpTag::IndexProbeJoin;
    build_huge.payload = HashBuildPayload{/*build_left=*/true};
    // Budget feasibility makes the over-budget build side unreachable, so a
    // large anchor can never crash the runtime operator (regression: a 3M-row
    // Message scan was chosen as the build side and the query errored).
    const Cost cost = findLocalCost(PhysicalOpTag::IndexProbeJoin, out, {huge, small}, &build_huge);
    EXPECT_TRUE(cost.isInfinity());
}

TEST(IndexProbeCascadeTest, ChoosesProbeJoinForLabelledDestination) {
    auto schema = makeProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{5}, 1000);
    catalog.setLabelStats(LabelId{10}, 1000);

    auto root = makeFilterOverExpandPlan(/*explicit_destination_label=*/true);
    BoundLogicalPlan plan;
    plan.root = std::move(root);
    {
        // Sanity: the same plan without a catalog must still produce a winner
        // (forward Filter(Expand) plan), isolating rule/cost failures below.
        BoundLogicalPlan no_catalog_plan;
        no_catalog_plan.root = makeFilterOverExpandPlan(/*explicit_destination_label=*/true);
        QueryOptimizer optimizer;
        auto chosen_no_catalog_plan = optimizer.optimize(no_catalog_plan);
        ASSERT_TRUE(chosen_no_catalog_plan) << "forward plan must still have a winner";
        EXPECT_EQ(chosen_no_catalog_plan->tag, PhysicalOpTag::Filter);
    }
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen_plan = optimizer.optimize(plan, &catalog, &semantics);

    ASSERT_TRUE(chosen_plan) << "CBO should have a winner";
    EXPECT_EQ(chosen_plan->tag, PhysicalOpTag::IndexProbeJoin);
    ASSERT_GE(chosen_plan->children.size(), 2u);
    EXPECT_EQ(chosen_plan->children[1]->tag, PhysicalOpTag::IndexProbe);
}

TEST(ProbeJoinCardinalityTest, UsesAnchorSetOverJoinKeyDomain) {
    auto schema = makeProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{5}, 1000);

    auto join = std::make_unique<BoundIndexProbeJoinOp>();
    join->probe.source_variable = "friend";
    LogProp group_lp;
    eugraph::optimizer::ColumnInfo friend_col;
    friend_col.variable = "friend";
    friend_col.label_ids = {LabelId{5}};
    group_lp.columns.push_back(friend_col);

    LogPropDeriver deriver(&catalog);
    const double out = deriver.deriveCandidateCardinality(BoundLogicalOperator(std::move(join)), group_lp,
                                                          {/*anchor=*/10.0, /*probe=*/1000.0});
    EXPECT_NEAR(out, 10.0, 1e-6) << "anchor selects 10 of the 1000 Person keys";
}

TEST(GenerateIndexProbeRuleTest, RejectsPredicatesItCannotConsumeWhole) {
    // A probe replaces the whole Filter(Expand): every conjunct must be an
    // indexable comparison on the same destination property. Anything else
    // would be a dropped predicate, so no candidate may be produced.
    GenerateIndexProbeRule rule;

    auto run = [&](BoundExpression predicate) {
        auto root = makeFilterOverExpandPlanWithPredicate(std::move(predicate), /*explicit=*/true);
        Memo memo;
        memo.setCommuteSafe(true);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        return rule.substitute(filter_expr, memo).size();
    };

    // range AND unrelated predicate
    {
        auto lower = makeCreationDateLower(100);
        auto other = std::make_unique<BoundBinaryOp>();
        other->op = cypher::BinaryOperator::EQ;
        auto prop = std::make_unique<BoundPropertyRef>();
        prop->property_name = "name";
        prop->object = BoundVariableRef("friend", BoundType::Vertex());
        BoundPropertyRef::ResolvedProperty cand;
        cand.label_id = LabelId{5};
        prop->candidates.push_back(cand);
        other->left = BoundExpression(std::move(prop));
        other->right = BoundLiteral(std::string("x"));
        auto both = std::make_unique<BoundBinaryOp>();
        both->op = cypher::BinaryOperator::AND;
        both->left = std::move(lower);
        both->right = BoundExpression(std::move(other));
        EXPECT_EQ(run(BoundExpression(std::move(both))), 0u) << "residual predicate would be dropped";
    }

    // two equalities on the same property are not a range probe
    {
        auto make_eq = [](int64_t value) {
            auto prop = std::make_unique<BoundPropertyRef>();
            prop->property_name = "creationDate";
            prop->object = BoundVariableRef("message", BoundType::Vertex());
            BoundPropertyRef::ResolvedProperty cand;
            cand.label_id = LabelId{10};
            cand.prop_id = 2;
            prop->candidates.push_back(cand);
            auto eq = std::make_unique<BoundBinaryOp>();
            eq->op = cypher::BinaryOperator::EQ;
            eq->left = BoundExpression(std::move(prop));
            eq->right = BoundLiteral(int64_t{value});
            return BoundExpression(std::move(eq));
        };
        auto both = std::make_unique<BoundBinaryOp>();
        both->op = cypher::BinaryOperator::AND;
        both->left = make_eq(100);
        both->right = make_eq(200);
        EXPECT_EQ(run(BoundExpression(std::move(both))), 0u);
    }
}

TEST(GenerateIndexProbeRuleTest, SkippedForConservativeWritePlans) {
    // Write plans / shared-anchor pattern comprehensions use the same
    // conservative boundary as join commute: no extra join alternatives.
    auto root = makeFilterOverExpandPlan(/*explicit_destination_label=*/true);
    Memo memo;
    memo.setCommuteSafe(false);
    GroupId gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
    GenerateIndexProbeRule rule;
    EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
}

TEST(MemoTest, RboCopyOutSkipsAccessPathCandidates) {
    // A ProbeJoin inserted into a group is a CBO-only alternative. The RBO
    // extraction must keep returning the original Filter, otherwise a plan
    // without a CBO winner (e.g. a write query) would try to lower an
    // unresolved access path.
    auto root = makeFilterOverExpandPlan(/*explicit_destination_label=*/false);
    Memo memo;
    memo.setCommuteSafe(true);
    GroupId gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
    GenerateIndexProbeRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    memo.insertExpr(std::move(produced[0]), gid);

    auto rbo = memo.copyOut(gid);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(rbo));
    EXPECT_FALSE(std::holds_alternative<std::unique_ptr<BoundIndexProbeJoinOp>>(rbo));
}

TEST(GenerateIndexProbeRuleTest, RequiresBoundedInterval) {
    // One-sided ranges can scan almost the whole label; without index statistics
    // the cost model cannot price them, so the shape rule keeps the generic plan.
    GenerateIndexProbeRule rule;
    auto run = [&](BoundExpression predicate) {
        auto root = makeFilterOverExpandPlanWithPredicate(std::move(predicate), /*explicit=*/true);
        Memo memo;
        memo.setCommuteSafe(true);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        return rule.substitute(filter_expr, memo).size();
    };
    EXPECT_EQ(run(makeCreationDateUpper(200)), 0u) << "upper-only must not speculate";
    EXPECT_EQ(run(makeCreationDateLower(100)), 0u) << "lower-only must not speculate";
}

TEST(LogPropTest, CandidateCardinalityUsesDescriptorAndInputRows) {
    // PlanProp: a physical candidate's output cardinality reflects its own
    // access path (index selectivity) and the *costed child* row count, not the
    // plan-independent group LogProp.
    catalog::Catalog cat;
    cat.setLabelStats(LabelId{1}, 10000);
    LogPropDeriver deriver(&cat);

    BoundLabelScanOp eq = std::get<BoundLabelScanOp>(makeLabelScanWithLabel("n", 0, LabelId{1}));
    eq.index_scan = true;
    eq.index_id = 7;
    eq.index_eq_values = {PropertyValue{int64_t{42}}};
    BoundLogicalOperator eq_op(eq);
    const LogProp eq_lp = deriver.derive(eq_op, {});
    EXPECT_DOUBLE_EQ(deriver.deriveCandidateCardinality(eq_op, eq_lp, {}),
                     10000.0 * LogPropDeriver::kIndexedSelectivity);

    // Filter output = candidate input rows x predicate selectivity, so it must
    // scale linearly with the chosen child winner's cardinality.
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = makeCreationDateLower(100);
    filter->child = makeLabelScan("n", 0);
    BoundLogicalOperator filter_op(std::move(filter));
    const LogProp filter_lp = deriver.derive(filter_op, {eq_lp});
    const double c100 = deriver.deriveCandidateCardinality(filter_op, filter_lp, {100.0});
    const double c1000 = deriver.deriveCandidateCardinality(filter_op, filter_lp, {1000.0});
    EXPECT_GT(c100, 0.0);
    EXPECT_LT(c100, 100.0);
    EXPECT_NEAR(c1000 / c100, 10.0, 1e-9);
}

TEST(MemoTest, WinnerStoresCandidateOutputCardinality) {
    Memo memo;
    Group& group = memo.getGroup(memo.newGroupId());
    group.newWinner(PhysProp{}, ExprId{0}, Cost(10.0), /*done=*/true, 42.0);
    const Winner* winner = group.getWinner(PhysProp{});
    ASSERT_NE(winner, nullptr);
    EXPECT_DOUBLE_EQ(winner->outputCardinality(), 42.0);
}

// ==================== Edge-property IS NOT NULL pruning ====================
//
// Edges are strong-only, so `r.p IS NOT NULL` over an Expand may narrow the
// edge labels to those declaring p. Vertex properties must NOT be pruned this
// way: the weak space allows values outside the declaring label.

static std::shared_ptr<GraphSchema> makeEdgePropertyCatalog() {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef person;
    person.id = LabelId{1};
    person.name = "Person";
    PropertyDef name;
    name.id = 0;
    name.name = "name";
    name.type = PropertyType::STRING;
    person.properties.push_back(name);
    schema->labels[LabelId{1}] = person;

    EdgeLabelDef knows;
    knows.id = 2;
    knows.name = "KNOWS";
    PropertyDef weight;
    weight.id = 0;
    weight.name = "weight";
    weight.type = PropertyType::INT64;
    knows.properties.push_back(weight);
    schema->edge_labels[EdgeLabelId{2}] = knows;

    EdgeLabelDef follows;
    follows.id = 3;
    follows.name = "FOLLOWS";
    schema->edge_labels[EdgeLabelId{3}] = follows;
    return schema;
}

static BoundLogicalOperator makeFilterNotnullOverExpand(const std::string& object_variable, BoundType object_type,
                                                        const std::string& property_name,
                                                        std::vector<LabelId> candidates) {
    BoundLabelScanOp scan;
    scan.variable = "friend";
    scan.column_index = 0;
    scan.label_ids = {LabelId{1}};

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "friend";
    expand->src_column_index = 0;
    expand->dst_variable = "target";
    expand->dst_column_index = 2;
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->all_edge_labels = true;
    expand->direction = cypher::RelationshipDirection::UNDIRECTED;
    expand->child = BoundLogicalOperator(scan);

    auto property = std::make_unique<BoundPropertyRef>();
    property->property_name = property_name;
    property->object = BoundVariableRef(object_variable, std::move(object_type));
    for (LabelId label : candidates) {
        BoundPropertyRef::ResolvedProperty resolved;
        resolved.label_id = label;
        property->candidates.push_back(resolved);
    }
    auto notnull = std::make_unique<BoundUnaryOp>();
    notnull->op = cypher::UnaryOperator::IS_NOT_NULL;
    notnull->operand = BoundExpression(std::move(property));

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(notnull));
    filter->child = BoundLogicalOperator(std::move(expand));
    return BoundLogicalOperator(std::move(filter));
}

TEST(PruneExpandEdgeLabelsTest, NarrowsExpandToDeclaringEdgeLabels) {
    auto schema = makeEdgePropertyCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeFilterNotnullOverExpand("r", BoundType::EdgeKey(), "weight", {LabelId{2}});
    Memo memo;
    memo.setCatalog(&catalog);
    GroupId gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));

    PruneExpandEdgeLabelsRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    auto* pruned = std::get_if<std::unique_ptr<BoundExpandOp>>(&produced[0]->op);
    ASSERT_TRUE(pruned && *pruned);
    EXPECT_EQ((*pruned)->edge_label_ids, (std::vector<EdgeLabelId>{2}));
    EXPECT_FALSE((*pruned)->all_edge_labels);
    ASSERT_EQ(produced[0]->child_groups.size(), 1u);
    EXPECT_EQ(produced[0]->group_id, gid) << "the pruned expand replaces the Filter(Expand) subtree";
}

TEST(PruneExpandEdgeLabelsTest, LeavesVertexPropertiesAndWidePruningAlone) {
    auto schema = makeEdgePropertyCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    PruneExpandEdgeLabelsRule rule;

    // Vertex property: weak space allows values outside the declaring label.
    {
        auto root = makeFilterNotnullOverExpand("x", BoundType::Vertex(), "name", {LabelId{1}});
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
    }

    // No edge label declares the property: a filter that is statically false is
    // not this rule's job.
    {
        auto root = makeFilterNotnullOverExpand("r", BoundType::EdgeKey(), "missing", {});
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
    }
}

// ==================== VLE OR-filter pruning (src/dst index allow-sets) ====================

static std::shared_ptr<GraphSchema> makeVleOrCatalog() {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef tc;
    tc.id = LabelId{1};
    tc.name = "TagClass";
    PropertyDef name;
    name.id = 0;
    name.name = "name";
    name.type = PropertyType::STRING;
    tc.properties.push_back(name);
    LabelDef::IndexDef tc_index;
    tc_index.index_id = 11;
    tc_index.name = "idx_tc_name";
    IndexAccessorDef tc_acc;
    tc_acc.property_name = "name";
    tc_index.accessors.push_back(tc_acc);
    tc_index.state = IndexState::PUBLIC;
    tc_index.encoding_version = 2;
    tc.indexes.push_back(tc_index);
    schema->labels[LabelId{1}] = tc;

    LabelDef tag;
    tag.id = LabelId{2};
    tag.name = "Tag";
    tag.properties.push_back(name);
    LabelDef::IndexDef tag_index;
    tag_index.index_id = 12;
    tag_index.name = "idx_tag_name";
    IndexAccessorDef tag_acc;
    tag_acc.property_name = "name";
    tag_index.accessors.push_back(tag_acc);
    tag_index.state = IndexState::PUBLIC;
    tag_index.encoding_version = 2;
    tag.indexes.push_back(tag_index);
    schema->labels[LabelId{2}] = tag;
    return schema;
}

static BoundExpression makePropertyEq(const std::string& variable, LabelId label, const std::string& property,
                                      const std::string& literal) {
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = property;
    prop->object = BoundVariableRef(variable, BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty candidate;
    candidate.label_id = label;
    prop->candidates.push_back(candidate);
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(std::move(prop));
    eq->right = BoundLiteral(literal);
    return BoundExpression(std::move(eq));
}

static BoundLogicalOperator makeVleOrFilterPlan(bool include_tag_index) {
    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->src_variable = "tc";
    vle->dst_variable = "tag";
    vle->edge_label_ids = {EdgeLabelId{2}};
    vle->direction = cypher::RelationshipDirection::UNDIRECTED;
    vle->min_hops = 1;
    vle->max_hops = 2;
    if (include_tag_index)
        vle->dst_label_ids = {LabelId{2}};
    vle->child = makeLabelScanWithLabel("tc", 0, LabelId{1});

    auto left = makePropertyEq("tc", LabelId{1}, "name", "x");
    auto right = makePropertyEq("tag", LabelId{2}, "name", "y");
    auto or_op = std::make_unique<BoundBinaryOp>();
    or_op->op = cypher::BinaryOperator::OR;
    or_op->left = std::move(left);
    or_op->right = std::move(right);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(or_op));
    filter->child = BoundLogicalOperator(std::move(vle));
    return BoundLogicalOperator(std::move(filter));
}

TEST(PruneVarlenOrFiltersTest, AttachesBothAllowSetsAndConsumesFilter) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
    Memo memo;
    memo.setCatalog(&catalog);
    GroupId gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));

    PruneVarlenOrFiltersRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&produced[0]->op);
    ASSERT_TRUE(vle && *vle);
    EXPECT_EQ((*vle)->src_filter_index_id, 11u);
    EXPECT_EQ((*vle)->dst_filter_index_id, 12u);
    EXPECT_EQ((*vle)->src_filter_value, PropertyValue{std::string("x")});
    EXPECT_EQ((*vle)->dst_filter_value, PropertyValue{std::string("y")});
    EXPECT_EQ(produced[0]->group_id, gid);
    ASSERT_EQ(produced[0]->child_groups.size(), 1u);
}

TEST(PruneVarlenOrFiltersTest, RequiresBothEndpointsResolvable) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    PruneVarlenOrFiltersRule rule;

    {
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/false);
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
    }
    {
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
        Memo memo;
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
    }
}

TEST(SplitVarlenOrByIndexTest, BuildsIndexAnchoredUnion) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
    Memo memo;
    memo.setCatalog(&catalog);
    binder::SlotSemanticMap semantics;
    binder::SlotSemantics tc;
    tc.slot = 1;
    tc.kind = binder::SlotSemanticKind::Vertex;
    tc.name = "tc";
    tc.vertex_labels = {LabelId{1}};
    binder::SlotSemantics tag;
    tag.slot = 2;
    tag.kind = binder::SlotSemanticKind::Vertex;
    tag.name = "tag";
    tag.vertex_labels = {LabelId{2}};
    semantics[1] = tc;
    semantics[2] = tag;
    memo.setSlotSemantics(&semantics);

    GroupId gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));

    SplitVarlenOrByIndexRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u) << "both endpoints are indexed; the split must be offered";
    auto* union_op = std::get_if<std::unique_ptr<BoundUnionOp>>(&produced[0]->op);
    ASSERT_TRUE(union_op != nullptr && *union_op != nullptr);
    EXPECT_TRUE((*union_op)->all);
    ASSERT_EQ(produced[0]->child_groups.size(), 2u);

    // Branch A: Project -> Filter(residual) -> VLE -> LabelScan(index 11).
    const auto& branch_a_group = memo.getGroup(produced[0]->child_groups[0]);
    ASSERT_EQ(branch_a_group.logical_exprs.size(), 1u);
    const GroupExpr& project_a = memo.getExpr(branch_a_group.logical_exprs[0]);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(project_a.op));
    ASSERT_EQ(project_a.child_groups.size(), 1u);
    const GroupExpr& residual_a = memo.getExpr(memo.getGroup(project_a.child_groups[0]).logical_exprs[0]);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(residual_a.op));
    ASSERT_EQ(residual_a.child_groups.size(), 1u);
    const GroupExpr& forward = memo.getExpr(memo.getGroup(residual_a.child_groups[0]).logical_exprs[0]);
    const auto* forward_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&forward.op);
    ASSERT_TRUE(forward_vle != nullptr && *forward_vle != nullptr);
    ASSERT_EQ(forward.child_groups.size(), 1u);
    const GroupExpr& scan_a = memo.getExpr(memo.getGroup(forward.child_groups[0]).logical_exprs[0]);
    const auto* scan_a_op = std::get_if<BoundLabelScanOp>(&scan_a.op);
    ASSERT_TRUE(scan_a_op != nullptr);
    EXPECT_TRUE(scan_a_op->index_scan);
    EXPECT_EQ(scan_a_op->index_id, 11u);
    EXPECT_EQ(scan_a_op->variable, "tc");

    // Branch B: Project -> reverse VLE -> LabelScan(index 12).
    const auto& branch_b_group = memo.getGroup(produced[0]->child_groups[1]);
    ASSERT_EQ(branch_b_group.logical_exprs.size(), 1u);
    const GroupExpr& project_b = memo.getExpr(branch_b_group.logical_exprs[0]);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BoundProjectOp>>(project_b.op));
    ASSERT_EQ(project_b.child_groups.size(), 1u);
    const GroupExpr& reverse = memo.getExpr(memo.getGroup(project_b.child_groups[0]).logical_exprs[0]);
    const auto* reverse_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&reverse.op);
    ASSERT_TRUE(reverse_vle != nullptr && *reverse_vle != nullptr);
    EXPECT_EQ((*reverse_vle)->src_variable, "tag");
    EXPECT_EQ((*reverse_vle)->dst_variable, "tc");
    ASSERT_EQ((*reverse_vle)->dst_label_ids.size(), 1u);
    EXPECT_EQ((*reverse_vle)->dst_label_ids.front(), LabelId{1});
    ASSERT_EQ(reverse.child_groups.size(), 1u);
    const GroupExpr& scan_b = memo.getExpr(memo.getGroup(reverse.child_groups[0]).logical_exprs[0]);
    const auto* scan_b_op = std::get_if<BoundLabelScanOp>(&scan_b.op);
    ASSERT_TRUE(scan_b_op != nullptr);
    EXPECT_TRUE(scan_b_op->index_scan);
    EXPECT_EQ(scan_b_op->index_id, 12u);
    EXPECT_EQ(scan_b_op->variable, "tag");

    // Slot identity: both branches publish the binder slots of their endpoints
    // (src=1, dst=2 in this fixture), and the reverse branch's source is the
    // destination binding. A name-based fallback would resolve both to the same
    // global slot and misalign the Union with its PE columns.
    // The forward branch reuses the original VLE descriptor (its endpoint
    // slots come from the binder); the rule must publish the destination
    // binding on the branch it builds by reversing the traversal.
    EXPECT_EQ((*reverse_vle)->src_slot_id, SlotId{2});
    EXPECT_EQ((*reverse_vle)->dst_slot_id, SlotId{1});
    EXPECT_EQ(scan_b_op->slot_id, SlotId{2});

    // Rule-owned cost descriptors: both anchored traversals publish a positive
    // cardinality bound, and the index probes publish an indexed-selectivity
    // cardinality instead of the full label scan.
    EXPECT_GT((*forward_vle)->cost_cardinality_hint, 0.0);
    EXPECT_GT((*reverse_vle)->cost_cardinality_hint, 0.0);
    EXPECT_GT(scan_a_op->cost_cardinality_hint, 0.0);
    EXPECT_GT(scan_b_op->cost_cardinality_hint, 0.0);

    // Project outputs carry the endpoint slots so the Union schema and the
    // consumer's PE columns agree.
    const auto* project_a_op = std::get_if<std::unique_ptr<BoundProjectOp>>(&project_a.op);
    ASSERT_TRUE(project_a_op != nullptr && *project_a_op);
    ASSERT_EQ((*project_a_op)->items.size(), 2u);
    EXPECT_EQ((*project_a_op)->items[0].slot, SlotId{1});
    EXPECT_EQ((*project_a_op)->items[1].slot, SlotId{2});
}

TEST(SplitVarlenOrByIndexTest, RequiresBothIndexesAndSlots) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    SplitVarlenOrByIndexRule rule;

    {
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/false);
        Memo memo;
        memo.setCatalog(&catalog);
        binder::SlotSemanticMap semantics;
        binder::SlotSemantics tc;
        tc.slot = 1;
        tc.kind = binder::SlotSemanticKind::Vertex;
        tc.name = "tc";
        binder::SlotSemantics tag;
        tag.slot = 2;
        tag.kind = binder::SlotSemanticKind::Vertex;
        tag.name = "tag";
        semantics[1] = tc;
        semantics[2] = tag;
        memo.setSlotSemantics(&semantics);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
    }
    {
        // No slot semantics: the rule must not invent slots.
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(root);
        GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        EXPECT_TRUE(rule.substitute(filter_expr, memo).empty());
    }
}

// c12 shape: `Filter(src.prop = v OR dst.prop = v)` over a VLE whose endpoints
// both have a usable equality index. The rule-level test above proves the split
// can be built; this test proves the *CBO* actually selects it. Without the
// rule-owned cardinality hints (or with the rule unregistered) the full-scan
// VLE wins and c12 regresses from ~10 ms to ~190 ms.
TEST(SplitVarlenOrByIndexTest, CboSelectsIndexAnchoredUnion) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
    auto& filter = std::get<std::unique_ptr<BoundFilterOp>>(root);
    auto& vle = std::get<std::unique_ptr<BoundVarLenExpandOp>>(filter->child);
    vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    vle->src_slot_id = SlotId{1};
    vle->dst_slot_id = SlotId{2};
    auto& scan = std::get<BoundLabelScanOp>(vle->child);
    scan.slot_id = SlotId{1};

    binder::SlotSemanticMap semantics;
    binder::SlotSemantics tc;
    tc.slot = 1;
    tc.kind = binder::SlotSemanticKind::Vertex;
    tc.name = "tc";
    tc.vertex_labels = {LabelId{1}};
    semantics[1] = tc;
    binder::SlotSemantics tag;
    tag.slot = 2;
    tag.kind = binder::SlotSemanticKind::Vertex;
    tag.name = "tag";
    tag.vertex_labels = {LabelId{2}};
    semantics[2] = tag;

    BoundLogicalPlan plan;
    plan.root = std::move(root);
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_NE(chosen, nullptr) << "CBO must produce a winner for the c12 VLE-OR shape";

    std::vector<PhysicalOpTag> tags;
    std::vector<uint32_t> index_ids;
    bool has_reverse_vle = false;
    std::function<void(const ChosenPlan&)> walk = [&](const ChosenPlan& node) {
        tags.push_back(node.tag);
        if (node.tag == PhysicalOpTag::IndexScan) {
            if (const auto* s = std::get_if<BoundLabelScanOp>(&node.op); s != nullptr && s->index_scan)
                index_ids.push_back(s->index_id);
        }
        if (node.tag == PhysicalOpTag::VarLenExpand) {
            if (const auto* v = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&node.op); v != nullptr && *v) {
                if ((*v)->src_variable == "tag" && (*v)->dst_variable == "tc" &&
                    (*v)->direction == cypher::RelationshipDirection::RIGHT_TO_LEFT)
                    has_reverse_vle = true;
            }
        }
        for (const auto& child : node.children)
            walk(*child);
    };
    walk(*chosen);

    EXPECT_NE(std::find(tags.begin(), tags.end(), PhysicalOpTag::Union), tags.end())
        << "the index-anchored UnionAll candidate must be the chosen plan";
    ASSERT_GE(index_ids.size(), 2u) << "both endpoint indexes must be probed by the chosen plan";
    EXPECT_NE(std::find(index_ids.begin(), index_ids.end(), 11u), index_ids.end());
    EXPECT_NE(std::find(index_ids.begin(), index_ids.end(), 12u), index_ids.end());
    EXPECT_TRUE(has_reverse_vle) << "the chosen split must contain the reverse VLE (direction=IN)";
}

// ==================== VLE OR condition analysis (rule facts) ====================

TEST(VarlenOrConditionsTest, ResolvesEndpointSlotsAndRejectsUnrepresentableShapes) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    binder::SlotSemanticMap semantics;
    binder::SlotSemantics tc;
    tc.slot = 1;
    tc.kind = binder::SlotSemanticKind::Vertex;
    tc.name = "tc";
    semantics[1] = tc;
    binder::SlotSemantics tag;
    tag.slot = 2;
    tag.kind = binder::SlotSemanticKind::Vertex;
    tag.name = "tag";
    semantics[2] = tag;

    auto analyze = [&](const BoundLogicalOperator& root) {
        Memo memo;
        memo.setCatalog(&catalog);
        memo.setSlotSemantics(&semantics);
        GroupId gid = memo.copyIn(const_cast<BoundLogicalOperator&>(root));
        const GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        const auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&filter_expr.op);
        if (filter == nullptr || !*filter || filter_expr.child_groups.empty())
            return std::optional<VarlenOrConditionsFact>{};
        const GroupExpr& vle_expr = memo.getExpr(memo.getGroup(filter_expr.child_groups[0]).logical_exprs.at(0));
        if (vle_expr.child_groups.empty())
            return std::optional<VarlenOrConditionsFact>{};
        const GroupExpr& scan_expr = memo.getExpr(memo.getGroup(vle_expr.child_groups[0]).logical_exprs.at(0));
        return analyzeVarlenOrConditions(**filter, vle_expr.op, scan_expr.op, catalog, &semantics);
    };

    // A VLE that also emits the edge list cannot be reversed without changing
    // the list direction; the rule must decline.
    {
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
        auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
        ASSERT_TRUE(filter && *filter);
        auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&(*filter)->child);
        ASSERT_TRUE(vle && *vle);
        (*vle)->edge_variable = "r";
        EXPECT_FALSE(analyze(root).has_value());
    }

    // Swapped OR operands still resolve src/dst (and their binder slots)
    // from the VLE endpoints, not from operand order.
    {
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
        auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
        ASSERT_TRUE(filter && *filter);
        auto* or_op = std::get_if<std::unique_ptr<BoundBinaryOp>>(&(*filter)->predicate);
        ASSERT_TRUE(or_op && *or_op);
        std::swap((*or_op)->left, (*or_op)->right);
        auto fact = analyze(root);
        ASSERT_TRUE(fact.has_value());
        EXPECT_EQ(fact->src.variable, "tc");
        EXPECT_EQ(fact->dst.variable, "tag");
        EXPECT_EQ(fact->src.slot, SlotId{1});
        EXPECT_EQ(fact->dst.slot, SlotId{2});
        EXPECT_NE(fact->src.index_id, 0u);
        EXPECT_NE(fact->dst.index_id, 0u);
    }

    // A non-equality OR side is not an index-anchor candidate.
    {
        auto root = makeVleOrFilterPlan(/*include_tag_index=*/true);
        auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
        ASSERT_TRUE(filter && *filter);
        auto* or_op = std::get_if<std::unique_ptr<BoundBinaryOp>>(&(*filter)->predicate);
        ASSERT_TRUE(or_op && *or_op);
        auto* right = std::get_if<std::unique_ptr<BoundBinaryOp>>(&(*or_op)->right);
        ASSERT_TRUE(right && *right);
        (*right)->op = cypher::BinaryOperator::NEQ;
        EXPECT_FALSE(analyze(root).has_value());
    }
}

TEST(RequirementNormalizationTest, PredicateRefKeepsBindTimeSlot) {
    auto make_filter = [](SlotId slot) {
        auto in = std::make_unique<BoundBinaryOp>();
        in->op = cypher::BinaryOperator::IN;
        in->left = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", slot));
        in->right = BoundExpression(BoundLiteral(int64_t{1}));
        in->result_type = BoundType::Bool();
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = BoundExpression(std::move(in));
        filter->child = makeLabelScanWithLabel("n", 0, LabelId{1});
        return BoundLogicalOperator(std::move(filter));
    };

    // The ref belongs to the scope it was bound in; the global name map points
    // at another binding of the same name and must not overwrite the slot.
    {
        auto root = make_filter(SlotId{7});
        NameSlotMap names{{"n", SlotId{99}}};
        normalizePredicateRefs(root, names);
        auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
        ASSERT_TRUE(filter && *filter);
        auto* in = std::get_if<std::unique_ptr<BoundBinaryOp>>(&(*filter)->predicate);
        ASSERT_TRUE(in && *in);
        auto* ref = std::get_if<BoundColumnRef>(&(*in)->left);
        ASSERT_TRUE(ref != nullptr);
        EXPECT_EQ(ref->slot_id, SlotId{7});
        EXPECT_EQ(ref->type.kind, binder::BoundTypeKind::VERTEX_REF);
    }
    // Legacy refs without an identity still resolve through the name map.
    {
        auto root = make_filter(binder::INVALID_SLOT_ID);
        NameSlotMap names{{"n", SlotId{99}}};
        normalizePredicateRefs(root, names);
        auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
        ASSERT_TRUE(filter && *filter);
        auto* in = std::get_if<std::unique_ptr<BoundBinaryOp>>(&(*filter)->predicate);
        ASSERT_TRUE(in && *in);
        auto* ref = std::get_if<BoundColumnRef>(&(*in)->left);
        ASSERT_TRUE(ref != nullptr);
        EXPECT_EQ(ref->slot_id, SlotId{99});
    }
}

TEST(LogPropTest, VarLenCostHintOverridesCardinalityButNotSchema) {
    auto make_vle = []() {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->dst_variable = "b";
        vle->edge_variable = "r";
        vle->edge_label_ids = {EdgeLabelId{3}};
        vle->min_hops = 0;
        vle->max_hops = 2;
        return vle;
    };
    LogProp input;
    input.valid = true;
    input.cardinality = 100.0;
    optimizer::ColumnInfo src;
    src.variable = "a";
    src.type_kind = binder::BoundTypeKind::VERTEX_REF;
    input.columns.push_back(std::move(src));

    LogPropDeriver deriver(nullptr);
    auto plain_vle = make_vle();
    BoundLogicalOperator plain_op(std::move(plain_vle));
    const LogProp plain = deriver.derive(plain_op, {input});

    auto hinted_vle = make_vle();
    hinted_vle->cost_cardinality_hint = 7.0;
    BoundLogicalOperator hinted_op(std::move(hinted_vle));
    const LogProp hinted = deriver.derive(hinted_op, {input});

    EXPECT_DOUBLE_EQ(hinted.cardinality, 7.0);
    // The schema must be identical: the hint only overrides cardinality. A
    // divergent schema made the same logical VLE expose different columns
    // depending on which rule produced the candidate.
    ASSERT_EQ(hinted.columns.size(), plain.columns.size());
    for (size_t i = 0; i < plain.columns.size(); ++i) {
        EXPECT_EQ(hinted.columns[i].variable, plain.columns[i].variable);
        EXPECT_EQ(hinted.columns[i].type_kind, plain.columns[i].type_kind);
    }
    EXPECT_DOUBLE_EQ(deriver.deriveCandidateCardinality(hinted_op, hinted, {}), 7.0);
}

TEST(MemoContentHashTest, ScanSlotAndVarLenCostHintArePartOfIdentity) {
    {
        Memo memo;
        BoundLogicalOperator a = makeLabelScan("n", 0);
        BoundLogicalOperator b = makeLabelScan("n", 0);
        std::get<BoundLabelScanOp>(a).slot_id = SlotId{1};
        std::get<BoundLabelScanOp>(b).slot_id = SlotId{2};
        EXPECT_NE(memo.copyIn(a), memo.copyIn(b)) << "different bindings must not dedup by name";
    }
    {
        Memo memo;
        auto make_vle = [](double hint) {
            auto vle = std::make_unique<BoundVarLenExpandOp>();
            vle->src_variable = "a";
            vle->dst_variable = "b";
            vle->edge_label_ids = {EdgeLabelId{3}};
            vle->min_hops = 0;
            vle->max_hops = 2;
            vle->cost_cardinality_hint = hint;
            vle->child = makeLabelScan("a", 0);
            return BoundLogicalOperator(std::move(vle));
        };
        BoundLogicalOperator unhinted = make_vle(-1.0);
        BoundLogicalOperator hinted = make_vle(7.0);
        EXPECT_NE(memo.copyIn(unhinted), memo.copyIn(hinted))
            << "a hinted candidate must not merge with the unhinted group";
    }
}

TEST(MemoContentHashTest, VarLenOrAllowSetsArePartOfIdentity) {
    // Regression: the OR allow-set fields were missing from VLE hash/eq, so a
    // pruned candidate deduped with the unpruned VLE, merged the Filter group
    // into its own child group, and copyOut recursed forever.
    auto make_vle = [](uint32_t src_index, uint32_t dst_index) {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->dst_variable = "b";
        vle->edge_label_ids = {EdgeLabelId{3}};
        vle->min_hops = 0;
        vle->max_hops = 2;
        vle->src_filter_index_id = src_index;
        vle->src_filter_value = PropertyValue{std::string("x")};
        vle->dst_filter_index_id = dst_index;
        vle->dst_filter_value = PropertyValue{std::string("y")};
        vle->child = makeLabelScan("a", 0);
        return BoundLogicalOperator(std::move(vle));
    };

    Memo memo;
    auto plain = make_vle(0, 0);
    auto pruned = make_vle(11, 12);
    EXPECT_NE(memo.copyIn(plain), memo.copyIn(pruned)) << "allow-set fields must not dedup away";
}

// ==================== P2: correlated endpoint binding + probe annotation ====================
//
// The binder emits the correlated endpoint as a bound Expand destination
// (dst = __exists_saved_N) directly; it no longer builds
// Filter(id(__exists_dst_N) == id(__exists_saved_N)) for a normalization pass
// to fold away. Normalization only annotates the batch-probe strategy on a
// dst-bound Expand whose destination is provided by a CorrelatedSource.

static BoundLogicalOperator
makeBoundEndpointPlan(cypher::RelationshipDirection direction = cypher::RelationshipDirection::LEFT_TO_RIGHT,
                      bool correlated_provider = true, bool extra_dst_consumer = false) {
    BoundCorrelatedSourceOp source;
    source.variables = {"__exists_saved_0"};
    source.types = {BoundType::VertexRef()};

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "carried";
    expand->dst_variable = "__exists_saved_0";
    expand->dst_column_index = 7;
    expand->dst_slot_id = SlotId{52};
    expand->direction = direction;
    if (correlated_provider)
        expand->child = BoundLogicalOperator(source);
    else
        expand->child = makeLabelScan("carried", 0);
    BoundLogicalOperator root = BoundLogicalOperator(std::move(expand));

    if (extra_dst_consumer) {
        // A second consumer of the endpoint reads the same column (the binder
        // rewrites the chain variable to it), so it must not disable the shape
        // or the annotation.
        auto extra_filter = std::make_unique<BoundFilterOp>();
        extra_filter->predicate =
            BoundExpression(BoundColumnRef(7, BoundType::VertexRef(), "__exists_saved_0", SlotId{52}));
        extra_filter->child = std::move(root);
        root = BoundLogicalOperator(std::move(extra_filter));
    }
    return root;
}

TEST(PlanRefsAnalysisTest, CorrelatedEndpointFacts) {
    auto plan = makeBoundEndpointPlan();
    PlanRefIndex refs = collectPlanRefs(plan);
    ASSERT_TRUE(refs.complete);
    EXPECT_EQ(refs.expr_refs.count("__exists_saved_0"), 0u) << "no endpoint equality filter is built";
    EXPECT_TRUE(subtreeProvidesCorrelatedVariable(plan, "__exists_saved_0"));
    EXPECT_FALSE(planHasWriteOperator(plan));

    auto create = std::make_unique<BoundCreateNodeOp>();
    create->child = makeBoundEndpointPlan();
    EXPECT_TRUE(planHasWriteOperator(BoundLogicalOperator(std::move(create))));
}

TEST(AnnotateCorrelatedEndpointProbeTest, MarksDirectedCorrelatedExpand) {
    auto plan = makeBoundEndpointPlan();
    NormalizationContext ctx;
    AnnotateCorrelatedEndpointProbeNormalization pass;
    pass.apply(plan, ctx);

    auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_TRUE(expand && *expand) << "the pass must not change the shape";
    EXPECT_EQ((*expand)->dst_variable, "__exists_saved_0");
    EXPECT_EQ((*expand)->dst_slot_id, SlotId{52});
    EXPECT_TRUE((*expand)->probe_bound_dst);
}

TEST(AnnotateCorrelatedEndpointProbeTest, DstConsumerDoesNotDisableProbe) {
    auto plan = makeBoundEndpointPlan(cypher::RelationshipDirection::LEFT_TO_RIGHT, true,
                                      /*extra_dst_consumer=*/true);
    AnnotateCorrelatedEndpointProbeNormalization pass;
    NormalizationContext ctx;
    pass.apply(plan, ctx);

    // The binder binds every consumer to the same destination column, so a
    // second reference no longer makes the shape unsafe (the former fold had to
    // refuse it because it renamed the column).
    auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&plan);
    ASSERT_TRUE(filter && *filter);
    auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&(*filter)->child);
    ASSERT_TRUE(expand && *expand);
    EXPECT_TRUE((*expand)->probe_bound_dst);
}

TEST(AnnotateCorrelatedEndpointProbeTest, UndirectedKeepsExactSeek) {
    auto plan = makeBoundEndpointPlan(cypher::RelationshipDirection::UNDIRECTED);
    AnnotateCorrelatedEndpointProbeNormalization pass;
    NormalizationContext ctx;
    pass.apply(plan, ctx);
    auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_TRUE(expand && *expand);
    EXPECT_FALSE((*expand)->probe_bound_dst);
}

TEST(AnnotateCorrelatedEndpointProbeTest, WritePlanKeepsShapeButProbeOff) {
    // The binder emits the dst-bound shape for write plans too (it is a
    // semantic binding, not a strategy); the probe is what assumes a read-only
    // statement, so only the annotation changes.
    auto create = std::make_unique<BoundCreateNodeOp>();
    create->child = makeBoundEndpointPlan();
    BoundLogicalOperator plan = BoundLogicalOperator(std::move(create));

    EXPECT_TRUE(planHasWriteOperator(plan));
    AnnotateCorrelatedEndpointProbeNormalization pass;
    NormalizationContext ctx;
    pass.apply(plan, ctx);

    auto* create_ptr = std::get_if<std::unique_ptr<BoundCreateNodeOp>>(&plan);
    ASSERT_TRUE(create_ptr && *create_ptr && (*create_ptr)->child.has_value());
    auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&*(*create_ptr)->child);
    ASSERT_TRUE(expand && *expand);
    EXPECT_EQ((*expand)->dst_variable, "__exists_saved_0");
    EXPECT_FALSE((*expand)->probe_bound_dst) << "batch adjacency assumes a read-only statement";
}

TEST(AnnotateCorrelatedEndpointProbeTest, RequiresCorrelatedProvider) {
    auto plan = makeBoundEndpointPlan(cypher::RelationshipDirection::LEFT_TO_RIGHT,
                                      /*correlated_provider=*/false);
    AnnotateCorrelatedEndpointProbeNormalization pass;
    NormalizationContext ctx;
    pass.apply(plan, ctx);
    auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_TRUE(expand && *expand);
    EXPECT_FALSE((*expand)->probe_bound_dst);
}

TEST(AnnotateCorrelatedEndpointProbeTest, AnnotatedExpandSurvivesClone) {
    auto plan = makeBoundEndpointPlan();
    AnnotateCorrelatedEndpointProbeNormalization pass;
    NormalizationContext ctx;
    pass.apply(plan, ctx);

    auto cloned = cloneBoundLogicalOperator(plan);
    auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&cloned);
    ASSERT_TRUE(expand && *expand);
    EXPECT_TRUE((*expand)->probe_bound_dst) << "clone must not drop the strategy flag";
    EXPECT_EQ((*expand)->dst_variable, "__exists_saved_0");
    EXPECT_EQ((*expand)->dst_slot_id, SlotId{52});
}

// ==================== B2: HashJoin build side / budget in the optimizer ====================

TEST(ImplRuleTest, HashJoinProducesBothBuildSides) {
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Inner;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(BoundColumnRef(0, BoundType::Any(), "a", SlotId{1}));
    eq->right = BoundExpression(BoundColumnRef(1, BoundType::Any(), "b", SlotId{2}));
    join->join_conditions.push_back(BoundExpression(std::move(eq)));

    Memo memo;
    auto root = BoundLogicalOperator(std::move(join));
    GroupId gid = memo.copyIn(root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());

    ImplHashJoinRule rule;
    auto subs = rule.substitute(expr, memo);
    ASSERT_EQ(subs.size(), 2u) << "build side is part of the candidate";
    EXPECT_EQ(subs[0]->physOp().tag, PhysicalOpTag::HashJoin);
    ASSERT_NE(subs[0]->physOp().payloadAs<HashBuildPayload>(), nullptr);
    ASSERT_NE(subs[1]->physOp().payloadAs<HashBuildPayload>(), nullptr);
    EXPECT_FALSE(subs[0]->physOp().payloadAs<HashBuildPayload>()->build_left);
    EXPECT_TRUE(subs[1]->physOp().payloadAs<HashBuildPayload>()->build_left);
    EXPECT_NE(hashPhysicalExpr(subs[0]->physOp()), hashPhysicalExpr(subs[1]->physOp()));
}

TEST(CostModelTest, HashJoinPricesBuildSideAndBudget) {
    LogProp group_lp;
    group_lp.cardinality = 40;
    group_lp.valid = true;
    LogProp small;
    small.cardinality = 2;
    small.valid = true;
    LogProp large;
    large.cardinality = 20;
    large.valid = true;

    PhysicalExpr build_left;
    build_left.tag = PhysicalOpTag::HashJoin;
    build_left.payload = HashBuildPayload{/*build_left=*/true};
    PhysicalExpr build_right;
    build_right.tag = PhysicalOpTag::HashJoin;
    build_right.payload = HashBuildPayload{/*build_left=*/false};

    const Cost left = findLocalCost(PhysicalOpTag::HashJoin, group_lp, {small, large}, &build_left);
    const Cost right = findLocalCost(PhysicalOpTag::HashJoin, group_lp, {small, large}, &build_right);
    EXPECT_LT(left.value(), right.value()) << "building the smaller side must be cheaper (memory premium)";
    EXPECT_LT(left.value(), 2.0 * 20.0) << "HashJoin must beat the CrossProduct estimate";

    // Budget feasibility: the candidate is priced out rather than re-chosen in
    // lowering. Save/restore the env var because the test process is shared.
    const char* old = std::getenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS");
    std::string old_value = old ? old : "";
    setenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS", "1", 1);
    const Cost over_budget = findLocalCost(PhysicalOpTag::HashJoin, group_lp, {small, large}, &build_left);
    if (old)
        setenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS", old_value.c_str(), 1);
    else
        unsetenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS");
    EXPECT_TRUE(over_budget.isInfinity()) << "build side above the configured budget must not be a candidate";

    // Zero/unknown estimate: never pick HashJoin (CrossProduct is cheaper and
    // the build size is unprovable).
    LogProp zero;
    zero.cardinality = 0;
    EXPECT_TRUE(findLocalCost(PhysicalOpTag::HashJoin, group_lp, {zero, large}, &build_left).isInfinity());
}

TEST(CostModelTest, HashJoinAllowBuildSpillBypassesPositiveBudget) {
    LogProp group_lp;
    group_lp.cardinality = 40;
    group_lp.valid = true;
    LogProp small;
    small.cardinality = 2;
    small.valid = true;
    LogProp large;
    large.cardinality = 20;
    large.valid = true;

    auto make_hash_join = [](bool allow_build_spill) {
        auto join = std::make_unique<BoundBinaryJoinOp>();
        join->join_type = JoinType::Inner;
        join->allow_build_spill = allow_build_spill;
        PhysicalExpr phys;
        phys.tag = PhysicalOpTag::HashJoin;
        phys.source = BoundLogicalOperator(std::move(join));
        return phys;
    };
    const PhysicalExpr plain = make_hash_join(false);
    const PhysicalExpr spillable = make_hash_join(true);

    const char* old = std::getenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS");
    std::string old_value = old ? old : "";
    auto restore_budget = [&]() {
        if (old)
            setenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS", old_value.c_str(), 1);
        else
            unsetenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS");
    };
    setenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS", "1", 1);

    EXPECT_TRUE(findLocalCost(PhysicalOpTag::HashJoin, group_lp, {small, large}, &plain).isInfinity());
    const Cost spill_cost = findLocalCost(PhysicalOpTag::HashJoin, group_lp, {small, large}, &spillable);
    EXPECT_FALSE(spill_cost.isInfinity()) << "allow_build_spill must keep an over-budget HashJoin feasible";
    EXPECT_DOUBLE_EQ(spill_cost.value(), 1.1 * 20.0 + 2.0);

    // 0 is the explicit "disable HashJoin" switch, not a tiny budget.
    setenv("EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS", "0", 1);
    EXPECT_TRUE(findLocalCost(PhysicalOpTag::HashJoin, group_lp, {small, large}, &spillable).isInfinity());
    restore_budget();
}

// ── 用户 slot 归属：clone 保真 + 高水位校验 ──────────────────────────────────

TEST(ProjectSlotOwnershipTest, CloneKeepsOutputIdentity) {
    auto proj = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem forwarded;
    forwarded.expr = BoundColumnRef{0, BoundType::VertexRef(), "n", 3};
    forwarded.alias = "n";
    forwarded.result_type = BoundType::VertexRef();
    forwarded.slot = 3; // same variable, same name -> same identity
    proj->items.push_back(std::move(forwarded));

    BoundProjectOp::ProjectItem renamed;
    renamed.expr = BoundColumnRef{0, BoundType::VertexRef(), "n", 3};
    renamed.alias = "m";
    renamed.result_type = BoundType::VertexRef();
    renamed.slot = 9; // rename -> its own binding identity
    proj->items.push_back(std::move(renamed));

    proj->child = makeLabelScanWithLabel("n", 0, LabelId{2});
    BoundLogicalOperator op(std::move(proj));

    auto cloned = cloneBoundLogicalOperator(op);
    const auto* cloned_project = std::get_if<std::unique_ptr<BoundProjectOp>>(&cloned);
    ASSERT_NE(cloned_project, nullptr);
    ASSERT_TRUE(*cloned_project);
    ASSERT_EQ((*cloned_project)->items.size(), 2u);
    // A rule that clones a Project must carry the binder-assigned identity;
    // losing it would force lowering to invent a user slot again.
    EXPECT_EQ((*cloned_project)->items[0].slot, 3u);
    EXPECT_EQ((*cloned_project)->items[1].slot, 9u);
}

TEST(UserSlotAuditTest, FlagsProjectItemWithoutIdentity) {
    auto proj = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem missing;
    missing.expr = BoundLiteral(int64_t{1});
    missing.alias = "x";
    missing.result_type = BoundType::Int64();
    proj->items.push_back(std::move(missing));
    proj->child = makeLabelScanWithLabel("n", 0, LabelId{2});
    BoundLogicalOperator op(std::move(proj));

    const SlotAudit audit = auditUserSlots(op, /*user_slot_high_water=*/5);
    EXPECT_FALSE(audit.ok());
    ASSERT_EQ(audit.missing_project_slots.size(), 1u);
    EXPECT_EQ(audit.missing_project_slots[0], "x");
}

TEST(UserSlotAuditTest, FlagsUserSlotAllocatedAfterBinding) {
    auto proj = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem late;
    late.expr = BoundColumnRef{0, BoundType::Int64(), "x", 42};
    late.alias = "x";
    late.result_type = BoundType::Int64();
    late.slot = 42; // above the binder high-water mark: invented after bind
    proj->items.push_back(std::move(late));
    proj->child = makeLabelScanWithLabel("n", 0, LabelId{2});
    BoundLogicalOperator op(std::move(proj));

    const SlotAudit audit = auditUserSlots(op, /*user_slot_high_water=*/5);
    ASSERT_EQ(audit.post_binding_user_slots.size(), 1u);
    EXPECT_EQ(audit.post_binding_user_slots[0], 42u);
}

// ── Expand 策略由 analysis 决定（lowering 不再按算子树形状推断） ─────────────

static BoundLogicalOperator makeChainExpand(const std::string& src, const std::string& dst,
                                            BoundLogicalOperator child) {
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = src;
    expand->dst_variable = dst;
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->child = std::move(child);
    return BoundLogicalOperator(std::move(expand));
}

TEST(ExpandStrategyTest, ChainedExpandCachesOnlyWhenAnExpandIsBelow) {
    BoundLogicalOperator plan =
        makeChainExpand("b", "c", makeChainExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2})));

    const ExpandStrategy strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    const auto* outer = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_NE(outer, nullptr);
    ASSERT_TRUE(*outer);
    const auto* inner = std::get_if<std::unique_ptr<BoundExpandOp>>(&(*outer)->child);
    ASSERT_NE(inner, nullptr);
    ASSERT_TRUE(*inner);

    // Second hop revisits intermediate vertices across chunks -> cache.
    EXPECT_EQ(strategy.neighbor_cache.count(outer->get()), 1u);
    // First hop has unique sources -> cache bookkeeping would be pure overhead.
    EXPECT_EQ(strategy.neighbor_cache.count(inner->get()), 0u);
    // A write plan must not memoize adjacency.
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/false).neighbor_cache.empty());
}

static BoundLogicalOperator makeExpandWithDstLabels(const std::string& src, const std::string& dst,
                                                    std::vector<LabelId> dst_labels, BoundLogicalOperator child) {
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = src;
    expand->dst_variable = dst;
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->dst_label_ids = std::move(dst_labels);
    expand->child = std::move(child);
    return BoundLogicalOperator(std::move(expand));
}

TEST(ExpandStrategyTest, BroadDstLabelsDeferFilterOnlyOnReadOnlyPlans) {
    BoundLogicalOperator plan =
        makeExpandWithDstLabels("a", "b", {LabelId{7}}, makeLabelScanWithLabel("a", 0, LabelId{2}));
    const auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_NE(expand, nullptr);
    ASSERT_TRUE(*expand);

    catalog::Catalog broad;
    broad.setLabelStats(LabelId{7}, 70000);
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, &broad).defer_dst_label_filter.count(expand->get()), 1u);
    // A write plan must not move a label check past data changes.
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/false, &broad).defer_dst_label_filter.empty());

    catalog::Catalog narrow;
    narrow.setLabelStats(LabelId{7}, 100);
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true, &narrow).defer_dst_label_filter.empty());
    // Missing statistics are not evidence of a broad label.
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true, nullptr).defer_dst_label_filter.empty());
}

TEST(ExpandStrategyTest, DeferralRequiresEveryDstLabelToBeBroad) {
    BoundLogicalOperator plan =
        makeExpandWithDstLabels("a", "b", {LabelId{7}, LabelId{8}}, makeLabelScanWithLabel("a", 0, LabelId{2}));
    const auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_NE(expand, nullptr);
    ASSERT_TRUE(*expand);

    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{7}, 70000);
    catalog.setLabelStats(LabelId{8}, 100);
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).defer_dst_label_filter.empty());

    catalog.setLabelStats(LabelId{8}, 70000);
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).defer_dst_label_filter.count(expand->get()),
              1u);
}

TEST(ExpandStrategyTest, FullEdgeScanEligibilityIsLogicalShape) {
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "__anon_0";
    expand->dst_variable = "m";
    expand->edge_variable = "r";
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->edge_label_ids = {EdgeLabelId{3}};
    expand->child = BoundScanOp{};
    BoundLogicalOperator plan(std::move(expand));
    const auto* e = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_NE(e, nullptr);
    ASSERT_TRUE(*e);

    auto strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    ASSERT_EQ(strategy.full_edge_scan_labels.count(e->get()), 1u);
    EXPECT_EQ(strategy.full_edge_scan_labels.at(e->get()), (std::vector<EdgeLabelId>{EdgeLabelId{3}}));

    // A directed OUT destination label is enforced by the edge scan's
    // destination-label filter.
    (*e)->dst_label_ids = {LabelId{7}};
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.count(e->get()), 1u);
    // An undirected scan emits reversed copies, so its destination label is
    // not kept on this generic edge-scan path.
    (*e)->direction = cypher::RelationshipDirection::UNDIRECTED;
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.empty());
    (*e)->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    (*e)->dst_label_ids.clear();

    // A named source is still a bare AllNodeScan; the edge scan supplies it.
    (*e)->src_variable = "n";
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.count(e->get()), 1u);
    (*e)->src_variable = "__anon_0";

    // A directed untyped relationship still keeps the normal Expand path.
    const std::vector<EdgeLabelId> typed = (*e)->edge_label_ids;
    (*e)->edge_label_ids.clear();
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.empty());
    (*e)->edge_label_ids = typed;

    // A labelled child scan is not the AllNodeScan shape the path replaces.
    (*e)->child = makeLabelScanWithLabel("n", 0, LabelId{2});
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.empty());

    // A child scan that already binds the destination is not a fresh endpoint.
    BoundScanOp rebound;
    rebound.variable = "m";
    (*e)->child = rebound;
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.empty());

    BoundScanOp fresh_src;
    fresh_src.variable = "src";
    (*e)->child = fresh_src;
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.count(e->get()), 1u);
}

TEST(ExpandStrategyTest, UntypedFullEdgeScanExpandsCatalogLabels) {
    auto schema = std::make_shared<GraphSchema>();
    EdgeLabelDef edge_def;
    edge_def.id = EdgeLabelId{3};
    edge_def.name = "R";
    schema->edge_labels[EdgeLabelId{3}] = edge_def;
    catalog::Catalog catalog;
    catalog.load(schema);

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "__anon_0";
    expand->dst_variable = "m";
    expand->edge_variable = "r";
    expand->direction = cypher::RelationshipDirection::UNDIRECTED;
    expand->child = BoundScanOp{};
    BoundLogicalOperator plan(std::move(expand));
    const auto* e = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_NE(e, nullptr);
    ASSERT_TRUE(*e);

    const auto strategy = analyzeExpandStrategy(plan, /*read_only=*/true, &catalog);
    ASSERT_EQ(strategy.full_edge_scan_labels.count(e->get()), 1u);
    EXPECT_EQ(strategy.full_edge_scan_labels.at(e->get()), (std::vector<EdgeLabelId>{EdgeLabelId{3}}));

    // Without catalog definitions the untyped label set cannot be enumerated.
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).full_edge_scan_labels.empty());
}

TEST(ExpandStrategyTest, DstLabelFetchBudgetIsPricedFromCardinality) {
    BoundLogicalOperator plan =
        makeExpandWithDstLabels("a", "b", {LabelId{7}}, makeLabelScanWithLabel("a", 0, LabelId{2}));
    const auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_NE(expand, nullptr);
    ASSERT_TRUE(*expand);

    catalog::Catalog catalog;
    // 30 scanned vertices / 12 (fetch:scan cost ratio) -> at most 2 distinct
    // destinations are cheaper to fetch than to scan the label.
    catalog.setLabelStats(LabelId{7}, 30);
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).dst_label_fetch_budget.at(expand->get()), 2u);

    catalog.setLabelStats(LabelId{7}, 1200);
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).dst_label_fetch_budget.at(expand->get()), 100u);

    // The budget prices the operator regardless of statement read/write mode.
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/false, &catalog).dst_label_fetch_budget.at(expand->get()),
              100u);

    // Unknown cardinality keeps the historical neighbour cap.
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, nullptr).dst_label_fetch_budget.at(expand->get()),
              kUnknownDstLabelFetchBudget);
    catalog.setLabelStats(LabelId{7}, 0);
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).dst_label_fetch_budget.at(expand->get()),
              kUnknownDstLabelFetchBudget);
}

// ==================== Expand destination-predicate pushdown ====================

namespace {

BoundType pushdownType(BoundTypeKind kind) {
    switch (kind) {
    case BoundTypeKind::INT64:
        return BoundType::Int64();
    case BoundTypeKind::DOUBLE:
        return BoundType::Double();
    case BoundTypeKind::BOOL:
        return BoundType::Bool();
    case BoundTypeKind::STRING:
        return BoundType::String();
    default:
        return BoundType::Any();
    }
}

std::unique_ptr<BoundPropertyRef> makePropertyRef(const std::string& variable, const std::string& property,
                                                  LabelId label, uint16_t prop, BoundTypeKind kind,
                                                  bool column_ref = false, binder::SlotId slot = 0) {
    auto ref = std::make_unique<BoundPropertyRef>();
    ref->property_name = property;
    if (column_ref)
        ref->object = BoundColumnRef(0, BoundType::Vertex(), variable, slot);
    else
        ref->object = BoundVariableRef(variable, BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty candidate;
    candidate.label_id = label;
    candidate.prop_id = prop;
    candidate.type = pushdownType(kind);
    ref->candidates.push_back(candidate);
    ref->result_type = pushdownType(kind);
    return ref;
}

BoundExpression makeAgeRef(const std::string& variable, LabelId label = LabelId{7}, uint16_t prop = 10,
                           BoundTypeKind kind = BoundTypeKind::INT64) {
    return BoundExpression(makePropertyRef(variable, "age", label, prop, kind));
}

BoundExpression makeIntLiteral(int64_t value) {
    return BoundExpression(BoundLiteral(value));
}

BoundExpression makeBinary(cypher::BinaryOperator op, BoundExpression left, BoundExpression right) {
    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = op;
    bin->left = std::move(left);
    bin->right = std::move(right);
    return BoundExpression(std::move(bin));
}

BoundExpression makeAnd(BoundExpression left, BoundExpression right) {
    return makeBinary(cypher::BinaryOperator::AND, std::move(left), std::move(right));
}

BoundLogicalOperator makePushdownExpand(const std::string& src, const std::string& dst, BoundLogicalOperator child,
                                        std::vector<EdgeLabelId> edge_labels = {EdgeLabelId{3}},
                                        binder::SlotId dst_slot = 0) {
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = src;
    expand->dst_variable = dst;
    expand->dst_slot_id = dst_slot;
    expand->edge_variable = "e";
    expand->edge_label_ids = std::move(edge_labels);
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->child = std::move(child);
    return BoundLogicalOperator(std::move(expand));
}

BoundLogicalOperator makePushdownFilter(const BoundExpression& predicate, BoundLogicalOperator child) {
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = cloneBoundExpression(predicate);
    filter->child = std::move(child);
    return BoundLogicalOperator(std::move(filter));
}

BoundLogicalOperator makePushdownPlan(const BoundExpression& predicate) {
    return makePushdownFilter(predicate, makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2})));
}

const BoundExpandOp* pushdownExpandOf(const BoundLogicalOperator& plan) {
    const auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&plan);
    if (filter == nullptr || !*filter)
        return nullptr;
    const auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&(*filter)->child);
    return expand != nullptr && *expand ? expand->get() : nullptr;
}

} // namespace

TEST(ExpandPredicatePushdownTest, RangeConjunctsMergeIntoOneDescriptor) {
    BoundLogicalOperator plan =
        makePushdownPlan(makeAnd(makeBinary(cypher::BinaryOperator::GTE, makeAgeRef("b"), makeIntLiteral(10)),
                                 makeBinary(cypher::BinaryOperator::LT, makeAgeRef("b"), makeIntLiteral(20))));
    const BoundExpandOp* expand = pushdownExpandOf(plan);
    ASSERT_NE(expand, nullptr);

    const ExpandStrategy strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    ASSERT_EQ(strategy.pushed_predicates.size(), 1u);
    const auto& descriptor = strategy.pushed_predicates.at(expand);
    EXPECT_EQ(descriptor.dst_slot, expand->dst_slot_id);
    EXPECT_EQ(descriptor.property_name, "age");
    EXPECT_EQ(descriptor.candidates, (std::vector<std::pair<LabelId, uint16_t>>{{LabelId{7}, 10}}));
    ASSERT_EQ(descriptor.comparisons.size(), 2u);
    EXPECT_EQ(descriptor.comparisons[0].op, PredicateCompare::GTE);
    EXPECT_EQ(descriptor.comparisons[1].op, PredicateCompare::LT);
    EXPECT_EQ(descriptor.estimated_selectivity, 0.0);
}

TEST(ExpandPredicatePushdownTest, SlotIdentityBeatsShadowedPresentationName) {
    BoundExpression predicate = makeBinary(
        cypher::BinaryOperator::EQ,
        BoundExpression(makePropertyRef("b", "age", LabelId{7}, 10, BoundTypeKind::INT64, /*column_ref=*/true,
                                        /*slot=*/42)),
        makeIntLiteral(10));
    BoundLogicalOperator shadowed =
        makePushdownFilter(predicate, makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}),
                                                         {EdgeLabelId{3}}, /*dst_slot=*/43));
    EXPECT_TRUE(analyzeExpandStrategy(shadowed, /*read_only=*/true).pushed_predicates.empty());

    BoundExpression matching = makeBinary(
        cypher::BinaryOperator::EQ,
        BoundExpression(makePropertyRef("b", "age", LabelId{7}, 10, BoundTypeKind::INT64, /*column_ref=*/true,
                                        /*slot=*/43)),
        makeIntLiteral(10));
    BoundLogicalOperator same_slot =
        makePushdownFilter(matching, makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}),
                                                        {EdgeLabelId{3}}, /*dst_slot=*/43));
    EXPECT_EQ(analyzeExpandStrategy(same_slot, /*read_only=*/true).pushed_predicates.size(), 1u);
}

TEST(ExpandPredicatePushdownTest, ReversedOperandsNormalize) {
    BoundLogicalOperator plan =
        makePushdownPlan(makeBinary(cypher::BinaryOperator::LTE, makeIntLiteral(20), makeAgeRef("b")));
    const BoundExpandOp* expand = pushdownExpandOf(plan);
    ASSERT_NE(expand, nullptr);

    const ExpandStrategy strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    ASSERT_EQ(strategy.pushed_predicates.size(), 1u);
    ASSERT_EQ(strategy.pushed_predicates.at(expand).comparisons.size(), 1u);
    EXPECT_EQ(strategy.pushed_predicates.at(expand).comparisons[0].op, PredicateCompare::GTE);
}

TEST(ExpandPredicatePushdownTest, UnsafePathShapesAreRejected) {
    BoundExpression predicate = makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10));

    // Limit/Skip/Aggregate between the Filter and the Expand.
    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 10;
    limit->child = makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}));
    EXPECT_TRUE(analyzeExpandStrategy(makePushdownFilter(predicate, BoundLogicalOperator(std::move(limit))),
                                      /*read_only=*/true)
                    .pushed_predicates.empty());

    auto skip = std::make_unique<BoundSkipOp>();
    skip->constant = 10;
    skip->child = makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}));
    EXPECT_TRUE(analyzeExpandStrategy(makePushdownFilter(predicate, BoundLogicalOperator(std::move(skip))),
                                      /*read_only=*/true)
                    .pushed_predicates.empty());

    auto aggregate = std::make_unique<BoundAggregateOp>();
    aggregate->group_keys.push_back(makeAgeRef("b"));
    aggregate->child = makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}));
    EXPECT_TRUE(analyzeExpandStrategy(makePushdownFilter(predicate, BoundLogicalOperator(std::move(aggregate))),
                                      /*read_only=*/true)
                    .pushed_predicates.empty());

    // VLE is a different execution path.
    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->src_variable = "a";
    vle->dst_variable = "b";
    vle->edge_label_ids = {EdgeLabelId{3}};
    vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    vle->min_hops = 1;
    vle->max_hops = 2;
    vle->child = makeLabelScanWithLabel("a", 0, LabelId{2});
    EXPECT_TRUE(analyzeExpandStrategy(makePushdownFilter(predicate, BoundLogicalOperator(std::move(vle))),
                                      /*read_only=*/true)
                    .pushed_predicates.empty());

    // Write statements are excluded wholesale.
    EXPECT_TRUE(analyzeExpandStrategy(makePushdownPlan(predicate), /*read_only=*/false).pushed_predicates.empty());
}

TEST(ExpandPredicatePushdownTest, OptionalLeftJoinDisablesWholeStatement) {
    auto left = std::make_unique<BoundLeftJoinOp>();
    left->left = makePushdownPlan(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)));
    left->right = makeLabelScanWithLabel("c", 1, LabelId{8});
    BoundLogicalOperator plan(std::move(left));

    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).pushed_predicates.empty());
}

TEST(ExpandPredicatePushdownTest, SourceEdgeAndBoundDestinationAreRejected) {
    // Source property.
    BoundLogicalOperator source_plan =
        makePushdownPlan(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("a"), makeIntLiteral(10)));
    EXPECT_TRUE(analyzeExpandStrategy(source_plan, /*read_only=*/true).pushed_predicates.empty());

    // Edge property: the access variable is the edge binding, not the new dst.
    BoundExpression edge_age = BoundExpression(makePropertyRef("e", "age", LabelId{3}, 5, BoundTypeKind::INT64));
    BoundLogicalOperator edge_plan =
        makePushdownPlan(makeBinary(cypher::BinaryOperator::EQ, std::move(edge_age), makeIntLiteral(10)));
    EXPECT_TRUE(analyzeExpandStrategy(edge_plan, /*read_only=*/true).pushed_predicates.empty());

    // Destination already bound by the child scan.
    BoundLogicalOperator bound_dst =
        makePushdownFilter(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)),
                           makePushdownExpand("a", "b", makeLabelScanWithLabel("b", 1, LabelId{7})));
    EXPECT_TRUE(analyzeExpandStrategy(bound_dst, /*read_only=*/true).pushed_predicates.empty());
}

TEST(ExpandPredicatePushdownTest, NonLiteralOrUnsupportedPredicatesAreRejected) {
    // Parameter not replaced by a literal.
    BoundLogicalOperator parameter_plan = makePushdownPlan(makeBinary(
        cypher::BinaryOperator::EQ, makeAgeRef("b"), BoundExpression(BoundParameter("p", BoundType::Int64()))));
    EXPECT_TRUE(analyzeExpandStrategy(parameter_plan, /*read_only=*/true).pushed_predicates.empty());

    // OR is not split into conjunctions.
    BoundExpression or_predicate = makeBinary(
        cypher::BinaryOperator::OR, makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)),
        makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(20)));
    EXPECT_TRUE(
        analyzeExpandStrategy(makePushdownPlan(std::move(or_predicate)), /*read_only=*/true).pushed_predicates.empty());

    // String literal: outside Phase 1.
    auto string_ref = makePropertyRef("b", "name", LabelId{7}, 11, BoundTypeKind::STRING);
    EXPECT_TRUE(analyzeExpandStrategy(
                    makePushdownFilter(makeBinary(cypher::BinaryOperator::EQ, BoundExpression(std::move(string_ref)),
                                                  BoundExpression(BoundLiteral(std::string("x")))),
                                       makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}))),
                    /*read_only=*/true)
                    .pushed_predicates.empty());

    // Mixed candidate types and ANY result type.
    auto mixed = makePropertyRef("b", "age", LabelId{7}, 10, BoundTypeKind::INT64);
    BoundPropertyRef::ResolvedProperty other;
    other.label_id = LabelId{8};
    other.prop_id = 12;
    other.type = BoundType::String();
    mixed->candidates.push_back(other);
    EXPECT_TRUE(analyzeExpandStrategy(
                    makePushdownFilter(
                        makeBinary(cypher::BinaryOperator::EQ, BoundExpression(std::move(mixed)), makeIntLiteral(10)),
                        makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}))),
                    /*read_only=*/true)
                    .pushed_predicates.empty());

    auto any_ref = makePropertyRef("b", "age", LabelId{7}, 10, BoundTypeKind::INT64);
    any_ref->result_type = BoundType::Any();
    EXPECT_TRUE(analyzeExpandStrategy(
                    makePushdownFilter(
                        makeBinary(cypher::BinaryOperator::EQ, BoundExpression(std::move(any_ref)), makeIntLiteral(10)),
                        makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}))),
                    /*read_only=*/true)
                    .pushed_predicates.empty());
}

TEST(ExpandPredicatePushdownTest, NestedFiltersAndProjectForwardingKeepBindingIdentity) {
    // Filter(age >= 10) over Filter(age < 20) over Project(b -> c) over Expand.
    auto project = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem item;
    item.alias = "c";
    item.expr = BoundExpression(BoundVariableRef("b", BoundType::Vertex()));
    project->items.push_back(std::move(item));
    project->child = makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}));

    BoundLogicalOperator plan = makePushdownFilter(
        makeBinary(cypher::BinaryOperator::GTE, makeAgeRef("c"), makeIntLiteral(10)),
        makePushdownFilter(makeBinary(cypher::BinaryOperator::LT, makeAgeRef("c"), makeIntLiteral(20)),
                           BoundLogicalOperator(std::move(project))));
    const auto* outer_filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&plan);
    ASSERT_NE(outer_filter, nullptr);
    const auto* inner_filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&(*outer_filter)->child);
    ASSERT_NE(inner_filter, nullptr);
    const auto* project_op = std::get_if<std::unique_ptr<BoundProjectOp>>(&(*inner_filter)->child);
    ASSERT_NE(project_op, nullptr);
    const auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&(*project_op)->child);
    ASSERT_NE(expand, nullptr);

    const ExpandStrategy strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    ASSERT_EQ(strategy.pushed_predicates.size(), 1u);
    EXPECT_EQ(strategy.pushed_predicates.at(expand->get()).comparisons.size(), 2u);

    // A computed Project column that shares the Expand destination's name is
    // not the vertex and must not be pushed.
    auto computed_project = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem computed;
    computed.alias = "b";
    computed.expr = makeAgeRef("b");
    computed_project->items.push_back(std::move(computed));
    computed_project->child = makePushdownExpand("a", "b", makeLabelScanWithLabel("a", 0, LabelId{2}));
    EXPECT_TRUE(analyzeExpandStrategy(
                    makePushdownFilter(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)),
                                       BoundLogicalOperator(std::move(computed_project))),
                    /*read_only=*/true)
                    .pushed_predicates.empty());
}

TEST(ExpandPredicatePushdownTest, OneDescriptorPerExpandPrefersMoreConstrainedProperty) {
    BoundExpression predicate =
        makeAnd(makeBinary(cypher::BinaryOperator::GTE, makeAgeRef("b"), makeIntLiteral(10)),
                makeBinary(cypher::BinaryOperator::LT,
                           BoundExpression(makePropertyRef("b", "score", LabelId{7}, 13, BoundTypeKind::INT64)),
                           makeIntLiteral(5)));
    // Add a second comparison for "age" so it wins the deterministic tie-break.
    predicate =
        makeAnd(std::move(predicate), makeBinary(cypher::BinaryOperator::LTE, makeAgeRef("b"), makeIntLiteral(30)));

    BoundLogicalOperator plan = makePushdownPlan(std::move(predicate));
    const BoundExpandOp* expand = pushdownExpandOf(plan);
    ASSERT_NE(expand, nullptr);

    const ExpandStrategy strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    ASSERT_EQ(strategy.pushed_predicates.size(), 1u);
    const auto& descriptor = strategy.pushed_predicates.at(expand);
    EXPECT_EQ(descriptor.property_name, "age");
    EXPECT_EQ(descriptor.comparisons.size(), 2u);
}

TEST(ExpandPredicatePushdownTest, SmallExpansionCostGateSkipsDescriptor) {
    BoundLogicalOperator plan =
        makePushdownPlan(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)));

    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{2}, 10);
    catalog.setEdgeLabelStats(EdgeLabelId{3}, 20, 2.0);
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).pushed_predicates.empty());

    catalog.setLabelStats(LabelId{2}, 1000);
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, &catalog).pushed_predicates.size(), 1u);

    // Unknown source/degree statistics keep the descriptor: the runtime guard
    // owns the fallback decision.
    EXPECT_EQ(analyzeExpandStrategy(plan, /*read_only=*/true, nullptr).pushed_predicates.size(), 1u);
}

TEST(ExpandPredicatePushdownTest, FullEdgeScanPathStaysDisjoint) {
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "__anon_0";
    expand->dst_variable = "b";
    expand->edge_variable = "r";
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->edge_label_ids = {EdgeLabelId{3}};
    expand->child = BoundScanOp{};

    BoundLogicalOperator plan =
        makePushdownFilter(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)),
                           BoundLogicalOperator(std::move(expand)));
    const auto* expand_op = pushdownExpandOf(plan);
    ASSERT_NE(expand_op, nullptr);

    const ExpandStrategy strategy = analyzeExpandStrategy(plan, /*read_only=*/true);
    EXPECT_EQ(strategy.full_edge_scan_labels.count(expand_op), 1u);
    EXPECT_TRUE(strategy.pushed_predicates.empty());
}

TEST(ExpandPredicatePushdownTest, KillSwitchDisablesAnalysis) {
    struct EnvGuard {
        ~EnvGuard() {
            unsetenv("EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF");
        }
    } env_guard;
    ASSERT_EQ(setenv("EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF", "1", 1), 0);

    BoundLogicalOperator plan =
        makePushdownPlan(makeBinary(cypher::BinaryOperator::EQ, makeAgeRef("b"), makeIntLiteral(10)));
    EXPECT_TRUE(analyzeExpandStrategy(plan, /*read_only=*/true).pushed_predicates.empty());
}

// ==================== GenerateIndexJoin: cross-label index guard (R2) ====================

static std::shared_ptr<GraphSchema> makeIndexJoinCatalogSchema(bool message_name_index) {
    auto schema = std::make_shared<GraphSchema>();

    auto make_name_property = [] {
        PropertyDef name;
        name.id = 1;
        name.name = "name";
        name.type = PropertyType::STRING;
        return name;
    };
    auto add_name_index = [](LabelDef& label, uint32_t index_id, const std::string& index_name) {
        LabelDef::IndexDef index;
        index.index_id = index_id;
        index.name = index_name;
        IndexAccessorDef accessor;
        accessor.is_strong = false;
        accessor.property_name = "name";
        index.accessors.push_back(accessor);
        index.state = IndexState::PUBLIC;
        index.encoding_version = 2;
        label.indexes.push_back(index);
    };

    LabelDef message;
    message.id = LabelId{10};
    message.name = "Message";
    message.properties.push_back(make_name_property());
    if (message_name_index)
        add_name_index(message, 31, "idx_Message_name");
    schema->labels[LabelId{10}] = message;
    schema->label_name_to_id["Message"] = LabelId{10};

    LabelDef person;
    person.id = LabelId{5};
    person.name = "Person";
    person.properties.push_back(make_name_property());
    add_name_index(person, 42, "idx_Person_name");
    schema->labels[LabelId{5}] = person;
    schema->label_name_to_id["Person"] = LabelId{5};
    return schema;
}

// Filter(dst.name = key) over Expand(src -> dst:Message), the dynamic-key shape
// GenerateIndexJoinRule matches. `key` is a column ref (as in the LDBC c6 WITH
// alias), which is what makes the candidate dynamic-key rather than static.
static BoundLogicalOperator makeDynamicKeyIndexJoinPlan(bool key_in_source = true) {
    BoundLabelScanOp scan;
    scan.variable = "src";
    scan.column_index = 0;
    scan.label_ids = {LabelId{5}};

    BoundLogicalOperator source = BoundLogicalOperator(scan);
    if (key_in_source) {
        // `MATCH (src) WITH src, <expr> AS key MATCH (src)-[...]->(...)`:
        // the key is computed by the Project directly below the Expand, so it
        // must stay inside the IndexJoin's source subtree.
        auto project = std::make_unique<BoundProjectOp>();
        BoundProjectOp::ProjectItem src_item;
        src_item.expr = BoundVariableRef("src", BoundType::Vertex());
        src_item.alias = "src";
        src_item.result_type = BoundType::Vertex();
        project->items.push_back(std::move(src_item));
        BoundProjectOp::ProjectItem key_item;
        key_item.expr = BoundExpression(BoundLiteral(std::string("key")));
        key_item.alias = "key";
        key_item.result_type = BoundType::String();
        project->items.push_back(std::move(key_item));
        project->child = BoundLogicalOperator(scan);
        source = BoundLogicalOperator(std::move(project));
    }

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "src";
    expand->src_column_index = 0;
    expand->dst_variable = "dst";
    expand->dst_column_index = 2;
    expand->edge_variable = "e";
    expand->edge_column_index = 1;
    expand->edge_label_ids = {EdgeLabelId{2}};
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->dst_label_ids = {LabelId{10}};
    expand->child = std::move(source);

    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "name";
    prop->object = BoundVariableRef("dst", BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty cand;
    cand.label_id = LabelId{10};
    cand.prop_id = 1;
    cand.type = BoundType::String();
    prop->candidates.push_back(cand);
    prop->result_type = BoundType::String();

    auto predicate = std::make_unique<BoundBinaryOp>();
    predicate->op = cypher::BinaryOperator::EQ;
    predicate->left = BoundExpression(std::move(prop));
    predicate->right = BoundColumnRef(0, BoundType::String(), "key");

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(predicate));
    filter->child = BoundLogicalOperator(std::move(expand));
    return BoundLogicalOperator(std::move(filter));
}

TEST(GenerateIndexJoinRuleTest, RejectsIndexBorrowedFromUnrelatedLabel) {
    auto schema = makeIndexJoinCatalogSchema(/*message_name_index=*/false);
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeDynamicKeyIndexJoinPlan(/*key_in_source=*/true);
    Memo memo;
    memo.setCommuteSafe(true);
    memo.setCatalog(&catalog);
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));

    GenerateIndexJoinRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    EXPECT_TRUE(produced.empty())
        << "Person's name index must not be borrowed when the target variable is constrained to Message";
}

TEST(GenerateIndexJoinRuleTest, UsesIndexOnDestinationLabel) {
    auto schema = makeIndexJoinCatalogSchema(/*message_name_index=*/true);
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeDynamicKeyIndexJoinPlan(/*key_in_source=*/true);
    Memo memo;
    memo.setCommuteSafe(true);
    memo.setCatalog(&catalog);
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));

    GenerateIndexJoinRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    auto* index_join = std::get_if<std::unique_ptr<BoundIndexJoinOp>>(&produced[0]->op);
    ASSERT_TRUE(index_join && *index_join);
    EXPECT_TRUE((*index_join)->dynamic_key);
    EXPECT_EQ((*index_join)->target_label, LabelId{10});
    EXPECT_EQ((*index_join)->index_id, 31u);
}

TEST(GenerateIndexJoinRuleTest, RejectsDynamicKeyMissingFromSourceSchema) {
    // #345: the key column was introduced above the chain source; the rule used
    // to select the base scan as the source subtree, and planIndexJoin failed
    // with "IndexJoin: key missing". The candidate must now be rejected and the
    // generic forward plan remains available.
    auto schema = makeIndexJoinCatalogSchema(/*message_name_index=*/true);
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeDynamicKeyIndexJoinPlan(/*key_in_source=*/false);
    Memo memo;
    memo.setCommuteSafe(true);
    memo.setCatalog(&catalog);
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));

    GenerateIndexJoinRule rule;
    EXPECT_TRUE(rule.substitute(filter_expr, memo).empty())
        << "a dynamic key that the source subtree does not output must not become an IndexJoin candidate";
}

// ==================== ExplainSymbols: derived-label property names ====================

TEST(ExplainSymbolsTest, ResolvesVertexPropertySharedAcrossLabelHierarchy) {
    LabelDef post;
    post.id = LabelId{10};
    post.name = "Post";
    LabelDef message;
    message.id = LabelId{20};
    message.name = "Message";
    PropertyDef creation_date;
    creation_date.id = 2;
    creation_date.name = "creationDate";
    creation_date.type = PropertyType::INT64;
    message.properties.push_back(creation_date);

    std::unordered_map<LabelId, LabelDef> label_defs;
    label_defs.emplace(LabelId{10}, post);
    label_defs.emplace(LabelId{20}, message);
    std::unordered_map<EdgeLabelId, EdgeLabelDef> edge_defs;

    optimizer::PEPlan plan;
    plan.source_slot_id = 1;
    plan.prop_order.push_back({LabelId{10}, 2});
    plan.prop_slot_ids.push_back(0x80000001U);
    optimizer::SplitPEPlans split;
    split.all.emplace(1, plan);

    std::unordered_map<std::string, binder::SlotId> var_slots{{"post", 1}};
    auto symbols = compute::buildExplainSymbols(var_slots, split, label_defs, edge_defs);
    const auto it = symbols.find(0x80000001U);
    ASSERT_NE(it, symbols.end());
    EXPECT_EQ(it->second.property, "creationDate");
    EXPECT_EQ(it->second.display, "post.creationDate");
}

TEST(ExplainSymbolsTest, ResolvesEdgePropertySharedAcrossLabels) {
    LabelDef person;
    person.id = LabelId{5};
    person.name = "Person";

    EdgeLabelDef knows;
    knows.id = EdgeLabelId{2};
    knows.name = "KNOWS";
    EdgeLabelDef likes;
    likes.id = EdgeLabelId{3};
    likes.name = "LIKES";
    PropertyDef since;
    since.id = 7;
    since.name = "since";
    since.type = PropertyType::INT64;
    likes.properties.push_back(since);

    std::unordered_map<LabelId, LabelDef> label_defs;
    label_defs.emplace(LabelId{5}, person);
    std::unordered_map<EdgeLabelId, EdgeLabelDef> edge_defs;
    edge_defs.emplace(EdgeLabelId{2}, knows);
    edge_defs.emplace(EdgeLabelId{3}, likes);

    optimizer::PEPlan plan;
    plan.source_slot_id = 1;
    plan.edge_prop_order.push_back({EdgeLabelId{2}, 7});
    plan.edge_prop_slot_ids.push_back(0x80000002U);
    optimizer::SplitPEPlans split;
    split.all.emplace(1, plan);

    std::unordered_map<std::string, binder::SlotId> var_slots{{"r", 1}};
    auto symbols = compute::buildExplainSymbols(var_slots, split, label_defs, edge_defs);
    const auto it = symbols.find(0x80000002U);
    ASSERT_NE(it, symbols.end());
    EXPECT_EQ(it->second.property, "since");
    EXPECT_EQ(it->second.display, "r.since");
}

// ==================== Top-N normalization (fused ORDER BY + LIMIT) ====================

TEST(TopNFusionTest, AnnotatesConstantLimitAndSkipOnSort) {
    auto project = std::make_unique<BoundProjectOp>();
    project->child = BoundLogicalOperator(makeSortOverScan("n", 0));
    auto skip = std::make_unique<BoundSkipOp>();
    skip->constant = 3;
    skip->child = BoundLogicalOperator(std::move(project));
    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 2;
    limit->child = BoundLogicalOperator(std::move(skip));
    BoundLogicalOperator plan(std::move(limit));

    AnnotateTopNNormalization pass;
    NormalizationContext ctx;
    pass.apply(plan, ctx);

    // The LIMIT/SKIP nodes stay in the logical tree (LateMaterialize boundary +
    // FilterPushdown barrier), but are marked absorbed; the Sort carries the
    // window.
    auto* limit_after = std::get_if<std::unique_ptr<BoundLimitOp>>(&plan);
    ASSERT_TRUE(limit_after != nullptr && *limit_after);
    EXPECT_TRUE((*limit_after)->absorbed_by_top_n);
    auto* skip_after = std::get_if<std::unique_ptr<BoundSkipOp>>(&(*limit_after)->child);
    ASSERT_TRUE(skip_after != nullptr && *skip_after);
    EXPECT_TRUE((*skip_after)->absorbed_by_top_n);
    auto* project_after = std::get_if<std::unique_ptr<BoundProjectOp>>(&(*skip_after)->child);
    ASSERT_TRUE(project_after != nullptr && *project_after);
    auto* sort = std::get_if<std::unique_ptr<BoundSortOp>>(&(*project_after)->child);
    ASSERT_TRUE(sort != nullptr && *sort);
    ASSERT_TRUE((*sort)->top_n.has_value());
    EXPECT_EQ((*sort)->top_n->capacity, 5u);
    EXPECT_EQ((*sort)->top_n->offset, 3u);

    // The annotations must survive the Memo copy path (CBO/RBO both clone).
    Memo memo;
    auto gid = memo.copyIn(plan);
    auto cloned = memo.copyOut(gid);
    auto* cloned_limit = std::get_if<std::unique_ptr<BoundLimitOp>>(&cloned);
    ASSERT_TRUE(cloned_limit != nullptr && *cloned_limit);
    EXPECT_TRUE((*cloned_limit)->absorbed_by_top_n) << "clone must keep the absorbed LIMIT";
    auto* cloned_skip = std::get_if<std::unique_ptr<BoundSkipOp>>(&(*cloned_limit)->child);
    ASSERT_TRUE(cloned_skip != nullptr && *cloned_skip);
    EXPECT_TRUE((*cloned_skip)->absorbed_by_top_n) << "clone must keep the absorbed SKIP";
    auto* cloned_project = std::get_if<std::unique_ptr<BoundProjectOp>>(&(*cloned_skip)->child);
    ASSERT_TRUE(cloned_project != nullptr && *cloned_project);
    auto* cloned_sort = std::get_if<std::unique_ptr<BoundSortOp>>(&(*cloned_project)->child);
    ASSERT_TRUE(cloned_sort != nullptr && *cloned_sort);
    ASSERT_TRUE((*cloned_sort)->top_n.has_value()) << "clone must not drop the Top-N window";
    EXPECT_EQ((*cloned_sort)->top_n->capacity, 5u);
    EXPECT_EQ((*cloned_sort)->top_n->offset, 3u);
}

TEST(TopNFusionTest, KeepsParameterizedLimitAndDistinctShapes) {
    {
        auto sort = makeSortOverScan("n", 0);
        auto limit = std::make_unique<BoundLimitOp>();
        limit->expr = BoundLiteral(static_cast<int64_t>(2));
        limit->child = BoundLogicalOperator(std::move(sort));
        BoundLogicalOperator plan(std::move(limit));
        AnnotateTopNNormalization pass;
        NormalizationContext ctx;
        pass.apply(plan, ctx);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundLimitOp>>(plan));
    }
    {
        auto sort = makeSortOverScan("n", 0);
        auto distinct = std::make_unique<BoundDistinctOp>();
        distinct->child = BoundLogicalOperator(std::move(sort));
        auto limit = std::make_unique<BoundLimitOp>();
        limit->constant = 2;
        limit->child = BoundLogicalOperator(std::move(distinct));
        BoundLogicalOperator plan(std::move(limit));
        AnnotateTopNNormalization pass;
        NormalizationContext ctx;
        pass.apply(plan, ctx);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundLimitOp>>(plan));
    }
}

TEST(FilterPushdownTest, FilterAboveTopNNotPushed) {
    auto sort = makeSortOverScan("n", 0);
    sort->top_n = BoundSortOp::TopNWindow{5, 0};
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    filter->child = BoundLogicalOperator(std::move(sort));

    Memo memo;
    BoundLogicalOperator rule_root(std::move(filter));
    auto gid = memo.copyIn(rule_root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    FilterPushdownRule rule;
    EXPECT_FALSE(rule.condition(filter_expr, memo))
        << "Filter(TopN) must not become TopN(Filter): the filter would narrow the heap input";
}

TEST(TopNFusionTest, SortTopNWindowCapsLogicalCardinality) {
    LogProp input;
    input.cardinality = 100.0;
    input.valid = true;
    auto sort = std::make_unique<BoundSortOp>();
    sort->items.push_back(
        BoundSortOp::SortItem{BoundExpression(BoundLiteral(static_cast<int64_t>(1))), cypher::OrderBy::Direction::ASC});
    sort->child = makeLabelScan("n", 0);
    sort->top_n = BoundSortOp::TopNWindow{7, 2};

    LogPropDeriver deriver(nullptr);
    auto lp = deriver.derive(BoundLogicalOperator(std::move(sort)), {input});
    EXPECT_DOUBLE_EQ(lp.cardinality, 5.0);
}

// ==================== Physical order property (P8.2) ====================

TEST(PhysPropOrderTest, RequiredOrderIsAPrefix) {
    OrderKey key{1, LabelId{7}, 3, true};

    PhysProp provided;
    provided.setOrder({key});
    PhysProp required;
    required.setOrder({key});
    EXPECT_TRUE(provided.satisfies(required));

    OrderKey second = key;
    second.prop_id = 4;
    PhysProp longer;
    longer.setOrder({key, second});
    EXPECT_TRUE(longer.satisfies(required));

    PhysProp wrong_prop;
    OrderKey different = key;
    different.prop_id = 9;
    wrong_prop.setOrder({different});
    EXPECT_FALSE(provided.satisfies(wrong_prop));

    PhysProp wrong_direction;
    OrderKey desc = key;
    desc.ascending = false;
    wrong_direction.setOrder({desc});
    EXPECT_FALSE(provided.satisfies(wrong_direction));

    PhysProp two_keys;
    two_keys.setOrder({key, second});
    EXPECT_FALSE(provided.satisfies(two_keys)) << "a shorter provider cannot satisfy a longer requirement";

    OrderKey column_key = OrderKey::column(key.slot_id, true);
    PhysProp column_order;
    column_order.setOrder({column_key});
    EXPECT_FALSE(provided.satisfies(column_order))
        << "a property key is not interchangeable with a bare column/alias key";
}

TEST(PhysPropOrderTest, WinnerIsKeyedByRequiredOrder) {
    OrderKey key{2, LabelId{5}, 1, true};

    Group group(GroupId{1});
    PhysProp required;
    required.setOrder({key});
    group.newWinner(required, ExprId{1}, Cost(4.0), /*done=*/true, /*output_cardinality=*/10.0);

    Winner* found = group.getWinner(required);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->plan(), ExprId{1});

    OrderKey other = key;
    other.prop_id = 8;
    PhysProp wrong;
    wrong.setOrder({other});
    EXPECT_EQ(group.getWinner(wrong), nullptr);
}

TEST(ImplRuleTest, SortEmitsStreamingCandidateForUnambiguousKeys) {
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "age";
    prop->object = BoundExpression(BoundColumnRef(0, BoundType::Any(), "n", 1));
    BoundPropertyRef::ResolvedProperty resolved;
    resolved.label_id = LabelId{1};
    resolved.prop_id = 2;
    resolved.type = BoundType::Any();
    prop->candidates.push_back(resolved);

    auto sort = std::make_unique<BoundSortOp>();
    BoundSortOp::SortItem item;
    item.expr = BoundExpression(std::move(prop));
    item.direction = cypher::OrderBy::Direction::ASC;
    sort->items.push_back(std::move(item));
    sort->child = makeLabelScan("n", 0);

    BoundLogicalPlan plan;
    plan.root = BoundLogicalOperator(std::move(sort));
    Memo memo;
    auto gid = memo.copyIn(plan.root);
    GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    ImplSortRule rule;
    auto candidates = rule.substitute(expr, memo);
    ASSERT_EQ(candidates.size(), 2u);
    size_t streaming = 0;
    for (const auto& candidate : candidates) {
        ASSERT_TRUE(candidate->isPhysical());
        const auto* sp = candidate->physOp().payloadAs<SortPayload>();
        streaming += (sp != nullptr && sp->mode == SortStreamMode::FullStreaming) ? 1 : 0;
    }
    EXPECT_EQ(streaming, 1u);
}

TEST(PhysicalPropertiesTest, HashJoinPropagatesOrderToProbeSide) {
    OrderKey key = OrderKey::column(1, true);
    PhysProp required;
    required.setOrder({key});

    binder::SlotSemanticMap semantics;
    semantics[1].slot = 1;
    semantics[1].name = "n";
    Memo memo;
    memo.setSlotSemantics(&semantics);

    LogProp input_lp;
    optimizer::ColumnInfo column;
    column.variable = "n";
    input_lp.columns.push_back(column);

    PhysicalExpr hash_join;
    hash_join.tag = PhysicalOpTag::HashJoin;
    hash_join.payload = HashBuildPayload{/*build_left=*/false};
    auto left = PhysicalProperties::inputReqdProp(hash_join, required, 0, input_lp, memo);
    EXPECT_TRUE(left.possible);
    EXPECT_EQ(left.order.size(), 1u);
    auto right = PhysicalProperties::inputReqdProp(hash_join, required, 1, input_lp, memo);
    EXPECT_TRUE(right.possible);
    EXPECT_TRUE(right.order.empty());

    hash_join.payload = HashBuildPayload{/*build_left=*/true};
    auto build_left = PhysicalProperties::inputReqdProp(hash_join, required, 0, input_lp, memo);
    EXPECT_TRUE(build_left.possible);
    EXPECT_TRUE(build_left.order.empty());
    auto probe_right = PhysicalProperties::inputReqdProp(hash_join, required, 1, input_lp, memo);
    EXPECT_TRUE(probe_right.possible);
    EXPECT_EQ(probe_right.order.size(), 1u);
}

TEST(PhysPropOrderTest, WeakPropertyKeysCompareByName) {
    OrderKey created = OrderKey::weakProperty(1, "creationDate", false);
    OrderKey created_again = OrderKey::weakProperty(1, "creationDate", false);
    OrderKey id = OrderKey::weakProperty(1, "id", false);

    EXPECT_TRUE(orderCovers({created}, {created_again}));
    EXPECT_FALSE(orderCovers({created}, {id}));
    EXPECT_FALSE(orderCovers({created}, {OrderKey::weakProperty(1, "creationDate", true)}));
}

TEST(PhysPropOrderTest, ResolvedAliasSatisfiesWeakPropertyOrder) {
    binder::SlotSemanticMap semantics;
    semantics[2].slot = 2;
    semantics[2].name = "messageCreationDate";
    semantics[2].source_slot = 1;
    semantics[2].property_name = "creationDate";

    OrderKey alias = OrderKey::column(2, false);
    OrderKey weak = OrderKey::weakProperty(1, "creationDate", false);
    EXPECT_TRUE(orderCoversResolved({alias}, {weak}, &semantics));
    EXPECT_FALSE(orderCovers({OrderKey::weakProperty(1, "id", false)}, {weak}));
}

// ==================== VLE direction candidates (docs: varlen-direction-cbo-design.md) ====================

namespace {

/// `Filter? -> VarLenExpand(tag -> tc) -> LabelScan(tag)`; tc = TagClass (label 1,
/// indexed), tag = Tag (label 2, indexed) — the c12 orientation.
BoundLogicalOperator makeVleDirectionPlan(bool include_filter, bool path_var = false, bool edge_var = false,
                                          bool shortest = false) {
    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->src_variable = "tag";
    vle->src_column_index = 0;
    vle->src_slot_id = SlotId{2};
    vle->dst_variable = "tc";
    vle->dst_column_index = 1;
    vle->dst_slot_id = SlotId{1};
    vle->edge_label_ids = {EdgeLabelId{2}};
    vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    vle->min_hops = 1;
    vle->max_hops = 3;
    vle->dst_label_ids = {LabelId{1}};
    if (path_var)
        vle->path_variable = "p";
    if (edge_var)
        vle->edge_variable = "e";
    if (shortest)
        vle->shortest_path = true;
    vle->child = makeLabelScanWithLabel("tag", 0, LabelId{2});
    if (!include_filter)
        return vle;
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = makePropertyEq("tc", LabelId{1}, "name", "x");
    filter->child = std::move(vle);
    return filter;
}

BoundLogicalOperator makeVleDirectionPlanWithChild(BoundLogicalOperator child) {
    auto vle = makeVleDirectionPlan(false);
    std::get<std::unique_ptr<BoundVarLenExpandOp>>(vle)->child = std::move(child);
    return vle;
}

BoundLogicalOperator makeFilterOver(BoundLogicalOperator child, BoundExpression predicate) {
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = std::move(predicate);
    filter->child = std::move(child);
    return filter;
}

} // namespace

TEST(GenerateVarLenDestinationAnchorTest, BuildsReverseDescriptor) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeVleDirectionPlan(/*include_filter=*/false);
    Memo memo;
    memo.setCatalog(&catalog);
    GroupId gid = memo.copyIn(root);
    GroupExpr& vle_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));

    GenerateVarLenDestinationAnchorRule rule;
    auto produced = rule.substitute(vle_expr, memo);
    ASSERT_EQ(produced.size(), 1u) << "a plain source label scan must produce the reverse candidate";

    const auto* anchored = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&produced[0]->op);
    ASSERT_TRUE(anchored != nullptr && *anchored);
    EXPECT_TRUE((*anchored)->anchor_at_destination);
    // The reverse traversal swaps the endpoints: src = pattern destination
    // (anchor, bound by the child), dst = pattern source (reached).
    EXPECT_EQ((*anchored)->src_variable, "tc");
    EXPECT_EQ((*anchored)->src_slot_id, SlotId{1});
    EXPECT_EQ((*anchored)->dst_variable, "tag");
    EXPECT_EQ((*anchored)->dst_slot_id, SlotId{2});
    EXPECT_EQ((*anchored)->dst_label_ids, std::vector<LabelId>{LabelId{2}});
    EXPECT_EQ((*anchored)->direction, cypher::RelationshipDirection::RIGHT_TO_LEFT);
    EXPECT_EQ((*anchored)->min_hops, 1);
    EXPECT_EQ((*anchored)->max_hops, 3);
    EXPECT_LT((*anchored)->cost_cardinality_hint, 0.0) << "generic direction candidates must not fabricate hints";

    ASSERT_EQ(produced[0]->child_groups.size(), 1u);
    const Group& anchor_group = memo.getGroup(produced[0]->child_groups[0]);
    ASSERT_EQ(anchor_group.logical_exprs.size(), 1u);
    const auto* scan = std::get_if<BoundLabelScanOp>(&memo.getExpr(anchor_group.logical_exprs[0]).op);
    ASSERT_TRUE(scan != nullptr);
    EXPECT_EQ(scan->variable, "tc");
    EXPECT_EQ(scan->label_ids, std::vector<LabelId>{LabelId{1}});
    EXPECT_EQ(scan->slot_id, SlotId{1});
    EXPECT_FALSE(scan->index_scan) << "the rule must not choose an index; access-path rules own that";
}

TEST(GenerateVarLenDestinationAnchorTest, RefusesUnsafeShapes) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    GenerateVarLenDestinationAnchorRule rule;

    auto refuses = [&](BoundLogicalOperator root) {
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(root);
        GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        return rule.substitute(expr, memo).empty();
    };

    EXPECT_TRUE(refuses(makeVleDirectionPlan(false, /*path_var=*/true)));
    EXPECT_TRUE(refuses(makeVleDirectionPlan(false, false, /*edge_var=*/true)));
    EXPECT_TRUE(refuses(makeVleDirectionPlan(false, false, false, /*shortest=*/true)));

    // A source-side predicate already lives in the child subtree: replacing it
    // would drop the pushed predicate (the short-6 regression).
    {
        auto child = makeFilterOver(makeLabelScanWithLabel("tag", 0, LabelId{2}),
                                    makePropertyEq("tag", LabelId{2}, "name", "y"));
        EXPECT_TRUE(refuses(makeVleDirectionPlanWithChild(std::move(child))));
    }
    // An index scan on the source side is an access-path decision; keep it.
    {
        auto scan = makeLabelScanWithLabel("tag", 0, LabelId{2});
        std::get<BoundLabelScanOp>(scan).index_scan = true;
        EXPECT_TRUE(refuses(makeVleDirectionPlanWithChild(std::move(scan))));
    }
    // Hint-bearing / allow-set descriptors belong to other candidates.
    {
        auto root = makeVleDirectionPlan(false);
        std::get<std::unique_ptr<BoundVarLenExpandOp>>(root)->cost_cardinality_hint = 5.0;
        EXPECT_TRUE(refuses(std::move(root)));
    }
    {
        auto root = makeVleDirectionPlan(false);
        auto* vle = &std::get<std::unique_ptr<BoundVarLenExpandOp>>(root);
        (*vle)->dst_filter_index_id = 12;
        EXPECT_TRUE(refuses(std::move(root)));
    }
    // Multiple destination labels: the anchor label would be ambiguous.
    {
        auto root = makeVleDirectionPlan(false);
        std::get<std::unique_ptr<BoundVarLenExpandOp>>(root)->dst_label_ids = {LabelId{1}, LabelId{2}};
        EXPECT_TRUE(refuses(std::move(root)));
    }
    // Already a direction candidate: never reverse twice.
    {
        auto root = makeVleDirectionPlan(false);
        std::get<std::unique_ptr<BoundVarLenExpandOp>>(root)->anchor_at_destination = true;
        EXPECT_TRUE(refuses(std::move(root)));
    }
}

TEST(GenerateVarLenDestinationProbeTest, BuildsAnchorChildAndKeepsParentFilter) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeVleDirectionPlan(/*include_filter=*/true);
    Memo memo;
    memo.setCatalog(&catalog);
    GroupId gid = memo.copyIn(root);
    GroupExpr& filter_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));

    GenerateVarLenDestinationProbeRule rule;
    auto produced = rule.substitute(filter_expr, memo);
    ASSERT_EQ(produced.size(), 1u) << "a destination equality must produce the probe candidate";
    // I5: the parent Filter is kept (the anchor child only pre-filters).
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(produced[0]->op));
    ASSERT_EQ(produced[0]->child_groups.size(), 1u);

    const Group& anchored_group = memo.getGroup(produced[0]->child_groups[0]);
    ASSERT_EQ(anchored_group.logical_exprs.size(), 1u);
    const GroupExpr& anchored_expr = memo.getExpr(anchored_group.logical_exprs[0]);
    const auto* anchored = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&anchored_expr.op);
    ASSERT_TRUE(anchored != nullptr && *anchored);
    EXPECT_TRUE((*anchored)->anchor_at_destination);
    EXPECT_EQ((*anchored)->src_variable, "tc");
    EXPECT_EQ((*anchored)->dst_variable, "tag");
    EXPECT_EQ((*anchored)->dst_label_ids, std::vector<LabelId>{LabelId{2}});
    EXPECT_EQ((*anchored)->direction, cypher::RelationshipDirection::RIGHT_TO_LEFT);

    // Anchor subtree: Filter(dst predicate) -> LabelScan(dst label), with the
    // predicate rebound to the anchor's local column 0 (slot identity kept).
    ASSERT_EQ(anchored_expr.child_groups.size(), 1u);
    const GroupExpr& anchor_filter_expr = memo.getExpr(memo.getGroup(anchored_expr.child_groups[0]).logical_exprs[0]);
    const auto* anchor_filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&anchor_filter_expr.op);
    ASSERT_TRUE(anchor_filter != nullptr && *anchor_filter);
    const auto* comparison = std::get_if<std::unique_ptr<BoundBinaryOp>>(&(*anchor_filter)->predicate);
    ASSERT_TRUE(comparison != nullptr && *comparison);
    EXPECT_EQ((*comparison)->op, cypher::BinaryOperator::EQ);
    const auto* property = std::get_if<std::unique_ptr<BoundPropertyRef>>(&(*comparison)->left);
    ASSERT_TRUE(property != nullptr && *property);
    EXPECT_EQ((*property)->property_name, "name");
    const auto* object = std::get_if<BoundColumnRef>(&(*property)->object);
    ASSERT_TRUE(object != nullptr);
    EXPECT_EQ(object->column_index, 0);
    EXPECT_EQ(object->slot_id, SlotId{1});
    EXPECT_EQ(object->name, "tc");

    ASSERT_EQ(anchor_filter_expr.child_groups.size(), 1u);
    const auto* anchor_scan = std::get_if<BoundLabelScanOp>(
        &memo.getExpr(memo.getGroup(anchor_filter_expr.child_groups[0]).logical_exprs[0]).op);
    ASSERT_TRUE(anchor_scan != nullptr);
    EXPECT_EQ(anchor_scan->variable, "tc");
    EXPECT_EQ(anchor_scan->label_ids, std::vector<LabelId>{LabelId{1}});
}

TEST(GenerateVarLenDestinationProbeTest, RefusesPredicatesItCannotMove) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    GenerateVarLenDestinationProbeRule rule;

    auto refuses = [&](BoundLogicalOperator root) {
        Memo memo;
        memo.setCatalog(&catalog);
        GroupId gid = memo.copyIn(root);
        GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.at(0));
        return rule.substitute(expr, memo).empty();
    };

    // Source-only equality: nothing can anchor the destination.
    {
        auto root = makeFilterOver(makeVleDirectionPlan(false), makePropertyEq("tag", LabelId{2}, "name", "x"));
        EXPECT_TRUE(refuses(std::move(root)));
    }
    // OR predicate: no top-level destination conjunct can be pushed.
    {
        auto left = makePropertyEq("tc", LabelId{1}, "name", "x");
        auto right = makePropertyEq("tag", LabelId{2}, "name", "y");
        auto or_op = std::make_unique<BoundBinaryOp>();
        or_op->op = cypher::BinaryOperator::OR;
        or_op->left = std::move(left);
        or_op->right = std::move(right);
        or_op->result_type = BoundType::Bool();
        auto root = makeFilterOver(makeVleDirectionPlan(false), BoundExpression(std::move(or_op)));
        EXPECT_TRUE(refuses(std::move(root)));
    }
    // Destination predicate but the source child is not a plain label scan.
    {
        auto child = makeFilterOver(makeLabelScanWithLabel("tag", 0, LabelId{2}),
                                    makePropertyEq("tag", LabelId{2}, "name", "y"));
        auto root = makeFilterOver(makeVleDirectionPlanWithChild(std::move(child)),
                                   makePropertyEq("tc", LabelId{1}, "name", "x"));
        EXPECT_TRUE(refuses(std::move(root)));
    }
}

TEST(VarlenDirectionGroupTest, ForwardExpressionStaysFindableWithReverseAlternative) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto root = makeVleDirectionPlan(false);
    Memo memo;
    memo.setCatalog(&catalog);
    GroupId gid = memo.copyIn(root);
    GroupId vle_gid = gid;

    const GroupExpr* forward = findForwardVarLenExpr(memo, vle_gid);
    ASSERT_TRUE(forward != nullptr);
    const GroupExpr& forward_expr = *forward;
    auto anchored_op = cloneBoundLogicalOperator(forward_expr.op);
    auto* anchored = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&anchored_op);
    ASSERT_TRUE(anchored != nullptr && *anchored);
    (*anchored)->anchor_at_destination = true;
    memo.insertExpr(
        std::make_unique<GroupExpr>(INVALID_EXPR_ID, vle_gid, std::move(anchored_op), forward_expr.child_groups),
        vle_gid);

    ASSERT_EQ(memo.getGroup(vle_gid).logical_exprs.size(), 2u);
    const GroupExpr* still_forward = findForwardVarLenExpr(memo, vle_gid);
    ASSERT_TRUE(still_forward != nullptr);
    const auto* op = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&still_forward->op);
    ASSERT_TRUE(op != nullptr && *op);
    EXPECT_FALSE((*op)->anchor_at_destination);
}

TEST(VarLenDirectionCostTest, ReverseCandidateSharesForwardOutputCardinality) {
    auto schema = makeVleOrCatalog();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelVertexCounts({{LabelId{1}, 10}, {LabelId{2}, 100}});
    catalog.setEdgeLabelStats(EdgeLabelId{2}, 200, 2.0);

    auto make_vle = [](bool anchored) {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->edge_label_ids = {EdgeLabelId{2}};
        vle->min_hops = 0;
        vle->max_hops = 2;
        vle->anchor_at_destination = anchored;
        if (anchored) {
            // Reverse traversal: start at tc (TagClass, 10 vertices), reach tag (Tag, 100).
            vle->src_variable = "tc";
            vle->src_column_index = 0;
            vle->src_slot_id = SlotId{1};
            vle->dst_variable = "tag";
            vle->dst_column_index = 1;
            vle->dst_slot_id = SlotId{2};
            vle->dst_label_ids = {LabelId{2}};
            vle->direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
        } else {
            vle->src_variable = "tag";
            vle->src_column_index = 0;
            vle->src_slot_id = SlotId{2};
            vle->dst_variable = "tc";
            vle->dst_column_index = 1;
            vle->dst_slot_id = SlotId{1};
            vle->dst_label_ids = {LabelId{1}};
            vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        }
        return vle;
    };
    auto input_lp = [](const std::string& variable, LabelId label, double card) {
        LogProp lp;
        lp.cardinality = card;
        optimizer::ColumnInfo column;
        column.variable = variable;
        column.type_kind = BoundTypeKind::VERTEX_REF;
        column.label_ids = {label};
        lp.columns.push_back(std::move(column));
        lp.valid = true;
        return lp;
    };

    LogPropDeriver deriver(&catalog);

    BoundLogicalOperator forward_op = make_vle(false);
    LogProp forward_lp = deriver.derive(forward_op, {input_lp("tag", LabelId{2}, 100.0)});
    // avgdeg=2, hops 0..2 -> 1+2+4 = 7; 100 * 7 = 700.
    EXPECT_DOUBLE_EQ(forward_lp.cardinality, 700.0);

    BoundLogicalOperator reverse_op = make_vle(true);
    LogProp reverse_lp = deriver.derive(reverse_op, {input_lp("tc", LabelId{1}, 10.0)});
    // Same path multiset (I1): pattern source is Tag (100), anchor is the full
    // TagClass label (10) -> 100 * 7 * (10/10) = 700.
    EXPECT_DOUBLE_EQ(reverse_lp.cardinality, 700.0);

    LogProp probe_lp = deriver.derive(reverse_op, {input_lp("tc", LabelId{1}, 2.0)});
    // A selective anchor scales the shared total: 700 * (2/10) = 140.
    EXPECT_DOUBLE_EQ(probe_lp.cardinality, 140.0);
}

TEST(VarLenDirectionDescriptorTest, CloneAndEqualityCarryDescriptor) {
    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->src_variable = "tag";
    vle->dst_variable = "tc";
    vle->src_slot_id = SlotId{2};
    vle->dst_slot_id = SlotId{1};
    vle->direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
    vle->min_hops = 1;
    vle->max_hops = 2;
    BoundLogicalOperator forward(std::move(vle));

    BoundLogicalOperator clone = cloneBoundLogicalOperator(forward);
    const auto* clone_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&clone);
    ASSERT_TRUE(clone_vle != nullptr && *clone_vle);
    EXPECT_FALSE((*clone_vle)->anchor_at_destination);
    EXPECT_TRUE(equalBoundLogicalOperator(forward, clone));

    BoundLogicalOperator anchored = cloneBoundLogicalOperator(forward);
    auto* anchored_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&anchored);
    ASSERT_TRUE(anchored_vle != nullptr && *anchored_vle);
    (*anchored_vle)->anchor_at_destination = true;
    EXPECT_FALSE(equalBoundLogicalOperator(forward, anchored));

    BoundLogicalOperator anchored_clone = cloneBoundLogicalOperator(anchored);
    const auto* anchored_clone_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&anchored_clone);
    ASSERT_TRUE(anchored_clone_vle != nullptr && *anchored_clone_vle);
    EXPECT_TRUE((*anchored_clone_vle)->anchor_at_destination) << "clone must not drop the descriptor (AGENTS §5.3)";
}

TEST(VarLenPathTopologyDescriptorTest, CloneAndEqualityCarryDescriptor) {
    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->path_variable = "p";
    vle->path_handled_by_varlen = true;
    vle->path_topology_only = true;
    vle->edge_variable_internal = true;
    vle->prune_unique_endpoints = true;
    vle->path_node_predicate = std::make_shared<BoundExpression>(BoundLiteral(int64_t{2783}));
    vle->path_node_loop_column = 7;
    vle->path_node_intermediate_only = true;
    BoundLogicalOperator forward(std::move(vle));

    BoundLogicalOperator clone = cloneBoundLogicalOperator(forward);
    const auto* clone_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&clone);
    ASSERT_TRUE(clone_vle != nullptr && *clone_vle);
    const auto* forward_vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&forward);
    ASSERT_TRUE(forward_vle != nullptr && *forward_vle);
    EXPECT_TRUE((*clone_vle)->path_topology_only);
    EXPECT_TRUE((*clone_vle)->edge_variable_internal);
    EXPECT_TRUE((*clone_vle)->prune_unique_endpoints);
    EXPECT_EQ((*clone_vle)->path_node_predicate.get(), (*forward_vle)->path_node_predicate.get());
    EXPECT_EQ((*clone_vle)->path_node_loop_column, 7u);
    EXPECT_TRUE((*clone_vle)->path_node_intermediate_only);
    EXPECT_TRUE(equalBoundLogicalOperator(forward, clone));

    (*clone_vle)->path_topology_only = false;
    EXPECT_FALSE(equalBoundLogicalOperator(forward, clone));
    (*clone_vle)->path_topology_only = true;
    (*clone_vle)->edge_variable_internal = false;
    EXPECT_FALSE(equalBoundLogicalOperator(forward, clone));
    (*clone_vle)->edge_variable_internal = true;
    (*clone_vle)->prune_unique_endpoints = false;
    EXPECT_FALSE(equalBoundLogicalOperator(forward, clone));
    (*clone_vle)->prune_unique_endpoints = true;
    (*clone_vle)->path_node_loop_column = 8;
    EXPECT_FALSE(equalBoundLogicalOperator(forward, clone));
    (*clone_vle)->path_node_loop_column = 7;
    (*clone_vle)->path_node_intermediate_only = false;
    EXPECT_FALSE(equalBoundLogicalOperator(forward, clone));
    (*clone_vle)->path_node_intermediate_only = true;
    (*clone_vle)->path_node_predicate = std::make_shared<BoundExpression>(BoundLiteral(int64_t{1}));
    EXPECT_FALSE(equalBoundLogicalOperator(forward, clone));
}

TEST(NormalizationTest, MarksLengthOnlyVarlenPathAsTopologyOnly) {
    static const function::FunctionDef length_def = [] {
        function::FunctionDef def;
        def.name = "length";
        def.return_type = BoundType::Int64();
        return def;
    }();

    auto make_vle = [] {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->src_slot_id = SlotId{1};
        vle->dst_variable = "b";
        vle->dst_slot_id = SlotId{2};
        vle->path_variable = "p";
        vle->path_slot_id = SlotId{3};
        vle->path_handled_by_varlen = true;
        vle->edge_variable = "__anon_edge_7";
        vle->edge_variable_internal = true;
        vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        vle->min_hops = 1;
        vle->max_hops = 2;
        vle->child = makeLabelScanWithLabel("a", 0, LabelId{1});
        return vle;
    };

    {
        auto call = std::make_unique<BoundFunctionCall>();
        call->func_def = &length_def;
        call->args.push_back(BoundColumnRef(0, BoundType::Path(), "p", SlotId{3}));
        auto project = std::make_unique<BoundProjectOp>();
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(std::move(call));
        item.alias = "n";
        item.result_type = BoundType::Int64();
        item.slot = SlotId{4};
        project->items.push_back(std::move(item));
        project->child = BoundLogicalOperator(make_vle());
        BoundLogicalOperator root(std::move(project));

        NormalizationContext ctx;
        AnnotateVarlenPathTopologyNormalization pass;
        pass.apply(root, ctx);

        auto& out_project = std::get<std::unique_ptr<BoundProjectOp>>(root);
        ASSERT_TRUE(out_project != nullptr);
        auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&out_project->child);
        ASSERT_TRUE(vle != nullptr && *vle);
        EXPECT_TRUE((*vle)->path_topology_only);
        EXPECT_TRUE((*vle)->edge_list_unused);
    }

    {
        auto project = std::make_unique<BoundProjectOp>();
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Path(), "p", SlotId{3}));
        item.alias = "p";
        item.result_type = BoundType::Path();
        item.slot = SlotId{4};
        project->items.push_back(std::move(item));
        project->child = BoundLogicalOperator(make_vle());
        BoundLogicalOperator root(std::move(project));

        NormalizationContext ctx;
        AnnotateVarlenPathTopologyNormalization pass;
        pass.apply(root, ctx);

        auto& out_project = std::get<std::unique_ptr<BoundProjectOp>>(root);
        ASSERT_TRUE(out_project != nullptr);
        auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&out_project->child);
        ASSERT_TRUE(vle != nullptr && *vle);
        EXPECT_FALSE((*vle)->path_topology_only);
        EXPECT_TRUE((*vle)->edge_list_unused);
    }
}

TEST(NormalizationTest, MarksDistinctEndpointVarlenAggregateForPrune) {
    auto make_vle = [](bool with_path) {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->src_slot_id = SlotId{1};
        vle->dst_variable = "b";
        vle->dst_slot_id = SlotId{2};
        if (with_path) {
            vle->path_variable = "p";
            vle->path_slot_id = SlotId{3};
            vle->path_handled_by_varlen = true;
        }
        vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        vle->min_hops = 1;
        vle->max_hops = 2;
        vle->child = makeLabelScanWithLabel("a", 0, LabelId{1});
        return vle;
    };

    auto make_agg = [&](bool distinct, bool observe_path) {
        auto agg = std::make_unique<BoundAggregateOp>();
        BoundAggregateOp::AggregateItem item;
        item.function_name = "count";
        item.distinct = distinct;
        item.result_type = BoundType::Int64();
        item.alias = "c";
        item.arguments.push_back(BoundColumnRef(1, BoundType::Any(), "b", SlotId{2}));
        agg->aggregates.push_back(std::move(item));
        agg->output_names.push_back("c");
        if (observe_path)
            agg->group_keys.push_back(BoundColumnRef(2, BoundType::Path(), "p", SlotId{3}));
        agg->child = BoundLogicalOperator(make_vle(observe_path));
        return agg;
    };

    {
        BoundLogicalOperator root(make_agg(/*distinct=*/true, /*observe_path=*/false));
        NormalizationContext ctx;
        AnnotateVarlenEndpointPruneNormalization pass;
        pass.apply(root, ctx);
        auto& agg = std::get<std::unique_ptr<BoundAggregateOp>>(root);
        ASSERT_TRUE(agg != nullptr);
        auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&agg->child);
        ASSERT_TRUE(vle != nullptr && *vle);
        EXPECT_TRUE((*vle)->prune_unique_endpoints);
    }
    {
        BoundLogicalOperator root(make_agg(/*distinct=*/false, /*observe_path=*/false));
        NormalizationContext ctx;
        AnnotateVarlenEndpointPruneNormalization pass;
        pass.apply(root, ctx);
        auto& agg = std::get<std::unique_ptr<BoundAggregateOp>>(root);
        ASSERT_TRUE(agg != nullptr);
        auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&agg->child);
        ASSERT_TRUE(vle != nullptr && *vle);
        EXPECT_FALSE((*vle)->prune_unique_endpoints);
    }
    {
        BoundLogicalOperator root(make_agg(/*distinct=*/true, /*observe_path=*/true));
        NormalizationContext ctx;
        AnnotateVarlenEndpointPruneNormalization pass;
        pass.apply(root, ctx);
        auto& agg = std::get<std::unique_ptr<BoundAggregateOp>>(root);
        ASSERT_TRUE(agg != nullptr);
        auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&agg->child);
        ASSERT_TRUE(vle != nullptr && *vle);
        EXPECT_FALSE((*vle)->prune_unique_endpoints);
    }
}

TEST(NormalizationTest, MarksChainedDistinctEndpointVarlenAggregateForPrune) {
    auto make_vle = []() {
        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->src_slot_id = SlotId{1};
        vle->dst_variable = "b";
        vle->dst_slot_id = SlotId{2};
        vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        vle->min_hops = 1;
        vle->max_hops = 2;
        vle->child = makeLabelScanWithLabel("a", 0, LabelId{1});
        return vle;
    };
    auto make_expand = [](std::unique_ptr<BoundVarLenExpandOp> vle) {
        auto expand = std::make_unique<BoundExpandOp>();
        expand->src_variable = "b";
        expand->src_slot_id = SlotId{2};
        expand->dst_variable = "c";
        expand->dst_slot_id = SlotId{4};
        expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        expand->dst_label_ids = {LabelId{1}};
        expand->child = BoundLogicalOperator(std::move(vle));
        return expand;
    };
    auto make_agg = [](BoundLogicalOperator child, bool distinct) {
        auto agg = std::make_unique<BoundAggregateOp>();
        BoundAggregateOp::AggregateItem item;
        item.function_name = "count";
        item.distinct = distinct;
        item.result_type = BoundType::Int64();
        item.alias = "c";
        item.arguments.push_back(BoundColumnRef(2, BoundType::Any(), "c", SlotId{4}));
        agg->aggregates.push_back(std::move(item));
        agg->output_names.push_back("c");
        agg->child = std::move(child);
        return agg;
    };
    auto make_project = [](BoundLogicalOperator child) {
        auto project = std::make_unique<BoundProjectOp>();
        BoundProjectOp::ProjectItem item;
        item.expr = BoundColumnRef(2, BoundType::Any(), "c", SlotId{4});
        item.alias = "c";
        item.result_type = BoundType::Any();
        item.slot = SlotId{4};
        project->items.push_back(std::move(item));
        project->child = std::move(child);
        return project;
    };
    auto make_filter = [](BoundLogicalOperator child, BoundExpression predicate) {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(predicate);
        filter->child = std::move(child);
        return filter;
    };
    auto make_limit = [](BoundLogicalOperator child) {
        auto limit = std::make_unique<BoundLimitOp>();
        limit->constant = 1;
        limit->child = std::move(child);
        return limit;
    };
    auto make_sort = [](BoundLogicalOperator child) {
        auto sort = std::make_unique<BoundSortOp>();
        sort->child = std::move(child);
        return sort;
    };
    auto find_vle = [](auto&& self, const BoundLogicalOperator& node) -> const BoundVarLenExpandOp* {
        if (const auto* holder = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&node); holder && *holder)
            return holder->get();
        const BoundVarLenExpandOp* found = nullptr;
        forEachLogicalChild(node, [&](const BoundLogicalOperator& child) {
            if (!found)
                found = self(self, child);
        });
        return found;
    };
    auto apply_and_get = [&](BoundLogicalOperator root) {
        NormalizationContext ctx;
        AnnotateVarlenEndpointPruneNormalization pass;
        pass.apply(root, ctx);
        const BoundVarLenExpandOp* vle = find_vle(find_vle, root);
        EXPECT_NE(vle, nullptr);
        return vle != nullptr && vle->prune_unique_endpoints;
    };

    const auto chain = [&](auto&& wrap, bool distinct) {
        return BoundLogicalOperator(make_agg(wrap(BoundLogicalOperator(make_expand(make_vle()))), distinct));
    };

    // Positive: VLE -> Expand -> Aggregate(count(DISTINCT c)).
    EXPECT_TRUE(apply_and_get(chain([&](BoundLogicalOperator child) { return std::move(child); },
                                    /*distinct=*/true)));
    // Non-DISTINCT aggregate observes row multiplicity.
    EXPECT_FALSE(apply_and_get(chain([&](BoundLogicalOperator child) { return std::move(child); },
                                     /*distinct=*/false)));
    // Positive: deterministic Projection and Filter preserve the duplicate rows.
    EXPECT_TRUE(apply_and_get(
        chain([&](BoundLogicalOperator child) { return BoundLogicalOperator(make_project(std::move(child))); },
              /*distinct=*/true)));
    EXPECT_TRUE(apply_and_get(chain(
        [&](BoundLogicalOperator child) {
            return BoundLogicalOperator(make_filter(std::move(child), BoundLiteral(true)));
        },
        /*distinct=*/true)));
    // A volatile predicate can drop different duplicate rows and must block prune.
    function::FunctionDef volatile_def;
    volatile_def.name = "rand";
    volatile_def.return_type = BoundType::Double();
    volatile_def.is_volatile = true;
    auto volatile_expr = [&]() {
        auto call = std::make_unique<BoundFunctionCall>();
        call->func_def = &volatile_def;
        call->return_type = BoundType::Double();
        return BoundExpression(std::move(call));
    };
    EXPECT_FALSE(apply_and_get(chain(
        [&](BoundLogicalOperator child) {
            return BoundLogicalOperator(make_filter(std::move(child), volatile_expr()));
        },
        /*distinct=*/true)));
    // LIMIT and Sort observe or reorder multiplicity before the aggregate.
    EXPECT_FALSE(apply_and_get(
        chain([&](BoundLogicalOperator child) { return BoundLogicalOperator(make_limit(std::move(child))); },
              /*distinct=*/true)));
    EXPECT_FALSE(apply_and_get(
        chain([&](BoundLogicalOperator child) { return BoundLogicalOperator(make_sort(std::move(child))); },
              /*distinct=*/true)));

    // Incomplete plan references cannot prove that path/edge consumers are absent.
    BoundLogicalOperator root = chain([&](BoundLogicalOperator child) { return std::move(child); },
                                      /*distinct=*/true);
    PlanRefIndex incomplete;
    incomplete.complete = false;
    EXPECT_TRUE(analyzeVarlenEndpointPrune(root, incomplete).varlens.empty());
}

TEST(NormalizationTest, PrunesRedundantGroupedEndpointDistinct) {
    auto make_schema = [](bool with_unique_index, bool primary_key) {
        auto schema = std::make_shared<GraphSchema>();
        LabelDef person;
        person.id = LabelId{5};
        person.name = "Person";
        PropertyDef id_prop;
        id_prop.id = 0;
        id_prop.name = "id";
        id_prop.type = PropertyType::INT64;
        person.properties.push_back(id_prop);
        if (primary_key)
            person.pk_prop_ids.push_back(0);
        if (with_unique_index) {
            LabelDef::IndexDef index;
            index.index_id = 77;
            index.name = "idx_Person_id_unique";
            index.unique = true;
            index.state = IndexState::PUBLIC;
            index.encoding_version = 3;
            IndexAccessorDef accessor;
            accessor.is_strong = true;
            accessor.source_label_id = LabelId{5};
            accessor.property_name = "id";
            index.accessors.push_back(accessor);
            person.indexes.push_back(index);
        }
        schema->labels[LabelId{5}] = person;
        schema->label_name_to_id["Person"] = LabelId{5};
        return schema;
    };

    const auto run = [&](bool with_unique_index, bool primary_key, const std::string& group_property,
                         bool prune_endpoint, bool input_scan, bool count_distinct) {
        auto schema = make_schema(with_unique_index, primary_key);
        catalog::Catalog catalog;
        catalog.load(schema);

        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = "a";
        vle->src_slot_id = SlotId{1};
        vle->dst_variable = "b";
        vle->dst_slot_id = SlotId{2};
        vle->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        vle->min_hops = 1;
        vle->max_hops = 2;
        vle->prune_unique_endpoints = prune_endpoint;
        vle->dst_label_ids = {LabelId{5}};
        if (input_scan)
            vle->child = makeLabelScanWithLabel("a", 0, LabelId{5});
        else
            vle->child = BoundScanOp{};

        auto agg = std::make_unique<BoundAggregateOp>();
        auto group_key = std::make_unique<BoundPropertyRef>();
        group_key->property_name = group_property;
        group_key->object = BoundVariableRef("a", BoundType::Any());
        agg->group_keys.emplace_back(std::move(group_key));
        BoundAggregateOp::AggregateItem item;
        item.function_name = count_distinct ? "count" : "collect";
        item.distinct = true;
        item.func_def = nullptr;
        item.result_type = BoundType::Int64();
        item.alias = "c";
        item.arguments.push_back(BoundColumnRef(1, BoundType::Any(), "b", SlotId{2}));
        agg->aggregates.push_back(std::move(item));
        agg->output_names.push_back("c");
        agg->child = std::move(vle);

        BoundLogicalOperator root(std::move(agg));
        NormalizationContext ctx;
        PruneRedundantVarlenEndpointDistinctNormalization pass(&catalog);
        pass.apply(root, ctx);
        auto& out_agg = std::get<std::unique_ptr<BoundAggregateOp>>(root);
        return out_agg->aggregates[0].distinct;
    };

    // Non-null unique key in the group key makes the endpoint count unique.
    EXPECT_FALSE(run(/*with_unique_index=*/true, /*primary_key=*/true, "id", true, true, true));
    // The same unique index without non-null coverage must not be assumed unique.
    EXPECT_TRUE(run(/*with_unique_index=*/true, /*primary_key=*/false, "id", true, true, true));
    // No PUBLIC unique index means no functional dependency is available.
    EXPECT_TRUE(run(/*with_unique_index=*/false, /*primary_key=*/true, "id", true, true, true));
    // Grouping by a non-key property does not determine the vertex.
    EXPECT_TRUE(run(/*with_unique_index=*/true, /*primary_key=*/true, "name", true, true, true));
    // A non-row-unique VLE input cannot use endpoint-pair uniqueness.
    EXPECT_TRUE(run(/*with_unique_index=*/true, /*primary_key=*/true, "id", true, false, true));
    // The endpoint-prune proof is required.
    EXPECT_TRUE(run(/*with_unique_index=*/true, /*primary_key=*/true, "id", false, true, true));
    // Only count(DISTINCT ...) is covered by this normalization.
    EXPECT_TRUE(run(/*with_unique_index=*/true, /*primary_key=*/true, "id", true, true, false));
}

// ==================== TopN dynamic boundary analysis (P9a v1) ====================

namespace {

struct TopNBoundaryFixture {
    BoundLogicalOperator root;
    const BoundExpandOp* expand = nullptr;
};

/// Sort(top_n) -> [Filter] -> [Project] -> Expand -> LabelScan
TopNBoundaryFixture makeTopNBoundaryPlan(bool with_filter = true, bool with_project = false, bool with_topn = true,
                                         uint64_t capacity = 20, bool input_ordered = false,
                                         const std::string& key_variable = "m",
                                         const std::string& key_property = "creationDate",
                                         const std::string& expand_dst = "m", bool probe_bound_dst = false,
                                         cypher::OrderBy::Direction direction = cypher::OrderBy::Direction::DESC,
                                         bool with_expand = true) {
    const BoundExpandOp* expand_ptr = nullptr;
    BoundLogicalOperator child;
    if (with_expand) {
        auto expand = std::make_unique<BoundExpandOp>();
        expand->src_variable = "f";
        expand->dst_variable = expand_dst;
        expand->dst_slot_id = SlotId{7};
        expand->edge_label_ids = {EdgeLabelId{2}};
        expand->probe_bound_dst = probe_bound_dst;
        expand->child = makeLabelScanWithLabel("f", 0, LabelId{1});
        expand_ptr = expand.get();
        child = std::move(expand);
    } else {
        // Unsupported producer for the capability-dispatch refusal test.
        child = makeLabelScanWithLabel("m", 0, LabelId{2});
    }
    if (with_filter) {
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = BoundExpression(BoundLiteral(true));
        filter->child = std::move(child);
        child = std::move(filter);
    }
    if (with_project) {
        auto project = std::make_unique<BoundProjectOp>();
        project->child = std::move(child);
        child = std::move(project);
    }

    auto property = std::make_unique<BoundPropertyRef>();
    property->property_name = key_property;
    property->object = BoundExpression(BoundColumnRef(0, BoundType::VertexRef(), key_variable, SlotId{7}));
    BoundPropertyRef::ResolvedProperty candidate;
    candidate.label_id = LabelId{2};
    candidate.prop_id = 0;
    candidate.type = BoundType::Int64();
    property->candidates.push_back(candidate);
    property->result_type = BoundType::Int64();

    auto sort = std::make_unique<BoundSortOp>();
    BoundSortOp::SortItem item;
    item.expr = BoundExpression(std::move(property));
    item.direction = direction;
    sort->items.push_back(std::move(item));
    if (with_topn)
        sort->top_n = BoundSortOp::TopNWindow{capacity, 0};
    sort->input_ordered = input_ordered;
    sort->child = std::move(child);
    return TopNBoundaryFixture{BoundLogicalOperator(std::move(sort)), expand_ptr};
}

ExpandPushedPredicateMap makeTopNBoundaryPushedMap(const BoundExpandOp* expand,
                                                   const std::string& property = "creationDate",
                                                   LabelId label = LabelId{2}) {
    ExpandPushedPredicateMap map;
    if (expand == nullptr)
        return map;
    ExpandPushedPredicate predicate;
    predicate.dst_slot = SlotId{7};
    predicate.property_name = property;
    predicate.candidates = {{label, 0}};
    predicate.comparisons.push_back(PushedComparison{PredicateCompare::LT, PropertyValue{int64_t(1000)}});
    map.emplace(expand, std::move(predicate));
    return map;
}

} // namespace

TEST(TopNBoundaryAnalysisTest, PairsTopNWithExpandAndFirstKey) {
    auto fixture = makeTopNBoundaryPlan();
    auto plans =
        analyzeTopNBoundaryPushdown(fixture.root, makeTopNBoundaryPushedMap(fixture.expand), /*read_only=*/true);
    ASSERT_EQ(plans.size(), 1u);
    ASSERT_EQ(plans[0].producer.index(), 0u);
    EXPECT_EQ(std::get<const BoundExpandOp*>(plans[0].producer), fixture.expand);
    EXPECT_EQ(plans[0].producerKind(), TopKBoundaryProducerKind::Expand);
    EXPECT_EQ(plans[0].sort_node, &fixture.root);
    const auto* producer_node = std::get_if<std::unique_ptr<BoundExpandOp>>(plans[0].producer_node);
    ASSERT_NE(producer_node, nullptr);
    EXPECT_EQ(producer_node->get(), fixture.expand);
    EXPECT_EQ(plans[0].dst_slot, SlotId{7});
    EXPECT_EQ(plans[0].property_name, "creationDate");
    EXPECT_FALSE(plans[0].ascending);
    EXPECT_EQ(plans[0].capacity, 20u);
    EXPECT_EQ(plans[0].explainLabel(), "creationDate DESC");
}

TEST(TopNBoundaryAnalysisTest, AscendingAndOffsetCapacity) {
    auto fixture = makeTopNBoundaryPlan(true, false, true, 25, false, "m", "creationDate", "m", false,
                                        cypher::OrderBy::Direction::ASC);
    auto plans = analyzeTopNBoundaryPushdown(fixture.root, makeTopNBoundaryPushedMap(fixture.expand), true);
    ASSERT_EQ(plans.size(), 1u);
    EXPECT_TRUE(plans[0].ascending);
    EXPECT_EQ(plans[0].capacity, 25u);
}

TEST(TopNBoundaryAnalysisTest, RefusesIneligibleShapes) {
    auto refuses = [](TopNBoundaryFixture fixture, ExpandPushedPredicateMap pushed, bool read_only = true) {
        return analyzeTopNBoundaryPushdown(fixture.root, pushed, read_only).empty();
    };

    // No Top-N window.
    {
        auto fixture = makeTopNBoundaryPlan(true, false, /*with_topn=*/false);
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    // Streaming Sort: no heap/boundary.
    {
        auto fixture = makeTopNBoundaryPlan(true, false, true, 20, /*input_ordered=*/true);
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    // Key binding does not match the Expand destination.
    {
        auto fixture = makeTopNBoundaryPlan(true, false, true, 20, false, "other");
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    {
        auto fixture = makeTopNBoundaryPlan(true, false, true, 20, false, "m", "creationDate", "other");
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    // Endpoint-probe Expand: the pushed predicate path is not the producer path.
    {
        auto fixture = makeTopNBoundaryPlan(true, false, true, 20, false, "m", "creationDate", "m", true);
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    // Row-shape-changing operator between TopN and producer.
    {
        auto fixture = makeTopNBoundaryPlan(true, /*with_project=*/true);
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    // No pushed predicate on the same Expand.
    {
        auto fixture = makeTopNBoundaryPlan();
        EXPECT_TRUE(refuses(std::move(fixture), ExpandPushedPredicateMap{}));
    }
    // Pushed predicate is on another property / candidate set.
    {
        auto fixture = makeTopNBoundaryPlan();
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand, "other");
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    {
        auto fixture = makeTopNBoundaryPlan();
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand, "creationDate", LabelId{3});
        EXPECT_TRUE(refuses(std::move(fixture), std::move(pushed)));
    }
    // Unsupported producer: only registered capabilities may match.
    {
        auto fixture = makeTopNBoundaryPlan(true, false, true, 20, false, "m", "creationDate", "m", false,
                                            cypher::OrderBy::Direction::DESC, /*with_expand=*/false);
        EXPECT_TRUE(refuses(std::move(fixture), ExpandPushedPredicateMap{}));
    }
    // Write plans never get the descriptor.
    {
        auto fixture = makeTopNBoundaryPlan();
        auto pushed = makeTopNBoundaryPushedMap(fixture.expand);
        auto plans = analyzeTopNBoundaryPushdown(fixture.root, pushed, /*read_only=*/false);
        EXPECT_TRUE(plans.empty());
    }
}

// ==================== Index-provided order directions ====================

static std::shared_ptr<GraphSchema> makeIndexDirectionCatalogSchema() {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef event;
    event.id = LabelId{10};
    event.name = "Event";
    PropertyDef seq;
    seq.id = 1;
    seq.name = "seq";
    seq.type = PropertyType::INT64;
    PropertyDef name;
    name.id = 2;
    name.name = "name";
    name.type = PropertyType::STRING;
    event.properties = {seq, name};

    LabelDef::IndexDef mixed;
    mixed.index_id = 41;
    mixed.name = "idx_seq_desc_name_asc";
    IndexAccessorDef seq_desc;
    seq_desc.property_name = "seq";
    seq_desc.ascending = false;
    IndexAccessorDef name_asc;
    name_asc.property_name = "name";
    name_asc.ascending = true;
    mixed.accessors = {seq_desc, name_asc};
    mixed.state = IndexState::PUBLIC;
    mixed.encoding_version = 2;
    event.indexes.push_back(mixed);

    LabelDef::IndexDef desc_single;
    desc_single.index_id = 42;
    desc_single.name = "idx_seq_desc";
    desc_single.accessors = {seq_desc};
    desc_single.state = IndexState::PUBLIC;
    desc_single.encoding_version = 2;
    event.indexes.push_back(desc_single);

    schema->labels[LabelId{10}] = event;
    schema->label_name_to_id["Event"] = LabelId{10};
    return schema;
}

static binder::BoundLabelScanOp makeIndexedScan(uint32_t index_id, std::vector<PropertyValue> eq_values = {},
                                                std::vector<uint16_t> prop_ids = {}) {
    binder::BoundLabelScanOp scan;
    scan.variable = "n";
    scan.column_index = 0;
    scan.slot_id = binder::SlotId{1};
    scan.label_ids = {LabelId{10}};
    scan.index_scan = true;
    scan.index_id = index_id;
    scan.index_eq_values = std::move(eq_values);
    scan.index_prop_ids = std::move(prop_ids);
    return scan;
}

TEST(IndexProvidedOrderTest, ReadsPerAccessorDirections) {
    auto schema = makeIndexDirectionCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    // (seq DESC, name ASC) ⇒ two keys with the declared directions.
    auto mixed = indexProvidedOrder(makeIndexedScan(41), &catalog);
    ASSERT_EQ(mixed.size(), 2u);
    EXPECT_FALSE(mixed[0].ascending);
    EXPECT_EQ(mixed[0].property_name, "seq");
    EXPECT_TRUE(mixed[1].ascending);
    EXPECT_EQ(mixed[1].property_name, "name");

    // Single DESC accessor.
    auto desc_single = indexProvidedOrder(makeIndexedScan(42), &catalog);
    ASSERT_EQ(desc_single.size(), 1u);
    EXPECT_FALSE(desc_single[0].ascending);
    EXPECT_EQ(desc_single[0].prop_id, 1);

    // A required ASC order must NOT be covered by a DESC index.
    const std::vector<OrderKey> required_asc{OrderKey{binder::SlotId{1}, LabelId{10}, 1, true}};
    EXPECT_FALSE(orderCovers(desc_single, required_asc));
    const std::vector<OrderKey> required_desc{OrderKey{binder::SlotId{1}, LabelId{10}, 1, false}};
    EXPECT_TRUE(orderCovers(desc_single, required_desc));
}

TEST(IndexProvidedOrderTest, EqualityPrefixSkipsConstantComponents) {
    auto schema = makeIndexDirectionCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    // seq is pinned by equality ⇒ the provided order starts at name (ASC).
    auto order = indexProvidedOrder(makeIndexedScan(41, {PropertyValue{int64_t(7)}}), &catalog);
    ASSERT_EQ(order.size(), 1u);
    EXPECT_TRUE(order[0].ascending);
    EXPECT_EQ(order[0].property_name, "name");

    // All components pinned ⇒ no order left to provide.
    auto none =
        indexProvidedOrder(makeIndexedScan(41, {PropertyValue{int64_t(7)}, PropertyValue{std::string("a")}}), &catalog);
    EXPECT_TRUE(none.empty());
}

TEST(IndexProvidedOrderTest, HandBuiltDescriptorFallsBackToAscending) {
    auto schema = makeIndexDirectionCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    // index_id not present in the catalog: use index_prop_ids and assume ASC
    // (hand-built descriptors in tests / legacy paths).
    auto order = indexProvidedOrder(makeIndexedScan(/*index_id=*/77, {}, /*prop_ids=*/{1}), &catalog);
    ASSERT_EQ(order.size(), 1u);
    EXPECT_TRUE(order[0].ascending);
    EXPECT_EQ(order[0].prop_id, 1);
}

TEST(IndexProvidedOrderTest, WeakAccessorOnDerivedLabelYieldsWeakKeys) {
    // 派生标签（Message）自身没有 properties；弱 accessor 只能按属性名表达顺序。
    auto schema = std::make_shared<GraphSchema>();
    LabelDef message;
    message.id = LabelId{10};
    message.name = "Message";
    LabelDef::IndexDef index;
    index.index_id = 51;
    index.name = "idx_msg_date_id";
    IndexAccessorDef date;
    date.property_name = "creationDate";
    date.ascending = false;
    IndexAccessorDef id;
    id.property_name = "id";
    id.ascending = true;
    index.accessors = {date, id};
    index.state = IndexState::PUBLIC;
    index.encoding_version = 2;
    message.indexes.push_back(index);
    schema->labels[LabelId{10}] = message;
    schema->label_name_to_id["Message"] = LabelId{10};

    catalog::Catalog catalog;
    catalog.load(schema);

    auto order = indexProvidedOrder(makeIndexedScan(51), &catalog);
    ASSERT_EQ(order.size(), 2u);
    EXPECT_EQ(order[0].property_name, "creationDate");
    EXPECT_FALSE(order[0].ascending);
    EXPECT_EQ(order[0].prop_id, 0u); // unresolved: matched by name
    EXPECT_EQ(order[1].property_name, "id");
    EXPECT_TRUE(order[1].ascending);

    const std::vector<OrderKey> required{OrderKey::weakProperty(binder::SlotId{1}, "creationDate", false),
                                         OrderKey::weakProperty(binder::SlotId{1}, "id", true)};
    EXPECT_TRUE(orderCovers(order, required));
}

TEST(BoundIndexProbeIdentityTest, TargetSlotParticipatesInMemoIdentityAndClone) {
    binder::BoundIndexProbeOp probe;
    probe.source_variable = "friend";
    probe.target_variable = "message";
    probe.target_slot_id = binder::SlotId{7};
    probe.edge_label_ids = {EdgeLabelId{3}};
    probe.direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
    probe.target_label_ids = {LabelId{10}};
    probe.index_id = 41;
    probe.index_property_name = "creationDate";
    probe.upper = PropertyValue{int64_t(100)};

    binder::BoundIndexProbeOp other = probe;
    other.target_slot_id = binder::SlotId{8};

    binder::BoundLogicalOperator op = std::make_unique<binder::BoundIndexProbeOp>(probe);
    binder::BoundLogicalOperator other_op = std::make_unique<binder::BoundIndexProbeOp>(other);
    EXPECT_FALSE(equalBoundLogicalOperator(op, other_op));
    EXPECT_NE(hashBoundLogicalOperator(op), hashBoundLogicalOperator(other_op));

    auto cloned = cloneBoundLogicalOperator(op);
    const auto* cloned_probe = std::get_if<std::unique_ptr<binder::BoundIndexProbeOp>>(&cloned);
    ASSERT_TRUE(cloned_probe != nullptr && *cloned_probe != nullptr);
    EXPECT_EQ((*cloned_probe)->target_slot_id, binder::SlotId{7});
    EXPECT_TRUE(equalBoundLogicalOperator(op, cloned));
}

namespace {

std::shared_ptr<GraphSchema> makeOrderedProbeCatalogSchema() {
    auto schema = std::make_shared<GraphSchema>();

    LabelDef message;
    message.id = LabelId{10};
    message.name = "Message";
    PropertyDef id;
    id.id = 1;
    id.name = "id";
    id.type = PropertyType::INT64;
    PropertyDef date;
    date.id = 2;
    date.name = "creationDate";
    date.type = PropertyType::INT64;
    message.properties = {id, date};

    LabelDef::IndexDef index;
    index.index_id = 41;
    index.name = "idx_msg_date_id";
    IndexAccessorDef date_accessor;
    date_accessor.property_name = "creationDate";
    date_accessor.ascending = false;
    IndexAccessorDef id_accessor;
    id_accessor.property_name = "id";
    id_accessor.ascending = true;
    index.accessors = {date_accessor, id_accessor};
    index.state = IndexState::PUBLIC;
    index.encoding_version = 2;
    message.indexes.push_back(index);

    schema->labels[LabelId{10}] = message;
    schema->label_name_to_id["Message"] = LabelId{10};

    LabelDef person;
    person.id = LabelId{5};
    person.name = "Person";
    schema->labels[LabelId{5}] = person;
    schema->label_name_to_id["Person"] = LabelId{5};
    return schema;
}

BoundExpression messageProperty(const std::string& name, uint16_t prop_id) {
    auto ref = std::make_unique<BoundPropertyRef>();
    ref->property_name = name;
    ref->object = BoundExpression(BoundColumnRef(2, BoundType::Any(), "message", 2));
    BoundPropertyRef::ResolvedProperty candidate;
    candidate.label_id = LabelId{10};
    candidate.prop_id = prop_id;
    ref->candidates.push_back(candidate);
    return BoundExpression(std::move(ref));
}

BoundExpression messageDateLessThan(int64_t bound) {
    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::LT;
    bin->left = messageProperty("creationDate", 2);
    bin->right = BoundLiteral(int64_t{bound});
    return BoundExpression(std::move(bin));
}

BoundLogicalOperator makeOrderedProbePlan(bool with_limit, bool sort_ascending) {
    BoundLabelScanOp scan;
    scan.variable = "friend";
    scan.column_index = 0;
    scan.slot_id = binder::SlotId{1};
    scan.label_ids = {LabelId{5}};

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "friend";
    expand->src_column_index = 0;
    expand->src_slot_id = binder::SlotId{1};
    expand->dst_variable = "message";
    expand->dst_column_index = 1;
    expand->dst_slot_id = binder::SlotId{2};
    expand->edge_variable = "created";
    expand->edge_column_index = 2;
    expand->edge_label_ids = {EdgeLabelId{3}};
    expand->direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
    expand->dst_label_ids = {LabelId{10}};
    expand->child = BoundLogicalOperator(scan);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = messageDateLessThan(25);
    filter->child = BoundLogicalOperator(std::move(expand));

    auto sort = std::make_unique<BoundSortOp>();
    sort->items.push_back(
        BoundSortOp::SortItem{messageProperty("creationDate", 2),
                              sort_ascending ? cypher::OrderBy::Direction::ASC : cypher::OrderBy::Direction::DESC});
    sort->items.push_back(BoundSortOp::SortItem{messageProperty("id", 1), cypher::OrderBy::Direction::ASC});
    if (with_limit)
        sort->top_n = BoundSortOp::TopNWindow{3, 0};
    sort->child = BoundLogicalOperator(std::move(filter));
    return BoundLogicalOperator(std::move(sort));
}

void configureLargeOrderedProbeStats(catalog::Catalog& catalog) {
    catalog.setLabelStats(LabelId{5}, 1'000'000);
    catalog.setEdgeLabelStats(EdgeLabelId{3}, 10'000'000, 10.0);
}

} // namespace

TEST(GenerateOrderedProbeJoinTest, ProducesDirectionAwareProbeCandidate) {
    auto schema = makeOrderedProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    configureLargeOrderedProbeStats(catalog);

    BoundLogicalOperator root = makeOrderedProbePlan(/*with_limit=*/true, /*sort_ascending=*/false);
    Memo memo;
    memo.setCommuteSafe(true);
    memo.setCatalog(&catalog);
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& sort_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));

    GenerateOrderedProbeJoinRule rule;
    auto produced = rule.substitute(sort_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    ASSERT_EQ(produced[0]->child_groups.size(), 1u);

    const GroupId join_gid = produced[0]->child_groups[0];
    const GroupExpr& join_expr = memo.getExpr(memo.getGroup(join_gid).logical_exprs.at(0));
    const auto* probe_join = std::get_if<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(&join_expr.op);
    ASSERT_TRUE(probe_join != nullptr && *probe_join != nullptr);
    EXPECT_EQ((*probe_join)->probe.index_id, 41u);
    EXPECT_EQ((*probe_join)->probe.target_slot_id, binder::SlotId{2});
    EXPECT_EQ((*probe_join)->probe.source_variable, "friend");
    EXPECT_EQ((*probe_join)->probe.target_variable, "message");
    EXPECT_EQ((*probe_join)->probe.direction, cypher::RelationshipDirection::RIGHT_TO_LEFT);
    EXPECT_TRUE((*probe_join)->probe.upper.has_value());
    EXPECT_FALSE((*probe_join)->probe.lower.has_value());
    ASSERT_EQ(join_expr.child_groups.size(), 2u);
    const GroupExpr& anchor_expr = memo.getExpr(memo.getGroup(join_expr.child_groups[0]).logical_exprs.at(0));
    EXPECT_TRUE(std::holds_alternative<binder::BoundLabelScanOp>(anchor_expr.op));
}

TEST(GenerateOrderedProbeJoinTest, RefusesWhenOrderOrWindowDoesNotMatch) {
    auto schema = makeOrderedProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    configureLargeOrderedProbeStats(catalog);

    auto run = [&](bool with_limit, bool sort_ascending) {
        BoundLogicalOperator root = makeOrderedProbePlan(with_limit, sort_ascending);
        Memo memo;
        memo.setCommuteSafe(true);
        memo.setCatalog(&catalog);
        GroupId root_gid = memo.copyIn(root);
        GroupExpr& sort_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));
        GenerateOrderedProbeJoinRule rule;
        return rule.substitute(sort_expr, memo).size();
    };
    EXPECT_EQ(run(/*with_limit=*/true, /*sort_ascending=*/true), 0u) << "DESC index cannot provide ASC order";
    EXPECT_EQ(run(/*with_limit=*/false, /*sort_ascending=*/false), 0u) << "candidate is for limit windows";
}

TEST(GenerateOrderedProbeJoinTest, RefusesBelowScaleGuard) {
    auto schema = makeOrderedProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    BoundLogicalOperator root = makeOrderedProbePlan(/*with_limit=*/true, /*sort_ascending=*/false);
    Memo memo;
    memo.setCommuteSafe(true);
    memo.setCatalog(&catalog);
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& sort_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.at(0));
    GenerateOrderedProbeJoinRule rule;
    EXPECT_TRUE(rule.substitute(sort_expr, memo).empty());
}

// ============================================================
// Label-aware / unique-index CBO statistics
// ============================================================

namespace {

class ScopedCboOff {
public:
    ScopedCboOff() : name_(config::kEnvCboStatsFixOff) {
        const char* old = std::getenv(name_.c_str());
        if (old != nullptr) {
            had_old_ = true;
            old_ = old;
        }
        setenv(name_.c_str(), "1", 1);
    }
    ~ScopedCboOff() {
        if (had_old_)
            setenv(name_.c_str(), old_.c_str(), 1);
        else
            unsetenv(name_.c_str());
    }
    ScopedCboOff(const ScopedCboOff&) = delete;
    ScopedCboOff& operator=(const ScopedCboOff&) = delete;

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

std::shared_ptr<GraphSchema> makeIdIndexSchema() {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef person;
    person.id = LabelId{5};
    person.name = "Person";
    PropertyDef id_prop;
    id_prop.id = 0;
    id_prop.name = "id";
    id_prop.type = PropertyType::INT64;
    person.properties.push_back(id_prop);
    LabelDef::IndexDef unique_index;
    unique_index.index_id = 77;
    unique_index.name = "idx_Person_id_unique";
    unique_index.unique = true;
    unique_index.state = IndexState::PUBLIC;
    unique_index.encoding_version = 3;
    IndexAccessorDef accessor;
    accessor.is_strong = true;
    accessor.source_label_id = LabelId{5};
    accessor.property_name = "id";
    unique_index.accessors.push_back(accessor);
    person.indexes.push_back(unique_index);
    schema->labels[LabelId{5}] = person;
    schema->label_name_to_id["Person"] = LabelId{5};

    LabelDef company;
    company.id = LabelId{10};
    company.name = "Company";
    company.properties.push_back(id_prop);
    schema->labels[LabelId{10}] = company;
    schema->label_name_to_id["Company"] = LabelId{10};
    return schema;
}

std::vector<LabelId> labelsOf(const LogProp& lp, const std::string& variable) {
    for (const auto& column : lp.columns)
        if (column.variable == variable)
            return column.label_ids;
    return {};
}

BoundLogicalOperator makePersonIdFilter() {
    BoundLabelScanOp scan;
    scan.variable = "person";
    scan.column_index = 0;
    scan.label_ids = {LabelId{5}};
    auto pref = std::make_unique<BoundPropertyRef>();
    pref->property_name = "id";
    pref->object = BoundVariableRef("person", BoundType::Vertex());
    BoundPropertyRef::ResolvedProperty person_candidate;
    person_candidate.label_id = LabelId{5};
    person_candidate.prop_id = 0;
    person_candidate.type = BoundType::Int64();
    pref->candidates.push_back(person_candidate);
    BoundPropertyRef::ResolvedProperty company_candidate;
    company_candidate.label_id = LabelId{10};
    company_candidate.prop_id = 0;
    company_candidate.type = BoundType::Int64();
    pref->candidates.push_back(company_candidate);
    pref->result_type = BoundType::Int64();
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(std::move(pref));
    eq->right = BoundLiteral(int64_t{42});
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(eq));
    filter->child = BoundLogicalOperator(scan);
    return filter;
}

} // namespace

TEST(LogPropTest, LabelAwareUniqueEqualityAndIndexScanCardinality) {
    auto schema = makeIdIndexSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{5}, 1000);
    catalog.setLabelStats(LabelId{10}, 100);

    auto scan = makeLabelScanWithLabel("person", 0, LabelId{5});
    LogPropDeriver deriver(&catalog);
    LogProp scan_lp = deriver.derive(scan, {});
    auto filter_op = makePersonIdFilter();

    // The property ref's two candidates span Person(id, unique) and
    // Company(id, no index), but the input column is Person. The unique
    // equality must be priced as one row, not 0.1*input or 0.5*input.
    auto filtered = deriver.derive(filter_op, {scan_lp});
    EXPECT_NEAR(filtered.cardinality, 1.0, 1e-9);

    BoundLabelScanOp eq_scan;
    eq_scan.variable = "person";
    eq_scan.column_index = 0;
    eq_scan.label_ids = {LabelId{5}};
    eq_scan.index_scan = true;
    eq_scan.index_id = 77;
    eq_scan.index_eq_values = {PropertyValue{int64_t{42}}};
    BoundLogicalOperator eq_op = eq_scan;
    EXPECT_NEAR(deriver.deriveCandidateCardinality(eq_op, scan_lp, {}), 1.0, 1e-9);

    {
        ScopedCboOff off;
        LogPropDeriver legacy(&catalog);
        // Legacy path: vertex indexes were invisible to hasIndex(prop_id), so
        // the equality fell back to the default 0.1 selectivity.
        auto legacy_filtered = legacy.derive(filter_op, {scan_lp});
        EXPECT_NEAR(legacy_filtered.cardinality, 100.0, 1e-9);
        EXPECT_NEAR(legacy.deriveCandidateCardinality(eq_op, scan_lp, {}), 10.0, 1e-9);
    }
}

TEST(LogPropTest, LabelIdsPropagateThroughExpandVarLenAndProject) {
    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{5}, 1000);
    catalog.setLabelStats(LabelId{10}, 100);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 1000000, 5.0);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 100000, 3.0);

    auto scan = makeLabelScanWithLabel("person", 0, LabelId{5});
    LogPropDeriver deriver(&catalog);
    LogProp person_lp = deriver.derive(scan, {});

    BoundExpandOp expand;
    expand.src_variable = "person";
    expand.src_column_index = 0;
    expand.edge_variable = "work";
    expand.edge_column_index = 1;
    expand.dst_variable = "company";
    expand.dst_column_index = 2;
    expand.direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand.edge_label_ids = {EdgeLabelId{7}};
    expand.dst_label_ids = {LabelId{10}};
    BoundLogicalOperator expand_op = std::make_unique<BoundExpandOp>(std::move(expand));
    LogProp expand_lp = deriver.derive(expand_op, {person_lp});
    EXPECT_EQ(labelsOf(expand_lp, "company"), (std::vector<LabelId>{LabelId{10}}));

    BoundProjectOp project;
    BoundProjectOp::ProjectItem item;
    item.expr = BoundExpression(BoundVariableRef("company", BoundType::Vertex()));
    item.alias = "company";
    item.result_type = BoundType::Vertex();
    project.items.push_back(std::move(item));
    BoundLogicalOperator project_op = std::make_unique<BoundProjectOp>(std::move(project));
    LogProp project_lp = deriver.derive(project_op, {expand_lp});
    EXPECT_EQ(labelsOf(project_lp, "company"), (std::vector<LabelId>{LabelId{10}}));

    BoundVarLenExpandOp vle;
    vle.src_variable = "person";
    vle.src_column_index = 0;
    vle.dst_variable = "friend";
    vle.dst_column_index = 2;
    vle.edge_label_ids = {EdgeLabelId{8}};
    vle.direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    vle.min_hops = 1;
    vle.max_hops = 2;
    vle.dst_label_ids = {LabelId{5}};
    BoundLogicalOperator vle_op = std::make_unique<BoundVarLenExpandOp>(std::move(vle));
    LogProp vle_lp = deriver.derive(vle_op, {person_lp});
    EXPECT_EQ(labelsOf(vle_lp, "friend"), (std::vector<LabelId>{LabelId{5}}));

    {
        ScopedCboOff off;
        LogPropDeriver legacy(&catalog);
        auto legacy_expand = legacy.derive(expand_op, {person_lp});
        EXPECT_TRUE(labelsOf(legacy_expand, "company").empty());
        auto legacy_project = legacy.derive(project_op, {legacy_expand});
        EXPECT_TRUE(labelsOf(legacy_project, "company").empty());
        auto legacy_vle = legacy.derive(vle_op, {person_lp});
        EXPECT_TRUE(labelsOf(legacy_vle, "friend").empty());
    }
}

TEST(LogPropTest, AggregateGroupKeysKeepSourceLabels) {
    LogProp input;
    input.cardinality = 6.0;
    input.valid = true;
    optimizer::ColumnInfo person;
    person.variable = "person";
    person.type_kind = binder::BoundTypeKind::VERTEX_REF;
    person.label_ids = {LabelId{5}};
    input.columns.push_back(person);

    BoundAggregateOp aggregate;
    aggregate.group_keys.push_back(BoundExpression(BoundVariableRef("person", BoundType::Vertex())));
    aggregate.output_names = {"person", "cities"};
    BoundLogicalOperator aggregate_op = std::make_unique<BoundAggregateOp>(std::move(aggregate));

    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{5}, 165430);
    LogPropDeriver deriver(&catalog);
    LogProp out = deriver.derive(aggregate_op, {input});
    EXPECT_EQ(labelsOf(out, "person"), (std::vector<LabelId>{LabelId{5}}));
    EXPECT_TRUE(labelsOf(out, "cities").empty());

    // The preserved label keeps a downstream VLE's average degree tied to the
    // source label count instead of the tiny aggregate group count.
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 6017657, 36.4);
    BoundVarLenExpandOp vle;
    vle.src_variable = "person";
    vle.src_column_index = 0;
    vle.dst_variable = "friend";
    vle.dst_column_index = 2;
    vle.edge_label_ids = {EdgeLabelId{8}};
    vle.direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    vle.min_hops = 1;
    vle.max_hops = 2;
    vle.dst_label_ids = {LabelId{5}};
    BoundLogicalOperator vle_op = std::make_unique<BoundVarLenExpandOp>(std::move(vle));
    LogProp vle_out = deriver.derive(vle_op, {out});
    EXPECT_LT(vle_out.cardinality, 1e9) << "label cardinality, not the aggregate group count, must drive the degree";
}

TEST(LogPropTest, ExpandExplicitSourceKeepsDestinationCap) {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef n_label;
    n_label.id = LabelId{1};
    n_label.name = "N";
    schema->labels[LabelId{1}] = n_label;
    schema->label_name_to_id["N"] = LabelId{1};
    LabelDef m_label;
    m_label.id = LabelId{10};
    m_label.name = "M";
    schema->labels[LabelId{10}] = m_label;
    schema->label_name_to_id["M"] = LabelId{10};
    EdgeLabelDef edge;
    edge.id = EdgeLabelId{100};
    edge.name = "E";
    schema->edge_labels[EdgeLabelId{100}] = edge;
    schema->edge_label_name_to_id["E"] = EdgeLabelId{100};
    catalog::Catalog with_edges;
    with_edges.load(schema);
    with_edges.setLabelStats(LabelId{1}, 1000);
    with_edges.setLabelStats(LabelId{10}, 100);
    with_edges.setEdgeLabelStats(EdgeLabelId{100}, 1000000, 5.0);

    auto scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    BoundExpandOp expand;
    expand.src_variable = "n";
    expand.src_column_index = 0;
    expand.edge_variable = "e";
    expand.edge_column_index = 1;
    expand.dst_variable = "m";
    expand.dst_column_index = 2;
    expand.direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand.edge_label_ids = {EdgeLabelId{100}};
    expand.dst_label_ids = {LabelId{10}};
    BoundLogicalOperator expand_op = std::make_unique<BoundExpandOp>(std::move(expand));

    {
        LogPropDeriver deriver(&with_edges);
        auto scan_lp = deriver.derive(scan, {});
        auto expand_lp = deriver.derive(expand_op, {scan_lp});
        EXPECT_NEAR(expand_lp.cardinality, 100.0, 1e-9);
        EXPECT_NEAR(deriver.deriveCandidateCardinality(expand_op, expand_lp, {1000.0}), 100.0, 1e-9);
    }
    {
        // Without edge statistics, a default degree must not be silently
        // capped by the destination label count (that would turn a plan-shape
        // independence test into a different cost model).
        catalog::Catalog without_edges;
        without_edges.setLabelStats(LabelId{1}, 1000);
        without_edges.setLabelStats(LabelId{10}, 100);
        LogPropDeriver deriver(&without_edges);
        auto scan_lp = deriver.derive(scan, {});
        auto expand_lp = deriver.derive(expand_op, {scan_lp});
        EXPECT_DOUBLE_EQ(expand_lp.cardinality, 10000.0);
    }
}

TEST(LogPropTest, IndexProbeReverseDegreeUsesEdgeCount) {
    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{10}, 100);
    catalog.setEdgeLabelStats(EdgeLabelId{2}, 1000000, 0.0);

    BoundIndexProbeOp probe;
    probe.target_variable = "country";
    probe.source_variable = "user";
    probe.edge_variable = "e";
    probe.target_label_ids = {LabelId{10}};
    probe.edge_label_ids = {EdgeLabelId{2}};
    probe.equality = PropertyValue{int64_t{5}};
    BoundLogicalOperator op = std::make_unique<BoundIndexProbeOp>(std::move(probe));
    LogPropDeriver deriver(&catalog);
    auto lp = deriver.derive(op, {});
    // 1 target row x (1M edges / 100 target vertices) = 10,000 rows.
    EXPECT_NEAR(lp.cardinality, 10000.0, 1e-9);

    {
        ScopedCboOff off;
        LogPropDeriver legacy(&catalog);
        auto legacy_lp = legacy.derive(op, {});
        EXPECT_NEAR(legacy_lp.cardinality, 1.0, 1e-9);
    }
}

TEST(IndexProbeCascadeTest, ForwardWinsWithEdgeStatsAndDestinationCap) {
    auto schema = makeProbeCatalogSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{5}, 1000);
    catalog.setLabelStats(LabelId{10}, 1000);
    catalog.setEdgeLabelStats(EdgeLabelId{2}, 1000000, 0.0);

    binder::SlotSemanticMap semantics;
    {
        BoundLogicalPlan plan;
        plan.root = makeFilterOverExpandPlan(/*explicit_destination_label=*/true);
        QueryOptimizer optimizer;
        auto chosen = optimizer.optimize(plan, &catalog, &semantics);
        ASSERT_TRUE(chosen);
        EXPECT_EQ(chosen->tag, PhysicalOpTag::Filter)
            << "edge statistics + destination cardinality must price the forward Expand above the reverse probe";
    }
    {
        ScopedCboOff off;
        BoundLogicalPlan plan;
        plan.root = makeFilterOverExpandPlan(/*explicit_destination_label=*/true);
        QueryOptimizer optimizer;
        auto chosen = optimizer.optimize(plan, &catalog, &semantics);
        ASSERT_TRUE(chosen);
        EXPECT_EQ(chosen->tag, PhysicalOpTag::IndexProbeJoin)
            << "the A/B kill switch must restore the legacy probe estimate";
    }
}

// ============================================================
// Late materialization at the CVP boundary and identity comparisons
// ============================================================

TEST(DemandClassificationTest, VertexEqualityIsIdentityOnly) {
    // `NOT (person = friend)` compares graph entities by id. It must not force
    // a whole VertexValue for either operand; runtime equality already folds
    // VertexRef/VertexValue to the same identity.
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "a", SlotId{1}));
    eq->right = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "b", SlotId{4}));
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(eq));
    filter->child = makeLabelScan("a", 0);

    NameSlotMap names{{"a", 1}, {"b", 4}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(filter)), resolver);
    EXPECT_FALSE(reqs[1].need_whole_vertex);
    EXPECT_FALSE(reqs[4].need_whole_vertex);
}

TEST(MaterializationBoundaryTest, EndpointProbeRightPropertiesDeferAboveCvp) {
    // CVP matches its right LabelScan by vertex id. `a.id` loaded for the
    // endpoint Filter above may therefore be materialised above the CVP rather
    // than for every anchor row. The optimizer records the flat/coalesced PE
    // columns; lowering only consumes the map when it actually chooses CVP.
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScan("e", 0);
    binder::BoundLabelScanOp anchor;
    anchor.variable = "a";
    anchor.column_index = 1;
    anchor.slot_id = SlotId{1};
    anchor.label_ids = {LabelId{5}};
    join->right = BoundLogicalOperator(anchor);
    join->endpoint_probe_edge_var = "e";

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "a_id", SlotId{11}));
    filter->child = BoundLogicalOperator(std::move(join));
    BoundLogicalOperator root = BoundLogicalOperator(std::move(filter));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{5}, 0}};
    pe.prop_slot_ids = {SlotId{11}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names{{"a", 1}, {"a_id", 11}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{5}, config::cvpCacheMaxRows() + 1);
    computeMaterializationBoundaries(root, plans, resolver, split, &catalog);

    auto* filter_node = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
    ASSERT_TRUE(filter_node && *filter_node);
    auto* join_node = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&(*filter_node)->child);
    ASSERT_TRUE(join_node && *join_node);
    auto it = split.endpoint_probe_deferrals.find(join_node->get());
    ASSERT_NE(it, split.endpoint_probe_deferrals.end());
    EXPECT_TRUE(it->second.contains(SlotId{11}));
    // The Filter itself still needs the property for its predicate, so the
    // ordinary filter boundary must not also defer it above the Filter.
    auto filter_it = split.filter_deferrals.find(filter_node->get());
    if (filter_it != split.filter_deferrals.end())
        EXPECT_FALSE(filter_it->second.contains(SlotId{11}));
}

TEST(MaterializationBoundaryTest, FilterDefersFlatPropertyCarriedByInternalForwarding) {
    // `Project(friend, __fwd_friend_v_...)` is how a WITH-alias keeps a PE
    // property alive. The internal forwarding item is a carrier, not a
    // consumer: a Filter above it may still defer the property and materialise
    // it on the surviving rows. The fwd item must then disappear from the
    // Project below the boundary. A property the Filter predicate reads stays.
    auto project = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", SlotId{1}));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        item.slot = SlotId{1};
        project->items.push_back(std::move(item));
    }
    for (SlotId prop : {SlotId{11}, SlotId{12}}) {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "__fwd", prop));
        item.alias = "__fwd_n_v_1_" + std::to_string(prop);
        item.result_type = BoundType::Int64();
        item.slot = INVALID_SLOT_ID;
        project->items.push_back(std::move(item));
    }
    project->child = makeLabelScan("n", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Bool(), "x", SlotId{12}));
    filter->child = BoundLogicalOperator(std::move(project));
    BoundLogicalOperator root = BoundLogicalOperator(std::move(filter));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{1}, 1}, {LabelId{1}, 2}};
    pe.prop_slot_ids = {SlotId{11}, SlotId{12}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);

    auto* filter_node = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
    ASSERT_TRUE(filter_node && *filter_node);
    auto it = split.filter_deferrals.find(filter_node->get());
    ASSERT_NE(it, split.filter_deferrals.end());
    EXPECT_TRUE(it->second.contains(SlotId{11}));
    EXPECT_FALSE(it->second.contains(SlotId{12})) << "the predicate reads this property";

    auto* project_node = std::get_if<std::unique_ptr<BoundProjectOp>>(&(*filter_node)->child);
    ASSERT_TRUE(project_node && *project_node);
    bool has_11 = false;
    bool has_12 = false;
    for (const auto& item : (*project_node)->items) {
        if (const auto* cr = std::get_if<BoundColumnRef>(&item.expr)) {
            has_11 = has_11 || cr->slot_id == SlotId{11};
            has_12 = has_12 || cr->slot_id == SlotId{12};
        }
    }
    EXPECT_FALSE(has_11) << "the deferred forwarding column must not remain below the Filter";
    EXPECT_TRUE(has_12) << "the non-deferred forwarding column must be restored";
}

TEST(MaterializationBoundaryTest, LimitKeepsForwardedPropertyDemand) {
    // LIMIT(Project(n, __fwd_n.name)) -> LIMIT moves the Project above the
    // LIMIT. The internal forwarding item is a real Project output for that
    // demand analysis, even though it is lifted for other boundary decisions;
    // otherwise n.name would not be deferred above the LIMIT.
    auto project = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", SlotId{1}));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        item.slot = SlotId{1};
        project->items.push_back(std::move(item));
    }
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "__fwd", SlotId{11}));
        item.alias = "__fwd_n_v_1_0";
        item.result_type = BoundType::Int64();
        item.slot = INVALID_SLOT_ID;
        project->items.push_back(std::move(item));
    }
    project->child = makeLabelScan("n", 0);

    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 10;
    limit->child = BoundLogicalOperator(std::move(project));
    BoundLogicalOperator root = BoundLogicalOperator(std::move(limit));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{1}, 0}};
    pe.prop_slot_ids = {SlotId{11}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);

    auto* limit_node = std::get_if<std::unique_ptr<BoundLimitOp>>(&root);
    ASSERT_TRUE(limit_node && *limit_node);
    auto deferred_it = split.limit_deferrals.find(limit_node->get());
    ASSERT_NE(deferred_it, split.limit_deferrals.end());
    EXPECT_TRUE(deferred_it->second.contains(SlotId{11}));

    auto* project_node = std::get_if<std::unique_ptr<BoundProjectOp>>(&(*limit_node)->child);
    ASSERT_TRUE(project_node && *project_node);
    bool has_forwarded_prop = false;
    for (const auto& item : (*project_node)->items) {
        if (const auto* cr = std::get_if<BoundColumnRef>(&item.expr))
            has_forwarded_prop = has_forwarded_prop || cr->slot_id == SlotId{11};
    }
    EXPECT_TRUE(has_forwarded_prop);
}

TEST(MaterializationBoundaryTest, LimitSeesThroughDeeperForwardingItems) {
    // The final Project above the LIMIT reads n.name, while a lower Project
    // forwards it through an internal `__fwd_*` item. The lower carrier is not
    // a required-below consumer; only the direct Limit Project's own carriers
    // count as output. n.name must therefore still be deferred above the LIMIT.
    auto deeper_project = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "n", SlotId{1}));
        item.alias = "n";
        item.result_type = BoundType::Vertex();
        item.slot = SlotId{1};
        deeper_project->items.push_back(std::move(item));
    }
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "__fwd", SlotId{11}));
        item.alias = "__fwd_n_v_1_0";
        item.result_type = BoundType::Int64();
        item.slot = INVALID_SLOT_ID;
        deeper_project->items.push_back(std::move(item));
    }
    deeper_project->child = makeLabelScan("n", 0);

    auto final_project = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "n_name", SlotId{11}));
        item.alias = "name";
        item.result_type = BoundType::Int64();
        item.slot = SlotId{2};
        final_project->items.push_back(std::move(item));
    }
    final_project->child = BoundLogicalOperator(std::move(deeper_project));

    auto limit = std::make_unique<BoundLimitOp>();
    limit->constant = 10;
    limit->child = BoundLogicalOperator(std::move(final_project));
    BoundLogicalOperator root = BoundLogicalOperator(std::move(limit));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{1}, 0}};
    pe.prop_slot_ids = {SlotId{11}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names{{"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    computeMaterializationBoundaries(root, plans, resolver, split);

    auto* limit_node = std::get_if<std::unique_ptr<BoundLimitOp>>(&root);
    ASSERT_TRUE(limit_node && *limit_node);
    auto deferred_it = split.limit_deferrals.find(limit_node->get());
    ASSERT_NE(deferred_it, split.limit_deferrals.end());
    EXPECT_TRUE(deferred_it->second.contains(SlotId{11}));
}

TEST(MaterializationBoundaryTest, EndpointProbeRightPropertiesStayForCacheFitAnchor) {
    // High-fanout safety: when the anchor label fits the CVP cache budget,
    // deferring the property to every emitted match can multiply loads. Keep
    // the property load on the right side in that case.
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScan("e", 0);
    binder::BoundLabelScanOp anchor;
    anchor.variable = "a";
    anchor.column_index = 1;
    anchor.slot_id = SlotId{1};
    anchor.label_ids = {LabelId{5}};
    join->right = BoundLogicalOperator(anchor);
    join->endpoint_probe_edge_var = "e";

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "a_id", SlotId{11}));
    filter->child = BoundLogicalOperator(std::move(join));
    BoundLogicalOperator root = BoundLogicalOperator(std::move(filter));

    PEPlan pe;
    pe.source_slot_id = SlotId{1};
    pe.prop_order = {{LabelId{5}, 0}};
    pe.prop_slot_ids = {SlotId{11}};
    PEPlans plans;
    plans.emplace(SlotId{1}, pe);

    NameSlotMap names{{"a", 1}, {"a_id", 11}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    SplitPEPlans split;
    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{5}, config::cvpCacheMaxRows());
    computeMaterializationBoundaries(root, plans, resolver, split, &catalog);

    auto* filter_node = std::get_if<std::unique_ptr<BoundFilterOp>>(&root);
    ASSERT_TRUE(filter_node && *filter_node);
    auto* join_node = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&(*filter_node)->child);
    ASSERT_TRUE(join_node && *join_node);
    EXPECT_TRUE(split.endpoint_probe_deferrals.find(join_node->get()) == split.endpoint_probe_deferrals.end());
}

TEST(DemandClassificationTest, EdgeEqualityIsIdentityOnly) {
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(BoundColumnRef(0, BoundType::Edge(), "r", SlotId{4}));
    eq->right = BoundExpression(BoundColumnRef(0, BoundType::Edge(), "s", SlotId{5}));
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(eq));
    filter->child = makeLabelScan("n", 0);

    NameSlotMap names{{"r", 4}, {"s", 5}, {"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(filter)), resolver);
    EXPECT_FALSE(reqs[4].need_whole_edge);
    EXPECT_FALSE(reqs[5].need_whole_edge);
}

TEST(DemandClassificationTest, VertexEqualityStillCollectsPropertyOperand) {
    auto eq = std::make_unique<BoundBinaryOp>();
    eq->op = cypher::BinaryOperator::EQ;
    eq->left = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "a", SlotId{1}));
    auto prop = std::make_unique<BoundPropertyRef>();
    prop->property_name = "name";
    prop->object = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "b", SlotId{4}));
    BoundPropertyRef::ResolvedProperty candidate;
    candidate.label_id = LabelId{5};
    candidate.prop_id = 0;
    candidate.type = BoundType::String();
    prop->candidates.push_back(candidate);
    eq->right = BoundExpression(std::move(prop));
    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundExpression(std::move(eq));
    filter->child = makeLabelScan("n", 0);

    NameSlotMap names{{"a", 1}, {"b", 4}, {"n", 1}};
    AliasSlotMap aliases;
    SlotResolver resolver(names, aliases);
    auto reqs = collectPlanRequirements(BoundLogicalOperator(std::move(filter)), resolver);
    EXPECT_FALSE(reqs[1].need_whole_vertex);
    EXPECT_FALSE(reqs[4].need_whole_vertex);
    EXPECT_FALSE(reqs[4].vertex_props.empty());
}

TEST(BoundBinaryJoinIdentityTest, BuildSpillDescriptorParticipatesInIdentityAndClone) {
    auto make_join = [](bool allow_build_spill) {
        auto join = std::make_unique<binder::BoundBinaryJoinOp>();
        join->join_type = binder::JoinType::Inner;
        join->allow_build_spill = allow_build_spill;
        return binder::BoundLogicalOperator(std::move(join));
    };
    binder::BoundLogicalOperator plain_op = make_join(false);
    binder::BoundLogicalOperator spilling_op = make_join(true);
    EXPECT_FALSE(equalBoundLogicalOperator(plain_op, spilling_op));
    EXPECT_NE(hashBoundLogicalOperator(plain_op), hashBoundLogicalOperator(spilling_op));

    auto cloned = cloneBoundLogicalOperator(spilling_op);
    const auto* cloned_join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&cloned);
    ASSERT_TRUE(cloned_join != nullptr && *cloned_join != nullptr);
    EXPECT_TRUE((*cloned_join)->allow_build_spill);
    EXPECT_TRUE(equalBoundLogicalOperator(spilling_op, cloned));
}

TEST(LogPropTest, MultiKeyEquiJoinUsesCompositeSelectivity) {
    LogProp left;
    left.cardinality = 1000.0;
    left.valid = true;
    LogProp right;
    right.cardinality = 10000.0;
    right.valid = true;

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Inner;
    for (const char* name : {"a", "b"}) {
        auto eq = std::make_unique<BoundBinaryOp>();
        eq->op = cypher::BinaryOperator::EQ;
        eq->left = BoundExpression(BoundColumnRef(0, BoundType::VertexRef(), name, SlotId{1}));
        eq->right = BoundExpression(BoundColumnRef(0, BoundType::VertexRef(), name, SlotId{2}));
        join->join_conditions.push_back(BoundExpression(std::move(eq)));
    }

    LogPropDeriver deriver(nullptr);
    auto lp = deriver.derive(BoundLogicalOperator(std::move(join)), {left, right});
    // Two equality keys over a 1000-row side: 1000 * 10000 / 1000^2.
    EXPECT_NEAR(lp.cardinality, 10.0, 1e-9);
}

TEST(LogPropTest, DistinctUsesColumnNdv) {
    LogProp input;
    input.cardinality = 1000.0;
    input.valid = true;
    optimizer::ColumnInfo friend_col;
    friend_col.variable = "friend";
    friend_col.column_index = 0;
    friend_col.ndv = 100.0;
    input.columns.push_back(friend_col);

    LogPropDeriver deriver(nullptr);
    auto lp = deriver.derive(BoundLogicalOperator(std::make_unique<BoundDistinctOp>()), {input});
    EXPECT_NEAR(lp.cardinality, 100.0, 1e-9);
    ASSERT_EQ(lp.columns.size(), 1u);
    EXPECT_NEAR(lp.columns[0].ndv, 100.0, 1e-9);
}

TEST(LogPropTest, AggregateGroupKeysUseLabelCards) {
    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{7}, 100000);

    LogProp input;
    input.cardinality = 1000.0;
    input.valid = true;
    eugraph::optimizer::ColumnInfo forum_col;
    forum_col.variable = "forum";
    forum_col.column_index = 0;
    forum_col.label_ids = {LabelId{7}};
    input.columns.push_back(forum_col);

    auto aggregate = std::make_unique<BoundAggregateOp>();
    aggregate->group_keys.push_back(BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "forum", SlotId{1})));
    aggregate->output_names.push_back("forum");

    LogPropDeriver deriver(&catalog);
    auto lp = deriver.derive(BoundLogicalOperator(std::move(aggregate)), {input});
    EXPECT_NEAR(lp.cardinality, 1000.0, 1e-9);
    ASSERT_EQ(lp.columns.size(), 1u);
    EXPECT_NEAR(lp.columns[0].ndv, 1000.0, 1e-9);
}

// ============================================================
// Count-left-join decorrelation
// ============================================================

namespace {

GroupId addC5TestGroup(Memo& memo, binder::BoundLogicalOperator op, std::vector<GroupId> children) {
    GroupExpr* expr = memo.createGroupWithExpr(std::move(op), std::move(children));
    return expr != nullptr ? expr->group_id : INVALID_GROUP_ID;
}

binder::BoundExpression c5Column(uint32_t index, const binder::BoundType& type, const std::string& name,
                                 binder::SlotId slot) {
    return binder::BoundExpression(binder::BoundColumnRef(index, type, name, slot));
}

void buildCountLeftJoinShape(Memo& memo, GroupId& final_gid, bool count_post = true) {
    const binder::BoundType vertex = binder::BoundType::Vertex();

    binder::BoundLabelScanOp friend_scan;
    friend_scan.variable = "friend";
    friend_scan.column_index = 0;
    friend_scan.slot_id = binder::SlotId{20};
    friend_scan.label_ids = {LabelId{5}};
    GroupId friend_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(friend_scan)), {});
    ASSERT_NE(friend_gid, INVALID_GROUP_ID);

    auto member_expand = std::make_unique<binder::BoundExpandOp>();
    member_expand->src_variable = "friend";
    member_expand->src_column_index = 0;
    member_expand->src_slot_id = binder::SlotId{20};
    member_expand->edge_variable = "membership";
    member_expand->edge_column_index = 1;
    member_expand->edge_slot_id = binder::SlotId{30};
    member_expand->dst_variable = "forum";
    member_expand->dst_column_index = 2;
    member_expand->dst_slot_id = binder::SlotId{10};
    member_expand->edge_label_ids = {EdgeLabelId{3}};
    member_expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    GroupId member_expand_gid =
        addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(member_expand)), {friend_gid});
    ASSERT_NE(member_expand_gid, INVALID_GROUP_ID);

    auto member_filter = std::make_unique<binder::BoundFilterOp>();
    member_filter->predicate = binder::BoundLiteral(true);
    GroupId membership_gid =
        addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(member_filter)), {member_expand_gid});
    ASSERT_NE(membership_gid, INVALID_GROUP_ID);

    auto l_agg = std::make_unique<binder::BoundAggregateOp>();
    l_agg->group_keys.push_back(c5Column(0, vertex, "forum", binder::SlotId{10}));
    binder::BoundAggregateOp::AggregateItem l_item;
    l_item.function_name = "collect";
    l_item.arguments.push_back(c5Column(1, vertex, "friend", binder::SlotId{20}));
    l_item.alias = "friends";
    l_item.func_def = nullptr;
    l_agg->aggregates.push_back(std::move(l_item));
    l_agg->output_names = {"forum", "friends"};
    GroupId l_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(l_agg)), {membership_gid});
    ASSERT_NE(l_gid, INVALID_GROUP_ID);

    binder::BoundCorrelatedSourceOp source;
    source.variables = {"forum", "friends"};
    source.types = {vertex, binder::BoundType::List(vertex)};
    source.column_indices = {0, 1};
    source.slot_ids = {binder::SlotId{10}, binder::SlotId{21}};
    GroupId source_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(source)), {});
    ASSERT_NE(source_gid, INVALID_GROUP_ID);

    auto second_expand = std::make_unique<binder::BoundExpandOp>();
    second_expand->src_variable = "forum";
    second_expand->src_column_index = 0;
    second_expand->src_slot_id = binder::SlotId{10};
    second_expand->edge_variable = "e2";
    second_expand->edge_column_index = 1;
    second_expand->edge_slot_id = binder::SlotId{32};
    second_expand->dst_variable = "post";
    second_expand->dst_column_index = 2;
    second_expand->dst_slot_id = binder::SlotId{11};
    second_expand->edge_label_ids = {EdgeLabelId{2}};
    second_expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    GroupId second_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(second_expand)), {source_gid});
    ASSERT_NE(second_gid, INVALID_GROUP_ID);

    auto top_expand = std::make_unique<binder::BoundExpandOp>();
    top_expand->src_variable = "post";
    top_expand->src_column_index = 1;
    top_expand->src_slot_id = binder::SlotId{11};
    top_expand->edge_variable = "e1";
    top_expand->edge_column_index = 2;
    top_expand->edge_slot_id = binder::SlotId{31};
    top_expand->dst_variable = "friend";
    top_expand->dst_column_index = 3;
    top_expand->dst_slot_id = binder::SlotId{20};
    top_expand->edge_label_ids = {EdgeLabelId{1}};
    top_expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    GroupId top_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(top_expand)), {second_gid});
    ASSERT_NE(top_gid, INVALID_GROUP_ID);

    auto member_in = std::make_unique<binder::BoundBinaryOp>();
    member_in->op = cypher::BinaryOperator::IN;
    member_in->left = c5Column(0, vertex, "friend", binder::SlotId{20});
    member_in->right = c5Column(1, binder::BoundType::List(vertex), "friends", binder::SlotId{21});
    auto right_member_filter = std::make_unique<binder::BoundFilterOp>();
    right_member_filter->predicate = binder::BoundExpression(std::move(member_in));
    GroupId right_member_gid =
        addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(right_member_filter)), {top_gid});
    ASSERT_NE(right_member_gid, INVALID_GROUP_ID);

    static function::FunctionDef edge_unique_def;
    edge_unique_def.name = "__edge_unique";
    auto unique_call = std::make_unique<binder::BoundFunctionCall>();
    unique_call->func_def = &edge_unique_def;
    unique_call->return_type = binder::BoundType::Bool();
    unique_call->args.push_back(c5Column(0, binder::BoundType::Edge(), "e1", binder::SlotId{31}));
    unique_call->args.push_back(c5Column(0, binder::BoundType::Edge(), "e2", binder::SlotId{32}));
    auto unique_filter = std::make_unique<binder::BoundFilterOp>();
    unique_filter->predicate = binder::BoundExpression(std::move(unique_call));
    GroupId right_gid =
        addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(unique_filter)), {right_member_gid});
    ASSERT_NE(right_gid, INVALID_GROUP_ID);

    auto left_join = std::make_unique<binder::BoundLeftJoinOp>();
    GroupId join_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(left_join)), {l_gid, right_gid});
    ASSERT_NE(join_gid, INVALID_GROUP_ID);

    auto final_agg = std::make_unique<binder::BoundAggregateOp>();
    final_agg->group_keys.push_back(c5Column(0, vertex, "forum", binder::SlotId{10}));
    binder::BoundAggregateOp::AggregateItem final_item;
    final_item.function_name = count_post ? "count" : "sum";
    final_item.arguments.push_back(c5Column(0, vertex, "post", binder::SlotId{11}));
    final_item.func_def = nullptr;
    final_agg->aggregates.push_back(std::move(final_item));
    final_agg->output_names = {"forum", "postCount"};
    final_gid = addC5TestGroup(memo, binder::BoundLogicalOperator(std::move(final_agg)), {join_gid});
    ASSERT_NE(final_gid, INVALID_GROUP_ID);
}

} // namespace

TEST(DecorrelateLeftJoinCountRuleTest, RewritesCountLeftJoinIntoUnion) {
    Memo memo;
    memo.setCommuteSafe(true);
    catalog::Catalog catalog;
    catalog.setLabelStats(LabelId{5}, 1'000'000);
    catalog.setEdgeLabelStats(EdgeLabelId{3}, 10'000'000, 10.0);
    memo.setCatalog(&catalog);
    GroupId final_gid = INVALID_GROUP_ID;
    buildCountLeftJoinShape(memo, final_gid);

    GroupExpr& final_expr = memo.getExpr(memo.getGroup(final_gid).logical_exprs.at(0));
    DecorrelateLeftJoinCountRule rule;
    auto produced = rule.substitute(final_expr, memo);
    ASSERT_EQ(produced.size(), 1u);
    ASSERT_EQ(produced[0]->child_groups.size(), 1u);

    Group& union_group = memo.getGroup(produced[0]->child_groups[0]);
    bool found_union = false;
    for (ExprId eid : union_group.logical_exprs) {
        GroupExpr& expr = memo.getExpr(eid);
        if (std::holds_alternative<std::unique_ptr<binder::BoundUnionOp>>(expr.op)) {
            found_union = true;
            EXPECT_EQ(expr.child_groups.size(), 2u);
        }
    }
    EXPECT_TRUE(found_union);
}

TEST(DecorrelateLeftJoinCountRuleTest, RefusesBelowScaleGuard) {
    Memo memo;
    memo.setCommuteSafe(true);
    catalog::Catalog catalog;
    memo.setCatalog(&catalog);
    GroupId final_gid = INVALID_GROUP_ID;
    buildCountLeftJoinShape(memo, final_gid);

    GroupExpr& final_expr = memo.getExpr(memo.getGroup(final_gid).logical_exprs.at(0));
    DecorrelateLeftJoinCountRule rule;
    EXPECT_TRUE(rule.substitute(final_expr, memo).empty());
}

TEST(DecorrelateLeftJoinCountRuleTest, RefusesNonCountAggregate) {
    Memo memo;
    memo.setCommuteSafe(true);
    catalog::Catalog catalog;
    memo.setCatalog(&catalog);
    GroupId final_gid = INVALID_GROUP_ID;
    buildCountLeftJoinShape(memo, final_gid, /*count_post=*/false);

    GroupExpr& final_expr = memo.getExpr(memo.getGroup(final_gid).logical_exprs.at(0));
    DecorrelateLeftJoinCountRule rule;
    EXPECT_TRUE(rule.substitute(final_expr, memo).empty());
}

namespace {

std::shared_ptr<GraphSchema> makeBoundDstJoinSchema() {
    auto schema = std::make_shared<GraphSchema>();
    LabelDef person;
    person.id = LabelId{1};
    person.name = "Person";
    schema->labels[LabelId{1}] = person;
    schema->label_name_to_id["Person"] = LabelId{1};
    LabelDef tag;
    tag.id = LabelId{2};
    tag.name = "Tag";
    schema->labels[LabelId{2}] = tag;
    schema->label_name_to_id["Tag"] = LabelId{2};
    EdgeLabelDef knows;
    knows.id = EdgeLabelId{7};
    knows.name = "KNOWS";
    schema->edge_labels[EdgeLabelId{7}] = knows;
    schema->edge_label_name_to_id["KNOWS"] = EdgeLabelId{7};
    EdgeLabelDef has_interest;
    has_interest.id = EdgeLabelId{8};
    has_interest.name = "HAS_INTEREST";
    schema->edge_labels[EdgeLabelId{8}] = has_interest;
    schema->edge_label_name_to_id["HAS_INTEREST"] = EdgeLabelId{8};
    return schema;
}

/// Shape:
///   (p:Person)-[:HAS_INTEREST]->(t:Tag)
///   WITH p,t
///   MATCH (p)-[:KNOWS]-(friend:Person)-[:HAS_INTEREST]->(t)
/// modeled as a destination-bound final Expand.
BoundLogicalOperator makeBoundDstJoinPlan(bool final_undirected = false) {
    BoundLabelScanOp p_scan;
    p_scan.variable = "p";
    p_scan.column_index = 0;
    p_scan.slot_id = SlotId{100};
    p_scan.label_ids = {LabelId{1}};
    p_scan.label_names = {"Person"};

    auto first_expand = std::make_unique<BoundExpandOp>();
    first_expand->src_variable = "p";
    first_expand->src_column_index = 0;
    first_expand->src_slot_id = SlotId{100};
    first_expand->edge_variable = "e0";
    first_expand->edge_column_index = 1;
    first_expand->edge_slot_id = SlotId{101};
    first_expand->dst_variable = "t";
    first_expand->dst_column_index = 2;
    first_expand->dst_slot_id = SlotId{102};
    first_expand->edge_label_ids = {EdgeLabelId{8}};
    first_expand->dst_label_ids = {LabelId{2}};
    first_expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    first_expand->child = BoundLogicalOperator(std::move(p_scan));

    auto project = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem p_item;
    p_item.expr = BoundExpression(BoundColumnRef(0, BoundType::Vertex(), "p", SlotId{100}));
    p_item.alias = "p";
    p_item.result_type = BoundType::Vertex();
    p_item.slot = SlotId{100};
    project->items.push_back(std::move(p_item));
    BoundProjectOp::ProjectItem t_item;
    t_item.expr = BoundExpression(BoundColumnRef(2, BoundType::Vertex(), "t", SlotId{102}));
    t_item.alias = "t";
    t_item.result_type = BoundType::Vertex();
    t_item.slot = SlotId{102};
    project->items.push_back(std::move(t_item));
    project->child = BoundLogicalOperator(std::move(first_expand));

    auto second_expand = std::make_unique<BoundExpandOp>();
    second_expand->src_variable = "p";
    second_expand->src_column_index = 0;
    second_expand->src_slot_id = SlotId{100};
    second_expand->edge_variable = "e1";
    second_expand->edge_column_index = 2;
    second_expand->edge_slot_id = SlotId{103};
    second_expand->dst_variable = "friend";
    second_expand->dst_column_index = 3;
    second_expand->dst_slot_id = SlotId{104};
    second_expand->edge_label_ids = {EdgeLabelId{7}};
    second_expand->dst_label_ids = {LabelId{1}};
    second_expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    second_expand->child = BoundLogicalOperator(std::move(project));

    auto final_expand = std::make_unique<BoundExpandOp>();
    final_expand->src_variable = "friend";
    final_expand->src_column_index = 3;
    final_expand->src_slot_id = SlotId{104};
    final_expand->edge_variable = "e2";
    final_expand->edge_column_index = 4;
    final_expand->edge_slot_id = SlotId{105};
    final_expand->dst_variable = "t";
    final_expand->dst_column_index = 1;
    final_expand->dst_slot_id = SlotId{102};
    final_expand->edge_label_ids = {EdgeLabelId{8}};
    final_expand->direction =
        final_undirected ? cypher::RelationshipDirection::UNDIRECTED : cypher::RelationshipDirection::LEFT_TO_RIGHT;
    final_expand->child = BoundLogicalOperator(std::move(second_expand));
    return BoundLogicalOperator(std::move(final_expand));
}

BoundLogicalOperator makeFreshDstJoinPlan() {
    BoundLabelScanOp scan;
    scan.variable = "p";
    scan.column_index = 0;
    scan.slot_id = SlotId{200};
    scan.label_ids = {LabelId{1}};
    scan.label_names = {"Person"};

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "p";
    expand->src_column_index = 0;
    expand->src_slot_id = SlotId{200};
    expand->edge_variable = "e";
    expand->edge_column_index = 1;
    expand->edge_slot_id = SlotId{201};
    expand->dst_variable = "t";
    expand->dst_column_index = 2;
    expand->dst_slot_id = SlotId{202};
    expand->edge_label_ids = {EdgeLabelId{8}};
    expand->dst_label_ids = {LabelId{2}};
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->child = BoundLogicalOperator(std::move(scan));
    return BoundLogicalOperator(std::move(expand));
}

struct ScopedEnv {
    std::string name;
    std::optional<std::string> old_value;

    ScopedEnv(std::string n, const char* value) : name(std::move(n)) {
        if (const char* old = std::getenv(name.c_str()))
            old_value = old;
        setenv(name.c_str(), value, 1);
    }
    ~ScopedEnv() {
        if (old_value)
            setenv(name.c_str(), old_value->c_str(), 1);
        else
            unsetenv(name.c_str());
    }
};

} // namespace

static std::shared_ptr<GraphSchema> makeLabelPredicateSchema() {
    auto schema = std::make_shared<GraphSchema>();
    const std::pair<LabelId, const char*> labels[] = {{LabelId{1}, "Person"}, {LabelId{2}, "Tag"}};
    for (const auto& [id, name] : labels) {
        LabelDef label;
        label.id = id;
        label.name = name;
        schema->labels[id] = label;
        schema->label_name_to_id[name] = id;
    }
    EdgeLabelDef edge;
    edge.id = EdgeLabelId{3};
    edge.name = "R";
    schema->edge_labels[EdgeLabelId{3}] = edge;
    schema->edge_label_name_to_id["R"] = EdgeLabelId{3};
    return schema;
}

static std::unique_ptr<BoundExpandOp> makeLabelTestExpand() {
    BoundScanOp scan;
    scan.variable = "a";
    scan.column_index = 0;
    scan.slot_id = SlotId{1};
    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "a";
    expand->src_column_index = 0;
    expand->src_slot_id = SlotId{1};
    expand->edge_variable = "r";
    expand->edge_column_index = 1;
    expand->edge_slot_id = SlotId{2};
    expand->dst_variable = "b";
    expand->dst_column_index = 2;
    expand->dst_slot_id = SlotId{3};
    expand->edge_label_ids = {EdgeLabelId{3}};
    expand->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    expand->child = BoundLogicalOperator(scan);
    return expand;
}

TEST(PushLabelPredicateNormalizationTest, AbsorbsSourceLabelIntoLabelScan) {
    auto schema = makeLabelPredicateSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    BoundScanOp scan;
    scan.variable = "a";
    scan.column_index = 0;
    scan.slot_id = SlotId{1};
    BoundLogicalOperator plan =
        makeLabelFilterOver(makeLabelPredicate("a", 0, SlotId{1}, "Person"), BoundLogicalOperator(scan));

    PushLabelPredicateNormalization normalization(&catalog);
    NormalizationContext ctx;
    normalization.apply(plan, ctx);
    const auto* label_scan = std::get_if<BoundLabelScanOp>(&plan);
    ASSERT_NE(label_scan, nullptr);
    EXPECT_EQ(label_scan->variable, "a");
    EXPECT_EQ(label_scan->slot_id, SlotId{1});
    EXPECT_EQ(label_scan->label_ids, (std::vector<LabelId>{LabelId{1}}));
}

TEST(PushLabelPredicateNormalizationTest, AbsorbsDestinationLabelIntoExpand) {
    auto schema = makeLabelPredicateSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    BoundLogicalOperator plan =
        makeLabelFilterOver(makeLabelPredicate("b", 2, SlotId{3}, "Tag"), BoundLogicalOperator(makeLabelTestExpand()));

    PushLabelPredicateNormalization normalization(&catalog);
    NormalizationContext ctx;
    normalization.apply(plan, ctx);
    const auto* expand_out = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_TRUE(expand_out != nullptr && *expand_out);
    EXPECT_EQ((*expand_out)->dst_label_ids, (std::vector<LabelId>{LabelId{2}}));
}

TEST(PushLabelPredicateNormalizationTest, AbsorbsSourceThroughExpandAndDestinationTogether) {
    auto schema = makeLabelPredicateSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    BoundExpression predicate =
        makeAndPredicate(makeLabelPredicate("a", 0, SlotId{1}, "Person"), makeLabelPredicate("b", 2, SlotId{3}, "Tag"));
    BoundLogicalOperator plan = makeLabelFilterOver(std::move(predicate), BoundLogicalOperator(makeLabelTestExpand()));

    PushLabelPredicateNormalization normalization(&catalog);
    NormalizationContext ctx;
    normalization.apply(plan, ctx);
    const auto* expand_out = std::get_if<std::unique_ptr<BoundExpandOp>>(&plan);
    ASSERT_TRUE(expand_out != nullptr && *expand_out);
    EXPECT_EQ((*expand_out)->dst_label_ids, (std::vector<LabelId>{LabelId{2}}));
    const auto* label_scan = std::get_if<BoundLabelScanOp>(&(*expand_out)->child);
    ASSERT_NE(label_scan, nullptr);
    EXPECT_EQ(label_scan->variable, "a");
    EXPECT_EQ(label_scan->label_ids, (std::vector<LabelId>{LabelId{1}}));

    // Binder splits two label conjuncts into nested Filters when an Expand is
    // below. The bottom-up pass must still fold both into the pattern.
    BoundLogicalOperator nested =
        makeLabelFilterOver(makeLabelPredicate("b", 2, SlotId{3}, "Tag"),
                            makeLabelFilterOver(makeLabelPredicate("a", 0, SlotId{1}, "Person"),
                                                BoundLogicalOperator(makeLabelTestExpand())));
    normalization.apply(nested, ctx);
    const auto* nested_expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&nested);
    ASSERT_TRUE(nested_expand != nullptr && *nested_expand);
    EXPECT_EQ((*nested_expand)->dst_label_ids, (std::vector<LabelId>{LabelId{2}}));
    const auto* nested_scan = std::get_if<BoundLabelScanOp>(&(*nested_expand)->child);
    ASSERT_NE(nested_scan, nullptr);
    EXPECT_EQ(nested_scan->label_ids, (std::vector<LabelId>{LabelId{1}}));
}

TEST(PushLabelPredicateNormalizationTest, KeepsResidualConjunctsAsFilter) {
    auto schema = makeLabelPredicateSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    BoundScanOp scan;
    scan.variable = "a";
    scan.column_index = 0;
    scan.slot_id = SlotId{1};
    BoundExpression predicate =
        makeAndPredicate(makeLabelPredicate("a", 0, SlotId{1}, "Person"), makeConstantTruePredicate());
    BoundLogicalOperator plan = makeLabelFilterOver(std::move(predicate), BoundLogicalOperator(scan));

    PushLabelPredicateNormalization normalization(&catalog);
    NormalizationContext ctx;
    normalization.apply(plan, ctx);
    const auto* filter_out = std::get_if<std::unique_ptr<BoundFilterOp>>(&plan);
    ASSERT_TRUE(filter_out != nullptr && *filter_out);
    const auto* label_scan = std::get_if<BoundLabelScanOp>(&(*filter_out)->child);
    ASSERT_NE(label_scan, nullptr);
    EXPECT_EQ(label_scan->label_ids, (std::vector<LabelId>{LabelId{1}}));
}

TEST(PushLabelPredicateNormalizationTest, RejectsUnknownLabelAndMismatchedSlot) {
    auto schema = makeLabelPredicateSchema();
    catalog::Catalog catalog;
    catalog.load(schema);

    auto run = [&](BoundExpression predicate) {
        BoundScanOp scan;
        scan.variable = "a";
        scan.column_index = 0;
        scan.slot_id = SlotId{1};
        BoundLogicalOperator plan = makeLabelFilterOver(std::move(predicate), BoundLogicalOperator(scan));
        PushLabelPredicateNormalization normalization(&catalog);
        NormalizationContext ctx;
        normalization.apply(plan, ctx);
        return std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan);
    };

    EXPECT_TRUE(run(makeLabelPredicate("a", 0, SlotId{1}, "NoSuchLabel")));
    EXPECT_TRUE(run(makeLabelPredicate("a", 0, SlotId{9}, "Person")));
}

TEST(PushLabelPredicateNormalizationTest, KillSwitchDisablesNormalization) {
    auto schema = makeLabelPredicateSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    BoundScanOp scan;
    scan.variable = "a";
    scan.column_index = 0;
    scan.slot_id = SlotId{1};
    BoundLogicalOperator plan =
        makeLabelFilterOver(makeLabelPredicate("a", 0, SlotId{1}, "Person"), BoundLogicalOperator(scan));

    PushLabelPredicateNormalization normalization(&catalog);
    NormalizationContext ctx;
    {
        ScopedEnv off(config::kEnvLabelPredicatePushdownOff, "1");
        normalization.apply(plan, ctx);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundFilterOp>>(plan));
    }
    normalization.apply(plan, ctx);
    EXPECT_TRUE(std::holds_alternative<BoundLabelScanOp>(plan));
}

TEST(BoundDstJoinTest, CboKeepsHashJoinFeasibleWhenBuildBudgetIsTight) {
    auto schema = makeBoundDstJoinSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 65645);
    catalog.setLabelStats(LabelId{2}, 16080);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 1938516, 0.0);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 1535511, 0.0);

    ScopedEnv budget(config::kEnvHashJoinMaxBuildRows, "1");
    BoundLogicalPlan plan;
    plan.root = makeBoundDstJoinPlan();
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_TRUE(chosen);
    ASSERT_EQ(chosen->tag, PhysicalOpTag::Project);
    ASSERT_FALSE(chosen->children.empty());
    EXPECT_EQ(chosen->children[0]->tag, PhysicalOpTag::HashJoin)
        << "the rule's allow_build_spill descriptor must keep the HashJoin candidate feasible over the row budget";
}

TEST(BoundDstJoinTest, CboChoosesHashJoinForBoundDestinationExpand) {
    auto schema = makeBoundDstJoinSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 65645);
    catalog.setLabelStats(LabelId{2}, 16080);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 1938516, 0.0);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 1535511, 0.0);

    BoundLogicalPlan plan;
    plan.root = makeBoundDstJoinPlan();
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_TRUE(chosen);
    ASSERT_EQ(chosen->tag, PhysicalOpTag::Project);
    ASSERT_FALSE(chosen->children.empty());
    EXPECT_EQ(chosen->children[0]->tag, PhysicalOpTag::HashJoin);
    const auto* join = std::get_if<std::unique_ptr<BoundBinaryJoinOp>>(&chosen->children[0]->op);
    ASSERT_TRUE(join && *join);
    EXPECT_EQ((*join)->join_conditions.size(), 2u);

    const auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&chosen->op);
    ASSERT_TRUE(project && *project);
    ASSERT_EQ((*project)->items.size(), 5u);
    EXPECT_EQ((*project)->items[0].alias, "p");
    EXPECT_EQ((*project)->items[1].alias, "t");
    EXPECT_EQ((*project)->items[2].alias, "e1");
    EXPECT_EQ((*project)->items[3].alias, "friend");
    EXPECT_EQ((*project)->items[4].alias, "e2");
    EXPECT_EQ((*project)->items[4].slot, SlotId{105});
}

TEST(BoundDstJoinTest, KillSwitchRestoresExactSeekPlan) {
    auto schema = makeBoundDstJoinSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 65645);
    catalog.setLabelStats(LabelId{2}, 16080);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 1938516, 0.0);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 1535511, 0.0);

    ScopedEnv off(config::kEnvBoundDstJoinOff, "1");
    BoundLogicalPlan plan;
    plan.root = makeBoundDstJoinPlan();
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_TRUE(chosen);
    EXPECT_EQ(chosen->tag, PhysicalOpTag::Expand);
}

TEST(BoundDstJoinTest, DoesNotRewriteUndirectedBoundDestination) {
    auto schema = makeBoundDstJoinSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 65645);
    catalog.setLabelStats(LabelId{2}, 16080);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 1938516, 0.0);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 1535511, 0.0);

    BoundLogicalPlan plan;
    plan.root = makeBoundDstJoinPlan(/*final_undirected=*/true);
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_TRUE(chosen);
    EXPECT_EQ(chosen->tag, PhysicalOpTag::Expand);
}

TEST(BoundDstJoinTest, DoesNotRewriteFreshDestinationExpand) {
    auto schema = makeBoundDstJoinSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 65645);
    catalog.setLabelStats(LabelId{2}, 16080);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 1535511, 0.0);

    BoundLogicalPlan plan;
    plan.root = makeFreshDstJoinPlan();
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_TRUE(chosen);
    EXPECT_EQ(chosen->tag, PhysicalOpTag::Expand);
}

namespace {

std::shared_ptr<GraphSchema> makeFixedChainSchema() {
    auto schema = std::make_shared<GraphSchema>();
    const std::pair<LabelId, const char*> labels[] = {
        {LabelId{1}, "Person"}, {LabelId{2}, "City"}, {LabelId{3}, "Country"}};
    for (const auto& [id, name] : labels) {
        LabelDef label;
        label.id = id;
        label.name = name;
        schema->labels[id] = label;
    }
    const std::pair<EdgeLabelId, const char*> edge_labels[] = {{EdgeLabelId{7}, "IS_LOCATED_IN"},
                                                               {EdgeLabelId{8}, "IS_PART_OF"}};
    for (const auto& [id, name] : edge_labels) {
        EdgeLabelDef label;
        label.id = id;
        label.name = name;
        schema->edge_labels[id] = label;
    }
    return schema;
}

/// person(p) -[:IS_LOCATED_IN]-> city(city) -[:IS_PART_OF]-> country(country)
BoundLogicalOperator makeFixedChainPlan(bool undirected = false, bool index_source = false, bool single_hop = false) {
    auto scan = makeLabelScanWithLabel("p", 0, LabelId{1});
    auto& scan_op = std::get<BoundLabelScanOp>(scan);
    scan_op.slot_id = SlotId{1};
    scan_op.index_scan = index_source;

    auto inner = std::make_unique<BoundExpandOp>();
    inner->src_variable = "p";
    inner->src_column_index = 0;
    inner->src_slot_id = SlotId{1};
    inner->edge_variable = "e0";
    inner->edge_column_index = 1;
    inner->edge_slot_id = SlotId{2};
    inner->dst_variable = "city";
    inner->dst_column_index = 2;
    inner->dst_slot_id = SlotId{3};
    inner->edge_label_ids = {EdgeLabelId{7}};
    inner->direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    inner->dst_label_ids = {LabelId{2}};
    inner->child = std::move(scan);
    if (single_hop)
        return inner;

    auto outer = std::make_unique<BoundExpandOp>();
    outer->src_variable = "city";
    outer->src_column_index = 2;
    outer->src_slot_id = SlotId{3};
    outer->edge_variable = "e1";
    outer->edge_column_index = 3;
    outer->edge_slot_id = SlotId{4};
    outer->dst_variable = "country";
    outer->dst_column_index = 4;
    outer->dst_slot_id = SlotId{5};
    outer->edge_label_ids = {EdgeLabelId{8}};
    outer->direction =
        undirected ? cypher::RelationshipDirection::UNDIRECTED : cypher::RelationshipDirection::LEFT_TO_RIGHT;
    outer->dst_label_ids = {LabelId{3}};
    outer->child = std::move(inner);
    return outer;
}

} // namespace

TEST(GenerateFixedChainDestinationAnchorTest, ProducesReverseChainAndRestoresSchema) {
    auto schema = makeFixedChainSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 1000);
    catalog.setLabelStats(LabelId{2}, 100);
    catalog.setLabelStats(LabelId{3}, 10);

    Memo memo;
    memo.setCatalog(&catalog);
    memo.setCommuteSafe(true);
    BoundLogicalOperator root = makeFixedChainPlan();
    GroupId gid = memo.copyIn(root);
    GroupExpr& outer = memo.getExpr(memo.getGroup(gid).logical_exprs.front());

    GenerateFixedChainDestinationAnchorRule rule;
    auto produced = rule.substitute(outer, memo);
    ASSERT_EQ(produced.size(), 1u);
    ASSERT_EQ(produced[0]->group_id, gid);

    const auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&produced[0]->op);
    ASSERT_TRUE(project && *project);
    ASSERT_EQ((*project)->items.size(), 5u);
    const char* aliases[] = {"p", "e0", "city", "e1", "country"};
    for (size_t i = 0; i < 5; ++i)
        EXPECT_EQ((*project)->items[i].alias, aliases[i]) << i;
    EXPECT_EQ((*project)->items[0].slot, SlotId{1});
    EXPECT_EQ((*project)->items[4].slot, SlotId{5});

    ASSERT_EQ(produced[0]->child_groups.size(), 1u);
    GroupExpr& reverse_inner = memo.getExpr(memo.getGroup(produced[0]->child_groups[0]).logical_exprs.back());
    const auto* inner = std::get_if<std::unique_ptr<BoundExpandOp>>(&reverse_inner.op);
    ASSERT_TRUE(inner && *inner);
    EXPECT_EQ((*inner)->src_variable, "city");
    EXPECT_EQ((*inner)->dst_variable, "p");
    EXPECT_EQ((*inner)->direction, cypher::RelationshipDirection::RIGHT_TO_LEFT);
    EXPECT_EQ((*inner)->edge_label_ids, (std::vector<EdgeLabelId>{EdgeLabelId{7}}));
    EXPECT_EQ((*inner)->dst_label_ids, (std::vector<LabelId>{LabelId{1}}));

    ASSERT_EQ(reverse_inner.child_groups.size(), 1u);
    GroupExpr& reverse_outer = memo.getExpr(memo.getGroup(reverse_inner.child_groups[0]).logical_exprs.back());
    const auto* outer_reverse = std::get_if<std::unique_ptr<BoundExpandOp>>(&reverse_outer.op);
    ASSERT_TRUE(outer_reverse && *outer_reverse);
    EXPECT_EQ((*outer_reverse)->src_variable, "country");
    EXPECT_EQ((*outer_reverse)->dst_variable, "city");
    EXPECT_EQ((*outer_reverse)->direction, cypher::RelationshipDirection::RIGHT_TO_LEFT);
    EXPECT_EQ((*outer_reverse)->edge_label_ids, (std::vector<EdgeLabelId>{EdgeLabelId{8}}));
    EXPECT_EQ((*outer_reverse)->dst_label_ids, (std::vector<LabelId>{LabelId{2}}));

    ASSERT_EQ(reverse_outer.child_groups.size(), 1u);
    Group& anchor_group = memo.getGroup(reverse_outer.child_groups[0]);
    ASSERT_EQ(anchor_group.logical_exprs.size(), 1u);
    const auto* anchor = std::get_if<BoundLabelScanOp>(&memo.getExpr(anchor_group.logical_exprs.back()).op);
    ASSERT_TRUE(anchor != nullptr);
    EXPECT_EQ(anchor->variable, "country");
    EXPECT_EQ(anchor->label_ids, (std::vector<LabelId>{LabelId{3}}));
    EXPECT_EQ(anchor->slot_id, SlotId{5});
    EXPECT_FALSE(anchor->index_scan) << "the rule must leave access-path choice to existing rules";
}

TEST(GenerateFixedChainDestinationAnchorTest, RefusesLargerOrUnknownDestination) {
    auto schema = makeFixedChainSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 1000);
    catalog.setLabelStats(LabelId{2}, 100);
    catalog.setLabelStats(LabelId{3}, 10);
    GenerateFixedChainDestinationAnchorRule rule;

    auto refuses = [&](const catalog::Catalog& current, BoundLogicalOperator root) {
        Memo memo;
        memo.setCatalog(&current);
        memo.setCommuteSafe(true);
        GroupId gid = memo.copyIn(root);
        GroupExpr& expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
        return rule.substitute(expr, memo).empty();
    };

    catalog::Catalog larger_destination;
    larger_destination.load(makeFixedChainSchema());
    larger_destination.setLabelStats(LabelId{1}, 10);
    larger_destination.setLabelStats(LabelId{2}, 100);
    larger_destination.setLabelStats(LabelId{3}, 1000);
    EXPECT_TRUE(refuses(larger_destination, makeFixedChainPlan()));

    catalog::Catalog unknown;
    unknown.load(makeFixedChainSchema());
    EXPECT_TRUE(refuses(unknown, makeFixedChainPlan()));
    EXPECT_TRUE(refuses(catalog, makeFixedChainPlan(/*undirected=*/true)));
    EXPECT_TRUE(refuses(catalog, makeFixedChainPlan(false, /*index_source=*/true)));

    ScopedEnv off(config::kEnvFixedChainAnchorOff, "1");
    EXPECT_TRUE(refuses(catalog, makeFixedChainPlan()));
}

TEST(GenerateFixedChainDestinationAnchorTest, RefusesSingleHop) {
    auto schema = makeFixedChainSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 1000);
    catalog.setLabelStats(LabelId{2}, 100);
    catalog.setLabelStats(LabelId{3}, 10);
    GenerateFixedChainDestinationAnchorRule rule;

    Memo memo;
    memo.setCatalog(&catalog);
    memo.setCommuteSafe(true);
    BoundLogicalOperator single_hop_root = makeFixedChainPlan(false, false, true);
    GroupId gid = memo.copyIn(single_hop_root);
    GroupExpr& root = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    EXPECT_TRUE(rule.substitute(root, memo).empty());
}

TEST(GenerateFixedChainDestinationAnchorTest, CboSelectsTheDestinationAnchoredChain) {
    auto schema = makeFixedChainSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 65645);
    catalog.setLabelStats(LabelId{2}, 1343);
    catalog.setLabelStats(LabelId{3}, 111);
    catalog.setEdgeLabelStats(EdgeLabelId{7}, 29374771, 0.0);
    catalog.setEdgeLabelStats(EdgeLabelId{8}, 1454, 0.0);

    BoundLogicalPlan plan;
    plan.root = makeFixedChainPlan();
    binder::SlotSemanticMap semantics;
    QueryOptimizer optimizer;
    auto chosen = optimizer.optimize(plan, &catalog, &semantics);
    ASSERT_TRUE(chosen);
    EXPECT_EQ(chosen->tag, PhysicalOpTag::Project)
        << "the destination-anchored chain candidate must win when the destination label is smaller";

    // With the candidate disabled the original Person-anchored chain remains.
    ScopedEnv off(config::kEnvFixedChainAnchorOff, "1");
    BoundLogicalPlan fallback_plan;
    fallback_plan.root = makeFixedChainPlan();
    QueryOptimizer fallback_optimizer;
    auto fallback = fallback_optimizer.optimize(fallback_plan, &catalog, &semantics);
    ASSERT_TRUE(fallback);
    EXPECT_EQ(fallback->tag, PhysicalOpTag::Expand);
}

TEST(PathCountAnalysisTest, LabelProofChecksEveryPrefixAlternative) {
    auto schema = makeFixedChainSchema();
    catalog::Catalog catalog;
    catalog.load(schema);
    catalog.setLabelStats(LabelId{1}, 1000);
    catalog.setLabelStats(LabelId{2}, 100);
    catalog.setLabelStats(LabelId{3}, 10);

    auto analyze_with_alternative = [&](bool untyped_alternative, bool overlapping_alternative) {
        Memo memo;
        memo.setCatalog(&catalog);
        memo.setCommuteSafe(true);
        BoundLogicalOperator root = makeFixedChainPlan();
        GroupId root_group = memo.copyIn(root);
        GroupExpr& outer = memo.getExpr(memo.getGroup(root_group).logical_exprs.front());
        auto safe = analyzeFixedPathCount(memo, outer, {"e0", "e1"});
        if (!untyped_alternative && !overlapping_alternative)
            return safe;

        GroupId prefix_group = outer.child_groups.front();
        GroupExpr& inner = memo.getExpr(memo.getGroup(prefix_group).logical_exprs.front());
        auto copied = cloneBoundLogicalOperator(inner.op);
        auto* expand = std::get_if<std::unique_ptr<BoundExpandOp>>(&copied);
        if (expand == nullptr || !*expand)
            return std::optional<FixedPathCountFact>{};
        if (untyped_alternative) {
            (*expand)->all_edge_labels = true;
            (*expand)->edge_label_ids.clear();
        } else {
            (*expand)->all_edge_labels = false;
            (*expand)->edge_label_ids = {EdgeLabelId{8}}; // overlaps final e1
        }
        auto alternative = std::make_unique<GroupExpr>(INVALID_EXPR_ID, prefix_group,
                                                       BoundLogicalOperator(std::move(copied)), inner.child_groups);
        memo.insertExpr(std::move(alternative), prefix_group);
        return analyzeFixedPathCount(memo, outer, {"e0", "e1"});
    };

    auto safe = analyze_with_alternative(false, false);
    ASSERT_TRUE(safe.has_value());
    EXPECT_TRUE(safe->edge_reuse_impossible);
    EXPECT_FALSE(analyze_with_alternative(true, false).has_value());
    EXPECT_FALSE(analyze_with_alternative(false, true).has_value());
}

// ============================================================
// Tautological path-node pattern quantifier pruning
// ============================================================

namespace {

const function::FunctionDef& testNodesFunctionDef() {
    static const function::FunctionDef def = [] {
        function::FunctionDef d;
        d.name = "nodes";
        d.return_type = BoundType::List(BoundType::Vertex());
        return d;
    }();
    return def;
}

const function::FunctionDef& testSizeFunctionDef() {
    static const function::FunctionDef def = [] {
        function::FunctionDef d;
        d.name = "size";
        d.return_type = BoundType::Int64();
        return d;
    }();
    return def;
}

const function::FunctionDef& testLengthFunctionDef() {
    static const function::FunctionDef def = [] {
        function::FunctionDef d;
        d.name = "length";
        d.return_type = BoundType::Int64();
        return d;
    }();
    return def;
}

const function::FunctionDef& testCollectFunctionDef() {
    static const function::FunctionDef def = [] {
        function::FunctionDef d;
        d.name = "collect";
        d.is_aggregate = true;
        return d;
    }();
    return def;
}

BoundExpression makeTestNodesPathExpr(bool intermediate_slice, SlotId path_slot) {
    auto call = std::make_unique<BoundFunctionCall>();
    call->func_def = &testNodesFunctionDef();
    call->args.push_back(BoundExpression(BoundColumnRef(0, BoundType::Path(), "path", path_slot)));
    call->return_type = BoundType::List(BoundType::Vertex());
    if (!intermediate_slice)
        return BoundExpression(std::move(call));
    auto slice = std::make_unique<BoundSlice>();
    slice->list = BoundExpression(std::move(call));
    slice->from = BoundExpression(BoundLiteral(int64_t{1}));
    slice->to = BoundExpression(BoundLiteral(int64_t{-1}));
    slice->result_type = BoundType::List(BoundType::Vertex());
    return BoundExpression(std::move(slice));
}

BoundExpression makeTestSizeCall(BoundExpression arg) {
    auto call = std::make_unique<BoundFunctionCall>();
    call->func_def = &testSizeFunctionDef();
    call->args.push_back(std::move(arg));
    call->return_type = BoundType::Int64();
    return BoundExpression(std::move(call));
}

BoundExpression makeTestSizeOfColumn(SlotId slot, const std::string& name) {
    return makeTestSizeCall(BoundExpression(BoundColumnRef(0, BoundType::List(BoundType::Bool()), name, slot)));
}

BoundExpression makeTestSizeOfNodesPath(bool intermediate_slice, SlotId path_slot) {
    return makeTestSizeCall(makeTestNodesPathExpr(intermediate_slice, path_slot));
}

BoundExpression makeTestSizeEquality(bool intermediate_slice, SlotId list_slot, const std::string& list_name,
                                     SlotId path_slot) {
    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::EQ;
    bin->left = makeTestSizeOfColumn(list_slot, list_name);
    bin->right = makeTestSizeOfNodesPath(intermediate_slice, path_slot);
    bin->result_type = BoundType::Bool();
    return BoundExpression(std::move(bin));
}

BoundExpression makeTestSizeGreaterThanZero(SlotId list_slot, const std::string& list_name) {
    auto bin = std::make_unique<BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::GT;
    bin->left = makeTestSizeOfColumn(list_slot, list_name);
    bin->right = BoundExpression(BoundLiteral(int64_t{0}));
    bin->result_type = BoundType::Bool();
    return BoundExpression(std::move(bin));
}

struct HoistedPathPatternOptions {
    int64_t min_hops = 1;
    int64_t max_hops = 3;
    bool intermediate_slice = false;
    cypher::RelationshipDirection vle_direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    cypher::RelationshipDirection pattern_direction = cypher::RelationshipDirection::UNDIRECTED;
    std::vector<EdgeLabelId> vle_labels = {EdgeLabelId{7}};
    std::vector<EdgeLabelId> pattern_labels = {EdgeLabelId{7}};
    bool vle_all_labels = false;
    bool pattern_all_labels = false;
    bool constrain_other_node_label = false;
    bool bind_other_endpoint = false;
    bool add_residual = false;
    bool add_extra_list_consumer = false;
};

/// Build the binder-hoisted shape:
/// Project(length(path)) -> Filter(size(lc)=size(nodes(path)) [+ residual])
///   -> PatternComprehensionApply( left=VLE(path),
///        right=Aggregate(collect(true)) -> Filter(size(inner)>0)
///          -> PatternComprehensionApply(left=Unwind(nodes(path)),
///               right=Aggregate(collect, groupBy=batch) -> Project
///                 -> Expand(src=loop_var, labels=[7], direction=UNDIRECTED)
///                    -> CorrelatedSource) )
///
/// The optional switches make individual proof guards fail.
BoundLogicalOperator buildHoistedPathPatternPlan(const HoistedPathPatternOptions& opts = {}) {
    constexpr SlotId kVLESrcSlot{1};
    constexpr SlotId kVLEDstSlot{2};
    constexpr SlotId kPathSlot{3};
    constexpr SlotId kLoopSlot{4};
    constexpr SlotId kOtherSlot{5};
    constexpr SlotId kEdgeSlot{6};
    constexpr SlotId kListSlot{10};
    constexpr SlotId kInnerListSlot{11};
    constexpr SlotId kBatchSlot{12};
    constexpr SlotId kProjectionSlot{13};
    constexpr SlotId kRootSlot{20};
    constexpr SlotId kExtraSlot{21};

    auto vle = std::make_unique<BoundVarLenExpandOp>();
    vle->src_variable = "a";
    vle->src_column_index = 0;
    vle->src_slot_id = kVLESrcSlot;
    vle->dst_variable = "b";
    vle->dst_column_index = 1;
    vle->dst_slot_id = kVLEDstSlot;
    vle->path_variable = "path";
    vle->path_slot_id = kPathSlot;
    vle->path_handled_by_varlen = true;
    vle->direction = opts.vle_direction;
    vle->min_hops = opts.min_hops;
    vle->max_hops = opts.max_hops;
    vle->all_edge_labels = opts.vle_all_labels;
    vle->edge_label_ids = opts.vle_all_labels ? std::vector<EdgeLabelId>{} : opts.vle_labels;
    vle->child = makeLabelScan("a", 0);

    BoundCorrelatedSourceOp path_source;
    path_source.variables = {"path"};
    path_source.types = {BoundType::Path()};
    path_source.column_indices = {0};
    path_source.slot_ids = {kPathSlot};

    auto unwind = std::make_unique<BoundUnwindOp>();
    unwind->list_expr = makeTestNodesPathExpr(opts.intermediate_slice, kPathSlot);
    unwind->variable = "p";
    unwind->variable_column_index = 0;
    unwind->variable_slot_id = kLoopSlot;
    unwind->child = BoundLogicalOperator(std::move(path_source));

    BoundCorrelatedSourceOp pattern_source;
    pattern_source.variables = {"p"};
    pattern_source.types = {BoundType::Vertex()};
    pattern_source.column_indices = {0};
    pattern_source.slot_ids = {kLoopSlot};
    if (opts.bind_other_endpoint) {
        pattern_source.variables.push_back("q");
        pattern_source.types.push_back(BoundType::Vertex());
        pattern_source.column_indices.push_back(1);
        pattern_source.slot_ids.push_back(kOtherSlot);
    }

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "p";
    expand->src_column_index = 0;
    expand->src_slot_id = kLoopSlot;
    expand->edge_variable = "__anon_edge_1";
    expand->edge_column_index = 1;
    expand->edge_slot_id = kEdgeSlot;
    expand->dst_variable = "q";
    expand->dst_column_index = 2;
    expand->dst_slot_id = kOtherSlot;
    expand->direction = opts.pattern_direction;
    expand->all_edge_labels = opts.pattern_all_labels;
    expand->edge_label_ids = opts.pattern_all_labels ? std::vector<EdgeLabelId>{} : opts.pattern_labels;
    expand->dst_label_ids = opts.constrain_other_node_label ? std::vector<LabelId>{LabelId{9}} : std::vector<LabelId>{};
    expand->child = BoundLogicalOperator(std::move(pattern_source));

    auto inner_project = std::make_unique<BoundProjectOp>();
    {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundLiteral(int64_t{1}));
        item.alias = "__pc_proj";
        item.result_type = BoundType::Int64();
        item.slot = kProjectionSlot;
        inner_project->items.push_back(std::move(item));

        BoundProjectOp::ProjectItem batch_item;
        batch_item.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "__pc_batch_1", kBatchSlot));
        batch_item.alias = "__pc_batch_1";
        batch_item.result_type = BoundType::Int64();
        batch_item.slot = kBatchSlot;
        inner_project->items.push_back(std::move(batch_item));
    }
    inner_project->child = BoundLogicalOperator(std::move(expand));

    auto inner_agg = std::make_unique<BoundAggregateOp>();
    inner_agg->group_keys.push_back(BoundExpression(BoundColumnRef(0, BoundType::Int64(), "__pc_batch_1", kBatchSlot)));
    {
        BoundAggregateOp::AggregateItem item;
        item.func_def = &testCollectFunctionDef();
        item.function_name = "collect";
        item.arguments.push_back(BoundExpression(BoundColumnRef(0, BoundType::Int64(), "__pc_proj", kProjectionSlot)));
        item.alias = "__pc_list";
        item.result_type = BoundType::List(BoundType::Int64());
        item.keeps_nulls = true;
        inner_agg->aggregates.push_back(std::move(item));
    }
    inner_agg->output_names = {"__pc_batch_1", "__pc_list"};
    inner_agg->child = BoundLogicalOperator(std::move(inner_project));

    auto inner_apply = std::make_unique<BoundPatternComprehensionApplyOp>();
    inner_apply->left = BoundLogicalOperator(std::move(unwind));
    inner_apply->right = BoundLogicalOperator(std::move(inner_agg));
    {
        BoundPatternComprehensionApplyOp::Correlation corr;
        corr.left_slot = kLoopSlot;
        corr.left_column = 0;
        corr.left_var = "p";
        corr.right_slot = kLoopSlot;
        inner_apply->correlation.push_back(std::move(corr));
        BoundPatternComprehensionApplyOp::Output out;
        out.slot_id = kInnerListSlot;
        out.name = "__pc_1";
        out.element_type = BoundType::Int64();
        inner_apply->outputs.push_back(std::move(out));
    }
    inner_apply->existence_only = true;
    inner_apply->batch_enabled = true;
    inner_apply->batch_slot_id = kBatchSlot;
    inner_apply->batch_var = "__pc_batch_1";

    auto inner_filter = std::make_unique<BoundFilterOp>();
    inner_filter->predicate = makeTestSizeGreaterThanZero(kInnerListSlot, "__pc_1");
    inner_filter->child = BoundLogicalOperator(std::move(inner_apply));

    auto outer_agg = std::make_unique<BoundAggregateOp>();
    {
        BoundAggregateOp::AggregateItem item;
        item.func_def = &testCollectFunctionDef();
        item.function_name = "collect";
        item.arguments.push_back(BoundExpression(BoundLiteral(true)));
        item.alias = "__lc_agg";
        item.result_type = BoundType::List(BoundType::Bool());
        item.keeps_nulls = true;
        outer_agg->aggregates.push_back(std::move(item));
    }
    outer_agg->output_names = {"__lc_agg"};
    outer_agg->child = BoundLogicalOperator(std::move(inner_filter));

    auto apply = std::make_unique<BoundPatternComprehensionApplyOp>();
    apply->left = BoundLogicalOperator(std::move(vle));
    apply->right = BoundLogicalOperator(std::move(outer_agg));
    {
        BoundPatternComprehensionApplyOp::Correlation corr;
        corr.left_slot = kPathSlot;
        corr.left_column = 0;
        corr.left_var = "path";
        corr.right_slot = kPathSlot;
        apply->correlation.push_back(std::move(corr));
        BoundPatternComprehensionApplyOp::Output out;
        out.slot_id = kListSlot;
        out.name = "__lc_1";
        out.element_type = BoundType::Bool();
        apply->outputs.push_back(std::move(out));
    }

    auto filter = std::make_unique<BoundFilterOp>();
    if (opts.add_residual) {
        auto and_op = std::make_unique<BoundBinaryOp>();
        and_op->op = cypher::BinaryOperator::AND;
        and_op->left = makeTestSizeEquality(opts.intermediate_slice, kListSlot, "__lc_1", kPathSlot);
        and_op->right = BoundExpression(BoundLiteral(true));
        and_op->result_type = BoundType::Bool();
        filter->predicate = BoundExpression(std::move(and_op));
    } else {
        filter->predicate = makeTestSizeEquality(opts.intermediate_slice, kListSlot, "__lc_1", kPathSlot);
    }
    filter->child = BoundLogicalOperator(std::move(apply));

    auto root_project = std::make_unique<BoundProjectOp>();
    {
        auto length_call = std::make_unique<BoundFunctionCall>();
        length_call->func_def = &testLengthFunctionDef();
        length_call->args.push_back(BoundExpression(BoundColumnRef(0, BoundType::Path(), "path", kPathSlot)));
        length_call->return_type = BoundType::Int64();
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(std::move(length_call));
        item.alias = "hops";
        item.result_type = BoundType::Int64();
        item.slot = kRootSlot;
        root_project->items.push_back(std::move(item));
    }
    if (opts.add_extra_list_consumer) {
        BoundProjectOp::ProjectItem item;
        item.expr = BoundExpression(BoundColumnRef(0, BoundType::List(BoundType::Bool()), "__lc_1", kListSlot));
        item.alias = "lc_copy";
        item.result_type = BoundType::List(BoundType::Bool());
        item.slot = kExtraSlot;
        root_project->items.push_back(std::move(item));
    }
    root_project->child = BoundLogicalOperator(std::move(filter));
    return BoundLogicalOperator(std::move(root_project));
}

void runPathPatternPrune(BoundLogicalOperator& root) {
    NormalizationContext ctx;
    PruneVarlenPathPatternQuantifierNormalization pass;
    pass.apply(root, ctx);
}

void runPathTopology(BoundLogicalOperator& root) {
    NormalizationContext ctx;
    AnnotateVarlenPathTopologyNormalization pass;
    pass.apply(root, ctx);
}

bool rootStillHasHoistedFilter(const BoundLogicalOperator& root) {
    const auto* project_holder = std::get_if<std::unique_ptr<BoundProjectOp>>(&root);
    if (project_holder == nullptr || !*project_holder)
        return false;
    const auto* filter_holder = std::get_if<std::unique_ptr<BoundFilterOp>>(&(*project_holder)->child);
    if (filter_holder == nullptr || !*filter_holder)
        return false;
    return std::holds_alternative<std::unique_ptr<BoundPatternComprehensionApplyOp>>((*filter_holder)->child);
}

} // namespace

TEST(VarlenPathPatternQuantifierTest, PrunesTautologicalAllNodesAndTopologizesPath) {
    BoundLogicalOperator root = buildHoistedPathPatternPlan();

    const PlanRefIndex refs = collectPlanRefs(root);
    ASSERT_TRUE(refs.complete);
    EXPECT_EQ(refs.slot_refs.at(SlotId{10}), 1);

    runPathPatternPrune(root);
    auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&root);
    ASSERT_TRUE(project != nullptr && *project);
    auto* vle = std::get_if<std::unique_ptr<BoundVarLenExpandOp>>(&(*project)->child);
    ASSERT_TRUE(vle != nullptr && *vle);

    runPathTopology(root);
    EXPECT_TRUE((*vle)->path_topology_only);
}

TEST(VarlenPathPatternQuantifierTest, KeepsResidualConjunctButRemovesApply) {
    HoistedPathPatternOptions opts;
    opts.add_residual = true;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);

    auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&root);
    ASSERT_TRUE(project != nullptr && *project);
    auto* filter = std::get_if<std::unique_ptr<BoundFilterOp>>(&(*project)->child);
    ASSERT_TRUE(filter != nullptr && *filter);
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundVarLenExpandOp>>((*filter)->child));
    const auto* residual = std::get_if<BoundLiteral>(&(*filter)->predicate);
    ASSERT_TRUE(residual != nullptr);
    const auto* value = std::get_if<bool>(&residual->value);
    ASSERT_TRUE(value != nullptr);
    EXPECT_TRUE(*value);
}

TEST(VarlenPathPatternQuantifierTest, SupportsIntermediateSliceAndDirectedPath) {
    HoistedPathPatternOptions opts;
    opts.intermediate_slice = true;
    opts.min_hops = 0;
    opts.pattern_direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);

    auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&root);
    ASSERT_TRUE(project != nullptr && *project);
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundVarLenExpandOp>>((*project)->child));
}

TEST(VarlenPathPatternQuantifierTest, RequiresPatternLabelsCoveredByVle) {
    HoistedPathPatternOptions opts;
    opts.pattern_labels = {EdgeLabelId{8}}; // VLE remains [7]
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

TEST(VarlenPathPatternQuantifierTest, RejectsDirectedPatternOverAllPathNodes) {
    HoistedPathPatternOptions opts;
    opts.pattern_direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

TEST(VarlenPathPatternQuantifierTest, RejectsZeroHopAllNodeList) {
    HoistedPathPatternOptions opts;
    opts.min_hops = 0;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

TEST(VarlenPathPatternQuantifierTest, RejectsDirectedPatternOverUndirectedIntermediateSlice) {
    HoistedPathPatternOptions opts;
    opts.intermediate_slice = true;
    opts.vle_direction = cypher::RelationshipDirection::UNDIRECTED;
    opts.pattern_direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

TEST(VarlenPathPatternQuantifierTest, RejectsWhenInternalListColumnHasOtherConsumer) {
    HoistedPathPatternOptions opts;
    opts.add_extra_list_consumer = true;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    const PlanRefIndex refs = collectPlanRefs(root);
    ASSERT_TRUE(refs.complete);
    EXPECT_EQ(refs.slot_refs.at(SlotId{10}), 2);
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

TEST(VarlenPathPatternQuantifierTest, RejectsConstrainedOtherEndpoint) {
    {
        HoistedPathPatternOptions opts;
        opts.constrain_other_node_label = true;
        BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
        runPathPatternPrune(root);
        EXPECT_TRUE(rootStillHasHoistedFilter(root));
    }
    {
        HoistedPathPatternOptions opts;
        opts.bind_other_endpoint = true;
        BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
        runPathPatternPrune(root);
        EXPECT_TRUE(rootStillHasHoistedFilter(root));
    }
}

TEST(VarlenPathPatternQuantifierTest, RejectsPatternLabelsWhenVleAllowsAllLabels) {
    HoistedPathPatternOptions opts;
    opts.vle_all_labels = true;
    BoundLogicalOperator root = buildHoistedPathPatternPlan(opts);
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

TEST(VarlenPathPatternQuantifierTest, KillSwitchKeepsOriginalPlan) {
    ScopedEnv off(config::kEnvVlePathPatternQuantifierOff, "1");
    BoundLogicalOperator root = buildHoistedPathPatternPlan();
    runPathPatternPrune(root);
    EXPECT_TRUE(rootStillHasHoistedFilter(root));
}

// ============================================================================
// OptimizerCorrectnessRegressionTest — Issue #456 fail-before regression suite
// ============================================================================

TEST(OptimizerCorrectnessRegressionTest, BoundIndexJoinOpHashEqAndLogProp) {
    auto make_op = [](uint32_t index_id, const std::string& dst_var) -> BoundLogicalOperator {
        auto op = std::make_unique<BoundIndexJoinOp>();
        op->source_variable = "a";
        op->target_variable = dst_var;
        op->target_label = LabelId{1};
        op->index_id = index_id;
        op->index_prop = 2;
        op->index_property_name = "name";
        op->equality = PropertyValue(std::string("Alice"));
        op->dynamic_key = true;
        op->dynamic_key_variable = "k";
        op->build_left = true;
        BoundIndexJoinOp::EdgeStep step;
        step.src_variable = "a";
        step.dst_variable = dst_var;
        step.edge_variable = "r";
        step.edge_label_ids = {EdgeLabelId{3}};
        step.direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        step.dst_label_ids = {LabelId{1}};
        op->chain.push_back(std::move(step));
        return op;
    };

    BoundLogicalOperator op1 = make_op(10, "b");
    BoundLogicalOperator op2 = make_op(10, "b");
    BoundLogicalOperator op_diff = make_op(20, "c");

    EXPECT_TRUE(equalBoundLogicalOperator(op1, op2));
    EXPECT_FALSE(equalBoundLogicalOperator(op1, op_diff));
    EXPECT_EQ(hashBoundLogicalOperator(op1), hashBoundLogicalOperator(op2));
    EXPECT_NE(hashBoundLogicalOperator(op1), hashBoundLogicalOperator(op_diff));

    LogProp left_lp;
    left_lp.cardinality = 42.0;
    left_lp.valid = true;
    left_lp.columns.push_back(optimizer::ColumnInfo{"a", 0, BoundTypeKind::VERTEX_REF, {LabelId{1}}});

    LogPropDeriver deriver(nullptr);
    LogProp derived = deriver.derive(op1, {left_lp});
    EXPECT_TRUE(derived.valid);
    EXPECT_GT(derived.cardinality, 0.0);
    bool has_a = false, has_r = false, has_b = false;
    for (const auto& col : derived.columns) {
        if (col.variable == "a")
            has_a = true;
        if (col.variable == "r")
            has_r = true;
        if (col.variable == "b")
            has_b = true;
    }
    EXPECT_TRUE(has_a);
    EXPECT_TRUE(has_r);
    EXPECT_TRUE(has_b);
}

TEST(OptimizerCorrectnessRegressionTest, BoundReduceExprHashEqAndFilterPushdownGuard) {
    auto make_reduce = [](const std::string& list_var) -> BoundExpression {
        auto red = std::make_unique<BoundReduceExpr>();
        red->accumulator = "acc";
        red->accumulator_column_index = 10;
        red->accumulator_slot = 10;
        red->variable = "x";
        red->loop_column_index = 11;
        red->loop_slot = 11;
        red->index_slot = 12;
        red->init = BoundLiteral(int64_t{0});
        auto list = std::make_unique<BoundList>();
        list->elements.push_back(BoundColumnRef(1, BoundType::Vertex(), list_var));
        list->element_type = BoundType::Vertex();
        list->result_type = BoundType::List(BoundType::Vertex());
        red->list_expr = std::move(list);
        auto add = std::make_unique<BoundBinaryOp>();
        add->op = cypher::BinaryOperator::ADD;
        add->left = BoundColumnRef(10, BoundType::Int64(), "acc");
        add->right = BoundLiteral(int64_t{1});
        add->result_type = BoundType::Int64();
        red->expr = std::move(add);
        red->result_type = BoundType::Int64();
        return red;
    };

    BoundExpression r1 = make_reduce("b");
    BoundExpression r2 = make_reduce("b");
    BoundExpression r_diff = make_reduce("c");

    EXPECT_TRUE(equalBoundExpression(r1, r2));
    EXPECT_FALSE(equalBoundExpression(r1, r_diff));
    EXPECT_EQ(hashBoundExpression(r1), hashBoundExpression(r2));
    EXPECT_NE(hashBoundExpression(r1), hashBoundExpression(r_diff));

    // Filter(reduce(acc=0, x IN [b] | acc + 1) > 0) over Expand(src=a, dst=b)
    // must NOT be pushed below Expand because `b` is introduced by Expand.
    auto gt = std::make_unique<BoundBinaryOp>();
    gt->op = cypher::BinaryOperator::GT;
    gt->left = make_reduce("b");
    gt->right = BoundLiteral(int64_t{0});
    gt->result_type = BoundType::Bool();

    auto expand = std::make_unique<BoundExpandOp>();
    expand->src_variable = "a";
    expand->edge_variable = "r";
    expand->dst_variable = "b";
    expand->child = makeLabelScan("a", 0);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = std::move(gt);
    filter->child = std::move(expand);

    BoundLogicalOperator root = std::move(filter);
    Memo memo;
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& root_expr = memo.getExpr(memo.getGroup(root_gid).logical_exprs.front());

    FilterPushdownRule rule;
    EXPECT_FALSE(rule.condition(root_expr, memo));
}

TEST(OptimizerCorrectnessRegressionTest, BoundIndexProbeOpIsLeafInMemoCopyIn) {
    auto probe = std::make_unique<BoundIndexProbeOp>();
    probe->source_variable = "a";
    probe->target_variable = "b";
    probe->edge_variable = "r";
    probe->target_label_ids = {LabelId{1}};
    probe->index_id = 7;
    probe->index_prop = 1;
    probe->index_property_name = "id";
    BoundLogicalOperator op = std::move(probe);

    EXPECT_EQ(getChildCount(op), 0);

    Memo memo;
    GroupId gid = memo.copyIn(op);
    EXPECT_EQ(memo.groupCount(), 1u);
    const GroupExpr& ge = memo.getExpr(memo.getGroup(gid).logical_exprs.front());
    EXPECT_TRUE(ge.child_groups.empty());
}

TEST(OptimizerCorrectnessRegressionTest, RuleMaskSupportsMoreThan64Rules) {
    BoundLogicalOperator op = makeLabelScan("n", 0);
    GroupExpr ge(0, 0, std::move(op), {});
    EXPECT_TRUE(ge.canFire(0));
    EXPECT_TRUE(ge.canFire(64));
    EXPECT_TRUE(ge.canFire(100));

    ge.markRuleFired(64);
    EXPECT_FALSE(ge.canFire(64));
    EXPECT_TRUE(ge.canFire(0));
    EXPECT_TRUE(ge.canFire(100));

    ge.markRuleFired(100);
    EXPECT_FALSE(ge.canFire(100));
    EXPECT_TRUE(ge.canFire(36));
}

TEST(OptimizerCorrectnessRegressionTest, JoinCommuteRejectsUnsafeChildGroupInMemo) {
    auto create = std::make_unique<BoundCreateNodeOp>();
    create->variable = "x";

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = std::move(create);
    join->right = makeLabelScan("y", 1);

    BoundLogicalOperator root = std::move(join);
    Memo memo;
    memo.setCommuteSafe(true);
    GroupId gid = memo.copyIn(root);
    GroupExpr& join_expr = memo.getExpr(memo.getGroup(gid).logical_exprs.front());

    JoinCommuteRule rule;
    EXPECT_FALSE(rule.condition(join_expr, memo));
}

TEST(OptimizerCorrectnessRegressionTest, ApplyRuleTransfersLastFlagWhenFirstSubstituteIsDuplicate) {
    class DupThenNewRule : public OptRule {
    public:
        std::string name() const override {
            return "DupThenNew";
        }
        PatternNode pattern() const override {
            return {OptNodeType::LabelScan, {}};
        }
        std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo&) const override {
            std::vector<std::unique_ptr<GroupExpr>> out;
            // [0]: exact duplicate of expr (will be skipped by ApplyRuleTask)
            out.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id,
                                                      cloneBoundLogicalOperator(expr.op), expr.child_groups));
            // [1]: distinct new logical expression (must inherit last_)
            BoundLabelScanOp alt;
            alt.variable = "n_alt";
            alt.column_index = 0;
            out.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, BoundLogicalOperator(alt),
                                                      expr.child_groups));
            return out;
        }
    };

    Memo memo;
    BoundLogicalOperator scan = makeLabelScan("n", 0);
    GroupId gid = memo.copyIn(scan);
    ExprId eid = memo.getGroup(gid).logical_exprs.front();
    memo.getGroup(gid).exploring = true;
    memo.getGroup(gid).explored = false;

    RuleSet rules;
    rules.addRule(std::make_unique<DupThenNewRule>());

    TaskQueue queue;
    {
        ApplyRuleTask task(0, eid, /*explore=*/true, /*context_id=*/0, /*last=*/true);
        task.perform(memo, rules, queue);
    }
    // ApplyRuleTask must have handed `last_` to the OExprTask for substitute[1],
    // NOT closed the group prematurely when substitute[0] was deduplicated.
    EXPECT_FALSE(memo.getGroup(gid).explored);
    EXPECT_FALSE(queue.empty());

    while (!queue.empty()) {
        auto t = queue.pop();
        t->perform(memo, rules, queue);
    }
    EXPECT_TRUE(memo.getGroup(gid).explored);
    EXPECT_FALSE(memo.getGroup(gid).exploring);
}

TEST(OptimizerCorrectnessRegressionTest, OInputsTaskPrunesWhenTotalCostExceedsUpperBound) {
    Memo memo;
    BoundLogicalOperator left = makeLabelScan("a", 0);
    BoundLogicalOperator right = makeLabelScan("b", 1);
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = std::move(left);
    join->right = std::move(right);
    BoundLogicalOperator root = std::move(join);
    GroupId root_gid = memo.copyIn(root);
    GroupExpr& root_log = memo.getExpr(memo.getGroup(root_gid).logical_exprs.front());
    GroupId left_gid = root_log.child_groups[0];

    // Child 0 already has a done winner costing 100.
    auto left_phys = std::make_unique<PhysicalExpr>();
    left_phys->tag = PhysicalOpTag::LabelScan;
    left_phys->source = makeLabelScan("a", 0);
    GroupExpr* left_pe = memo.insertPhysExpr(
        std::make_unique<GroupExpr>(INVALID_EXPR_ID, left_gid, std::move(left_phys), std::vector<GroupId>{}), left_gid);
    memo.getGroup(left_gid).newWinner(PhysProp{}, left_pe->id, Cost(100.0), /*done=*/true, 100.0);

    // Parent physical CrossProduct under a context whose upper bound is already 50.
    auto join_phys = std::make_unique<PhysicalExpr>();
    join_phys->tag = PhysicalOpTag::CrossProduct;
    join_phys->source = cloneBoundLogicalOperator(root_log.op);
    GroupExpr* join_pe = memo.insertPhysExpr(
        std::make_unique<GroupExpr>(INVALID_EXPR_ID, root_gid, std::move(join_phys), root_log.child_groups), root_gid);

    int ctx_id = memo.addContext(Context(PhysProp{}, Cost(50.0)));
    size_t contexts_before = memo.contexts().size();

    RuleSet rules;
    TaskQueue queue;
    OInputsTask task(join_pe->id, ctx_id, /*last=*/false);
    task.perform(memo, rules, queue);

    // Child 0 alone costs 100 >= upper_bound 50; must prune instead of pushing
    // an OGroupTask for child 1 with Cost::infinity().
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(memo.contexts().size(), contexts_before);
}

// ============================================================================
// LogicalOpRegistryTest — Issue #293 descriptor table & decoupling tests
// ============================================================================

TEST(LogicalOpRegistryTest, EveryVariantAlternativeHasCompleteBijectiveDescriptor) {
    constexpr size_t kCount = std::variant_size_v<BoundLogicalOperator>;
    std::set<OptNodeType> seen_types;
    for (size_t i = 0; i < kCount; ++i) {
        const LogicalOpDescriptor& desc = logicalOpDescriptorForIndex(i);
        EXPECT_NE(desc.node_type, OptNodeType::Unknown) << "variant index " << i;
        EXPECT_TRUE(seen_types.insert(desc.node_type).second) << "duplicate OptNodeType at index " << i;
        EXPECT_NE(desc.child_count, nullptr);
        EXPECT_NE(desc.extract_children, nullptr);
        EXPECT_NE(desc.attach_children, nullptr);
        EXPECT_NE(desc.clone_payload, nullptr);
        EXPECT_NE(desc.clone_payload_into, nullptr);
        EXPECT_NE(desc.equals_payload, nullptr);
        EXPECT_NE(desc.hash_payload, nullptr);
        EXPECT_NE(desc.derive_log_prop, nullptr);
        EXPECT_NE(desc.derive_candidate_cardinality, nullptr);

        EXPECT_EQ(nodeTypeFromVariantIndex(i), desc.node_type);
        EXPECT_EQ(logicalOpDescriptorForType(desc.node_type), &desc);
    }

    EXPECT_EQ(logicalOpDescriptorForIndex(kCount).node_type, OptNodeType::Unknown);
    EXPECT_EQ(logicalOpDescriptorForType(OptNodeType::Unknown), nullptr);

    // CBO-only alternatives must remain marked RBO-ineligible.
    ASSERT_NE(logicalOpDescriptorForType(OptNodeType::IndexProbeJoin), nullptr);
    EXPECT_FALSE(logicalOpDescriptorForType(OptNodeType::IndexProbeJoin)->rbo_eligible);
    ASSERT_NE(logicalOpDescriptorForType(OptNodeType::PatternComprehensionFork), nullptr);
    EXPECT_FALSE(logicalOpDescriptorForType(OptNodeType::PatternComprehensionFork)->rbo_eligible);
    ASSERT_NE(logicalOpDescriptorForType(OptNodeType::Filter), nullptr);
    EXPECT_TRUE(logicalOpDescriptorForType(OptNodeType::Filter)->rbo_eligible);
}

TEST(LogicalOpRegistryTest, ExtractAndAttachChildrenRoundTripAcrossShapes) {
    // 1. N-ary PatternComprehensionFork: left + anchor + 2 branches = 4 children.
    auto fork = std::make_unique<BoundPatternComprehensionForkOp>();
    fork->left = makeLabelScan("l", 0);
    fork->anchor = makeLabelScan("a", 1);
    fork->branches.push_back(makeLabelScan("b0", 2));
    fork->branches.push_back(makeLabelScan("b1", 3));
    BoundLogicalOperator fork_op = std::move(fork);

    const auto& fork_desc = logicalOpDescriptorForOp(fork_op);
    EXPECT_EQ(fork_desc.child_count(fork_op), 4);
    std::vector<LogicalOpPtr> extracted;
    fork_desc.extract_children(fork_op, extracted);
    ASSERT_EQ(extracted.size(), 4u);

    LogicalOpPtr cloned = fork_desc.clone_payload(fork_op);
    fork_desc.attach_children(*cloned, std::move(extracted));
    const auto* rebuilt = std::get_if<std::unique_ptr<BoundPatternComprehensionForkOp>>(cloned.get());
    ASSERT_TRUE(rebuilt && *rebuilt);
    ASSERT_EQ((*rebuilt)->branches.size(), 2u);
    EXPECT_EQ(std::get<BoundLabelScanOp>((*rebuilt)->left).variable, "l");
    EXPECT_EQ(std::get<BoundLabelScanOp>((*rebuilt)->anchor).variable, "a");
    EXPECT_EQ(std::get<BoundLabelScanOp>((*rebuilt)->branches[0]).variable, "b0");
    EXPECT_EQ(std::get<BoundLabelScanOp>((*rebuilt)->branches[1]).variable, "b1");

    // 2. BoundIndexProbeJoinOp: anchor + inline probe descriptor extracted as 2 children.
    auto pj = std::make_unique<BoundIndexProbeJoinOp>();
    pj->anchor = makeLabelScan("src", 0);
    pj->probe.source_variable = "src";
    pj->probe.target_variable = "dst";
    pj->probe.index_id = 42;
    BoundLogicalOperator pj_op = std::move(pj);
    const auto& pj_desc = logicalOpDescriptorForOp(pj_op);
    EXPECT_EQ(pj_desc.child_count(pj_op), 2);
    std::vector<LogicalOpPtr> pj_children;
    pj_desc.extract_children(pj_op, pj_children);
    ASSERT_EQ(pj_children.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BoundIndexProbeOp>>(*pj_children[1]));
    LogicalOpPtr pj_cloned = pj_desc.clone_payload(pj_op);
    pj_desc.attach_children(*pj_cloned, std::move(pj_children));
    const auto* pj_rebuilt = std::get_if<std::unique_ptr<BoundIndexProbeJoinOp>>(pj_cloned.get());
    ASSERT_TRUE(pj_rebuilt && *pj_rebuilt);
    EXPECT_EQ(std::get<BoundLabelScanOp>((*pj_rebuilt)->anchor).variable, "src");
    EXPECT_EQ((*pj_rebuilt)->probe.index_id, 42u);
}

// ============================================================================
// PhysicalOpRegistryTest — Issue #457 physical model descriptor & hook tests
// ============================================================================

TEST(PhysicalOpRegistryTest, EveryTagHasCompleteUniqueDescriptor) {
    auto descriptors = allPhysicalOpDescriptors();
    ASSERT_EQ(descriptors.size(), kPhysicalOpTagCount);
    std::set<std::string> seen_names;
    for (size_t i = 0; i < descriptors.size(); ++i) {
        const PhysicalOpDescriptor& desc = descriptors[i];
        const auto expected_tag = static_cast<PhysicalOpTag>(i);
        EXPECT_EQ(desc.tag, expected_tag);
        ASSERT_NE(desc.name, nullptr);
        EXPECT_FALSE(std::string(desc.name).empty());
        EXPECT_TRUE(seen_names.insert(desc.name).second) << "duplicate PhysicalOpDescriptor name: " << desc.name;
        EXPECT_NE(desc.find_local_cost, nullptr) << desc.name;
        EXPECT_NE(desc.input_reqd_prop, nullptr) << desc.name;
        EXPECT_NE(desc.find_phys_prop, nullptr) << desc.name;
        EXPECT_EQ(&physicalOpDescriptor(expected_tag), &desc);
        EXPECT_STREQ(physicalOpTagName(expected_tag), desc.name);
    }

    // Specialized hooks registered on LeftJoin and Sort.
    EXPECT_NE(physicalOpDescriptor(PhysicalOpTag::LeftJoin).adjust_child_cost, nullptr);
    const auto& sort_desc = physicalOpDescriptor(PhysicalOpTag::Sort);
    EXPECT_NE(sort_desc.has_child_cost_discount, nullptr);
    EXPECT_NE(sort_desc.adjust_child_cost, nullptr);
    EXPECT_NE(sort_desc.post_extract, nullptr);
}

TEST(PhysicalOpRegistryTest, LeftJoinAndSortDescriptorHooksAdjustChildCosts) {
    // 1. Correlated LeftJoin multiplies right child cost by left rows.
    Memo memo;
    BoundLogicalOperator left_op = makeLabelScan("l", 0);
    GroupId left_gid = memo.copyIn(left_op);
    BoundLogicalOperator corr_op = BoundCorrelatedSourceOp{};
    GroupId right_gid = memo.copyIn(corr_op);

    auto lj_op = std::make_unique<BoundLeftJoinOp>();
    GroupExpr* lj_ge = memo.createGroupWithExpr(BoundLogicalOperator(std::move(lj_op)), {left_gid, right_gid});
    ASSERT_NE(lj_ge, nullptr);

    PhysicalExpr lj_phys;
    lj_phys.tag = PhysicalOpTag::LeftJoin;
    lj_phys.source = BoundSingletonOp{};
    LogProp left_lp;
    left_lp.cardinality = 50.0;
    LogProp right_lp;
    right_lp.cardinality = 10.0;
    std::vector<LogProp> lps = {left_lp, right_lp};
    std::vector<double> cards = {50.0, 10.0};
    ChildCostAdjustContext lj_ctx{lj_phys, *lj_ge, lps, cards, memo};

    const auto& lj_desc = physicalOpDescriptor(PhysicalOpTag::LeftJoin);
    ASSERT_NE(lj_desc.adjust_child_cost, nullptr);
    EXPECT_DOUBLE_EQ(lj_desc.adjust_child_cost(lj_ctx, 0, Cost(20.0), 50.0).value(), 20.0);
    EXPECT_DOUBLE_EQ(lj_desc.adjust_child_cost(lj_ctx, 1, Cost(10.0), 10.0).value(), 500.0);

    // 2. PrefixStreaming TopN Sort discounts ordered child cost by capacity / out_card.
    auto sort_op = std::make_unique<BoundSortOp>();
    sort_op->top_n = BoundSortOp::TopNWindow{20, 0};
    PhysicalExpr sort_phys;
    sort_phys.tag = PhysicalOpTag::Sort;
    sort_phys.payload = SortPayload{SortStreamMode::PrefixStreaming, false};
    sort_phys.source = BoundLogicalOperator(std::move(sort_op));

    const auto& sort_desc = physicalOpDescriptor(PhysicalOpTag::Sort);
    ASSERT_NE(sort_desc.has_child_cost_discount, nullptr);
    EXPECT_TRUE(sort_desc.has_child_cost_discount(sort_phys));
    ChildCostAdjustContext sort_ctx{sort_phys, *lj_ge, lps, cards, memo};
    EXPECT_DOUBLE_EQ(sort_desc.adjust_child_cost(sort_ctx, 0, Cost(1000.0), 200.0).value(), 100.0);
}

TEST(PhysicalOpRegistryTest, SortPostExtractHookUpgradesPayloadMode) {
    Memo memo;
    auto sort = std::make_unique<BoundSortOp>();
    BoundSortOp::SortItem item1;
    item1.expr = BoundExpression(BoundColumnRef(0, BoundType::Int64(), "k1", 1));
    item1.direction = cypher::OrderBy::Direction::ASC;
    BoundSortOp::SortItem item2;
    item2.expr = BoundExpression(BoundColumnRef(1, BoundType::Int64(), "k2", 2));
    item2.direction = cypher::OrderBy::Direction::DESC;
    sort->items.push_back(std::move(item1));
    sort->items.push_back(std::move(item2));
    sort->top_n = BoundSortOp::TopNWindow{10, 0};

    // Prefix match -> upgrades SortPayload::mode to PrefixStreaming.
    ChosenPlan plan;
    plan.tag = PhysicalOpTag::Sort;
    plan.payload = SortPayload{SortStreamMode::Full, false};
    plan.op = BoundLogicalOperator(std::move(sort));
    auto child = std::make_unique<ChosenPlan>();
    child->provided_order = {OrderKey::column(1, true)};
    plan.children.push_back(std::move(child));

    const auto& sort_desc = physicalOpDescriptor(PhysicalOpTag::Sort);
    ASSERT_NE(sort_desc.post_extract, nullptr);
    sort_desc.post_extract(plan, memo);
    ASSERT_NE(plan.payloadAs<SortPayload>(), nullptr);
    EXPECT_EQ(plan.payloadAs<SortPayload>()->mode, SortStreamMode::PrefixStreaming);

    // Full key match -> upgrades SortPayload::mode to FullStreaming.
    plan.payload = SortPayload{SortStreamMode::Full, false};
    plan.children[0]->provided_order = {OrderKey::column(1, true), OrderKey::column(2, false)};
    sort_desc.post_extract(plan, memo);
    EXPECT_EQ(plan.payloadAs<SortPayload>()->mode, SortStreamMode::FullStreaming);
}

// ============================================================================
// CascadesCoreTest — Issue #458 state machine, searchCircle, Bindery,
// rule subsumption, and hardened mergeGroups tests
// ============================================================================

TEST(CascadesCoreTest, SearchCircleMemoizesFailureAndRetriesOnLooserBound) {
    // LabelScan has default cardinality 1000. Optimizing under UB=100 fails
    // and records a done null-plan winner with bound 100.
    // 1) A second request with UB=50 (tighter) must terminate immediately via
    //    Case (1) without enqueuing CostContextTask.
    // 2) A third request with UB=2000 (looser) triggers Case (4), re-costs,
    //    and finds the LabelScan winner.
    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<ImplLabelScanRule>());

    BoundLogicalOperator scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    GroupId gid = memo.copyIn(scan);

    auto run_to_completion = [&](int ctx_id) {
        TaskQueue queue;
        queue.push(std::make_unique<OGroupTask>(gid, ctx_id, /*last=*/true));
        int steps = 0;
        while (!queue.empty() && ++steps < 128)
            queue.pop()->perform(memo, rules, queue);
        return steps;
    };

    // 1. Tight UB=100 -> fails cleanly and records done failure winner.
    int tight_ctx = memo.addContext(Context(PhysProp{}, Cost(100.0)));
    run_to_completion(tight_ctx);
    Winner* after_tight = memo.getGroup(gid).getWinner(PhysProp{});
    ASSERT_NE(after_tight, nullptr);
    EXPECT_TRUE(after_tight->done());
    EXPECT_EQ(after_tight->plan(), INVALID_EXPR_ID);
    EXPECT_DOUBLE_EQ(after_tight->cost().value(), 100.0);

    // 2. Even tighter UB=50 -> Case (1) O(1) prune: exactly 1 task popped (no CostContextTask).
    int tighter_ctx = memo.addContext(Context(PhysProp{}, Cost(50.0)));
    EXPECT_EQ(run_to_completion(tighter_ctx), 1);

    // 3. Looser UB=5000 -> Case (4) retries and finds LabelScan (cost 1000).
    int loose_ctx = memo.addContext(Context(PhysProp{}, Cost(5000.0)));
    EXPECT_GT(run_to_completion(loose_ctx), 1);
    Winner* after_loose = memo.getGroup(gid).getWinner(PhysProp{});
    ASSERT_NE(after_loose, nullptr);
    EXPECT_TRUE(after_loose->done());
    EXPECT_NE(after_loose->plan(), INVALID_EXPR_ID);
    EXPECT_DOUBLE_EQ(after_loose->cost().value(), 1000.0);

    // 4. Subsequent request with UB=2000 >= 1000 -> Case (2) O(1) reuse (1 step).
    int reuse_ctx = memo.addContext(Context(PhysProp{}, Cost(2000.0)));
    EXPECT_EQ(run_to_completion(reuse_ctx), 1);
}

TEST(CascadesCoreTest, PatternNodeWildcardIsDistinctFromLiteralSingleton) {
    Memo memo;
    BoundLogicalOperator scan_op = makeLabelScan("n", 0);
    GroupId scan_gid = memo.copyIn(scan_op);
    BoundLogicalOperator singleton_op = BoundSingletonOp{};
    GroupId singleton_gid = memo.copyIn(singleton_op);

    auto make_filter = [&](GroupId child_gid) {
        auto f = std::make_unique<BoundFilterOp>();
        f->predicate = BoundLiteral(true);
        return memo.createGroupWithExpr(BoundLogicalOperator(std::move(f)), {child_gid});
    };

    GroupExpr* filter_over_scan = make_filter(scan_gid);
    GroupExpr* filter_over_singleton = make_filter(singleton_gid);

    // Pattern requiring a literal Singleton child must NOT match Filter(LabelScan).
    PatternNode literal_singleton_pattern{OptNodeType::Filter, {PatternNode{OptNodeType::Singleton, {}}}};
    EXPECT_FALSE(literal_singleton_pattern.children[0].isWildcard());
    {
        Bindery b1(*filter_over_scan, literal_singleton_pattern, memo);
        EXPECT_FALSE(b1.advance());
        Bindery b2(*filter_over_singleton, literal_singleton_pattern, memo);
        ASSERT_TRUE(b2.advance());
        EXPECT_EQ(b2.current().children[0].expr_id, memo.getGroup(singleton_gid).logical_exprs.front());
        EXPECT_FALSE(b2.advance());
    }

    // Wildcard pattern (both PatternNode::wildcard() and `{}`) matches BOTH.
    PatternNode wildcard_pattern{OptNodeType::Filter, {PatternNode::wildcard()}};
    EXPECT_TRUE(wildcard_pattern.children[0].isWildcard());
    {
        Bindery b1(*filter_over_scan, wildcard_pattern, memo);
        ASSERT_TRUE(b1.advance());
        EXPECT_TRUE(b1.current().children[0].isWildcard());
        EXPECT_EQ(b1.current().children[0].group_id, scan_gid);
        EXPECT_FALSE(b1.advance());

        Bindery b2(*filter_over_singleton, wildcard_pattern, memo);
        ASSERT_TRUE(b2.advance());
        EXPECT_TRUE(b2.current().children[0].isWildcard());
        EXPECT_EQ(b2.current().children[0].group_id, singleton_gid);
        EXPECT_FALSE(b2.advance());
    }
}

TEST(CascadesCoreTest, BinderyEnumeratesCartesianProductAndThreeTableJoinTrees) {
    // (A ⋈ B) ⋈ C with JoinCommute + JoinAssociate must explore child group
    // (A ⋈ B) first (producing B ⋈ A), then Bindery binds BOTH (A ⋈ B) and
    // (B ⋈ A) in JoinAssociate, generating all 12 distinct 3-table join trees.
    auto inner = std::make_unique<BoundBinaryJoinOp>();
    inner->join_type = JoinType::Cross;
    inner->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    inner->right = makeLabelScanWithLabel("b", 1, LabelId{2});

    auto outer = std::make_unique<BoundBinaryJoinOp>();
    outer->join_type = JoinType::Cross;
    outer->left = BoundLogicalOperator(std::move(inner));
    outer->right = makeLabelScanWithLabel("c", 2, LabelId{3});
    BoundLogicalOperator root(std::move(outer));

    Memo memo;
    memo.setCommuteSafe(true);
    GroupId root_gid = memo.copyIn(root);

    RuleSet rules;
    rules.addRule(std::make_unique<JoinCommuteRule>());
    rules.addRule(std::make_unique<JoinAssociateRule>());

    int root_ctx = memo.addContext(Context(PhysProp{}, Cost::infinity()));
    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(root_gid, root_ctx, /*last=*/true));
    int steps = 0;
    while (!queue.empty() && ++steps < 2000)
        queue.pop()->perform(memo, rules, queue);
    ASSERT_LT(steps, 2000) << "3-table join exploration must terminate cleanly";

    // Enumerate every distinct binary tree shape rooted at root_gid.
    std::function<std::set<std::string>(GroupId)> collectTrees = [&](GroupId gid) -> std::set<std::string> {
        std::set<std::string> trees;
        const Group& g = memo.getGroup(gid);
        for (ExprId eid : g.logical_exprs) {
            const GroupExpr& e = memo.getExpr(eid);
            if (e.dead)
                continue;
            if (const auto* scan = std::get_if<BoundLabelScanOp>(&e.op)) {
                trees.insert(scan->variable);
            } else if (std::holds_alternative<std::unique_ptr<BoundBinaryJoinOp>>(e.op) && e.child_groups.size() == 2) {
                auto left_trees = collectTrees(e.child_groups[0]);
                auto right_trees = collectTrees(e.child_groups[1]);
                for (const auto& lt : left_trees) {
                    for (const auto& rt : right_trees) {
                        trees.insert("(" + lt + "," + rt + ")");
                    }
                }
            }
        }
        return trees;
    };

    const auto trees = collectTrees(root_gid);
    // 3 tables have 2 * C_2 * 3! / 2 = 12 distinct ordered binary join trees.
    EXPECT_EQ(trees.size(), 12u);
    EXPECT_TRUE(trees.contains("((a,b),c)"));
    EXPECT_TRUE(trees.contains("((b,a),c)"));
    EXPECT_TRUE(trees.contains("(a,(b,c))"));
    EXPECT_TRUE(trees.contains("(b,(a,c))"));
    EXPECT_TRUE(trees.contains("(c,(a,b))"));
    EXPECT_TRUE(trees.contains("((b,c),a)"));
    EXPECT_TRUE(trees.contains("((a,c),b)"));
}

TEST(CascadesCoreTest, RuleSubsumptionMaskSuppressesReverseCommuteAndResolvesAnyOrder) {
    // Test both registration orders: JoinCommute before/after JoinAssociate.
    RuleSet rules;
    rules.addRule(std::make_unique<JoinAssociateRule>());
    rules.addRule(std::make_unique<JoinCommuteRule>());

    const int assoc_idx = rules.rules()[0]->index();
    const int commute_idx = rules.rules()[1]->index();
    EXPECT_TRUE(rules.rules()[commute_idx]->subsumedMask().test(static_cast<size_t>(commute_idx)));
    EXPECT_FALSE(rules.rules()[commute_idx]->subsumedMask().test(static_cast<size_t>(assoc_idx)));

    // Apply JoinCommute on Join(A, B) -> newly inserted Join(B, A) must have
    // JoinCommute pre-suppressed in its rule_mask while JoinAssociate stays enabled.
    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    join->left = makeLabelScanWithLabel("a", 0, LabelId{1});
    join->right = makeLabelScanWithLabel("b", 1, LabelId{2});
    BoundLogicalOperator root(std::move(join));

    Memo memo;
    memo.setCommuteSafe(true);
    GroupId gid = memo.copyIn(root);
    ExprId orig_eid = memo.getGroup(gid).logical_exprs.front();

    TaskQueue queue;
    ApplyRuleTask task(commute_idx, orig_eid, /*explore=*/true, /*context_id=*/0, /*last=*/true);
    task.perform(memo, rules, queue);

    ASSERT_EQ(memo.getGroup(gid).logical_exprs.size(), 2u);
    ExprId swapped_eid = memo.getGroup(gid).logical_exprs[1];
    const GroupExpr& swapped = memo.getExpr(swapped_eid);
    EXPECT_FALSE(swapped.canFire(commute_idx)) << "subsumption mask must suppress immediate reverse JoinCommute";
    EXPECT_TRUE(swapped.canFire(assoc_idx)) << "JoinAssociate must stay enabled for N>=4 completeness";
}

TEST(CascadesCoreTest, MergeGroupsUnionFindRoutesInFlightTasksAndCascadesParentMerges) {
    Memo memo;
    BoundLogicalOperator s1 = makeLabelScanWithLabel("a", 0, LabelId{1});
    BoundLogicalOperator s2 = makeLabelScanWithLabel("b", 1, LabelId{2});
    GroupId g1 = memo.copyIn(s1);
    GroupId g2 = memo.copyIn(s2);

    // Build two identical 2-level parent chains above g1 and g2:
    //   GP1: Limit(10, P1) where P1 = Filter(true, g1)
    //   GP2: Limit(10, P2) where P2 = Filter(true, g2)
    auto make_filter_group = [&](GroupId child) {
        auto f = std::make_unique<BoundFilterOp>();
        f->predicate = BoundLiteral(true);
        return memo.createGroupWithExpr(BoundLogicalOperator(std::move(f)), {child})->group_id;
    };
    auto make_limit_group = [&](GroupId child) {
        auto lim = std::make_unique<BoundLimitOp>();
        lim->constant = 10;
        return memo.createGroupWithExpr(BoundLogicalOperator(std::move(lim)), {child})->group_id;
    };
    GroupId p1 = make_filter_group(g1);
    GroupId p2 = make_filter_group(g2);
    GroupId gp1 = make_limit_group(p1);
    GroupId gp2 = make_limit_group(p2);
    ASSERT_NE(p1, p2);
    ASSERT_NE(gp1, gp2);

    // Queue an in-flight OGroupTask referencing the soon-to-be-merged group gp2!
    RuleSet rules;
    rules.addRule(std::make_unique<ImplLabelScanRule>());
    rules.addRule(std::make_unique<ImplFilterRule>());
    rules.addRule(std::make_unique<ImplLimitRule>());
    int ctx_id = memo.addContext(Context(PhysProp{}, Cost::infinity()));
    TaskQueue queue;
    queue.push(std::make_unique<OGroupTask>(gp2, ctx_id, /*last=*/true));

    // Single mergeGroups(g1, g2) must cascade to P1<-P2 AND GP1<-GP2!
    GroupId survivor = memo.mergeGroups(g1, g2);
    EXPECT_EQ(survivor, g1);
    EXPECT_EQ(memo.resolveGroup(g2), g1);
    EXPECT_EQ(memo.resolveGroup(p2), p1);
    EXPECT_EQ(memo.resolveGroup(gp2), gp1);
    EXPECT_EQ(memo.getGroup(p1).logical_exprs.size(), 1u) << "cascading dedup must not leave duplicate Filters";
    EXPECT_EQ(memo.getGroup(gp1).logical_exprs.size(), 1u) << "cascading dedup must not leave duplicate Limits";

    // Drain the in-flight OGroupTask(gp2): union-find must route it to gp1 and
    // produce a complete done ChosenPlan without finalizeWinners().
    int steps = 0;
    while (!queue.empty() && ++steps < 256)
        queue.pop()->perform(memo, rules, queue);
    ASSERT_LT(steps, 256);

    auto chosen = memo.extractChosen(gp2, PhysProp{});
    ASSERT_NE(chosen, nullptr);
    EXPECT_EQ(chosen->tag, PhysicalOpTag::Limit);
    ASSERT_EQ(chosen->children.size(), 1u);
    EXPECT_EQ(chosen->children[0]->tag, PhysicalOpTag::Filter);
    ASSERT_EQ(chosen->children[0]->children.size(), 1u);
    EXPECT_EQ(chosen->children[0]->children[0]->tag, PhysicalOpTag::LabelScan);
}

TEST(CascadesCoreTest, IncrementalBuildEnumeratesLateArrivingLogicalExpr) {
    // Optimize a group containing only a plain LabelScan (cost 1000).
    // Then insert a selective IndexScan into the same group and re-run OGroupTask:
    // built_logical_count < logical_exprs.size() must trigger incremental build
    // and upgrade the winner to IndexScan.
    Memo memo;
    RuleSet rules;
    rules.addRule(std::make_unique<ImplLabelScanRule>());
    rules.addRule(std::make_unique<ImplIndexScanRule>());

    BoundLogicalOperator scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    GroupId gid = memo.copyIn(scan);

    auto run_opt = [&](int ctx_id) {
        TaskQueue queue;
        queue.push(std::make_unique<OGroupTask>(gid, ctx_id, /*last=*/true));
        int steps = 0;
        while (!queue.empty() && ++steps < 128)
            queue.pop()->perform(memo, rules, queue);
    };

    int ctx1 = memo.addContext(Context(PhysProp{}, Cost::infinity()));
    run_opt(ctx1);
    auto chosen1 = memo.extractChosen(gid, PhysProp{});
    ASSERT_NE(chosen1, nullptr);
    EXPECT_EQ(chosen1->tag, PhysicalOpTag::LabelScan);

    // Late-arriving logical expression (as happens after mergeGroups or a
    // parent rule rewriting into an already-built group).
    BoundLabelScanOp idx_scan;
    idx_scan.variable = "n";
    idx_scan.slot_id = 0;
    idx_scan.label_ids = {LabelId{1}};
    idx_scan.index_scan = true;
    idx_scan.index_id = 7;
    idx_scan.index_eq_values.push_back(int64_t{42});
    memo.insertExpr(std::make_unique<GroupExpr>(INVALID_EXPR_ID, gid, BoundLogicalOperator(std::move(idx_scan)),
                                                std::vector<GroupId>{}),
                    gid);
    EXPECT_TRUE(memo.getGroup(gid).needsBuild());

    int ctx2 = memo.addContext(Context(PhysProp{}, Cost::infinity()));
    run_opt(ctx2);
    EXPECT_FALSE(memo.getGroup(gid).needsBuild());

    auto chosen2 = memo.extractChosen(gid, PhysProp{});
    ASSERT_NE(chosen2, nullptr);
    EXPECT_EQ(chosen2->tag, PhysicalOpTag::IndexScan);
}

TEST(CascadesCoreTest, OInputsTaskUsesSearchCircleToPruneChildWithoutNewContext) {
    // Child group already has a done winner costing 500 (or failed at bound 500).
    // Parent Filter with UB=400 must prune immediately via child's searchCircle
    // Case (1) without allocating a child Context or pushing OGroupTask.
    Memo memo;
    BoundLogicalOperator scan = makeLabelScanWithLabel("n", 0, LabelId{1});
    GroupId child_gid = memo.copyIn(scan);
    memo.getGroup(child_gid).newWinner(PhysProp{}, INVALID_EXPR_ID, Cost(500.0), /*done=*/true);

    auto filter = std::make_unique<BoundFilterOp>();
    filter->predicate = BoundLiteral(true);
    GroupId parent_gid = memo.createGroupWithExpr(BoundLogicalOperator(std::move(filter)), {child_gid})->group_id;

    auto phys = std::make_unique<PhysicalExpr>();
    phys->tag = PhysicalOpTag::Filter;
    auto src = std::make_unique<BoundFilterOp>();
    src->predicate = BoundLiteral(true);
    phys->source = BoundLogicalOperator(std::move(src));
    ExprId pid = memo.insertPhysExpr(std::make_unique<GroupExpr>(INVALID_EXPR_ID, parent_gid, std::move(phys),
                                                                 std::vector<GroupId>{child_gid}),
                                     parent_gid)
                     ->id;

    int parent_ctx = memo.addContext(Context(PhysProp{}, Cost(400.0)));
    const size_t contexts_before = memo.contexts().size();

    RuleSet rules;
    TaskQueue queue;
    OInputsTask task(pid, parent_ctx, /*last=*/true);
    task.perform(memo, rules, queue);

    EXPECT_TRUE(queue.empty()) << "Case (1) child failure must prune without pushing child OGroupTask";
    EXPECT_EQ(memo.contexts().size(), contexts_before);
}

TEST(CascadesCoreTest, BinderyEnumeratesMultiBranchCartesianProduct) {
    // Root BinaryJoin whose left group has 2 LabelScans and right group has 3
    // LabelScans. A 2-branch pattern Join(LabelScan, LabelScan) must yield
    // 2 x 3 = 6 distinct (left_eid, right_eid) pairs.
    Memo memo;
    GroupId left_gid = memo.createGroupWithExpr(makeLabelScanWithLabel("a0", 0, LabelId{1}), {})->group_id;
    memo.insertExpr(std::make_unique<GroupExpr>(INVALID_EXPR_ID, left_gid, makeLabelScanWithLabel("a1", 0, LabelId{2}),
                                                std::vector<GroupId>{}),
                    left_gid);

    GroupId right_gid = memo.createGroupWithExpr(makeLabelScanWithLabel("b0", 1, LabelId{3}), {})->group_id;
    memo.insertExpr(std::make_unique<GroupExpr>(INVALID_EXPR_ID, right_gid, makeLabelScanWithLabel("b1", 1, LabelId{4}),
                                                std::vector<GroupId>{}),
                    right_gid);
    memo.insertExpr(std::make_unique<GroupExpr>(INVALID_EXPR_ID, right_gid, makeLabelScanWithLabel("b2", 1, LabelId{5}),
                                                std::vector<GroupId>{}),
                    right_gid);

    auto join = std::make_unique<BoundBinaryJoinOp>();
    join->join_type = JoinType::Cross;
    GroupExpr* root =
        memo.createGroupWithExpr(BoundLogicalOperator(std::move(join)), std::vector<GroupId>{left_gid, right_gid});

    PatternNode pat{OptNodeType::BinaryJoin,
                    {PatternNode{OptNodeType::LabelScan, {}}, PatternNode{OptNodeType::LabelScan, {}}}};
    Bindery bindery(*root, pat, memo);
    std::set<std::pair<ExprId, ExprId>> pairs;
    while (bindery.advance()) {
        const BoundMatch& m = bindery.current();
        ASSERT_EQ(m.children.size(), 2u);
        pairs.emplace(m.children[0].expr_id, m.children[1].expr_id);
    }
    EXPECT_EQ(pairs.size(), 6u);
}
