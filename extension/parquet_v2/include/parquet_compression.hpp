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

//! Compresses a page with snappy, lz4_raw or brotli (at its default quality) into output
void CompressPageBlock(const char *codec, const_data_ptr_t input, idx_t input_size, string &output);
//! Decompresses a page compressed with one of the codecs above into exactly output_size bytes
void DecompressPageBlock(const char *codec, const_data_ptr_t input, idx_t input_size, data_ptr_t output,
                         idx_t output_size);

} // namespace parquet_v2
} // namespace duckdb
