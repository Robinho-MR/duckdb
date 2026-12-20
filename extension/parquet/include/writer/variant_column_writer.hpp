//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/variant_column_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "struct_column_writer.hpp"
#include "parquet_shredding.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/common/types/variant.hpp"
#include "duckdb/common/types/variant/parquet_variant_iterator.hpp"
#include "duckdb/common/types/variant/variant_shredding_analysis.hpp"
#include "duckdb/function/scalar/nested_functions.hpp"
#include "duckdb/function/scalar/variant_utils.hpp"

namespace duckdb {

struct VariantAnalyzeSchemaState : public ParquetAnalyzeSchemaState {
public:
	VariantAnalyzeSchemaState() {
	}
	~VariantAnalyzeSchemaState() override {
	}

public:
	VariantAnalyzeData analyze_data;
};

class VariantColumnWriter : public StructColumnWriter {
public:
	VariantColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<Identifier> schema_path_p,
	                    vector<unique_ptr<ColumnWriter>> child_writers_p, bool auto_shred)
	    : StructColumnWriter(writer, std::move(column_schema), std::move(schema_path_p), std::move(child_writers_p)),
	      is_analyzed(!auto_shred) {
	}
	~VariantColumnWriter() override = default;

public:
	idx_t FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) override;
	unique_ptr<ParquetAnalyzeSchemaState> AnalyzeSchemaInit() override;
	void AnalyzeSchema(ParquetAnalyzeSchemaState &state, Vector &input, idx_t count) override;
	void AnalyzeSchemaFinalize(const ParquetAnalyzeSchemaState &state) override;
	bool TryExportPreparedShreddingType(ShreddingType &result) const override;

	bool HasTransform() override {
		return true;
	}
	LogicalType TransformedType() const override {
		child_list_t<LogicalType> children;
		for (auto &writer : child_writers) {
			auto &child_name = writer->Schema().name;
			auto &child_type = writer->Schema().type;
			children.emplace_back(child_name, child_type);
		}
		return LogicalType::STRUCT(std::move(children));
	}
	unique_ptr<Expression> TransformExpression(unique_ptr<BoundReferenceExpression> expr) override {
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(unique_ptr_cast<BoundReferenceExpression, Expression>(std::move(expr)));

		BoundScalarFunction bound_func(GetTransformFunction());
		bound_func.SetReturnType(TransformedType());

		return make_uniq<BoundFunctionExpression>(std::move(bound_func), std::move(arguments), nullptr);
	}

public:
	//! 'variant_to_parquet_variant' for the writer, which keeps a NULL VARIANT a NULL group
	static ScalarFunction GetTransformFunction();

private:
	//! Whether the schema has been analyzed or explicitly specified
	bool is_analyzed = false;
	ShreddingType analyzed_shredding_type;
};

} // namespace duckdb
