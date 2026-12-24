//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_bitpacking.hpp
//
// Unpacking of groups of 32 bit-packed values, as the C++ reader unpacks them. The extension cannot include the
// engine, so the kernels are a copy.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <type_traits>
#include <utility>

// Copied from src/include/duckdb/common/autovec.hpp and src/include/duckdb/common/bitpacking.hpp (unpacking only).
#if (defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 12)) && (defined(__x86_64__) || defined(__aarch64__)) &&  \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define PARQUET_V2_AUTOVEC 1
#else
#define PARQUET_V2_AUTOVEC 0
#endif
#if PARQUET_V2_AUTOVEC && defined(__x86_64__)
#define PARQUET_V2_AUTOVEC_X86 1
#else
#define PARQUET_V2_AUTOVEC_X86 0
#endif
#if defined(_MSC_VER)
#define PARQUET_V2_RESTRICT
#else
#define PARQUET_V2_RESTRICT __restrict
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define PARQUET_V2_IS_BIG_ENDIAN 1
#else
#define PARQUET_V2_IS_BIG_ENDIAN 0
#endif

namespace duckdb {
namespace parquet_v2 {
namespace bitpacking {

static constexpr uint32_t BITPACKING_GROUP_SIZE = 32;

//! Gather packed bytes into words and extract the fields with scalar arithmetic.
template <uint32_t WIDTH, class T>
struct ByteWindowUnpack {
	static constexpr bool SUPPORTED = PARQUET_V2_AUTOVEC && std::is_integral<T>::value && WIDTH > 0 && WIDTH <= 32 &&
	                                  WIDTH < sizeof(T) * 8;
#if PARQUET_V2_AUTOVEC
	using UInt8x16 = uint8_t __attribute__((vector_size(16)));
	static constexpr uint32_t window_bits = WIDTH + 8 - std::gcd(WIDTH, uint32_t(8));
	// narrow outputs whose window exceeds 16 bits would otherwise gather four lanes at a time
	static constexpr bool wide = PARQUET_V2_AUTOVEC_X86 && (sizeof(T) >= 4 ? WIDTH <= 13 : window_bits > 16);
	static constexpr bool packed_word = wide && WIDTH <= 4 && 8 % WIDTH == 0;
	using ArmWord = std::conditional_t<sizeof(T) == 1 || window_bits <= 8, uint8_t,
	                                   std::conditional_t<sizeof(T) <= 2 || window_bits <= 16, uint16_t, uint32_t>>;
	using X86Word = std::conditional_t<!wide && window_bits <= 16, uint16_t, uint32_t>;
	using Word = std::conditional_t<PARQUET_V2_AUTOVEC_X86, X86Word, ArmWord>;
	static constexpr bool wide_window = wide || (PARQUET_V2_AUTOVEC_X86 && sizeof(T) <= 2 && window_bits <= 16);
#if defined(__AVX2__)
	static constexpr uint32_t register_bytes = 32;
#else
	static constexpr uint32_t register_bytes = 16;
#endif
	// A broadcast packed word can shift directly into one register of output values.
	static constexpr uint32_t lanes =
	    packed_word ? register_bytes / sizeof(T) : (wide_window ? register_bytes : 16) / sizeof(Word);
	// Split the gather when the packed input spans two 16-byte windows.
	static constexpr uint32_t window_lanes = lanes * WIDTH > 128 ? lanes / 2 : lanes;
	static constexpr uint64_t reserve = packed_word ? 0 : (16 + 4 * WIDTH - 1) / (4 * WIDTH);

	template <uint32_t PHASE, uint32_t EXTRA, std::size_t... I>
	static inline auto Gather(UInt8x16 window, std::index_sequence<I...>) {
		// A wrapped index supplies only bits above the last field, which the mask discards.
		return __builtin_shufflevector(
		    window, window,
		    static_cast<int>(((PHASE + (I / sizeof(Word)) * WIDTH) / 8 + I % sizeof(Word) + EXTRA) % 16)...);
	}

	template <uint32_t PHASE, std::size_t... I>
	static constexpr auto Multipliers(std::index_sequence<I...>) {
		// Multiply 16-bit lanes to align the fields for a shared right shift.
		return std::array<uint16_t, sizeof...(I)> {
		    static_cast<uint16_t>(1u << (16 - WIDTH - ((PHASE + I * WIDTH) % 8)))...};
	}

	template <uint32_t BASE>
	__attribute__((always_inline)) static inline void Decode(const uint8_t *PARQUET_V2_RESTRICT input,
	                                                         T *PARQUET_V2_RESTRICT output, T frame) {
		constexpr uint32_t phase = BASE * WIDTH % 8;
		constexpr Word mask = static_cast<Word>((uint64_t(1) << WIDTH) - 1);
		constexpr bool spills = window_bits > 8 * sizeof(Word);
		Word packed;
		Word words[window_lanes];
		Word extra[window_lanes];
		for (uint32_t start = 0; start < lanes; start += window_lanes) {
			if constexpr (packed_word) {
				std::memcpy(&packed, input + BASE * WIDTH / 32 * sizeof(packed), sizeof(packed));
			} else {
				UInt8x16 window;
				std::memcpy(&window, input + (BASE + start) * WIDTH / 8, sizeof(window));
				auto low = Gather<phase, 0>(window, std::make_index_sequence<window_lanes * sizeof(Word)> {});
				std::memcpy(words, &low, sizeof(low));
				if constexpr (spills) {
					auto high = Gather<phase, 1>(window, std::make_index_sequence<window_lanes * sizeof(Word)> {});
					std::memcpy(extra, &high, sizeof(high));
				}
			}
			// Vectorize the extraction at the input word width even when the result is widened.
#if defined(__clang__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(undefined_behavior_sanitizer)
#pragma clang loop unroll(disable) vectorize(assume_safety) vectorize_width(window_lanes) interleave_count(1)
#endif
#elif defined(__GNUC__)
#pragma GCC unroll 1
#endif
			for (uint32_t i = 0; i < window_lanes; ++i) {
				const uint32_t shift = (phase + i * WIDTH) % 8;
				if constexpr (packed_word) {
					output[i] = static_cast<T>(frame + ((packed >> (BASE * WIDTH % 32 + i * WIDTH)) & mask));
				} else if constexpr (PARQUET_V2_AUTOVEC_X86 && sizeof(Word) == 2 && WIDTH % 8 != 0) {
					constexpr uint32_t alignment = 16 - WIDTH;
					static constexpr auto multipliers = Multipliers<phase>(std::make_index_sequence<window_lanes> {});
					Word aligned = static_cast<Word>(uint32_t(words[i]) * multipliers[i]);
					output[start + i] = static_cast<T>(frame + (aligned >> alignment));
				} else {
					Word value = words[i] >> shift;
					if constexpr (spills) {
						// A byte lane shifted left by eight contributes no bits.
						if (sizeof(Word) > 1 || shift != 0) {
							value |= static_cast<Word>(extra[i] << (8 - shift));
						}
					}
					output[start + i] = static_cast<T>(frame + (value & mask));
				}
			}
		}
	}

	template <std::size_t... I>
	__attribute__((always_inline)) static inline void Group(const uint32_t *PARQUET_V2_RESTRICT input,
	                                                        T *PARQUET_V2_RESTRICT output, T frame,
	                                                        std::index_sequence<I...>) {
		(Decode<I * lanes>(reinterpret_cast<const uint8_t *>(input), output + I * lanes, frame), ...);
	}
	__attribute__((always_inline)) static inline void UnpackGroup(const uint32_t *PARQUET_V2_RESTRICT input,
	                                                              T *PARQUET_V2_RESTRICT output, T frame) {
		Group(input, output, frame, std::make_index_sequence<32 / lanes> {});
	}
#endif
};

//! The on-disk format uses native 8/16-bit words for narrow values and native 32-bit words otherwise.
template <class T>
using PackedWord = std::conditional_t<(sizeof(T) < sizeof(uint32_t)), T, uint32_t>;
template <class T>
static inline T LoadWord(const T *PARQUET_V2_RESTRICT p) {
	T v;
	std::memcpy(&v, static_cast<const void *>(p), sizeof(T)); // unaligned-safe word load
	return v;
}
template <uint32_t WIDTH>
static constexpr uint64_t Mask() {
	if constexpr (WIDTH == 64) {
		return ~uint64_t(0);
	} else if constexpr (WIDTH == 0) {
		return 0;
	} else {
		return (uint64_t(1) << WIDTH) - 1;
	}
}
//! BITS (at most 64) bits of the 32-bit word stream, starting at bit OFFSET
template <uint32_t BITS, uint64_t OFFSET>
static inline uint64_t LoadBits(const uint32_t *PARQUET_V2_RESTRICT in) {
	constexpr uint64_t word_index = OFFSET / 32;
	constexpr uint32_t shift = OFFSET % 32;
	uint64_t value = uint64_t(LoadWord(in + word_index)) >> shift;
	if constexpr (shift + BITS > 32) { // guard, or the last value of a group reads past the packed buffer
		value |= uint64_t(LoadWord(in + word_index + 1)) << (32 - shift);
	}
	if constexpr (shift + BITS > 64) {
		value |= uint64_t(LoadWord(in + word_index + 2)) << (64 - shift);
	}
	return value & Mask<BITS>();
}
template <uint32_t WIDTH, class OUT_T, std::size_t INDEX>
static inline void UnpackValue(const uint32_t *PARQUET_V2_RESTRICT in, OUT_T *PARQUET_V2_RESTRICT out, OUT_T frame) {
	static_assert(WIDTH <= sizeof(OUT_T) * 8, "Bitpacking width exceeds output type width");
	if constexpr (sizeof(OUT_T) <= sizeof(uint32_t)) {
		constexpr uint64_t bits = 8 * sizeof(OUT_T);
		constexpr uint64_t bit_position = INDEX * WIDTH;
		constexpr uint64_t word_index = bit_position / bits;
		constexpr uint32_t shift = bit_position % bits;
		constexpr uint32_t mask = uint32_t(Mask<WIDTH>());
		const OUT_T *PARQUET_V2_RESTRICT r = reinterpret_cast<const OUT_T *>(in);
		if constexpr (shift + WIDTH <= bits) {
			out[INDEX] = OUT_T(OUT_T((uint32_t(LoadWord(r + word_index)) >> shift) & mask) + frame);
		} else {
			out[INDEX] = OUT_T(OUT_T(((uint32_t(LoadWord(r + word_index)) >> shift) |
			                          (uint32_t(LoadWord(r + word_index + 1)) << (bits - shift))) &
			                         mask) +
			                   frame);
		}
	} else {
		static_assert(sizeof(OUT_T) == sizeof(uint64_t), "Unsupported output type for bitpacking");
		out[INDEX] = OUT_T(LoadBits<WIDTH, INDEX * WIDTH>(in) + frame);
	}
}
template <uint32_t WIDTH, class OUT_T, std::size_t... I>
static inline void UnpackBlockUnrolled(const uint32_t *PARQUET_V2_RESTRICT in, OUT_T *PARQUET_V2_RESTRICT out,
                                       OUT_T frame, std::index_sequence<I...>) {
	// in/out stay restrict parameters: a [&] closure would lose that and reload the words per value
	(UnpackValue<WIDTH, OUT_T, I>(in, out, frame), ...);
}
template <uint32_t WIDTH, class OUT_T>
static inline void UnpackBlock(const uint32_t *PARQUET_V2_RESTRICT in, OUT_T *PARQUET_V2_RESTRICT out,
                               OUT_T frame = 0) {
	if constexpr (WIDTH == 0) {
		for (uint32_t i = 0; i < BITPACKING_GROUP_SIZE; i++) {
			out[i] = frame;
		}
	} else if constexpr (WIDTH == 8 * sizeof(OUT_T) &&
	                     (!PARQUET_V2_IS_BIG_ENDIAN || sizeof(OUT_T) == sizeof(PackedWord<OUT_T>))) {
		// void casts: the word pointers carry no alignment guarantee at narrow-type offsets
		std::memcpy(static_cast<void *>(out), static_cast<const void *>(in), BITPACKING_GROUP_SIZE * sizeof(OUT_T));
		if (frame) {
			for (uint32_t i = 0; i < BITPACKING_GROUP_SIZE; i++) {
				out[i] = OUT_T(out[i] + frame);
			}
		}
	} else {
		UnpackBlockUnrolled<WIDTH, OUT_T>(in, out, frame, std::make_index_sequence<BITPACKING_GROUP_SIZE> {});
	}
}
//! The group decoders of one width: fast decodes a group that at least reserve groups follow, generic any group
template <class OUT_T>
struct GroupKernels {
	using Decode = void (*)(const uint32_t *PARQUET_V2_RESTRICT in, OUT_T *PARQUET_V2_RESTRICT out, OUT_T frame);
	Decode fast;
	Decode generic;
	uint64_t reserve;
};
template <class OUT_T, uint32_t WIDTH>
static constexpr GroupKernels<OUT_T> MakeGroupKernels() {
	using Shuffle = ByteWindowUnpack<WIDTH, OUT_T>;
	if constexpr (Shuffle::SUPPORTED) {
		return {Shuffle::UnpackGroup, UnpackBlock<WIDTH, OUT_T>, Shuffle::reserve};
	} else {
		return {UnpackBlock<WIDTH, OUT_T>, UnpackBlock<WIDTH, OUT_T>, 0};
	}
}
template <class OUT_T, std::size_t... W>
static GroupKernels<OUT_T> GroupKernelsImpl(uint32_t width, std::index_sequence<W...>) {
	static constexpr GroupKernels<OUT_T> table[] = {MakeGroupKernels<OUT_T, uint32_t(W)>()...};
	return table[width];
}

//! Unpacks `groups` groups of 32 values of `width` bits (at most the bits of OUT_T, which is unsigned) from the 32-bit
//! words at `in`, in the order Parquet bit-packs them (LSB first)
template <class OUT_T>
static void UnpackGroups(const uint8_t *in, OUT_T *out, uint64_t groups, uint32_t width) {
	static_assert(std::is_unsigned<OUT_T>::value, "the kernels unpack unsigned values");
	const auto kernels = GroupKernelsImpl<OUT_T>(width, std::make_index_sequence<sizeof(OUT_T) * 8 + 1> {});
	const auto words = reinterpret_cast<const uint32_t *>(in);
	const uint64_t fast = groups > kernels.reserve ? groups - kernels.reserve : 0;
	uint64_t group = 0;
	for (; group < fast; ++group) {
		kernels.fast(words + group * width, out + group * BITPACKING_GROUP_SIZE, OUT_T(0));
	}
	for (; group < groups; ++group) {
		kernels.generic(words + group * width, out + group * BITPACKING_GROUP_SIZE, OUT_T(0));
	}
}

} // namespace bitpacking
} // namespace parquet_v2
} // namespace duckdb
