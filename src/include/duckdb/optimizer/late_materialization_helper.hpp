//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/late_materialization_helper.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

struct LateMaterializationHelper {
	//! Whether the scan has no filter over a virtual column, which CreateLHSGet would copy as an optional filter only
	static bool CanCopyFilters(const LogicalGet &get);
	static unique_ptr<LogicalGet> CreateLHSGet(const LogicalGet &rhs, Binder &binder);
	static vector<ProjectionIndex> GetOrInsertRowIds(LogicalGet &get, const vector<column_t> &row_id_column_ids,
	                                                 const vector<TableColumn> &row_id_columns);
};

} // namespace duckdb
