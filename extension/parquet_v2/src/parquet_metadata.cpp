#include "parquet_metadata.hpp"

#include "parquet_statistics.hpp"

#include <sstream>

namespace duckdb {
namespace parquet_v2 {

using cxx::TableFunction;
using OptionalValue = std::optional<Value>;
using Row = vector<OptionalValue>;

//===--------------------------------------------------------------------===//
// Column schemas
//===--------------------------------------------------------------------===//
struct ColumnSchema {
	string name;
	LogicalType type;
};
using ColumnSchemas = vector<ColumnSchema>;

static LogicalType StructOf(Factory &factory, const ColumnSchemas &columns) {
	vector<std::pair<string, const LogicalType *>> children;
	for (auto &column : columns) {
		children.emplace_back(column.name, &column.type);
	}
	return Types::Struct(factory, children);
}

static LogicalType Varchar(Factory &factory) {
	return factory.CreateType(LogicalTypeId::VARCHAR);
}

static ColumnSchemas RowGroupSchema(Factory &factory) {
	auto t = [&](LogicalTypeId id) {
		return factory.CreateType(id);
	};
	auto dbl = t(LogicalTypeId::DOUBLE);
	auto varchar = t(LogicalTypeId::VARCHAR);
	auto integer = t(LogicalTypeId::INTEGER);
	auto blob = t(LogicalTypeId::BLOB);
	ColumnSchemas result;
	auto add = [&](const char *name, LogicalType type) {
		result.push_back(ColumnSchema {name, std::move(type)});
	};
	add("file_name", t(LogicalTypeId::VARCHAR));
	add("row_group_id", t(LogicalTypeId::BIGINT));
	add("row_group_num_rows", t(LogicalTypeId::BIGINT));
	add("row_group_num_columns", t(LogicalTypeId::BIGINT));
	add("row_group_bytes", t(LogicalTypeId::BIGINT));
	add("column_id", t(LogicalTypeId::BIGINT));
	add("file_offset", t(LogicalTypeId::BIGINT));
	add("num_values", t(LogicalTypeId::BIGINT));
	add("path_in_schema", t(LogicalTypeId::VARCHAR));
	add("type", t(LogicalTypeId::VARCHAR));
	add("stats_min", t(LogicalTypeId::VARCHAR));
	add("stats_max", t(LogicalTypeId::VARCHAR));
	add("stats_null_count", t(LogicalTypeId::BIGINT));
	add("stats_distinct_count", t(LogicalTypeId::BIGINT));
	add("stats_min_value", t(LogicalTypeId::VARCHAR));
	add("stats_max_value", t(LogicalTypeId::VARCHAR));
	add("compression", t(LogicalTypeId::VARCHAR));
	add("encodings", t(LogicalTypeId::VARCHAR));
	add("index_page_offset", t(LogicalTypeId::BIGINT));
	add("dictionary_page_offset", t(LogicalTypeId::BIGINT));
	add("data_page_offset", t(LogicalTypeId::BIGINT));
	add("total_compressed_size", t(LogicalTypeId::BIGINT));
	add("total_uncompressed_size", t(LogicalTypeId::BIGINT));
	add("key_value_metadata", Types::Map(factory, blob, blob));
	add("bloom_filter_offset", t(LogicalTypeId::BIGINT));
	add("bloom_filter_length", t(LogicalTypeId::BIGINT));
	add("min_is_exact", t(LogicalTypeId::BOOLEAN));
	add("max_is_exact", t(LogicalTypeId::BOOLEAN));
	add("row_group_compressed_bytes", t(LogicalTypeId::BIGINT));
	add("geo_bbox", Types::Struct(factory, {{"xmin", &dbl},
	                                        {"xmax", &dbl},
	                                        {"ymin", &dbl},
	                                        {"ymax", &dbl},
	                                        {"zmin", &dbl},
	                                        {"zmax", &dbl},
	                                        {"mmin", &dbl},
	                                        {"mmax", &dbl}}));
	add("geo_types", Types::List(factory, varchar));
	add("encoding_stats",
	    Types::List(factory,
	                Types::Struct(factory, {{"page_type", &varchar}, {"encoding", &varchar}, {"count", &integer}})));
	add("stats_nan_count", t(LogicalTypeId::BIGINT));
	add("column_index_offset", t(LogicalTypeId::BIGINT));
	add("column_index_length", t(LogicalTypeId::BIGINT));
	add("offset_index_offset", t(LogicalTypeId::BIGINT));
	add("offset_index_length", t(LogicalTypeId::BIGINT));
	return result;
}

static ColumnSchemas SchemaSchema(Factory &factory) {
	auto t = [&](LogicalTypeId id) {
		return factory.CreateType(id);
	};
	ColumnSchemas result;
	auto add = [&](const char *name, LogicalTypeId id) {
		result.push_back(ColumnSchema {name, t(id)});
	};
	add("file_name", LogicalTypeId::VARCHAR);
	add("name", LogicalTypeId::VARCHAR);
	add("type", LogicalTypeId::VARCHAR);
	add("type_length", LogicalTypeId::VARCHAR);
	add("repetition_type", LogicalTypeId::VARCHAR);
	add("num_children", LogicalTypeId::BIGINT);
	add("converted_type", LogicalTypeId::VARCHAR);
	add("scale", LogicalTypeId::BIGINT);
	add("precision", LogicalTypeId::BIGINT);
	add("field_id", LogicalTypeId::BIGINT);
	add("logical_type", LogicalTypeId::VARCHAR);
	add("duckdb_type", LogicalTypeId::VARCHAR);
	add("column_id", LogicalTypeId::BIGINT);
	return result;
}

static ColumnSchemas KeyValueSchema(Factory &factory) {
	ColumnSchemas result;
	result.push_back(ColumnSchema {"file_name", factory.CreateType(LogicalTypeId::VARCHAR)});
	result.push_back(ColumnSchema {"key", factory.CreateType(LogicalTypeId::BLOB)});
	result.push_back(ColumnSchema {"value", factory.CreateType(LogicalTypeId::BLOB)});
	return result;
}

static ColumnSchemas FileMetadataSchema(Factory &factory) {
	auto t = [&](LogicalTypeId id) {
		return factory.CreateType(id);
	};
	ColumnSchemas result;
	auto add = [&](const char *name, LogicalType type) {
		result.push_back(ColumnSchema {name, std::move(type)});
	};
	add("file_name", t(LogicalTypeId::VARCHAR));
	add("created_by", t(LogicalTypeId::VARCHAR));
	add("num_rows", t(LogicalTypeId::BIGINT));
	add("num_row_groups", t(LogicalTypeId::BIGINT));
	add("format_version", t(LogicalTypeId::BIGINT));
	add("encryption_algorithm", t(LogicalTypeId::VARCHAR));
	add("footer_signing_key_metadata", t(LogicalTypeId::VARCHAR));
	add("file_size_bytes", t(LogicalTypeId::UBIGINT));
	add("footer_size", t(LogicalTypeId::UBIGINT));
	add("column_orders", Types::List(factory, t(LogicalTypeId::VARCHAR)));
	return result;
}

static ColumnSchemas BloomProbeSchema(Factory &factory) {
	ColumnSchemas result;
	result.push_back(ColumnSchema {"file_name", factory.CreateType(LogicalTypeId::VARCHAR)});
	result.push_back(ColumnSchema {"row_group_id", factory.CreateType(LogicalTypeId::BIGINT)});
	result.push_back(ColumnSchema {"bloom_filter_excludes", factory.CreateType(LogicalTypeId::BOOLEAN)});
	return result;
}

static ColumnSchemas PageIndexSchema(Factory &factory) {
	ColumnSchemas result;
	auto add = [&](const char *name, LogicalTypeId id) {
		result.push_back(ColumnSchema {name, factory.CreateType(id)});
	};
	add("file_name", LogicalTypeId::VARCHAR);
	add("row_group_id", LogicalTypeId::BIGINT);
	add("column_id", LogicalTypeId::BIGINT);
	add("path_in_schema", LogicalTypeId::VARCHAR);
	add("page_id", LogicalTypeId::BIGINT);
	add("page_offset", LogicalTypeId::BIGINT);
	add("compressed_page_size", LogicalTypeId::BIGINT);
	add("first_row_index", LogicalTypeId::BIGINT);
	add("num_rows", LogicalTypeId::BIGINT);
	add("null_page", LogicalTypeId::BOOLEAN);
	add("min_value", LogicalTypeId::VARCHAR);
	add("max_value", LogicalTypeId::VARCHAR);
	add("null_count", LogicalTypeId::BIGINT);
	add("boundary_order", LogicalTypeId::VARCHAR);
	return result;
}

static ColumnSchemas FullMetadataSchema(Factory &factory) {
	ColumnSchemas result;
	auto add = [&](const char *name, const ColumnSchemas &children) {
		result.push_back(ColumnSchema {name, Types::List(factory, StructOf(factory, children))});
	};
	add("parquet_file_metadata", FileMetadataSchema(factory));
	add("parquet_metadata", RowGroupSchema(factory));
	add("parquet_schema", SchemaSchema(factory));
	add("parquet_kv_metadata", KeyValueSchema(factory));
	return result;
}

static ColumnSchemas GetSchema(Factory &factory, MetadataFunctionType type) {
	switch (type) {
	case MetadataFunctionType::META_DATA:
		return RowGroupSchema(factory);
	case MetadataFunctionType::SCHEMA:
		return SchemaSchema(factory);
	case MetadataFunctionType::KEY_VALUE_META_DATA:
		return KeyValueSchema(factory);
	case MetadataFunctionType::FILE_META_DATA:
		return FileMetadataSchema(factory);
	case MetadataFunctionType::BLOOM_PROBE:
		return BloomProbeSchema(factory);
	case MetadataFunctionType::FULL_METADATA:
		return FullMetadataSchema(factory);
	case MetadataFunctionType::PAGE_INDEX:
		return PageIndexSchema(factory);
	default:
		throw cxx::InternalException("Unsupported ParquetMetadataOperatorType");
	}
}

//===--------------------------------------------------------------------===//
// Values
//===--------------------------------------------------------------------===//
template <class T>
static string ConvertParquetElementToString(const T &entry) {
	std::stringstream ss;
	ss << entry;
	return ss.str();
}

template <class T>
static string PrintParquetElementToString(const T &entry) {
	std::stringstream ss;
	entry.printTo(ss);
	return ss.str();
}

static Value Text(Factory &factory, const string &value) {
	return Value::Create(factory, varchar_t(value));
}

//! Text of the file that is not valid UTF-8 is shown with its bytes escaped, like the string statistics
static Value ParquetStringValue(Factory &factory, const string &value) {
	if (!StringIsValidUTF8(value)) {
		return Text(factory, BlobToString(value));
	}
	return Text(factory, value);
}

template <class T>
static OptionalValue ParquetElementString(Factory &factory, const T &value, bool is_set) {
	if (!is_set) {
		return std::nullopt;
	}
	return ParquetStringValue(factory, ConvertParquetElementToString(value));
}

static OptionalValue ParquetElementStringVal(Factory &factory, const string &value, bool is_set) {
	if (!is_set) {
		return std::nullopt;
	}
	return ParquetStringValue(factory, value);
}

static OptionalValue ParquetElementInteger(Factory &factory, int32_t value, bool is_set) {
	if (!is_set) {
		return std::nullopt;
	}
	return Value::Create(factory, value);
}

static OptionalValue ParquetElementBigint(Factory &factory, int64_t value, bool is_set) {
	if (!is_set) {
		return std::nullopt;
	}
	return Value::Create(factory, value);
}

static OptionalValue ParquetElementBoolean(Factory &factory, bool value, bool is_set) {
	if (!is_set) {
		return std::nullopt;
	}
	return Value::Create(factory, value);
}

static Value Bigint(Factory &factory, int64_t value) {
	return Value::Create(factory, value);
}

static Value Blob(Factory &factory, const string &value) {
	return Value::Create(factory, blob_t(value));
}

static Value Materialize(Factory &factory, OptionalValue &value, const LogicalType &type) {
	if (!value) {
		return Value::CreateNull(factory, type);
	}
	// nested in a STRUCT, a field takes the value's own type, so give it the column's
	if (value->GetLogicalType().ToText() != type.ToText()) {
		return value->Cast(factory, type);
	}
	return std::move(*value);
}

static string JoinPathInSchema(const duckdb_parquet::ColumnMetaData &col_meta) {
	return StringUtil::Join(col_meta.path_in_schema, ", ",
	                        [](const duckdb_parquet::ParquetString &part) { return string(part); });
}

//===--------------------------------------------------------------------===//
// Processors
//===--------------------------------------------------------------------===//
class MetadataProcessor {
public:
	virtual ~MetadataProcessor() = default;
	virtual void Initialize(Factory &factory, ParquetFile &file) {
	}
	virtual idx_t TotalRowCount(ParquetFile &file) = 0;
	virtual void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) = 0;
	virtual bool ForceFlush() {
		return false;
	}
};

//! The column schemas of the leaves of the file, as the row group metadata and page index derive them
static vector<ParquetColumnSchema> LeafColumnSchemas(Factory &factory, ParquetFile &file) {
	vector<ParquetColumnSchema> result;
	auto &meta_data = file.GetFileMetadata();
	for (auto &schema_element : meta_data.schema) {
		if (schema_element.num_children > 0) {
			continue;
		}
		ParquetColumnSchema column_schema;
		column_schema.type = file.DeriveLogicalType(factory, schema_element, column_schema);
		result.push_back(std::move(column_schema));
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Row Group Meta Data
//===--------------------------------------------------------------------===//
class RowGroupMetadataProcessor : public MetadataProcessor {
public:
	void Initialize(Factory &factory, ParquetFile &file) override {
		column_schemas = LeafColumnSchemas(factory, file);
	}
	idx_t TotalRowCount(ParquetFile &file) override {
		return file.GetFileMetadata().row_groups.size() * column_schemas.size();
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override;

private:
	static Value GeoBBox(Factory &factory, const duckdb_parquet::GeospatialStatistics &stats);
	static Value GeoTypes(Factory &factory, const duckdb_parquet::GeospatialStatistics &stats);
	static Value EncodingStats(Factory &factory, const duckdb_parquet::ColumnMetaData &col_meta);

private:
	vector<ParquetColumnSchema> column_schemas;
};

Value RowGroupMetadataProcessor::GeoBBox(Factory &factory, const duckdb_parquet::GeospatialStatistics &stats) {
	auto dbl = factory.CreateType(LogicalTypeId::DOUBLE);
	if (!stats.__isset.bbox) {
		return Value::CreateNull(factory, Types::Struct(factory, {{"xmin", &dbl},
		                                                          {"xmax", &dbl},
		                                                          {"ymin", &dbl},
		                                                          {"ymax", &dbl},
		                                                          {"zmin", &dbl},
		                                                          {"zmax", &dbl},
		                                                          {"mmin", &dbl},
		                                                          {"mmax", &dbl}}));
	}
	auto &bbox = stats.bbox;
	auto opt = [&](bool is_set, double value) {
		return is_set ? Value::Create(factory, value) : Value::CreateNull(factory, dbl);
	};
	vector<std::pair<string, Value>> fields;
	fields.emplace_back("xmin", Value::Create(factory, bbox.xmin));
	fields.emplace_back("xmax", Value::Create(factory, bbox.xmax));
	fields.emplace_back("ymin", Value::Create(factory, bbox.ymin));
	fields.emplace_back("ymax", Value::Create(factory, bbox.ymax));
	fields.emplace_back("zmin", opt(bbox.__isset.zmin, bbox.zmin));
	fields.emplace_back("zmax", opt(bbox.__isset.zmax, bbox.zmax));
	fields.emplace_back("mmin", opt(bbox.__isset.mmin, bbox.mmin));
	fields.emplace_back("mmax", opt(bbox.__isset.mmax, bbox.mmax));
	return Value::CreateStruct(factory, fields);
}

Value RowGroupMetadataProcessor::GeoTypes(Factory &factory, const duckdb_parquet::GeospatialStatistics &stats) {
	auto varchar = Varchar(factory);
	if (!stats.__isset.geospatial_types) {
		return Value::CreateNull(factory, Types::List(factory, varchar));
	}
	static constexpr idx_t VERT_TYPES = 4;
	static constexpr idx_t PART_TYPES = 8;
	uint8_t sets[VERT_TYPES] = {0};
	for (auto &type : stats.geospatial_types) {
		const auto geom_type = (type % 1000);
		const auto vert_type = (type / 1000);
		if (geom_type < 1 || geom_type > 7) {
			throw cxx::InvalidInputException("Unsupported geometry type in Parquet geo metadata");
		}
		if (vert_type < 0 || vert_type > 3) {
			throw cxx::InvalidInputException("Unsupported geometry vertex type in Parquet geo metadata");
		}
		sets[vert_type] |= static_cast<uint8_t>(1 << geom_type);
	}
	static constexpr const char *GEOMETRY_NAMES[] = {
	    "unknown",    "point",           "linestring",   "polygon",
	    "multipoint", "multilinestring", "multipolygon", "geometrycollection"};
	static constexpr const char *VERTEX_SUFFIXES[] = {"", "_z", "_m", "_zm"};
	vector<Value> types;
	for (idx_t d = 0; d < VERT_TYPES; d++) {
		for (idx_t i = 0; i < PART_TYPES; i++) {
			if (sets[d] & (1 << i)) {
				types.push_back(Text(factory, string(GEOMETRY_NAMES[i]) + VERTEX_SUFFIXES[d]));
			}
		}
	}
	if (types.empty()) {
		return Value::CreateList(factory, varchar);
	}
	return Value::CreateList(factory, types);
}

Value RowGroupMetadataProcessor::EncodingStats(Factory &factory, const duckdb_parquet::ColumnMetaData &col_meta) {
	auto varchar = Varchar(factory);
	auto integer = factory.CreateType(LogicalTypeId::INTEGER);
	auto stat_type = Types::Struct(factory, {{"page_type", &varchar}, {"encoding", &varchar}, {"count", &integer}});
	if (!col_meta.__isset.encoding_stats) {
		return Value::CreateNull(factory, Types::List(factory, stat_type));
	}
	if (col_meta.encoding_stats.empty()) {
		return Value::CreateList(factory, stat_type);
	}
	vector<Value> stats;
	for (auto &entry : col_meta.encoding_stats) {
		vector<std::pair<string, Value>> fields;
		fields.emplace_back("page_type", Text(factory, ConvertParquetElementToString(entry.page_type)));
		fields.emplace_back("encoding", Text(factory, ConvertParquetElementToString(entry.encoding)));
		fields.emplace_back("count", Value::Create(factory, static_cast<int32_t>(entry.count)));
		stats.push_back(Value::CreateStruct(factory, fields));
	}
	return Value::CreateList(factory, stats);
}

void RowGroupMetadataProcessor::ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) {
	auto &meta_data = file.GetFileMetadata();
	idx_t col_idx = row_idx % column_schemas.size();
	idx_t row_group_idx = row_idx / column_schemas.size();

	auto &row_group = meta_data.row_groups[row_group_idx];
	if (row_group.columns.size() != column_schemas.size()) {
		Throw<cxx::DataCorruptionException>("Parquet row group %llu column count mismatch (expected %llu, found %llu)",
		                                    static_cast<unsigned long long>(row_group_idx),
		                                    static_cast<unsigned long long>(column_schemas.size()),
		                                    static_cast<unsigned long long>(row_group.columns.size()));
	}
	auto &column = row_group.columns[col_idx];
	auto &column_schema = column_schemas[col_idx];
	auto &col_meta = column.meta_data;
	auto &stats = col_meta.statistics;

	output.emplace_back(Text(factory, file.GetPath()));
	output.emplace_back(Bigint(factory, static_cast<int64_t>(row_group_idx)));
	output.emplace_back(Bigint(factory, row_group.num_rows));
	output.emplace_back(Bigint(factory, static_cast<int64_t>(row_group.columns.size())));
	output.emplace_back(Bigint(factory, row_group.total_byte_size));
	output.emplace_back(Bigint(factory, static_cast<int64_t>(col_idx)));
	output.emplace_back(ParquetElementBigint(factory, column.file_offset, row_group.__isset.file_offset));
	output.emplace_back(Bigint(factory, col_meta.num_values));
	output.emplace_back(ParquetStringValue(factory, JoinPathInSchema(col_meta)));
	output.emplace_back(Text(factory, ConvertParquetElementToString(col_meta.type)));
	output.emplace_back(ConvertStatsToVarchar(factory, column_schema, stats.__isset.min, stats.min));
	output.emplace_back(ConvertStatsToVarchar(factory, column_schema, stats.__isset.max, stats.max));
	output.emplace_back(ParquetElementBigint(factory, stats.null_count, stats.__isset.null_count));
	output.emplace_back(ParquetElementBigint(factory, stats.distinct_count, stats.__isset.distinct_count));
	output.emplace_back(ConvertStatsToVarchar(factory, column_schema, stats.__isset.min_value, stats.min_value));
	output.emplace_back(ConvertStatsToVarchar(factory, column_schema, stats.__isset.max_value, stats.max_value));
	output.emplace_back(Text(factory, ConvertParquetElementToString(col_meta.codec)));
	vector<string> encoding_string;
	for (auto &encoding : col_meta.encodings) {
		encoding_string.push_back(ConvertParquetElementToString(encoding));
	}
	output.emplace_back(Text(factory, StringUtil::Join(encoding_string, ", ")));
	output.emplace_back(ParquetElementBigint(factory, col_meta.index_page_offset, col_meta.__isset.index_page_offset));
	output.emplace_back(
	    ParquetElementBigint(factory, col_meta.dictionary_page_offset, col_meta.__isset.dictionary_page_offset));
	output.emplace_back(Bigint(factory, col_meta.data_page_offset));
	output.emplace_back(Bigint(factory, col_meta.total_compressed_size));
	output.emplace_back(Bigint(factory, col_meta.total_uncompressed_size));
	if (col_meta.key_value_metadata.empty()) {
		auto blob = factory.CreateType(LogicalTypeId::BLOB);
		output.emplace_back(Value::CreateMap(factory, blob, blob));
	} else {
		vector<std::pair<Value, Value>> entries;
		for (auto &entry : col_meta.key_value_metadata) {
			entries.emplace_back(Blob(factory, string(entry.key)), Blob(factory, string(entry.value)));
		}
		output.emplace_back(Value::CreateMap(factory, entries));
	}
	output.emplace_back(
	    ParquetElementBigint(factory, col_meta.bloom_filter_offset, col_meta.__isset.bloom_filter_offset));
	output.emplace_back(
	    ParquetElementBigint(factory, col_meta.bloom_filter_length, col_meta.__isset.bloom_filter_length));
	output.emplace_back(ParquetElementBoolean(factory, stats.is_min_value_exact, stats.__isset.is_min_value_exact));
	output.emplace_back(ParquetElementBoolean(factory, stats.is_max_value_exact, stats.__isset.is_max_value_exact));
	output.emplace_back(
	    ParquetElementBigint(factory, row_group.total_compressed_size, row_group.__isset.total_compressed_size));
	output.emplace_back(GeoBBox(factory, col_meta.geospatial_statistics));
	output.emplace_back(GeoTypes(factory, col_meta.geospatial_statistics));
	output.emplace_back(EncodingStats(factory, col_meta));
	output.emplace_back(ParquetElementBigint(factory, stats.nan_count, stats.__isset.nan_count));
	output.emplace_back(ParquetElementBigint(factory, column.column_index_offset, column.__isset.column_index_offset));
	output.emplace_back(ParquetElementBigint(factory, column.column_index_length, column.__isset.column_index_length));
	output.emplace_back(ParquetElementBigint(factory, column.offset_index_offset, column.__isset.offset_index_offset));
	output.emplace_back(ParquetElementBigint(factory, column.offset_index_length, column.__isset.offset_index_length));
}

//===--------------------------------------------------------------------===//
// Schema Data
//===--------------------------------------------------------------------===//
static OptionalValue ParquetLogicalTypeToString(Factory &factory, const duckdb_parquet::LogicalType &type,
                                                bool is_set) {
	if (!is_set) {
		return std::nullopt;
	}
#define PARQUET_LOGICAL_TYPE(NAME)                                                                                     \
	if (type.__isset.NAME) {                                                                                           \
		return Text(factory, PrintParquetElementToString(type.NAME));                                                  \
	}
	PARQUET_LOGICAL_TYPE(STRING)
	PARQUET_LOGICAL_TYPE(MAP)
	PARQUET_LOGICAL_TYPE(LIST)
	PARQUET_LOGICAL_TYPE(ENUM)
	PARQUET_LOGICAL_TYPE(DECIMAL)
	PARQUET_LOGICAL_TYPE(DATE)
	PARQUET_LOGICAL_TYPE(TIME)
	PARQUET_LOGICAL_TYPE(TIMESTAMP)
	PARQUET_LOGICAL_TYPE(INTEGER)
	PARQUET_LOGICAL_TYPE(UNKNOWN)
	PARQUET_LOGICAL_TYPE(JSON)
	PARQUET_LOGICAL_TYPE(BSON)
	PARQUET_LOGICAL_TYPE(UUID)
	PARQUET_LOGICAL_TYPE(FLOAT16)
	PARQUET_LOGICAL_TYPE(GEOMETRY)
	PARQUET_LOGICAL_TYPE(GEOGRAPHY)
#undef PARQUET_LOGICAL_TYPE
	return std::nullopt;
}

class SchemaProcessor : public MetadataProcessor {
public:
	void Initialize(Factory &factory, ParquetFile &file) override {
		element_types.clear();
		element_types.resize(file.GetFileMetadata().schema.size());
		for (auto &column : file.GetRootSchema().children) {
			CollectElementTypes(column);
		}
	}
	idx_t TotalRowCount(ParquetFile &file) override {
		return file.GetFileMetadata().schema.size();
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override {
		auto &column = file.GetFileMetadata().schema[row_idx];
		output.emplace_back(Text(factory, file.GetPath()));
		output.emplace_back(ParquetStringValue(factory, string(column.name)));
		output.emplace_back(ParquetElementString(factory, column.type, column.__isset.type));
		output.emplace_back(ParquetElementInteger(factory, column.type_length, column.__isset.type_length));
		output.emplace_back(ParquetElementString(factory, column.repetition_type, column.__isset.repetition_type));
		output.emplace_back(ParquetElementBigint(factory, column.num_children, column.__isset.num_children));
		output.emplace_back(ParquetElementString(factory, column.converted_type, column.__isset.converted_type));
		output.emplace_back(ParquetElementBigint(factory, column.scale, column.__isset.scale));
		output.emplace_back(ParquetElementBigint(factory, column.precision, column.__isset.precision));
		output.emplace_back(ParquetElementBigint(factory, column.field_id, column.__isset.field_id));
		output.emplace_back(ParquetLogicalTypeToString(factory, column.logicalType, column.__isset.logicalType));
		if (element_types[row_idx]) {
			output.emplace_back(Text(factory, *element_types[row_idx]));
		} else {
			output.emplace_back(std::nullopt);
		}
		output.emplace_back(Bigint(factory, static_cast<int64_t>(row_idx)));
	}

private:
	//! A group collapsed into its only child has the type of that child
	void CollectElementTypes(const ParquetColumnSchema &schema) {
		for (auto &index : {schema.parent_schema_index, schema.schema_index}) {
			if (index && *index < element_types.size() && !element_types[*index]) {
				element_types[*index] = schema.GetType().ToText();
			}
		}
		for (auto &child : schema.children) {
			CollectElementTypes(child);
		}
	}

private:
	vector<std::optional<string>> element_types;
};

//===--------------------------------------------------------------------===//
// KV Meta Data
//===--------------------------------------------------------------------===//
class KeyValueMetadataProcessor : public MetadataProcessor {
public:
	idx_t TotalRowCount(ParquetFile &file) override {
		return file.GetFileMetadata().key_value_metadata.size();
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override {
		auto &entry = file.GetFileMetadata().key_value_metadata[row_idx];
		output.emplace_back(Text(factory, file.GetPath()));
		output.emplace_back(Blob(factory, string(entry.key)));
		output.emplace_back(Blob(factory, string(entry.value)));
	}
};

//===--------------------------------------------------------------------===//
// File Meta Data
//===--------------------------------------------------------------------===//
class FileMetadataProcessor : public MetadataProcessor {
public:
	idx_t TotalRowCount(ParquetFile &file) override {
		return 1;
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override {
		auto &meta_data = file.GetFileMetadata();
		output.emplace_back(Text(factory, file.GetPath()));
		output.emplace_back(ParquetElementStringVal(factory, meta_data.created_by, meta_data.__isset.created_by));
		output.emplace_back(Bigint(factory, meta_data.num_rows));
		output.emplace_back(Bigint(factory, static_cast<int64_t>(meta_data.row_groups.size())));
		output.emplace_back(Bigint(factory, meta_data.version));
		output.emplace_back(
		    ParquetElementString(factory, meta_data.encryption_algorithm, meta_data.__isset.encryption_algorithm));
		output.emplace_back(ParquetElementStringVal(factory, meta_data.footer_signing_key_metadata,
		                                            meta_data.__isset.footer_signing_key_metadata));
		output.emplace_back(Value::Create(factory, static_cast<uint64_t>(file.GetFileSize())));
		output.emplace_back(Value::Create(factory, static_cast<uint64_t>(file.GetMetadata().footer_size)));
		if (!meta_data.__isset.column_orders) {
			output.emplace_back(std::nullopt);
		} else if (meta_data.column_orders.empty()) {
			output.emplace_back(Value::CreateList(factory, Varchar(factory)));
		} else {
			vector<Value> column_orders;
			for (auto &column_order : meta_data.column_orders) {
				column_orders.push_back(Text(factory, ConvertParquetElementToString(column_order)));
			}
			output.emplace_back(Value::CreateList(factory, column_orders));
		}
	}
};

//===--------------------------------------------------------------------===//
// Bloom Probe
//===--------------------------------------------------------------------===//
class BloomProbeProcessor : public MetadataProcessor {
public:
	BloomProbeProcessor(const string &probe_column_name, const Value &probe_constant)
	    : probe_column_name(probe_column_name), probe_constant(probe_constant) {
	}

	void Initialize(Factory &factory, ParquetFile &file) override {
		probe_column_idx.reset();
		auto &columns = file.GetRootSchema().children;
		for (idx_t column_idx = 0; column_idx < columns.size(); column_idx++) {
			if (columns[column_idx].name == probe_column_name) {
				probe_column_idx = column_idx;
				break;
			}
		}
		if (!probe_column_idx) {
			Throw<cxx::InvalidInputException>("Column %s not found in %s", probe_column_name, file.GetPath());
		}
		auto &column_schema = columns[*probe_column_idx];
		constant = probe_constant.Cast(factory, column_schema.GetType());
		hash_strategy = GetBloomFilterHashStrategy(column_schema, file.GetIntervalBloomFilterVersion());
	}
	idx_t TotalRowCount(ParquetFile &file) override {
		return file.GetFileMetadata().row_groups.size();
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override {
		auto &row_group = file.GetFileMetadata().row_groups[row_idx];
		auto &column = row_group.columns[*probe_column_idx];
		auto &column_schema = file.GetRootSchema().children[*probe_column_idx];
		bool excludes = hash_strategy && constant &&
		                BloomFilterExcludes(file, column.meta_data, column_schema, *hash_strategy, *constant);
		output.emplace_back(Text(factory, file.GetPath()));
		output.emplace_back(Bigint(factory, static_cast<int64_t>(row_idx)));
		output.emplace_back(Value::Create(factory, excludes));
	}

private:
	const string &probe_column_name;
	const Value &probe_constant;
	std::optional<idx_t> probe_column_idx;
	std::optional<Value> constant;
	std::optional<ParquetBloomFilterHashStrategy> hash_strategy;
};

//===--------------------------------------------------------------------===//
// Page Index
//===--------------------------------------------------------------------===//
static bool HasColumnIndex(const duckdb_parquet::ColumnChunk &column_chunk) {
	return column_chunk.__isset.column_index_offset && column_chunk.__isset.column_index_length &&
	       column_chunk.column_index_offset > 0 && column_chunk.column_index_length > 0;
}

static bool HasOffsetIndex(const duckdb_parquet::ColumnChunk &column_chunk) {
	return column_chunk.__isset.offset_index_offset && column_chunk.__isset.offset_index_length &&
	       column_chunk.offset_index_offset > 0 && column_chunk.offset_index_length > 0;
}

static void ValidateIndexLocation(const ThriftFileTransport &transport, int64_t offset, int32_t length,
                                  const char *index_name) {
	if (offset < 0 || length <= 0 || static_cast<idx_t>(offset) + static_cast<idx_t>(length) > transport.GetSize()) {
		Throw<cxx::InvalidInputException>(
		    "Parquet file is corrupt: %s at offset %lld with length %d lies outside the file", index_name,
		    static_cast<long long>(offset), length);
	}
}

class PageIndexProcessor : public MetadataProcessor {
public:
	void Initialize(Factory &factory, ParquetFile &file) override;
	idx_t TotalRowCount(ParquetFile &file) override {
		return total_rows;
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override;

private:
	struct ColumnChunkPageIndex {
		explicit ColumnChunkPageIndex(duckdb_parquet::ParquetArena &arena) : column_index(arena), offset_index(arena) {
		}

		idx_t row_group_idx = 0;
		idx_t column_idx = 0;
		//! The first output row of this column chunk
		idx_t first_row = 0;
		idx_t page_count = 0;
		bool has_column_index = false;
		duckdb_parquet::ColumnIndex column_index;
		bool has_offset_index = false;
		duckdb_parquet::OffsetIndex offset_index;
	};

	vector<ParquetColumnSchema> column_schemas;
	//! Backs the Thrift page index objects of the file; declared before them, as it must outlive them
	unique_ptr<duckdb_parquet::ParquetArena> arena;
	vector<unique_ptr<ColumnChunkPageIndex>> chunks;
	idx_t total_rows = 0;
	//! The chunk the previous row came from - rows are read in order
	idx_t current_chunk = 0;
};

void PageIndexProcessor::Initialize(Factory &factory, ParquetFile &file) {
	auto &meta_data = file.GetFileMetadata();
	column_schemas = LeafColumnSchemas(factory, file);
	chunks.clear();
	arena = make_uniq<duckdb_parquet::ParquetArena>();
	total_rows = 0;
	current_chunk = 0;
	if (file.GetMetadata().encrypted) {
		// the page index of an encrypted file is encrypted as well
		return;
	}
	auto transport = file.CreateTransport();
	auto &trans = *transport;
	ThriftFileProtocol protocol(transport);
	for (idx_t row_group_idx = 0; row_group_idx < meta_data.row_groups.size(); row_group_idx++) {
		auto &row_group = meta_data.row_groups[row_group_idx];
		// the indexes of a row group are stored next to each other: fetch them in one go
		idx_t index_begin = std::numeric_limits<idx_t>::max();
		idx_t index_end = 0;
		for (auto &column : row_group.columns) {
			if (HasColumnIndex(column)) {
				const auto begin = static_cast<idx_t>(column.column_index_offset);
				index_begin = std::min(index_begin, begin);
				index_end = std::max(index_end, begin + static_cast<idx_t>(column.column_index_length));
			}
			if (HasOffsetIndex(column)) {
				const auto begin = static_cast<idx_t>(column.offset_index_offset);
				index_begin = std::min(index_begin, begin);
				index_end = std::max(index_end, begin + static_cast<idx_t>(column.offset_index_length));
			}
		}
		if (index_end == 0) {
			continue;
		}
		if (index_end > trans.GetSize()) {
			Throw<cxx::InvalidInputException>(
			    "Failed to read file \"%s\": metadata is corrupt. Page index lies outside the file", file.GetPath());
		}
		trans.Prefetch(index_begin, index_end - index_begin);
		for (idx_t column_idx = 0; column_idx < row_group.columns.size(); column_idx++) {
			auto &column = row_group.columns[column_idx];
			auto chunk = make_uniq<ColumnChunkPageIndex>(*arena);
			chunk->row_group_idx = row_group_idx;
			chunk->column_idx = column_idx;
			chunk->first_row = total_rows;
			if (HasOffsetIndex(column)) {
				ValidateIndexLocation(trans, column.offset_index_offset, column.offset_index_length, "OffsetIndex");
				trans.SetLocation(static_cast<idx_t>(column.offset_index_offset));
				chunk->offset_index.read(&protocol);
				chunk->has_offset_index = true;
				chunk->page_count = chunk->offset_index.page_locations.size();
			}
			if (HasColumnIndex(column)) {
				ValidateIndexLocation(trans, column.column_index_offset, column.column_index_length, "ColumnIndex");
				trans.SetLocation(static_cast<idx_t>(column.column_index_offset));
				chunk->column_index.read(&protocol);
				chunk->has_column_index = true;
				chunk->page_count = std::max<idx_t>(chunk->page_count, chunk->column_index.null_pages.size());
			}
			if (chunk->page_count == 0) {
				continue;
			}
			total_rows += chunk->page_count;
			chunks.push_back(std::move(chunk));
		}
		trans.ClearPrefetch();
	}
}

void PageIndexProcessor::ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) {
	auto &meta_data = file.GetFileMetadata();
	if (current_chunk >= chunks.size() || row_idx < chunks[current_chunk]->first_row) {
		current_chunk = 0;
	}
	while (chunks[current_chunk]->first_row + chunks[current_chunk]->page_count <= row_idx) {
		current_chunk++;
	}
	auto &chunk = *chunks[current_chunk];
	const auto page_idx = row_idx - chunk.first_row;
	auto &row_group = meta_data.row_groups[chunk.row_group_idx];
	auto &column = row_group.columns[chunk.column_idx];
	auto &column_schema = column_schemas[chunk.column_idx];

	output.emplace_back(Text(factory, file.GetPath()));
	output.emplace_back(Bigint(factory, static_cast<int64_t>(chunk.row_group_idx)));
	output.emplace_back(Bigint(factory, static_cast<int64_t>(chunk.column_idx)));
	output.emplace_back(ParquetStringValue(factory, JoinPathInSchema(column.meta_data)));
	output.emplace_back(Bigint(factory, static_cast<int64_t>(page_idx)));

	const bool has_location = chunk.has_offset_index && page_idx < chunk.offset_index.page_locations.size();
	if (has_location) {
		auto &locations = chunk.offset_index.page_locations;
		auto &location = locations[page_idx];
		const auto next_row =
		    page_idx + 1 < locations.size() ? locations[page_idx + 1].first_row_index : row_group.num_rows;
		int64_t page_row_count;
		if (__builtin_sub_overflow(next_row, location.first_row_index, &page_row_count)) {
			Throw<cxx::DataCorruptionException>(
			    "Failed to read file \"%s\": metadata is corrupt. Page row count overflows", file.GetPath());
		}
		output.emplace_back(Bigint(factory, location.offset));
		output.emplace_back(Bigint(factory, location.compressed_page_size));
		output.emplace_back(Bigint(factory, location.first_row_index));
		output.emplace_back(Bigint(factory, page_row_count));
	} else {
		for (idx_t i = 0; i < 4; i++) {
			output.emplace_back(std::nullopt);
		}
	}

	const bool has_bounds = chunk.has_column_index && page_idx < chunk.column_index.null_pages.size() &&
	                        page_idx < chunk.column_index.min_values.size() &&
	                        page_idx < chunk.column_index.max_values.size();
	if (has_bounds) {
		auto &column_index = chunk.column_index;
		const bool is_null_page = column_index.null_pages[page_idx];
		output.emplace_back(Value::Create(factory, is_null_page));
		output.emplace_back(
		    ConvertStatsToVarchar(factory, column_schema, !is_null_page, string(column_index.min_values[page_idx])));
		output.emplace_back(
		    ConvertStatsToVarchar(factory, column_schema, !is_null_page, string(column_index.max_values[page_idx])));
		if (column_index.__isset.null_counts && page_idx < column_index.null_counts.size()) {
			output.emplace_back(Bigint(factory, column_index.null_counts[page_idx]));
		} else {
			output.emplace_back(std::nullopt);
		}
		output.emplace_back(Text(factory, ConvertParquetElementToString(column_index.boundary_order)));
	} else {
		for (idx_t i = 0; i < 5; i++) {
			output.emplace_back(std::nullopt);
		}
	}
}

//===--------------------------------------------------------------------===//
// Full Metadata
//===--------------------------------------------------------------------===//
class FullMetadataProcessor : public MetadataProcessor {
public:
	explicit FullMetadataProcessor(Factory &factory)
	    : file_schema(FileMetadataSchema(factory)), row_group_schema(RowGroupSchema(factory)),
	      schema_schema(SchemaSchema(factory)), kv_schema(KeyValueSchema(factory)) {
	}

	void Initialize(Factory &factory, ParquetFile &file) override {
		file_processor.Initialize(factory, file);
		row_group_processor.Initialize(factory, file);
		schema_processor.Initialize(factory, file);
		kv_processor.Initialize(factory, file);
	}
	idx_t TotalRowCount(ParquetFile &file) override {
		return 1;
	}
	void ReadRow(Factory &factory, Row &output, idx_t row_idx, ParquetFile &file) override {
		output.emplace_back(Populate(factory, file_processor, file_schema, file));
		output.emplace_back(Populate(factory, row_group_processor, row_group_schema, file));
		output.emplace_back(Populate(factory, schema_processor, schema_schema, file));
		output.emplace_back(Populate(factory, kv_processor, kv_schema, file));
	}
	bool ForceFlush() override {
		return true;
	}

private:
	static Value Populate(Factory &factory, MetadataProcessor &processor, const ColumnSchemas &schema,
	                      ParquetFile &file) {
		auto count = processor.TotalRowCount(file);
		if (count == 0) {
			return Value::CreateList(factory, StructOf(factory, schema));
		}
		vector<Value> rows;
		rows.reserve(count);
		for (idx_t i = 0; i < count; i++) {
			Row row;
			processor.ReadRow(factory, row, i, file);
			vector<std::pair<string, Value>> fields;
			for (idx_t col = 0; col < schema.size(); col++) {
				fields.emplace_back(schema[col].name, Materialize(factory, row[col], schema[col].type));
			}
			rows.push_back(Value::CreateStruct(factory, fields));
		}
		return Value::CreateList(factory, rows);
	}

	ColumnSchemas file_schema;
	ColumnSchemas row_group_schema;
	ColumnSchemas schema_schema;
	ColumnSchemas kv_schema;
	FileMetadataProcessor file_processor;
	RowGroupMetadataProcessor row_group_processor;
	SchemaProcessor schema_processor;
	KeyValueMetadataProcessor kv_processor;
};

//===--------------------------------------------------------------------===//
// Table function
//===--------------------------------------------------------------------===//
struct MetadataBindData {
	MetadataFunctionType type;
	vector<string> files;
	ColumnSchemas columns;
	idx_t max_threads = 1;
	string probe_column_name;
	std::optional<Value> probe_constant;
};

struct MetadataGlobalState {
	std::mutex lock;
	idx_t next_file = 0;
};

struct MetadataLocalState {
	unique_ptr<ParquetFile> file;
	unique_ptr<MetadataProcessor> processor;
	bool file_exhausted = true;
	idx_t row_idx = 0;
	idx_t total_rows = 0;
	std::optional<idx_t> file_idx;
};

static constexpr const char *FUNCTION_NAME = "ParquetMetadata";

//! Rejects what the engine's multi-file reader would reject before the files are globbed
static void CheckFileInput(const Value &input) {
	if (input.IsNull()) {
		throw ParserException(Format("%s cannot take NULL list as parameter", FUNCTION_NAME));
	}
	auto check_entry = [](const Value &entry) {
		if (entry.IsNull()) {
			throw ParserException(Format("%s reader cannot take NULL input as parameter", FUNCTION_NAME));
		}
		auto type_id = entry.GetLogicalType().GetTypeId();
		if (type_id != LogicalTypeId::VARCHAR && type_id != LogicalTypeId::VARIANT &&
		    type_id != LogicalTypeId::STRUCT) {
			throw ParserException(
			    Format("%s reader can only take a list of strings, structs or variants as a parameter", FUNCTION_NAME));
		}
	};
	if (input.GetLogicalType().GetTypeId() != LogicalTypeId::LIST) {
		check_entry(input);
		return;
	}
	for (idx_t i = 0; i < input.GetChildCount(); i++) {
		check_entry(input.GetChild(i));
	}
}

//! The files the input names, expanded the way the engine's multi-file reader expands them
static vector<string> ExpandFiles(Context &context, const Value &input) {
	CheckFileInput(input);
	auto connection = context.ConnectInTransaction();
	auto statements = connection.ParseSQL("SELECT file FROM glob($1, full_file_info := true, allow_empty := false, "
	                                      "fallback_extension := 'parquet')");
	auto statement = statements.Next();
	vector<Value> parameters;
	parameters.push_back(input.Cast(context.GetFactory(), input.GetLogicalType()));
	auto result = connection.Execute(statement, parameters);
	vector<string> files;
	while (auto chunk = result.FetchChunk()) {
		auto vector = chunk.GetVector(0);
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			auto file = vector.GetValue(row);
			auto text = file.Get<varchar_t>();
			files.emplace_back(static_cast<std::string_view>(text));
		}
	}
	if (files.empty()) {
		Throw<cxx::IOException>("%s needs at least one file to read", FUNCTION_NAME);
	}
	return files;
}

static idx_t SchedulerThreads(Context &context) {
	auto option = context.GetConfig().TryGetOption("threads");
	if (!option || option->value.IsNull()) {
		return 1;
	}
	auto threads = option->value.Get<int64_t>();
	return threads < 1 ? 1 : static_cast<idx_t>(threads);
}

static void MetadataBind(TableFunction::BindInput &input) {
	auto type = input.GetUserData<MetadataFunctionType>();
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	string probe_column_name;
	std::optional<Value> probe_constant;
	if (type == MetadataFunctionType::BLOOM_PROBE) {
		auto column = input.GetConstantArgument(1);
		auto constant = input.GetConstantArgument(2);
		if (column.IsNull() || constant.IsNull()) {
			throw cxx::InvalidInputException("Can't have NULL parameters for parquet_bloom_probe");
		}
		auto column_value = column.Cast(factory, Varchar(factory));
		auto column_text = column_value.Get<varchar_t>();
		probe_column_name = string(static_cast<std::string_view>(column_text));
		probe_constant = std::move(constant);
	}
	auto files = ExpandFiles(context, input.GetConstantArgument(0));
	auto columns = GetSchema(factory, type);
	for (auto &column : columns) {
		input.AddResultColumn(column.name, column.type);
	}
	auto max_threads = files.size() > 1 ? SchedulerThreads(context) : 1;
	input.SetBindData<MetadataBindData>(MetadataBindData {type, std::move(files), std::move(columns), max_threads,
	                                                      std::move(probe_column_name), std::move(probe_constant)});
}

static void MetadataInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &bind_data = input.GetBindData<MetadataBindData>();
	input.SetMaxThreads(bind_data.max_threads);
	input.SetGlobalState<MetadataGlobalState>();
}

static unique_ptr<MetadataProcessor> CreateProcessor(Factory &factory, const MetadataBindData &bind_data) {
	switch (bind_data.type) {
	case MetadataFunctionType::META_DATA:
		return make_uniq<RowGroupMetadataProcessor>();
	case MetadataFunctionType::SCHEMA:
		return make_uniq<SchemaProcessor>();
	case MetadataFunctionType::KEY_VALUE_META_DATA:
		return make_uniq<KeyValueMetadataProcessor>();
	case MetadataFunctionType::FILE_META_DATA:
		return make_uniq<FileMetadataProcessor>();
	case MetadataFunctionType::BLOOM_PROBE:
		return make_uniq<BloomProbeProcessor>(bind_data.probe_column_name, *bind_data.probe_constant);
	case MetadataFunctionType::FULL_METADATA:
		return make_uniq<FullMetadataProcessor>(factory);
	case MetadataFunctionType::PAGE_INDEX:
		return make_uniq<PageIndexProcessor>();
	default:
		throw cxx::InternalException("Unsupported ParquetMetadataOperatorType");
	}
}

static void MetadataInitLocal(TableFunction::InitLocalInput &input) {
	auto &bind_data = input.GetBindData<MetadataBindData>();
	auto state = make_uniq<MetadataLocalState>();
	state->processor = CreateProcessor(input.GetContext().GetFactory(), bind_data);
	input.SetLocalState<MetadataLocalState>(std::move(*state));
}

static void MetadataExec(TableFunction::ExecInput &input) {
	auto &bind_data = input.GetBindData<MetadataBindData>();
	auto &global_state = input.GetGlobalState<MetadataGlobalState>();
	auto &local_state = input.GetLocalState<MetadataLocalState>();
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto output = input.GetOutputChunk();
	const auto capacity = output.GetCapacity();

	vector<Row> rows;
	while (rows.size() < capacity) {
		if (local_state.file_exhausted) {
			if (!rows.empty()) {
				// we already have rows - emit them first
				break;
			}
			idx_t next_file_idx;
			{
				std::lock_guard<std::mutex> guard(global_state.lock);
				if (global_state.next_file >= bind_data.files.size()) {
					break;
				}
				next_file_idx = global_state.next_file++;
			}
			ParquetOptions options(context);
			local_state.file = make_uniq<ParquetFile>(context, bind_data.files[next_file_idx], options);
			local_state.processor->Initialize(factory, *local_state.file);
			local_state.total_rows = local_state.processor->TotalRowCount(*local_state.file);
			local_state.row_idx = 0;
			local_state.file_idx = next_file_idx;
			local_state.file_exhausted = false;
		}
		idx_t left_in_vector = capacity - rows.size();
		idx_t left_in_file = local_state.total_rows - local_state.row_idx;
		idx_t rows_to_output;
		if (left_in_file <= left_in_vector) {
			local_state.file_exhausted = true;
			rows_to_output = left_in_file;
		} else {
			rows_to_output = left_in_vector;
		}
		for (idx_t i = 0; i < rows_to_output; ++i) {
			rows.emplace_back();
			rows.back().reserve(bind_data.columns.size());
			local_state.processor->ReadRow(factory, rows.back(), local_state.row_idx + i, *local_state.file);
		}
		local_state.row_idx += rows_to_output;
		if (local_state.processor->ForceFlush()) {
			break;
		}
	}
	for (idx_t col = 0; col < bind_data.columns.size(); col++) {
		auto vector = output.GetVector(col);
		vector.SetSize(rows.size());
		for (idx_t row = 0; row < rows.size(); row++) {
			vector.SetValue(row, Materialize(factory, rows[row][col], bind_data.columns[col].type));
		}
	}
}

static void MetadataPartitionData(TableFunction::PartitionDataInput &input) {
	auto &local_state = input.GetLocalState<MetadataLocalState>();
	input.SetBatchIndex(local_state.file_idx ? *local_state.file_idx : 0);
}

static void MetadataProgress(TableFunction::ProgressInput &input) {
	auto &bind_data = input.GetBindData<MetadataBindData>();
	auto global_state = input.TryGetGlobalState<MetadataGlobalState>();
	if (!global_state || bind_data.files.empty()) {
		return;
	}
	std::lock_guard<std::mutex> guard(global_state->lock);
	input.SetProgress(static_cast<double>(global_state->next_file) / static_cast<double>(bind_data.files.size()));
}

static void RegisterMetadataFunction(Extension &extension, Factory &factory, const char *name,
                                     MetadataFunctionType type) {
	// the files are a path, a list of paths (or files with options), or a VARIANT holding either
	vector<std::pair<const char *, LogicalType>> file_parameters;
	file_parameters.emplace_back("path", Varchar(factory));
	file_parameters.emplace_back("paths", Types::List(factory, factory.CreateType(LogicalTypeId::ANY)));
	file_parameters.emplace_back("path", factory.ParseType("VARIANT"));
	for (auto &file_parameter : file_parameters) {
		auto function = TableFunction::Create(factory);
		function.SetName(name);
		function.WithSignature([&](cxx::FunctionSignature &signature) {
			signature.AddParameter(file_parameter.first, file_parameter.second,
			                       cxx::FunctionParameterKind::POSITIONAL_ONLY);
			if (type == MetadataFunctionType::BLOOM_PROBE) {
				signature.AddParameter("column_name", Varchar(factory), cxx::FunctionParameterKind::POSITIONAL_ONLY);
				signature.AddParameter("value", factory.CreateType(LogicalTypeId::ANY),
				                       cxx::FunctionParameterKind::POSITIONAL_ONLY);
			}
		});
		function.SetUserData<MetadataFunctionType>(type);
		function.SetBindCallback(MetadataBind);
		function.SetInitGlobalCallback(MetadataInitGlobal);
		function.SetInitLocalCallback(MetadataInitLocal);
		function.SetExecCallback(MetadataExec);
		function.SetPartitionDataCallback(MetadataPartitionData);
		function.SetProgressCallback(MetadataProgress);
		extension.Register(function);
	}
}

void RegisterMetadataFunctions(Extension &extension, Factory &factory) {
	RegisterMetadataFunction(extension, factory, "parquet_metadata", MetadataFunctionType::META_DATA);
	RegisterMetadataFunction(extension, factory, "parquet_schema", MetadataFunctionType::SCHEMA);
	RegisterMetadataFunction(extension, factory, "parquet_kv_metadata", MetadataFunctionType::KEY_VALUE_META_DATA);
	RegisterMetadataFunction(extension, factory, "parquet_file_metadata", MetadataFunctionType::FILE_META_DATA);
	RegisterMetadataFunction(extension, factory, "parquet_bloom_probe", MetadataFunctionType::BLOOM_PROBE);
	RegisterMetadataFunction(extension, factory, "parquet_full_metadata", MetadataFunctionType::FULL_METADATA);
	RegisterMetadataFunction(extension, factory, "parquet_page_index", MetadataFunctionType::PAGE_INDEX);
}

} // namespace parquet_v2
} // namespace duckdb
