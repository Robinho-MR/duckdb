#include "duckdb/optimizer/topn_optimizer.hpp"

#include "duckdb/common/limits.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/execution/operator/join/join_filter_pushdown.hpp"
#include "duckdb/optimizer/join_filter_pushdown_optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"

namespace duckdb {

TopN::TopN(ClientContext &context_p) : context(context_p) {
}

namespace {

bool IsFiniteConstant(const Expression &expr, const LogicalType &type) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &value = expr.Cast<BoundConstantExpression>().GetValue();
	return !value.IsNull() && value.type() == type && Value::IsFinite(value.GetValue<double>());
}

//! The input x of "x + c", "c + x" or "x - c" for a finite FLOAT or DOUBLE constant c, else nullptr. Floating-point
//! rounding keeps the order of x: rows that x orders apart either keep their order or become ties. NULL and NaN stay
//! where they are.
optional_ptr<const Expression> GetOrderPreservingInput(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &type = expr.GetReturnType();
	if (type.id() != LogicalTypeId::FLOAT && type.id() != LogicalTypeId::DOUBLE) {
		return nullptr;
	}
	auto &call = expr.Cast<BoundFunctionExpression>();
	auto &function = call.Function();
	auto &catalog = function.GetCatalogName();
	auto &schema = function.GetSchemaName();
	if ((!catalog.empty() && !(catalog == SYSTEM_CATALOG)) || (!schema.empty() && !(schema == DEFAULT_SCHEMA))) {
		return nullptr;
	}
	auto &children = call.GetChildren();
	if (children.size() != 2 || children[0]->GetReturnType() != type || children[1]->GetReturnType() != type) {
		return nullptr;
	}
	const auto &name = function.GetName().GetIdentifierName();
	if ((name == "+" || name == "-") && IsFiniteConstant(*children[1], type)) {
		return children[0].get();
	}
	if (name == "+" && IsFiniteConstant(*children[0], type)) {
		return children[1].get();
	}
	return nullptr;
}

} // namespace

bool TopN::NormalizeOrderKey(LogicalTopN &op) {
	// only the last key: ties of an earlier key are broken by the keys after it
	auto &order = op.orders.back();
	auto &child = *op.children[0];
	if (order.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    child.type != LogicalOperatorType::LOGICAL_PROJECTION) {
		auto input = GetOrderPreservingInput(*order.expression);
		if (!input) {
			return false;
		}
		while (auto next = GetOrderPreservingInput(*input)) {
			input = next;
		}
		order.expression = input->Copy();
		return true;
	}
	// the key is usually a column of the projection below: order by a new column, as others may use the old one
	auto &projection = child.Cast<LogicalProjection>();
	auto &binding = order.expression->Cast<BoundColumnRefExpression>().Binding();
	const auto column = binding.column_index.GetIndex();
	if (binding.table_index != projection.table_index || column >= projection.expressions.size()) {
		return false;
	}
	auto input = GetOrderPreservingInput(*projection.expressions[column]);
	if (!input) {
		return false;
	}
	while (auto next = GetOrderPreservingInput(*input)) {
		input = next;
	}
	auto key = input->Copy();
	auto type = key->GetReturnType();
	projection.expressions.push_back(std::move(key));
	const ColumnBinding key_binding(projection.table_index, ProjectionIndex(projection.expressions.size() - 1));
	order.expression = make_uniq<BoundColumnRefExpression>(std::move(type), key_binding);
	return true;
}

bool TopN::CanOptimize(LogicalOperator &op, optional_ptr<ClientContext> context) {
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();

		if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE) {
			// we need LIMIT to be present AND be a constant value for us to be able to use Top-N
			return false;
		}
		if (limit.offset_val.Type() == LimitNodeType::EXPRESSION_VALUE) {
			// we need offset to be either not set (i.e. limit without offset) OR have offset be
			return false;
		}

		auto child_op = op.children[0].get();
		if (context) {
			// estimate child cardinality if the context is available
			child_op->EstimateCardinality(*context);
		}

		if (child_op->has_estimated_cardinality) {
			// only check if we should switch to full sorting if we have estimated cardinality
			auto constant_limit = limit.limit_val.GetConstantValue();
			if (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE) {
				constant_limit += limit.offset_val.GetConstantValue();
			}
			if (!TopNHeap::CanOptimize(constant_limit, child_op->estimated_cardinality)) {
				return false;
			}
		}

		while (child_op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			D_ASSERT(!child_op->children.empty());
			child_op = child_op->children[0].get();
		}

		return child_op->type == LogicalOperatorType::LOGICAL_ORDER_BY;
	}
	return false;
}

shared_ptr<DynamicFilterData> TopN::PushDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child,
                                                               ColumnBinding binding, const LogicalType &type,
                                                               bool nulls_first, ExpressionType comparison_type) {
	vector<JoinFilterPushdownBinding> columns;
	JoinFilterPushdownBinding column;
	column.probe_column_index = binding;
	columns.push_back(std::move(column));
	vector<PushdownFilterTarget> pushdown_targets;
	JoinFilterPushdownOptimizer::GetPushdownFilterTargets(child, columns, pushdown_targets);
	if (pushdown_targets.empty()) {
		// no pushdown targets
		return nullptr;
	}
	for (auto &target : pushdown_targets) {
		auto &pushed_column = target.columns[0];
		if (pushed_column.mode != JoinFilterPushdownMode::RECONSTRUCT_EXPRESSION ||
		    RuntimeFilterCastUtil::RuntimeFilterUsesTryCast(pushed_column) ||
		    RuntimeFilterCastUtil::GetRuntimeFilterInputType(pushed_column, type) != type) {
			// the pushed expression cannot be reconstructed on top of the raw scan value in the sort
			// key's type (e.g. a non-integral cast or a VARIANT in between), or the cast chain is not
			// order-preserving (an explicit TRY_CAST, or a cast that can throw) - bail out
			return nullptr;
		}
		bool preserves_cast_errors = false;
		RuntimeFilterCastUtil::CreateRuntimeFilterInputExpression(context, pushed_column, preserves_cast_errors);
		if (preserves_cast_errors) {
			// the reconstructed expression can raise an error for a row that the filter would otherwise skip
			return nullptr;
		}
	}
	// found pushdown targets! generate dynamic filters
	Value minimum_value = type.InternalType() == PhysicalType::VARCHAR ? Value("") : Value::MinimumValue(type);
	auto filter_data = make_shared_ptr<DynamicFilterData>(comparison_type, std::move(minimum_value));

	for (auto &target : pushdown_targets) {
		auto &get = target.get;
		D_ASSERT(target.columns.size() == 1);
		auto &pushed_column = target.columns[0];
		auto col_binding = pushed_column.probe_column_index;

		// reconstruct the sort key on top of the raw scan column (an order-preserving cast chain,
		// possibly empty), and evaluate the dynamic filter on the reconstructed value so the boundary
		// constant - which is built in the sort key's type - is compared against values in that same
		// type
		bool preserves_cast_errors = false;
		auto filter_input =
		    RuntimeFilterCastUtil::CreateRuntimeFilterInputExpression(context, pushed_column, preserves_cast_errors);
		D_ASSERT(filter_input->GetReturnType() == type);
		D_ASSERT(!preserves_cast_errors);

		// create the actual dynamic filter
		auto pushed_expr = CreateDynamicFilterExpression(filter_data, type, filter_input->Copy());
		if (nulls_first) {
			// rows whose sort key evaluates to NULL must not be dropped by the filter: with
			// NULLS FIRST they can be part of the top-N
			auto or_filter = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR);
			auto is_null =
			    ExpressionFilter::CreateNullCheckExpression(std::move(filter_input), ExpressionType::OPERATOR_IS_NULL);
			or_filter->GetChildrenMutable().push_back(std::move(is_null));
			or_filter->GetChildrenMutable().push_back(std::move(pushed_expr));
			pushed_expr = std::move(or_filter);
		}

		// push the filter into the table scan
		get.table_filters.PushFilter(col_binding.column_index,
		                             make_uniq<ExpressionFilter>(CreateOptionalFilterExpression(
		                                 std::move(pushed_expr), pushed_column.storage_type)));
	}
	return filter_data;
}

void TopN::PushdownDynamicFilters(LogicalTopN &op) {
	// pushdown dynamic filters through the Top-N operator
	bool nulls_first = op.orders[0].null_order == OrderByNullType::NULLS_FIRST;
	auto &type = op.orders[0].expression->GetReturnType();
	if (!TypeIsNumeric(type.InternalType()) && type.id() != LogicalTypeId::VARCHAR) {
		// only supported for numeric and varchar types
		return;
	}
	if (op.orders[0].expression->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
		// we can only pushdown on ORDER BY [col] currently
		return;
	}
	if (op.dynamic_filter) {
		// dynamic filter is already set
		return;
	}
	auto &colref = op.orders[0].expression->Cast<BoundColumnRefExpression>();
	ExpressionType comparison_type;
	if (op.orders[0].type == OrderType::ASCENDING) {
		// for ascending order, we want the lowest N elements, so we filter on C <= [boundary]
		// if we only have a single order clause, we can filter on C < boundary
		comparison_type =
		    op.orders.size() == 1 ? ExpressionType::COMPARE_LESSTHAN : ExpressionType::COMPARE_LESSTHANOREQUALTO;
	} else {
		// for descending order, we want the highest N elements, so we filter on C >= [boundary]
		// if we only have a single order clause, we can filter on C > boundary
		comparison_type =
		    op.orders.size() == 1 ? ExpressionType::COMPARE_GREATERTHAN : ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	}
	// put the filter into the Top-N clause
	op.dynamic_filter =
	    PushDynamicFilterIntoScans(context, *op.children[0], colref.Binding(), type, nulls_first, comparison_type);
}

unique_ptr<LogicalOperator> TopN::Optimize(unique_ptr<LogicalOperator> op) {
	if (CanOptimize(*op, &context)) {
		vector<unique_ptr<LogicalOperator>> projections;

		// traverse operator tree and collect all projection nodes until we reach
		// the order by operator

		auto child = std::move(op->children[0]);
		// collect all projections until we get to the order by
		while (child->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			D_ASSERT(!child->children.empty());
			auto tmp = std::move(child->children[0]);
			projections.push_back(std::move(child));
			child = std::move(tmp);
		}
		D_ASSERT(child->type == LogicalOperatorType::LOGICAL_ORDER_BY);
		auto &order_by = child->Cast<LogicalOrder>();

		// Move order by operator into children of limit operator
		op->children[0] = std::move(child);

		auto &limit = op->Cast<LogicalLimit>();
		auto limit_val = limit.limit_val.GetConstantValue();
		idx_t offset_val = 0;
		if (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE) {
			offset_val = limit.offset_val.GetConstantValue();
		}
		auto topn = make_uniq<LogicalTopN>(std::move(order_by.orders), limit_val, offset_val);
		topn->unpruned_offset = limit.unpruned_offset;
		topn->AddChild(std::move(order_by.children[0]));
		auto cardinality = limit_val;
		if (topn->children[0]->has_estimated_cardinality && topn->children[0]->estimated_cardinality < limit_val) {
			cardinality = topn->children[0]->estimated_cardinality;
		}
		topn->SetEstimatedCardinality(cardinality);
		op = std::move(topn);

		// reconstruct all projection nodes above limit operator
		while (!projections.empty()) {
			auto node = std::move(projections.back());
			node->children[0] = std::move(op);
			op = std::move(node);
			projections.pop_back();
		}
	}
	if (op->type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &top_n = op->Cast<LogicalTopN>();
		if (NormalizeOrderKey(top_n)) {
			normalized_order_keys = true;
		}
		PushdownDynamicFilters(top_n);
	}

	for (auto &child : op->children) {
		child = Optimize(std::move(child));
	}
	return op;
}

} // namespace duckdb
