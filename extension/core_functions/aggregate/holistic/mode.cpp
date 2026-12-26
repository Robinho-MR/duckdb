#include "core_functions_v2.hpp"
#include "core_functions_v2_counts.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// mode and entropy, written against the stable C++ API. Both depend only on how often each value occurs: a GROUP BY or
// an ungrouped aggregate computes them from the count of each value (`SetFrequencyExpression`), and the callbacks below
// count the values themselves for windows, list_aggregate and exported states, in the state arena.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::AggregateFunction;
using cxx::Factory;

constexpr const char *MODE_EXPRESSION = "system.main.arg_max($value, $frequency)";
// the most frequent value, and among those the first in the order
constexpr const char *ORDERED_MODE_EXPRESSION =
    "system.main.arg_min($value, system.main.create_sort_key($frequency, 'DESC NULLS LAST', $order_key, "
    "'ASC NULLS LAST'))";
constexpr const char *ENTROPY_EXPRESSION =
    "COALESCE(system.main.log2(system.main.sum($frequency)) - system.main.sum($frequency * "
    "system.main.log2($frequency)) / system.main.sum($frequency), 0)";

struct CountBindData {
	CountBindData(LogicalType type_p, CountFormat format_p) : type(std::move(type_p)), format(format_p) {
	}

	//! The type of the argument
	LogicalType type;
	CountFormat format;

	bool operator==(const CountBindData &other) const {
		return type == other.type;
	}
};

//! Whether the values of a type can be counted by a GROUP BY: not the type of a NULL or of an unresolved parameter
bool CanGroupBy(const LogicalType &type) {
	const auto id = type.GetTypeId();
	return id != LogicalTypeId::SQLNULL && id != LogicalTypeId::UNKNOWN;
}

void CountSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(CountState));
}

void CountUpdate(AggregateFunction::UpdateInput &input) {
	const auto &format = input.GetBindData<CountBindData>().format;
	DispatchCount(format.kind, [&](auto kind) { UpdateCountStates<decltype(kind)::value>(input, format); });
}

void CountCombine(AggregateFunction::CombineInput &input) {
	const auto &format = input.GetBindData<CountBindData>().format;
	DispatchCount(format.kind, [&](auto kind) { CombineCountStates<decltype(kind)::value>(input); });
}

//===--------------------------------------------------------------------===//
// Mode
//===--------------------------------------------------------------------===//

void ModeBind(AggregateFunction::BindInput &input) {
	auto type = input.GetArgType(0);
	input.SetReturnType(type);
	if (CanGroupBy(type)) {
		input.SetFrequencyExpression(MODE_EXPRESSION, ORDERED_MODE_EXPRESSION);
	}
	auto format = CountFormatOf(type, IntervalEquality::TOP_LEVEL);
	if (format.kind == CountKind::VALUE) {
		CheckExactValueType(type, "mode");
		format.function = "mode";
	}
	input.SetBindData<CountBindData>(std::move(type), format);
}

//! The most frequent value, the one seen first among equally frequent ones
template <CountKind KIND>
const typename CountMap<KIND>::value_type *FindMode(const CountMap<KIND> &counts) {
	const typename CountMap<KIND>::value_type *best = nullptr;
	for (auto &entry : counts) {
		if (!best || entry.second.count > best->second.count ||
		    (entry.second.count == best->second.count && entry.second.first_row < best->second.first_row)) {
			best = &entry;
		}
	}
	return best;
}

template <CountKind KIND>
void ModeFinalizeTyped(AggregateFunction::FinalizeInput &input, const CountBindData &data) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	const auto offset = input.GetResultOffset();
	auto factory = input.GetFactory();
	CountWriter writer(data.format, data.type, result, factory);
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const CountState *>(states[i]);
		auto counts = GetCounts<KIND>(state);
		auto mode = counts ? FindMode<KIND>(*counts) : nullptr;
		if (!mode) {
			result.SetNull(offset + i);
			continue;
		}
		writer.Write<KIND>(offset + i, *mode);
	}
}

void ModeFinalize(AggregateFunction::FinalizeInput &input) {
	const auto &data = input.GetBindData<CountBindData>();
	DispatchCount(data.format.kind, [&](auto kind) { ModeFinalizeTyped<decltype(kind)::value>(input, data); });
}

using FrameBounds = AggregateFunction::FrameBounds;
using FrameSpan = AggregateFunction::FrameSpan;
using WindowPartition = AggregateFunction::WindowPartition;

//! Calls `op.Left` for the rows only in `lefts`, `op.Right` for those only in `rights`, and `op.Both` and
//! `op.Neither` for the others, in row order
template <class OP>
void IntersectFrames(const std::vector<FrameBounds> &lefts, const FrameSpan &rights, OP &op) {
	const auto cover_start = (std::min)(rights[0].start, lefts[0].start);
	const auto cover_end = (std::max)(rights[rights.size() - 1].end, lefts.back().end);
	const FrameBounds last {cover_end, cover_end};

	idx_t l = 0;
	idx_t r = 0;
	for (auto i = cover_start; i < cover_end;) {
		uint8_t overlap = 0;
		auto left = &last;
		if (l < lefts.size()) {
			left = &lefts[l];
			overlap |= uint8_t(left->start <= i && i < left->end) << 0;
		}
		auto right = &last;
		if (r < rights.size()) {
			right = &rights[r];
			overlap |= uint8_t(right->start <= i && i < right->end) << 1;
		}
		auto limit = i;
		switch (overlap) {
		case 0x00:
			limit = (std::min)(right->start, left->start);
			break;
		case 0x01:
			limit = (std::min)(left->end, right->start);
			op.Left(i, limit);
			break;
		case 0x02:
			limit = (std::min)(right->end, left->start);
			op.Right(i, limit);
			break;
		default:
			limit = (std::min)(right->end, left->end);
			break;
		}
		i = limit;
		l += (i == left->end);
		r += (i == right->end);
	}
}

//! The counts of the frames of the previous row of a thread, which the next row adds to and removes from
template <CountKind KIND>
class ModeWindowState {
public:
	explicit ModeWindowState(const CountFormat &format_p) : format(format_p) {
		previous.push_back(FrameBounds {0, 0});
	}

	void Compute(AggregateFunction::WindowInput &input, const CountBindData &data) {
		auto &partition = input.GetPartition();
		auto result = input.GetResult();
		factory = &input.GetContext().GetFactory();
		if (reader) {
			reader->SetFactory(factory);
		}
		CountWriter writer(data.format, data.type, result, *factory);
		// recompute when few counted values are left, or the frames do not overlap the previous ones
		constexpr idx_t TAU_INVERSE = 4;
		for (idx_t row = 0; row < input.RowCount(); row++) {
			const auto frames = input.Frames(row);
			if (nonzero <= counts.size() / TAU_INVERSE || previous.back().end <= frames[0].start ||
			    frames[frames.size() - 1].end <= previous.front().start) {
				Reset();
				for (const auto &frame : frames) {
					for (auto i = frame.start; i < frame.end; ++i) {
						if (Included(partition, i)) {
							Add(i);
						}
					}
				}
			} else {
				Updater updater {*this, partition};
				IntersectFrames(previous, frames, updater);
			}
			if (!valid) {
				ScanFrames(partition, frames);
			}
			if (valid) {
				writer.Write<KIND>(row, *mode);
			} else {
				result.SetNull(row);
			}
			previous.assign(frames.begin(), frames.end());
		}
	}

private:
	struct Updater {
		ModeWindowState &state;
		WindowPartition &partition;

		void Left(idx_t begin, idx_t end) {
			for (; begin < end; ++begin) {
				if (state.Included(partition, begin)) {
					state.Remove(begin);
				}
			}
		}

		void Right(idx_t begin, idx_t end) {
			for (; begin < end; ++begin) {
				if (state.Included(partition, begin)) {
					state.Add(begin);
				}
			}
		}
	};

	//! Positions the reader on the input chunk that holds `row`
	CountReader<KIND> &Seek(WindowPartition &partition, idx_t row) {
		if (!reader || row < chunk_start || row - chunk_start >= chunk_count) {
			reader.reset();
			chunk.reset();
			chunk.emplace(partition.GetInput(0, row, chunk_start, chunk_count));
			reader.emplace(format, *chunk, factory);
		}
		return *reader;
	}

	bool Included(WindowPartition &partition, idx_t row) {
		return partition.RowPassesFilter(row) && Seek(partition, row).IsValid(row - chunk_start);
	}

	const typename CountTraits<KIND>::Key &KeyOf(idx_t row) {
		return reader->GetKey(row - chunk_start);
	}

	//! Adds an included row, which `Included` positioned the reader on
	void Add(idx_t row) {
		auto entry = &FindOrAddCount<KIND>(counts, *reader, row - chunk_start, bytes);
		const auto new_count = ++entry->second.count;
		nonzero += new_count == 1;
		if (new_count > count) {
			valid = true;
			count = new_count;
			mode = entry;
		} else if (new_count == count) {
			// the value now ties the mode: the tie is broken by frame position
			valid = false;
		}
	}

	void Remove(idx_t row) {
		auto entry = counts.find(KeyOf(row));
		const auto old_count = entry->second.count;
		nonzero -= old_count == 1;
		entry->second.count--;
		if (count == old_count && mode == &*entry) {
			valid = false;
		}
	}

	void Reset() {
		counts.clear();
		nonzero = 0;
		count = 0;
		valid = false;
		mode = nullptr;
	}

	//! Finds the mode among the counts, breaking ties by the first tied value in the frames
	void ScanFrames(WindowPartition &partition, const FrameSpan &frames) {
		const Entry *highest = nullptr;
		idx_t ties = 0;
		for (auto &entry : counts) {
			if (!highest || entry.second.count > highest->second.count) {
				highest = &entry;
				ties = 1;
			} else if (entry.second.count == highest->second.count) {
				++ties;
			}
		}
		valid = highest && highest->second.count > 0;
		if (!valid) {
			return;
		}
		count = highest->second.count;
		if (ties == 1) {
			mode = highest;
			return;
		}
		for (const auto &frame : frames) {
			for (auto i = frame.start; i < frame.end; ++i) {
				if (!Included(partition, i)) {
					continue;
				}
				auto entry = counts.find(KeyOf(i));
				if (entry != counts.end() && entry->second.count == count) {
					mode = &*entry;
					return;
				}
			}
		}
	}

	using Entry = typename HeapCountMap<KIND>::value_type;

	const CountFormat &format;
	HeapCountMap<KIND> counts;
	HeapBytes bytes;
	//! The factory of the current call, which encodes the values the counts keep
	Factory *factory = nullptr;
	std::vector<FrameBounds> previous;
	//! How many values have a count above 0
	idx_t nonzero = 0;
	//! The count of the mode
	uint64_t count = 0;
	//! Whether `mode` is the mode of the current frames
	bool valid = false;
	const Entry *mode = nullptr;
	std::optional<Vector> chunk;
	std::optional<CountReader<KIND>> reader;
	idx_t chunk_start = 0;
	idx_t chunk_count = 0;
};

void ModeWindow(AggregateFunction::WindowInput &input) {
	const auto &data = input.GetBindData<CountBindData>();
	DispatchCount(data.format.kind, [&](auto kind) {
		constexpr auto KIND = decltype(kind)::value;
		input.GetOrCreateLocalState<ModeWindowState<KIND>>(data.format).Compute(input, data);
	});
}

//! The result has the bounds of the argument, and is NULL when the aggregate sees no valid rows
void ModeStats(AggregateFunction::StatsInput &input) {
	auto arg_stats = input.GetArgStats(0);
	auto result = input.GetResultStats();
	result.SetCanHaveNull(true);
	result.SetCanHaveValid(arg_stats.CanHaveValid());
	const auto value = arg_stats.GetValue();
	const auto type = value.GetLogicalType();
	if (value.IsNull() || type.GetTypeId() != LogicalTypeId::STRUCT) {
		return;
	}
	std::vector<std::pair<std::string, Value>> bounds;
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		const auto name = type.GetStructChildName(i);
		if (name == "min" || name == "max") {
			bounds.emplace_back(name, value.GetChild(i));
		}
	}
	if (!bounds.empty()) {
		result.SetValue(Value::CreateStruct(input.GetContext().GetFactory(), bounds));
	}
}

//===--------------------------------------------------------------------===//
// Entropy
//===--------------------------------------------------------------------===//

void EntropyBind(AggregateFunction::BindInput &input) {
	auto type = input.GetArgType(0);
	if (CanGroupBy(type)) {
		input.SetFrequencyExpression(ENTROPY_EXPRESSION);
	}
	// equal intervals count as one value, as in comparisons, also nested
	auto format = CountFormatOf(type, IntervalEquality::NESTED);
	// the result depends on the counts only
	format.keep_values = false;
	input.SetBindData<CountBindData>(std::move(type), format);
}

template <CountKind KIND>
void EntropyFinalizeTyped(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto data = result.GetDataMutable<double>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const CountState *>(states[i]);
		auto counts = GetCounts<KIND>(state);
		double entropy = 0;
		if (counts) {
			const auto total = static_cast<double>(state.total);
			for (auto &entry : *counts) {
				const auto count = static_cast<double>(entry.second.count);
				entropy += (count / total) * std::log2(total / count);
			}
		}
		data[offset + i] = entropy;
	}
}

void EntropyFinalize(AggregateFunction::FinalizeInput &input) {
	const auto &data = input.GetBindData<CountBindData>();
	DispatchCount(data.format.kind, [&](auto kind) { EntropyFinalizeTyped<decltype(kind)::value>(input); });
}

AggregateFunction CreateCountFunction(Factory &factory, const char *name, const LogicalType &return_type) {
	auto function = AggregateFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("x", factory.CreateType(LogicalTypeId::ANY)).SetReturnType(return_type);
	function.SetSizeCallback(CountSize)
	    .SetInitCallback(InitCountStates)
	    .SetUpdateCallback(CountUpdate)
	    .SetCombineCallback(CountCombine);
	return function;
}

} // namespace

void RegisterModeFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	auto mode = CreateCountFunction(factory, "mode", factory.CreateType(LogicalTypeId::ANY));
	mode.GetDocs().SetDescription("Returns the most frequent value for the values within x. NULL values are ignored.");
	mode.SetBindCallback(ModeBind)
	    .SetFinalizeCallback(ModeFinalize)
	    .SetWindowCallback(ModeWindow)
	    .SetStatsCallback(ModeStats)
	    .SetHolistic(AggregateFunction::Holistic::YES);
	extension.Register(mode);

	auto entropy = CreateCountFunction(factory, "entropy", factory.CreateType(LogicalTypeId::DOUBLE));
	entropy.GetDocs().SetDescription("Returns the log-2 entropy of count input-values.");
	entropy.SetBindCallback(EntropyBind)
	    .SetFinalizeCallback(EntropyFinalize)
	    .SetNullHandling(cxx::FunctionNullHandling::SPECIAL)
	    .SetOrderDependence(AggregateFunction::OrderDependence::INDEPENDENT);
	extension.Register(entropy);
}

} // namespace core_functions_v2
} // namespace duckdb
