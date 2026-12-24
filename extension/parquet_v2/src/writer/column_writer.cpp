#include "writer/column_writer.hpp"

#include "writer/array_column_writer.hpp"
#include "writer/boolean_column_writer.hpp"
#include "writer/decimal_column_writer.hpp"
#include "writer/enum_column_writer.hpp"
#include "writer/geometry_column_writer.hpp"
#include "writer/list_column_writer.hpp"
#include "writer/parquet_field_id.hpp"
#include "writer/parquet_write_operators.hpp"
#include "writer/parquet_write_stats.hpp"
#include "writer/parquet_writer.hpp"
#include "writer/struct_column_writer.hpp"
#include "writer/templated_column_writer.hpp"
#include "writer/variant_column_writer.hpp"

#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>

namespace duckdb {
namespace parquet_v2 {
namespace writer {

using duckdb_parquet::CompressionCodec;
using duckdb_parquet::FieldRepetitionType;

constexpr uint16_t ColumnWriter::PARQUET_DEFINE_VALID;

//===--------------------------------------------------------------------===//
// ColumnWriterStatistics
//===--------------------------------------------------------------------===//
ColumnWriterStatistics::~ColumnWriterStatistics() {
}

bool ColumnWriterStatistics::HasStats() {
	return false;
}

string ColumnWriterStatistics::GetMin() {
	return string();
}

string ColumnWriterStatistics::GetMax() {
	return string();
}

string ColumnWriterStatistics::GetMinValue() {
	return string();
}

string ColumnWriterStatistics::GetMaxValue() {
	return string();
}

bool ColumnWriterStatistics::CanHaveNaN() {
	return false;
}

bool ColumnWriterStatistics::HasNaN() {
	return false;
}

idx_t ColumnWriterStatistics::GetNaNCount() {
	return 0;
}

bool ColumnWriterStatistics::MinIsExact() {
	return true;
}

bool ColumnWriterStatistics::MaxIsExact() {
	return true;
}

void ColumnWriterStatistics::Merge(const ColumnWriterStatistics &other) {
	// an accumulator that tracks statistics must fold them in, or the column chunk statistics would be lost
	D_ASSERT(!HasStats());
}

int ColumnWriterStatistics::CompareMin(const ColumnWriterStatistics &other) const {
	return 0;
}

int ColumnWriterStatistics::CompareMax(const ColumnWriterStatistics &other) const {
	return 0;
}

//===--------------------------------------------------------------------===//
// ColumnWriter
//===--------------------------------------------------------------------===//
ParquetColumnSchema ParquetColumnSchema::FromLogicalType(const string &name, const LogicalType &type, idx_t max_define,
                                                         idx_t max_repeat, FieldRepetitionType::type repetition) {
	ParquetColumnSchema result;
	result.name = name;
	result.type = type;
	result.max_define = max_define;
	result.max_repeat = max_repeat;
	result.repetition_type = repetition;
	return result;
}

ColumnWriter::ColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema_p, vector<string> schema_path_p)
    : writer(writer), column_schema(std::move(column_schema_p)), schema_path(std::move(schema_path_p)) {
	can_have_nulls = column_schema.repetition_type == duckdb_parquet::FieldRepetitionType::OPTIONAL;
}
ColumnWriter::~ColumnWriter() {
}

void ColumnWriter::MarkRepetitionRequired() {
	if (column_schema.repetition_type == duckdb_parquet::FieldRepetitionType::REQUIRED) {
		return;
	}
	D_ASSERT(column_schema.repetition_type == duckdb_parquet::FieldRepetitionType::OPTIONAL);
	D_ASSERT(can_have_nulls);
	column_schema.repetition_type = duckdb_parquet::FieldRepetitionType::REQUIRED;
	can_have_nulls = false;
	DecrementMaxDefineRecursive();
}

void ColumnWriter::DecrementMaxDefineRecursive() {
	D_ASSERT(column_schema.max_define > 0);
	column_schema.max_define--;
	for (auto &child : child_writers) {
		child->DecrementMaxDefineRecursive();
	}
}

ColumnWriterState::~ColumnWriterState() {
}

int32_t ColumnWriter::PageHeaderSize(idx_t size, const char *size_name) {
	if (size > idx_t(NumericLimits<int32_t>::Maximum())) {
		throw InvalidInputException("Parquet writer: the %s page size %llu exceeds the maximum of %d bytes", size_name,
		                            size, NumericLimits<int32_t>::Maximum());
	}
	return NumericCast<int32_t>(size);
}

void ColumnWriter::CompressPage(MemoryStream &temp_writer, size_t &compressed_size, data_ptr_t &compressed_data,
                                AllocatedData &compressed_buf) {
	if (writer.GetCodec() == CompressionCodec::UNCOMPRESSED) {
		compressed_size = temp_writer.GetPosition();
		compressed_data = temp_writer.GetData();
		PageHeaderSize(compressed_size, "compressed");
		return;
	}
	compressed_buf = writer.CompressPage(temp_writer.GetData(), temp_writer.GetPosition(), compressed_size);
	PageHeaderSize(compressed_size, "compressed");
	compressed_data = compressed_buf.get();
}

void ColumnWriter::HandleRepeatLevels(ColumnWriterState &state, ColumnWriterState *parent, idx_t count) const {
	if (!parent) {
		// no repeat levels without a parent node
		return;
	}
	if (state.repetition_levels.size() >= parent->repetition_levels.size()) {
		return;
	}
	auto repetition_offset = NumericCast<ptrdiff_t>(state.repetition_levels.size());
	state.repetition_levels.insert(state.repetition_levels.end(), parent->repetition_levels.begin() + repetition_offset,
	                               parent->repetition_levels.end());
}

void ColumnWriter::HandleDefineLevels(ColumnWriterState &state, ColumnWriterState *parent, const ColumnInput &input,
                                      const uint16_t define_value, const uint16_t null_value) const {
	const auto count = input.count;
	if (parent) {
		// parent node: inherit definition level from the parent
		idx_t vector_index = 0;
		while (state.definition_levels.size() < parent->definition_levels.size()) {
			idx_t current_index = state.definition_levels.size();
			if (parent->definition_levels[current_index] != PARQUET_DEFINE_VALID) {
				//! Inherit nulls from parent
				state.definition_levels.push_back(parent->definition_levels[current_index]);
				state.parent_null_count++;
			} else if (input.RowIsValid(vector_index)) {
				//! Produce a non-null define
				state.definition_levels.push_back(define_value);
			} else {
				//! Produce a null define
				if (!can_have_nulls) {
					throw IOException("Parquet writer: map key column is not allowed to contain NULL values");
				}
				state.null_count++;
				state.definition_levels.push_back(null_value);
			}
			D_ASSERT(parent->is_empty.empty() || current_index < parent->is_empty.size());
			if (parent->is_empty.empty() || !parent->is_empty[current_index]) {
				vector_index++;
			}
		}
		return;
	}

	// no parent: set definition levels only from this validity mask
	if (input.CannotHaveNull()) {
		state.definition_levels.insert(state.definition_levels.end(), count, define_value);
	} else {
		for (idx_t i = 0; i < count; i++) {
			const auto is_null = !input.RowIsValid(i);
			state.definition_levels.emplace_back(is_null ? null_value : define_value);
			state.null_count += is_null;
		}
	}
	if (!can_have_nulls && state.null_count != 0) {
		throw IOException("Parquet writer: map key column is not allowed to contain NULL values");
	}
}

//===--------------------------------------------------------------------===//
// Create Column Writer
//===--------------------------------------------------------------------===//
static bool IsStructLike(LogicalTypeId id) {
	return id == LogicalTypeId::STRUCT || id == LogicalTypeId::TUPLE || id == LogicalTypeId::UNION;
}

unique_ptr<ColumnWriter> ColumnWriter::CreateWriterRecursive(ParquetWriter &writer, vector<string> path_in_schema,
                                                             const LogicalType &type, const string &name,
                                                             optional_ptr<const ChildFieldIDs> field_ids,
                                                             idx_t max_repeat, idx_t max_define, bool can_have_nulls) {
	const bool parquet_write_timestamp_as_int96 = writer.WriteTimestampAsInt96();
	path_in_schema.push_back(name);

	if (!can_have_nulls) {
		max_define--;
	}
	auto null_type = can_have_nulls ? FieldRepetitionType::OPTIONAL : FieldRepetitionType::REQUIRED;

	optional_ptr<const FieldID> field_id;
	optional_ptr<const ChildFieldIDs> child_field_ids;
	if (field_ids) {
		field_id = field_ids->Find(name);
		if (field_id) {
			child_field_ids = &field_id->child_field_ids;
		}
	}
	auto make_schema = [&](const LogicalType &schema_type, idx_t schema_define, idx_t schema_repeat,
	                       FieldRepetitionType::type repetition) {
		auto schema = ParquetColumnSchema::FromLogicalType(name, schema_type, schema_define, schema_repeat, repetition);
		if (field_id && field_id->set) {
			schema.field_id = NumericCast<idx_t>(field_id->field_id);
		}
		return schema;
	};

	const auto type_id = type.id();
	if (type_id == LogicalTypeId::VARIANT) {
		if (path_in_schema.size() != 1) {
			throw NotImplementedException("ColumnWriter of type '%s' requires a transform, but is not a root column, "
			                              "this isn't supported currently",
			                              type.ToString());
		}
		auto variant_column = make_schema(type, max_define, max_repeat, null_type);
		return make_uniq<VariantColumnWriter>(writer, std::move(variant_column), path_in_schema, child_field_ids,
		                                      writer.GetShreddingType(name));
	}
	if (type_id == LogicalTypeId::GEOMETRY || type_id == LogicalTypeId::GEOGRAPHY) {
		return make_uniq<GeometryColumnWriter>(writer, make_schema(type, max_define, max_repeat, null_type),
		                                       path_in_schema);
	}

	auto &factory = writer.GetFactory();
	if (IsStructLike(type_id)) {
		auto child_types = GetNamedChildTypes(factory, type);
		if (type_id == LogicalTypeId::STRUCT && child_types.empty()) {
			throw InvalidInputException("Empty STRUCT columns are not supported in the Parquet format");
		}
		auto struct_column = make_schema(type, max_define, max_repeat, null_type);
		vector<unique_ptr<ColumnWriter>> child_writers;
		child_writers.reserve(child_types.size());
		for (auto &child : child_types) {
			child_writers.push_back(CreateWriterRecursive(writer, path_in_schema, child.second, child.first,
			                                              child_field_ids, max_repeat, max_define + 1, true));
		}
		return make_uniq<StructColumnWriter>(writer, std::move(struct_column), path_in_schema,
		                                     std::move(child_writers));
	}

	if (type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::ARRAY) {
		auto child_type = GetNamedChildTypes(factory, type)[0].second;
		path_in_schema.push_back("list");
		auto child_writer = CreateWriterRecursive(writer, path_in_schema, child_type, "element", child_field_ids,
		                                          max_repeat + 1, max_define + 2, true);
		auto list_column = make_schema(type, max_define, max_repeat, null_type);
		if (type_id == LogicalTypeId::LIST) {
			return make_uniq<ListColumnWriter>(writer, std::move(list_column), path_in_schema, std::move(child_writer));
		}
		return make_uniq<ArrayColumnWriter>(writer, std::move(list_column), path_in_schema, std::move(child_writer));
	}

	if (type_id == LogicalTypeId::MAP) {
		path_in_schema.push_back("key_value");
		auto key_value = GetNamedChildTypes(factory, type);
		auto map_column = make_schema(type, max_define, max_repeat, null_type);

		vector<unique_ptr<ColumnWriter>> child_writers;
		child_writers.reserve(2);
		for (idx_t i = 0; i < 2; i++) {
			// key needs to be marked as REQUIRED
			const bool is_key = i == 0;
			child_writers.push_back(CreateWriterRecursive(writer, path_in_schema, key_value[i].second,
			                                              key_value[i].first, child_field_ids, max_repeat + 1,
			                                              max_define + 2, !is_key));
		}
		auto key_value_schema = ParquetColumnSchema::FromLogicalType("key_value", type, max_define + 1, max_repeat + 1,
		                                                             FieldRepetitionType::REPEATED);
		auto struct_writer = make_uniq<StructColumnWriter>(writer, std::move(key_value_schema), path_in_schema,
		                                                   std::move(child_writers));
		return make_uniq<ListColumnWriter>(writer, std::move(map_column), path_in_schema, std::move(struct_writer));
	}

	auto schema = make_schema(type, max_define, max_repeat, null_type);
	switch (type_id) {
	case LogicalTypeId::BOOLEAN:
		return make_uniq<BooleanColumnWriter>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::TINYINT:
		return make_uniq<StandardColumnWriter<int8_t, int32_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::SMALLINT:
		return make_uniq<StandardColumnWriter<int16_t, int32_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::DATE:
		return make_uniq<StandardColumnWriter<int32_t, int32_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
		return make_uniq<StandardColumnWriter<int64_t, int64_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		if (parquet_write_timestamp_as_int96) {
			return make_uniq<StandardColumnWriter<int64_t, Int96, ParquetTimestampInt96Operator>>(
			    writer, std::move(schema), path_in_schema);
		}
		return make_uniq<StandardColumnWriter<int64_t, int64_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::TIMESTAMP_MS:
		if (parquet_write_timestamp_as_int96) {
			return make_uniq<StandardColumnWriter<int64_t, Int96, ParquetTimestampMSInt96Operator>>(
			    writer, std::move(schema), path_in_schema);
		}
		return make_uniq<StandardColumnWriter<int64_t, int64_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::TIME_TZ:
		return make_uniq<StandardColumnWriter<dtime_tz_t, int64_t, ParquetTimeTZOperator>>(writer, std::move(schema),
		                                                                                   path_in_schema);
	case LogicalTypeId::HUGEINT:
		return make_uniq<
		    StandardColumnWriter<hugeint_t, ParquetHugeintDecimalTargetType, ParquetHugeintDecimalOperator>>(
		    writer, std::move(schema), path_in_schema);
	case LogicalTypeId::UHUGEINT:
		return make_uniq<
		    StandardColumnWriter<uhugeint_t, ParquetHugeintDecimalTargetType, ParquetHugeintDecimalOperator>>(
		    writer, std::move(schema), path_in_schema);
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		if (parquet_write_timestamp_as_int96) {
			return make_uniq<StandardColumnWriter<int64_t, Int96, ParquetTimestampNSInt96Operator>>(
			    writer, std::move(schema), path_in_schema);
		}
		return make_uniq<StandardColumnWriter<int64_t, int64_t, ParquetTimestampNSOperator>>(writer, std::move(schema),
		                                                                                     path_in_schema);
	case LogicalTypeId::TIMESTAMP_SEC:
		if (parquet_write_timestamp_as_int96) {
			return make_uniq<StandardColumnWriter<int64_t, Int96, ParquetTimestampSInt96Operator>>(
			    writer, std::move(schema), path_in_schema);
		}
		return make_uniq<StandardColumnWriter<int64_t, int64_t, ParquetTimestampSOperator>>(writer, std::move(schema),
		                                                                                    path_in_schema);
	case LogicalTypeId::UTINYINT:
		return make_uniq<StandardColumnWriter<uint8_t, int32_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::USMALLINT:
		return make_uniq<StandardColumnWriter<uint16_t, int32_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::UINTEGER:
		return make_uniq<StandardColumnWriter<uint32_t, uint32_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::UBIGINT:
		return make_uniq<StandardColumnWriter<uint64_t, uint64_t>>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::FLOAT:
		return make_uniq<StandardColumnWriter<float_na_equal, float, FloatingPointOperator>>(writer, std::move(schema),
		                                                                                     path_in_schema);
	case LogicalTypeId::DOUBLE:
		return make_uniq<StandardColumnWriter<double_na_equal, double, FloatingPointOperator>>(
		    writer, std::move(schema), path_in_schema);
	case LogicalTypeId::DECIMAL:
		switch (type.InternalType()) {
		case PhysicalType::INT16:
			return make_uniq<StandardColumnWriter<int16_t, int32_t>>(writer, std::move(schema), path_in_schema);
		case PhysicalType::INT32:
			return make_uniq<StandardColumnWriter<int32_t, int32_t>>(writer, std::move(schema), path_in_schema);
		case PhysicalType::INT64:
			return make_uniq<StandardColumnWriter<int64_t, int64_t>>(writer, std::move(schema), path_in_schema);
		case PhysicalType::VARCHAR:
			// wide decimal stored as a BIGNUM blob
			return make_uniq<WideDecimalColumnWriter>(writer, std::move(schema), path_in_schema);
		default:
			return make_uniq<FixedDecimalColumnWriter>(writer, std::move(schema), path_in_schema);
		}
	case LogicalTypeId::BLOB:
		return make_uniq<StandardColumnWriter<string_t, string_t, ParquetBlobOperator>>(writer, std::move(schema),
		                                                                                path_in_schema);
	case LogicalTypeId::VARCHAR:
		return make_uniq<StandardColumnWriter<string_t, string_t, ParquetStringOperator>>(writer, std::move(schema),
		                                                                                  path_in_schema);
	case LogicalTypeId::UUID:
		return make_uniq<StandardColumnWriter<hugeint_t, ParquetUUIDTargetType, ParquetUUIDOperator>>(
		    writer, std::move(schema), path_in_schema);
	case LogicalTypeId::INTERVAL:
		return make_uniq<StandardColumnWriter<interval_t, ParquetIntervalTargetType, ParquetIntervalOperator>>(
		    writer, std::move(schema), path_in_schema);
	case LogicalTypeId::ENUM:
		return make_uniq<EnumColumnWriter>(writer, std::move(schema), path_in_schema);
	case LogicalTypeId::SQLNULL:
		// All values are NULL - use INT32 as physical type (values are never read, only definition levels matter)
		return make_uniq<StandardColumnWriter<int32_t, int32_t>>(writer, std::move(schema), path_in_schema);
	default:
		throw InternalException("Unsupported type \"%s\" in Parquet writer", type.ToString());
	}
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
