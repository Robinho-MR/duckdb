#include "parquet_pruning.hpp"

#include "parquet_statistics.hpp"

#include <algorithm>

namespace duckdb {
namespace parquet_v2 {

using cxx::Expression;
using cxx::ExpressionType;
using cxx::FilterPropagateResult;
using cxx::TableFunction;

namespace {

//! A predicate over a single column of the scan
using ScanPredicate = ParquetScanPredicate;

//! The column reference indexes an expression contains
void GatherColumnReferences(const Expression &expression, vector<idx_t> &result) {
	if (expression.GetType() == ExpressionType::BOUND_COLUMN_REF) {
		auto index = expression.GetColumnIndex();
		if (std::find(result.begin(), result.end(), index) == result.end()) {
			result.push_back(index);
		}
		return;
	}
	for (idx_t i = 0; i < expression.GetChildCount(); i++) {
		GatherColumnReferences(expression.GetChild(i), result);
	}
}

bool GetBooleanSetting(Context &context, const char *name, bool default_value) {
	auto option = context.GetConfig().TryGetOption(name);
	if (!option || option->value.IsNull()) {
		return default_value;
	}
	return option->value.Get<bool>();
}

bool RulesOut(FilterPropagateResult result) {
	return result == FilterPropagateResult::ALWAYS_FALSE || result == FilterPropagateResult::FALSE_OR_NULL;
}

//===--------------------------------------------------------------------===//
// Bloom filters
//===--------------------------------------------------------------------===//
//! Whether the expression reads a nested field of a column: one of the extracts ResolveBloomFilterLeaf follows
bool IsNestedFieldExtract(const Expression &expression) {
	if (expression.GetType() != ExpressionType::BOUND_FUNCTION || expression.GetChildCount() == 0) {
		return false;
	}
	auto name = expression.GetFunctionName();
	return name == "list_extract" || name == "array_extract" || name == "map_extract_value" ||
	       name == "struct_extract" || name == "struct_extract_at";
}

//! Whether the expression is the column, or a field of it, whose values the bloom filter hashed
bool IsBloomFilterPath(const Expression &expression) {
	if (expression.GetType() == ExpressionType::BOUND_COLUMN_REF) {
		return true;
	}
	return IsNestedFieldExtract(expression) && IsBloomFilterPath(expression.GetChild(0));
}

bool IsBloomFilterColumn(const Expression &expression, ParquetBloomFilterHashStrategy hash_strategy) {
	if (IsBloomFilterPath(expression)) {
		return true;
	}
	if (hash_strategy != ParquetBloomFilterHashStrategy::NORMALIZED_INTERVAL_V1 ||
	    expression.GetType() != ExpressionType::BOUND_FUNCTION || expression.GetChildCount() != 1 ||
	    expression.GetFunctionName() != "normalized_interval") {
		return false;
	}
	return IsBloomFilterPath(expression.GetChild(0));
}

//! The index of the field a struct_extract or struct_extract_at reads, in the schema of the file
std::optional<idx_t> GetStructFieldIndex(const Expression &extract, const ParquetColumnSchema &schema) {
	if (extract.GetChildCount() != 2 || extract.GetChild(1).GetType() != ExpressionType::VALUE_CONSTANT) {
		return std::nullopt;
	}
	auto field = extract.GetChild(1).GetConstantValue();
	if (field.IsNull()) {
		return std::nullopt;
	}
	auto field_type = field.GetLogicalType().GetTypeId();
	if (extract.GetFunctionName() == "struct_extract_at") {
		// the multi-file reader maps a field onto the file by its position: 1-based
		if (field_type != LogicalTypeId::BIGINT) {
			return std::nullopt;
		}
		auto position = field.Get<int64_t>();
		if (position <= 0 || static_cast<idx_t>(position) > schema.children.size()) {
			return std::nullopt;
		}
		return static_cast<idx_t>(position - 1);
	}
	if (field_type != LogicalTypeId::VARCHAR) {
		return std::nullopt;
	}
	auto name = string(static_cast<string_view>(field.Get<varchar_t>()));
	for (idx_t i = 0; i < schema.children.size(); i++) {
		if (schema.children[i].name == name) {
			return i;
		}
	}
	return std::nullopt;
}

//! The schema of the leaf whose bloom filter holds the values of a column, or of a chain of extracts from it: the
//! element of a LIST, the value of a MAP, or a field of a STRUCT
const ParquetColumnSchema *ResolveBloomFilterLeaf(const Expression &path, const ParquetColumnSchema &column) {
	if (path.GetType() == ExpressionType::BOUND_COLUMN_REF) {
		return &column;
	}
	if (path.GetType() != ExpressionType::BOUND_FUNCTION || path.GetChildCount() == 0) {
		return nullptr;
	}
	auto parent = ResolveBloomFilterLeaf(path.GetChild(0), column);
	if (!parent) {
		return nullptr;
	}
	auto name = path.GetFunctionName();
	auto type = parent->TypeId();
	if (type == LogicalTypeId::INTERVAL && path.GetChildCount() == 1 && name == "normalized_interval") {
		return parent;
	}
	if (type == LogicalTypeId::LIST && (name == "list_extract" || name == "array_extract")) {
		return parent->children.size() == 1 ? &parent->children[0] : nullptr;
	}
	if (type == LogicalTypeId::MAP && name == "map_extract_value") {
		if (parent->children.size() != 1 || parent->children[0].TypeId() != LogicalTypeId::STRUCT ||
		    parent->children[0].children.size() != 2) {
			return nullptr;
		}
		return &parent->children[0].children[1];
	}
	if (type == LogicalTypeId::STRUCT && (name == "struct_extract" || name == "struct_extract_at")) {
		auto index = GetStructFieldIndex(path, *parent);
		return index ? &parent->children[*index] : nullptr;
	}
	return nullptr;
}

//! The leaf the bloom filter of a predicate on a nested column is read from: like the C++ reader, only an equality
//! with a constant or an IN of constants over a single path is checked
const ParquetColumnSchema *GetNestedBloomFilterLeaf(const Expression &predicate, const ParquetColumnSchema &column) {
	auto type = predicate.GetType();
	if ((type == ExpressionType::COMPARE_EQUAL || type == ExpressionType::COMPARE_NOT_DISTINCT_FROM) &&
	    predicate.GetChildCount() == 2) {
		auto left = predicate.GetChild(0);
		auto right = predicate.GetChild(1);
		if (right.GetType() == ExpressionType::VALUE_CONSTANT) {
			return ResolveBloomFilterLeaf(left, column);
		}
		if (left.GetType() == ExpressionType::VALUE_CONSTANT) {
			return ResolveBloomFilterLeaf(right, column);
		}
		return nullptr;
	}
	if (type == ExpressionType::COMPARE_IN && predicate.GetChildCount() > 1) {
		return ResolveBloomFilterLeaf(predicate.GetChild(0), column);
	}
	return nullptr;
}

//! The constant an equality with the column compares to, if the expression is one
std::optional<Value> GetBloomFilterConstant(const Expression &expression,
                                            ParquetBloomFilterHashStrategy hash_strategy) {
	auto type = expression.GetType();
	if ((type != ExpressionType::COMPARE_EQUAL && type != ExpressionType::COMPARE_NOT_DISTINCT_FROM) ||
	    expression.GetChildCount() != 2) {
		return std::nullopt;
	}
	auto left = expression.GetChild(0);
	auto right = expression.GetChild(1);
	std::optional<Expression> column;
	std::optional<Expression> constant;
	if (IsBloomFilterColumn(left, hash_strategy) && right.GetType() == ExpressionType::VALUE_CONSTANT) {
		column = std::move(left);
		constant = std::move(right);
	} else if (IsBloomFilterColumn(right, hash_strategy) && left.GetType() == ExpressionType::VALUE_CONSTANT) {
		column = std::move(right);
		constant = std::move(left);
	} else {
		return std::nullopt;
	}
	auto value = constant->GetConstantValue();
	if (value.IsNull() || !(column->GetReturnType() == value.GetLogicalType())) {
		return std::nullopt;
	}
	return value;
}

//! The candidates of an IN over the column, if the expression is one
std::optional<vector<Value>> GetBloomFilterInConstants(const Expression &expression,
                                                       ParquetBloomFilterHashStrategy hash_strategy) {
	if (expression.GetType() != ExpressionType::COMPARE_IN || expression.GetChildCount() <= 1) {
		return std::nullopt;
	}
	auto column = expression.GetChild(0);
	if (!IsBloomFilterColumn(column, hash_strategy)) {
		return std::nullopt;
	}
	auto column_type = column.GetReturnType();
	vector<Value> result;
	for (idx_t i = 1; i < expression.GetChildCount(); i++) {
		auto child = expression.GetChild(i);
		if (child.GetType() != ExpressionType::VALUE_CONSTANT) {
			return std::nullopt;
		}
		auto value = child.GetConstantValue();
		if (!value.IsNull() && !(column_type == value.GetLogicalType())) {
			return std::nullopt;
		}
		result.push_back(std::move(value));
	}
	return result;
}

bool HasBloomFilterConstants(const Expression &expression, ParquetBloomFilterHashStrategy hash_strategy) {
	if (GetBloomFilterConstant(expression, hash_strategy) || GetBloomFilterInConstants(expression, hash_strategy)) {
		return true;
	}
	switch (expression.GetType()) {
	case ExpressionType::CONJUNCTION_AND:
		for (idx_t i = 0; i < expression.GetChildCount(); i++) {
			if (HasBloomFilterConstants(expression.GetChild(i), hash_strategy)) {
				return true;
			}
		}
		return false;
	case ExpressionType::CONJUNCTION_OR:
		for (idx_t i = 0; i < expression.GetChildCount(); i++) {
			if (!HasBloomFilterConstants(expression.GetChild(i), hash_strategy)) {
				return false;
			}
		}
		return true;
	default:
		return false;
	}
}

bool ApplyBloomFilter(const Expression &expression, const ParquetBloomFilter &bloom_filter,
                      const ParquetColumnSchema &schema, ParquetBloomFilterHashStrategy hash_strategy) {
	if (auto constant = GetBloomFilterConstant(expression, hash_strategy)) {
		return BloomFilterExcludes(bloom_filter, schema, hash_strategy, *constant);
	}
	if (auto constants = GetBloomFilterInConstants(expression, hash_strategy)) {
		// an IN is ruled out only when every candidate is absent
		for (auto &constant : *constants) {
			if (!constant.IsNull() && !BloomFilterExcludes(bloom_filter, schema, hash_strategy, constant)) {
				return false;
			}
		}
		return true;
	}
	switch (expression.GetType()) {
	case ExpressionType::CONJUNCTION_AND:
		for (idx_t i = 0; i < expression.GetChildCount(); i++) {
			if (ApplyBloomFilter(expression.GetChild(i), bloom_filter, schema, hash_strategy)) {
				return true;
			}
		}
		return false;
	case ExpressionType::CONJUNCTION_OR:
		for (idx_t i = 0; i < expression.GetChildCount(); i++) {
			if (!ApplyBloomFilter(expression.GetChild(i), bloom_filter, schema, hash_strategy)) {
				return false;
			}
		}
		return true;
	default:
		return false;
	}
}

//===--------------------------------------------------------------------===//
// Page index
//===--------------------------------------------------------------------===//
bool HasColumnIndex(const duckdb_parquet::ColumnChunk &column_chunk) {
	return column_chunk.__isset.column_index_offset && column_chunk.__isset.column_index_length &&
	       column_chunk.column_index_offset > 0 && column_chunk.column_index_length > 0;
}

bool HasOffsetIndex(const duckdb_parquet::ColumnChunk &column_chunk) {
	return column_chunk.__isset.offset_index_offset && column_chunk.__isset.offset_index_length &&
	       column_chunk.offset_index_offset > 0 && column_chunk.offset_index_length > 0;
}

void ValidateIndexLocation(const ThriftFileTransport &transport, int64_t offset, int32_t length,
                           const char *index_name) {
	if (offset < 0 || length <= 0 || static_cast<idx_t>(offset) + static_cast<idx_t>(length) > transport.GetSize()) {
		Throw<cxx::InvalidInputException>(
		    "Parquet file is corrupt: %s at offset %lld with length %d lies outside the file", index_name,
		    static_cast<long long>(offset), length);
	}
}

bool OffsetIndexIsValid(const duckdb_parquet::OffsetIndex &offset_index, idx_t row_group_num_rows, idx_t file_size,
                        const duckdb_parquet::ColumnChunk &column_chunk) {
	auto &locations = offset_index.page_locations;
	if (locations.empty() || locations[0].first_row_index != 0 || !column_chunk.__isset.meta_data) {
		return false;
	}
	// every page has to lie inside the byte range of its own column chunk
	auto &meta = column_chunk.meta_data;
	int64_t chunk_begin = meta.data_page_offset;
	if (meta.__isset.dictionary_page_offset && meta.dictionary_page_offset >= 4) {
		chunk_begin = std::min(chunk_begin, meta.dictionary_page_offset);
	}
	if (chunk_begin < 0 || meta.total_compressed_size < 0) {
		return false;
	}
	const auto chunk_end = static_cast<idx_t>(chunk_begin) + static_cast<idx_t>(meta.total_compressed_size);
	for (idx_t page_idx = 0; page_idx < locations.size(); page_idx++) {
		auto &location = locations[page_idx];
		if (location.offset <= 0 || location.compressed_page_size <= 0 || location.first_row_index < 0) {
			return false;
		}
		const auto offset = static_cast<idx_t>(location.offset);
		const auto end = offset + static_cast<idx_t>(location.compressed_page_size);
		if (end > file_size || offset < static_cast<idx_t>(chunk_begin) || end > chunk_end) {
			return false;
		}
		if (static_cast<idx_t>(location.first_row_index) >= row_group_num_rows) {
			return false;
		}
		if (page_idx > 0) {
			// pages are stored in row order, so both the rows and the bytes have to increase
			auto &previous = locations[page_idx - 1];
			if (location.first_row_index <= previous.first_row_index) {
				return false;
			}
			if (offset < static_cast<idx_t>(previous.offset) + static_cast<idx_t>(previous.compressed_page_size)) {
				return false;
			}
		}
	}
	return true;
}

bool ColumnIndexIsValid(const duckdb_parquet::ColumnIndex &column_index, idx_t page_count) {
	if (column_index.null_pages.size() != page_count || column_index.min_values.size() != page_count ||
	    column_index.max_values.size() != page_count) {
		return false;
	}
	return !column_index.__isset.null_counts || column_index.null_counts.size() == page_count;
}

ParquetOffsetIndex ConvertOffsetIndex(const duckdb_parquet::OffsetIndex &offset_index) {
	ParquetOffsetIndex result;
	for (auto &location : offset_index.page_locations) {
		result.push_back({static_cast<idx_t>(location.offset), static_cast<idx_t>(location.compressed_page_size),
		                  static_cast<idx_t>(location.first_row_index)});
	}
	return result;
}

//! Which pages of a column chunk may hold a row the predicates of the column match
vector<bool> FilterPages(Context &context, const ParquetColumnSchema &schema,
                         const duckdb_parquet::ColumnIndex &column_index, const vector<const Expression *> &predicates,
                         const ParquetOptions &options, bool can_have_nan) {
	auto &factory = context.GetFactory();
	const auto page_count = column_index.null_pages.size();
	vector<bool> result(page_count, true);
	const bool has_null_count = column_index.__isset.null_counts;
	for (idx_t page_idx = 0; page_idx < page_count; page_idx++) {
		StatsFields fields;
		if (column_index.null_pages[page_idx]) {
			// a page that holds only NULL values
			fields.emplace_back("has_null", Value::Create(factory, true));
			fields.emplace_back("has_no_null", Value::Create(factory, false));
		} else {
			// the bounds of a page are stored like the bounds of a column chunk, but may be truncated
			ParquetStatsBounds bounds;
			bounds.min_value = string(column_index.min_values[page_idx]);
			bounds.max_value = string(column_index.max_values[page_idx]);
			if (has_null_count) {
				bounds.null_count = column_index.null_counts[page_idx];
			}
			fields = TransformParquetStatistics(factory, schema, bounds, options, can_have_nan, nullptr);
			if (has_null_count && column_index.null_counts[page_idx] == 0) {
				fields.emplace_back("has_null", Value::Create(factory, false));
			}
		}
		auto stats = ToStats(factory, schema, RowGroupColumnStats {Value::CreateStruct(factory, fields), false});
		for (auto predicate : predicates) {
			if (RulesOut(predicate->CheckStatistics(context, stats))) {
				result[page_idx] = false;
				break;
			}
		}
	}
	return result;
}

vector<ParquetRowRange> PagesToRowRanges(const ParquetOffsetIndex &offset_index, const vector<bool> &page_may_match,
                                         idx_t row_group_num_rows) {
	vector<ParquetRowRange> result;
	for (idx_t page_idx = 0; page_idx < offset_index.size(); page_idx++) {
		if (!page_may_match[page_idx]) {
			continue;
		}
		const auto begin = offset_index[page_idx].first_row_index;
		const auto end = begin + PageRowCount(offset_index, page_idx, row_group_num_rows);
		if (!result.empty() && result.back().end == begin) {
			// consecutive pages form one range
			result.back().end = end;
		} else {
			result.push_back({begin, end});
		}
	}
	return result;
}

vector<ParquetRowRange> IntersectRowRanges(const vector<ParquetRowRange> &left, const vector<ParquetRowRange> &right) {
	vector<ParquetRowRange> result;
	idx_t left_idx = 0;
	idx_t right_idx = 0;
	while (left_idx < left.size() && right_idx < right.size()) {
		auto &l = left[left_idx];
		auto &r = right[right_idx];
		const auto begin = std::max(l.begin, r.begin);
		const auto end = std::min(l.end, r.end);
		if (begin < end) {
			result.push_back({begin, end});
		}
		// advance the range that ends first
		if (l.end < r.end) {
			left_idx++;
		} else {
			right_idx++;
		}
	}
	return result;
}

//! The leaf column chunks a column of the file reads
void GatherColumnChunks(const ParquetColumnSchema &schema, vector<idx_t> &result) {
	if (schema.children.empty()) {
		result.push_back(schema.column_index);
		return;
	}
	for (auto &child : schema.children) {
		GatherColumnChunks(child, result);
	}
}

//! The predicates of a column whose pages the page index describes
struct PageIndexColumn {
	const ParquetColumnSchema *schema;
	vector<const Expression *> predicates;
};

//! Rules out the pages of a row group the page index proves hold no match (PreparePageIndex)
void PlanPageIndex(Context &context, ParquetFile &file, const ParquetOptions &options,
                   const duckdb_parquet::RowGroup &group, const vector<PageIndexColumn> &filter_columns,
                   const vector<idx_t> &scanned_column_chunks, ParquetRowGroupPlan &plan) {
	const auto row_group_num_rows = static_cast<idx_t>(group.num_rows);
	auto transport = file.CreateTransport();
	auto &trans = *transport;
	ThriftFileProtocol protocol(transport);
	const auto file_size = trans.GetSize();

	vector<const PageIndexColumn *> indexed_columns;
	idx_t column_index_begin = std::numeric_limits<idx_t>::max();
	idx_t column_index_end = 0;
	for (auto &filter_column : filter_columns) {
		auto &column_chunk = group.columns[filter_column.schema->column_index];
		if (!HasColumnIndex(column_chunk) || !HasOffsetIndex(column_chunk)) {
			continue;
		}
		const auto begin = static_cast<idx_t>(column_chunk.column_index_offset);
		column_index_begin = std::min(column_index_begin, begin);
		column_index_end = std::max(column_index_end, begin + static_cast<idx_t>(column_chunk.column_index_length));
		indexed_columns.push_back(&filter_column);
	}
	if (indexed_columns.empty()) {
		return;
	}
	idx_t offset_index_begin = std::numeric_limits<idx_t>::max();
	idx_t offset_index_end = 0;
	for (auto column_chunk_idx : scanned_column_chunks) {
		auto &column_chunk = group.columns[column_chunk_idx];
		if (HasOffsetIndex(column_chunk)) {
			offset_index_begin = std::min(offset_index_begin, static_cast<idx_t>(column_chunk.offset_index_offset));
			offset_index_end = std::max(offset_index_end, static_cast<idx_t>(column_chunk.offset_index_offset) +
			                                                  static_cast<idx_t>(column_chunk.offset_index_length));
		}
	}
	if (column_index_end > file_size || offset_index_end > file_size) {
		Throw<cxx::InvalidInputException>(
		    "Failed to read file \"%s\": metadata is corrupt. Page index lies outside the file", file.GetPath());
	}
	trans.Prefetch(column_index_begin, column_index_end - column_index_begin);

	duckdb_parquet::ParquetArena arena;
	vector<vector<bool>> page_may_match(indexed_columns.size());
	bool any_page_pruned = false;
	for (idx_t i = 0; i < indexed_columns.size(); i++) {
		auto &schema = *indexed_columns[i]->schema;
		auto &column_chunk = group.columns[schema.column_index];
		duckdb_parquet::ColumnIndex column_index(arena);
		ValidateIndexLocation(trans, column_chunk.column_index_offset, column_chunk.column_index_length, "ColumnIndex");
		trans.SetLocation(static_cast<idx_t>(column_chunk.column_index_offset));
		column_index.read(&protocol);
		if (!ColumnIndexIsValid(column_index, column_index.null_pages.size())) {
			continue;
		}
		bool can_have_nan = options.can_have_nan;
		if (column_chunk.__isset.meta_data && column_chunk.meta_data.__isset.statistics) {
			can_have_nan =
			    StatsCanHaveNaN(ParquetStatsBounds::FromStatistics(column_chunk.meta_data.statistics), can_have_nan);
		}
		page_may_match[i] =
		    FilterPages(context, schema, column_index, indexed_columns[i]->predicates, options, can_have_nan);
		for (auto may_match : page_may_match[i]) {
			any_page_pruned = any_page_pruned || !may_match;
		}
	}
	trans.ClearPrefetch();
	if (!any_page_pruned) {
		// every page may match: the OffsetIndex is not needed
		return;
	}

	// the OffsetIndexes are read with one read, not with the small reads of the Thrift parser
	if (offset_index_end > 0) {
		trans.Prefetch(offset_index_begin, offset_index_end - offset_index_begin);
	}
	for (auto column_chunk_idx : scanned_column_chunks) {
		auto &column_chunk = group.columns[column_chunk_idx];
		if (!HasOffsetIndex(column_chunk) || plan.offset_indexes.count(column_chunk_idx)) {
			continue;
		}
		duckdb_parquet::OffsetIndex offset_index(arena);
		ValidateIndexLocation(trans, column_chunk.offset_index_offset, column_chunk.offset_index_length, "OffsetIndex");
		trans.SetLocation(static_cast<idx_t>(column_chunk.offset_index_offset));
		offset_index.read(&protocol);
		if (!OffsetIndexIsValid(offset_index, row_group_num_rows, file_size, column_chunk)) {
			continue;
		}
		plan.offset_indexes.emplace(column_chunk_idx, ConvertOffsetIndex(offset_index));
	}

	// the rows that may match are the rows of the pages that may match, intersected over the filter columns
	bool first = true;
	vector<ParquetRowRange> row_ranges;
	for (idx_t i = 0; i < indexed_columns.size(); i++) {
		auto entry = plan.offset_indexes.find(indexed_columns[i]->schema->column_index);
		if (entry == plan.offset_indexes.end() || page_may_match[i].size() != entry->second.size()) {
			continue;
		}
		auto column_ranges = PagesToRowRanges(entry->second, page_may_match[i], row_group_num_rows);
		row_ranges = first ? std::move(column_ranges) : IntersectRowRanges(row_ranges, column_ranges);
		first = false;
	}
	if (first) {
		plan.offset_indexes.clear();
		return;
	}
	idx_t rows_kept = 0;
	for (auto &range : row_ranges) {
		rows_kept += range.end - range.begin;
	}
	if (rows_kept == row_group_num_rows) {
		plan.offset_indexes.clear();
		return;
	}
	plan.rows_skipped_by_pages = row_group_num_rows - rows_kept;
	if (row_ranges.empty()) {
		// no page of the row group can hold a match
		plan.skip = true;
		plan.offset_indexes.clear();
		return;
	}
	plan.row_ranges = std::move(row_ranges);
	plan.page_index_active = true;
}

} // namespace

idx_t PageRowCount(const ParquetOffsetIndex &offset_index, idx_t page_idx, idx_t chunk_rows) {
	const auto begin = offset_index[page_idx].first_row_index;
	const auto end = page_idx + 1 < offset_index.size() ? offset_index[page_idx + 1].first_row_index : chunk_rows;
	return end - begin;
}

std::shared_ptr<ParquetScanPredicates> GetParquetScanPredicates(TableFunction::InitGlobalInput &input,
                                                                ParquetFile &file) {
	auto &context = input.GetContext();
	auto &columns = file.GetRootSchema().children;
	auto result = std::make_shared<ParquetScanPredicates>();
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		// the statistics of a row group, and its page index, describe one column at a time
		if (input.GetFilterColumns(i).size() != 1) {
			continue;
		}
		idx_t column = 0;
		auto expression = input.GetFilter(i, column);
		auto column_id = input.GetColumnIndex(column);
		if (TableFunction::IsVirtualColumn(column_id)) {
			if (!IsFileRowGroupNumberColumn(column_id) &&
			    (TableFunction::IsCustomVirtualColumn(column_id) ||
			     TableFunction::GetVirtualColumn(column_id) != TableFunction::VirtualColumn::FILE_ROW_NUMBER)) {
				continue;
			}
		} else if (column_id >= columns.size()) {
			continue;
		}
		const bool dynamic = input.GetFilterRefusal(i) == TableFunction::FilterRefusal::DYNAMIC;
		result->predicates.push_back({std::move(expression), column_id, dynamic});
	}
	if (result->predicates.empty()) {
		return nullptr;
	}
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto column_id = input.GetColumnIndex(i);
		if (!TableFunction::IsVirtualColumn(column_id) && column_id < columns.size()) {
			GatherColumnChunks(columns[column_id], result->scanned_column_chunks);
		}
	}
	result->use_page_index =
	    GetBooleanSetting(context, "parquet_use_page_index", true) && !file.GetMetadata().encrypted;
	result->interval_bloom_filter_version = file.GetIntervalBloomFilterVersion();
	return result;
}

namespace {

//! The statistics of the columns of a row group the predicates read, computed once per column
class RowGroupPredicateStats {
public:
	RowGroupPredicateStats(Context &context, ParquetFile &file, const ParquetOptions &options, idx_t row_group_idx,
	                       idx_t row_group_first_row)
	    : context(context), file(file), options(options), row_group_idx(row_group_idx),
	      row_group_first_row(row_group_first_row) {
	}

	FilterPropagateResult Check(const ParquetScanPredicate &predicate) {
		auto entry = column_stats.find(predicate.column_id);
		if (entry == column_stats.end()) {
			entry = column_stats.emplace(predicate.column_id, ColumnStats()).first;
			entry->second.stats = Compute(predicate.column_id, entry->second.storage);
		}
		if (!entry->second.stats) {
			return FilterPropagateResult::NO_PRUNING_POSSIBLE;
		}
		auto result = predicate.expression.CheckStatistics(context, *entry->second.stats);
		if (result != FilterPropagateResult::NO_PRUNING_POSSIBLE ||
		    TableFunction::IsVirtualColumn(predicate.column_id)) {
			return result;
		}
		// [min, NaN] holds values neither domain of a floating point column has: each is checked on its own
		auto &schema = file.GetRootSchema().children[predicate.column_id];
		auto domains = GetRowGroupFloatDomainStats(context.GetFactory(), schema,
		                                           file.GetFileMetadata().row_groups[row_group_idx], options);
		if (!domains) {
			return result;
		}
		auto bounds_result = predicate.expression.CheckStatistics(context, domains->bounds);
		auto nan_result = predicate.expression.CheckStatistics(context, domains->nan);
		return bounds_result == nan_result ? bounds_result : FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}

private:
	struct ColumnStats {
		//! The statistics, in `storage` or in the file's cache: nullptr when there are none
		const cxx::Stats *stats = nullptr;
		std::optional<cxx::Stats> storage;
	};

	const cxx::Stats *Compute(idx_t column_id, std::optional<cxx::Stats> &storage) {
		auto &factory = context.GetFactory();
		auto &group = file.GetFileMetadata().row_groups[row_group_idx];
		if (IsFileRowGroupNumberColumn(column_id)) {
			// the scan emits the index of the row group in the file as file_row_group_number
			storage = GetRowGroupNumberStats(factory, row_group_idx);
			return &*storage;
		}
		if (TableFunction::IsVirtualColumn(column_id)) {
			storage = GetRowNumberStats(factory, row_group_first_row,
			                            row_group_first_row + static_cast<idx_t>(group.num_rows));
			return &*storage;
		}
		auto &schema = file.GetRootSchema().children[column_id];
		return GetRowGroupStats(factory, file, schema, row_group_idx, options, storage);
	}

private:
	Context &context;
	ParquetFile &file;
	const ParquetOptions &options;
	idx_t row_group_idx;
	idx_t row_group_first_row;
	//! Nodes are stable, so a pointer into an entry's storage stays valid
	std::unordered_map<idx_t, ColumnStats> column_stats;
};

} // namespace

ParquetRowGroupPlan PlanParquetRowGroup(Context &context, ParquetFile &file, const ParquetOptions &options,
                                        const ParquetScanPredicates &scan, idx_t row_group_idx,
                                        idx_t row_group_first_row) {
	auto &predicates = scan.predicates;
	auto &group = file.GetFileMetadata().row_groups[row_group_idx];
	ParquetRowGroupPlan row_group_plan;
	if (group.num_rows <= 0) {
		return row_group_plan;
	}
	// the statistics of every filter column first
	vector<FilterPropagateResult> results;
	RowGroupPredicateStats stats(context, file, options, row_group_idx, row_group_first_row);
	const auto *static_results = scan.static_results.empty() ? nullptr : &scan.static_results[row_group_idx];
	for (idx_t i = 0; i < predicates.size(); i++) {
		auto &predicate = predicates[i];
		auto result = static_results && !predicate.dynamic ? (*static_results)[i] : stats.Check(predicate);
		if (RulesOut(result)) {
			row_group_plan.skip = true;
			return row_group_plan;
		}
		results.push_back(result);
	}
	row_group_plan.statistics_results = std::move(results);
	row_group_plan.io_pending = !predicates.empty();
	return row_group_plan;
}

bool PredicatesRuleOut(Context &context, ParquetFile &file, const ParquetOptions &options,
                       const ParquetScanPredicates &scan, idx_t row_group_idx, idx_t row_group_first_row) {
	if (file.GetFileMetadata().row_groups[row_group_idx].num_rows <= 0) {
		return false;
	}
	RowGroupPredicateStats stats(context, file, options, row_group_idx, row_group_first_row);
	for (auto &predicate : scan.predicates) {
		// the claim already checked the others, whose values do not change
		if (predicate.dynamic && RulesOut(stats.Check(predicate))) {
			return true;
		}
	}
	return false;
}

namespace {

//! The bloom filter of a column chunk as it lies in the file, when the metadata says where
bool BloomFilterRange(const duckdb_parquet::ColumnMetaData &meta_data, idx_t file_size, idx_t &offset, idx_t &length) {
	if (!meta_data.__isset.bloom_filter_offset || !meta_data.__isset.bloom_filter_length ||
	    meta_data.bloom_filter_offset <= 0 || meta_data.bloom_filter_length <= 0) {
		return false;
	}
	offset = static_cast<idx_t>(meta_data.bloom_filter_offset);
	length = static_cast<idx_t>(meta_data.bloom_filter_length);
	return offset < file_size && length <= file_size - offset;
}

//! The coalesced reads of the bloom filters of column chunk `column_index` in the row groups the statistics of the
//! predicate do not rule out, as the C++ reader plans them: adjacent filters merge up to a share of the bytes per
//! thread, and nothing is coalesced past the memory budget
std::unordered_map<idx_t, std::shared_ptr<ParquetReadHead>>
PlanBloomFilterReads(ParquetFile &file, const vector<vector<FilterPropagateResult>> &static_results,
                     idx_t predicate_idx, idx_t column_index, const ParquetBloomFilterReads &reads) {
	struct Range {
		idx_t offset;
		idx_t length;
		idx_t row_group;
	};
	//! As the C++ reader's PrefetchCostModel::GAP_MAX: the most bytes of bloom filters read together
	constexpr idx_t MAXIMUM_COALESCED_BYTES = 32ULL << 20;
	std::unordered_map<idx_t, std::shared_ptr<ParquetReadHead>> result;
	auto &row_groups = file.GetFileMetadata().row_groups;
	const auto file_size = file.GetFileSize();
	vector<Range> ranges;
	idx_t filter_bytes = 0;
	idx_t largest_filter = 0;
	idx_t first_row = 0;
	for (idx_t g = 0; g < row_groups.size(); g++) {
		auto &group = row_groups[g];
		const auto group_first_row = first_row;
		first_row += group.num_rows > 0 ? static_cast<idx_t>(group.num_rows) : 0;
		if (column_index >= group.columns.size() || !group.columns[column_index].__isset.meta_data ||
		    group.num_rows <= 0) {
			continue;
		}
		idx_t offset;
		idx_t length;
		if (!BloomFilterRange(group.columns[column_index].meta_data, file_size, offset, length)) {
			continue;
		}
		auto &results = static_results[g];
		if (std::any_of(results.begin(), results.end(), RulesOut) ||
		    results[predicate_idx] != FilterPropagateResult::NO_PRUNING_POSSIBLE) {
			continue;
		}
		if (length > MAXIMUM_COALESCED_BYTES - filter_bytes) {
			return result;
		}
		filter_bytes += length;
		largest_filter = std::max(largest_filter, length);
		ranges.push_back({offset, length, g});
	}
	std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) { return a.offset < b.offset; });
	const auto concurrency = std::max<idx_t>(1, std::min<idx_t>(reads.concurrency, ranges.size()));
	const auto group_size = std::max(largest_filter, (filter_bytes + concurrency - 1) / concurrency);
	struct Head {
		idx_t start;
		idx_t end;
		vector<idx_t> row_groups;
	};
	vector<Head> heads;
	for (auto &range : ranges) {
		const auto end = range.offset + range.length;
		if (!heads.empty()) {
			auto &last = heads.back();
			// the bytes of the filters themselves are no gap: only the bytes between two of them are
			if (range.offset <= last.end + reads.accepted_column_gap &&
			    std::max(last.end, end) - last.start <= group_size) {
				last.end = std::max(last.end, end);
				last.row_groups.push_back(range.row_group);
				continue;
			}
		}
		heads.push_back({range.offset, end, {range.row_group}});
	}
	for (auto &head : heads) {
		auto read = std::make_shared<ParquetReadHead>(head.start, head.end - head.start);
		for (auto row_group : head.row_groups) {
			result.emplace(row_group, read);
		}
	}
	return result;
}

//! The leaf column whose bloom filters a predicate can be checked against, and how its values are hashed: nullptr
//! when there is none
const ParquetColumnSchema *GetBloomFilterColumn(ParquetFile &file, const ParquetOptions &options,
                                                const ParquetScanPredicates &scan,
                                                const ParquetScanPredicate &predicate,
                                                std::optional<ParquetBloomFilterHashStrategy> &hash_strategy) {
	if (TableFunction::IsVirtualColumn(predicate.column_id)) {
		return nullptr;
	}
	const ParquetColumnSchema *leaf = &file.GetRootSchema().children[predicate.column_id];
	if (!leaf->children.empty()) {
		leaf = GetNestedBloomFilterLeaf(predicate.expression, *leaf);
	}
	if (!leaf || leaf->schema_type != ParquetColumnSchemaType::COLUMN || !leaf->children.empty()) {
		return nullptr;
	}
	if (leaf->TypeId() == LogicalTypeId::VARCHAR && options.utf8_validation != ParquetUtf8Validation::STRICT_UTF8) {
		// a repaired value is not the value the bloom filter hashed
		return nullptr;
	}
	hash_strategy = GetBloomFilterHashStrategy(*leaf, scan.interval_bloom_filter_version);
	if (!hash_strategy || !HasBloomFilterConstants(predicate.expression, *hash_strategy)) {
		return nullptr;
	}
	return leaf;
}

} // namespace

void PlanParquetBloomFilterReads(Context &context, ParquetFile &file, const ParquetOptions &options,
                                 ParquetScanPredicates &scan, ParquetBloomFilterReads &reads) {
	if (!reads.enabled) {
		return;
	}
	auto &predicates = scan.predicates;
	auto &row_groups = file.GetFileMetadata().row_groups;
	const auto file_size = file.GetFileSize();
	vector<std::pair<idx_t, idx_t>> columns;
	for (idx_t i = 0; i < predicates.size(); i++) {
		std::optional<ParquetBloomFilterHashStrategy> hash_strategy;
		auto leaf = GetBloomFilterColumn(file, options, scan, predicates[i], hash_strategy);
		if (!leaf) {
			continue;
		}
		const bool has_filters =
		    std::any_of(row_groups.begin(), row_groups.end(), [&](const duckdb_parquet::RowGroup &group) {
			    idx_t offset;
			    idx_t length;
			    return leaf->column_index < group.columns.size() &&
			           group.columns[leaf->column_index].__isset.meta_data &&
			           BloomFilterRange(group.columns[leaf->column_index].meta_data, file_size, offset, length);
		    });
		if (has_filters) {
			columns.emplace_back(i, leaf->column_index);
		}
	}
	if (columns.empty()) {
		return;
	}
	// the statistics of every row group, checked once: the claims use them too
	idx_t first_row = 0;
	scan.static_results.resize(row_groups.size());
	for (idx_t g = 0; g < row_groups.size(); g++) {
		const bool empty = row_groups[g].num_rows <= 0;
		RowGroupPredicateStats stats(context, file, options, g, first_row);
		first_row += empty ? 0 : static_cast<idx_t>(row_groups[g].num_rows);
		auto &results = scan.static_results[g];
		for (auto &predicate : predicates) {
			// an empty row group is never claimed, and its statistics are not read
			const bool check = !empty && !predicate.dynamic;
			results.push_back(check ? stats.Check(predicate) : FilterPropagateResult::NO_PRUNING_POSSIBLE);
		}
	}
	for (auto &column : columns) {
		reads.planned.emplace(column.first,
		                      PlanBloomFilterReads(file, scan.static_results, column.first, column.second, reads));
	}
}

void FinishParquetRowGroupPlan(Context &context, ParquetFile &file, const ParquetOptions &options,
                               const ParquetScanPredicates &scan, idx_t row_group_idx,
                               ParquetRowGroupPlan &row_group_plan, ParquetBloomFilterReads *bloom_reads) {
	auto &columns = file.GetRootSchema().children;
	auto &predicates = scan.predicates;
	auto &group = file.GetFileMetadata().row_groups[row_group_idx];
	row_group_plan.io_pending = false;
	auto &results = row_group_plan.statistics_results;
	// the bloom filters of the columns the statistics could not rule out
	for (idx_t i = 0; i < predicates.size(); i++) {
		auto &predicate = predicates[i];
		if (results[i] != FilterPropagateResult::NO_PRUNING_POSSIBLE) {
			continue;
		}
		std::optional<ParquetBloomFilterHashStrategy> hash_strategy;
		auto leaf = GetBloomFilterColumn(file, options, scan, predicate, hash_strategy);
		if (!leaf || leaf->column_index >= group.columns.size()) {
			continue;
		}
		auto &schema = *leaf;
		auto &column_chunk = group.columns[schema.column_index];
		if (!column_chunk.__isset.meta_data) {
			continue;
		}
		std::shared_ptr<ParquetReadHead> head;
		if (bloom_reads && bloom_reads->enabled) {
			// planned as the scan started (PlanParquetBloomFilterReads): only the claim of a read holds the lock
			std::lock_guard<std::mutex> guard(bloom_reads->lock);
			auto planned = bloom_reads->planned.find(i);
			if (planned != bloom_reads->planned.end()) {
				auto entry = planned->second.find(row_group_idx);
				if (entry != planned->second.end()) {
					// a row group is claimed once: the read lives on in the threads that use it
					head = std::move(entry->second);
					planned->second.erase(entry);
				}
			}
		}
		auto bloom_filter = ReadBloomFilter(&context, file, column_chunk.meta_data, group.ordinal,
		                                    static_cast<int16_t>(schema.column_index), head);
		if (bloom_filter && ApplyBloomFilter(predicate.expression, *bloom_filter, schema, *hash_strategy)) {
			row_group_plan.skip = true;
			return;
		}
	}
	if (!scan.use_page_index) {
		return;
	}
	// the statistics could not rule the row group out - the page index may still rule out pages
	vector<PageIndexColumn> filter_columns;
	for (auto &predicate : predicates) {
		if (TableFunction::IsVirtualColumn(predicate.column_id)) {
			continue;
		}
		auto &schema = columns[predicate.column_id];
		if (schema.schema_type != ParquetColumnSchemaType::COLUMN || !schema.children.empty() ||
		    schema.max_repeat != 0 || schema.column_index >= group.columns.size()) {
			continue;
		}
		auto entry = std::find_if(filter_columns.begin(), filter_columns.end(),
		                          [&](const PageIndexColumn &column) { return column.schema == &schema; });
		if (entry == filter_columns.end()) {
			filter_columns.push_back({&schema, {}});
			entry = filter_columns.end() - 1;
		}
		entry->predicates.push_back(&predicate.expression);
	}
	if (filter_columns.empty()) {
		return;
	}
	try {
		PlanPageIndex(context, file, options, group, filter_columns, scan.scanned_column_chunks, row_group_plan);
	} catch (const cxx::InterruptException &) {
		throw;
	} catch (const cxx::OutOfMemoryException &) {
		throw;
	} catch (const cxx::InternalException &) {
		throw;
	} catch (std::exception &) {
		// a page index that cannot be read or evaluated is ignored: the row group is read as if it had none
		row_group_plan = ParquetRowGroupPlan();
	}
}

} // namespace parquet_v2
} // namespace duckdb
