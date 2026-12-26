//===----------------------------------------------------------------------===//
//                         DuckDB
//
// core_functions_v2_counts.hpp
//
// How often each value of an argument occurs, as mode, entropy and histogram
// count them, written against the stable C++ API.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "core_functions_v2_keys.hpp"

#include <functional>
#include <memory>
#include <unordered_map>

namespace duckdb {
namespace core_functions_v2 {

//! How the values of a count are keyed and kept for the result
enum class CountKind {
	//! A fixed-size value, by its key; the first value of each key is kept
	FIXED,
	//! A 128-bit integer, by its key, which is the value
	WIDE,
	//! An INTERVAL, by its normalized value; the first value of each key is kept
	INTERVAL,
	//! A string by its bytes, or another value by its sort key, which is the value
	BYTES,
	//! A value by its value key; the first value of each key is kept
	VALUE
};

//! Which INTERVAL values count as equal although they differ as stored, e.g. 30 days and 1 month
enum class IntervalEquality {
	//! None: values compare as stored
	STORED,
	//! A bare INTERVAL argument compares normalized
	TOP_LEVEL,
	//! Every INTERVAL in the argument, also nested, compares normalized
	NESTED
};

inline bool ContainsInterval(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::INTERVAL:
		return true;
	case LogicalTypeId::LIST:
		return ContainsInterval(type.GetListChildType());
	case LogicalTypeId::ARRAY:
		return ContainsInterval(type.GetArrayChildType());
	case LogicalTypeId::MAP:
		return ContainsInterval(type.GetMapKeyType()) || ContainsInterval(type.GetMapValueType());
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			if (ContainsInterval(type.GetStructChildType(i))) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			if (ContainsInterval(type.GetUnionMemberType(i))) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::TUPLE:
		return type.ToText().find("INTERVAL") != std::string::npos;
	default:
		return false;
	}
}

struct CountFormat {
	//! How the argument is read
	KeyFormat key;
	CountKind kind;
	//! For VALUE: whether nested INTERVAL values are keyed normalized
	bool normalize_intervals = false;
};

inline CountFormat CountFormatOf(const LogicalType &type, IntervalEquality intervals) {
	if (intervals != IntervalEquality::STORED && type.GetTypeId() == LogicalTypeId::INTERVAL) {
		return {KeyFormatOf(type), CountKind::INTERVAL};
	}
	if (intervals == IntervalEquality::NESTED && ContainsInterval(type)) {
		// sort keys hold intervals as stored, so these are keyed by their normalized values
		return {KeyFormat {KeyKind::VALUE_KEY}, CountKind::VALUE, true};
	}
	const auto key = KeyFormatOf(type);
	if (IsFixed(key.kind)) {
		return {key, CountKind::FIXED};
	}
	if (IsWide(key.kind)) {
		return {key, CountKind::WIDE};
	}
	if (key.kind == KeyKind::VALUE_KEY) {
		return {key, CountKind::VALUE};
	}
	return {key, CountKind::BYTES};
}

constexpr int64_t DAYS_PER_MONTH = 30;
constexpr int64_t MICROS_PER_DAY = int64_t(24) * 60 * 60 * 1000000;

//! An INTERVAL with its micros carried into days and its days into months, as the engine compares them: the
//! remainders are never negative
struct IntervalKey {
	int64_t months;
	int64_t days;
	int64_t micros;

	bool operator==(const IntervalKey &other) const {
		return months == other.months && days == other.days && micros == other.micros;
	}
	bool operator<(const IntervalKey &other) const {
		if (months != other.months) {
			return months < other.months;
		}
		return days != other.days ? days < other.days : micros < other.micros;
	}
};

inline IntervalKey NormalizedInterval(const cxx::interval_t &value) {
	IntervalKey key;
	key.micros = value.micros;
	int64_t carry_days = key.micros / MICROS_PER_DAY;
	key.micros -= carry_days * MICROS_PER_DAY;
	if (key.micros < 0) {
		--carry_days;
		key.micros += MICROS_PER_DAY;
	}
	key.days = int64_t(value.days) + carry_days;
	int64_t carry_months = key.days / DAYS_PER_MONTH;
	key.days -= carry_months * DAYS_PER_MONTH;
	if (key.days < 0) {
		--carry_months;
		key.days += DAYS_PER_MONTH;
	}
	key.months = int64_t(value.months) + carry_months;
	return key;
}

//! Appends the value key of `value` with every INTERVAL in it normalized
inline void AppendNormalizedValueKey(const Value &value, std::string &out) {
	if (value.IsNull()) {
		AppendValueKey(value, out);
		return;
	}
	const auto type = value.GetLogicalType();
	switch (type.GetTypeId()) {
	case LogicalTypeId::INTERVAL: {
		const auto key = NormalizedInterval(value.Get<cxx::interval_t>());
		out.push_back('I');
		out.append(reinterpret_cast<const char *>(&key), sizeof(key));
		return;
	}
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
	case LogicalTypeId::UNION: {
		const auto type_text = type.ToText();
		const uint64_t text_size = type_text.size();
		const uint64_t child_count = value.GetChildCount();
		out.push_back('C');
		out.append(reinterpret_cast<const char *>(&text_size), sizeof(text_size));
		out.append(type_text);
		out.append(reinterpret_cast<const char *>(&child_count), sizeof(child_count));
		for (idx_t i = 0; i < child_count; i++) {
			AppendNormalizedValueKey(value.GetChild(i), out);
		}
		return;
	}
	default:
		AppendValueKey(value, out);
		return;
	}
}

struct WideKeyHash {
	size_t operator()(const WideKey &key) const {
		return std::hash<uint64_t>()(key.upper * 0x9E3779B97F4A7C15ULL ^ key.lower);
	}
};

struct IntervalKeyHash {
	size_t operator()(const IntervalKey &key) const {
		const auto mixed = (uint64_t(key.months) * 0x9E3779B97F4A7C15ULL) ^
		                   (uint64_t(key.days) * 0xC2B2AE3D27D4EB4FULL) ^ uint64_t(key.micros);
		return std::hash<uint64_t>()(mixed);
	}
};

//! Nothing to keep beyond the key
struct NoValue {};

template <CountKind KIND>
struct CountTraits;

template <>
struct CountTraits<CountKind::FIXED> {
	using Key = uint64_t;
	//! The bytes of the first value of the key: -0.0 and 0.0 have one key
	using Kept = uint64_t;
	using Hash = std::hash<uint64_t>;
};

template <>
struct CountTraits<CountKind::WIDE> {
	using Key = WideKey;
	using Kept = NoValue;
	using Hash = WideKeyHash;
};

template <>
struct CountTraits<CountKind::INTERVAL> {
	using Key = IntervalKey;
	//! The first value of the key, as stored
	using Kept = cxx::interval_t;
	using Hash = IntervalKeyHash;
};

template <>
struct CountTraits<CountKind::BYTES> {
	using Key = std::string;
	using Kept = NoValue;
	using Hash = std::hash<std::string>;
};

template <>
struct CountTraits<CountKind::VALUE> {
	using Key = std::string;
	//! The first value of the key, shared by the states a combine merges
	using Kept = std::shared_ptr<const Value>;
	using Hash = std::hash<std::string>;
};

template <CountKind KIND>
struct CountEntry {
	//! How many rows have the value
	uint64_t count = 0;
	//! The position among the rows of the state of the first row with the value
	idx_t first_row = (std::numeric_limits<idx_t>::max)();
	typename CountTraits<KIND>::Kept kept {};
};

template <CountKind KIND>
using CountMap =
    std::unordered_map<typename CountTraits<KIND>::Key, CountEntry<KIND>, typename CountTraits<KIND>::Hash>;

template <CountKind KIND>
using CountMapEntry = typename CountMap<KIND>::value_type;

template <CountKind KIND>
using Count = std::integral_constant<CountKind, KIND>;

//! Calls `fun` with the kind of a count as a type
template <class FUN>
auto DispatchCount(CountKind kind, FUN &&fun) {
	switch (kind) {
	case CountKind::FIXED:
		return fun(Count<CountKind::FIXED> {});
	case CountKind::WIDE:
		return fun(Count<CountKind::WIDE> {});
	case CountKind::INTERVAL:
		return fun(Count<CountKind::INTERVAL> {});
	case CountKind::BYTES:
		return fun(Count<CountKind::BYTES> {});
	default:
		return fun(Count<CountKind::VALUE> {});
	}
}

//! Reads the rows of one vector as count keys
template <CountKind KIND>
class CountReader {
public:
	using Key = typename CountTraits<KIND>::Key;

	CountReader(const CountFormat &format_p, const Vector &vector) : format(format_p), keys(format_p.key, vector) {
	}

	bool IsValid(idx_t row) {
		if constexpr (KIND == CountKind::VALUE) {
			return keys.IsValid(row);
		} else {
			return keys.ViewIsValid(row);
		}
	}

	//! The key of a valid row; for VALUE and BYTES valid until the next call
	const Key &GetKey(idx_t row) {
		if constexpr (KIND == CountKind::FIXED) {
			key = keys.Fixed(row);
		} else if constexpr (KIND == CountKind::WIDE) {
			key = keys.Wide(row);
		} else if constexpr (KIND == CountKind::INTERVAL) {
			key = NormalizedInterval(Interval(row));
		} else if constexpr (KIND == CountKind::BYTES) {
			key.assign(keys.Bytes(row));
		} else {
			value.emplace(keys.TakeValue(row));
			key.clear();
			if (format.normalize_intervals) {
				AppendNormalizedValueKey(*value, key);
			} else {
				AppendValueKey(*value, key);
			}
		}
		return key;
	}

	//! What a new entry keeps of the row `GetKey` last read
	void Keep(idx_t row, CountEntry<KIND> &entry) {
		if constexpr (KIND == CountKind::FIXED) {
			entry.kept = keys.FixedBits(row);
		} else if constexpr (KIND == CountKind::INTERVAL) {
			entry.kept = Interval(row);
		} else if constexpr (KIND == CountKind::VALUE) {
			entry.kept = std::make_shared<const Value>(std::move(*value));
			value.reset();
		}
	}

private:
	cxx::interval_t Interval(idx_t row) const {
		cxx::interval_t result;
		std::memcpy(&result, keys.Element(row, sizeof(cxx::interval_t)), sizeof(result));
		return result;
	}

	const CountFormat &format;
	KeyReader keys;
	Key key {};
	std::optional<Value> value;
};

//! Adds one row to a count
template <CountKind KIND>
CountMapEntry<KIND> &AddToCount(CountMap<KIND> &counts, CountReader<KIND> &reader, idx_t row, idx_t position) {
	auto &key = reader.GetKey(row);
	auto entry = counts.find(key);
	if (entry == counts.end()) {
		entry = counts.emplace(key, CountEntry<KIND> {}).first;
		reader.Keep(row, entry->second);
	}
	auto &result = entry->second;
	result.count++;
	result.first_row = (std::min)(result.first_row, position);
	return *entry;
}

//! The state of a group: its counts, created with the first valid row
struct CountState {
	void *counts;
	//! How many valid rows the state has seen
	uint64_t total;
};

template <CountKind KIND>
CountMap<KIND> &GetCounts(CountState &state) {
	if (!state.counts) {
		state.counts = new CountMap<KIND>();
	}
	return *static_cast<CountMap<KIND> *>(state.counts);
}

template <CountKind KIND>
const CountMap<KIND> *GetCounts(const CountState &state) {
	return static_cast<const CountMap<KIND> *>(state.counts);
}

inline void InitCountStates(cxx::AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		new (states[i]) CountState {nullptr, 0};
	}
}

template <CountKind KIND>
void UpdateCountStates(cxx::AggregateFunction::UpdateInput &input, const CountFormat &format) {
	auto arg = input.GetArg(0);
	CountReader<KIND> reader(format, arg);
	auto states = input.GetStates();
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		if (!reader.IsValid(row)) {
			continue;
		}
		auto &state = *static_cast<CountState *>(states[row]);
		AddToCount<KIND>(GetCounts<KIND>(state), reader, row, state.total);
		state.total++;
	}
}

template <CountKind KIND>
void CombineCountStates(cxx::AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const CountState *>(sources[i]);
		auto source_counts = GetCounts<KIND>(source);
		if (!source_counts) {
			continue;
		}
		auto &target = *static_cast<CountState *>(targets[i]);
		auto &target_counts = GetCounts<KIND>(target);
		target_counts.reserve(target_counts.size() + source_counts->size());
		for (auto &entry : *source_counts) {
			auto inserted = target_counts.emplace(entry.first, entry.second);
			if (!inserted.second) {
				auto &existing = inserted.first->second;
				existing.count += entry.second.count;
				existing.first_row = (std::min)(existing.first_row, entry.second.first_row);
			}
		}
		target.total += source.total;
	}
}

template <CountKind KIND>
void DestroyCountStates(cxx::AggregateFunction::DestroyInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		auto &state = *static_cast<CountState *>(states[i]);
		delete static_cast<CountMap<KIND> *>(state.counts);
		state.counts = nullptr;
	}
}

//! Writes the values of count entries into a vector of the argument's type
class CountWriter {
public:
	CountWriter(const CountFormat &format_p, const LogicalType &type_p, Vector &out_p)
	    : format(format_p), type(type_p), out(out_p) {
	}

	template <CountKind KIND>
	void Write(idx_t row, const CountMapEntry<KIND> &entry) {
		if constexpr (KIND == CountKind::FIXED) {
			const auto size = FixedSize(format.key);
			std::memcpy(Data() + row * size, &entry.second.kept, size);
		} else if constexpr (KIND == CountKind::WIDE) {
			WriteWideKey(format.key, entry.first, Data() + row * WIDE_SIZE);
		} else if constexpr (KIND == CountKind::INTERVAL) {
			std::memcpy(Data() + row * sizeof(cxx::interval_t), &entry.second.kept, sizeof(cxx::interval_t));
		} else if constexpr (KIND == CountKind::BYTES) {
			if (format.key.kind == KeyKind::STRING) {
				if (!heap) {
					heap.emplace(out.GetHeap());
				}
				const auto bytes = heap->AddBlob(entry.first);
				reinterpret_cast<cxx::varchar_t *>(Data())[row] = cxx::varchar_t(bytes.data(), bytes.size());
			} else {
				if (!decoder) {
					decoder.emplace(type, SortKeyOrder {});
				}
				decoder->Decode(entry.first, out, row);
			}
		} else {
			out.SetValue(row, *entry.second.kept);
		}
	}

private:
	char *Data() {
		if (!data) {
			data = static_cast<char *>(out.GetDataMutable());
		}
		return data;
	}

	const CountFormat &format;
	const LogicalType &type;
	Vector &out;
	char *data = nullptr;
	std::optional<Arena> heap;
	std::optional<cxx::SortKeyDecoder> decoder;
};

} // namespace core_functions_v2
} // namespace duckdb
