//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_copy.hpp
//
// COPY ... TO and COPY ... FROM for the parquet format.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"

namespace duckdb {
namespace parquet_v2 {

//! Registers the parquet copy function; read_parquet has to be registered before it
void RegisterParquetCopy(Extension &extension, Factory &factory);

} // namespace parquet_v2
} // namespace duckdb
