#include "core_functions_v2.hpp"
#include "core_functions_v2_counts.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <algorithm>
#include <utility>
#include <vector>

// histogram(x), written against the stable C++ API: the count of each value of x, as a MAP in the order of the
// values. A GROUP BY or an ungrouped aggregate computes it from the count of each value (`SetFrequencyExpression`);
// the callbacks below count the values themselves for windows, list_aggregate and exported states. The binned
// histogram(x, bins) is in histogram_exact.cpp.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::AggregateFunction;
using cxx::list_entry_t;

constexpr const char *HISTOGRAM_EXPRESSION =
    "system.main.map_from_entries(system.main.list_sort(system.main.list(row($value, $frequency::UBIGINT))))";

struct HistogramBindData {
	HistogramBindData(LogicalType type_p, CountFormat format_p) : type(std::move(type_p)), format(format_p) {
	}

	//! The type of the argument and of the keys of the result
	LogicalType type;
	CountFormat format;

	bool operator==(const HistogramBindData &other) const {
		return type == other.type;
	}
};

void HistogramBind(AggregateFunction::BindInput &input) {
	auto type = input.GetArgType(0);
	auto &factory = input.GetContext().GetFactory();
	input.SetReturnType(MapOf(factory, type, factory.CreateType(LogicalTypeId::UBIGINT)));
	const auto id = type.GetTypeId();
	if (id != LogicalTypeId::SQLNULL && id != LogicalTypeId::UNKNOWN) {
		input.SetFrequencyExpression(HISTOGRAM_EXPRESSION);
	}
	// the values compare as their keys, which order them as SQL does
	auto format = CountFormatOf(type, IntervalEquality::STORED);
	input.SetBindData<HistogramBindData>(std::move(type), format);
}

void HistogramSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(CountState));
}

void HistogramUpdate(AggregateFunction::UpdateInput &input) {
	const auto &format = input.GetBindData<HistogramBindData>().format;
	DispatchCount(format.kind, [&](auto kind) { UpdateCountStates<decltype(kind)::value>(input, format); });
}

void HistogramCombine(AggregateFunction::CombineInput &input) {
	const auto &format = input.GetBindData<HistogramBindData>().format;
	DispatchCount(format.kind, [&](auto kind) { CombineCountStates<decltype(kind)::value>(input); });
}

void HistogramDestroy(AggregateFunction::DestroyInput &input) {
	const auto &format = input.GetBindData<HistogramBindData>().format;
	DispatchCount(format.kind, [&](auto kind) { DestroyCountStates<decltype(kind)::value>(input); });
}

template <CountKind KIND>
void HistogramFinalizeTyped(AggregateFunction::FinalizeInput &input, const HistogramBindData &data) {
	const auto state_count = input.GetStateCount();
	const auto offset = input.GetResultOffset();
	auto states = input.GetStates();
	auto result = input.GetResult();

	idx_t new_entries = 0;
	for (idx_t i = 0; i < state_count; i++) {
		auto counts = GetCounts<KIND>(*static_cast<const CountState *>(states[i]));
		if (counts) {
			new_entries += counts->size();
		}
	}
	auto map_entries = result.GetChild(0);
	const auto old_size = map_entries.GetSize();
	map_entries.SetSize(old_size + new_entries);
	auto keys = map_entries.GetChild(0);
	auto count_data = map_entries.GetChild(1).GetDataMutable<uint64_t>();
	auto list_data = result.GetDataMutable<list_entry_t>();
	auto validity = result.GetValidityMutable();
	CountWriter writer(data.format, data.type, keys);

	std::vector<const CountMapEntry<KIND> *> sorted;
	idx_t current = old_size;
	for (idx_t i = 0; i < state_count; i++) {
		auto &entry = list_data[offset + i];
		entry.offset = current;
		entry.length = 0;
		auto counts = GetCounts<KIND>(*static_cast<const CountState *>(states[i]));
		if (!counts) {
			validity.SetInvalid(offset + i);
			continue;
		}
		sorted.clear();
		for (auto &count : *counts) {
			sorted.push_back(&count);
		}
		std::sort(sorted.begin(), sorted.end(),
		          [](const CountMapEntry<KIND> *a, const CountMapEntry<KIND> *b) { return a->first < b->first; });
		for (auto count : sorted) {
			writer.Write<KIND>(current, *count);
			count_data[current] = count->second.count;
			current++;
		}
		entry.length = current - entry.offset;
	}
}

void HistogramFinalize(AggregateFunction::FinalizeInput &input) {
	const auto &data = input.GetBindData<HistogramBindData>();
	DispatchCount(data.format.kind, [&](auto kind) { HistogramFinalizeTyped<decltype(kind)::value>(input, data); });
}

} // namespace

void RegisterHistogramFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	auto function = AggregateFunction::Create(factory);
	function.SetName("histogram");
	function.GetSignature()
	    .AddParameter("arg", factory.CreateType(LogicalTypeId::ANY))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	function.GetDocs()
	    .SetDescription("Returns a LIST of STRUCTs with the fields bucket and count.")
	    .AddExample("", "histogram(A)");
	function.SetBindCallback(HistogramBind)
	    .SetSizeCallback(HistogramSize)
	    .SetInitCallback(InitCountStates)
	    .SetUpdateCallback(HistogramUpdate)
	    .SetCombineCallback(HistogramCombine)
	    .SetFinalizeCallback(HistogramFinalize)
	    .SetDestroyCallback(HistogramDestroy)
	    .SetOrderDependence(AggregateFunction::OrderDependence::INDEPENDENT);
	extension.Register(function);
	RegisterBinnedHistogramFunctions(extension, factory);
}

} // namespace core_functions_v2
} // namespace duckdb
