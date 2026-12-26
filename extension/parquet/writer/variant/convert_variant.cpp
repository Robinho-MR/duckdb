#include "duckdb/function/scalar_function_input.hpp"
#include <string>
#include <utility>
#include <vector>

#include "writer/variant_column_writer.hpp"
#include "column_writer.hpp"
#include "parquet_column_schema.hpp"
#include "parquet_types.h"
#include "duckdb/common/types/variant/parquet_variant_iterator.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/scalar_function.hpp"

namespace duckdb {

static optional_ptr<ColumnWriter> FindChildWriterByName(ColumnWriter &parent, const char *name) {
	for (auto &child : parent.ChildWriters()) {
		if (child->Schema().name == name) {
			return *child;
		}
	}
	return nullptr;
}

static void MarkTypedValueShreddingGroupsRequired(ColumnWriter &typed_value);

// Field/element group: mark REQUIRED, then recurse into nested typed_value if present
static void MarkShreddedGroupRequired(ColumnWriter &group) {
	D_ASSERT(StructType::IsStruct(group.Type().id()));
	group.MarkRepetitionRequired();
	auto nested_typed_value = FindChildWriterByName(group, "typed_value");
	if (nested_typed_value) {
		MarkTypedValueShreddingGroupsRequired(*nested_typed_value);
	}
}

// Field/element groups under typed_value must be REQUIRED (VariantShredding.md)
static void MarkTypedValueShreddingGroupsRequired(ColumnWriter &typed_value) {
	auto type_id = typed_value.Type().id();
	if (StructType::IsStruct(type_id)) {
		for (auto &field_group : typed_value.ChildWriters()) {
			MarkShreddedGroupRequired(*field_group);
		}
	} else if (type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::ARRAY) {
		D_ASSERT(typed_value.ChildWriters().size() == 1);
		MarkShreddedGroupRequired(*typed_value.ChildWriters()[0]);
	}
}

idx_t VariantColumnWriter::FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) {
	idx_t schema_idx = schemas.size();

	auto &schema = Schema();
	schema.SetSchemaIndex(schema_idx);

	auto &repetition_type = schema.repetition_type;
	auto &name = schema.name;
	auto &field_id = schema.field_id;

	// Mark shredded field/element groups REQUIRED (reserved Parquet names only)
	auto typed_value = FindChildWriterByName(*this, "typed_value");
	if (typed_value) {
		MarkTypedValueShreddingGroupsRequired(*typed_value);
	}

	// variant group
	schemas.emplace_back();
	auto &top_element = schemas.back();
	top_element.repetition_type = repetition_type;
	top_element.num_children = NumericCast<int32_t>(child_writers.size());
	top_element.logicalType.__isset.VARIANT = true;
	top_element.logicalType.VARIANT.__isset.specification_version = true;
	top_element.logicalType.VARIANT.specification_version = 1;
	top_element.__isset.logicalType = true;
	top_element.__isset.num_children = true;
	top_element.__isset.repetition_type = true;
	top_element.name = name;
	if (field_id.IsValid()) {
		top_element.__isset.field_id = true;
		top_element.field_id = NumericCast<int32_t>(field_id.GetIndex());
	}

	idx_t unique_columns = 0;
	for (auto &child_writer : child_writers) {
		unique_columns += child_writer->FinalizeSchema(schemas);
	}
	return unique_columns;
}

//! The conversion itself lives in core (ParquetVariantConversion::ToParquetVariant), shared with the SQL function
//! and the arrow.parquet.variant extension type. Unlike them, a NULL VARIANT is written as a NULL group.
static void ToParquetVariantWriteFunction(DataChunk &input, ExpressionState &state, Vector &result) {
	ParquetVariantConversion::ToParquetVariant(input.data[0], input.size(), result);
	auto validity = input.data[0].Validity();
	if (validity.CannotHaveNull()) {
		return;
	}
	for (idx_t i = 0; i < input.size(); i++) {
		if (!validity.IsValid(i)) {
			FlatVector::SetNull(result, i, true);
		}
	}
}

ScalarFunction VariantColumnWriter::GetTransformFunction() {
	ScalarFunction transform("variant_to_parquet_variant", {}, LogicalType::ANY, ToParquetVariantWriteFunction);
	transform.GetSignature().AddParameter("variant", LogicalType::VARIANT());
	transform.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	// throws for values that are out of range for the parquet variant encoding
	transform.SetFallible();
	return transform;
}

} // namespace duckdb
