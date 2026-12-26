#include "core_functions_v2.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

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

} // namespace core_functions_v2
} // namespace duckdb
