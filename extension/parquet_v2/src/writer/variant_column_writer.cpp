#include "writer/variant_column_writer.hpp"
#include "writer/parquet_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

static optional_ptr<ColumnWriter> FindChildWriterByName(ColumnWriter &parent, const char *name) {
	for (auto &child : parent.ChildWriters()) {
		if (child->Schema().name == name) {
			return child.get();
		}
	}
	return nullptr;
}

static void MarkTypedValueShreddingGroupsRequired(ColumnWriter &typed_value);

//! A field or element group: REQUIRED, and so are the groups below its typed_value
static void MarkShreddedGroupRequired(ColumnWriter &group) {
	group.MarkRepetitionRequired();
	auto nested_typed_value = FindChildWriterByName(group, "typed_value");
	if (nested_typed_value) {
		MarkTypedValueShreddingGroupsRequired(*nested_typed_value);
	}
}

//! The field and element groups under a typed_value are REQUIRED (VariantShredding.md)
static void MarkTypedValueShreddingGroupsRequired(ColumnWriter &typed_value) {
	auto type_id = typed_value.Type().id();
	if (type_id == LogicalTypeId::STRUCT) {
		for (auto &field_group : typed_value.ChildWriters()) {
			MarkShreddedGroupRequired(*field_group);
		}
	} else if (type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::ARRAY) {
		D_ASSERT(typed_value.ChildWriters().size() == 1);
		MarkShreddedGroupRequired(*typed_value.ChildWriters()[0]);
	}
}

VariantColumnWriter::VariantColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema,
                                         vector<string> schema_path_p,
                                         optional_ptr<const ChildFieldIDs> child_field_ids_p,
                                         std::optional<string> shredding_p)
    : StructColumnWriter(writer, std::move(column_schema), std::move(schema_path_p), {}),
      child_field_ids(child_field_ids_p), shredding(std::move(shredding_p)) {
	CreateChildWriters();
}

string VariantColumnWriter::TransformExpression(const string &input) const {
	// a NULL VARIANT is a NULL group, where variant_to_parquet_variant encodes a VARIANT NULL
	string conversion = "variant_to_parquet_variant(" + input;
	if (shredding) {
		conversion += ", " + cxx::RenderStringLiteral(*shredding);
	}
	conversion += ")";
	return "CASE WHEN " + input + " IS NULL THEN NULL ELSE " + conversion + " END";
}

string VariantColumnWriter::TransformedTypeText() const {
	string result = "STRUCT(";
	bool first = true;
	for (auto &child : GetNamedChildTypes(writer.GetFactory(), transformed_type)) {
		result += first ? "" : ", ";
		result += cxx::RenderQuotedIdentifier(child.first) + " " + child.second.ToString();
		first = false;
	}
	return result + ")";
}

void VariantColumnWriter::SetShredding(string shredding_p) {
	shredding = std::move(shredding_p);
	CreateChildWriters();
}

void VariantColumnWriter::CreateChildWriters() {
	auto &factory = writer.GetFactory();
	// the layout variant_to_parquet_variant converts into, which also validates the shredding type
	vector<cxx::LogicalType> input_types;
	input_types.push_back(Type().Get().Copy());
	auto executor = cxx::ExpressionExecutor::Create(factory, TransformExpression("v"), {"v"}, input_types);
	transformed_type = LogicalType(executor.GetReturnType());

	const bool is_shredded = GetNamedChildTypes(factory, transformed_type).size() == 3;
	child_writers.clear();
	for (auto &child : GetNamedChildTypes(factory, transformed_type)) {
		// the metadata is always there, the value only when the typed_value does not hold the value
		const bool is_optional = child.first == "typed_value" || (child.first == "value" && is_shredded);
		child_writers.push_back(CreateWriterRecursive(writer, schema_path, child.second, child.first, child_field_ids,
		                                              column_schema.max_repeat, column_schema.max_define + 1,
		                                              is_optional));
		child_writers.back()->parent = *this;
	}
}

idx_t VariantColumnWriter::FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) {
	idx_t schema_idx = schemas.size();
	auto &schema = column_schema;
	schema.schema_index = schema_idx;

	auto typed_value = FindChildWriterByName(*this, "typed_value");
	if (typed_value) {
		MarkTypedValueShreddingGroupsRequired(*typed_value);
	}

	schemas.emplace_back();
	auto &element = schemas.back();
	element.repetition_type = schema.repetition_type;
	element.num_children = NumericCast<int32_t>(child_writers.size());
	element.logicalType.__isset.VARIANT = true;
	element.logicalType.VARIANT.__isset.specification_version = true;
	element.logicalType.VARIANT.specification_version = 1;
	element.__isset.logicalType = true;
	element.__isset.num_children = true;
	element.__isset.repetition_type = true;
	element.name = schema.name;
	if (schema.field_id.IsValid()) {
		element.__isset.field_id = true;
		element.field_id = NumericCast<int32_t>(schema.field_id.GetIndex());
	}

	idx_t unique_columns = 0;
	for (auto &child_writer : child_writers) {
		unique_columns += child_writer->FinalizeSchema(schemas);
	}
	return unique_columns;
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
