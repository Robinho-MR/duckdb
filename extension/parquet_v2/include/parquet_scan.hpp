//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_scan.hpp
//
// read_parquet and parquet_scan: a function reading a single Parquet file, wrapped in multi-file functions.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"

namespace duckdb {
namespace parquet_v2 {

//! Registers read_parquet and parquet_scan
void RegisterParquetScan(Extension &extension, Factory &factory);

} // namespace parquet_v2
} // namespace duckdb
