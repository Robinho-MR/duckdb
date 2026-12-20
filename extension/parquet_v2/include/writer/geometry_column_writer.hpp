//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/geometry_column_writer.hpp
//
// Writes a GEOMETRY or GEOGRAPHY column as WKB, with the geospatial statistics of each column chunk that the
// geometry_stats aggregate computes.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/templated_column_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

//! The bytes are the WKB of the geometries; the statistics are those of geometry_stats, not min/max
struct ParquetGeometryOperator : public ParquetBaseStringOperator {
	template <class SRC, class TGT>
	static unique_ptr<ColumnWriterStatistics> InitializeStats() {
		return make_uniq<ColumnWriterStatistics>();
	}

	template <class SRC, class TGT>
	static void HandleStats(ColumnWriterStatistics *stats, TGT target_value) {
	}
};

//! Runs geometry_stats over the values of a column chunk
class GeometryStatsAccumulator : public ColumnChunkState {
public:
	GeometryStatsAccumulator(Factory &factory, const LogicalType &type);

	void Append(const string_t &value);
	//! Feeds the buffered values to geometry_stats, after which they need not stay alive
	void Flush();
	//! The geometry_stats struct of the values, NULL when there are none
	cxx::Value Finish(Factory &factory);

private:
	cxx::ExpressionExecutor executor;
	cxx::DataChunk buffer;
	idx_t buffered = 0;
};

class GeometryColumnWriter : public StandardColumnWriter<string_t, string_t, ParquetGeometryOperator> {
public:
	GeometryColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<string> schema_path_p);
	~GeometryColumnWriter() override = default;

public:
	void Prepare(ColumnWriterState &state, ColumnWriterState *parent, const ColumnInput &input,
	             bool vector_can_span_multiple_pages) override;
	void FinalizeWrite(ColumnWriterState &state) override;
	idx_t FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) override;
	void FlushDictionary(PrimitiveColumnWriterState &state, ColumnWriterStatistics *stats) override;
	//! As the C++ writer: a GEOMETRY column gets no fallback Bloom filter when its dictionary is abandoned
	bool SupportsBloomFilterFallback() const override {
		return Type().id() != LogicalTypeId::GEOMETRY &&
		       StandardColumnWriter<string_t, string_t, ParquetGeometryOperator>::SupportsBloomFilterFallback();
	}
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
