#include "writer/parquet_bloom_filter.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

// see http://tfk.mit.edu/pdf/bloom.pdf
static optional_idx BloomFilterSize(idx_t num_entries, double target) {
	D_ASSERT(target > 0 && target <= 1);
	// Check the floating-point size before converting or rounding to a power of two.
	const auto bytes = -static_cast<double>(num_entries) / std::log1p(-std::pow(target, 1.0 / 8.0));
	constexpr idx_t MAX_FILTER_BYTES = 128ULL * 1024 * 1024;
	if (!std::isfinite(bytes) || bytes > MAX_FILTER_BYTES) {
		return optional_idx();
	}
	return MaxValue<idx_t>(sizeof(ParquetBloomBlock), NextPowerOfTwo(static_cast<idx_t>(bytes)));
}

static AllocatedData AllocateBloomFilter(Allocator &allocator, idx_t size) {
	auto buffer = allocator.Allocate(size);
	std::memset(buffer.get(), 0, size);
	return buffer;
}

optional_idx ParquetBloomFilter::EstimateSize(idx_t num_entries, double target) {
	return BloomFilterSize(num_entries, target);
}

unique_ptr<ParquetBloomFilter> ParquetBloomFilter::Create(Allocator &allocator, idx_t num_entries, double target) {
	const auto size = BloomFilterSize(num_entries, target);
	if (!size.IsValid()) {
		return nullptr;
	}
	return make_uniq<ParquetBloomFilter>(AllocateBloomFilter(allocator, size.GetIndex()));
}

ParquetBloomFilter::ParquetBloomFilter(AllocatedData data_p) : data(std::move(data_p)) {
	D_ASSERT(data.GetSize() % sizeof(ParquetBloomBlock) == 0);
	block_count = data.GetSize() / sizeof(ParquetBloomBlock);
}

void ParquetBloomFilter::FilterInsert(uint64_t x) {
	auto blocks = reinterpret_cast<ParquetBloomBlock *>(data.get());
	uint64_t i = ((x >> 32) * block_count) >> 32;
	ParquetBloomBlock::BlockInsert(blocks[i], static_cast<uint32_t>(x));
}

static uint8_t PopCnt64(uint64_t n) {
	uint8_t c = 0;
	for (; n; ++c) {
		n &= n - 1;
	}
	return c;
}

double ParquetBloomFilter::OneRatio() {
	auto bloom_ptr = reinterpret_cast<const uint64_t *>(data.get());
	idx_t one_count = 0;
	for (idx_t b_idx = 0; b_idx < GetLength() / sizeof(uint64_t); ++b_idx) {
		one_count += PopCnt64(bloom_ptr[b_idx]);
	}
	return static_cast<double>(one_count) / (static_cast<double>(GetLength()) * 8.0);
}

void ParquetBloomFilter::Shrink(Allocator &allocator, idx_t new_block_count) {
	D_ASSERT(new_block_count > 0 && block_count % new_block_count == 0);
	auto folded = AllocateBloomFilter(allocator, new_block_count * sizeof(ParquetBloomBlock));
	auto source = reinterpret_cast<const ParquetBloomBlock *>(data.get());
	auto target = reinterpret_cast<ParquetBloomBlock *>(folded.get());
	const auto factor = block_count / new_block_count;
	for (idx_t i = 0; i < new_block_count; i++) {
		auto &merged = target[i];
		for (idx_t j = i * factor; j < (i + 1) * factor; j++) {
			for (idx_t word = 0; word < 8; word++) {
				merged.block[word] |= source[j].block[word];
			}
		}
	}
	data = std::move(folded);
	block_count = new_block_count;
}

void ParquetBloomFilter::FoldToTarget(Allocator &allocator, double target) {
	D_ASSERT(IsPowerOfTwo(block_count));
	double zero_ratio = 1.0 - OneRatio();
	auto new_block_count = block_count;
	while (new_block_count > 1) {
		zero_ratio *= zero_ratio;
		if (std::pow(1.0 - zero_ratio, 8) > target) {
			break;
		}
		new_block_count /= 2;
	}
	if (new_block_count < block_count) {
		Shrink(allocator, new_block_count);
	}
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
