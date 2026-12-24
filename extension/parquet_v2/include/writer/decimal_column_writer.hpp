//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/decimal_column_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/primitive_column_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

struct ParquetDecimalUtils {
	//! The byte length of a wide decimal (width > 38) of the given width
	static idx_t WideDecimalByteLength(uint32_t width);
	//! Writes a BIGNUM as a big-endian two's complement value of byte_length bytes
	static void WriteWideDecimal(const cxx::bignum_t &value, idx_t byte_length, data_ptr_t result);
};

class FixedDecimalColumnWriter : public PrimitiveColumnWriter {
public:
	FixedDecimalColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<string> schema_path_p);
	~FixedDecimalColumnWriter() override = default;

public:
	unique_ptr<ColumnWriterStatistics> InitializeStatsState() override;

	void WriteVector(WriteStream &temp_writer, ColumnWriterStatistics *stats_p, ColumnWriterPageState *page_state,
	                 const ColumnInput &input, idx_t chunk_start, idx_t chunk_end) override;

	idx_t GetRowSize(const ColumnInput &input, const idx_t index,
	                 const PrimitiveColumnWriterState &state) const override;
};

//! Writes wide decimals (width > 38, stored as BIGNUM blobs) as fixed-length big-endian two's complement values
class WideDecimalColumnWriter : public PrimitiveColumnWriter {
public:
	WideDecimalColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<string> schema_path_p);
	~WideDecimalColumnWriter() override = default;

	//! The byte length of every value, derived from the width of the decimal
	idx_t byte_length;

public:
	unique_ptr<ColumnWriterStatistics> InitializeStatsState() override;
	void WriteVector(WriteStream &temp_writer, ColumnWriterStatistics *stats_p, ColumnWriterPageState *page_state,
	                 const ColumnInput &input, idx_t chunk_start, idx_t chunk_end) override;
	idx_t GetRowSize(const ColumnInput &input, const idx_t index,
	                 const PrimitiveColumnWriterState &state) const override;
	bool HasConstantRowSize() const override {
		return false;
	}
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
