#include "core_functions_v2.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// A comparison key built from a Value, for the types SortKeyEncoder does not cover (VARIANT). It keeps every stored
// type in the key. The one merge the engine's sort key does not make: VARIANT objects that differ only in their field
// order, as `Value::VariantToValue` gives the fields sorted by key.

namespace duckdb {
namespace core_functions_v2 {

using cxx::idx_t;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::Value;

namespace {

enum class KeyTag : char { NULL_VALUE = 'N', SCALAR = 'S', BYTES = 'B', COMPOSITE = 'C', VARIANT = 'V' };

void AppendLength(uint64_t length, std::string &out) {
	char bytes[sizeof(length)];
	std::memcpy(bytes, &length, sizeof(length));
	out.append(bytes, sizeof(bytes));
}

void AppendBytes(std::string_view bytes, std::string &out) {
	AppendLength(bytes.size(), out);
	out.append(bytes.data(), bytes.size());
}

//! The text of a FLOAT or DOUBLE, with -0.0 as 0.0 and every NaN alike, as the engine's sort key compares them
template <class T>
std::string FloatText(const Value &value) {
	const auto number = value.Get<T>();
	if (std::isnan(number)) {
		return "nan";
	}
	if (number == 0) {
		return "0";
	}
	return value.ToText();
}

} // namespace

bool ContainsVariant(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::VARIANT:
		return true;
	case LogicalTypeId::LIST:
		return ContainsVariant(type.GetListChildType());
	case LogicalTypeId::ARRAY:
		return ContainsVariant(type.GetArrayChildType());
	case LogicalTypeId::MAP:
		return ContainsVariant(type.GetMapKeyType()) || ContainsVariant(type.GetMapValueType());
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			if (ContainsVariant(type.GetStructChildType(i))) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			if (ContainsVariant(type.GetUnionMemberType(i))) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::TUPLE:
		return type.ToText().find("VARIANT") != std::string::npos;
	default:
		return false;
	}
}

void AppendValueKey(const Value &value, std::string &out) {
	if (value.IsNull()) {
		out.push_back(static_cast<char>(KeyTag::NULL_VALUE));
		return;
	}
	const auto type = value.GetLogicalType();
	const auto type_id = type.GetTypeId();
	if (type_id == LogicalTypeId::VARIANT) {
		// the stored value, with the type it was stored with; a VARIANT null is a NULL value
		out.push_back(static_cast<char>(KeyTag::VARIANT));
		AppendValueKey(value.VariantToValue(), out);
		return;
	}
	const auto child_count = value.GetChildCount();
	switch (type_id) {
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
	case LogicalTypeId::UNION:
		// the type text holds the field names and types
		out.push_back(static_cast<char>(KeyTag::COMPOSITE));
		AppendBytes(type.ToText(), out);
		AppendLength(child_count, out);
		for (idx_t i = 0; i < child_count; i++) {
			AppendValueKey(value.GetChild(i), out);
		}
		return;
	case LogicalTypeId::VARCHAR:
		out.push_back(static_cast<char>(KeyTag::BYTES));
		AppendBytes(type.ToText(), out);
		AppendBytes(value.Get<cxx::varchar_t>().view(), out);
		return;
	case LogicalTypeId::BLOB:
		out.push_back(static_cast<char>(KeyTag::BYTES));
		AppendBytes(type.ToText(), out);
		AppendBytes(value.Get<cxx::blob_t>().view(), out);
		return;
	case LogicalTypeId::FLOAT:
		out.push_back(static_cast<char>(KeyTag::SCALAR));
		AppendBytes(type.ToText(), out);
		AppendBytes(FloatText<float>(value), out);
		return;
	case LogicalTypeId::DOUBLE:
		out.push_back(static_cast<char>(KeyTag::SCALAR));
		AppendBytes(type.ToText(), out);
		AppendBytes(FloatText<double>(value), out);
		return;
	default:
		// the full type text keeps DECIMAL widths and scales, and integer widths, apart
		out.push_back(static_cast<char>(KeyTag::SCALAR));
		AppendBytes(type.ToText(), out);
		AppendBytes(value.ToText(), out);
		return;
	}
}

//===--------------------------------------------------------------------===//
// Exact values
//===--------------------------------------------------------------------===//
// Each part is a tag, NULL or VALUE, then its payload: the bytes of a fixed-size value, a length and the bytes of a
// string, the children of a composite, or for a VARIANT the type text and the payload of the value it holds. The type
// of every other part follows from the type of its parent, except for the children of a TUPLE, whose type text is
// stored.

namespace {

constexpr char EXACT_NULL = 'N';
constexpr char EXACT_VALUE = 'V';

template <class T>
void AppendRaw(const T &value, std::string &out) {
	static_assert(std::is_trivially_copyable<T>::value, "raw values are copied as bytes");
	char bytes[sizeof(T)];
	std::memcpy(bytes, &value, sizeof(T));
	out.append(bytes, sizeof(T));
}

std::string_view TakeBytes(std::string_view &bytes, idx_t size) {
	if (bytes.size() < size) {
		throw cxx::InternalException("an exact value is truncated");
	}
	auto result = bytes.substr(0, size);
	bytes.remove_prefix(size);
	return result;
}

template <class T>
T ReadRaw(std::string_view &bytes) {
	T result;
	std::memcpy(&result, TakeBytes(bytes, sizeof(T)).data(), sizeof(T));
	return result;
}

std::string_view ReadString(std::string_view &bytes) {
	return TakeBytes(bytes, ReadRaw<uint64_t>(bytes));
}

template <class T>
void AppendFixed(const Value &value, std::string &out) {
	AppendRaw(value.Get<T>(), out);
}

template <class T>
Value ReadFixed(cxx::Factory &factory, std::string_view &bytes) {
	return Value::Create(factory, ReadRaw<T>(bytes));
}

template <class T>
void AppendString(const Value &value, std::string &out) {
	AppendBytes(value.Get<T>().view(), out);
}

template <class T>
Value ReadStringValue(cxx::Factory &factory, std::string_view &bytes) {
	return Value::Create(factory, T(ReadString(bytes)));
}

//! A value of a type with no exact getter, through an exact cast: ENUM through its label, GEOMETRY and GEOGRAPHY
//! through their WKB, a DECIMAL wider than 38 digits through its digits
void AppendThroughCast(cxx::Factory &factory, const Value &value, LogicalTypeId via, std::string &out) {
	const auto cast = value.Cast(factory, factory.CreateType(via));
	if (via == LogicalTypeId::BLOB) {
		AppendBytes(cast.Get<cxx::blob_t>().view(), out);
	} else {
		AppendBytes(cast.Get<cxx::varchar_t>().view(), out);
	}
}

Value ReadThroughCast(cxx::Factory &factory, const LogicalType &type, LogicalTypeId via, std::string_view &bytes) {
	const auto text = ReadString(bytes);
	auto value = via == LogicalTypeId::BLOB ? Value::Create(factory, cxx::blob_t(text))
	                                        : Value::Create(factory, cxx::varchar_t(text));
	return value.Cast(factory, type);
}

bool IsWideDecimal(const LogicalType &type) {
	return type.GetDecimalInternalTypeId() == LogicalTypeId::BIGNUM;
}

void AppendPayload(cxx::Factory &factory, const Value &value, const LogicalType &type, const char *function,
                   std::string &out) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
		return AppendFixed<bool>(value, out);
	case LogicalTypeId::TINYINT:
		return AppendFixed<int8_t>(value, out);
	case LogicalTypeId::SMALLINT:
		return AppendFixed<int16_t>(value, out);
	case LogicalTypeId::INTEGER:
		return AppendFixed<int32_t>(value, out);
	case LogicalTypeId::BIGINT:
		return AppendFixed<int64_t>(value, out);
	case LogicalTypeId::UTINYINT:
		return AppendFixed<uint8_t>(value, out);
	case LogicalTypeId::USMALLINT:
		return AppendFixed<uint16_t>(value, out);
	case LogicalTypeId::UINTEGER:
		return AppendFixed<uint32_t>(value, out);
	case LogicalTypeId::UBIGINT:
		return AppendFixed<uint64_t>(value, out);
	case LogicalTypeId::HUGEINT:
		return AppendFixed<cxx::int128_t>(value, out);
	case LogicalTypeId::UHUGEINT:
		return AppendFixed<cxx::uint128_t>(value, out);
	case LogicalTypeId::FLOAT:
		return AppendFixed<float>(value, out);
	case LogicalTypeId::DOUBLE:
		return AppendFixed<double>(value, out);
	case LogicalTypeId::DATE:
		return AppendFixed<cxx::date_t>(value, out);
	case LogicalTypeId::TIME:
		return AppendFixed<cxx::dtime_t>(value, out);
	case LogicalTypeId::TIME_NS:
		return AppendFixed<cxx::dtime_ns_t>(value, out);
	case LogicalTypeId::TIME_TZ:
		return AppendFixed<cxx::dtime_tz_t>(value, out);
	case LogicalTypeId::TIMESTAMP_SEC:
		return AppendFixed<cxx::timestamp_s_t>(value, out);
	case LogicalTypeId::TIMESTAMP_MS:
		return AppendFixed<cxx::timestamp_ms_t>(value, out);
	case LogicalTypeId::TIMESTAMP:
		return AppendFixed<cxx::timestamp_t>(value, out);
	case LogicalTypeId::TIMESTAMP_NS:
		return AppendFixed<cxx::timestamp_ns_t>(value, out);
	case LogicalTypeId::TIMESTAMP_TZ:
		return AppendFixed<cxx::timestamp_tz_t>(value, out);
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return AppendFixed<cxx::timestamp_tz_ns_t>(value, out);
	case LogicalTypeId::INTERVAL:
		return AppendFixed<cxx::interval_t>(value, out);
	case LogicalTypeId::UUID:
		return AppendFixed<cxx::uuid_t>(value, out);
	case LogicalTypeId::VARCHAR:
		return AppendString<cxx::varchar_t>(value, out);
	case LogicalTypeId::BLOB:
		return AppendString<cxx::blob_t>(value, out);
	case LogicalTypeId::BIT:
		return AppendString<cxx::bit_t>(value, out);
	case LogicalTypeId::BIGNUM:
		return AppendString<cxx::bignum_t>(value, out);
	case LogicalTypeId::DECIMAL:
		if (IsWideDecimal(type)) {
			return AppendThroughCast(factory, value, LogicalTypeId::VARCHAR, out);
		}
		return AppendRaw(value.GetDecimal().value, out);
	case LogicalTypeId::ENUM:
		return AppendThroughCast(factory, value, LogicalTypeId::VARCHAR, out);
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::GEOGRAPHY:
		return AppendThroughCast(factory, value, LogicalTypeId::BLOB, out);
	case LogicalTypeId::TYPE:
		return AppendBytes(value.Get<LogicalType>().ToText(), out);
	case LogicalTypeId::VARIANT: {
		const auto held = value.VariantToValue();
		if (held.IsNull()) {
			// a VARIANT null, whose type is the type of a NULL literal
			AppendBytes(std::string_view(), out);
			return;
		}
		AppendBytes(held.GetLogicalType().ToText(), out);
		AppendExactValue(factory, held, function, out);
		return;
	}
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::UNION: {
		const auto child_count = value.GetChildCount();
		if (type.GetTypeId() == LogicalTypeId::UNION && child_count == 2 &&
		    value.GetChild(1).GetLogicalType().GetTypeId() == LogicalTypeId::VARIANT) {
			// a member is built by a cast to the UNION, which reads a VARIANT as the value it holds
			throw cxx::NotImplementedException(std::string(function) +
			                                   " does not support a UNION value whose member is a VARIANT, such as " +
			                                   type.ToText() + ", together with a VARIANT yet");
		}
		AppendLength(child_count, out);
		for (idx_t i = 0; i < child_count; i++) {
			AppendExactValue(factory, value.GetChild(i), function, out);
		}
		return;
	}
	case LogicalTypeId::TUPLE: {
		const auto child_count = value.GetChildCount();
		AppendLength(child_count, out);
		for (idx_t i = 0; i < child_count; i++) {
			const auto child = value.GetChild(i);
			AppendBytes(child.GetLogicalType().ToText(), out);
			AppendExactValue(factory, child, function, out);
		}
		return;
	}
	default:
		throw cxx::NotImplementedException("cannot keep a value of type " + type.ToText() + " exactly");
	}
}

//! The child values of a composite of `type`, of the types `child_type` gives
template <class CHILD_TYPE>
std::vector<Value> ReadChildren(cxx::Factory &factory, std::string_view &bytes, CHILD_TYPE &&child_type) {
	const auto child_count = ReadRaw<uint64_t>(bytes);
	std::vector<Value> children;
	children.reserve(child_count);
	for (idx_t i = 0; i < child_count; i++) {
		children.push_back(ReadExactValue(factory, child_type(i), bytes));
	}
	return children;
}

Value ReadPayload(cxx::Factory &factory, const LogicalType &type, std::string_view &bytes) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
		return ReadFixed<bool>(factory, bytes);
	case LogicalTypeId::TINYINT:
		return ReadFixed<int8_t>(factory, bytes);
	case LogicalTypeId::SMALLINT:
		return ReadFixed<int16_t>(factory, bytes);
	case LogicalTypeId::INTEGER:
		return ReadFixed<int32_t>(factory, bytes);
	case LogicalTypeId::BIGINT:
		return ReadFixed<int64_t>(factory, bytes);
	case LogicalTypeId::UTINYINT:
		return ReadFixed<uint8_t>(factory, bytes);
	case LogicalTypeId::USMALLINT:
		return ReadFixed<uint16_t>(factory, bytes);
	case LogicalTypeId::UINTEGER:
		return ReadFixed<uint32_t>(factory, bytes);
	case LogicalTypeId::UBIGINT:
		return ReadFixed<uint64_t>(factory, bytes);
	case LogicalTypeId::HUGEINT:
		return ReadFixed<cxx::int128_t>(factory, bytes);
	case LogicalTypeId::UHUGEINT:
		return ReadFixed<cxx::uint128_t>(factory, bytes);
	case LogicalTypeId::FLOAT:
		return ReadFixed<float>(factory, bytes);
	case LogicalTypeId::DOUBLE:
		return ReadFixed<double>(factory, bytes);
	case LogicalTypeId::DATE:
		return ReadFixed<cxx::date_t>(factory, bytes);
	case LogicalTypeId::TIME:
		return ReadFixed<cxx::dtime_t>(factory, bytes);
	case LogicalTypeId::TIME_NS:
		return ReadFixed<cxx::dtime_ns_t>(factory, bytes);
	case LogicalTypeId::TIME_TZ:
		return ReadFixed<cxx::dtime_tz_t>(factory, bytes);
	case LogicalTypeId::TIMESTAMP_SEC:
		return ReadFixed<cxx::timestamp_s_t>(factory, bytes);
	case LogicalTypeId::TIMESTAMP_MS:
		return ReadFixed<cxx::timestamp_ms_t>(factory, bytes);
	case LogicalTypeId::TIMESTAMP:
		return ReadFixed<cxx::timestamp_t>(factory, bytes);
	case LogicalTypeId::TIMESTAMP_NS:
		return ReadFixed<cxx::timestamp_ns_t>(factory, bytes);
	case LogicalTypeId::TIMESTAMP_TZ:
		return ReadFixed<cxx::timestamp_tz_t>(factory, bytes);
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return ReadFixed<cxx::timestamp_tz_ns_t>(factory, bytes);
	case LogicalTypeId::INTERVAL:
		return ReadFixed<cxx::interval_t>(factory, bytes);
	case LogicalTypeId::UUID:
		return ReadFixed<cxx::uuid_t>(factory, bytes);
	case LogicalTypeId::VARCHAR:
		return ReadStringValue<cxx::varchar_t>(factory, bytes);
	case LogicalTypeId::BLOB:
		return ReadStringValue<cxx::blob_t>(factory, bytes);
	case LogicalTypeId::BIT:
		return ReadStringValue<cxx::bit_t>(factory, bytes);
	case LogicalTypeId::BIGNUM:
		return ReadStringValue<cxx::bignum_t>(factory, bytes);
	case LogicalTypeId::DECIMAL:
		if (IsWideDecimal(type)) {
			return ReadThroughCast(factory, type, LogicalTypeId::VARCHAR, bytes);
		}
		return Value::CreateDecimal(factory, ReadRaw<cxx::int128_t>(bytes), type.GetDecimalWidth(),
		                            type.GetDecimalScale());
	case LogicalTypeId::ENUM:
		return ReadThroughCast(factory, type, LogicalTypeId::VARCHAR, bytes);
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::GEOGRAPHY:
		return ReadThroughCast(factory, type, LogicalTypeId::BLOB, bytes);
	case LogicalTypeId::TYPE:
		return Value::Create(factory, factory.ParseType(ReadString(bytes)));
	case LogicalTypeId::VARIANT: {
		const auto held_text = ReadString(bytes);
		if (held_text.empty()) {
			return Value::CreateNull(factory, factory.CreateType(LogicalTypeId::SQLNULL)).Cast(factory, type);
		}
		return ReadExactValue(factory, factory.ParseType(held_text), bytes).Cast(factory, type);
	}
	case LogicalTypeId::LIST: {
		const auto child_type = type.GetListChildType();
		auto children = ReadChildren(factory, bytes, [&](idx_t) { return child_type.Copy(); });
		return children.empty() ? Value::CreateList(factory, child_type) : Value::CreateList(factory, children);
	}
	case LogicalTypeId::ARRAY: {
		const auto child_type = type.GetArrayChildType();
		return Value::CreateArray(factory, ReadChildren(factory, bytes, [&](idx_t) { return child_type.Copy(); }));
	}
	case LogicalTypeId::MAP: {
		const auto key_type = type.GetMapKeyType();
		const auto value_type = type.GetMapValueType();
		auto children =
		    ReadChildren(factory, bytes, [&](idx_t i) { return i % 2 == 0 ? key_type.Copy() : value_type.Copy(); });
		if (children.empty()) {
			return Value::CreateMap(factory, key_type, value_type);
		}
		std::vector<std::pair<Value, Value>> entries;
		entries.reserve(children.size() / 2);
		for (idx_t i = 0; i + 1 < children.size(); i += 2) {
			entries.emplace_back(std::move(children[i]), std::move(children[i + 1]));
		}
		return Value::CreateMap(factory, entries);
	}
	case LogicalTypeId::STRUCT: {
		auto children = ReadChildren(factory, bytes, [&](idx_t i) { return type.GetStructChildType(i); });
		std::vector<std::pair<std::string, Value>> fields;
		fields.reserve(children.size());
		for (idx_t i = 0; i < children.size(); i++) {
			fields.emplace_back(type.GetStructChildName(i), std::move(children[i]));
		}
		return Value::CreateStruct(factory, fields);
	}
	case LogicalTypeId::UNION: {
		// the tag, then the member it selects; the member converts to the one member of its type
		const auto tag_count = ReadRaw<uint64_t>(bytes);
		if (tag_count != 2) {
			throw cxx::InternalException("an exact UNION value has a tag and a member");
		}
		const auto tag = ReadExactValue(factory, factory.CreateType(LogicalTypeId::UTINYINT), bytes);
		const auto member_type = type.GetUnionMemberType(tag.Get<uint8_t>());
		return ReadExactValue(factory, member_type, bytes).Cast(factory, type);
	}
	case LogicalTypeId::TUPLE: {
		const auto child_count = ReadRaw<uint64_t>(bytes);
		std::vector<Value> children;
		children.reserve(child_count);
		for (idx_t i = 0; i < child_count; i++) {
			const auto child_type = factory.ParseType(ReadString(bytes));
			children.push_back(ReadExactValue(factory, child_type, bytes));
		}
		return Value::CreateTuple(factory, children);
	}
	default:
		throw cxx::NotImplementedException("cannot keep a value of type " + type.ToText() + " exactly");
	}
}

} // namespace

void AppendExactValue(cxx::Factory &factory, const Value &value, const char *function, std::string &out) {
	if (value.IsNull()) {
		out.push_back(EXACT_NULL);
		return;
	}
	out.push_back(EXACT_VALUE);
	AppendPayload(factory, value, value.GetLogicalType(), function, out);
}

Value ReadExactValue(cxx::Factory &factory, const LogicalType &type, std::string_view &bytes) {
	const auto tag = TakeBytes(bytes, 1)[0];
	if (tag == EXACT_NULL) {
		return Value::CreateNull(factory, type);
	}
	auto value = ReadPayload(factory, type, bytes);
	// a type with an alias, e.g. JSON, is built as the type it is an alias of
	if (!(value.GetLogicalType() == type)) {
		value = value.Cast(factory, type);
	}
	return value;
}

void CheckExactValueType(const LogicalType &type, const char *function) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		return CheckExactValueType(type.GetListChildType(), function);
	case LogicalTypeId::ARRAY:
		return CheckExactValueType(type.GetArrayChildType(), function);
	case LogicalTypeId::MAP:
		CheckExactValueType(type.GetMapKeyType(), function);
		return CheckExactValueType(type.GetMapValueType(), function);
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			CheckExactValueType(type.GetStructChildType(i), function);
		}
		return;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			const auto member = type.GetUnionMemberType(i);
			for (idx_t j = 0; j < i; j++) {
				if (type.GetUnionMemberType(j) == member) {
					// a member is built by a cast to the UNION, which cannot pick one of repeated member types
					throw cxx::NotImplementedException(
					    std::string(function) + " does not support a UNION with repeated member types, such as " +
					    type.ToText() + ", together with a VARIANT yet");
				}
			}
			CheckExactValueType(member, function);
		}
		return;
	default:
		return;
	}
}

} // namespace core_functions_v2
} // namespace duckdb
