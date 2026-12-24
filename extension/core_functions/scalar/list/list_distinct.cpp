#include "core_functions_v2.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

// list_distinct and list_unique, written against the stable C++ API. Elements compare as the engine's histogram does:
// fixed-size values by their value (NaN equal to NaN, -0.0 to 0.0), strings by their bytes and every other type by
// its sort key, or a type holding a VARIANT by a key built from its values. list_distinct keeps the first occurrence of
// each distinct element, in list order.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::Factory;
using cxx::list_entry_t;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::ScalarFunction;
using cxx::SortKeyEncoder;
using cxx::SortKeyOrder;
using cxx::Value;
using cxx::Vector;
using cxx::VectorType;
using cxx::VectorView;

constexpr idx_t LIST_ARGUMENT = 0;
//! Lists up to this length are deduplicated by a linear scan instead of a hash set
constexpr idx_t SMALL_LIST = 16;

bool IsNullList(const LogicalType &type) {
	return type.GetTypeId() == LogicalTypeId::SQLNULL;
}

//! How the elements of a type are compared
enum class KeyKind { FIXED_1, FIXED_2, FIXED_4, FIXED_8, FLOAT, DOUBLE, STRING, SORT_KEY, VALUE_KEY };

KeyKind KeyKindOf(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
		return KeyKind::FIXED_1;
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
		return KeyKind::FIXED_2;
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::DATE:
		return KeyKind::FIXED_4;
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return KeyKind::FIXED_8;
	case LogicalTypeId::FLOAT:
		return KeyKind::FLOAT;
	case LogicalTypeId::DOUBLE:
		return KeyKind::DOUBLE;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
		return KeyKind::STRING;
	default:
		return KeyKind::SORT_KEY;
	}
}

KeyKind KeyKindOf(const LogicalType &type) {
	if (ContainsVariant(type)) {
		// SortKeyEncoder has no VARIANT case
		return KeyKind::VALUE_KEY;
	}
	switch (type.GetTypeId()) {
	case LogicalTypeId::DECIMAL: {
		auto internal = type.GetDecimalInternalTypeId();
		// a DECIMAL wider than 38 digits is a BIGNUM: compared by its sort key, as the histogram does
		return internal == LogicalTypeId::HUGEINT || internal == LogicalTypeId::BIGNUM ? KeyKind::SORT_KEY
		                                                                               : KeyKindOf(internal);
	}
	case LogicalTypeId::ENUM:
		return KeyKindOf(type.GetEnumInternalTypeId());
	default:
		return KeyKindOf(type.GetTypeId());
	}
}

template <class T>
uint64_t FixedBits(const void *data, idx_t row) {
	T value;
	std::memcpy(&value, static_cast<const char *>(data) + row * sizeof(T), sizeof(T));
	return static_cast<uint64_t>(value);
}

//! The bits of a floating point value under SQL equality: every NaN is one value, and -0.0 is 0.0
template <class T, class BITS>
uint64_t FloatBits(const void *data, idx_t row) {
	T value = static_cast<const T *>(data)[row];
	if (std::isnan(value)) {
		value = std::numeric_limits<T>::quiet_NaN();
	} else if (value == 0) {
		value = 0;
	}
	BITS bits;
	std::memcpy(&bits, &value, sizeof(T));
	return bits;
}

//! The comparison keys of the elements of one vector
class ElementKeys {
public:
	explicit ElementKeys(const Vector &elements_p)
	    : elements(elements_p), kind(KeyKindOf(elements.GetLogicalType())), view(elements.GetView()) {
	}

	bool IsValid(idx_t row) const {
		return view.IsValid(row);
	}

	bool IsString() const {
		return kind == KeyKind::STRING || kind == KeyKind::SORT_KEY || kind == KeyKind::VALUE_KEY;
	}

	//! The key of a fixed-size element
	uint64_t Fixed(idx_t row) const {
		const auto index = view.SelAt(row);
		switch (kind) {
		case KeyKind::FIXED_1:
			return FixedBits<uint8_t>(view.data, index);
		case KeyKind::FIXED_2:
			return FixedBits<uint16_t>(view.data, index);
		case KeyKind::FIXED_4:
			return FixedBits<uint32_t>(view.data, index);
		case KeyKind::FIXED_8:
			return FixedBits<uint64_t>(view.data, index);
		case KeyKind::FLOAT:
			return FloatBits<float, uint32_t>(view.data, index);
		default:
			return FloatBits<double, uint64_t>(view.data, index);
		}
	}

	//! The key of a string element, or the sort or value key of any other element, valid until the next call
	std::string_view String(idx_t row) {
		if (kind == KeyKind::STRING) {
			return view.Data<cxx::blob_t>()[view.SelAt(row)].view();
		}
		if (kind == KeyKind::VALUE_KEY) {
			buffer.clear();
			AppendValueKey(elements.GetValue(row), buffer);
			return buffer;
		}
		if (!encoder) {
			// built on the first non-NULL element: a list of only NULLs may have a type without sort keys
			encoder.emplace(elements, SortKeyOrder {});
		}
		buffer.clear();
		encoder->Encode(row, buffer);
		return buffer;
	}

private:
	const Vector &elements;
	KeyKind kind;
	VectorView view;
	std::optional<SortKeyEncoder> encoder;
	std::string buffer;
};

//! Calls `keep(row)` for the first occurrence of each distinct non-NULL element of a list
class Deduplicator {
public:
	template <class KEEP>
	void Run(ElementKeys &keys, const list_entry_t &entry, KEEP &&keep) {
		if (keys.IsString()) {
			RunStrings(keys, entry, keep);
		} else {
			RunFixed(keys, entry, keep);
		}
	}

private:
	template <class KEEP>
	void RunFixed(ElementKeys &keys, const list_entry_t &entry, KEEP &keep) {
		small_fixed.clear();
		fixed.clear();
		const bool small = entry.length <= SMALL_LIST;
		for (idx_t i = 0; i < entry.length; i++) {
			const auto row = entry.offset + i;
			if (!keys.IsValid(row)) {
				continue;
			}
			const auto key = keys.Fixed(row);
			bool inserted;
			if (small) {
				inserted = std::find(small_fixed.begin(), small_fixed.end(), key) == small_fixed.end();
				if (inserted) {
					small_fixed.push_back(key);
				}
			} else {
				inserted = fixed.insert(key).second;
			}
			if (inserted) {
				keep(row);
			}
		}
	}

	template <class KEEP>
	void RunStrings(ElementKeys &keys, const list_entry_t &entry, KEEP &keep) {
		strings.clear();
		for (idx_t i = 0; i < entry.length; i++) {
			const auto row = entry.offset + i;
			if (!keys.IsValid(row)) {
				continue;
			}
			if (strings.emplace(keys.String(row)).second) {
				keep(row);
			}
		}
	}

	std::vector<uint64_t> small_fixed;
	std::unordered_set<uint64_t> fixed;
	std::unordered_set<std::string> strings;
};

//! The list argument, read as a FLAT or CONSTANT LIST vector. The LIST(ANY) parameter casts an array to a list.
class ListArgument {
public:
	ListArgument(ScalarFunction::ExecInput &input, Vector list) : vector(std::move(list)), readable(input, vector) {
		view = readable.Get().GetView();
		elements.emplace(readable.Get().GetChild(0));
	}

	bool IsValid(idx_t row) const {
		return view.IsValid(row);
	}
	const list_entry_t &Entry(idx_t row) const {
		return view.Data<list_entry_t>()[view.SelAt(row)];
	}
	const Vector &Elements() const {
		return *elements;
	}

private:
	Vector vector;
	ReadableVector readable;
	VectorView view {};
	std::optional<Vector> elements;
};

void WriteNullRows(Vector &result, idx_t count) {
	result.SetSize(count);
	for (idx_t row = 0; row < count; row++) {
		result.SetNull(row);
	}
}

LogicalType ListOf(Factory &factory, const LogicalType &element) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, element));
	return factory.CreateType(LogicalTypeId::LIST, params);
}

void DistinctResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	auto list_type = input.GetArgType(LIST_ARGUMENT);
	if (list_type.GetTypeId() == LogicalTypeId::ARRAY) {
		input.SetReturnType(ListOf(input.GetContext().GetFactory(), list_type.GetArrayChildType()));
		return;
	}
	input.SetReturnType(list_type);
}

void DistinctExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto result = input.GetResult();
	auto list = input.GetArg(LIST_ARGUMENT);
	if (IsNullList(list.GetLogicalType())) {
		WriteNullRows(result, row_count);
		return;
	}
	ListArgument lists(input, std::move(list));
	ReadableVector elements(input, lists.Elements());
	ElementKeys keys(elements.Get());
	Deduplicator deduplicator;
	result.SetSize(row_count);
	std::vector<idx_t> kept_rows;
	std::vector<list_entry_t> entries(row_count, list_entry_t {0, 0});
	std::vector<bool> valid(row_count, false);
	for (idx_t row = 0; row < row_count; row++) {
		if (!lists.IsValid(row)) {
			continue;
		}
		valid[row] = true;
		entries[row].offset = kept_rows.size();
		deduplicator.Run(keys, lists.Entry(row), [&](idx_t element) { kept_rows.push_back(element); });
		entries[row].length = kept_rows.size() - entries[row].offset;
	}
	auto result_elements = result.GetChild(0);
	if (!kept_rows.empty()) {
		result_elements.CopyFrom(elements.Get(), kept_rows.data(), kept_rows.size(), 0);
	}
	result_elements.SetSize(kept_rows.size());
	auto out = result.GetDataMutable<list_entry_t>();
	auto validity = result.GetValidityMutable();
	for (idx_t row = 0; row < row_count; row++) {
		out[row] = entries[row];
		if (!valid[row]) {
			validity.SetInvalid(row);
		}
	}
}

//! The distinct elements of a list are at most as many as its elements
void DistinctStats(ScalarFunction::StatsInput &input) {
	auto list_stats = input.GetArgStats(LIST_ARGUMENT);
	auto value = list_stats.GetValue();
	const auto type = value.GetLogicalType();
	if (type.GetTypeId() != LogicalTypeId::STRUCT) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	std::vector<std::pair<std::string, Value>> fields;
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		auto name = type.GetStructChildName(i);
		if (name == "child_stats" || name == "max_list_length") {
			fields.emplace_back(name, value.GetChild(i));
		}
	}
	fields.emplace_back("min_list_length", Value::Create(factory, static_cast<uint64_t>(0)));
	auto result = input.GetResultStats();
	result.SetValue(Value::CreateStruct(factory, fields));
	result.SetCanHaveNull(list_stats.CanHaveNull());
	result.SetCanHaveValid(list_stats.CanHaveValid());
}

void UniqueExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto result = input.GetResult();
	auto list = input.GetArg(LIST_ARGUMENT);
	if (IsNullList(list.GetLogicalType())) {
		WriteNullRows(result, row_count);
		return;
	}
	ListArgument lists(input, std::move(list));
	ReadableVector elements(input, lists.Elements());
	ElementKeys keys(elements.Get());
	Deduplicator deduplicator;
	result.SetSize(row_count);
	auto out = result.GetDataMutable<uint64_t>();
	auto validity = result.GetValidityMutable();
	for (idx_t row = 0; row < row_count; row++) {
		if (!lists.IsValid(row)) {
			out[row] = 0;
			validity.SetInvalid(row);
			continue;
		}
		uint64_t count = 0;
		deduplicator.Run(keys, lists.Entry(row), [&](idx_t) { count++; });
		out[row] = count;
	}
}

LogicalType ListOfAny(Factory &factory) {
	return ListOf(factory, factory.CreateType(LogicalTypeId::ANY));
}

void Register(cxx::Extension &extension, Factory &factory, const char *name, const char *alias, bool distinct) {
	for (auto function_name : {name, alias}) {
		auto function = ScalarFunction::Create(factory);
		function.SetName(function_name);
		if (function_name != name) {
			function.SetAliasOf(name);
		}
		function.SetFallibility(cxx::FunctionFallibility::INFALLIBLE);
		function.GetSignature()
		    .AddParameter("list", ListOfAny(factory))
		    .SetReturnType(distinct ? factory.CreateType(LogicalTypeId::ANY)
		                            : factory.CreateType(LogicalTypeId::UBIGINT));
		auto docs = function.GetDocs();
		if (distinct) {
			docs.SetDescription("Removes all duplicates and `NULL` values from a list. Does not preserve the original "
			                    "order.")
			    .AddExample("", "list_distinct([1, 1, NULL, -3, 1, 5])");
			function.SetResolveTypesCallback(DistinctResolveTypes)
			    .SetExecCallback(DistinctExec)
			    .SetStatsCallback(DistinctStats);
		} else {
			docs.SetDescription("Counts the unique elements of a `list`.")
			    .AddExample("", "list_unique([1, 1, NULL, -3, 1, 5])");
			function.SetExecCallback(UniqueExec);
		}
		docs.AddCategory("list");
		extension.Register(function);
	}
}

} // namespace

void RegisterListDistinctFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	Register(extension, factory, "list_distinct", "array_distinct", true);
	Register(extension, factory, "list_unique", "array_unique", false);
}

} // namespace core_functions_v2
} // namespace duckdb
