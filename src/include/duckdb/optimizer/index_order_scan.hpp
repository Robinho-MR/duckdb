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

namespace duckdb {
class ClientContext;
class Expression;
class LogicalAggregate;
class LogicalOperator;
class LogicalTopN;

//! Lets an index with an order strategy answer a top-k query over a table scan: a Top-N with one order key, or an
//! ungrouped min_by/max_by with k, over projections over a DuckDB table scan. The consumer stays and ranks what it
//! gets; the table scan gets a hint to produce only the first k rows in index order that pass its filters.
class IndexOrderScan {
public:
	explicit IndexOrderScan(ClientContext &context);

	void Optimize(LogicalOperator &op);

private:
	void VisitOperator(LogicalOperator &op);
	void TryTopN(LogicalTopN &top_n);
	void TryAggregate(LogicalAggregate &aggregate);
	//! Attaches the hint to the table scan below `child` if an index of the table can produce rows in the order
	bool TryAttach(LogicalOperator &child, const Expression &order, bool descending, idx_t limit);

private:
	ClientContext &context;
};

} // namespace duckdb
