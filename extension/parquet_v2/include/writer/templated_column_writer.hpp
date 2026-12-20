//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/templated_column_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/primitive_column_writer.hpp"
#include "writer/parquet_write_operators.hpp"
#include "writer/parquet_bss_encoder.hpp"
#include "writer/parquet_dbp_encoder.hpp"
#include "writer/parquet_dlba_encoder.hpp"
#include "writer/parquet_rle_bp_encoder.hpp"
#include "writer/parquet_writer.hpp"
#include "writer/primitive_dictionary.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

//! The rows of a column input, typed
template <class SRC>
class TypedColumnInput {
public:
	explicit TypedColumnInput(const ColumnInput &input) : input(input) {
	}

	bool CannotHaveNull() const {
		return input.CannotHaveNull();
	}
	bool RowIsValid(idx_t row) const {
		return input.RowIsValid(row);
	}
	const SRC &Value(idx_t row) const {
		return input.Value<SRC>(row);
	}
	//! The values, when row i reads value i
	const SRC *Data() const {
		return input.ContiguousData<SRC>();
	}

private:
	const ColumnInput &input;
};

//! The values TemplatedWritePlain converts before writing them out
static constexpr idx_t PLAIN_WRITE_BATCH = 2048;

template <class SRC, class TGT, class OP = ParquetCastOperator, bool ALL_VALID, class INPUT>
static void TemplatedWritePlain(INPUT input, ColumnWriterStatistics *stats, const idx_t chunk_start,
                                const idx_t chunk_end, WriteStream &ser) {
	static constexpr bool CAN_COPY_DIRECTLY = ALL_VALID && std::is_same<SRC, TGT>::value &&
	                                          std::is_arithmetic<TGT>::value &&
	                                          std::is_same<OP, ParquetCastOperator>::value;
	const bool COPY_DIRECTLY_FROM_VECTOR = CAN_COPY_DIRECTLY && input.Data() != nullptr;

	TGT local_write[PLAIN_WRITE_BATCH];
	idx_t local_write_count = 0;

	for (idx_t r = chunk_start; r < chunk_end; r++) {
		if (!ALL_VALID && !input.RowIsValid(r)) {
			continue;
		}

		TGT target_value = OP::template Operation<SRC, TGT>(input.Value(r));
		OP::template HandleStats<SRC, TGT>(stats, target_value);

		if (COPY_DIRECTLY_FROM_VECTOR) {
			continue;
		}

		if (std::is_arithmetic<TGT>::value) {
			local_write[local_write_count++] = target_value;
			if (local_write_count == PLAIN_WRITE_BATCH) {
				ser.WriteData(data_ptr_cast(local_write), local_write_count * sizeof(TGT));
				local_write_count = 0;
			}
		} else {
			OP::template WriteToStream<SRC, TGT>(target_value, ser);
		}
	}

	if (COPY_DIRECTLY_FROM_VECTOR) {
		ser.WriteData(const_data_ptr_cast(input.Data() + chunk_start), (chunk_end - chunk_start) * sizeof(TGT));
		return;
	}

	if (std::is_arithmetic<TGT>::value) {
		ser.WriteData(data_ptr_cast(local_write), local_write_count * sizeof(TGT));
	}
	// Else we already wrote to stream
}

template <class T>
struct SortednessKey {
	static constexpr bool TRACKED = std::is_integral<T>::value || std::is_same<T, hugeint_t>::value ||
	                                std::is_same<T, uhugeint_t>::value || std::is_same<T, string_t>::value;
	static const T &Get(const T &value) {
		return value;
	}
};

template <>
struct SortednessKey<float_na_equal> {
	static constexpr bool TRACKED = true;
	static const float &Get(const float_na_equal &value) {
		return value.val;
	}
};

template <>
struct SortednessKey<double_na_equal> {
	static constexpr bool TRACKED = true;
	static const double &Get(const double_na_equal &value) {
		return value.val;
	}
};

template <class T, bool TRACK = SortednessKey<T>::TRACKED>
class SortednessTracker {
public:
	void Update(const T &) {
	}
	void Persist() {
	}
	bool IsSorted() const {
		return false;
	}
};

template <class T>
class SortednessTracker<T, true> {
public:
	void Update(const T &value) {
		if (count > 0) {
			const auto &left = SortednessKey<T>::Get(previous);
			const auto &right = SortednessKey<T>::Get(value);
			ascending = ascending && !(left > right);
			descending = descending && !(right > left);
		}
		previous = value;
		count++;
	}
	//! Copies the last value out of the vector it points into, which may be freed before the next one
	void Persist() {
		if (count > 0) {
			PersistValue(previous, owned_previous);
		}
	}
	bool IsSorted() const {
		return ascending || descending;
	}

private:
	template <class V>
	static void PersistValue(V &, string &) {
	}
	static void PersistValue(string_t &value, string &owned) {
		if (value.IsInlined() || value.GetData() == owned.data()) {
			return;
		}
		owned.assign(value.GetData(), value.GetSize());
		value = string_t(owned.data(), UnsafeNumericCast<uint32_t>(owned.size()));
	}

private:
	T previous;
	string owned_previous;
	idx_t count = 0;
	bool ascending = true;
	bool descending = true;
};

template <class SRC, class TGT, class OP>
class StandardColumnWriterState : public PrimitiveColumnWriterState {
public:
	StandardColumnWriterState(ParquetWriter &writer, duckdb_parquet::RowGroup &row_group, idx_t col_idx)
	    : PrimitiveColumnWriterState(writer, row_group, col_idx),
	      dictionary(writer.GetAllocator(),
	                 writer.DictionarySizeLimit().IsValid() ? writer.DictionarySizeLimit().GetIndex()
	                                                        : NumericCast<idx_t>(row_group.num_rows) / 5,
	                 writer.StringDictionaryPageSizeLimit()),
	      encoding(duckdb_parquet::Encoding::PLAIN) {
	}
	~StandardColumnWriterState() override = default;

	uint32_t key_bit_width = 0;
	idx_t dictionary_values = 0;

	PrimitiveDictionary<SRC, TGT, OP> dictionary;
	duckdb_parquet::Encoding::type encoding;
	SortednessTracker<SRC> sortedness;
};

template <class SRC, class TGT, class OP>
class StandardWriterPageState : public ColumnWriterPageState {
public:
	explicit StandardWriterPageState(const idx_t total_value_count, const idx_t estimated_page_size,
	                                 duckdb_parquet::Encoding::type encoding_p,
	                                 const PrimitiveDictionary<SRC, TGT, OP> &dictionary_p)
	    : encoding(encoding_p), dbp_initialized(false), dbp_encoder(total_value_count), dlba_initialized(false),
	      dlba_encoder(total_value_count, estimated_page_size), bss_initialized(false),
	      bss_encoder(total_value_count, sizeof(TGT)), dictionary(dictionary_p), dict_written_value(false),
	      dict_bit_width(ParquetEncodeUtils::ComputeBitWidthFromValueCount(dictionary.GetSize())),
	      dict_encoder(dict_bit_width) {
	}
	duckdb_parquet::Encoding::type encoding;

	bool dbp_initialized;
	DbpEncoder dbp_encoder;

	bool dlba_initialized;
	DlbaEncoder dlba_encoder;

	bool bss_initialized;
	BssEncoder bss_encoder;

	const PrimitiveDictionary<SRC, TGT, OP> &dictionary;
	bool dict_written_value;
	uint32_t dict_bit_width;
	RleBpEncoder dict_encoder;
};

template <class SRC, class TGT, class OP = ParquetCastOperator>
class StandardColumnWriter : public PrimitiveColumnWriter {
public:
	StandardColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<string> schema_path_p)
	    : PrimitiveColumnWriter(writer, std::move(column_schema), std::move(schema_path_p)) {
	}
	~StandardColumnWriter() override = default;

	//! Dictionary encoding normally updates the statistics once per distinct dictionary value.
	//! Floating point statistics include nan_count, which counts every NaN value written, so they are updated per row.
	static constexpr bool STATS_PER_OCCURRENCE = std::is_same<OP, FloatingPointOperator>::value;
	//! Values the dictionary must have seen before they are used to skip a fallback filter
	static constexpr idx_t MIN_PREFIX_VALUES = 1024;
	//! Fallback filters are skipped unless the column chunk is estimated to be this many times larger
	static constexpr idx_t MIN_COLUMN_TO_FILTER_RATIO = 4;

public:
	unique_ptr<ColumnWriterState> InitializeWriteState(duckdb_parquet::RowGroup &row_group) override {
		auto result = make_uniq<StandardColumnWriterState<SRC, TGT, OP>>(writer, row_group, row_group.columns.size());
		result->encoding = writer.GetParquetVersion() == ParquetVersion::V1 ? duckdb_parquet::Encoding::PLAIN_DICTIONARY
		                                                                    : duckdb_parquet::Encoding::RLE_DICTIONARY;
		RegisterToRowGroup(row_group);
		return std::move(result);
	}

	unique_ptr<ColumnWriterPageState> InitializePageState(PrimitiveColumnWriterState &state_p,
	                                                      idx_t page_idx) override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		const auto &page_info = state_p.page_info[page_idx];
		// The prepared page size bounds the string payload for DELTA_LENGTH_BYTE_ARRAY.
		auto result = make_uniq<StandardWriterPageState<SRC, TGT, OP>>(
		    page_info.row_count - (page_info.empty_count + page_info.null_count), page_info.estimated_page_size,
		    state.encoding, state.dictionary);
		return std::move(result);
	}

	void FlushPageState(WriteStream &temp_writer, ColumnWriterPageState *state_p) override {
		auto &page_state = state_p->Cast<StandardWriterPageState<SRC, TGT, OP>>();
		switch (page_state.encoding) {
		case duckdb_parquet::Encoding::DELTA_BINARY_PACKED:
			if (!page_state.dbp_initialized) {
				page_state.dbp_encoder.BeginWrite(temp_writer, 0);
			}
			page_state.dbp_encoder.FinishWrite(temp_writer);
			break;
		case duckdb_parquet::Encoding::PLAIN_DICTIONARY:
			// PLAIN_DICTIONARY can be treated the same as RLE_DICTIONARY
		case duckdb_parquet::Encoding::RLE_DICTIONARY:
			D_ASSERT(page_state.dict_bit_width != 0);
			if (!page_state.dict_written_value) {
				// all values are null
				// just write the bit width
				temp_writer.Write<uint8_t>(page_state.dict_bit_width);
				return;
			}
			page_state.dict_encoder.FinishWrite(temp_writer);
			break;
		case duckdb_parquet::Encoding::DELTA_LENGTH_BYTE_ARRAY:
			if (!page_state.dlba_initialized) {
				page_state.dlba_encoder.BeginWrite(writer.GetAllocator(), temp_writer, string_t("", 0));
			}
			page_state.dlba_encoder.FinishWrite(temp_writer);
			break;
		case duckdb_parquet::Encoding::BYTE_STREAM_SPLIT:
			if (!page_state.bss_initialized) {
				page_state.bss_encoder.BeginWrite(writer.GetAllocator());
			}
			page_state.bss_encoder.FinishWrite(temp_writer);
			break;
		case duckdb_parquet::Encoding::PLAIN:
			break;
		default:
			throw InternalException("Unknown encoding");
		}
	}

	duckdb_parquet::Encoding::type GetEncoding(PrimitiveColumnWriterState &state_p) override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		return state.encoding;
	}

	bool HasAnalyze() override {
		return true;
	}

	bool HasConstantRowSize() const override {
		return !std::is_same<SRC, string_t>::value;
	}

	void Analyze(ColumnWriterState &state_p, ColumnWriterState *parent, const ColumnInput &input) override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		AnalyzeInput(state, parent, TypedColumnInput<SRC>(input), input.count);
	}

	void FinalizeAnalyze(ColumnWriterState &state_p) override {
		const auto type = writer.GetType(SchemaIndex());

		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		if (state.dictionary.GetSize() == 0 || state.dictionary.IsFull()) {
			state.dictionary.Reset();
			if (writer.GetParquetVersion() == ParquetVersion::V1) {
				// Can't do the cool stuff for V1
				state.encoding = duckdb_parquet::Encoding::PLAIN;
			} else {
				// If we aren't doing dictionary encoding, these encodings are virtually always better than PLAIN
				switch (type) {
				case duckdb_parquet::Type::type::INT32:
				case duckdb_parquet::Type::type::INT64:
					state.encoding = duckdb_parquet::Encoding::DELTA_BINARY_PACKED;
					break;
				case duckdb_parquet::Type::type::BYTE_ARRAY:
					state.encoding = duckdb_parquet::Encoding::DELTA_LENGTH_BYTE_ARRAY;
					break;
				case duckdb_parquet::Type::type::FLOAT:
				case duckdb_parquet::Type::type::DOUBLE:
					state.encoding = duckdb_parquet::Encoding::BYTE_STREAM_SPLIT;
					break;
				default:
					state.encoding = duckdb_parquet::Encoding::PLAIN;
				}
			}
		} else {
			state.key_bit_width = ParquetEncodeUtils::ComputeBitWidthFromValueCount(state.dictionary.GetSize());
		}
		if (state.bloom_filter && state.sortedness.IsSorted()) {
			state.bloom_filter.reset();
			*state.fallback_filter_bytes_remaining += state.fallback_filter_charge;
			state.fallback_filter_charge = 0;
		}
		if (state.bloom_filter) {
			state.bloom_filter->FoldToTarget(writer.GetAllocator(), writer.BloomFilterFalsePositiveRatio());
			const auto final_size = state.bloom_filter->Get()->GetLength();
			*state.fallback_filter_bytes_remaining += state.fallback_filter_charge - final_size;
			state.fallback_filter_charge = final_size;
		}
	}

	unique_ptr<ColumnWriterStatistics> InitializeStatsState() override {
		return OP::template InitializeStats<SRC, TGT>();
	}

	bool SupportsBloomFilterFallback() const override {
		return !std::is_same<TGT, Int96>::value && OP::template WritesBloomFilter<SRC, TGT>();
	}

	bool HasDictionary(PrimitiveColumnWriterState &state_p) override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		return state.encoding == duckdb_parquet::Encoding::RLE_DICTIONARY ||
		       state.encoding == duckdb_parquet::Encoding::PLAIN_DICTIONARY;
	}

	idx_t DictionarySize(PrimitiveColumnWriterState &state_p) override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		return state.dictionary.GetSize();
	}

	void WriteVector(WriteStream &temp_writer, ColumnWriterStatistics *stats, ColumnWriterPageState *page_state_p,
	                 const ColumnInput &input, idx_t chunk_start, idx_t chunk_end) override {
		WriteInput(temp_writer, stats, page_state_p, TypedColumnInput<SRC>(input), chunk_start, chunk_end);
	}

	void FlushDictionary(PrimitiveColumnWriterState &state_p, ColumnWriterStatistics *stats) override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		D_ASSERT(state.encoding == duckdb_parquet::Encoding::RLE_DICTIONARY ||
		         state.encoding == duckdb_parquet::Encoding::PLAIN_DICTIONARY);

		if (writer.EnableBloomFilters() && OP::template WritesBloomFilter<SRC, TGT>()) {
			auto bloom_filter_entries =
			    state.dictionary.GetSize() * OP::template BloomFilterEntriesPerValue<SRC, TGT>();
			state.bloom_filter = ParquetBloomFilter::Create(writer.GetAllocator(), bloom_filter_entries,
			                                                writer.BloomFilterFalsePositiveRatio());
		}

		// the chunk statistics are the merged page statistics when the page index is written
		const bool stats_from_dictionary = !STATS_PER_OCCURRENCE && !writer.WritePageIndex();
		state.dictionary.IterateValues([&](const SRC &src_value, const TGT &tgt_value) {
			if (stats_from_dictionary) {
				// update the statistics
				OP::template HandleStats<SRC, TGT>(stats, tgt_value);
			}
			if (state.bloom_filter) {
				// update the bloom filter
				InsertBloomFilterValue(*state.bloom_filter, src_value, tgt_value);
			}
		});

		// flush the dictionary page and add it to the to-be-written pages
		auto dictionary_size = state.dictionary.GetSize();
		WriteDictionary(state, state.dictionary.TakeTargetData(), dictionary_size);
		// bloom filter will be queued for writing in ParquetWriter::BufferBloomFilter one level up
	}

	idx_t GetRowSize(const ColumnInput &input, const idx_t index,
	                 const PrimitiveColumnWriterState &state_p) const override {
		auto &state = state_p.Cast<StandardColumnWriterState<SRC, TGT, OP>>();
		if (state.encoding == duckdb_parquet::Encoding::RLE_DICTIONARY ||
		    state.encoding == duckdb_parquet::Encoding::PLAIN_DICTIONARY) {
			return (state.key_bit_width + 7) / 8;
		} else {
			return OP::template GetRowSize<SRC, TGT>(input, index);
		}
	}

private:
	static void InsertBloomFilterValue(ParquetBloomFilter &bloom_filter, const SRC &src_value, const TGT &tgt_value) {
		bloom_filter.FilterInsert(OP::template XXHash64<SRC, TGT>(tgt_value));
		auto extra_hash = OP::template GetExtraBloomFilterHash<SRC, TGT>(src_value, tgt_value);
		if (extra_hash) {
			bloom_filter.FilterInsert(*extra_hash);
		}
	}

	bool TracksSortedness(StandardColumnWriterState<SRC, TGT, OP> &state) const {
		return bloom_filter_fallback && state.sortedness.IsSorted() &&
		       (!state.dictionary.IsFull() || state.bloom_filter);
	}

	//! The distinct count extrapolation behind the fallback filter decision counts every analyzed value
	void CountAnalyzedValue(StandardColumnWriterState<SRC, TGT, OP> &state) {
		if (!state.dictionary.IsFull()) {
			state.dictionary_values++;
		}
	}

	void InsertAnalyzedValue(StandardColumnWriterState<SRC, TGT, OP> &state, const SRC &src_value) {
		if (!state.dictionary.IsFull()) {
			state.dictionary.template Insert<true>(src_value);
			if (!state.dictionary.IsFull()) {
				return;
			}
			StartBloomFilterFallback(state);
		}
		if (state.bloom_filter) {
			InsertBloomFilterValue(*state.bloom_filter, src_value, OP::template Operation<SRC, TGT>(src_value));
		}
	}

	void AnalyzeValue(StandardColumnWriterState<SRC, TGT, OP> &state, const SRC &src_value) {
		CountAnalyzedValue(state);
		InsertAnalyzedValue(state, src_value);
	}

	//! Extrapolates the distinct count, assuming the values seen so far are drawn uniformly from a fixed set
	static idx_t EstimateDistinctValues(idx_t seen_distinct, idx_t seen_values, idx_t total_values) {
		if (seen_distinct >= seen_values) {
			return total_values;
		}
		const auto distinct = static_cast<double>(seen_distinct);
		const auto values = static_cast<double>(seen_values);
		auto expected_distinct = [](double population, double draws) {
			return -population * std::expm1(-draws / population);
		};
		double low = distinct;
		double high = distinct;
		while (expected_distinct(high, values) < distinct) {
			high *= 2;
		}
		for (idx_t i = 0; i < 64; i++) {
			const auto mid = (low + high) / 2;
			if (expected_distinct(mid, values) < distinct) {
				low = mid;
			} else {
				high = mid;
			}
		}
		const auto estimate = expected_distinct(high, static_cast<double>(total_values));
		return MinValue<idx_t>(total_values, LossyNumericCast<idx_t>(std::ceil(estimate)));
	}

	bool SkipBloomFilterFallback(StandardColumnWriterState<SRC, TGT, OP> &state) const {
		if (state.dictionary_values < MIN_PREFIX_VALUES) {
			return false;
		}
		if (state.sortedness.IsSorted()) {
			return true;
		}
		const auto rows = NumericCast<idx_t>(state.row_group.num_rows);
		const auto distinct = EstimateDistinctValues(state.dictionary.GetSize() + 1, state.dictionary_values, rows);
		const auto filter_size = ParquetBloomFilter::EstimateSize(
		    distinct * OP::template BloomFilterEntriesPerValue<SRC, TGT>(), writer.BloomFilterFalsePositiveRatio());
		if (!filter_size.IsValid()) {
			return true;
		}
		const auto value_size =
		    state.dictionary.GetTargetMemoryStream()->GetPosition() / MaxValue<idx_t>(state.dictionary.GetSize(), 1);
		return filter_size.GetIndex() * MIN_COLUMN_TO_FILTER_RATIO > value_size * rows;
	}

	void StartBloomFilterFallback(StandardColumnWriterState<SRC, TGT, OP> &state) {
		if (!bloom_filter_fallback || SkipBloomFilterFallback(state)) {
			return;
		}
		D_ASSERT(state.fallback_filter_bytes_remaining);
		const auto entries =
		    NumericCast<idx_t>(state.row_group.num_rows) * OP::template BloomFilterEntriesPerValue<SRC, TGT>();
		const auto size = ParquetBloomFilter::EstimateSize(entries, writer.BloomFilterFalsePositiveRatio());
		if (!size.IsValid()) {
			return;
		}
		const auto charge = size.GetIndex() + size.GetIndex() / 2;
		auto &remaining = *state.fallback_filter_bytes_remaining;
		if (charge > remaining) {
			return;
		}
		remaining -= charge;
		state.fallback_filter_charge = charge;
		auto bloom_filter =
		    ParquetBloomFilter::Create(writer.GetAllocator(), entries, writer.BloomFilterFalsePositiveRatio());
		auto &filter = *bloom_filter;
		bool seedable = true;
		if (OP::template BloomFilterEntriesPerValue<SRC, TGT>() == 1) {
			state.dictionary.IterateTargetValues([&](const TGT &tgt_value) {
				seedable = seedable && OP::template CanSeedBloomFilter<SRC, TGT>(tgt_value);
				filter.FilterInsert(OP::template XXHash64<SRC, TGT>(tgt_value));
			});
		} else {
			state.dictionary.IterateValues([&](const SRC &src_value, const TGT &tgt_value) {
				seedable = seedable && OP::template CanSeedBloomFilter<SRC, TGT>(tgt_value);
				InsertBloomFilterValue(filter, src_value, tgt_value);
			});
		}
		state.dictionary.Reset();
		if (seedable) {
			state.bloom_filter = std::move(bloom_filter);
		} else {
			remaining += charge;
			state.fallback_filter_charge = 0;
		}
	}

	template <class INPUT>
	void AnalyzeInput(StandardColumnWriterState<SRC, TGT, OP> &state, ColumnWriterState *parent, INPUT input,
	                  idx_t count) {
		idx_t vector_index = 0;

		const bool check_parent_empty = parent && !parent->is_empty.empty();
		const idx_t parent_index = state.definition_levels.size();
		D_ASSERT(!check_parent_empty || parent_index < parent->is_empty.size());

		const idx_t vcount =
		    check_parent_empty ? parent->definition_levels.size() - state.definition_levels.size() : count;

		// Sortedness tracking needs the values in row order, so it keeps the per-row path
		const bool track_sortedness = TracksSortedness(state);

		if (!check_parent_empty && input.CannotHaveNull()) {
			// Fast path
			for (idx_t i = 0; track_sortedness && i < vcount && state.sortedness.IsSorted(); i++) {
				state.sortedness.Update(input.Value(i));
			}
			for (; vector_index < vcount; vector_index++) {
				AnalyzeValue(state, input.Value(vector_index));
			}
		} else {
			for (idx_t i = 0; i < vcount; i++) {
				if (check_parent_empty && parent->is_empty[parent_index + i]) {
					continue;
				}
				if (input.RowIsValid(vector_index)) {
					if (track_sortedness) {
						state.sortedness.Update(input.Value(vector_index));
					}
					AnalyzeValue(state, input.Value(vector_index));
				}
				vector_index++;
			}
		}
		if (track_sortedness) {
			state.sortedness.Persist();
		}
	}

	template <class INPUT>
	void WriteInput(WriteStream &temp_writer, ColumnWriterStatistics *stats, ColumnWriterPageState *page_state_p,
	                INPUT input, idx_t chunk_start, idx_t chunk_end) {
		if (input.CannotHaveNull()) {
			WriteVectorInternal<true>(temp_writer, stats, page_state_p, input, chunk_start, chunk_end);
		} else {
			WriteVectorInternal<false>(temp_writer, stats, page_state_p, input, chunk_start, chunk_end);
		}
	}

	//! Write the dictionary index of every valid row, resolving each index through the provided resolver
	template <bool ALL_VALID, class INPUT, class RESOLVE>
	void WriteDictionaryRows(WriteStream &temp_writer, ColumnWriterStatistics *stats,
	                         StandardWriterPageState<SRC, TGT, OP> &page_state, INPUT input, idx_t r, idx_t chunk_end,
	                         RESOLVE resolve) {
		// the page index needs the bounds of every page, which the dictionary cannot provide
		const bool stats_per_occurrence = STATS_PER_OCCURRENCE || writer.WritePageIndex();
		for (; r < chunk_end; r++) {
			if (!ALL_VALID && !input.RowIsValid(r)) {
				continue;
			}
			const auto &src_value = input.Value(r);
			if (stats_per_occurrence) {
				OP::template HandleStats<SRC, TGT>(stats, OP::template Operation<SRC, TGT>(src_value));
			}
			page_state.dict_encoder.WriteValue(temp_writer, resolve(r, src_value));
		}
	}

	template <bool ALL_VALID, class INPUT>
	void WriteDictionaryIndexes(WriteStream &temp_writer, ColumnWriterStatistics *stats,
	                            StandardWriterPageState<SRC, TGT, OP> &page_state, INPUT input, idx_t r,
	                            idx_t chunk_end) {
		WriteDictionaryRows<ALL_VALID>(
		    temp_writer, stats, page_state, input, r, chunk_end,
		    [&](idx_t, const SRC &src_value) { return page_state.dictionary.GetIndex(src_value); });
	}

	template <bool ALL_VALID, class INPUT>
	void WriteVectorInternal(WriteStream &temp_writer, ColumnWriterStatistics *stats,
	                         ColumnWriterPageState *page_state_p, INPUT input, idx_t chunk_start, idx_t chunk_end) {
		auto &page_state = page_state_p->Cast<StandardWriterPageState<SRC, TGT, OP>>();

		switch (page_state.encoding) {
		case duckdb_parquet::Encoding::PLAIN_DICTIONARY:
			// PLAIN_DICTIONARY can be treated the same as RLE_DICTIONARY
		case duckdb_parquet::Encoding::RLE_DICTIONARY: {
			idx_t r = chunk_start;
			if (!page_state.dict_written_value) {
				// find first non-null value
				for (; r < chunk_end; r++) {
					if (!input.RowIsValid(r)) {
						continue;
					}
					// write the bit-width as a one-byte entry and initialize writer
					temp_writer.Write<uint8_t>(page_state.dict_bit_width);
					page_state.dict_encoder.BeginWrite();
					page_state.dict_written_value = true;
					break;
				}
			}

			WriteDictionaryIndexes<ALL_VALID>(temp_writer, stats, page_state, input, r, chunk_end);
			break;
		}
		case duckdb_parquet::Encoding::DELTA_BINARY_PACKED: {
			idx_t r = chunk_start;
			if (!page_state.dbp_initialized) {
				// find first non-null value
				for (; r < chunk_end; r++) {
					if (!input.RowIsValid(r)) {
						continue;
					}
					const TGT target_value = OP::template Operation<SRC, TGT>(input.Value(r));
					OP::template HandleStats<SRC, TGT>(stats, target_value);
					page_state.dbp_encoder.BeginWrite(temp_writer, target_value);
					page_state.dbp_initialized = true;
					r++; // skip over
					break;
				}
			}

			for (; r < chunk_end; r++) {
				if (!ALL_VALID && !input.RowIsValid(r)) {
					continue;
				}
				const TGT target_value = OP::template Operation<SRC, TGT>(input.Value(r));
				OP::template HandleStats<SRC, TGT>(stats, target_value);
				page_state.dbp_encoder.WriteValue(temp_writer, target_value);
			}
			break;
		}
		case duckdb_parquet::Encoding::DELTA_LENGTH_BYTE_ARRAY: {
			idx_t r = chunk_start;
			if (!page_state.dlba_initialized) {
				// find first non-null value
				for (; r < chunk_end; r++) {
					if (!input.RowIsValid(r)) {
						continue;
					}
					const TGT target_value = OP::template Operation<SRC, TGT>(input.Value(r));
					OP::template HandleStats<SRC, TGT>(stats, target_value);
					page_state.dlba_encoder.BeginWrite(writer.GetAllocator(), temp_writer, target_value);
					page_state.dlba_initialized = true;
					r++; // skip over
					break;
				}
			}

			for (; r < chunk_end; r++) {
				if (!ALL_VALID && !input.RowIsValid(r)) {
					continue;
				}
				const TGT target_value = OP::template Operation<SRC, TGT>(input.Value(r));
				OP::template HandleStats<SRC, TGT>(stats, target_value);
				page_state.dlba_encoder.WriteValue(temp_writer, target_value);
			}
			break;
		}
		case duckdb_parquet::Encoding::BYTE_STREAM_SPLIT: {
			if (!page_state.bss_initialized) {
				page_state.bss_encoder.BeginWrite(writer.GetAllocator());
				page_state.bss_initialized = true;
			}
			for (idx_t r = chunk_start; r < chunk_end; r++) {
				if (!ALL_VALID && !input.RowIsValid(r)) {
					continue;
				}
				const TGT target_value = OP::template Operation<SRC, TGT>(input.Value(r));
				OP::template HandleStats<SRC, TGT>(stats, target_value);
				page_state.bss_encoder.WriteValue(target_value);
			}
			break;
		}
		case duckdb_parquet::Encoding::PLAIN: {
			D_ASSERT(page_state.encoding == duckdb_parquet::Encoding::PLAIN);
			TemplatedWritePlain<SRC, TGT, OP, ALL_VALID>(input, stats, chunk_start, chunk_end, temp_writer);
			break;
		}
		default:
			throw InternalException("Unknown encoding");
		}
	}
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
