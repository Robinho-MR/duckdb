//===----------------------------------------------------------------------===//
//                         DuckDB
//
// util/parquet_thrift_arena.hpp
//
// The arena the Thrift structures of third_party/parquet allocate from when they are built without the engine's
// headers (DUCKDB_PARQUET_THRIFT_STANDALONE): a chain of blocks, released all at once when the arena is destroyed.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

namespace duckdb_parquet {

class ParquetArena {
public:
	static constexpr size_t INITIAL_BLOCK_SIZE = 2048;
	static constexpr size_t MAX_BLOCK_SIZE = 1ULL << 24;
	static constexpr size_t ALIGNMENT = 8;

	ParquetArena() = default;
	ParquetArena(const ParquetArena &) = delete;
	ParquetArena &operator=(const ParquetArena &) = delete;
	~ParquetArena() {
		for (auto block : blocks) {
			std::free(block);
		}
	}

	//! Aligns the next allocation
	void AlignNext() {
		position = (position + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
	}

	uint8_t *Allocate(size_t size) {
		if (blocks.empty() || position + size > capacity) {
			NewBlock(size);
		}
		auto result = static_cast<uint8_t *>(blocks.back()) + position;
		position += size;
		return result;
	}

	//! The bytes the arena holds
	size_t AllocationSize() const {
		return allocated;
	}

private:
	void NewBlock(size_t min_size) {
		size_t block_size = next_block_size;
		while (block_size < min_size) {
			block_size *= 2;
		}
		if (next_block_size < MAX_BLOCK_SIZE) {
			next_block_size *= 2;
		}
		auto block = std::malloc(block_size);
		if (!block) {
			throw std::bad_alloc();
		}
		blocks.push_back(block);
		allocated += block_size;
		capacity = block_size;
		position = 0;
	}

	std::vector<void *> blocks;
	size_t capacity = 0;
	size_t position = 0;
	size_t allocated = 0;
	size_t next_block_size = INITIAL_BLOCK_SIZE;
};

} // namespace duckdb_parquet
