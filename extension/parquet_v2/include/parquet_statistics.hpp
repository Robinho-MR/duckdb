//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_statistics.hpp
//
// The statistics of a Parquet column as DuckDB values, and the bloom filter probe.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_file.hpp"

namespace duckdb {
namespace parquet_v2 {

//! A Parquet statistics value (min/max) of a column, as the text of the DuckDB value it stands for. NULL when it is
//! not set, or does not convert to the column type
Value ConvertStatsToVarchar(Factory &factory, const ParquetColumnSchema &schema, bool is_set, const string &stats);

//! Float16 bits as a float
float Float16ToFloat32(uint16_t float16_value);

//! The text of a decimal stored as a big-endian two's complement integer, or nothing when it does not fit the width
std::optional<string> DecimalBytesToString(const_data_ptr_t data, idx_t size, uint32_t width, uint32_t scale,
                                           idx_t storage_size);
//! The text of an integer decimal, or nothing when it does not fit the width
std::optional<string> DecimalIntegerToString(int64_t value, uint32_t width, uint32_t scale);

//===--------------------------------------------------------------------===//
// Column statistics
//===--------------------------------------------------------------------===//
//! The bounds and counts the statistics of a column chunk, or the page index of a page, hold
struct ParquetStatsBounds {
	std::optional<string> min_value;
	std::optional<string> max_value;
	//! The deprecated bounds
	std::optional<string> min;
	std::optional<string> max;
	bool is_min_value_exact = false;
	bool is_max_value_exact = false;
	std::optional<int64_t> null_count;
	std::optional<int64_t> nan_count;

	static ParquetStatsBounds FromStatistics(const duckdb_parquet::Statistics &statistics);
};

//! Fields of a STRUCT in the shape of stats(), as Stats::SetValue takes them
using StatsFields = vector<std::pair<string, Value>>;

//! Whether a floating point column can hold NaN: its nan_count tells, or the can_have_nan option decides
bool StatsCanHaveNaN(const ParquetStatsBounds &bounds, bool can_have_nan);

//! The bounds of a column in the shape of stats(), empty when they tell nothing (TransformParquetStatistics)
StatsFields TransformParquetStatistics(Factory &factory, const ParquetColumnSchema &schema,
                                       const ParquetStatsBounds &bounds, const ParquetOptions &options,
                                       bool can_have_nan, const duckdb_parquet::ColumnChunk *column_chunk);

//! The statistics of a column in a row group
struct RowGroupColumnStats {
	Value value;
	//! The column holds no value in the row group: its bounds are not part of the bounds of the file
	bool empty = false;
};

//! The statistics of a column in a row group, nothing when the row group tells nothing about it
std::optional<RowGroupColumnStats> GetRowGroupColumnStats(Factory &factory, const ParquetColumnSchema &schema,
                                                          const duckdb_parquet::RowGroup &row_group,
                                                          const ParquetOptions &options);

//! The statistics of a column over the row groups of a file, nothing when they tell nothing about it
std::optional<cxx::Stats> GetFileColumnStats(Factory &factory, const ParquetColumnSchema &schema,
                                             const FileMetaData &metadata, const ParquetOptions &options);

//! The statistics of the file_row_number column of the rows [first_row, end_row)
cxx::Stats GetRowNumberStats(Factory &factory, idx_t first_row, idx_t end_row);
//! The statistics of the file_row_group_number virtual column in a row group: its index in the file
cxx::Stats GetRowGroupNumberStats(Factory &factory, idx_t row_group);

//! The statistics of a column in a row group as owned statistics
cxx::Stats ToStats(Factory &factory, const ParquetColumnSchema &schema, const RowGroupColumnStats &stats);
//! The statistics of a column in a row group as ToStats converts them, nullptr when there are none: those of a leaf
//! column through the file's cache, the others converted into `storage`
const cxx::Stats *GetRowGroupStats(Factory &factory, const ParquetFile &file, const ParquetColumnSchema &schema,
                                   idx_t row_group_idx, const ParquetOptions &options,
                                   std::optional<cxx::Stats> &storage);

//! The two domains of a FLOAT or DOUBLE column chunk that can hold NaN besides the values in its [min, max]
struct FloatDomainStats {
	cxx::Stats bounds;
	cxx::Stats nan;
};
//! The domains of a floating point leaf column in a row group, checked one at a time: nothing when its statistics do
//! not have both bounds, or it cannot hold NaN
std::optional<FloatDomainStats> GetRowGroupFloatDomainStats(Factory &factory, const ParquetColumnSchema &schema,
                                                            const duckdb_parquet::RowGroup &row_group,
                                                            const ParquetOptions &options);

//===--------------------------------------------------------------------===//
// Bloom filters
//===--------------------------------------------------------------------===//
enum class ParquetBloomFilterHashStrategy : uint8_t { STANDARD, NORMALIZED_INTERVAL_V1 };

//! The version of the interval bloom filter hashing a file was written with, 0 for none
idx_t GetIntervalBloomFilterVersion(const FileMetaData &file_meta_data);

//! How the values of a column are hashed into its bloom filter, or nothing when its filter cannot be probed
std::optional<ParquetBloomFilterHashStrategy> GetBloomFilterHashStrategy(const ParquetColumnSchema &schema,
                                                                         idx_t interval_bloom_filter_version);

//! The bitset of the bloom filter of a column chunk
struct ParquetBloomFilter {
	struct Block {
		uint32_t block[8];
	};
	vector<Block> blocks;
};

//! The bloom filter of a column chunk, nothing when it has none or it cannot be read. Without a context, the bloom
//! filters of an encrypted file cannot be decrypted. Read from `head` when it holds the filter and there is a context
std::optional<ParquetBloomFilter> ReadBloomFilter(Context *context, ParquetFile &file,
                                                  const duckdb_parquet::ColumnMetaData &column_meta_data,
                                                  int16_t row_group_ordinal, int16_t column_ordinal,
                                                  const std::shared_ptr<ParquetReadHead> &head = nullptr);

//! Whether the bloom filter proves that the constant is not in its column chunk
bool BloomFilterExcludes(const ParquetBloomFilter &bloom_filter, const ParquetColumnSchema &schema,
                         ParquetBloomFilterHashStrategy hash_strategy, const Value &constant);

//! Whether the bloom filter of a column chunk proves that the constant is not in it
bool BloomFilterExcludes(ParquetFile &file, const duckdb_parquet::ColumnMetaData &column_meta_data,
                         const ParquetColumnSchema &schema, ParquetBloomFilterHashStrategy hash_strategy,
                         const Value &constant);

} // namespace parquet_v2
} // namespace duckdb
