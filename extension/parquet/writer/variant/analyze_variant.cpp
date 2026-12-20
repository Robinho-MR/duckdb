#include "writer/variant_column_writer.hpp"
#include "parquet_writer.hpp"
#include "column_writer.hpp"
#include "duckdb/common/types/variant/parquet_variant_iterator.hpp"
#include "duckdb/common/types/variant/variant_shredding_analysis.hpp"
#include "parquet_column_schema.hpp"

namespace duckdb {

unique_ptr<ParquetAnalyzeSchemaState> VariantColumnWriter::AnalyzeSchemaInit() {
	if (child_writers.size() == 2 && !is_analyzed) {
		return make_uniq<VariantAnalyzeSchemaState>();
	}
	//! Variant is already shredded explicitly, no need to analyze
	return nullptr;
}

void VariantColumnWriter::AnalyzeSchema(ParquetAnalyzeSchemaState &state_p, Vector &input, idx_t count) {
	auto &state = state_p.Cast<VariantAnalyzeSchemaState>();
	VariantShreddingAnalysis::Analyze(state.analyze_data, input, count);
}

void VariantColumnWriter::AnalyzeSchemaFinalize(const ParquetAnalyzeSchemaState &state_p) {
	auto &state = state_p.Cast<VariantAnalyzeSchemaState>();
	LogicalType shredded_type;
	if (!VariantShreddingAnalysis::TryGetShreddedType(state.analyze_data, shredded_type)) {
		//! Can't shred, keep the original children
		//! Mark as analyzed to prevent re-analysis from modifying child_writers
		//! after InitializeSchemaElements has already locked in the schema
		is_analyzed = true;
		return;
	}
	is_analyzed = true;
	analyzed_shredding_type = ShreddingType(shredded_type);
	auto typed_value = ParquetVariantConversion::TransformTypedValue(shredded_type);
	auto &schema = Schema();
	auto &context = writer.GetContext();
	D_ASSERT(child_writers.size() == 2);
	child_writers.pop_back();
	//! Recreate the column writer for 'value' because this is now "optional"
	child_writers.push_back(ColumnWriter::CreateWriterRecursive(context, writer, schema_path, LogicalType::BLOB,
	                                                            "value", false, nullptr, nullptr, schema.max_repeat,
	                                                            schema.max_define + 1, true));
	child_writers.push_back(ColumnWriter::CreateWriterRecursive(context, writer, schema_path, typed_value,
	                                                            "typed_value", false, nullptr, nullptr,
	                                                            schema.max_repeat, schema.max_define + 1, true));
}

bool VariantColumnWriter::TryExportPreparedShreddingType(ShreddingType &result) const {
	if (analyzed_shredding_type.set) {
		result = analyzed_shredding_type.Copy();
		return true;
	}
	return StructColumnWriter::TryExportPreparedShreddingType(result);
}

} // namespace duckdb
