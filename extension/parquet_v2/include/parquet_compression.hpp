//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_compression.hpp
//
// The page codecs of Parquet that DuckDB has no built-in codec for, as the functions of the compression schema.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"

namespace duckdb {
namespace parquet_v2 {

//! Registers snappy, lz4_raw, lz4_hadoop and brotli
void RegisterCompressionFunctions(Extension &extension, Factory &factory);

} // namespace parquet_v2
} // namespace duckdb
