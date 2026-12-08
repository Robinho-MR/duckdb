#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/optimizer/remote_pushdown_optimizer.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Coverage
//===--------------------------------------------------------------------===//
// The binder only takes over statements built from constructs it propagates itself - everything else still goes
// through the RemotePushdownOptimizer

static bool IsCovered(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
	case ExpressionClass::WINDOW:
		return false;
	default:
		break;
	}
	bool covered = true;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { covered = covered && IsCovered(child); });
	return covered;
}

static bool IsCovered(const QueryNode &node);

static bool IsCovered(const TableRef &ref) {
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE:
	case TableReferenceType::EMPTY_FROM:
		return true;
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		return IsCovered(*join.left) && IsCovered(*join.right) && (!join.condition || IsCovered(*join.condition));
	}
	case TableReferenceType::SUBQUERY:
		return IsCovered(*ref.Cast<SubqueryRef>().subquery->node);
	default:
		return false;
	}
}

static bool IsCovered(const unique_ptr<ParsedExpression> &expr) {
	return !expr || IsCovered(*expr);
}

static bool IsCovered(const QueryNode &node) {
	if (node.type != QueryNodeType::SELECT_NODE || !node.cte_map.map.empty()) {
		return false;
	}
	auto &select = node.Cast<SelectNode>();
	if (select.from_table && !IsCovered(*select.from_table)) {
		return false;
	}
	for (auto &expr : select.select_list) {
		if (!IsCovered(expr)) {
			return false;
		}
	}
	for (auto &expr : select.groups.group_expressions) {
		if (!IsCovered(expr)) {
			return false;
		}
	}
	if (!IsCovered(select.where_clause) || !IsCovered(select.having) || !IsCovered(select.qualify)) {
		return false;
	}
	for (auto &modifier : select.modifiers) {
		switch (modifier->type) {
		case ResultModifierType::ORDER_MODIFIER:
			for (auto &order : modifier->Cast<OrderModifier>().orders) {
				if (!IsCovered(order.expression)) {
					return false;
				}
			}
			break;
		case ResultModifierType::LIMIT_MODIFIER: {
			auto &limit = modifier->Cast<LimitModifier>();
			if (!IsCovered(limit.limit) || !IsCovered(limit.offset)) {
				return false;
			}
			break;
		}
		case ResultModifierType::DISTINCT_MODIFIER:
			for (auto &expr : modifier->Cast<DistinctModifier>().distinct_on_targets) {
				if (!IsCovered(expr)) {
					return false;
				}
			}
			break;
		default:
			break;
		}
	}
	return true;
}

bool Binder::CanBindRemotely(const SQLStatement &statement) {
	return statement.type == StatementType::SELECT_STATEMENT && IsCovered(*statement.Cast<SelectStatement>().node);
}

void Binder::EnableRemoteBinding() {
	remote_binding_enabled = true;
}

//===--------------------------------------------------------------------===//
// Lazy binding
//===--------------------------------------------------------------------===//
optional_ptr<Catalog> Binder::ResolveRemoteTable(BaseTableRef &ref) {
	if (ref.at_clause || GetCTEBinding(BindingAlias(ref.GetQualifiedName().Schema(), ref.Table()))) {
		return nullptr;
	}
	try {
		// the same resolution Bind(BaseTableRef) performs
		EntryLookupInfo table_lookup(CatalogType::TABLE_ENTRY, QualifiedName(ref.Table()),
		                             entry_retriever.GetAtClause(), QueryErrorContext(ref.query_location));
		auto bound_name = BindTableName(entry_retriever, ref.GetQualifiedName());
		auto entry = entry_retriever.GetEntry(EntryLookupInfo(table_lookup, bound_name), OnEntryNotFound::RETURN_NULL);
		if (!entry) {
			return nullptr;
		}
		auto &catalog = entry->ParentCatalog();
		if (!catalog.Supports(RemoteCapability::EXECUTE_QUERY_NODE)) {
			return nullptr;
		}
		return catalog;
	} catch (std::exception &) {
		// let the real bind report the error
		return nullptr;
	}
}

CatalogPushdownResult Binder::BindLazy(RemotePushdownOptimizer &analyzer, TableRef &ref) {
	CatalogPushdownResult result;
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE: {
		auto catalog = ResolveRemoteTable(ref.Cast<BaseTableRef>());
		result = catalog ? CatalogPushdownResult::RemoteReference(*catalog) : CatalogPushdownResult::Unknown();
		break;
	}
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		result = RemotePushdownOptimizer::Merge(BindLazy(analyzer, *join.left), BindLazy(analyzer, *join.right));
		if (join.condition) {
			result = RemotePushdownOptimizer::Merge(std::move(result), analyzer.AnalyzeExpressionTree(join.condition));
		}
		break;
	}
	case TableReferenceType::SUBQUERY:
		result = BindLazy(analyzer, *ref.Cast<SubqueryRef>().subquery->node);
		break;
	case TableReferenceType::EMPTY_FROM:
		result = CatalogPushdownResult::NoCatalogReference();
		break;
	default:
		return CatalogPushdownResult::Unknown();
	}
	if (result.reference_type == CatalogReferenceType::SINGLE_REMOTE_CATALOG) {
		// the remote catalog can veto the table reference (e.g. DuckDB-specific join types or TABLESAMPLE)
		if (!result.catalog->SupportsPushdown(ref)) {
			return CatalogPushdownResult::Unknown();
		}
	} else if (result.reference_type == CatalogReferenceType::NO_CATALOG_REFERENCED) {
		// record the reference so that a remote catalog can veto it during a later merge
		result.used_table_constructs.push_back(ref);
	}
	return result;
}

CatalogPushdownResult Binder::BindLazy(RemotePushdownOptimizer &analyzer, QueryNode &node) {
	if (node.type != QueryNodeType::SELECT_NODE || !node.cte_map.map.empty()) {
		return CatalogPushdownResult::Unknown();
	}
	auto &select = node.Cast<SelectNode>();
	auto from_result = CatalogPushdownResult::NoCatalogReference();
	if (select.from_table) {
		from_result = BindLazy(analyzer, *select.from_table);
	}
	auto result = analyzer.RewriteSelectNode(select, std::move(from_result));
	if (result.reference_type == CatalogReferenceType::SINGLE_REMOTE_CATALOG) {
		if (!result.catalog->SupportsPushdown(node)) {
			return CatalogPushdownResult::Unknown();
		}
	} else if (result.reference_type == CatalogReferenceType::NO_CATALOG_REFERENCED) {
		result.used_nodes.push_back(node);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Materialization
//===--------------------------------------------------------------------===//
BoundStatement Binder::MaterializeRemote(SelectStatement &stmt, CatalogPushdownResult lazy) {
	// strip the catalog name so the remote server doesn't recursively re-push
	RemotePushdownOptimizer::StripCatalogName(stmt, lazy.catalog->GetName());
	auto remote_ref = lazy.catalog->RemoteExecute(context, std::move(stmt.node));
	// the statement becomes "SELECT * FROM <remote query>" - exactly what the RemotePushdownOptimizer produces
	auto wrapped = RemotePushdownOptimizer::WrapRemoteRef(std::move(remote_ref));
	stmt.node = std::move(wrapped->node);
	return Bind(stmt);
}

} // namespace duckdb
