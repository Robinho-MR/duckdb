//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/index_order_scan.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/constants.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class Binder;
class ClientContext;
class Expression;
class LogicalAggregate;
class LogicalOperator;
class LogicalTopN;
struct IndexOrderHint;

//! Lets an index with an order strategy answer a top-k query over a table scan: a Top-N with one order key, or an
//! ungrouped min_by/max_by with k, over projections over a DuckDB table scan. The consumer stays and ranks what it
//! gets; the table scan gets a hint to produce only the first k rows in index order that pass its filters.
//!
//! It also lets such an index answer a top-k per row of another input, e.g. a LATERAL join: a min_by/max_by with k,
//! grouped by columns of the outer side only, over projections over a cross product of the outer side with a table
//! scan, whose order is a call with the key and arguments from the outer side. The cross product becomes an index
//! order join, which scans the table in the order of each outer row and passes it at least the first k rows of it.
class IndexOrderScan {
public:
	IndexOrderScan(ClientContext &context, Binder &binder);

	//! Attaches order hints to table scans, before top-k windows become aggregates
	void Optimize(LogicalOperator &op);
	//! Turns cross products into index order joins, after top-k windows became aggregates
	void OptimizeJoins(LogicalOperator &op);

private:
	void VisitOperator(LogicalOperator &op);
	void VisitJoins(LogicalOperator &op);
	void TryTopN(LogicalTopN &top_n);
	void TryAggregate(LogicalAggregate &aggregate);
	//! Attaches the hint to the table scan below `child` if an index of the table can produce rows in the order
	bool TryAttach(LogicalOperator &child, const Expression &order, bool descending, idx_t limit);
	void TryJoin(LogicalAggregate &aggregate);
	void ReplaceWithJoin(LogicalAggregate &aggregate, unique_ptr<LogicalOperator> &cross_product, idx_t inner_idx,
	                     unique_ptr<IndexOrderHint> hint, vector<unique_ptr<Expression>> arguments);

private:
	ClientContext &context;
	Binder &binder;
};

} // namespace duckdb
