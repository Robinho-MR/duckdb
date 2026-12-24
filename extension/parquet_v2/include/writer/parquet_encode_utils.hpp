//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/parquet_encode_utils.hpp
//
// The integer encodings the Parquet encoders share: ULEB128 varints, zigzag and the LSB-first bit packing of the
// RLE/bit-packing hybrid and DELTA_BINARY_PACKED.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/parquet_write_common.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

struct ParquetEncodeUtils {
	template <class T>
	static void VarintEncode(T value, WriteStream &ser) {
		auto remaining = static_cast<uint64_t>(value);
		do {
			auto byte = static_cast<uint8_t>(remaining & 127);
			remaining >>= 7;
			if (remaining != 0) {
				byte |= 128;
			}
			ser.Write<uint8_t>(byte);
		} while (remaining != 0);
	}

	static uint64_t IntToZigzag(int64_t n) {
		return (static_cast<uint64_t>(n) << 1) ^ static_cast<uint64_t>(n >> 63);
	}

	//! Packs `count` values of `width` bits LSB first into count * width / 8 bytes; count is a multiple of 8
	template <class T>
	static void BitPackAligned(const T *src, data_ptr_t dst, idx_t count, uint8_t width) {
		D_ASSERT(count % 8 == 0);
		if (width == 0) {
			return;
		}
		uint8_t current = 0;
		uint8_t current_bits = 0;
		for (idx_t i = 0; i < count; i++) {
			auto value = static_cast<uint64_t>(src[i]);
			uint8_t remaining = width;
			while (remaining > 0) {
				const uint8_t take = MinValue<uint8_t>(remaining, static_cast<uint8_t>(8 - current_bits));
				const auto mask = static_cast<uint64_t>((1u << take) - 1);
				current = static_cast<uint8_t>(current | ((value & mask) << current_bits));
				value >>= take;
				current_bits = static_cast<uint8_t>(current_bits + take);
				remaining = static_cast<uint8_t>(remaining - take);
				if (current_bits == 8) {
					*dst++ = current;
					current = 0;
					current_bits = 0;
				}
			}
		}
	}

	//! The bits needed for the largest of `count` values
	static uint8_t MinimumBitWidth(const uint64_t *src, idx_t count) {
		uint64_t max_value = 0;
		for (idx_t i = 0; i < count; i++) {
			max_value |= src[i];
		}
		uint8_t width = 0;
		while (max_value != 0) {
			width++;
			max_value >>= 1;
		}
		return width;
	}

	static uint8_t ComputeBitWidthFromMaxValue(idx_t max_value) {
		if (max_value == 0) {
			return 0;
		}
		uint8_t ret = 1;
		while (((static_cast<idx_t>(1) << ret) - 1) < max_value) {
			ret++;
		}
		return ret;
	}

	static uint8_t ComputeBitWidthFromValueCount(idx_t value_count) {
		if (value_count == 0) {
			return 0;
		}
		if (value_count == 1) {
			// a singleton dictionary only emits index 0, but the dictionary bit width of a page is never 0
			return 1;
		}
		return ComputeBitWidthFromMaxValue(value_count - 1);
	}
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
