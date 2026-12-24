//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_metadata.hpp
//
// The table functions that read the metadata of Parquet files: parquet_metadata, parquet_schema and the like.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_file.hpp"

namespace duckdb {
namespace parquet_v2 {

enum class MetadataFunctionType : uint8_t {
	META_DATA,
	SCHEMA,
	KEY_VALUE_META_DATA,
	FILE_META_DATA,
	BLOOM_PROBE,
	FULL_METADATA,
	PAGE_INDEX
};

void RegisterMetadataFunctions(Extension &extension, Factory &factory);

} // namespace parquet_v2
} // namespace duckdb
