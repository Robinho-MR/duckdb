#include "core_functions_v2.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// ^@ and its alias starts_with, written against the stable C++ API. With a constant prefix, the statistics of the
// string narrow the result to always false or always true, which lets a filter skip row groups.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::LogicalTypeId;
using cxx::ScalarFunction;
using cxx::Value;
using cxx::varchar_t;

constexpr idx_t STRING_ARGUMENT = 0;
constexpr idx_t PREFIX_ARGUMENT = 1;

//! The prefix of a call, when it is a constant
struct PrefixData {
	bool is_constant = false;
	bool is_null = false;
	std::string prefix;

	bool operator==(const PrefixData &other) const {
		return is_constant == other.is_constant && is_null == other.is_null && prefix == other.prefix;
	}
};

bool StartsWith(std::string_view string, std::string_view prefix) {
	return prefix.size() <= string.size() && std::memcmp(string.data(), prefix.data(), prefix.size()) == 0;
}

void StartsWithBind(ScalarFunction::BindInput &input) {
	PrefixData data;
	auto constant = input.TryGetConstantArgument(PREFIX_ARGUMENT);
	if (constant) {
		data.is_constant = true;
		data.is_null = constant->IsNull();
		if (!data.is_null) {
			data.prefix = std::string(constant->Get<varchar_t>().view());
		}
	}
	input.SetBindData<PrefixData>(std::move(data));
}

void StartsWithExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto string_arg = input.GetArg(STRING_ARGUMENT);
	auto prefix_arg = input.GetArg(PREFIX_ARGUMENT);
	ReadableVector readable_strings(input, string_arg);
	ReadableVector readable_prefixes(input, prefix_arg);
	auto strings = readable_strings.Get().GetView();
	auto prefixes = readable_prefixes.Get().GetView();
	auto result = input.GetResult();
	result.SetSize(row_count);
	auto out = result.GetDataMutable<bool>();
	auto validity = result.GetValidityMutable();
	for (idx_t row = 0; row < row_count; row++) {
		if (!strings.IsValid(row) || !prefixes.IsValid(row)) {
			out[row] = false;
			validity.SetInvalid(row);
			continue;
		}
		out[row] = StartsWith(strings.Data<varchar_t>()[strings.SelAt(row)].view(),
		                      prefixes.Data<varchar_t>()[prefixes.SelAt(row)].view());
	}
}

//! The smallest string greater than every string starting with `prefix`, if there is one
bool NextPrefix(std::string &prefix) {
	for (idx_t idx = prefix.size(); idx > 0; idx--) {
		auto byte = static_cast<uint8_t>(prefix[idx - 1]);
		if (byte == 0xFF) {
			continue;
		}
		prefix[idx - 1] = static_cast<char>(byte + 1);
		prefix.resize(idx);
		return true;
	}
	return false;
}

//! Compares `input` with a string bound, which may be a truncated prefix of the actual bound: only the bytes the
//! bound has are compared
int CompareWithBound(std::string_view input, std::string_view bound) {
	return input.substr(0, bound.size()).compare(bound);
}

std::optional<Value> StatsField(const Value &stats, const std::string &name) {
	auto type = stats.GetLogicalType();
	if (stats.IsNull() || type.GetTypeId() != LogicalTypeId::STRUCT) {
		return std::nullopt;
	}
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		if (type.GetStructChildName(i) == name) {
			auto field = stats.GetChild(i);
			if (field.IsNull()) {
				return std::nullopt;
			}
			return field;
		}
	}
	return std::nullopt;
}

std::string StringOf(const Value &value) {
	if (value.GetLogicalType().GetTypeId() == LogicalTypeId::BLOB) {
		return std::string(value.Get<cxx::blob_t>().view());
	}
	return std::string(value.Get<varchar_t>().view());
}

enum class PrefixResult { UNKNOWN, ALWAYS_FALSE, ALWAYS_TRUE };

//! Whether every non-NULL string of the statistics starts with the prefix, or none does. The bounds may be truncated
//! prefixes of the actual bounds, so they are compared as such.
PrefixResult ProvePrefix(const Value &stats, const std::string &prefix) {
	if (prefix.empty()) {
		return PrefixResult::ALWAYS_TRUE;
	}
	auto max_length = StatsField(stats, "max_string_length");
	if (max_length && max_length->Get<uint64_t>() < prefix.size()) {
		return PrefixResult::ALWAYS_FALSE;
	}
	auto min_value = StatsField(stats, "min");
	auto max_value = StatsField(stats, "max");
	if (!min_value || !max_value) {
		return PrefixResult::UNKNOWN;
	}
	const auto min = StringOf(*min_value);
	const auto max = StringOf(*max_value);
	if (CompareWithBound(prefix, max) > 0) {
		return PrefixResult::ALWAYS_FALSE;
	}
	auto upper_bound = prefix;
	if (NextPrefix(upper_bound) && CompareWithBound(upper_bound, min) < 0) {
		return PrefixResult::ALWAYS_FALSE;
	}
	if (StartsWith(min, prefix) && StartsWith(max, prefix)) {
		return PrefixResult::ALWAYS_TRUE;
	}
	return PrefixResult::UNKNOWN;
}

void StartsWithStats(ScalarFunction::StatsInput &input) {
	auto &data = input.GetBindData<PrefixData>();
	if (!data.is_constant) {
		return;
	}
	auto string_stats = input.GetArgStats(STRING_ARGUMENT);
	auto result = input.GetResultStats();
	if (data.is_null || !string_stats.CanHaveValid()) {
		result.SetCanHaveValid(false);
		return;
	}
	auto proven = ProvePrefix(string_stats.GetValue(), data.prefix);
	if (proven == PrefixResult::UNKNOWN) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	const bool value = proven == PrefixResult::ALWAYS_TRUE;
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, value));
	fields.emplace_back("max", Value::Create(factory, value));
	result.SetValue(Value::CreateStruct(factory, fields));
	result.SetCanHaveNull(string_stats.CanHaveNull());
}

} // namespace

void RegisterStartsWithFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	for (auto name : {"^@", "starts_with"}) {
		auto function = ScalarFunction::Create(factory);
		function.SetName(name);
		if (std::string(name) != "^@") {
			function.SetAliasOf("^@");
		}
		function.SetFallibility(cxx::FunctionFallibility::INFALLIBLE);
		function.SetCollationHandling(cxx::FunctionCollationHandling::PUSH_COMBINABLE);
		auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
		function.GetSignature()
		    .AddParameter("string", varchar)
		    .AddParameter("search_string", varchar)
		    .SetReturnType(factory.CreateType(LogicalTypeId::BOOLEAN));
		function.GetDocs()
		    .SetDescription("Returns `true` if `string` begins with `search_string`.")
		    .AddExample("", "starts_with('abc', 'a')")
		    .AddCategory("string");
		function.SetBindCallback(StartsWithBind).SetExecCallback(StartsWithExec).SetStatsCallback(StartsWithStats);
		extension.Register(function);
	}
}

} // namespace core_functions_v2
} // namespace duckdb
