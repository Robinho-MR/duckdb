//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_decoding.hpp
//
// The building blocks of the Parquet encodings: a bounds-checked byte buffer, bit unpacking, varints, and the RLE /
// bit-packed hybrid and DELTA_BINARY_PACKED decoders.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_bitpacking.hpp"
#include "parquet_v2_common.hpp"

#include <algorithm>

namespace duckdb {
namespace parquet_v2 {

//! The zeroed bytes a decoded buffer has past its end, so that bit unpacking can load whole words
constexpr idx_t DECODE_PADDING = 16;

[[noreturn]] void ThrowOutOfBuffer();

//! Accounts the plain allocations of the small buffers of a reader against memory_limit, with one reservation
class SmallBufferAccount {
public:
	//! Changes the accounted bytes from `old_bytes` to `new_bytes`. Growing can fail with an out of memory error
	void Change(const Context &context, idx_t old_bytes, idx_t new_bytes) {
		const auto target = total - old_bytes + new_bytes;
		if (!reservation) {
			reservation.reset(new cxx::MemoryReservation(context.ReserveMemory(target)));
		} else {
			reservation->Resize(target);
		}
		total = target;
	}

private:
	idx_t total = 0;
	unique_ptr<cxx::MemoryReservation> reservation;
};

//! A reusable buffer whose contents are left uninitialized, so that a size from a corrupt file is not paid for in
//! memory until the bytes are written. Only the DECODE_PADDING bytes past the end are zeroed. A large buffer is a
//! buffer-managed block tagged PARQUET_READER; a small one a plain allocation reserved through the owner's account.
//! Either is allocated with the context the owner sets in its slot for the duration of a read.
class DecodeBuffer {
public:
	//! Below this size a block costs more than its evictability is worth: such buffers are plain allocations
	static constexpr idx_t MANAGED_SIZE_THRESHOLD = 131072;

	//! Where the context of the current read is found, and the account of the small buffers. Both outlive the buffer
	void SetContextSlot(const Context *const *slot, SmallBufferAccount &account_p) {
		context_slot = slot;
		account = &account_p;
	}

	//! Makes room for `size` bytes, discarding the contents
	uint8_t *Resize(idx_t size) {
		const Context *context = context_slot ? *context_slot : nullptr;
		if (size >= MANAGED_SIZE_THRESHOLD && context) {
			ReleaseHeap(*context);
			current = managed.Resize(*context, size + DECODE_PADDING);
		} else {
			managed.Reset();
			if (!heap || size > heap_capacity) {
				const auto old_bytes = heap ? heap_capacity + DECODE_PADDING : 0;
				heap.reset();
				if (context) {
					// reserved before it is allocated, so a buffer over the limit fails before the memory is used
					account->Change(*context, old_bytes, size + DECODE_PADDING);
					accounted = size + DECODE_PADDING;
				}
				heap.reset(new uint8_t[size + DECODE_PADDING]);
				heap_capacity = size;
			}
			current = heap.get();
		}
		std::fill_n(current + size, DECODE_PADDING, uint8_t(0));
		return current;
	}
	uint8_t *Data() const {
		return current;
	}

private:
	void ReleaseHeap(const Context &context) {
		if (accounted) {
			account->Change(context, accounted, 0);
			accounted = 0;
		}
		heap.reset();
		heap_capacity = 0;
	}

	const Context *const *context_slot = nullptr;
	SmallBufferAccount *account = nullptr;
	unique_ptr<uint8_t[]> heap;
	idx_t heap_capacity = 0;
	//! The bytes of heap reserved through the account
	idx_t accounted = 0;
	cxx::ManagedBuffer managed {cxx::MemoryTag::PARQUET_READER};
	uint8_t *current = nullptr;
};

//! A view of bytes being decoded, which checks every read against its end
class ByteBuffer {
public:
	ByteBuffer() = default;
	ByteBuffer(const_data_ptr_t ptr_p, idx_t len_p) : ptr(ptr_p), len(len_p) {
	}

	const_data_ptr_t GetCurrentLoc() const {
		return ptr + offset;
	}
	const_data_ptr_t GetPtrAt(idx_t position) const {
		return ptr + position;
	}
	idx_t GetOffset() const {
		return offset;
	}
	idx_t GetRemaining() const {
		return len - offset;
	}
	bool CheckAvailable(idx_t req_len) const {
		return req_len <= len - offset;
	}
	void Available(idx_t req_len) const {
		if (!CheckAvailable(req_len)) {
			ThrowOutOfBuffer();
		}
	}
	void Inc(idx_t increment) {
		Available(increment);
		offset += increment;
	}
	void UnsafeInc(idx_t increment) {
		offset += increment;
	}
	template <class T>
	T Read() {
		Available(sizeof(T));
		return UnsafeRead<T>();
	}
	template <class T>
	T UnsafeRead() {
		auto val = Load<T>(ptr + offset);
		offset += sizeof(T);
		return val;
	}
	template <class T>
	T UnsafeGet() const {
		return Load<T>(ptr + offset);
	}

private:
	const_data_ptr_t ptr = nullptr;
	idx_t len = 0;
	idx_t offset = 0;
};

struct DecodeUtils {
	template <class T, bool CHECKED = true>
	static T VarintDecode(ByteBuffer &buf) {
		T result = 0;
		uint8_t shift = 0;
		while (true) {
			auto byte = CHECKED ? buf.Read<uint8_t>() : buf.UnsafeRead<uint8_t>();
			result |= static_cast<T>(byte & 127) << shift;
			if ((byte & 128) == 0) {
				break;
			}
			shift += 7;
			if (shift > sizeof(T) * 8) {
				throw cxx::InvalidInputException("Varint-decoding found too large number");
			}
		}
		return result;
	}

	static int64_t ZigzagToInt(uint64_t x) {
		return static_cast<int64_t>((x >> 1) ^ (~(x & 1) + 1));
	}

	//! Unpacks count values of width bits, LSB first, starting bit_pos bits into the current byte. The buffer must have
	//! DECODE_PADDING readable bytes past its end
	template <class T>
	static void BitUnpack(ByteBuffer &src, uint8_t &bit_pos, T *dst, idx_t count, uint8_t width) {
		if (width > sizeof(T) * 8) {
			Throw<cxx::IOException>(
			    "The width (%d) of the bitpacked data exceeds the maximum width (%d) for the target "
			    "type, the file might be corrupted.",
			    static_cast<int>(width), static_cast<int>(sizeof(T) * 8));
		}
		const idx_t total_bits = bit_pos + count * width;
		src.Available((total_bits + 7) / 8);
		const auto base = src.GetCurrentLoc();
		// as in the C++ reader, whole groups of 32 that start on a byte are unpacked by the group kernels
		idx_t first = 0;
		if constexpr (std::is_unsigned<T>::value) {
			if (bit_pos == 0 && width > 0 && count >= bitpacking::BITPACKING_GROUP_SIZE) {
				const auto groups = count / bitpacking::BITPACKING_GROUP_SIZE;
				bitpacking::UnpackGroups<T>(base, dst, groups, width);
				first = groups * bitpacking::BITPACKING_GROUP_SIZE;
			}
		}
		if (width == 0) {
			std::fill_n(dst, count, static_cast<T>(0));
		} else if (width <= 56) {
			const uint64_t mask = (uint64_t(1) << width) - 1;
			idx_t bit = bit_pos + first * width;
			for (idx_t i = first; i < count; i++, bit += width) {
				auto word = Load<uint64_t>(base + (bit >> 3));
				dst[i] = static_cast<T>((word >> (bit & 7)) & mask);
			}
		} else {
			const uint64_t mask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
			idx_t bit = bit_pos + first * width;
			for (idx_t i = first; i < count; i++, bit += width) {
				auto p = base + (bit >> 3);
				auto shift = bit & 7;
				auto word = Load<uint64_t>(p);
				uint64_t value = word >> shift;
				if (shift > 0) {
					value |= static_cast<uint64_t>(p[8]) << (64 - shift);
				}
				dst[i] = static_cast<T>(value & mask);
			}
		}
		src.UnsafeInc(total_bits >> 3);
		bit_pos = static_cast<uint8_t>(total_bits & 7);
	}

	static uint8_t ComputeBitWidthFromMaxValue(idx_t max_value) {
		uint8_t ret = 0;
		while (ret < 64 && (static_cast<uint64_t>(max_value) >> ret) != 0) {
			ret++;
		}
		return ret;
	}
};

//! The RLE / bit-packed hybrid encoding of definition levels, dictionary indexes and booleans
class RleBpDecoder {
public:
	RleBpDecoder() = default;
	RleBpDecoder(const_data_ptr_t buffer, idx_t buffer_len, uint32_t bit_width)
	    : buffer(buffer, buffer_len), bit_width(static_cast<uint8_t>(bit_width)) {
		if (bit_width >= 64) {
			throw cxx::InvalidInputException("Decode bit width too large");
		}
		byte_encoded_len = static_cast<uint8_t>((bit_width + 7) / 8);
		max_val = (uint64_t(1) << bit_width) - 1;
	}

	//! Whether the next batch_size values are all `value`, which then can be skipped without decoding them
	bool HasRepeatedBatch(uint32_t batch_size, uint64_t value) {
		if (repeat_count == 0 && literal_count == 0) {
			NextCounts();
		}
		return repeat_count >= batch_size && current_value == value;
	}
	void SkipRepeatedBatch(uint32_t batch_size) {
		repeat_count -= batch_size;
	}

	template <class T>
	void GetBatch(T *values, uint32_t batch_size) {
		uint32_t values_read = 0;
		while (values_read < batch_size) {
			if (repeat_count > 0) {
				auto repeat_batch = std::min<uint32_t>(batch_size - values_read, repeat_count);
				std::fill_n(values + values_read, repeat_batch, static_cast<T>(current_value));
				repeat_count -= repeat_batch;
				values_read += repeat_batch;
			} else if (literal_count > 0) {
				auto literal_batch = std::min<uint32_t>(batch_size - values_read, literal_count);
				DecodeUtils::BitUnpack<T>(buffer, bitpack_pos, values + values_read, literal_batch, bit_width);
				literal_count -= literal_batch;
				values_read += literal_batch;
			} else {
				NextCounts();
			}
		}
	}

private:
	void NextCounts() {
		if (bitpack_pos != 0) {
			buffer.Inc(1);
			bitpack_pos = 0;
		}
		auto indicator_value = DecodeUtils::VarintDecode<uint32_t>(buffer);
		if (indicator_value & 1) {
			literal_count = (indicator_value >> 1) * 8;
		} else {
			repeat_count = indicator_value >> 1;
			current_value = 0;
			buffer.Available(byte_encoded_len);
			for (idx_t i = 0; i < byte_encoded_len; i++) {
				current_value |= static_cast<uint64_t>(buffer.GetCurrentLoc()[i]) << (i * 8);
			}
			buffer.UnsafeInc(byte_encoded_len);
			if (repeat_count > 0 && current_value > max_val) {
				throw cxx::InvalidInputException("Payload value bigger than allowed. Corrupted file?");
			}
		}
		if (repeat_count == 0 && literal_count == 0 && buffer.GetRemaining() == 0) {
			ThrowOutOfBuffer();
		}
	}

	ByteBuffer buffer;
	uint8_t bit_width = 0;
	uint64_t current_value = 0;
	uint32_t repeat_count = 0;
	uint32_t literal_count = 0;
	uint8_t byte_encoded_len = 0;
	uint64_t max_val = 0;
	uint8_t bitpack_pos = 0;
};

//! The DELTA_BINARY_PACKED encoding of integers
class DbpDecoder {
public:
	DbpDecoder(const_data_ptr_t data, idx_t data_len) : buffer(data, data_len) {
		block_size_in_values = DecodeUtils::VarintDecode<uint64_t>(buffer);
		number_of_miniblocks_per_block = DecodeUtils::VarintDecode<uint64_t>(buffer);
		if (number_of_miniblocks_per_block == 0) {
			throw cxx::InvalidInputException(
			    "Parquet file has invalid number of miniblocks per block for DELTA_BINARY_PACKED");
		}
		number_of_values_in_a_miniblock = block_size_in_values / number_of_miniblocks_per_block;
		total_value_count = DecodeUtils::VarintDecode<uint64_t>(buffer);
		previous_value = DecodeUtils::ZigzagToInt(DecodeUtils::VarintDecode<uint64_t>(buffer));
		if (!(block_size_in_values % number_of_miniblocks_per_block == 0 && number_of_values_in_a_miniblock > 0 &&
		      number_of_values_in_a_miniblock % GROUP_SIZE == 0)) {
			throw cxx::InvalidInputException("Parquet file has invalid block sizes for DELTA_BINARY_PACKED");
		}
		miniblock_index = number_of_miniblocks_per_block - 1;
		miniblock_offset = number_of_values_in_a_miniblock;
	}

	idx_t TotalValues() const {
		return total_value_count;
	}
	idx_t BytesConsumed() const {
		return buffer.GetOffset();
	}

	template <class T>
	void GetBatch(T *target, idx_t batch_size) {
		if (read_values + batch_size > total_value_count) {
			throw cxx::InvalidInputException("DBP decode did not find enough values");
		}
		read_values += batch_size;
		if (batch_size == 0) {
			return;
		}
		idx_t target_offset = 0;
		if (is_first_value) {
			target[0] = static_cast<T>(previous_value);
			target_offset++;
			is_first_value = false;
		}
		while (target_offset < batch_size) {
			const idx_t next = std::min(batch_size - target_offset, unpacked_count - unpacked_offset);
			if (next != 0) {
				auto previous = static_cast<uint64_t>(previous_value);
				const auto delta = static_cast<uint64_t>(min_delta);
				for (idx_t i = 0; i < next; i++) {
					previous = previous + delta + unpacked[unpacked_offset + i];
					target[target_offset + i] = static_cast<T>(previous);
				}
				previous_value = static_cast<int64_t>(static_cast<T>(previous));
				target_offset += next;
				unpacked_offset += next;
				continue;
			}
			if (miniblock_offset == number_of_values_in_a_miniblock) {
				miniblock_offset = 0;
				if (++miniblock_index == number_of_miniblocks_per_block) {
					min_delta = DecodeUtils::ZigzagToInt(DecodeUtils::VarintDecode<uint64_t>(buffer));
					buffer.Available(number_of_miniblocks_per_block);
					bitwidths_offset = buffer.GetOffset();
					buffer.UnsafeInc(number_of_miniblocks_per_block);
					miniblock_index = 0;
				}
			}
			const auto width = buffer.GetPtrAt(bitwidths_offset)[miniblock_index];
			const auto remaining = batch_size - target_offset;
			const auto max_count =
			    std::min<idx_t>(UNPACKED_CAPACITY, ((remaining + GROUP_SIZE - 1) / GROUP_SIZE) * GROUP_SIZE);
			unpacked_count = std::min<idx_t>(max_count, number_of_values_in_a_miniblock - miniblock_offset);
			miniblock_offset += unpacked_count;
			uint8_t bit_pos = 0;
			DecodeUtils::BitUnpack<uint64_t>(buffer, bit_pos, unpacked, unpacked_count, width);
			unpacked_offset = 0;
		}
	}

	//! Consumes the rest of the current miniblock, so that BytesConsumed is where the encoded data ends
	void Finalize() {
		if (miniblock_offset == number_of_values_in_a_miniblock) {
			return;
		}
		if (miniblock_offset > number_of_values_in_a_miniblock) {
			throw cxx::InvalidInputException("Parquet file has invalid miniblocks for DELTA_BINARY_PACKED");
		}
		const auto width = buffer.GetPtrAt(bitwidths_offset)[miniblock_index];
		const auto rest = number_of_values_in_a_miniblock - miniblock_offset;
		buffer.Inc((rest * width + 7) / 8);
		miniblock_offset = number_of_values_in_a_miniblock;
		unpacked_offset = unpacked_count;
	}

private:
	static constexpr idx_t GROUP_SIZE = 32;
	static constexpr idx_t UNPACKED_CAPACITY = 4 * GROUP_SIZE;

	ByteBuffer buffer;
	idx_t block_size_in_values = 0;
	idx_t number_of_miniblocks_per_block = 0;
	idx_t number_of_values_in_a_miniblock = 0;
	idx_t total_value_count = 0;
	int64_t previous_value = 0;
	bool is_first_value = true;
	idx_t read_values = 0;
	int64_t min_delta = 0;
	idx_t miniblock_index = 0;
	idx_t bitwidths_offset = 0;
	idx_t miniblock_offset = 0;
	uint64_t unpacked[UNPACKED_CAPACITY];
	idx_t unpacked_offset = 0;
	idx_t unpacked_count = 0;
};

} // namespace parquet_v2
} // namespace duckdb
