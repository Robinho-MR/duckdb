#include "writer/list_column_writer.hpp"

#include "writer/parquet_writer.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

using duckdb_parquet::ConvertedType;
using duckdb_parquet::FieldRepetitionType;

unique_ptr<ColumnWriterState> ListColumnWriter::InitializeWriteState(duckdb_parquet::RowGroup &row_group) {
	auto result = make_uniq<ListColumnWriterState>(row_group, row_group.columns.size());
	result->child_state = GetChildWriter().InitializeWriteState(row_group);
	return std::move(result);
}

bool ListColumnWriter::HasAnalyze() {
	return GetChildWriter().HasAnalyze();
}
void ListColumnWriter::Analyze(ColumnWriterState &state_p, ColumnWriterState *parent, const ColumnInput &input) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	auto child = ChildColumnInput::ListChild(input);
	GetChildWriter().Analyze(*state.child_state, &state_p, child->Get());
}

void ListColumnWriter::FinalizeAnalyze(ColumnWriterState &state_p) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	GetChildWriter().FinalizeAnalyze(*state.child_state);
}

void ListColumnWriter::Prepare(ColumnWriterState &state_p, ColumnWriterState *parent, const ColumnInput &input,
                               bool vector_can_span_multiple_pages) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	const auto count = input.count;

	// write definition levels and repeats
	idx_t start = 0;
	idx_t vcount = parent ? parent->definition_levels.size() - state.parent_index : count;
	idx_t vector_index = 0;
	for (idx_t i = start; i < vcount; i++) {
		idx_t parent_index = state.parent_index + i;
		if (parent && !parent->is_empty.empty() && parent->is_empty[parent_index]) {
			state.definition_levels.push_back(parent->definition_levels[parent_index]);
			state.repetition_levels.push_back(parent->repetition_levels[parent_index]);
			state.is_empty.push_back(true);
			continue;
		}
		auto first_repeat_level =
		    parent && !parent->repetition_levels.empty() ? parent->repetition_levels[parent_index] : MaxRepeat();
		if (parent && parent->definition_levels[parent_index] != PARQUET_DEFINE_VALID) {
			state.definition_levels.push_back(parent->definition_levels[parent_index]);
			state.repetition_levels.push_back(first_repeat_level);
			state.is_empty.push_back(true);
		} else if (input.RowIsValid(vector_index)) {
			const auto &list_entry = input.Value<list_entry_t>(vector_index);
			state.num_values++;
			// push the repetition levels
			if (list_entry.length == 0) {
				state.definition_levels.push_back(MaxDefine());
				state.is_empty.push_back(true);
			} else {
				state.definition_levels.push_back(PARQUET_DEFINE_VALID);
				state.is_empty.push_back(false);
			}
			state.repetition_levels.push_back(first_repeat_level);
			for (idx_t k = 1; k < list_entry.length; k++) {
				state.repetition_levels.push_back(MaxRepeat() + 1);
				state.definition_levels.push_back(PARQUET_DEFINE_VALID);
				state.is_empty.push_back(false);
			}
		} else {
			if (!can_have_nulls) {
				throw IOException("Parquet writer: map key column is not allowed to contain NULL values");
			}
			state.own_null_count++;
			state.num_values++;
			state.definition_levels.push_back(MaxDefine() - 1);
			state.repetition_levels.push_back(first_repeat_level);
			state.is_empty.push_back(true);
		}
		vector_index++;
	}
	state.parent_index += vcount;

	auto child = ChildColumnInput::ListChild(input);
	// The elements of a single list should not span multiple Parquet pages
	// So, we force the entire vector to fit on a single page by setting "vector_can_span_multiple_pages=false"
	GetChildWriter().Prepare(*state.child_state, &state_p, child->Get(), false);
}

void ListColumnWriter::BeginWrite(ColumnWriterState &state_p) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	GetChildWriter().BeginWrite(*state.child_state);
}

void ListColumnWriter::Write(ColumnWriterState &state_p, const ColumnInput &input) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	auto child = ChildColumnInput::ListChild(input);
	GetChildWriter().Write(*state.child_state, child->Get());
}

void ListColumnWriter::PrepareWrite(ColumnWriterState &state_p) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	GetChildWriter().PrepareWrite(*state.child_state);
}

void ListColumnWriter::FinalizeWrite(ColumnWriterState &state_p) {
	auto &state = state_p.Cast<ListColumnWriterState>();
	writer.FlushNestedColumnStats(SchemaIndex(), state.own_null_count, state.num_values);
	GetChildWriter().FinalizeWrite(*state.child_state);
}

ColumnWriter &ListColumnWriter::GetChildWriter() {
	D_ASSERT(child_writers.size() == 1);
	return *child_writers[0];
}

const ColumnWriter &ListColumnWriter::GetChildWriter() const {
	D_ASSERT(child_writers.size() == 1);
	return *child_writers[0];
}

idx_t ListColumnWriter::FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) {
	idx_t schema_idx = schemas.size();

	auto &schema = column_schema;
	schema.schema_index = schema_idx;

	auto null_type = schema.repetition_type;
	auto &name = schema.name;
	auto &field_id = schema.field_id;
	auto &type = schema.type;

	// set up the two schema elements for the list
	// for some reason we only set the converted type in the OPTIONAL element
	// first an OPTIONAL element
	schemas.emplace_back();
	auto &optional_element = schemas.back();
	optional_element.repetition_type = null_type;
	optional_element.num_children = 1;
	optional_element.converted_type = (type.id() == LogicalTypeId::MAP) ? ConvertedType::MAP : ConvertedType::LIST;
	optional_element.__isset.num_children = true;
	optional_element.__isset.type = false;
	optional_element.__isset.repetition_type = true;
	optional_element.__isset.converted_type = true;
	optional_element.name = name;
	if (field_id.IsValid()) {
		optional_element.__isset.field_id = true;
		optional_element.field_id = NumericCast<int32_t>(field_id.GetIndex());
	}

	if (type.id() != LogicalTypeId::MAP) {
		schemas.emplace_back();
		auto &repeated_element = schemas.back();
		repeated_element.repetition_type = FieldRepetitionType::REPEATED;
		repeated_element.__isset.num_children = true;
		repeated_element.__isset.type = false;
		repeated_element.__isset.repetition_type = true;
		repeated_element.num_children = 1;
		repeated_element.name = "list";
	} else {
		//! When we're describing a MAP, we skip the dummy "list" element
		//! Instead, the "key_value" struct will be marked as REPEATED
		D_ASSERT(GetChildWriter().Schema().repetition_type == FieldRepetitionType::REPEATED);
	}
	return GetChildWriter().FinalizeSchema(schemas);
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
