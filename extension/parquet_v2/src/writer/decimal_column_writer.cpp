#include "writer/decimal_column_writer.hpp"

#include "writer/parquet_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

idx_t ParquetDecimalUtils::WideDecimalByteLength(uint32_t width) {
	// a decimal of "width" digits needs log2(10^width) bits plus a sign bit
	const auto required_bytes =
	    static_cast<idx_t>(std::ceil((static_cast<double>(width) * 3.3219280948873626 + 1) / 8.0));
	// The length is rounded up to a multiple of 8 bytes, which the Parquet format allows (the length only has to be
	// large enough for the precision). DuckDB 1.x reads a decimal of more than 38 digits as a DOUBLE with a decoder
	// that misreads the trailing partial 8-byte chunk of any other length, without an error
	return (required_bytes + 7) / 8 * 8;
}

void ParquetDecimalUtils::WriteWideDecimal(const cxx::bignum_t &value, idx_t byte_length, data_ptr_t result) {
	auto decoded = value.Decode();
	auto &magnitude = decoded.magnitude;
	if (magnitude.size() > byte_length) {
		throw InternalException("Wide decimal of %llu bytes does not fit in %llu bytes", magnitude.size(),
		                        byte_length);
	}
	// the magnitude, big-endian and padded with zeroes in front
	std::memset(result, 0, byte_length);
	std::memcpy(result + byte_length - magnitude.size(), magnitude.data(), magnitude.size());
	if (!decoded.is_negative) {
		return;
	}
	// two's complement: invert and add one
	bool carry = true;
	for (idx_t i = byte_length; i > 0; i--) {
		auto byte = static_cast<uint8_t>(~result[i - 1]);
		if (carry) {
			byte++;
			carry = byte == 0;
		}
		result[i - 1] = byte;
	}
}

//! A HUGEINT as 16 big-endian bytes, which is its two's complement
static void WriteParquetDecimal(const hugeint_t &input, data_ptr_t result) {
	const auto high_bytes = static_cast<uint64_t>(input.upper);
	const auto low_bytes = input.lower;
	for (idx_t i = 0; i < sizeof(uint64_t); i++) {
		auto shift_count = (sizeof(uint64_t) - i - 1) * 8;
		result[i] = (high_bytes >> shift_count) & 0xFF;
	}
	for (idx_t i = 0; i < sizeof(uint64_t); i++) {
		auto shift_count = (sizeof(uint64_t) - i - 1) * 8;
		result[sizeof(uint64_t) + i] = (low_bytes >> shift_count) & 0xFF;
	}
}

class FixedDecimalStatistics : public ColumnWriterStatistics {
public:
	bool has_stats = false;
	hugeint_t min {};
	hugeint_t max {};

public:
	string GetStats(const hugeint_t &input) {
		data_t buffer[16];
		WriteParquetDecimal(input, buffer);
		return string(const_char_ptr_cast(buffer), 16);
	}

	bool HasStats() override {
		return has_stats;
	}

	void Update(const hugeint_t &val) {
		if (!has_stats) {
			min = val;
			max = val;
			has_stats = true;
			return;
		}
		if (val < min) {
			min = val;
		}
		if (val > max) {
			max = val;
		}
	}

	string GetMin() override {
		return GetMinValue();
	}
	string GetMax() override {
		return GetMaxValue();
	}
	string GetMinValue() override {
		return HasStats() ? GetStats(min) : string();
	}
	string GetMaxValue() override {
		return HasStats() ? GetStats(max) : string();
	}

	void Merge(const ColumnWriterStatistics &other_p) override {
		auto &other = other_p.Cast<FixedDecimalStatistics>();
		if (!other.has_stats) {
			return;
		}
		Update(other.min);
		Update(other.max);
	}
	int CompareMin(const ColumnWriterStatistics &other_p) const override {
		auto &other = other_p.Cast<FixedDecimalStatistics>();
		return min < other.min ? -1 : (min > other.min ? 1 : 0);
	}
	int CompareMax(const ColumnWriterStatistics &other_p) const override {
		auto &other = other_p.Cast<FixedDecimalStatistics>();
		return max < other.max ? -1 : (max > other.max ? 1 : 0);
	}
};

FixedDecimalColumnWriter::FixedDecimalColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema,
                                                   vector<string> schema_path_p)
    : PrimitiveColumnWriter(writer, std::move(column_schema), std::move(schema_path_p)) {
}

unique_ptr<ColumnWriterStatistics> FixedDecimalColumnWriter::InitializeStatsState() {
	return make_uniq<FixedDecimalStatistics>();
}

void FixedDecimalColumnWriter::WriteVector(WriteStream &temp_writer, ColumnWriterStatistics *stats_p,
                                           ColumnWriterPageState *page_state, const ColumnInput &input,
                                           idx_t chunk_start, idx_t chunk_end) {
	auto &stats = stats_p->Cast<FixedDecimalStatistics>();
	data_t temp_buffer[16];
	for (idx_t r = chunk_start; r < chunk_end; r++) {
		if (input.RowIsValid(r)) {
			const auto &value = input.Value<hugeint_t>(r);
			stats.Update(value);
			WriteParquetDecimal(value, temp_buffer);
			temp_writer.WriteData(temp_buffer, 16);
		}
	}
}

idx_t FixedDecimalColumnWriter::GetRowSize(const ColumnInput &input, const idx_t index,
                                           const PrimitiveColumnWriterState &state) const {
	return sizeof(hugeint_t);
}

//===--------------------------------------------------------------------===//
// Wide decimals
//===--------------------------------------------------------------------===//
//! The BIGNUM encoding orders like the numeric value, so min/max can be tracked on the blobs themselves
class WideDecimalStatistics : public ColumnWriterStatistics {
public:
	explicit WideDecimalStatistics(idx_t byte_length) : byte_length(byte_length) {
	}

	idx_t byte_length;
	bool has_stats = false;
	string min;
	string max;

public:
	string GetStats(const string &blob) {
		string result(byte_length, '\0');
		const cxx::bignum_t value(blob.data(), static_cast<uint32_t>(blob.size()));
		ParquetDecimalUtils::WriteWideDecimal(value, byte_length, data_ptr_cast(&result[0]));
		return result;
	}
	bool HasStats() override {
		return has_stats;
	}
	void Update(const string_t &val) {
		if (!has_stats) {
			min = val.GetString();
			max = val.GetString();
			has_stats = true;
			return;
		}
		if (val < string_t(min)) {
			min = val.GetString();
		}
		if (val > string_t(max)) {
			max = val.GetString();
		}
	}
	string GetMin() override {
		return GetMinValue();
	}
	string GetMax() override {
		return GetMaxValue();
	}
	string GetMinValue() override {
		return HasStats() ? GetStats(min) : string();
	}
	string GetMaxValue() override {
		return HasStats() ? GetStats(max) : string();
	}
};

WideDecimalColumnWriter::WideDecimalColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema,
                                                 vector<string> schema_path_p)
    : PrimitiveColumnWriter(writer, std::move(column_schema), std::move(schema_path_p)),
      byte_length(ParquetDecimalUtils::WideDecimalByteLength(Schema().type.Get().GetDecimalWidth())) {
}

unique_ptr<ColumnWriterStatistics> WideDecimalColumnWriter::InitializeStatsState() {
	return make_uniq<WideDecimalStatistics>(byte_length);
}

void WideDecimalColumnWriter::WriteVector(WriteStream &temp_writer, ColumnWriterStatistics *stats_p,
                                          ColumnWriterPageState *page_state, const ColumnInput &input,
                                          idx_t chunk_start, idx_t chunk_end) {
	auto &stats = stats_p->Cast<WideDecimalStatistics>();
	vector<data_t> temp_buffer(byte_length);
	for (idx_t r = chunk_start; r < chunk_end; r++) {
		if (input.RowIsValid(r)) {
			const auto &value = input.Value<string_t>(r);
			stats.Update(value);
			const cxx::bignum_t bignum(value.GetData(), static_cast<uint32_t>(value.GetSize()));
			ParquetDecimalUtils::WriteWideDecimal(bignum, byte_length, temp_buffer.data());
			temp_writer.WriteData(temp_buffer.data(), byte_length);
		}
	}
}

idx_t WideDecimalColumnWriter::GetRowSize(const ColumnInput &input, const idx_t index,
                                          const PrimitiveColumnWriterState &state) const {
	return byte_length;
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
