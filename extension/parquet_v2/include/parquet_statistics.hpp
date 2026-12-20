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
// Bloom filters
//===--------------------------------------------------------------------===//
enum class ParquetBloomFilterHashStrategy : uint8_t { STANDARD, NORMALIZED_INTERVAL_V1 };

//! The version of the interval bloom filter hashing a file was written with, 0 for none
idx_t GetIntervalBloomFilterVersion(const FileMetaData &file_meta_data);

//! How the values of a column are hashed into its bloom filter, or nothing when its filter cannot be probed
std::optional<ParquetBloomFilterHashStrategy> GetBloomFilterHashStrategy(const ParquetColumnSchema &schema,
                                                                         idx_t interval_bloom_filter_version);

//! Whether the bloom filter of a column chunk proves that the constant is not in it
bool BloomFilterExcludes(ParquetFile &file, const duckdb_parquet::ColumnMetaData &column_meta_data,
                         const ParquetColumnSchema &schema, ParquetBloomFilterHashStrategy hash_strategy,
                         const Value &constant);

} // namespace parquet_v2
} // namespace duckdb
