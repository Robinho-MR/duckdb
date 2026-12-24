//===----------------------------------------------------------------------===//
//                         DuckDB
//
// util/xxhash64.hpp
//
// XXH64 (seed 0 by default), the hash of Parquet bloom filters. A plain port of the reference algorithm; the result
// is the same as the XXH64 the engine bundles with zstd.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <cstring>

namespace duckdb {
namespace parquet_v2 {

struct XXHash64 {
	static constexpr uint64_t PRIME_1 = 0x9E3779B185EBCA87ULL;
	static constexpr uint64_t PRIME_2 = 0xC2B2AE3D27D4EB4FULL;
	static constexpr uint64_t PRIME_3 = 0x165667B19E3779F9ULL;
	static constexpr uint64_t PRIME_4 = 0x85EBCA77C2B2AE63ULL;
	static constexpr uint64_t PRIME_5 = 0x27D4EB2F165667C5ULL;

	static uint64_t Rotl(uint64_t x, int r) {
		return (x << r) | (x >> (64 - r));
	}

	static uint64_t Read64(const uint8_t *p) {
		uint64_t v;
		std::memcpy(&v, p, sizeof(v));
		return v;
	}

	static uint32_t Read32(const uint8_t *p) {
		uint32_t v;
		std::memcpy(&v, p, sizeof(v));
		return v;
	}

	static uint64_t Round(uint64_t acc, uint64_t input) {
		acc += input * PRIME_2;
		acc = Rotl(acc, 31);
		acc *= PRIME_1;
		return acc;
	}

	static uint64_t MergeRound(uint64_t acc, uint64_t val) {
		val = Round(0, val);
		acc ^= val;
		acc = acc * PRIME_1 + PRIME_4;
		return acc;
	}

	static uint64_t Hash(const void *input, size_t len, uint64_t seed = 0) {
		auto p = static_cast<const uint8_t *>(input);
		const uint8_t *end = p + len;
		uint64_t h64;
		if (len >= 32) {
			const uint8_t *limit = end - 32;
			uint64_t v1 = seed + PRIME_1 + PRIME_2;
			uint64_t v2 = seed + PRIME_2;
			uint64_t v3 = seed + 0;
			uint64_t v4 = seed - PRIME_1;
			do {
				v1 = Round(v1, Read64(p));
				p += 8;
				v2 = Round(v2, Read64(p));
				p += 8;
				v3 = Round(v3, Read64(p));
				p += 8;
				v4 = Round(v4, Read64(p));
				p += 8;
			} while (p <= limit);
			h64 = Rotl(v1, 1) + Rotl(v2, 7) + Rotl(v3, 12) + Rotl(v4, 18);
			h64 = MergeRound(h64, v1);
			h64 = MergeRound(h64, v2);
			h64 = MergeRound(h64, v3);
			h64 = MergeRound(h64, v4);
		} else {
			h64 = seed + PRIME_5;
		}
		h64 += static_cast<uint64_t>(len);
		while (p + 8 <= end) {
			const uint64_t k1 = Round(0, Read64(p));
			h64 ^= k1;
			h64 = Rotl(h64, 27) * PRIME_1 + PRIME_4;
			p += 8;
		}
		if (p + 4 <= end) {
			h64 ^= static_cast<uint64_t>(Read32(p)) * PRIME_1;
			h64 = Rotl(h64, 23) * PRIME_2 + PRIME_3;
			p += 4;
		}
		while (p < end) {
			h64 ^= (*p) * PRIME_5;
			h64 = Rotl(h64, 11) * PRIME_1;
			p++;
		}
		h64 ^= h64 >> 33;
		h64 *= PRIME_2;
		h64 ^= h64 >> 29;
		h64 *= PRIME_3;
		h64 ^= h64 >> 32;
		return h64;
	}
};

} // namespace parquet_v2
} // namespace duckdb
