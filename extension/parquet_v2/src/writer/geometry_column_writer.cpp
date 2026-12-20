#include "writer/geometry_column_writer.hpp"
#include "writer/parquet_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

//===--------------------------------------------------------------------===//
// GeometryStatsAccumulator
//===--------------------------------------------------------------------===//
static vector<cxx::LogicalType> GeometryInputTypes(const LogicalType &type) {
	vector<cxx::LogicalType> types;
	types.push_back(type.Get().Copy());
	return types;
}

GeometryStatsAccumulator::GeometryStatsAccumulator(Factory &factory, const LogicalType &type)
    : executor(cxx::ExpressionExecutor::Create(factory, "geometry_stats(g)", {"g"}, GeometryInputTypes(type))),
      buffer(factory, GeometryInputTypes(type)) {
}

void GeometryStatsAccumulator::Append(const string_t &value) {
	auto vector = buffer.GetVector(0);
	if (buffered == 0) {
		vector.SetSize(buffer.GetCapacity());
	}
	vector.AssignStringUnsafe(buffered, string_view(value.GetData(), value.GetSize()));
	buffered++;
	if (buffered == buffer.GetCapacity()) {
		Flush();
	}
}

void GeometryStatsAccumulator::Flush() {
	if (buffered == 0) {
		return;
	}
	buffer.GetVector(0).SetSize(buffered);
	executor.Update(buffer);
	buffer.Clear();
	buffered = 0;
}

cxx::Value GeometryStatsAccumulator::Finish(Factory &factory) {
	Flush();
	vector<cxx::LogicalType> result_types;
	result_types.push_back(executor.GetReturnType());
	cxx::DataChunk result_chunk(factory, result_types);
	auto result = result_chunk.GetVector(0);
	executor.Finalize(result);
	return result.GetValue(0);
}

//===--------------------------------------------------------------------===//
// GeometryColumnWriter
//===--------------------------------------------------------------------===//
GeometryColumnWriter::GeometryColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema,
                                           vector<string> schema_path_p)
    : StandardColumnWriter<string_t, string_t, ParquetGeometryOperator>(writer, std::move(column_schema),
                                                                        std::move(schema_path_p)) {
}

void GeometryColumnWriter::Prepare(ColumnWriterState &state_p, ColumnWriterState *parent, const ColumnInput &input,
                                   bool vector_can_span_multiple_pages) {
	StandardColumnWriter::Prepare(state_p, parent, input, vector_can_span_multiple_pages);
	auto &state = state_p.Cast<PrimitiveColumnWriterState>();
	if (!state.chunk_state) {
		state.chunk_state = make_uniq<GeometryStatsAccumulator>(writer.GetFactory(), Type());
	}
	auto &accumulator = state.chunk_state->Cast<GeometryStatsAccumulator>();
	for (idx_t i = 0; i < input.count; i++) {
		if (input.RowIsValid(i)) {
			accumulator.Append(input.Value<string_t>(i));
		}
	}
}

void GeometryColumnWriter::FlushDictionary(PrimitiveColumnWriterState &state_p, ColumnWriterStatistics *stats) {
	if (!writer.WritePageIndex()) {
		// as the C++ writer, the statistics of a dictionary-encoded chunk are those of its dictionary entries, in the
		// order of the dictionary, which decides where a GEOGRAPHY extent wraps
		auto &state = state_p.Cast<StandardColumnWriterState<string_t, string_t, ParquetGeometryOperator>>();
		auto accumulator = make_uniq<GeometryStatsAccumulator>(writer.GetFactory(), Type());
		state.dictionary.IterateValues([&](const string_t &value, const string_t &) { accumulator->Append(value); });
		accumulator->Flush();
		state.chunk_state = std::move(accumulator);
	}
	StandardColumnWriter::FlushDictionary(state_p, stats);
}

void GeometryColumnWriter::FinalizeWrite(ColumnWriterState &state_p) {
	auto &state = state_p.Cast<PrimitiveColumnWriterState>();
	if (state.chunk_state) {
		// runs while the writer flushes the row group, under its lock
		auto stats = state.chunk_state->Cast<GeometryStatsAccumulator>().Finish(writer.GetFactory());
		state.chunk_state.reset();
		if (!stats.IsNull()) {
			auto &column_chunk = state.row_group.columns[state.col_idx];
			writer.AddGeometryStats(state.col_idx, column_schema.name, Type(), stats, column_chunk);
		}
	}
	StandardColumnWriter::FinalizeWrite(state_p);
}

idx_t GeometryColumnWriter::FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) {
	auto schema_idx = schemas.size();
	auto result = StandardColumnWriter::FinalizeSchema(schemas);
	// GeoParquet V1 files keep the geometries as plain BLOBs, which the "geo" metadata describes
	if (writer.GetGeoParquetVersion() == GeoParquetVersion::V1) {
		return result;
	}
	auto &schema_element = schemas[schema_idx];
	schema_element.__isset.logicalType = true;
	auto &type = Type().Get();
	// the coordinate system as the type defines it; the C++ writer converts it to PROJJSON where it can
	std::optional<string> crs;
	if (type.GetParamCount() > 0) {
		auto param = type.GetParam(0);
		if (!param.GetValue().IsNull()) {
			crs = string(static_cast<string_view>(param.GetValue().Get<varchar_t>()));
		}
	}
	if (type.GetTypeId() == LogicalTypeId::GEOGRAPHY) {
		schema_element.logicalType.__isset.GEOGRAPHY = true;
		// GEOGRAPHY has spherical edges
		schema_element.logicalType.GEOGRAPHY.__set_algorithm(duckdb_parquet::EdgeInterpolationAlgorithm::SPHERICAL);
		if (crs) {
			schema_element.logicalType.GEOGRAPHY.__set_crs(*crs);
		}
	} else {
		schema_element.logicalType.__isset.GEOMETRY = true;
		if (crs) {
			schema_element.logicalType.GEOMETRY.__set_crs(*crs);
		}
	}
	return result;
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
