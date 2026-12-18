//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/index/index_scan.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/column_index.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/execution/index/index_type.hpp"

#include <functional>

namespace duckdb {

class ColumnList;
class Deserializer;
class Expression;
class IndexEntry;
class Serializer;
class TableFilterSet;

//! The ORDER BY of a top-k query directly over a table scan, which an index with an order strategy may answer. The
//! optimizer sets it on the table scan; the scan then produces only the first `limit` rows in that order that pass its
//! filters, or all rows if no index can tell them.
struct IndexOrderHint {
	IndexOrderHint();
	~IndexOrderHint();

	//! The value the rows are ordered by; its BoundReferenceExpressions refer to `columns` by position
	unique_ptr<Expression> expression;
	//! The table columns the expression reads
	vector<ColumnIndex> columns;
	bool descending = false;
	//! The number of rows the query needs: LIMIT + OFFSET
	idx_t limit = 0;
	//! For EXPLAIN: the index that matched when the plan was made, and whether its order is approximate
	string index_name;
	bool approximate = false;

public:
	unique_ptr<IndexOrderHint> Copy() const;
	bool Equals(const IndexOrderHint &other) const;
	void Serialize(Serializer &serializer) const;
	static unique_ptr<IndexOrderHint> Deserialize(Deserializer &deserializer);
};

//! The order an index scans in, for an ordered scan
struct IndexOrderMatch {
	IndexScanKey order;
	bool approximate = false;
};

//! Fetches candidate rows and appends the row ids of those that pass the filters of the table scan to `survivors`
typedef std::function<void(const unsafe_vector<row_t> &candidates, unsafe_vector<row_t> &survivors)> index_row_filter_t;
//! Appends the row ids of the committed rows that pass the filters of the table scan, in ascending order
typedef std::function<void(unsafe_vector<row_t> &row_ids)> index_prefilter_t;

//! The table scan an index scan answers
struct IndexScanTableInput {
	ClientContext &context;
	const ColumnList &columns;
	//! The columns the table scan reads; the filters refer to them by position
	const vector<ColumnIndex> &scan_columns;
	const TableFilterSet &filters;
	//! The number of rows in the table
	idx_t table_rows;
	//! What the scanning transaction sees
	VisibilityBound visibility_bound;
};

//! Scans an index of any type through the scan callbacks of its index type
class IndexScan {
public:
	//! Whether the index type can be scanned
	static bool HasScanCallbacks(const IndexType &index_type);
	//! Matches the filters against the filter strategies of the index type and collects the sorted, distinct row ids
	//! of the scan for the matching ones. The rows are a superset of the visible rows satisfying the filters.
	//! Returns false if the index is not used: it declines, or produces more row ids than the limit it sets.
	static bool TryScan(const IndexScanTableInput &input, const IndexType &index_type, IndexEntry &entry,
	                    unsafe_vector<row_t> &row_ids);

	//! Matches the order of a hint against the order strategies of the index type for one index.
	//! Approximate strategies only match if `allow_approximate` is set.
	static bool MatchOrder(ClientContext &context, const ColumnList &columns, const IndexOrderHint &hint,
	                       const IndexType &index_type, const BoundIndex &index, bool allow_approximate,
	                       IndexOrderMatch &result);
	//! Collects the row ids of the first `hint.limit` rows in the order of the hint that pass `filter`, plus those of
	//! the deltas of the index that pass it. The order is that of the index. Returns false if the index is not used: no
	//! order strategy matches, it declines, produces more row ids than its row limit, or runs out of rows before
	//! `hint.limit` of them pass, e.g. as rows with a NULL key are not in it.
	//! `prefilter` is empty if the table scan has no filters. A scan that requests a row filter gets the rows it
	//! produces; if no more than `hint.limit` rows pass, those rows are the result and the index is not scanned.
	static bool TryOrderedScan(const IndexScanTableInput &input, const IndexType &index_type, IndexEntry &entry,
	                           const IndexOrderHint &hint, bool allow_approximate, const index_row_filter_t &filter,
	                           const index_prefilter_t &prefilter, unsafe_vector<row_t> &row_ids);
};

} // namespace duckdb
