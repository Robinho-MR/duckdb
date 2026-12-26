#include "core_functions_v2.hpp"
#include "core_functions_v2_keys.hpp"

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

// histogram_exact and the binned histogram, written against the stable C++ API. Their parameters are (T, LIST(T)): the
// binder unifies the argument with the element type of the bins and casts both. The bins of a group are sorted and
// deduplicated as the engine's binned histogram does: fixed-size values by their value (NaN after every number, -0.0
// equal to 0.0), 128-bit integers by their value, strings by their bytes and every other type by its sort key, or a
// type holding a VARIANT by a key built from its values. histogram_exact counts a value in the bin it equals, the
// binned histogram in the first bin it is at most. A value that has no bin is counted in the "other values" bucket.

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

//! The state of a group: its sorted, distinct bins and a count per bin plus the "other values" count, all in the state
//! arena.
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
	//! For a type holding a VARIANT: the bin values in key order, as `AppendExactValue` encodes them
	KeyBytes *values;
};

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
	HistogramBindData(LogicalType type_p, KeyFormat format_p, bool range_p)
	    : type(std::move(type_p)), format(format_p), range(range_p) {
	}

	//! The type of the argument and of the bins
	LogicalType type;
	KeyFormat format;
	//! Whether a value is counted in the first bin it is at most, rather than in the bin it equals
	bool range;
	//! The key of the "other values" bucket, unless the type has none
	std::optional<Value> other_value;
	//! The comparison key of `other_value`, for the collision check
	uint64_t other_fixed_key = 0;
	WideKey other_wide_key {0, 0};
	std::string other_bytes_key;
	std::string other_sql;

	bool operator==(const HistogramBindData &other) const {
		return type == other.type && range == other.range;
	}
};

template <bool RANGE>
void HistogramBind(AggregateFunction::BindInput &input) {
	auto type = input.GetArgType(ARG);
	const auto format = KeyFormatOf(type);
	if (RANGE && format.kind == KeyKind::VALUE_KEY) {
		// a VARIANT has no sort key here, and its value key does not order values as SQL does
		throw cxx::NotImplementedException("histogram with bins does not support the type " + type.ToText() +
		                                   ": values holding a VARIANT cannot be ordered against the bins");
	}
	if (format.kind == KeyKind::VALUE_KEY) {
		CheckExactValueType(type, "histogram_exact");
	}
	HistogramBindData data(type.Copy(), format, RANGE);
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
	//! `factory` encodes the bin values of a type holding a VARIANT
	BinsReader(const KeyFormat &format, Vector bins_p, Factory &factory_p)
	    : bins(std::move(bins_p)), factory(factory_p) {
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
			state.values = AllocateArray<KeyBytes>(arena, order.size());
			for (idx_t i = 0; i < order.size(); i++) {
				encoded.clear();
				AppendExactValue(factory, keys->TakeValue(entry.offset + order[i]), "histogram_exact", encoded);
				state.values[i] = CopyBytes(arena, encoded);
			}
		}
	}

	Vector bins;
	Factory &factory;
	std::string encoded;
	VectorView view {};
	std::optional<Vector> elements;
	std::optional<KeyReader> keys;
	std::vector<std::pair<uint64_t, uint64_t>> fixed;
	std::vector<WideKey> wide;
	std::vector<std::string> bytes;
	std::vector<idx_t> order;
};

//! The bin of a value: the index of the bin it equals or, with RANGE, of the first bin it is at most; bin_count for
//! the "other values" bucket
template <bool RANGE = false>
idx_t FindFixedBin(const HistogramState &state, uint64_t key) {
	const auto end = state.fixed_keys + state.bin_count;
	const auto entry = std::lower_bound(state.fixed_keys, end, key);
	return RANGE || (entry != end && *entry == key) ? static_cast<idx_t>(entry - state.fixed_keys) : state.bin_count;
}

template <bool RANGE = false>
idx_t FindWideBin(const HistogramState &state, WideKey key) {
	const auto end = state.wide_keys + state.bin_count;
	const auto entry = std::lower_bound(state.wide_keys, end, key);
	return RANGE || (entry != end && *entry == key) ? static_cast<idx_t>(entry - state.wide_keys) : state.bin_count;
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

template <bool RANGE = false>
idx_t FindBytesBin(const HistogramState &state, uint64_t prefix, std::string_view key) {
	const auto end = state.byte_keys + state.bin_count;
	const auto entry =
	    std::lower_bound(state.byte_keys, end, key,
	                     [prefix](const KeyBytes &bin, std::string_view value) { return BinLess(bin, prefix, value); });
	return RANGE || (entry != end && BinEquals(*entry, prefix, key)) ? static_cast<idx_t>(entry - state.byte_keys)
	                                                                 : state.bin_count;
}

template <bool RANGE = false>
idx_t FindBytesBin(const HistogramState &state, std::string_view key) {
	return FindBytesBin<RANGE>(state, BytesPrefix(key), key);
}

//! Counts the rows of an update; `find_bin` gives the bin of a valid row, and is typed per key format so that the row
//! loop has no dispatch
template <bool VALUE_KEYS, class FIND_BIN>
void UpdateRows(AggregateFunction::UpdateInput &input, const KeyFormat &format, KeyReader &keys, FIND_BIN &&find_bin) {
	const auto row_count = input.GetRowCount();
	auto states = input.GetStates();
	std::optional<BinsReader> bins;
	std::optional<Arena> arena;
	std::optional<Factory> factory;
	for (idx_t row = 0; row < row_count; row++) {
		if (VALUE_KEYS ? !keys.IsValid(row) : !keys.ViewIsValid(row)) {
			continue;
		}
		auto &state = *static_cast<HistogramState *>(states[row]);
		if (!state.is_set) {
			if (!bins) {
				factory.emplace(input.GetFactory());
				bins.emplace(format, input.GetArg(BINS), *factory);
				arena.emplace(input.GetArena());
			}
			bins->Initialize(format, state, row, *arena);
		}
		state.counts[find_bin(state, row)]++;
	}
}

template <bool RANGE>
void UpdateBins(AggregateFunction::UpdateInput &input, const HistogramBindData &data) {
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
				return FindFixedBin<RANGE>(state,
				                           FixedKeyOf<KIND::value, WIDTH::value>(keys.Element(row, WIDTH::value)));
			});
		});
		break;
	case KeyKind::SIGNED128:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindWideBin<RANGE>(state, WideKeyOf<true>(keys.Element(row, WIDE_SIZE)));
		});
		break;
	case KeyKind::UNSIGNED128:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindWideBin<RANGE>(state, WideKeyOf<false>(keys.Element(row, WIDE_SIZE)));
		});
		break;
	case KeyKind::STRING:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			const auto &blob = keys.Blob(row);
			return FindBytesBin<RANGE>(state, BlobPrefix(blob), blob.view());
		});
		break;
	case KeyKind::SORT_KEY:
		UpdateRows<false>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindBytesBin<RANGE>(state, keys.Bytes(row));
		});
		break;
	case KeyKind::VALUE_KEY:
		UpdateRows<true>(input, format, keys, [&keys](const HistogramState &state, idx_t row) {
			return FindBytesBin<RANGE>(state, keys.Bytes(row));
		});
		break;
	}
}

void HistogramUpdate(AggregateFunction::UpdateInput &input) {
	const auto &data = input.GetBindData<HistogramBindData>();
	if (data.range) {
		UpdateBins<true>(input, data);
	} else {
		UpdateBins<false>(input, data);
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
				target.values = AllocateArray<KeyBytes>(*arena, source.bin_count);
				for (idx_t bin = 0; bin < source.bin_count; bin++) {
					target.values[bin] = CopyBytes(*arena, source.values[bin].View());
				}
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
	std::optional<Factory> factory;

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
			case KeyKind::VALUE_KEY: {
				if (!factory) {
					factory.emplace(input.GetFactory());
				}
				auto encoded = state.values[bin].View();
				keys.SetValue(current, ReadExactValue(*factory, data.type, encoded));
				break;
			}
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

} // namespace

namespace {

void RegisterBinnedHistogram(cxx::Extension &extension, Factory &factory, const char *name, bool range) {
	auto function = AggregateFunction::Create(factory);
	function.SetName(name);
	auto template_type = factory.CreateTemplateType("T");
	function.GetSignature()
	    .AddParameter("arg", template_type)
	    .AddParameter("bins", ListOf(factory, template_type))
	    .SetReturnType(MapOf(factory, template_type, factory.CreateType(LogicalTypeId::UBIGINT)));
	if (range) {
		function.GetDocs()
		    .SetDescription("Returns a LIST of STRUCTs with the fields bucket and count.")
		    .AddExample("", "histogram(A)");
	} else {
		function.GetDocs()
		    .SetDescription("Returns a LIST of STRUCTs with the fields bucket and count matching the buckets exactly.")
		    .AddExample("", "histogram_exact(A, [0, 1, 2])");
	}
	// a NULL bin list or bin entry throws in the update, different bin boundaries of one group in the combine, and a
	// bin that is the key of the "other values" bucket while that bucket has entries in the finalize
	function.SetFallibility(cxx::FunctionFallibility::FALLIBLE);
	function.SetBindCallback(range ? HistogramBind<true> : HistogramBind<false>)
	    .SetSizeCallback(HistogramSize)
	    .SetInitCallback(HistogramInit)
	    .SetUpdateCallback(HistogramUpdate)
	    .SetCombineCallback(HistogramCombine)
	    .SetFinalizeCallback(HistogramFinalize);
	extension.Register(function);
}

} // namespace

void RegisterHistogramExactFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	RegisterBinnedHistogram(extension, factory, "histogram_exact", false);
}

void RegisterBinnedHistogramFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	RegisterBinnedHistogram(extension, factory, "histogram", true);
}

} // namespace core_functions_v2
} // namespace duckdb
