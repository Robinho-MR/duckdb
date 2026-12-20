//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/table/table_scan.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/function/built_in_functions.hpp"
#include "duckdb/execution/index/index_scan.hpp"

#include "duckdb/storage/table/row_group_order_options.hpp"

namespace duckdb {
class BoundIndex;
struct CreateIndexInfo;
class DuckTableEntry;
class LogicalGet;
class TableCatalogEntry;

struct TableScanBindData : public TableFunctionData {
	explicit TableScanBindData(TableCatalogEntry &table) : table(table), is_index_scan(false), is_create_index(false) {
	}

	//! The table to scan.
	TableCatalogEntry &table;
	//! The old purpose of this field has been deprecated.
	//! We now use it to express an index scan in the ANALYZE call.
	//! I.e., we const-cast the bind data and set this to true, if we opt for an index scan.
	bool is_index_scan;
	//! Whether or not the table scan is for index creation.
	bool is_create_index;
	//! An empty copy of the index to build in place (only for indexes with delta support).
	//! Set during physical planning, after the logical plan is (de)serialized: not serialized or compared.
	shared_ptr<const BoundIndex> index_template;
	//! The index to build in place when its type has no delta support: its changes are buffered and replayed.
	//! Set like index_template.
	shared_ptr<const CreateIndexInfo> index_build_info;
	//! In what order to scan the row groups
	unique_ptr<RowGroupOrderOptions> order_options;
	//! Subset of partition indices to scan, if null, scan all
	unique_ptr<unordered_set<idx_t>> partitions_to_scan;
	//! The ORDER BY of a top-k query over the scan that an index may answer, if any
	unique_ptr<IndexOrderHint> order_hint;

public:
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<TableScanBindData>();
		if (!order_hint != !other.order_hint || (order_hint && !order_hint->Equals(*other.order_hint))) {
			return false;
		}
		return &other.table == &table;
	}
	unique_ptr<FunctionData> Copy() const override {
		auto bind_data = make_uniq<TableScanBindData>(table);
		bind_data->is_index_scan = is_index_scan;
		bind_data->is_create_index = is_create_index;
		bind_data->index_template = index_template;
		bind_data->index_build_info = index_build_info;
		bind_data->column_ids = column_ids;
		bind_data->order_options = order_options ? make_uniq<RowGroupOrderOptions>(*order_options) : nullptr;
		bind_data->partitions_to_scan =
		    partitions_to_scan ? make_uniq<unordered_set<idx_t>>(*partitions_to_scan) : nullptr;
		bind_data->order_hint = order_hint ? order_hint->Copy() : nullptr;
		return std::move(bind_data);
	}
};

//! The bind data of an index order join: a table scan of the inner table that runs once per row of its input. The
//! BoundReferenceExpressions of the order hint at and past `hint.columns.size()` stand for the input columns, which
//! are the arguments of the order that come from the outer side of the join, in order.
struct IndexOrderJoinBindData : public TableFunctionData {
	IndexOrderJoinBindData(unique_ptr<TableScanBindData> scan_p, idx_t argument_count_p);

	//! The scan of the inner table, with the order hint of the join
	unique_ptr<TableScanBindData> scan;
	//! The number of input columns that are arguments of the order
	idx_t argument_count;

public:
	bool Equals(const FunctionData &other_p) const override;
	unique_ptr<FunctionData> Copy() const override;
};

//! The table scan function represents a sequential or index scan over one of DuckDB's base tables.
struct TableScanFunction {
	static void RegisterFunction(BuiltinFunctions &set);
	static TableFunction GetFunction();
	//! Whether the get is a scan of a DuckDB table
	static bool IsTableScan(const LogicalGet &get);
	//! Whether the get is a table scan an index may answer in the order of a top-k query over it
	static bool HasIndexOrderHint(const LogicalGet &get);
	//! The table in-out function of an index order join: for each input row, it scans the inner table in the order of
	//! the hint with the arguments of that row, as the table scan does with constants. Not callable from SQL.
	static TableFunction GetIndexOrderJoinFunction();
};

} // namespace duckdb
