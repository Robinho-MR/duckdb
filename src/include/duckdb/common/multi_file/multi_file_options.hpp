//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/multi_file/multi_file_options.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/hive_partitioning.hpp"
#include "duckdb/common/multi_file/multi_file_data.hpp"
#include "duckdb/common/optional_ptr.hpp"

namespace duckdb {
class BaseStatistics;
struct BindInfo;
class MultiFileList;

enum class MultiFileColumnMappingMode : uint8_t { BY_NAME, BY_FIELD_ID };

struct MultiFileOptions {
	bool filename = false;
	bool hive_partitioning = false;
	bool auto_detect_hive_partitioning = true;
	bool union_by_name = false;
	bool hive_types_autocast = true;
	bool allow_empty = false;
	//! The maximum number of files that are opened to determine the schema - the schemas of the sampled files are
	//! combined into one. NumericLimits<idx_t>::Maximum() samples every file
	idx_t maximum_sample_files = 1;
	//! A scan of at most this many files (0: none) opens all of them at bind for their exact row count and merged
	//! column statistics, without changing the schema. Not serialized
	idx_t maximum_files_for_stats = 0;
	//! Whether the schemas of the sampled files are combined into a union of their columns - files are then allowed
	//! to be missing columns of the combined schema, the way they are with union_by_name. This is how the schemas of
	//! sampled files are combined unless the reader combines them itself
	bool sampled_schema_is_union = true;
	MultiFileColumnMappingMode mapping = MultiFileColumnMappingMode::BY_NAME;
	//! (Optional) The schema of the scan, given by the "schema" option. Every file is mapped onto it - by field id
	//! when its columns are identified by INTEGER, by name otherwise - instead of the schema being read from the files
	vector<MultiFileColumnDefinition> schema;
	//! (Optional) Complete ordered scan schema, mapped by name before conversion. Unlike schema, no defaults or
	//! field identifiers are supplied. Physical reader columns remain independent of these output columns.
	vector<MultiFileColumnDefinition> bound_schema;
	//! Whether to add a "file_row_number" column with the row number of each row within its file - it is read from the
	//! row number virtual column of the reader
	bool file_row_number = false;
	//! (Optional) Column statistics given by the "column_statistics" option: a MAP of column key to a MAP of statistic
	//! name to its value as text - "min", "max", "count", "null_count" and "distinct_count" - the shape
	//! COPY ... (RETURN_STATS) reports them in, keys included: a quoted column path, "s"."x" for a struct field,
	//! "l"."element" for the elements of a list or an array, "m"."key" / "m"."value" for a map (an unquoted key
	//! is a plain column name).
	//! The keys name the columns OF THE SCAN - what it produces after union_by_name, schema mapping or renames
	//! across its files - not the columns of any one file. They stand in for the statistics the files would be
	//! opened for, which lets a caller that knows the data (a catalog, a query coordinator) hand them to the
	//! optimizer without any file being read for them - and lets a scan of many files have statistics at all.
	//! NULL when not given.
	//! They never set the scan's cardinality: that is the reader's estimate or, when given, explicit_cardinality.
	//! A column's "count" only tells, against its "null_count", whether the column has any non-NULL values.
	Value column_statistics;
	//! (Optional) Hidden columns given by the "virtual_columns" option: a query can read them by name, but they are
	//! not returned by SELECT *. Their value in a file is the one its "column_values" open option gives, else NULL
	vector<MultiFileColumnDefinition> virtual_columns;
	//! (Optional) Which of the virtual columns are computed per row, given by the "computed_virtual_columns" option:
	//! a MAP of column name to STRUCT(add_file_row_number BOOLEAN, file_field_id INTEGER). Such a column is the value
	//! "column_values" gives for the file (NULL when it gives none), plus the row number within the file with
	//! add_file_row_number - and where the file has a column of field id file_field_id, that column's non-NULL values
	//! take precedence. E.g. a row id that is a per-file first row id plus the row number unless the file stores it,
	//! as Iceberg v3 row lineage defines _row_id. NULL when not given.
	Value computed_virtual_columns;
	//! Whether the columns of a file are converted to the types of the scan with TRY_CAST ("cast_mode" 'try') -
	//! a value that does not convert becomes NULL instead of an error
	bool try_cast = false;
	//! Whether a timestamp a file stores without time zone (such as Parquet's INT96, or TIMESTAMP without
	//! isAdjustedToUTC) that the scan reads as TIMESTAMP WITH TIME ZONE is taken as a UTC instant ("timestamp_as_utc"),
	//! also inside nested types, instead of being converted in the session time zone
	bool timestamp_as_utc = false;

	case_insensitive_map_t<LogicalType> hive_types_schema;

	// Default/configurable name of the column containing the file names
	static constexpr const char *DEFAULT_FILENAME_COLUMN = "filename";
	string filename_column = DEFAULT_FILENAME_COLUMN;
	// These are used to pass options through custom multifilereaders
	case_insensitive_map_t<Value> custom_options;

	DUCKDB_API void Serialize(Serializer &serializer) const;
	DUCKDB_API static MultiFileOptions Deserialize(Deserializer &source);
	DUCKDB_API void AddBatchInfo(BindInfo &bind_info) const;
	//! Settle the hive partitioning options against each other and against the files: hive_types implies
	//! hive_partitioning, and the type of a partition key the caller did not give is taken from the values
	//! in the paths. With detect_partitioning, WHETHER the files are partitioned is taken from the paths
	//! too; a caller that already knows the scan's schema passes false and asks for partitioning itself
	DUCKDB_API void AutoDetectHivePartitioning(MultiFileList &files, ClientContext &context,
	                                           bool detect_partitioning = true);
	DUCKDB_API static bool AutoDetectHivePartitioningInternal(MultiFileList &files, ClientContext &context);
	DUCKDB_API void AutoDetectHiveTypesInternal(MultiFileList &files, ClientContext &context);
	DUCKDB_API void VerifyHiveTypesArePartitions(const std::map<string, string> &partitions) const;
	DUCKDB_API LogicalType GetHiveLogicalType(const string &hive_partition_column) const;
	DUCKDB_API Value GetHivePartitionValue(const string &base, const string &entry, ClientContext &context) const;
	DUCKDB_API bool AnySet() const;
	DUCKDB_API void SetBoundSchema(const Value &value, ClientContext &context);
	//! Validate owned declarations before binding or restoring even an empty file list.
	DUCKDB_API void ValidateBoundSchema() const;
	//! Set "column_statistics" from an option value - see column_statistics for its shape
	DUCKDB_API void SetColumnStatistics(Context &context, const Identifier &key, const Value &val);
	//! Check "column_statistics" against the scan's columns once they are bound: every key must name a column, or a
	//! part of one, and every value must parse for it. Errors here, at bind, rather than when the optimizer asks.
	DUCKDB_API void VerifyColumnStatistics(Context &context, const vector<Identifier> &names,
	                                       const vector<LogicalType> &types) const;
	//! The statistics the "column_statistics" option gives for a column of the given type, or nullptr when it says
	//! nothing about it. The bounds are cast to the column's type; a value that does not cast is an error. A floating
	//! point column that holds NaN has NaN as its max - unless has_nan is given, which then tells whether it does and
	//! leaves the bounds those of the other values.
	DUCKDB_API unique_ptr<BaseStatistics> GetColumnStatistics(Context &context, const Identifier &column_name,
	                                                          const LogicalType &type,
	                                                          optional_ptr<bool> has_nan = nullptr) const;
	//! Set "virtual_columns" from an option value - a MAP of column name to type name
	DUCKDB_API void SetVirtualColumns(ClientContext &context, const Value &val);
	//! The column declared by "virtual_columns" that has the given virtual column id, if any
	DUCKDB_API optional_ptr<const MultiFileColumnDefinition> GetDeclaredVirtualColumn(column_t column_id) const;
	//! The virtual column id of the column at the given position of "virtual_columns"
	DUCKDB_API static column_t GetDeclaredVirtualColumnId(idx_t index);
	//! Set "computed_virtual_columns" from an option value - see computed_virtual_columns for its shape
	DUCKDB_API void SetComputedVirtualColumns(const Value &val);
	//! Whether "computed_virtual_columns" computes the column of the given name, and how
	DUCKDB_API bool GetComputedVirtualColumn(const string &name, bool &add_file_row_number,
	                                         optional_idx &file_field_id) const;
	//! The components of a quoted column path, as a key of "column_statistics" names a column
	DUCKDB_API static vector<string> ParseColumnPath(const string &key, const char *option);
	//! Check "computed_virtual_columns" against "virtual_columns" once both are set
	DUCKDB_API void VerifyComputedVirtualColumns() const;
	//! Set "maximum_sample_files" from an option value - a positive count, or -1 for all files
	DUCKDB_API void SetMaximumSampleFiles(Context &context, const Identifier &key, const Value &val);
	//! Set "maximum_sample_files" from an option value, returning false if it is not a valid count
	DUCKDB_API bool TrySetMaximumSampleFiles(Context &context, const Value &val);
	//! Whether the global schema is a union of the schemas of several files - individual files are then allowed to
	//! be missing columns that are present in the global schema
	bool SchemaIsUnion() const {
		return union_by_name || (maximum_sample_files > 1 && sampled_schema_is_union);
	}
};

} // namespace duckdb
