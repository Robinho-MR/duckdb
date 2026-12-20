#include "duckdb/execution/operator/join/physical_blockwise_nl_join.hpp"
#include "duckdb/execution/operator/join/physical_overlap_join.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"

namespace duckdb {

//! The side of a join an expression over the columns of both of its children is computed from
static JoinSide GetReferenceSide(const Expression &expr, idx_t left_width) {
	JoinSide side = JoinSide::NONE;
	ExpressionIterator::VisitExpression<BoundReferenceExpression>(expr, [&](const BoundReferenceExpression &ref) {
		side = JoinSide::CombineJoinSide(side, ref.Index() < left_width ? JoinSide::LEFT : JoinSide::RIGHT);
	});
	return side;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalAnyJoin &op) {
	// Visit the child nodes.
	D_ASSERT(op.children.size() == 2);
	D_ASSERT(op.condition);

	// the overlap join evaluates the condition only on the pairs whose boxes intersect
	const bool overlap_join_type = op.join_type == JoinType::INNER || op.join_type == JoinType::LEFT ||
	                               op.join_type == JoinType::RIGHT || op.join_type == JoinType::OUTER;
	if (overlap_join_type && !op.condition->IsVolatile() && Settings::Get<EnableOverlapJoinSetting>(context)) {
		const auto left_width = op.children[0]->types.size();
		auto get_side = [&](const Expression &expr) {
			return GetReferenceSide(expr, left_width);
		};
		auto build_key = [&](const Expression &key) {
			return ExpressionIterator::PreorderReplace<BoundReferenceExpression>(
			    key.Copy(),
			    [&](const BoundReferenceExpression &ref) { return ref.WithIndex(ref.Index() - left_width); });
		};
		auto plan = PhysicalOverlapJoin::PlanCondition(context, *op.condition, get_side, build_key);
		if (plan) {
			// the pushdown was set up on the conjunct the join is planned on
			auto &pushdown = op.overlap_pushdown;
			if (pushdown && (pushdown->conjunct_index != plan->conjunct_index ||
			                 pushdown->probe_argument != plan->match.probe_argument)) {
				pushdown.reset();
			}
			const auto expand = plan->match.expand;
			auto &left = CreatePlanRecursive(*op.children[0]);
			auto &right = CreatePlanRecursive(*op.children[1]);
			auto pruned = ExtractPrunedJoinProjection(op, left, right, true, true);
			auto &join = Make<PhysicalOverlapJoin>(op, left, right, std::move(op.condition), op.join_type,
			                                       op.estimated_cardinality, std::move(plan->probe_box),
			                                       std::move(plan->build_box), expand, std::move(pushdown));
			return RestorePrunedJoinProjection(op, join, std::move(pruned));
		}
	}

	auto &left = CreatePlanRecursive(*op.children[0]);
	auto &right = CreatePlanRecursive(*op.children[1]);

	// Create the blockwise NL join, which emits full child layouts.
	auto pruned = ExtractPrunedJoinProjection(op, left, right, true, true);
	auto &join =
	    Make<PhysicalBlockwiseNLJoin>(op, left, right, std::move(op.condition), op.join_type, op.estimated_cardinality);
	return RestorePrunedJoinProjection(op, join, std::move(pruned));
}

} // namespace duckdb
