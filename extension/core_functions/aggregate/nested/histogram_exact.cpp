#include "core_functions_v2.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// histogram_exact, written against the stable C++ API. Its parameters are (T, LIST(T)): the binder unifies the
// argument with the element type of the bins and casts both. The bins of a group are sorted and deduplicated as the
// engine's binned histogram does: fixed-size values by their value (NaN after every number, -0.0 equal to 0.0),
// 128-bit integers by their value, strings by their bytes and every other type by its sort key, or a type holding a
// VARIANT by a key built from its values. A value that matches no bin is counted in the "other values" bucket.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::AggregateFunction;
using cxx::Arena;
using cxx::Factory;
using cxx::list_entry_t;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::SortKeyDecoder;
using cxx::SortKeyEncoder;
using cxx::SortKeyOrder;
using cxx::Value;
using cxx::Vector;
using cxx::VectorType;
using cxx::VectorView;

constexpr idx_t ARG = 0;
constexpr idx_t BINS = 1;

//! How the values of a type are compared and stored
enum class KeyKind { SIGNED, UNSIGNED, FLOAT, DOUBLE, SIGNED128, UNSIGNED128, STRING, SORT_KEY, VALUE_KEY };

struct KeyFormat {
	KeyKind kind;
	//! The size of a SIGNED or UNSIGNED value, in bytes
	idx_t width = 0;
};

//! The format of a type without a VARIANT, by the physical type the engine's histogram dispatches on
KeyFormat KeyFormatOf(LogicalTypeId id) {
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

KeyFormat KeyFormatOf(const LogicalType &type) {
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

bool IsFixed(KeyKind kind) {
	return kind == KeyKind::SIGNED || kind == KeyKind::UNSIGNED || kind == KeyKind::FLOAT || kind == KeyKind::DOUBLE;
}

bool IsWide(KeyKind kind) {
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
uint64_t FixedKeyOf(const char *value) {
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
auto DispatchFixed(const KeyFormat &format, FUN &&fun) {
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

uint64_t FixedKey(const KeyFormat &format, const char *value) {
	return DispatchFixed(format, [value](auto kind, auto width) {
		return FixedKeyOf<decltype(kind)::value, decltype(width)::value>(value);
	});
}

idx_t FixedSize(const KeyFormat &format) {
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
WideKey WideKeyOf(const char *value) {
	WideKey key;
	std::memcpy(&key.lower, value, sizeof(uint64_t));
	std::memcpy(&key.upper, value + sizeof(uint64_t), sizeof(uint64_t));
	if (IS_SIGNED) {
		key.upper ^= SIGN_64;
	}
	return key;
}

WideKey WideKeyOf(const KeyFormat &format, const char *value) {
	return format.kind == KeyKind::SIGNED128 ? WideKeyOf<true>(value) : WideKeyOf<false>(value);
}

void WriteWideKey(const KeyFormat &format, WideKey key, char *out) {
	if (format.kind == KeyKind::SIGNED128) {
		key.upper ^= SIGN_64;
	}
	std::memcpy(out, &key.lower, sizeof(uint64_t));
	std::memcpy(out + sizeof(uint64_t), &key.upper, sizeof(uint64_t));
}

constexpr idx_t PREFIX_SIZE = sizeof(uint64_t);

//! 8 bytes as a big-endian integer
uint64_t BigEndianLoad(const char *data) {
	uint64_t result = 0;
	for (idx_t i = 0; i < PREFIX_SIZE; i++) {
		result = (result << 8) | static_cast<uint8_t>(data[i]);
	}
	return result;
}

//! The first 8 bytes of a key, big-endian and zero-padded: a smaller prefix means a smaller key
uint64_t BytesPrefix(std::string_view bytes) {
	char buffer[PREFIX_SIZE] = {};
	if (!bytes.empty()) {
		std::memcpy(buffer, bytes.data(), (std::min)(bytes.size(), PREFIX_SIZE));
	}
	return BigEndianLoad(buffer);
}

//! `BytesPrefix` of a string read in place: a short inlined string is loaded with its padding, which is masked off
uint64_t BlobPrefix(const cxx::blob_t &blob) {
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
void MakeReadable(const Vector &vector, bool is_list) {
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

using BinValues = std::shared_ptr<const std::vector<Value>>;

//! The state of a group: its sorted, distinct bins and a count per bin plus the "other values" count. Everything but
//! the VARIANT values is arena memory; the bins never change once set, so states share their values.
struct HistogramState {
	bool is_set;
	idx_t bin_count;
	//! The keys of fixed-size bins
	uint64_t *fixed_keys;
	//! The bytes of fixed-size bins, as `KeyReader::FixedBits` reads them: -0.0 and 0.0 have one key, not one value
	uint64_t *fixed_bits;
	//! The keys of 128-bit integer bins
	WideKey *wide_keys;
	//! The keys of the other bins
	KeyBytes *byte_keys;
	//! bin_count + 1 counts: the last one counts the values that match no bin
	uint64_t *counts;
	//! For a type holding a VARIANT: the bin values, in key order
	BinValues *values;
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

KeyBytes CopyBytes(Arena &arena, std::string_view bytes) {
	if (bytes.empty()) {
		return {nullptr, 0, 0};
	}
	auto data = reinterpret_cast<char *>(arena.Allocate(bytes.size()));
	std::memcpy(data, bytes.data(), bytes.size());
	return {data, bytes.size(), BytesPrefix(bytes)};
}

//! The name of a type without an alias, for the types with an "other values" bucket
const char *UnaliasedName(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TINYINT:
		return "TINYINT";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::HUGEINT:
		return "HUGEINT";
	case LogicalTypeId::FLOAT:
		return "FLOAT";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE";
	case LogicalTypeId::DECIMAL:
		return "DECIMAL";
	case LogicalTypeId::UTINYINT:
		return "UTINYINT";
	case LogicalTypeId::USMALLINT:
		return "USMALLINT";
	case LogicalTypeId::UINTEGER:
		return "UINTEGER";
	case LogicalTypeId::UBIGINT:
		return "UBIGINT";
	case LogicalTypeId::UHUGEINT:
		return "UHUGEINT";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIME_TZ:
		return "TIME_TZ";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMP_TZ";
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return "TIMESTAMP_TZ_NS";
	case LogicalTypeId::TIMESTAMP_SEC:
		return "TIMESTAMP_SEC";
	case LogicalTypeId::TIMESTAMP_MS:
		return "TIMESTAMP_MS";
	case LogicalTypeId::TIMESTAMP_NS:
		return "TIMESTAMP_NS";
	case LogicalTypeId::VARCHAR:
		return "VARCHAR";
	case LogicalTypeId::BLOB:
		return "BLOB";
	case LogicalTypeId::STRUCT:
		return "STRUCT";
	case LogicalTypeId::LIST:
		return "LIST";
	default:
		return nullptr;
	}
}

//! The key of the "other values" bucket, as the engine's histogram writes it: the largest value of an integer, DECIMAL
//! or TIME type, infinity for the other numbers and timestamps, an empty string or BLOB, a STRUCT of NULLs or an empty
//! LIST. Types with an alias and all other types have no such bucket: their other values are left out.
std::optional<Value> OtherBucketValue(Factory &factory, const LogicalType &type) {
	const auto id = type.GetTypeId();
	const auto name = UnaliasedName(id);
	if (!name || type.GetName() != name) {
		return std::nullopt;
	}
	switch (id) {
	case LogicalTypeId::TINYINT:
		return Value::Create(factory, (std::numeric_limits<int8_t>::max)());
	case LogicalTypeId::SMALLINT:
		return Value::Create(factory, (std::numeric_limits<int16_t>::max)());
	case LogicalTypeId::INTEGER:
		return Value::Create(factory, (std::numeric_limits<int32_t>::max)());
	case LogicalTypeId::BIGINT:
		return Value::Create(factory, (std::numeric_limits<int64_t>::max)());
	case LogicalTypeId::HUGEINT:
		return Value::Create(
		    factory, cxx::int128_t {(std::numeric_limits<uint64_t>::max)(), (std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::UTINYINT:
		return Value::Create(factory, (std::numeric_limits<uint8_t>::max)());
	case LogicalTypeId::USMALLINT:
		return Value::Create(factory, (std::numeric_limits<uint16_t>::max)());
	case LogicalTypeId::UINTEGER:
		return Value::Create(factory, (std::numeric_limits<uint32_t>::max)());
	case LogicalTypeId::UBIGINT:
		return Value::Create(factory, (std::numeric_limits<uint64_t>::max)());
	case LogicalTypeId::UHUGEINT:
		return Value::Create(
		    factory, cxx::uint128_t {(std::numeric_limits<uint64_t>::max)(), (std::numeric_limits<uint64_t>::max)()});
	case LogicalTypeId::DECIMAL: {
		// the largest DECIMAL(w, s): w nines, s of them after the point
		const auto width = type.GetDecimalWidth();
		const auto scale = type.GetDecimalScale();
		std::string text = width > scale ? std::string(width - scale, '9') : "0";
		if (scale > 0) {
			text += "." + std::string(scale, '9');
		}
		return Value::Create(factory, cxx::varchar_t(text)).Cast(factory, type);
	}
	case LogicalTypeId::TIME:
		return Value::Create(factory, cxx::dtime_t {int64_t(24) * 60 * 60 * 1000000});
	case LogicalTypeId::TIME_TZ:
		return Value::Create(factory, cxx::dtime_tz_t(int64_t(24) * 60 * 60 * 1000000, -cxx::dtime_tz_t::MAX_OFFSET));
	case LogicalTypeId::DATE:
		return Value::Create(factory, cxx::date_t {(std::numeric_limits<int32_t>::max)()});
	case LogicalTypeId::TIMESTAMP:
		return Value::Create(factory, cxx::timestamp_t {(std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::TIMESTAMP_TZ:
		return Value::Create(factory, cxx::timestamp_tz_t {(std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return Value::Create(factory, cxx::timestamp_tz_ns_t {(std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::TIMESTAMP_SEC:
		return Value::Create(factory, cxx::timestamp_s_t {(std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::TIMESTAMP_MS:
		return Value::Create(factory, cxx::timestamp_ms_t {(std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::TIMESTAMP_NS:
		return Value::Create(factory, cxx::timestamp_ns_t {(std::numeric_limits<int64_t>::max)()});
	case LogicalTypeId::FLOAT:
		return Value::Create(factory, std::numeric_limits<float>::infinity());
	case LogicalTypeId::DOUBLE:
		return Value::Create(factory, std::numeric_limits<double>::infinity());
	case LogicalTypeId::VARCHAR:
		return Value::Create(factory, cxx::varchar_t(""));
	case LogicalTypeId::BLOB:
		return Value::Create(factory, cxx::blob_t(""));
	case LogicalTypeId::STRUCT: {
		std::vector<std::pair<std::string, Value>> fields;
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			fields.emplace_back(type.GetStructChildName(i), Value::CreateNull(factory, type.GetStructChildType(i)));
		}
		return Value::CreateStruct(factory, fields);
	}
	case LogicalTypeId::LIST:
		return Value::CreateList(factory, type.GetListChildType());
	default:
		return std::nullopt;
	}
}

std::string QuoteName(const std::string &name) {
	std::string result = "'";
	for (auto c : name) {
		result += c;
		if (c == '\'') {
			result += '\'';
		}
	}
	return result + "'";
}

//! The "other values" key as SQL, as the engine renders it in the collision error
std::string OtherBucketSQL(const LogicalType &type, const Value &value) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::VARCHAR:
		return "''";
	case LogicalTypeId::DOUBLE:
		return "1e1000";
	case LogicalTypeId::DECIMAL:
		if (type.GetDecimalInternalTypeId() == LogicalTypeId::BIGNUM) {
			return "'" + value.ToText() + "'::" + type.ToText();
		}
		return value.ToText();
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::BLOB:
		return "'" + value.ToText() + "'::" + type.ToText();
	case LogicalTypeId::STRUCT: {
		std::string result = "{";
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			if (i > 0) {
				result += ", ";
			}
			result += QuoteName(type.GetStructChildName(i)) + ": NULL::" + type.GetStructChildType(i).ToText();
		}
		return result + "}";
	}
	case LogicalTypeId::LIST:
		return "[]";
	default:
		return value.ToText();
	}
}

struct HistogramBindData {
	HistogramBindData(LogicalType type_p, KeyFormat format_p) : type(std::move(type_p)), format(format_p) {
	}

	//! The type of the argument and of the bins
	LogicalType type;
	KeyFormat format;
	//! The key of the "other values" bucket, unless the type has none
	std::optional<Value> other_value;
	//! The comparison key of `other_value`, for the collision check
	uint64_t other_fixed_key = 0;
	WideKey other_wide_key {0, 0};
	std::string other_bytes_key;
	std::string other_sql;

	bool operator==(const HistogramBindData &other) const {
		return type == other.type;
	}
};

void HistogramBind(AggregateFunction::BindInput &input) {
	auto type = input.GetArgType(ARG);
	const auto format = KeyFormatOf(type);
	HistogramBindData data(type.Copy(), format);
	auto &factory = input.GetContext().GetFactory();
	data.other_value = OtherBucketValue(factory, type);
	if (data.other_value) {
		std::vector<LogicalType> types;
		types.push_back(type.Copy());
		cxx::DataChunk chunk(factory, types);
		auto vector = chunk.GetVector(0);
		vector.SetSize(1);
		vector.SetValue(0, *data.other_value);
		KeyReader keys(format, vector);
		if (IsFixed(format.kind)) {
			data.other_fixed_key = keys.Fixed(0);
		} else if (IsWide(format.kind)) {
			data.other_wide_key = keys.Wide(0);
		} else {
			data.other_bytes_key = std::string(keys.Bytes(0));
		}
		data.other_sql = OtherBucketSQL(type, *data.other_value);
	}
	input.SetBindData<HistogramBindData>(std::move(data));
}

void HistogramSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(HistogramState));
}

void HistogramInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		new (states[i]) HistogramState {false, 0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
	}
}

//! The bins argument of one update, read once a state needs its bins
class BinsReader {
public:
	BinsReader(const KeyFormat &format, Vector bins_p) : bins(std::move(bins_p)) {
		MakeReadable(bins, true);
		view = bins.GetView();
		elements.emplace(bins.GetChild(0));
		keys.emplace(format, *elements);
	}

	//! Sets the bins of a state from the bins of a row
	void Initialize(const KeyFormat &format, HistogramState &state, idx_t row, Arena &arena) {
		if (!view.IsValid(row)) {
			throw cxx::BinderException("Histogram bin list cannot be NULL");
		}
		const auto &entry = view.Data<list_entry_t>()[view.SelAt(row)];
		for (idx_t i = 0; i < entry.length; i++) {
			if (!keys->IsValid(entry.offset + i)) {
				throw cxx::BinderException("Histogram bin entry cannot be NULL");
			}
		}
		if (IsFixed(format.kind)) {
			InitializeFixed(state, entry, arena);
		} else if (IsWide(format.kind)) {
			InitializeWide(state, entry, arena);
		} else {
			InitializeBytes(format, state, entry, arena);
		}
		state.counts = AllocateArray<uint64_t>(arena, state.bin_count + 1);
		std::fill(state.counts, state.counts + state.bin_count + 1, uint64_t(0));
		state.is_set = true;
	}

private:
	void InitializeFixed(HistogramState &state, const list_entry_t &entry, Arena &arena) {
		fixed.clear();
		for (idx_t i = 0; i < entry.length; i++) {
			fixed.emplace_back(keys->Fixed(entry.offset + i), keys->FixedBits(entry.offset + i));
		}
		// equal keys keep the first bin in list order
		std::stable_sort(fixed.begin(), fixed.end(),
		                 [](const std::pair<uint64_t, uint64_t> &a, const std::pair<uint64_t, uint64_t> &b) {
			                 return a.first < b.first;
		                 });
		fixed.erase(std::unique(fixed.begin(), fixed.end(),
		                        [](const std::pair<uint64_t, uint64_t> &a, const std::pair<uint64_t, uint64_t> &b) {
			                        return a.first == b.first;
		                        }),
		            fixed.end());
		state.bin_count = fixed.size();
		state.fixed_keys = AllocateArray<uint64_t>(arena, fixed.size());
		state.fixed_bits = AllocateArray<uint64_t>(arena, fixed.size());
		for (idx_t i = 0; i < fixed.size(); i++) {
			state.fixed_keys[i] = fixed[i].first;
			state.fixed_bits[i] = fixed[i].second;
		}
	}

	void InitializeWide(HistogramState &state, const list_entry_t &entry, Arena &arena) {
		wide.clear();
		for (idx_t i = 0; i < entry.length; i++) {
			wide.push_back(keys->Wide(entry.offset + i));
		}
		std::sort(wide.begin(), wide.end());
		wide.erase(std::unique(wide.begin(), wide.end()), wide.end());
		state.bin_count = wide.size();
		state.wide_keys = AllocateArray<WideKey>(arena, wide.size());
		std::copy(wide.begin(), wide.end(), state.wide_keys);
	}

	void InitializeBytes(const KeyFormat &format, HistogramState &state, const list_entry_t &entry, Arena &arena) {
		bytes.clear();
		for (idx_t i = 0; i < entry.length; i++) {
			bytes.emplace_back(keys->Bytes(entry.offset + i));
		}
		order.resize(bytes.size());
		std::iota(order.begin(), order.end(), idx_t(0));
		std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) { return bytes[a] < bytes[b]; });
		order.erase(std::unique(order.begin(), order.end(), [&](idx_t a, idx_t b) { return bytes[a] == bytes[b]; }),
		            order.end());
		state.bin_count = order.size();
		state.byte_keys = AllocateArray<KeyBytes>(arena, order.size());
		for (idx_t i = 0; i < order.size(); i++) {
			state.byte_keys[i] = CopyBytes(arena, bytes[order[i]]);
		}
		if (format.kind == KeyKind::VALUE_KEY) {
			auto values = std::make_shared<std::vector<Value>>();
			for (auto index : order) {
				values->push_back(keys->TakeValue(entry.offset + index));
			}
			state.values = new BinValues(std::move(values));
		}
	}

	Vector bins;
	VectorView view {};
	std::optional<Vector> elements;
	std::optional<KeyReader> keys;
	std::vector<std::pair<uint64_t, uint64_t>> fixed;
	std::vector<WideKey> wide;
	std::vector<std::string> bytes;
	std::vector<idx_t> order;
};

//! The bin of a value: the index of the bin it equals, or bin_count for the "other values" bucket
idx_t FindFixedBin(const HistogramState &state, uint64_t key) {
	const auto end = state.fixed_keys + state.bin_count;
	const auto entry = std::lower_bound(state.fixed_keys, end, key);
	return entry != end && *entry == key ? static_cast<idx_t>(entry - state.fixed_keys) : state.bin_count;
}

idx_t FindWideBin(const HistogramState &state, WideKey key) {
	const auto end = state.wide_keys + state.bin_count;
	const auto entry = std::lower_bound(state.wide_keys, end, key);
	return entry != end && *entry == key ? static_cast<idx_t>(entry - state.wide_keys) : state.bin_count;
}

//! Whether a bin orders before a key with the given prefix. With equal prefixes, a side of at most 8 bytes is a prefix
//! of the other, so the sizes decide; otherwise the bytes after the prefix do.
bool BinLess(const KeyBytes &bin, uint64_t prefix, std::string_view key) {
	if (bin.prefix != prefix) {
		return bin.prefix < prefix;
	}
	const auto min_size = (std::min)(bin.size, static_cast<idx_t>(key.size()));
	if (min_size > PREFIX_SIZE) {
		const auto cmp = std::memcmp(bin.data + PREFIX_SIZE, key.data() + PREFIX_SIZE, min_size - PREFIX_SIZE);
		if (cmp != 0) {
			return cmp < 0;
		}
	}
	return bin.size < key.size();
}

bool BinEquals(const KeyBytes &bin, uint64_t prefix, std::string_view key) {
	return bin.prefix == prefix && bin.size == key.size() &&
	       (bin.size <= PREFIX_SIZE ||
	        std::memcmp(bin.data + PREFIX_SIZE, key.data() + PREFIX_SIZE, bin.size - PREFIX_SIZE) == 0);
}

idx_t FindBytesBin(const HistogramState &state, uint64_t prefix, std::string_view key) {
	const auto end = state.byte_keys + state.bin_count;
	const auto entry =
	    std::lower_bound(state.byte_keys, end, key,
	                     [prefix](const KeyBytes &bin, std::string_view value) { return BinLess(bin, prefix, value); });
	return entry != end && BinEquals(*entry, prefix, key) ? static_cast<idx_t>(entry - state.byte_keys)
	                                                      : state.bin_count;
}

idx_t FindBytesBin(const HistogramState &state, std::string_view key) {
	return FindBytesBin(state, BytesPrefix(key), key);
}

//! Counts the rows of an update; `find_bin` gives the bin of a valid row, and is typed per key format so that the row
//! loop has no dispatch
template <bool VALUE_KEYS, class FIND_BIN>
void UpdateRows(AggregateFunction::UpdateInput &input, const KeyFormat &format, KeyReader &keys, FIND_BIN &&find_bin) {
	const auto row_count = input.GetRowCount();
	auto states = input.GetStates();
	std::optional<BinsReader> bins;
	std::optional<Arena> arena;
	for (idx_t row = 0; row < row_count; row++) {
		if (VALUE_KEYS ? !keys.IsValid(row) : !keys.ViewIsValid(row)) {
			continue;
		}
		auto &state = *static_cast<HistogramState *>(states[row]);
		if (!state.is_set) {
			if (!bins) {
				bins.emplace(format, input.GetArg(BINS));
				arena.emplace(input.GetArena());
			}
			bins->Initialize(format, state, row, *arena);
		}
		state.counts[find_bin(state, row)]++;
	}
}

void HistogramUpdate(AggregateFunction::UpdateInput &input) {
	const auto &data = input.GetBindData<HistogramBindData>();
	const auto &format = data.format;
	auto arg = input.GetArg(ARG);
	KeyReader keys(format, arg);
	switch (format.kind) {
	case KeyKind::SIGNED:
	case KeyKind::UNSIGNED:
	case KeyKind::FLOAT:
	case KeyKind::DOUBLE:
		DispatchFixed(format, [&](auto kind, auto width) {
			using KIND = decltype(kind);
			using WIDTH = decltype(width);
			UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
				return FindFixedBin(state, FixedKeyOf<KIND::value, WIDTH::value>(keys.Element(row, WIDTH::value)));
			});
		});
		break;
	case KeyKind::SIGNED128:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindWideBin(state, WideKeyOf<true>(keys.Element(row, WIDE_SIZE)));
		});
		break;
	case KeyKind::UNSIGNED128:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindWideBin(state, WideKeyOf<false>(keys.Element(row, WIDE_SIZE)));
		});
		break;
	case KeyKind::STRING:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			const auto &blob = keys.Blob(row);
			return FindBytesBin(state, BlobPrefix(blob), blob.view());
		});
		break;
	case KeyKind::SORT_KEY:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindBytesBin(state, keys.Bytes(row));
		});
		break;
	case KeyKind::VALUE_KEY:
		UpdateRows<true>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindBytesBin(state, keys.Bytes(row));
		});
		break;
	}
}

bool SameBins(const HistogramState &a, const HistogramState &b, KeyKind kind) {
	if (a.bin_count != b.bin_count) {
		return false;
	}
	for (idx_t i = 0; i < a.bin_count; i++) {
		const bool differ = IsFixed(kind)  ? a.fixed_keys[i] != b.fixed_keys[i]
		                    : IsWide(kind) ? a.wide_keys[i] != b.wide_keys[i]
		                                   : a.byte_keys[i].View() != b.byte_keys[i].View();
		if (differ) {
			return false;
		}
	}
	return true;
}

void HistogramCombine(AggregateFunction::CombineInput &input) {
	const auto &data = input.GetBindData<HistogramBindData>();
	const auto kind = data.format.kind;
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	std::optional<Arena> arena;
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const HistogramState *>(sources[i]);
		auto &target = *static_cast<HistogramState *>(targets[i]);
		if (!source.is_set) {
			continue;
		}
		if (!target.is_set) {
			// copy the bins and counts into the target's arena: the source's memory can be freed after the call
			if (!arena) {
				arena.emplace(input.GetArena());
			}
			target.bin_count = source.bin_count;
			if (IsFixed(kind)) {
				target.fixed_keys = AllocateArray<uint64_t>(*arena, source.bin_count);
				std::copy(source.fixed_keys, source.fixed_keys + source.bin_count, target.fixed_keys);
				target.fixed_bits = AllocateArray<uint64_t>(*arena, source.bin_count);
				std::copy(source.fixed_bits, source.fixed_bits + source.bin_count, target.fixed_bits);
			} else if (IsWide(kind)) {
				target.wide_keys = AllocateArray<WideKey>(*arena, source.bin_count);
				std::copy(source.wide_keys, source.wide_keys + source.bin_count, target.wide_keys);
			} else {
				target.byte_keys = AllocateArray<KeyBytes>(*arena, source.bin_count);
				for (idx_t bin = 0; bin < source.bin_count; bin++) {
					target.byte_keys[bin] = CopyBytes(*arena, source.byte_keys[bin].View());
				}
			}
			if (source.values) {
				target.values = new BinValues(*source.values);
			}
			target.counts = AllocateArray<uint64_t>(*arena, source.bin_count + 1);
			std::copy(source.counts, source.counts + source.bin_count + 1, target.counts);
			target.is_set = true;
			continue;
		}
		if (!SameBins(source, target, kind)) {
			throw cxx::NotImplementedException(
			    "Histogram - cannot combine histograms with different bin boundaries. "
			    "Bin boundaries must be the same for all histograms within the same group");
		}
		for (idx_t bin = 0; bin <= target.bin_count; bin++) {
			target.counts[bin] += source.counts[bin];
		}
	}
}

//! Whether a bin is the key of the "other values" bucket
bool BinIsOtherKey(const HistogramBindData &data, const HistogramState &state) {
	if (IsFixed(data.format.kind)) {
		return FindFixedBin(state, data.other_fixed_key) != state.bin_count;
	}
	if (IsWide(data.format.kind)) {
		return FindWideBin(state, data.other_wide_key) != state.bin_count;
	}
	return FindBytesBin(state, data.other_bytes_key) != state.bin_count;
}

void HistogramFinalize(AggregateFunction::FinalizeInput &input) {
	const auto &data = input.GetBindData<HistogramBindData>();
	const auto &format = data.format;
	const auto state_count = input.GetStateCount();
	const auto offset = input.GetResultOffset();
	auto states = input.GetStates();
	auto result = input.GetResult();
	const bool has_other = data.other_value.has_value();

	idx_t new_entries = 0;
	for (idx_t i = 0; i < state_count; i++) {
		const auto &state = *static_cast<const HistogramState *>(states[i]);
		if (!state.is_set) {
			continue;
		}
		new_entries += state.bin_count;
		if (has_other && state.counts[state.bin_count] > 0) {
			if (BinIsOtherKey(data, state)) {
				throw cxx::InvalidInputException("Histogram bin " + data.other_sql +
				                                 " collides with the key of the \"other values\" bucket, which has "
				                                 "entries - use a different bin value");
			}
			new_entries++;
		}
	}

	auto map_entries = result.GetChild(0);
	const auto old_size = map_entries.GetSize();
	map_entries.SetSize(old_size + new_entries);
	auto keys = map_entries.GetChild(0);
	auto counts = map_entries.GetChild(1);
	auto count_data = counts.GetDataMutable<uint64_t>();
	auto list_data = result.GetDataMutable<list_entry_t>();
	auto validity = result.GetValidityMutable();
	char *fixed_data =
	    IsFixed(format.kind) || IsWide(format.kind) ? static_cast<char *>(keys.GetDataMutable()) : nullptr;
	const auto fixed_size = FixedSize(format);
	cxx::varchar_t *string_data = format.kind == KeyKind::STRING ? keys.GetDataMutable<cxx::varchar_t>() : nullptr;
	std::optional<Arena> heap;
	std::optional<SortKeyDecoder> decoder;

	idx_t current = old_size;
	for (idx_t i = 0; i < state_count; i++) {
		const auto &state = *static_cast<const HistogramState *>(states[i]);
		auto &entry = list_data[offset + i];
		entry.offset = current;
		entry.length = 0;
		if (!state.is_set) {
			validity.SetInvalid(offset + i);
			continue;
		}
		for (idx_t bin = 0; bin < state.bin_count; bin++) {
			switch (format.kind) {
			case KeyKind::SIGNED:
			case KeyKind::UNSIGNED:
			case KeyKind::FLOAT:
			case KeyKind::DOUBLE:
				std::memcpy(fixed_data + current * fixed_size, &state.fixed_bits[bin], fixed_size);
				break;
			case KeyKind::SIGNED128:
			case KeyKind::UNSIGNED128:
				WriteWideKey(format, state.wide_keys[bin], fixed_data + current * WIDE_SIZE);
				break;
			case KeyKind::STRING: {
				if (!heap) {
					heap.emplace(keys.GetHeap());
				}
				const auto bytes = heap->AddBlob(state.byte_keys[bin].View());
				string_data[current] = cxx::varchar_t(bytes.data(), bytes.size());
				break;
			}
			case KeyKind::SORT_KEY:
				if (!decoder) {
					decoder.emplace(data.type, SortKeyOrder {});
				}
				decoder->Decode(state.byte_keys[bin].View(), keys, current);
				break;
			case KeyKind::VALUE_KEY:
				keys.SetValue(current, (**state.values)[bin]);
				break;
			}
			count_data[current] = state.counts[bin];
			current++;
		}
		if (has_other && state.counts[state.bin_count] > 0) {
			keys.SetValue(current, *data.other_value);
			count_data[current] = state.counts[state.bin_count];
			current++;
		}
		entry.length = current - entry.offset;
	}
}

void HistogramDestroy(AggregateFunction::DestroyInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		auto &state = *static_cast<HistogramState *>(states[i]);
		delete state.values;
		state.values = nullptr;
	}
}

LogicalType MapOf(Factory &factory, const LogicalType &key, const LogicalType &value) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, key));
	params.emplace_back(Value::Create(factory, value));
	return factory.CreateType(LogicalTypeId::MAP, params);
}

LogicalType ListOf(Factory &factory, const LogicalType &element) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, element));
	return factory.CreateType(LogicalTypeId::LIST, params);
}

} // namespace

void RegisterHistogramExactFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	auto function = AggregateFunction::Create(factory);
	function.SetName("histogram_exact");
	auto template_type = factory.CreateTemplateType("T");
	function.GetSignature()
	    .AddParameter("arg", template_type)
	    .AddParameter("bins", ListOf(factory, template_type))
	    .SetReturnType(MapOf(factory, template_type, factory.CreateType(LogicalTypeId::UBIGINT)));
	function.GetDocs()
	    .SetDescription("Returns a LIST of STRUCTs with the fields bucket and count matching the buckets exactly.")
	    .AddExample("", "histogram_exact(A, [0, 1, 2])");
	// a NULL bin list or bin entry throws in the update, different bin boundaries of one group in the combine, and a
	// bin that is the key of the "other values" bucket while that bucket has entries in the finalize
	function.SetFallibility(cxx::FunctionFallibility::FALLIBLE);
	function.SetBindCallback(HistogramBind)
	    .SetSizeCallback(HistogramSize)
	    .SetInitCallback(HistogramInit)
	    .SetUpdateCallback(HistogramUpdate)
	    .SetCombineCallback(HistogramCombine)
	    .SetFinalizeCallback(HistogramFinalize)
	    .SetDestroyCallback(HistogramDestroy);
	extension.Register(function);
}

} // namespace core_functions_v2
} // namespace duckdb
