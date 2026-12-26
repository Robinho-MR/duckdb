//===----------------------------------------------------------------------===//
//                         DuckDB
//
// core_functions_v2_keys.hpp
//
// The keys the aggregates of core_functions compare and store values by,
// written against the stable C++ API.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "core_functions_v2.hpp"
#include "duckdb_v2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace duckdb {
namespace core_functions_v2 {

using cxx::Arena;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::SortKeyEncoder;
using cxx::SortKeyOrder;
using cxx::Value;
using cxx::Vector;
using cxx::VectorType;
using cxx::VectorView;

//! How the values of a type are compared and stored
enum class KeyKind { SIGNED, UNSIGNED, FLOAT, DOUBLE, SIGNED128, UNSIGNED128, STRING, SORT_KEY, VALUE_KEY };

struct KeyFormat {
	KeyKind kind;
	//! The size of a SIGNED or UNSIGNED value, in bytes
	idx_t width = 0;
};

//! The format of a type without a VARIANT, by the physical type the engine's histogram dispatches on
inline KeyFormat KeyFormatOf(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::UTINYINT:
		return {KeyKind::UNSIGNED, 1};
	case LogicalTypeId::USMALLINT:
		return {KeyKind::UNSIGNED, 2};
	case LogicalTypeId::UINTEGER:
		return {KeyKind::UNSIGNED, 4};
	case LogicalTypeId::UBIGINT:
		return {KeyKind::UNSIGNED, 8};
	case LogicalTypeId::TINYINT:
		return {KeyKind::SIGNED, 1};
	case LogicalTypeId::SMALLINT:
		return {KeyKind::SIGNED, 2};
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::DATE:
		return {KeyKind::SIGNED, 4};
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return {KeyKind::SIGNED, 8};
	case LogicalTypeId::FLOAT:
		return {KeyKind::FLOAT};
	case LogicalTypeId::DOUBLE:
		return {KeyKind::DOUBLE};
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UUID:
		// a UUID is stored as an integer whose order is the UUID order
		return {KeyKind::SIGNED128};
	case LogicalTypeId::UHUGEINT:
		return {KeyKind::UNSIGNED128};
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::BIT:
	case LogicalTypeId::BIGNUM:
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::GEOGRAPHY:
		return {KeyKind::STRING};
	default:
		return {KeyKind::SORT_KEY};
	}
}

inline KeyFormat KeyFormatOf(const LogicalType &type) {
	if (ContainsVariant(type)) {
		// SortKeyEncoder has no VARIANT case
		return {KeyKind::VALUE_KEY};
	}
	switch (type.GetTypeId()) {
	case LogicalTypeId::DECIMAL: {
		auto internal = type.GetDecimalInternalTypeId();
		// a DECIMAL wider than 38 digits is binned by its sort key: its BIGNUM blob does not compare as bytes
		return internal == LogicalTypeId::BIGNUM ? KeyFormat {KeyKind::SORT_KEY} : KeyFormatOf(internal);
	}
	case LogicalTypeId::ENUM:
		return KeyFormatOf(type.GetEnumInternalTypeId());
	default:
		return KeyFormatOf(type.GetTypeId());
	}
}

inline bool IsFixed(KeyKind kind) {
	return kind == KeyKind::SIGNED || kind == KeyKind::UNSIGNED || kind == KeyKind::FLOAT || kind == KeyKind::DOUBLE;
}

inline bool IsWide(KeyKind kind) {
	return kind == KeyKind::SIGNED128 || kind == KeyKind::UNSIGNED128;
}

//! A 128-bit integer as a key whose order is the order of the values
struct WideKey {
	uint64_t upper;
	uint64_t lower;

	bool operator<(const WideKey &other) const {
		return upper != other.upper ? upper < other.upper : lower < other.lower;
	}
	bool operator==(const WideKey &other) const {
		return upper == other.upper && lower == other.lower;
	}
	bool operator!=(const WideKey &other) const {
		return !(*this == other);
	}
};

constexpr uint64_t SIGN_64 = uint64_t(1) << 63;
constexpr uint32_t SIGN_32 = uint32_t(1) << 31;

//! A fixed-size value as a key whose unsigned order is the SQL order of the values: every NaN is one value after all
//! numbers, and -0.0 is 0.0.
template <KeyKind KIND, idx_t WIDTH>
inline uint64_t FixedKeyOf(const char *value) {
	if constexpr (KIND == KeyKind::SIGNED) {
		int64_t number;
		if constexpr (WIDTH == 1) {
			int8_t v;
			std::memcpy(&v, value, sizeof(v));
			number = v;
		} else if constexpr (WIDTH == 2) {
			int16_t v;
			std::memcpy(&v, value, sizeof(v));
			number = v;
		} else if constexpr (WIDTH == 4) {
			int32_t v;
			std::memcpy(&v, value, sizeof(v));
			number = v;
		} else {
			std::memcpy(&number, value, sizeof(number));
		}
		return static_cast<uint64_t>(number) ^ SIGN_64;
	} else if constexpr (KIND == KeyKind::UNSIGNED) {
		uint64_t number = 0;
		std::memcpy(&number, value, WIDTH);
		return number;
	} else if constexpr (KIND == KeyKind::FLOAT) {
		float number;
		std::memcpy(&number, value, sizeof(number));
		if (std::isnan(number)) {
			number = std::numeric_limits<float>::quiet_NaN();
		} else if (number == 0) {
			number = 0;
		}
		uint32_t bits;
		std::memcpy(&bits, &number, sizeof(bits));
		return (bits & SIGN_32) ? ~bits : (bits | SIGN_32);
	} else {
		double number;
		std::memcpy(&number, value, sizeof(number));
		if (std::isnan(number)) {
			number = std::numeric_limits<double>::quiet_NaN();
		} else if (number == 0) {
			number = 0;
		}
		uint64_t bits;
		std::memcpy(&bits, &number, sizeof(bits));
		return (bits & SIGN_64) ? ~bits : (bits | SIGN_64);
	}
}

template <KeyKind KIND>
using Kind = std::integral_constant<KeyKind, KIND>;
template <idx_t WIDTH>
using Width = std::integral_constant<idx_t, WIDTH>;

//! Calls `fun` with the kind and width of a fixed-size format as types, so that it reads keys without a dispatch
template <class FUN>
inline auto DispatchFixed(const KeyFormat &format, FUN &&fun) {
	switch (format.kind) {
	case KeyKind::SIGNED:
		switch (format.width) {
		case 1:
			return fun(Kind<KeyKind::SIGNED> {}, Width<1> {});
		case 2:
			return fun(Kind<KeyKind::SIGNED> {}, Width<2> {});
		case 4:
			return fun(Kind<KeyKind::SIGNED> {}, Width<4> {});
		default:
			return fun(Kind<KeyKind::SIGNED> {}, Width<8> {});
		}
	case KeyKind::UNSIGNED:
		switch (format.width) {
		case 1:
			return fun(Kind<KeyKind::UNSIGNED> {}, Width<1> {});
		case 2:
			return fun(Kind<KeyKind::UNSIGNED> {}, Width<2> {});
		case 4:
			return fun(Kind<KeyKind::UNSIGNED> {}, Width<4> {});
		default:
			return fun(Kind<KeyKind::UNSIGNED> {}, Width<8> {});
		}
	case KeyKind::FLOAT:
		return fun(Kind<KeyKind::FLOAT> {}, Width<sizeof(float)> {});
	default:
		return fun(Kind<KeyKind::DOUBLE> {}, Width<sizeof(double)> {});
	}
}

inline uint64_t FixedKey(const KeyFormat &format, const char *value) {
	return DispatchFixed(format, [value](auto kind, auto width) {
		return FixedKeyOf<decltype(kind)::value, decltype(width)::value>(value);
	});
}

inline idx_t FixedSize(const KeyFormat &format) {
	switch (format.kind) {
	case KeyKind::FLOAT:
		return sizeof(float);
	case KeyKind::DOUBLE:
		return sizeof(double);
	default:
		return format.width;
	}
}

constexpr idx_t WIDE_SIZE = 2 * sizeof(uint64_t);

//! The key of a 128-bit integer stored as its low and then its high 64 bits; flipping the sign bit is its own inverse
template <bool IS_SIGNED>
inline WideKey WideKeyOf(const char *value) {
	WideKey key;
	std::memcpy(&key.lower, value, sizeof(uint64_t));
	std::memcpy(&key.upper, value + sizeof(uint64_t), sizeof(uint64_t));
	if (IS_SIGNED) {
		key.upper ^= SIGN_64;
	}
	return key;
}

inline WideKey WideKeyOf(const KeyFormat &format, const char *value) {
	return format.kind == KeyKind::SIGNED128 ? WideKeyOf<true>(value) : WideKeyOf<false>(value);
}

inline void WriteWideKey(const KeyFormat &format, WideKey key, char *out) {
	if (format.kind == KeyKind::SIGNED128) {
		key.upper ^= SIGN_64;
	}
	std::memcpy(out, &key.lower, sizeof(uint64_t));
	std::memcpy(out + sizeof(uint64_t), &key.upper, sizeof(uint64_t));
}

constexpr idx_t PREFIX_SIZE = sizeof(uint64_t);

//! 8 bytes as a big-endian integer
inline uint64_t BigEndianLoad(const char *data) {
	uint64_t result = 0;
	for (idx_t i = 0; i < PREFIX_SIZE; i++) {
		result = (result << 8) | static_cast<uint8_t>(data[i]);
	}
	return result;
}

//! The first 8 bytes of a key, big-endian and zero-padded: a smaller prefix means a smaller key
inline uint64_t BytesPrefix(std::string_view bytes) {
	char buffer[PREFIX_SIZE] = {};
	if (!bytes.empty()) {
		std::memcpy(buffer, bytes.data(), (std::min)(bytes.size(), PREFIX_SIZE));
	}
	return BigEndianLoad(buffer);
}

//! `BytesPrefix` of a string read in place: a short inlined string is loaded with its padding, which is masked off
inline uint64_t BlobPrefix(const cxx::blob_t &blob) {
	const idx_t size = blob.size();
	if (size >= PREFIX_SIZE) {
		return BigEndianLoad(blob.data());
	}
	if (size == 0) {
		return 0;
	}
	if (!blob.is_inlined()) {
		return BytesPrefix(blob.view());
	}
	// the inlined bytes have room for 12, so 8 can be loaded
	return BigEndianLoad(blob.value.inlined.inlined) & (~uint64_t(0) << ((PREFIX_SIZE - size) * 8));
}

//! Makes a vector readable through `GetView`: a layout without a read view (compressed or shredded) is flattened, and
//! so is a DICTIONARY LIST, which is read through its entries
inline void MakeReadable(const Vector &vector, bool is_list) {
	const auto vector_type = vector.GetVectorType();
	if (vector_type == VectorType::OTHER || (is_list && vector_type == VectorType::DICTIONARY)) {
		vector.Flatten();
	}
}

//! The keys of the rows of one vector
class KeyReader {
public:
	KeyReader(const KeyFormat &format_p, const Vector &vector_p) : format(format_p), vector(vector_p) {
		if (format.kind != KeyKind::VALUE_KEY) {
			MakeReadable(vector, false);
			view = vector.GetView();
		}
	}

	//! Whether a row is valid, for every kind but VALUE_KEY
	bool ViewIsValid(idx_t row) const {
		return view.IsValid(row);
	}

	//! The bytes of the element a row reads, for an element of `size` bytes
	const char *Element(idx_t row, idx_t size) const {
		return view.Data<char>() + view.SelAt(row) * size;
	}

	//! The string a row reads, for the STRING kind
	const cxx::blob_t &Blob(idx_t row) const {
		return view.Data<cxx::blob_t>()[view.SelAt(row)];
	}

	bool IsValid(idx_t row) {
		if (format.kind != KeyKind::VALUE_KEY) {
			return view.IsValid(row);
		}
		value.emplace(vector.GetValue(row));
		value_row = row;
		return !value->IsNull();
	}

	//! The key of a fixed-size value
	uint64_t Fixed(idx_t row) const {
		return FixedKey(format, FixedData(row));
	}

	//! The bytes of a fixed-size value, zero-extended
	uint64_t FixedBits(idx_t row) const {
		uint64_t bits = 0;
		std::memcpy(&bits, FixedData(row), FixedSize(format));
		return bits;
	}

	//! The key of a 128-bit integer
	WideKey Wide(idx_t row) const {
		return WideKeyOf(format, view.Data<char>() + view.SelAt(row) * WIDE_SIZE);
	}

	//! The key of a string, or the sort or value key of any other value, valid until the next call
	std::string_view Bytes(idx_t row) {
		switch (format.kind) {
		case KeyKind::STRING:
			return view.Data<cxx::blob_t>()[view.SelAt(row)].view();
		case KeyKind::VALUE_KEY:
			buffer.clear();
			AppendValueKey(Current(row), buffer);
			return buffer;
		default:
			if (!encoder) {
				// built on the first non-NULL value: a vector of only NULLs may have a type without sort keys
				encoder.emplace(vector, SortKeyOrder {});
			}
			buffer.clear();
			encoder->Encode(row, buffer);
			return buffer;
		}
	}

	//! The value of a row, for the VALUE_KEY kind
	Value TakeValue(idx_t row) {
		Current(row);
		auto result = std::move(*value);
		value.reset();
		return result;
	}

private:
	const char *FixedData(idx_t row) const {
		return view.Data<char>() + view.SelAt(row) * FixedSize(format);
	}

	const Value &Current(idx_t row) {
		if (!value || value_row != row) {
			value.emplace(vector.GetValue(row));
			value_row = row;
		}
		return *value;
	}

	KeyFormat format;
	const Vector &vector;
	VectorView view {};
	std::optional<SortKeyEncoder> encoder;
	std::optional<Value> value;
	idx_t value_row = 0;
	std::string buffer;
};

//! Bytes kept in the arena of the states
struct KeyBytes {
	const char *data;
	idx_t size;
	//! `BytesPrefix` of the bytes, compared first
	uint64_t prefix;

	std::string_view View() const {
		return std::string_view(data, size);
	}
};

template <class T>
T *AllocateArray(Arena &arena, idx_t count) {
	if (count == 0) {
		return nullptr;
	}
	auto raw = reinterpret_cast<uintptr_t>(arena.Allocate(count * sizeof(T) + alignof(T)));
	const auto aligned = (raw + alignof(T) - 1) & ~static_cast<uintptr_t>(alignof(T) - 1);
	return reinterpret_cast<T *>(aligned);
}

inline KeyBytes CopyBytes(Arena &arena, std::string_view bytes) {
	if (bytes.empty()) {
		return {nullptr, 0, 0};
	}
	auto data = reinterpret_cast<char *>(arena.Allocate(bytes.size()));
	std::memcpy(data, bytes.data(), bytes.size());
	return {data, bytes.size(), BytesPrefix(bytes)};
}

inline cxx::LogicalType MapOf(cxx::Factory &factory, const cxx::LogicalType &key, const cxx::LogicalType &value) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(cxx::Value::Create(factory, key));
	params.emplace_back(cxx::Value::Create(factory, value));
	return factory.CreateType(cxx::LogicalTypeId::MAP, params);
}

inline cxx::LogicalType ListOf(cxx::Factory &factory, const cxx::LogicalType &element) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(cxx::Value::Create(factory, element));
	return factory.CreateType(cxx::LogicalTypeId::LIST, params);
}

} // namespace core_functions_v2
} // namespace duckdb
