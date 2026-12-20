#include "duckdb/optimizer/index_order_scan.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/index_scan.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/index_entry.hpp"

namespace duckdb {

namespace {

bool HasOrderedScanCallbacks(const IndexType &index_type) {
	return IndexScan::HasScanCallbacks(index_type) && !index_type.order_strategies.empty();
}

bool AnyOrderedIndexType(ClientContext &context) {
	auto &index_types = DBConfig::GetConfig(context).GetIndexTypes();
	for (auto &registered_type : index_types.GetIndexTypes()) {
		auto index_type = index_types.FindByName(registered_type.name);
		if (index_type && HasOrderedScanCallbacks(*index_type)) {
			return true;
		}
	}
	return false;
}

//! Whether the operator is a filter that filters nothing, e.g. after its conditions were pushed down
bool IsEmptyFilter(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_FILTER && op.expressions.empty() && op.children.size() == 1;
}

//! Rewrites an expression over the output of `child` into one over the output of the first operator below it that is
//! not a projection or an empty filter, which it returns. Returns nullptr if the expression does not resolve.
unique_ptr<Expression> ResolveThroughProjections(const Expression &expr, LogicalOperator &child,
                                                 optional_ptr<LogicalOperator> &below) {
	auto result = expr.Copy();
	reference<LogicalOperator> current = child;
	while (IsEmptyFilter(current.get())) {
		current = *current.get().children[0];
	}
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &projection = current.get().Cast<LogicalProjection>();
		bool resolved = true;
		result = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
		    std::move(result), [&](const BoundColumnRefExpression &ref) -> unique_ptr<Expression> {
			    auto &binding = ref.Binding();
			    const auto column = binding.column_index.GetIndex();
			    if (binding.table_index != projection.table_index || column >= projection.expressions.size()) {
				    resolved = false;
				    return nullptr;
			    }
			    return projection.expressions[column]->Copy();
		    });
		if (!resolved) {
			return nullptr;
		}
		current = *current.get().children[0];
		while (IsEmptyFilter(current.get())) {
			current = *current.get().children[0];
		}
	}
	below = &current.get();
	return result;
}

//! A constant IN list that a SEMI join of the table scan with a constant collection applies: "column IN (values)"
struct ConstantInList {
	//! The filter over the column of the scan, with the values of the collection that are not NULL
	unique_ptr<Expression> filter;
};

//! Matches a SEMI join of a table scan with a one-column constant collection on the equality of a column of the scan
//! with the column of the collection, as DuckDB plans a long IN list of constants. Returns the scan.
optional_ptr<LogicalOperator> MatchConstantInList(LogicalOperator &op, ConstantInList &in_list) {
	if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return nullptr;
	}
	auto &join = op.Cast<LogicalComparisonJoin>();
	if (join.join_type != JoinType::SEMI || join.conditions.size() != 1 || join.children.size() != 2) {
		return nullptr;
	}
	auto &condition = join.conditions[0];
	if (!condition.IsComparison() || condition.GetComparisonType() != ExpressionType::COMPARE_EQUAL) {
		return nullptr;
	}
	// the constants may come through projections
	optional_ptr<LogicalOperator> constants;
	auto rhs = ResolveThroughProjections(condition.GetRHS(), *join.children[1], constants);
	if (join.children[0]->type != LogicalOperatorType::LOGICAL_GET || !rhs ||
	    constants->type != LogicalOperatorType::LOGICAL_CHUNK_GET) {
		return nullptr;
	}
	auto &get = join.children[0]->Cast<LogicalGet>();
	auto &chunk_get = constants->Cast<LogicalColumnDataGet>();
	if (condition.GetLHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    rhs->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	auto &probe = condition.GetLHS().Cast<BoundColumnRefExpression>();
	auto &constant = rhs->Cast<BoundColumnRefExpression>();
	if (probe.Binding().table_index != get.table_index || constant.Binding().table_index != chunk_get.table_index ||
	    probe.GetReturnType() != constant.GetReturnType()) {
		return nullptr;
	}
	if (!chunk_get.collection || chunk_get.collection->ColumnCount() != 1 || chunk_get.GetColumnIds().size() != 1 ||
	    chunk_get.GetColumnIds()[0] != 0 || constant.Binding().column_index.GetIndex() != 0 ||
	    chunk_get.collection->Types()[0] != constant.GetReturnType()) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(probe.Copy());
	for (auto &chunk : chunk_get.collection->Chunks()) {
		for (idx_t row_idx = 0; row_idx < chunk.size(); row_idx++) {
			auto value = chunk.GetValue(0, row_idx);
			if (!value.IsNull()) {
				children.push_back(make_uniq<BoundConstantExpression>(std::move(value)));
			}
		}
	}
	if (children.size() < 2) {
		return nullptr;
	}
	in_list.filter =
	    make_uniq<BoundOperatorExpression>(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN, std::move(children));
	return &get;
}

//! Rewrites an expression over the output of `child` into one over the table scan below it, through projections and
//! a constant IN list, which `in_list` receives
unique_ptr<Expression> ResolveToGet(const Expression &expr, LogicalOperator &child, optional_ptr<LogicalGet> &get,
                                    ConstantInList &in_list) {
	optional_ptr<LogicalOperator> below;
	auto result = ResolveThroughProjections(expr, child, below);
	if (!result) {
		return nullptr;
	}
	if (below->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		// a SEMI join passes the columns of the scan through
		below = MatchConstantInList(*below, in_list);
		if (!below) {
			return nullptr;
		}
	}
	if (below->type != LogicalOperatorType::LOGICAL_GET) {
		return nullptr;
	}
	auto &scan = below->Cast<LogicalGet>();
	bool resolved = true;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(*result, [&](const BoundColumnRefExpression &ref) {
		if (ref.Binding().table_index != scan.table_index) {
			resolved = false;
		}
	});
	if (!resolved) {
		return nullptr;
	}
	get = &scan;
	return result;
}

//! The hint for an order expression over the columns of a table scan
unique_ptr<IndexOrderHint> MakeHint(const Expression &order, const LogicalGet &get, bool descending, idx_t limit) {
	auto hint = make_uniq<IndexOrderHint>();
	auto &column_ids = get.GetColumnIds();
	vector<idx_t> scan_columns;
	bool valid = true;
	hint->expression = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
	    order.Copy(), [&](const BoundColumnRefExpression &ref) -> unique_ptr<Expression> {
		    const auto column = ref.Binding().column_index.GetIndex();
		    if (column >= column_ids.size()) {
			    valid = false;
			    return nullptr;
		    }
		    idx_t position = 0;
		    while (position < scan_columns.size() && scan_columns[position] != column) {
			    position++;
		    }
		    if (position == scan_columns.size()) {
			    scan_columns.push_back(column);
			    hint->columns.push_back(column_ids[column]);
		    }
		    return make_uniq<BoundReferenceExpression>(ref.GetReturnType(), position);
	    });
	if (!valid || hint->columns.empty()) {
		return nullptr;
	}
	hint->descending = descending;
	hint->limit = limit;
	return hint;
}

//! The direction of an aggregate that keeps the rows with the k smallest or largest values of its second argument
bool GetTopKAggregateDirection(const BoundAggregateExpression &aggregate, bool &descending) {
	static const char *const ASCENDING[] = {"min_by", "arg_min", "argmin", "arg_min_nulls_last"};
	static const char *const DESCENDING[] = {"max_by", "arg_max", "argmax", "arg_max_nulls_last"};
	auto name = aggregate.Function().GetName().GetIdentifierName();
	for (auto candidate : ASCENDING) {
		if (StringUtil::CIEquals(name, candidate)) {
			descending = false;
			return true;
		}
	}
	for (auto candidate : DESCENDING) {
		if (StringUtil::CIEquals(name, candidate)) {
			descending = true;
			return true;
		}
	}
	return false;
}

//! The order of a top-k aggregate: every aggregate keeps the rows with the k smallest or largest values of the same
//! expression, with the same k. The order is an expression over the output of `child`.
bool GetTopKAggregateOrder(const LogicalAggregate &aggregate, optional_ptr<const Expression> &order, bool &descending,
                           idx_t &limit) {
	if (aggregate.grouping_sets.size() > 1 || aggregate.expressions.empty()) {
		return false;
	}
	auto &child = *aggregate.children[0];
	for (auto &expr : aggregate.expressions) {
		if (expr->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return false;
		}
		auto &bound = expr->Cast<BoundAggregateExpression>();
		bool aggregate_descending = false;
		auto &children = bound.GetChildren();
		if (!GetTopKAggregateDirection(bound, aggregate_descending) || bound.IsDistinct() || bound.GetFilter() ||
		    bound.GetOrderBys() || (children.size() != 2 && children.size() != 3)) {
			return false;
		}
		idx_t aggregate_limit = 1;
		if (children.size() == 3) {
			optional_ptr<LogicalOperator> below;
			auto k = ResolveThroughProjections(*children[2], child, below);
			if (!k || k->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return false;
			}
			auto &value = k->Cast<BoundConstantExpression>().GetValue();
			if (value.IsNull() || !value.type().IsIntegral()) {
				return false;
			}
			auto k_value = value.DefaultTryCastAs(LogicalType::BIGINT);
			if (!k_value || k_value->GetValue<int64_t>() <= 0) {
				return false;
			}
			aggregate_limit = static_cast<idx_t>(k_value->GetValue<int64_t>());
		}
		if (!order) {
			order = children[1].get();
			descending = aggregate_descending;
			limit = aggregate_limit;
		} else if (!order->Equals(*children[1]) || descending != aggregate_descending || limit != aggregate_limit) {
			return false;
		}
	}
	return true;
}

//! Whether the get is a plain scan of a DuckDB table that an index may answer in order
bool IsOrderableScan(const LogicalGet &get) {
	if (!TableScanFunction::IsTableScan(get) || !get.children.empty() || get.extra_info.sample_options) {
		return false;
	}
	auto &bind_data = get.bind_data->Cast<TableScanBindData>();
	return !bind_data.partitions_to_scan && !bind_data.is_create_index && !bind_data.order_hint;
}

//! Whether an index of the table of the scan can produce rows in the order of the hint, as far as the plan can tell.
//! Records the index in the hint for EXPLAIN.
bool FindOrderedIndex(ClientContext &context, const LogicalGet &get, IndexOrderHint &hint) {
	auto &bind_data = get.bind_data->Cast<TableScanBindData>();
	auto &table = bind_data.table.Cast<DuckTableEntry>();
	auto &info = table.GetStorage().GetDataTableInfo();
	auto &indexes = info->GetIndexes();
	if (indexes.Empty()) {
		return false;
	}
	auto &index_types = DBConfig::GetConfig(context).GetIndexTypes();
	if (indexes.HasUnbound()) {
		for (auto &registered_type : index_types.GetIndexTypes()) {
			auto index_type = index_types.FindByName(registered_type.name);
			if (index_type && HasOrderedScanCallbacks(*index_type)) {
				info->BindIndexes(context, registered_type.name, true);
			}
		}
	}
	const auto allow_approximate = Settings::Get<EnableApproximateIndexScanSetting>(context);
	for (auto entry : indexes.BuiltIndexEntries()) {
		if (entry->GetBindState() != IndexBindState::BOUND) {
			continue;
		}
		auto index_type = index_types.FindByName(entry->GetIndexType());
		if (!index_type || !HasOrderedScanCallbacks(*index_type)) {
			continue;
		}
		IndexOrderMatch match;
		{
			auto handle = entry->GetReadHandle<BoundIndex>();
			if (!IndexScan::MatchOrder(context, table.GetColumns(), hint, *index_type, *handle, allow_approximate,
			                           match)) {
				continue;
			}
		}
		hint.index_name = entry->GetName().GetIdentifierName();
		hint.approximate = match.approximate;
		return true;
	}
	return false;
}

//! Marks the column references of an outer argument while the order is turned into a hint
constexpr idx_t OUTER_ARGUMENT_OFFSET = idx_t(1) << 40;

bool ReferencesOnly(const Expression &expr, const column_binding_set_t &bindings, bool &has_reference) {
	bool only = true;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(expr, [&](const BoundColumnRefExpression &ref) {
		has_reference = true;
		if (bindings.find(ref.Binding()) == bindings.end()) {
			only = false;
		}
	});
	return only;
}

//! Replaces the largest parts of the order that read only the outer side by placeholders, and collects them
unique_ptr<Expression> ExtractOuterArguments(unique_ptr<Expression> order, const column_binding_set_t &outer,
                                             vector<unique_ptr<Expression>> &arguments) {
	return ExpressionIterator::PreorderReplace(std::move(order), [&](const Expression &expr) -> unique_ptr<Expression> {
		bool has_reference = false;
		if (expr.IsVolatile() || !ReferencesOnly(expr, outer, has_reference) || !has_reference) {
			return nullptr;
		}
		for (idx_t i = 0; i < arguments.size(); i++) {
			if (arguments[i]->Equals(expr)) {
				return make_uniq<BoundReferenceExpression>(expr.GetReturnType(), OUTER_ARGUMENT_OFFSET + i);
			}
		}
		arguments.push_back(expr.Copy());
		return make_uniq<BoundReferenceExpression>(expr.GetReturnType(), OUTER_ARGUMENT_OFFSET + arguments.size() - 1);
	});
}

//! The hint with NULLs for the outer arguments, to match the order against the indexes before the values are known
unique_ptr<IndexOrderHint> ProbeHint(const IndexOrderHint &hint) {
	auto result = hint.Copy();
	result->expression = ExpressionIterator::PreorderReplace<BoundReferenceExpression>(
	    std::move(result->expression), [&](const BoundReferenceExpression &ref) -> unique_ptr<Expression> {
		    if (ref.Index() < hint.columns.size()) {
			    return nullptr;
		    }
		    return make_uniq<BoundConstantExpression>(Value(ref.GetReturnType()));
	    });
	return result;
}

} // namespace

IndexOrderScan::IndexOrderScan(ClientContext &context, Binder &binder) : context(context), binder(binder) {
}

void IndexOrderScan::Optimize(LogicalOperator &op) {
	if (!AnyOrderedIndexType(context)) {
		return;
	}
	VisitOperator(op);
}

void IndexOrderScan::OptimizeJoins(LogicalOperator &op) {
	if (!AnyOrderedIndexType(context)) {
		return;
	}
	VisitJoins(op);
}

void IndexOrderScan::VisitOperator(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
		TryTopN(op.Cast<LogicalTopN>());
	} else if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		TryAggregate(op.Cast<LogicalAggregate>());
	}
	for (auto &child : op.children) {
		VisitOperator(*child);
	}
}

void IndexOrderScan::VisitJoins(LogicalOperator &op) {
	for (auto &child : op.children) {
		VisitJoins(*child);
	}
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		TryJoin(op.Cast<LogicalAggregate>());
	}
}

void IndexOrderScan::TryTopN(LogicalTopN &top_n) {
	if (top_n.orders.size() != 1 || top_n.orders[0].null_order != OrderByNullType::NULLS_LAST) {
		return;
	}
	auto &order = top_n.orders[0];
	if (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING) {
		return;
	}
	if (top_n.limit > NumericLimits<idx_t>::Maximum() - top_n.offset) {
		return;
	}
	TryAttach(*top_n.children[0], *order.expression, order.type == OrderType::DESCENDING, top_n.limit + top_n.offset);
}

void IndexOrderScan::TryAggregate(LogicalAggregate &aggregate) {
	if (!aggregate.groups.empty()) {
		return;
	}
	optional_ptr<const Expression> order;
	bool descending = false;
	idx_t limit = 0;
	if (!GetTopKAggregateOrder(aggregate, order, descending, limit)) {
		return;
	}
	TryAttach(*aggregate.children[0], *order, descending, limit);
}

bool IndexOrderScan::TryAttach(LogicalOperator &child, const Expression &order, bool descending, idx_t limit) {
	if (limit == 0 || order.IsVolatile()) {
		return false;
	}
	optional_ptr<LogicalGet> get_ptr;
	ConstantInList in_list;
	auto resolved = ResolveToGet(order, child, get_ptr, in_list);
	if (!resolved || !get_ptr) {
		return false;
	}
	auto &get = *get_ptr;
	if (!IsOrderableScan(get)) {
		return false;
	}
	auto hint = MakeHint(*resolved, get, descending, limit);
	if (!hint || !FindOrderedIndex(context, get, *hint)) {
		return false;
	}
	if (in_list.filter) {
		// the scan applies the IN list too, so the first k rows it finds pass the join; the join stays as a recheck
		auto filter = get.BindPushdownExpression(context, *in_list.filter);
		if (!filter) {
			return false;
		}
		get.table_filters.PushFilter(std::move(filter));
	}
	get.bind_data.write().Cast<TableScanBindData>().order_hint = std::move(hint);
	return true;
}

void IndexOrderScan::TryJoin(LogicalAggregate &aggregate) {
	optional_ptr<const Expression> order;
	bool descending = false;
	idx_t limit = 0;
	if (!GetTopKAggregateOrder(aggregate, order, descending, limit) || order->IsVolatile()) {
		return;
	}
	// through projections to a cross product of a table scan with the outer side
	reference<unique_ptr<LogicalOperator>> slot = aggregate.children[0];
	while (slot.get()->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		slot = slot.get()->children[0];
	}
	if (slot.get()->type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
		return;
	}
	optional_ptr<LogicalOperator> below;
	auto resolved_order = ResolveThroughProjections(*order, *aggregate.children[0], below);
	if (!resolved_order) {
		return;
	}
	vector<unique_ptr<Expression>> resolved_groups;
	for (auto &group : aggregate.groups) {
		auto resolved = ResolveThroughProjections(*group, *aggregate.children[0], below);
		if (!resolved || resolved->IsVolatile()) {
			return;
		}
		resolved_groups.push_back(std::move(resolved));
	}

	auto &cross_product = *slot.get();
	for (idx_t inner_idx = 0; inner_idx < 2; inner_idx++) {
		auto &inner = cross_product.children[inner_idx];
		auto &outer = cross_product.children[1 - inner_idx];
		if (inner->type != LogicalOperatorType::LOGICAL_GET || !IsOrderableScan(inner->Cast<LogicalGet>())) {
			continue;
		}
		auto &get = inner->Cast<LogicalGet>();
		column_binding_set_t outer_bindings;
		for (auto &binding : outer->GetColumnBindings()) {
			outer_bindings.insert(binding);
		}
		// the groups depend on the outer row alone, so each holds all pairs of the outer rows it holds
		bool groups_are_outer = true;
		for (auto &group : resolved_groups) {
			bool has_reference = false;
			groups_are_outer = groups_are_outer && ReferencesOnly(*group, outer_bindings, has_reference);
		}
		if (!groups_are_outer) {
			continue;
		}
		vector<unique_ptr<Expression>> arguments;
		auto inner_order = ExtractOuterArguments(resolved_order->Copy(), outer_bindings, arguments);
		auto hint = MakeHint(*inner_order, get, descending, limit);
		if (!hint) {
			continue;
		}
		const auto column_count = hint->columns.size();
		hint->expression = ExpressionIterator::PreorderReplace<BoundReferenceExpression>(
		    std::move(hint->expression), [&](const BoundReferenceExpression &ref) -> unique_ptr<Expression> {
			    if (ref.Index() < OUTER_ARGUMENT_OFFSET) {
				    return nullptr;
			    }
			    return make_uniq<BoundReferenceExpression>(ref.GetReturnType(),
			                                               column_count + ref.Index() - OUTER_ARGUMENT_OFFSET);
		    });
		auto probe = ProbeHint(*hint);
		if (!FindOrderedIndex(context, get, *probe)) {
			continue;
		}
		hint->index_name = probe->index_name;
		hint->approximate = probe->approximate;
		ReplaceWithJoin(aggregate, slot.get(), inner_idx, std::move(hint), std::move(arguments));
		return;
	}
}

void IndexOrderScan::ReplaceWithJoin(LogicalAggregate &aggregate, unique_ptr<LogicalOperator> &cross_product,
                                     idx_t inner_idx, unique_ptr<IndexOrderHint> hint,
                                     vector<unique_ptr<Expression>> arguments) {
	auto get_ptr = std::move(cross_product->children[inner_idx]);
	auto outer = std::move(cross_product->children[1 - inner_idx]);
	auto &get = get_ptr->Cast<LogicalGet>();
	const auto limit = hint->limit;
	const auto argument_count = arguments.size();

	// the input of the join: the arguments of the order, then the columns of the outer side
	outer->ResolveOperatorTypes();
	auto outer_bindings = outer->GetColumnBindings();
	auto &outer_types = outer->types;
	const auto projection_index = binder.GenerateTableIndex();
	vector<unique_ptr<Expression>> expressions;
	vector<LogicalType> argument_types;
	for (auto &argument : arguments) {
		argument_types.push_back(argument->GetReturnType());
		expressions.push_back(std::move(argument));
	}
	ColumnBindingReplacer replacer;
	for (idx_t i = 0; i < outer_bindings.size(); i++) {
		expressions.push_back(make_uniq<BoundColumnRefExpression>(outer_types[i], outer_bindings[i]));
		replacer.replacement_bindings.emplace_back(
		    outer_bindings[i], ColumnBinding(projection_index, ProjectionIndex(argument_count + i)));
		get.projected_input.push_back(argument_count + i);
	}
	auto input = make_uniq<LogicalProjection>(projection_index, std::move(expressions));
	const auto outer_cardinality = outer->EstimateCardinality(context);
	input->SetEstimatedCardinality(outer_cardinality);
	input->children.push_back(std::move(outer));
	auto &input_ref = *input;

	auto scan = unique_ptr_cast<FunctionData, TableScanBindData>(get.bind_data->Copy());
	scan->order_hint = std::move(hint);
	get.function = BoundTableFunction(TableScanFunction::GetIndexOrderJoinFunction());
	get.bind_data = make_uniq<IndexOrderJoinBindData>(std::move(scan), argument_count);
	get.input_table_types = std::move(argument_types);
	get.children.push_back(std::move(input));
	get.SetEstimatedCardinality(outer_cardinality * limit);
	cross_product = std::move(get_ptr);

	// the operators between the aggregate and the join read the outer columns through the join now
	replacer.stop_operator = &input_ref;
	replacer.VisitOperator(aggregate);
	cross_product->ResolveOperatorTypes();
}

} // namespace duckdb
