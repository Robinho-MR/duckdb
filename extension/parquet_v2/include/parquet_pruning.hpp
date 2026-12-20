//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_pruning.hpp
//
// What the predicates of a scan rule out of a file before it is read: row groups, through their statistics and bloom
// filters, and pages, through the page index.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_file.hpp"

#include <unordered_map>

namespace duckdb {
namespace parquet_v2 {

//! The rows [begin, end) of a row group
struct ParquetRowRange {
	idx_t begin;
	idx_t end;
};

//! Where a page of a column chunk is stored, from its OffsetIndex
struct ParquetPageLocation {
	idx_t offset;
	idx_t compressed_page_size;
	idx_t first_row_index;
};

//! The pages of a column chunk, in row order
using ParquetOffsetIndex = vector<ParquetPageLocation>;

//! What the predicates rule out of a row group
struct ParquetRowGroupPlan {
	//! No row of the row group can match
	bool skip = false;
	//! The rows the page index ruled out, when it ruled any out
	std::optional<idx_t> rows_skipped_by_pages;
	//! The rows that may match, when the page index ruled some out; the other rows are skipped
	vector<ParquetRowRange> row_ranges;
	bool page_index_active = false;
	//! The pages of the column chunks (by leaf column ordinal) the scan reads, to jump over the pages skipped rows are
	//! in
	std::unordered_map<idx_t, ParquetOffsetIndex> offset_indexes;
};

//! What the predicates rule out of a file
struct ParquetScanPlan {
	vector<ParquetRowGroupPlan> row_groups;
};

//! Plans the scan of a file with the predicates offered to the filter pushdown callback. Columns are those of the
//! scan: `column_ids[i]` is the file column (or virtual column) the predicates refer to as column i
std::shared_ptr<const ParquetScanPlan> PlanParquetScan(cxx::TableFunction::FilterPushdownInput &input,
                                                       ParquetFile &file, const ParquetOptions &options);

//! The rows of a page of a column chunk with `chunk_rows` rows
idx_t PageRowCount(const ParquetOffsetIndex &offset_index, idx_t page_idx, idx_t chunk_rows);

} // namespace parquet_v2
} // namespace duckdb
