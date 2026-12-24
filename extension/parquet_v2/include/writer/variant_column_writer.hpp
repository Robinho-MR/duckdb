//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/variant_column_writer.hpp
//
// Writes a VARIANT column as a Parquet Variant group: metadata, value and, when shredded, typed_value. The column is
// converted into that group by variant_to_parquet_variant before it is written.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/struct_column_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

class VariantColumnWriter : public StructColumnWriter {
public:
	//! 'shredding' is the type the values are shredded into, VARIANT for none; without it the type is picked from
	//! the values of the first row group (see SetShredding)
	VariantColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<string> schema_path_p,
	                    optional_ptr<const ChildFieldIDs> child_field_ids, std::optional<string> shredding);
	~VariantColumnWriter() override = default;

public:
	idx_t FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) override;

	//! Whether the shredding is still to be picked from the values
	bool NeedsAnalysis() const {
		return !shredding;
	}
	//! Sets the type the values are shredded into, as variant_shredding_type gives it
	void SetShredding(string shredding_p);
	//! The type the values are shredded into, unset until it is picked
	const std::optional<string> &Shredding() const {
		return shredding;
	}
	//! The type the column is converted into: STRUCT(metadata BLOB, value BLOB[, typed_value])
	const LogicalType &TransformedType() const {
		return transformed_type;
	}
	//! The TransformedType as STRUCT text, without its PARQUET_VARIANT alias
	string TransformedTypeText() const;
	//! The SQL that converts the VARIANT 'input' into the TransformedType
	string TransformExpression(const string &input) const;

private:
	void CreateChildWriters();

	optional_ptr<const ChildFieldIDs> child_field_ids;
	std::optional<string> shredding;
	LogicalType transformed_type;
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
