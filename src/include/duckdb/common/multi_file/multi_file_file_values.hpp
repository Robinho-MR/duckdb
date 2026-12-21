//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/multi_file/multi_file_file_values.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/column_index.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {
class BaseFileReader;
class BaseStatistics;
class ClientContext;
class Expression;
class MultiFileList;
class NodeStatistics;
class TableFilterSet;
struct MultiFileColumnDefinition;
struct MultiFileDynamicPushdownInfo;
struct MultiFileOptions;
struct MultiFilePushdownInfo;
struct MultiFileReaderData;
enum class MultiFileColumnMappingMode : uint8_t;
struct PartitionStatistics;

//! What the open options of a file in a file list say about the rows a scan reads from it, as a catalog that lists the
//! files knows it without opening them:
//!  column_values      a STRUCT or a MAP (or a VARIANT holding either) of column name to value: the column has that
//!                     value in every row of the file (e.g. a partition value). It names a column of the scan or a
//!                     column declared by the "virtual_columns" option. A NULL value is a NULL column
//!  row_count          the number of rows the scan reads from the file - after its filter_query, if it has one
//!  column_statistics  statistics of the columns of the file, in the shape of the "column_statistics" option
//!  field_ids          a MAP of column path to INTEGER field id: the columns of the file that have no field id get
//!                     these, e.g. for a file written without field ids that a scan mapping its columns by field id
//!                     reads (a name mapping). A field id the file gives a column wins; a column with neither has no
//!                     field id, so a scan by field id does not find it. A path is a quoted column path of the file's
//!                     own column names, as the keys of "column_statistics": "s"."x" for field x of struct s,
//!                     "l"."element" for the elements of list l (by the name the file gives them), "m"."key" /
//!                     "m"."value" for a map. A path the file does not have is ignored
//!  replace_field_ids  a BOOLEAN: when true, the field ids the file gives its columns are dropped first, so that
//!                     only "field_ids" gives the columns field ids
//!  column_defaults    in the shape of column_values: the value of a column in the rows of the file when the file
//!                     lacks the column (e.g. a partition value of a file written without it), in place of the
//!                     default the schema gives it. A file that has the column is read as it is. A NULL value is a
//!                     NULL column. column_values wins over column_defaults for a column in both
//! The scan reads the values instead of the columns of the file, and skips the files they prove a filter false for
class MultiFileFileValues {
public:
	static constexpr const char *COLUMN_VALUES_OPTION = "column_values";
	static constexpr const char *COLUMN_DEFAULTS_OPTION = "column_defaults";
	static constexpr const char *ROW_COUNT_OPTION = "row_count";
	static constexpr const char *COLUMN_STATISTICS_OPTION = "column_statistics";
	static constexpr const char *FIELD_IDS_OPTION = "field_ids";
	static constexpr const char *REPLACE_FIELD_IDS_OPTION = "replace_field_ids";
	//! Opt-in: the numeric bounds of the file's column_statistics are attained by the rows the scan reads from it
	static constexpr const char *COLUMN_STATISTICS_EXACT_OPTION = "column_statistics_exact";

public:
	//! Whether the open options of the file have a (non-NULL) option of the given name
	static bool HasOption(const OpenFileInfo &file, const char *name) {
		if (!file.extended_info) {
			return false;
		}
		auto entry = file.extended_info->options.find(name);
		return entry != file.extended_info->options.end() && !entry->second.IsNull();
	}
	//! Whether the file has column values or column statistics that can prove a filter false for it
	static bool HasPruningOptions(const OpenFileInfo &file) {
		return HasOption(file, COLUMN_VALUES_OPTION) || HasOption(file, COLUMN_STATISTICS_OPTION);
	}

	//! The column values of the file, by column name
	DUCKDB_API static case_insensitive_map_t<Value> GetColumnValues(const OpenFileInfo &file);
	//! Whether the file gives a value for the column
	DUCKDB_API static bool HasColumnValue(const OpenFileInfo &file, const Identifier &column);
	//! The value the file gives for a column, cast to the type of the column - throws if it does not cast
	DUCKDB_API static Value CastColumnValue(ClientContext &context, const OpenFileInfo &file, const string &column,
	                                        const Value &value, const LogicalType &type);
	//! The row count of the file, if its options give one
	DUCKDB_API static optional_idx GetRowCount(const OpenFileInfo &file);
	//! The statistics the file gives for a column, or nullptr - see MultiFileOptions::GetColumnStatistics for has_nan
	DUCKDB_API static unique_ptr<BaseStatistics> GetColumnStatistics(ClientContext &context, const OpenFileInfo &file,
	                                                                 const Identifier &column, const LogicalType &type,
	                                                                 optional_ptr<bool> has_nan = nullptr);
	//! The column a (global) column id of the scan refers to - a column of the scan or a declared virtual column
	DUCKDB_API static optional_ptr<const MultiFileColumnDefinition>
	GetColumn(const MultiFileOptions &options, const vector<MultiFileColumnDefinition> &columns, column_t column_id);

	//! Give the columns of the file of a reader the field ids of its field_ids and replace_field_ids options
	DUCKDB_API static void ApplyFieldIds(BaseFileReader &reader);
	//! Add the column values of the file of a reader to its constant map - for the columns the scan reads, and NULL
	//! for the declared virtual columns the file gives no value for
	DUCKDB_API static void AddConstants(ClientContext &context, MultiFileReaderData &reader_data,
	                                    const MultiFileOptions &options,
	                                    const vector<MultiFileColumnDefinition> &global_columns,
	                                    const vector<ColumnIndex> &global_column_ids);
	//! Add the column defaults of the file of a reader to its constant map - for the columns the scan reads that the
	//! file lacks and that have no column value
	DUCKDB_API static void AddColumnDefaults(ClientContext &context, MultiFileReaderData &reader_data,
	                                         const MultiFileOptions &options, MultiFileColumnMappingMode mapping,
	                                         const vector<MultiFileColumnDefinition> &global_columns,
	                                         const vector<ColumnIndex> &global_column_ids);
	//! Whether the column values or statistics of the file prove that one of the filters is false for all its rows
	DUCKDB_API static bool CanSkipFile(ClientContext &context, const OpenFileInfo &file,
	                                   const MultiFileOptions &options,
	                                   const vector<MultiFileColumnDefinition> &global_columns,
	                                   const vector<ColumnIndex> &global_column_ids, const TableFilterSet &filters);
	//! Remove the files whose column values or statistics prove one of the filters false - returns true if any were
	//! removed. The filters are kept: they still apply to the rows of the remaining files
	DUCKDB_API static bool PruneFiles(ClientContext &context, const MultiFileOptions &options,
	                                  MultiFilePushdownInfo &info, const vector<unique_ptr<Expression>> &filters,
	                                  vector<OpenFileInfo> &files);
	//! Whether a dynamic Top-N filter of the scan lets OrderFilesForTopN order its files: it is on a whole column, and
	//! the scan does not read the file_index, which ordering the files changes
	DUCKDB_API static bool HasTopNFileOrder(const MultiFileDynamicPushdownInfo &info);
	//! Order the files for a dynamic Top-N filter, as the files that hold its first rows are read first then: by their
	//! max descending when it keeps the high values, by their min ascending when it keeps the low ones - files without
	//! statistics for the column last. Returns true if the order changed
	DUCKDB_API static bool OrderFilesForTopN(const MultiFileDynamicPushdownInfo &info, vector<OpenFileInfo> &files);
	//! One exact partition per file of the list, from their row counts - false if a file has no row count
	DUCKDB_API static bool TryGetRowCountPartitionStats(const MultiFileList &files,
	                                                    vector<PartitionStatistics> &result);
	//! As above; when the scan is not filtered and every file has exact column statistics and no filter query, the
	//! scan is one partition that describes the columns (by the names and types of the scan) with the statistics of
	//! the files, which answer MIN and MAX
	DUCKDB_API static bool TryGetRowCountPartitionStats(ClientContext &context, const MultiFileList &files,
	                                                    const vector<Identifier> &names,
	                                                    const vector<LogicalType> &types, bool filtered,
	                                                    vector<PartitionStatistics> &result);
	//! Whether the file declares its column statistics exact
	DUCKDB_API static bool HasExactColumnStatistics(const OpenFileInfo &file);
	//! The exact cardinality of the list from the row counts of its files, if they all have one and the list is
	//! expanded up to max_files
	DUCKDB_API static unique_ptr<NodeStatistics> TryGetRowCountCardinality(const MultiFileList &files, idx_t max_files);
};

} // namespace duckdb
