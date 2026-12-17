#include "duckdb/optimizer/index_order_scan.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/index_scan.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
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

//! Rewrites an expression over the output of `child` into one over the table scan below it, through projections only
unique_ptr<Expression> ResolveToGet(const Expression &expr, LogicalOperator &child, optional_ptr<LogicalGet> &get) {
	auto result = expr.Copy();
	reference<LogicalOperator> current = child;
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
	}
	if (current.get().type != LogicalOperatorType::LOGICAL_GET) {
		return nullptr;
	}
	auto &scan = current.get().Cast<LogicalGet>();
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
	static const char *const ASCENDING[] = {"min_by", "arg_min", "argmin"};
	static const char *const DESCENDING[] = {"max_by", "arg_max", "argmax"};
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

} // namespace

IndexOrderScan::IndexOrderScan(ClientContext &context) : context(context) {
}

void IndexOrderScan::Optimize(LogicalOperator &op) {
	if (!AnyOrderedIndexType(context)) {
		return;
	}
	VisitOperator(op);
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
	if (!aggregate.groups.empty() || aggregate.grouping_sets.size() > 1 || aggregate.expressions.empty()) {
		return;
	}
	auto &child = *aggregate.children[0];
	optional_ptr<const Expression> order;
	bool descending = false;
	idx_t limit = 0;
	for (auto &expr : aggregate.expressions) {
		if (expr->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return;
		}
		auto &bound = expr->Cast<BoundAggregateExpression>();
		bool aggregate_descending = false;
		auto &children = bound.GetChildren();
		if (!GetTopKAggregateDirection(bound, aggregate_descending) || bound.IsDistinct() || bound.GetFilter() ||
		    bound.GetOrderBys() || (children.size() != 2 && children.size() != 3)) {
			return;
		}
		idx_t aggregate_limit = 1;
		if (children.size() == 3) {
			optional_ptr<LogicalGet> get;
			auto k = ResolveToGet(*children[2], child, get);
			if (!k || k->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return;
			}
			auto &value = k->Cast<BoundConstantExpression>().GetValue();
			if (value.IsNull() || !value.type().IsIntegral()) {
				return;
			}
			auto k_value = value.DefaultTryCastAs(LogicalType::BIGINT);
			if (!k_value || k_value->GetValue<int64_t>() <= 0) {
				return;
			}
			aggregate_limit = static_cast<idx_t>(k_value->GetValue<int64_t>());
		}
		if (!order) {
			order = children[1].get();
			descending = aggregate_descending;
			limit = aggregate_limit;
		} else if (!order->Equals(*children[1]) || descending != aggregate_descending || limit != aggregate_limit) {
			return;
		}
	}
	TryAttach(child, *order, descending, limit);
}

bool IndexOrderScan::TryAttach(LogicalOperator &child, const Expression &order, bool descending, idx_t limit) {
	if (limit == 0 || order.IsVolatile()) {
		return false;
	}
	optional_ptr<LogicalGet> get_ptr;
	auto resolved = ResolveToGet(order, child, get_ptr);
	if (!resolved || !get_ptr) {
		return false;
	}
	auto &get = *get_ptr;
	if (!TableScanFunction::IsTableScan(get) || !get.children.empty() || get.extra_info.sample_options) {
		return false;
	}
	auto &bind_data = get.bind_data->Cast<TableScanBindData>();
	if (bind_data.partitions_to_scan || bind_data.is_create_index || bind_data.order_hint) {
		return false;
	}
	auto hint = MakeHint(*resolved, get, descending, limit);
	if (!hint) {
		return false;
	}

	// an index of the table must be able to produce the rows in the order, as far as the plan can tell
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
			if (!IndexScan::MatchOrder(context, table.GetColumns(), *hint, *index_type, *handle, allow_approximate,
			                           match)) {
				continue;
			}
		}
		hint->index_name = entry->GetName().GetIdentifierName();
		hint->approximate = match.approximate;
		get.bind_data.write().Cast<TableScanBindData>().order_hint = std::move(hint);
		return true;
	}
	return false;
}

} // namespace duckdb
