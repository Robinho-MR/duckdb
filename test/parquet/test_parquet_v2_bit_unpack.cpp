#include "catch.hpp"
#include "parquet_decoding.hpp"

#include <random>
#include <stdexcept>
#include <vector>

namespace duckdb {
namespace parquet_v2 {
// the extension's definition, which throws the same message, is not linked into the test bundle
void ThrowOutOfBuffer() {
	throw std::runtime_error("Out of buffer");
}
} // namespace parquet_v2
} // namespace duckdb

using duckdb::parquet_v2::ByteBuffer;
using duckdb::parquet_v2::DECODE_PADDING;
using duckdb::parquet_v2::DecodeUtils;

namespace {

// Packs the values LSB first at bit offset `start`, independently of the extension's unpacking
std::vector<uint8_t> Pack(const std::vector<uint64_t> &values, uint8_t width, uint32_t start) {
	std::vector<uint8_t> bytes((start + values.size() * width + 7) / 8 + DECODE_PADDING, 0);
	uint64_t position = start;
	for (auto value : values) {
		for (uint8_t bit = 0; bit < width; bit++, position++) {
			bytes[position / 8] |= static_cast<uint8_t>(((value >> bit) & 1) << (position % 8));
		}
	}
	return bytes;
}

template <class T>
void CheckWidth(uint8_t width, std::mt19937_64 &random) {
	const uint64_t mask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
	for (uint64_t count : {1, 7, 31, 32, 33, 63, 64, 95, 96, 100, 257, 2048, 2049}) {
		for (uint32_t start : {0, 1, 3, 7}) {
			std::vector<uint64_t> values(count);
			for (auto &value : values) {
				value = random() & mask;
			}
			if (count > 2) {
				values[0] = mask;
				values[1] = 0;
			}
			auto bytes = Pack(values, width, start);
			// the first read starts at bit `start`, then the rest is read in two calls, the second one unaligned
			ByteBuffer buffer(bytes.data(), bytes.size() - DECODE_PADDING);
			uint8_t bit_pos = 0;
			std::vector<T> skipped(start);
			if (start > 0) {
				DecodeUtils::BitUnpack<T>(buffer, bit_pos, skipped.data(), 1, static_cast<uint8_t>(start));
			}
			std::vector<T> out(count);
			const auto first = count / 3;
			DecodeUtils::BitUnpack<T>(buffer, bit_pos, out.data(), first, width);
			DecodeUtils::BitUnpack<T>(buffer, bit_pos, out.data() + first, count - first, width);
			for (uint64_t i = 0; i < count; i++) {
				if (out[i] != static_cast<T>(values[i])) {
					FAIL("width " << int(width) << " count " << count << " start " << start << " row " << i << ": "
					              << uint64_t(out[i]) << " != " << values[i]);
				}
			}
			REQUIRE(buffer.GetOffset() == (start + count * width) / 8);
			REQUIRE(bit_pos == (start + count * width) % 8);
		}
	}
}

} // namespace

TEST_CASE("parquet_v2: bit unpacking matches a reference packing at every width", "[parquet]") {
	std::mt19937_64 random(42);
	for (uint8_t width = 0; width <= 8; width++) {
		CheckWidth<uint8_t>(width, random);
	}
	for (uint8_t width = 0; width <= 32; width++) {
		CheckWidth<uint32_t>(width, random);
	}
	for (uint8_t width = 0; width <= 64; width++) {
		CheckWidth<uint64_t>(width, random);
	}
}

TEST_CASE("parquet_v2: bit unpacking refuses to read past the buffer", "[parquet]") {
	std::vector<uint8_t> bytes(4 * 32 + DECODE_PADDING, 0);
	ByteBuffer buffer(bytes.data(), 4 * 32 - 1);
	uint8_t bit_pos = 0;
	std::vector<uint32_t> out(32);
	REQUIRE_THROWS_WITH(DecodeUtils::BitUnpack<uint32_t>(buffer, bit_pos, out.data(), 32, 32),
	                    Catch::Contains("Out of buffer"));
}
