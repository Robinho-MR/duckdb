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

#include <mutex>
#include <unordered_map>

namespace duckdb {
namespace parquet_v2 {

//! The id of the file_row_group_number virtual column: the row group of the file a row is read from
constexpr idx_t FILE_ROW_GROUP_NUMBER_ID = cxx::TableFunction::CUSTOM_VIRTUAL_COLUMN_START;

//! Whether a column index of the scan stands for the file_row_group_number virtual column
inline bool IsFileRowGroupNumberColumn(idx_t column_index) {
	return cxx::TableFunction::IsCustomVirtualColumn(column_index) &&
	       cxx::TableFunction::GetCustomVirtualColumnId(column_index) == FILE_ROW_GROUP_NUMBER_ID;
}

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
	//! Whether the bloom filters and the page index, which are read from the file, are still to be checked (see
	//! FinishParquetRowGroupPlan)
	bool io_pending = false;
	//! What the statistics found for each predicate, which the bloom filters build on
	vector<cxx::FilterPropagateResult> statistics_results;
	//! The pages of the column chunks (by leaf column ordinal) the scan reads, to jump over the pages skipped rows are
	//! in
	std::unordered_map<idx_t, ParquetOffsetIndex> offset_indexes;
};

//! A predicate of the scan on a single column, valid until the global state of the scan is destroyed
struct ParquetScanPredicate {
	cxx::Expression expression;
	//! The column of the file, or the virtual column, the predicate reads
	idx_t column_id;
	//! Whether its value can change during the scan, as the bound of an ORDER BY ... LIMIT does
	bool dynamic = false;
};

//! The predicates of a scan, and what planning a row group with them needs
struct ParquetScanPredicates {
	vector<ParquetScanPredicate> predicates;
	//! The leaf column chunks the scan reads
	vector<idx_t> scanned_column_chunks;
	bool use_page_index = false;
	idx_t interval_bloom_filter_version = 0;
	//! What the statistics of each row group find for each predicate that is not dynamic, when the scan planned its
	//! bloom filter reads as it started; empty otherwise
	vector<vector<cxx::FilterPropagateResult>> static_results;
};

//! The predicates of the scan that is starting, nullptr when there are none
std::shared_ptr<ParquetScanPredicates> GetParquetScanPredicates(cxx::TableFunction::InitGlobalInput &input,
                                                                ParquetFile &file);

//! Plans the scan of a row group as it is claimed: the predicates are checked against its statistics, bloom filters
//! and page index. A dynamic predicate is checked with its value at this point
ParquetRowGroupPlan PlanParquetRowGroup(Context &context, ParquetFile &file, const ParquetOptions &options,
                                        const ParquetScanPredicates &predicates, idx_t row_group_idx,
                                        idx_t row_group_first_row);
//! Whether the statistics of a row group rule it out with the current values of its dynamic predicates: a row group
//! claimed ahead of its scan is checked again as its scan starts, as a dynamic predicate may have tightened since
bool PredicatesRuleOut(Context &context, ParquetFile &file, const ParquetOptions &options,
                       const ParquetScanPredicates &predicates, idx_t row_group_idx, idx_t row_group_first_row);
//! The bloom filters of a predicate's column are read for every row group its statistics do not rule out at once, in
//! coalesced reads, as the C++ reader does. Shared by the threads of a scan
struct ParquetBloomFilterReads {
	//! Whether the reads are coalesced: when the scan reads ahead
	bool enabled = false;
	//! The gap between two bloom filters under which they are read together
	idx_t accepted_column_gap = 0;
	//! The threads the reads are spread over
	idx_t concurrency = 1;
	std::mutex lock;
	//! Per predicate: the read that holds the bloom filter of each row group not claimed yet
	std::unordered_map<idx_t, std::unordered_map<idx_t, std::shared_ptr<ParquetReadHead>>> planned;
};

//! Plans the coalesced reads of the bloom filters as the scan starts, when it reads ahead and a predicate can use
//! them. The statistics of every row group are checked once for that, and kept in `scan.static_results` for the
//! claims
void PlanParquetBloomFilterReads(Context &context, ParquetFile &file, const ParquetOptions &options,
                                 ParquetScanPredicates &scan, ParquetBloomFilterReads &reads);

//! Completes a plan the statistics did not rule out with the bloom filters and the page index of the row group, which
//! are read from the file: done as the row group is scanned rather than as it is claimed, which holds the scan's lock
void FinishParquetRowGroupPlan(Context &context, ParquetFile &file, const ParquetOptions &options,
                               const ParquetScanPredicates &predicates, idx_t row_group_idx, ParquetRowGroupPlan &plan,
                               ParquetBloomFilterReads *bloom_reads = nullptr);

//! The rows of a page of a column chunk with `chunk_rows` rows
idx_t PageRowCount(const ParquetOffsetIndex &offset_index, idx_t page_idx, idx_t chunk_rows);

} // namespace parquet_v2
} // namespace duckdb
