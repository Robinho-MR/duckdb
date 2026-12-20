//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/parquet_bloom_filter.hpp
//
// The split block bloom filter the writer builds, see
// https://github.com/apache/parquet-format/blob/master/BloomFilter.md
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/parquet_write_common.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

struct ParquetBloomBlock {
	uint32_t block[8] = {0};

	static void BlockInsert(ParquetBloomBlock &b, uint32_t x) {
		static constexpr uint32_t PARQUET_BLOOM_SALT[8] = {0x47b6137bU, 0x44974d91U, 0x8824ad5bU, 0xa2b7289dU,
		                                                   0x705495c7U, 0x2df1424bU, 0x9efc4947U, 0x5c6bfb31U};
		for (idx_t i = 0; i < 8; i++) {
			const auto bit = static_cast<uint8_t>((x * PARQUET_BLOOM_SALT[i]) >> 27);
			b.block[i] |= uint32_t(1) << bit;
		}
	}
};

class ParquetBloomFilter {
public:
	static constexpr idx_t DEFAULT_FALLBACK_SIZE_THRESHOLD = 64ULL * 1024 * 1024;

	explicit ParquetBloomFilter(AllocatedData data);
	static unique_ptr<ParquetBloomFilter> Create(Allocator &allocator, idx_t num_entries, double target);
	static optional_idx EstimateSize(idx_t num_entries, double target);
	void FilterInsert(uint64_t x);
	void Shrink(Allocator &allocator, idx_t new_block_count);
	void FoldToTarget(Allocator &allocator, double target);
	double OneRatio();

	//! The filter itself, as the writer of the C++ extension reaches its buffer
	ParquetBloomFilter *Get() {
		return this;
	}
	data_ptr_t GetCurrentLoc() {
		return data.get();
	}
	idx_t GetLength() const {
		return block_count * sizeof(ParquetBloomBlock);
	}

private:
	AllocatedData data;
	idx_t block_count;
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
