#include "duckdb/common/multi_file/multi_file_file_values.hpp"

#include "duckdb/common/multi_file/multi_file_column_mapper.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_states.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/multi_file/table_function_query_filter.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"

#include <algorithm>

namespace duckdb {

static const Value &GetOption(const OpenFileInfo &file, const char *name) {
	D_ASSERT(MultiFileFileValues::HasOption(file, name));
	return file.extended_info->options.find(name)->second;
}

// a VARIANT stores a MAP as a list of key/value structs: restore the given number of nested map levels
static Value RestoreVariantMap(const Value &value, idx_t map_levels) {
	if (map_levels == 0 || value.IsNull() || value.type().id() != LogicalTypeId::LIST) {
		return value;
	}
	auto &entry_type = ListType::GetChildType(value.type());
	// an empty MAP is stored without its entry type
	if (entry_type.id() == LogicalTypeId::VARIANT && ListValue::GetChildren(value).empty()) {
		return Value::MAP(LogicalType::VARCHAR, LogicalType::VARIANT(), vector<Value>(), vector<Value>());
	}
	if (entry_type.id() != LogicalTypeId::STRUCT || StructType::GetChildCount(entry_type) != 2 ||
	    StructType::GetChildName(entry_type, 0).GetIdentifierName() != "key" ||
	    StructType::GetChildName(entry_type, 1).GetIdentifierName() != "value") {
		return value;
	}
	vector<Value> keys;
	vector<Value> values;
	for (auto &entry : ListValue::GetChildren(value)) {
		auto &key_value = StructValue::GetChildren(entry);
		keys.push_back(key_value[0]);
		values.push_back(RestoreVariantMap(key_value[1], map_levels - 1));
	}
	auto value_type = values.empty() ? StructType::GetChildType(entry_type, 1) : values[0].type();
	for (auto &entry_value : values) {
		if (entry_value.type() != value_type) {
			return value;
		}
	}
	return Value::MAP(StructType::GetChildType(entry_type, 0), value_type, std::move(keys), std::move(values));
}

static Value UnpackVariant(const Value &value) {
	if (value.type().id() == LogicalTypeId::VARIANT && !value.IsNull()) {
		return VariantValue::GetValue(value);
	}
	return value;
}

case_insensitive_map_t<Value> MultiFileFileValues::GetColumnValues(const OpenFileInfo &file) {
	case_insensitive_map_t<Value> result;
	if (!HasOption(file, COLUMN_VALUES_OPTION)) {
		return result;
	}
	auto values = RestoreVariantMap(UnpackVariant(GetOption(file, COLUMN_VALUES_OPTION)), 1);
	auto &type = values.type();
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		auto &children = StructValue::GetChildren(values);
		for (idx_t i = 0; i < children.size(); i++) {
			result[StructType::GetChildName(type, i).GetIdentifierName()] = UnpackVariant(children[i]);
		}
		break;
	}
	case LogicalTypeId::MAP: {
		for (auto &entry : MapValue::GetChildren(values)) {
			auto &key_value = StructValue::GetChildren(entry);
			if (key_value[0].IsNull()) {
				throw InvalidInputException("The %s of file \"%s\" cannot have a NULL column name",
				                            COLUMN_VALUES_OPTION, file.path);
			}
			result[key_value[0].ToString()] = UnpackVariant(key_value[1]);
		}
		break;
	}
	default:
		throw InvalidInputException("The %s of file \"%s\" must be a STRUCT or a MAP of column name to value, not %s",
		                            COLUMN_VALUES_OPTION, file.path, type.ToString());
	}
	return result;
}

bool MultiFileFileValues::HasColumnValue(const OpenFileInfo &file, const Identifier &column) {
	if (!HasOption(file, COLUMN_VALUES_OPTION)) {
		return false;
	}
	auto values = GetColumnValues(file);
	return values.find(column.GetIdentifierName()) != values.end();
}

Value MultiFileFileValues::CastColumnValue(ClientContext &context, const OpenFileInfo &file, const string &column,
                                           const Value &value, const LogicalType &type) {
	if (value.type() == type) {
		return value;
	}
	string error;
	auto result = value.TryCastAs(context, type, &error);
	if (!result) {
		throw InvalidInputException("The %s of file \"%s\" give the value %s for column \"%s\", which cannot be cast "
		                            "to its type %s",
		                            COLUMN_VALUES_OPTION, file.path, value.ToSQLString(), column, type.ToString());
	}
	return std::move(*result);
}

static void ClearFieldIds(vector<MultiFileColumnDefinition> &columns) {
	for (auto &column : columns) {
		column.identifier = Value();
		ClearFieldIds(column.children);
	}
}

void MultiFileFileValues::ApplyFieldIds(BaseFileReader &reader) {
	if (HasOption(reader.file, REPLACE_FIELD_IDS_OPTION)) {
		auto replace = UnpackVariant(GetOption(reader.file, REPLACE_FIELD_IDS_OPTION));
		if (replace.type().id() != LogicalTypeId::BOOLEAN) {
			throw InvalidInputException("The %s of file \"%s\" must be a BOOLEAN, not %s", REPLACE_FIELD_IDS_OPTION,
			                            reader.file.path, replace.type().ToString());
		}
		if (BooleanValue::Get(replace)) {
			ClearFieldIds(reader.columns);
		}
	}
	if (!HasOption(reader.file, FIELD_IDS_OPTION)) {
		return;
	}
	auto field_ids = RestoreVariantMap(UnpackVariant(GetOption(reader.file, FIELD_IDS_OPTION)), 1);
	if (field_ids.type().id() != LogicalTypeId::MAP ||
	    MapType::KeyType(field_ids.type()).id() != LogicalTypeId::VARCHAR ||
	    !MapType::ValueType(field_ids.type()).IsIntegral()) {
		throw InvalidInputException("The %s of file \"%s\" must be a MAP of column path to field id (MAP(VARCHAR, "
		                            "INTEGER)), not %s",
		                            FIELD_IDS_OPTION, reader.file.path, field_ids.type().ToString());
	}
	for (auto &entry : MapValue::GetChildren(field_ids)) {
		auto &key_value = StructValue::GetChildren(entry);
		if (key_value[0].IsNull() || key_value[1].IsNull()) {
			throw InvalidInputException("The %s of file \"%s\" cannot have a NULL column path or field id",
			                            FIELD_IDS_OPTION, reader.file.path);
		}
		auto &key = StringValue::Get(key_value[0]);
		auto path = MultiFileOptions::ParseColumnPath(key, FIELD_IDS_OPTION);
		// a path the file does not have names nothing: the file lacks the column
		auto columns = &reader.columns;
		optional_ptr<MultiFileColumnDefinition> column;
		for (auto &component : path) {
			column = nullptr;
			for (auto &candidate : *columns) {
				if (StringUtil::CIEquals(candidate.name.GetIdentifierName(), component)) {
					column = &candidate;
					break;
				}
			}
			if (!column) {
				break;
			}
			columns = &column->children;
		}
		// the field id the file gives a column wins
		if (column && column->identifier.IsNull()) {
			column->identifier = Value::INTEGER(key_value[1].GetValue<int32_t>());
		}
	}
}

optional_idx MultiFileFileValues::GetRowCount(const OpenFileInfo &file) {
	if (!HasOption(file, ROW_COUNT_OPTION)) {
		return optional_idx();
	}
	auto &value = GetOption(file, ROW_COUNT_OPTION);
	string error;
	auto count = UnpackVariant(value).DefaultTryCastAs(LogicalType::UBIGINT, &error);
	if (!count || count->IsNull()) {
		throw InvalidInputException("The %s of file \"%s\" must be a number of rows, not %s", ROW_COUNT_OPTION,
		                            file.path, value.ToSQLString());
	}
	return UBigIntValue::Get(*count);
}

unique_ptr<BaseStatistics> MultiFileFileValues::GetColumnStatistics(ClientContext &context, const OpenFileInfo &file,
                                                                    const Identifier &column, const LogicalType &type,
                                                                    optional_ptr<bool> has_nan) {
	if (!HasOption(file, COLUMN_STATISTICS_OPTION)) {
		return nullptr;
	}
	MultiFileOptions file_options;
	file_options.SetColumnStatistics(context.GetContext(), Identifier(COLUMN_STATISTICS_OPTION),
	                                 RestoreVariantMap(UnpackVariant(GetOption(file, COLUMN_STATISTICS_OPTION)), 2));
	return file_options.GetColumnStatistics(context.GetContext(), column, type, has_nan);
}

optional_ptr<const MultiFileColumnDefinition>
MultiFileFileValues::GetColumn(const MultiFileOptions &options, const vector<MultiFileColumnDefinition> &columns,
                               column_t column_id) {
	if (IsVirtualColumn(column_id)) {
		return options.GetDeclaredVirtualColumn(column_id);
	}
	if (column_id >= columns.size()) {
		return nullptr;
	}
	return &columns[column_id];
}

static void VerifyColumnValueNames(const OpenFileInfo &file, const case_insensitive_map_t<Value> &values,
                                   const MultiFileOptions &options,
                                   const vector<MultiFileColumnDefinition> &global_columns) {
	for (auto &entry : values) {
		bool found = false;
		for (auto &column : global_columns) {
			if (StringUtil::CIEquals(column.name.GetIdentifierName(), entry.first)) {
				found = true;
				break;
			}
		}
		for (idx_t i = 0; !found && i < options.virtual_columns.size(); i++) {
			found = StringUtil::CIEquals(options.virtual_columns[i].name.GetIdentifierName(), entry.first);
		}
		if (!found) {
			throw InvalidInputException("The %s of file \"%s\" give a value for \"%s\", which is not a column of the "
			                            "scan - nor a column declared by virtual_columns",
			                            MultiFileFileValues::COLUMN_VALUES_OPTION, file.path, entry.first);
		}
	}
}

void MultiFileFileValues::AddConstants(ClientContext &context, MultiFileReaderData &reader_data,
                                       const MultiFileOptions &options,
                                       const vector<MultiFileColumnDefinition> &global_columns,
                                       const vector<ColumnIndex> &global_column_ids) {
	auto &file = reader_data.reader->file;
	const bool has_values = HasOption(file, COLUMN_VALUES_OPTION);
	if (!has_values && options.virtual_columns.empty()) {
		return;
	}
	auto values = GetColumnValues(file);
	VerifyColumnValueNames(file, values, options, global_columns);
	for (idx_t i = 0; i < global_column_ids.size(); i++) {
		auto &column_id = global_column_ids[i];
		auto column = GetColumn(options, global_columns, column_id.GetPrimaryIndex());
		if (!column) {
			continue;
		}
		auto &name = column->name.GetIdentifierName();
		auto entry = values.find(name);
		MultiFileComputedColumn computed;
		if (IsVirtualColumn(column_id.GetPrimaryIndex()) &&
		    options.GetComputedVirtualColumn(name, computed.add_file_row_number, computed.file_field_id)) {
			// the column is computed per row: the value of the file is the base of the computation
			computed.base = entry == values.end() ? Value(column->type)
			                                      : CastColumnValue(context, file, name, entry->second, column->type);
			reader_data.computed_columns[column_id.GetPrimaryIndex()] = std::move(computed);
			continue;
		}
		if (entry == values.end()) {
			if (IsVirtualColumn(column_id.GetPrimaryIndex())) {
				// a declared virtual column the file gives no value for is NULL
				reader_data.constant_map.Add(MultiFileGlobalIndex(i), Value(column->type));
			}
			continue;
		}
		if (column_id.HasChildren()) {
			throw NotImplementedException(
			    "The %s of file \"%s\" give a value for column \"%s\", of which the scan only "
			    "reads a part - which is not supported",
			    COLUMN_VALUES_OPTION, file.path, name);
		}
		auto &type = column_id.HasType() ? column_id.GetScanType() : column->type;
		reader_data.constant_map.Add(MultiFileGlobalIndex(i),
		                             CastColumnValue(context, file, name, entry->second, type));
	}
}

//! The column defaults of a file, by column name
static case_insensitive_map_t<Value> GetColumnDefaults(const OpenFileInfo &file) {
	case_insensitive_map_t<Value> result;
	auto option = MultiFileFileValues::COLUMN_DEFAULTS_OPTION;
	auto defaults = RestoreVariantMap(UnpackVariant(GetOption(file, option)), 1);
	auto &type = defaults.type();
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		auto &children = StructValue::GetChildren(defaults);
		for (idx_t i = 0; i < children.size(); i++) {
			result[StructType::GetChildName(type, i).GetIdentifierName()] = UnpackVariant(children[i]);
		}
		break;
	}
	case LogicalTypeId::MAP: {
		for (auto &entry : MapValue::GetChildren(defaults)) {
			auto &key_value = StructValue::GetChildren(entry);
			if (key_value[0].IsNull()) {
				throw InvalidInputException("The %s of file \"%s\" cannot have a NULL column name", option, file.path);
			}
			result[key_value[0].ToString()] = UnpackVariant(key_value[1]);
		}
		break;
	}
	default:
		throw InvalidInputException("The %s of file \"%s\" must be a STRUCT or a MAP of column name to value, not %s",
		                            option, file.path, type.ToString());
	}
	return result;
}

//! Whether the file of a reader has a column of the scan, as the column mapper finds it
static bool FileHasColumn(MultiFileColumnMappingMode mapping, const vector<MultiFileColumnDefinition> &local_columns,
                          const MultiFileColumnDefinition &column) {
	if (mapping == MultiFileColumnMappingMode::BY_FIELD_ID) {
		if (column.identifier.IsNull() || column.identifier.type().id() != LogicalTypeId::INTEGER) {
			return false;
		}
		auto field_id = column.GetIdentifierFieldId();
		for (auto &local : local_columns) {
			if (!local.identifier.IsNull() && local.identifier.type().id() == LogicalTypeId::INTEGER &&
			    local.GetIdentifierFieldId() == field_id) {
				return true;
			}
		}
		return false;
	}
	auto name = column.GetIdentifierName();
	for (auto &local : local_columns) {
		if (StringUtil::CIEquals(local.name.GetIdentifierName(), name)) {
			return true;
		}
	}
	return false;
}

void MultiFileFileValues::AddColumnDefaults(ClientContext &context, MultiFileReaderData &reader_data,
                                            const MultiFileOptions &options, MultiFileColumnMappingMode mapping,
                                            const vector<MultiFileColumnDefinition> &global_columns,
                                            const vector<ColumnIndex> &global_column_ids) {
	auto &file = reader_data.reader->file;
	if (!HasOption(file, COLUMN_DEFAULTS_OPTION)) {
		return;
	}
	auto defaults = GetColumnDefaults(file);
	for (auto &entry : defaults) {
		bool found = false;
		for (auto &column : global_columns) {
			found = found || StringUtil::CIEquals(column.name.GetIdentifierName(), entry.first);
		}
		if (!found) {
			throw InvalidInputException("The %s of file \"%s\" give a value for \"%s\", which is not a column of the "
			                            "scan",
			                            COLUMN_DEFAULTS_OPTION, file.path, entry.first);
		}
	}
	unordered_set<idx_t> constant_columns;
	for (auto &entry : reader_data.constant_map) {
		constant_columns.insert(entry.column_idx.GetIndex());
	}
	auto &local_columns = reader_data.reader->GetColumns();
	for (idx_t i = 0; i < global_column_ids.size(); i++) {
		auto &column_id = global_column_ids[i];
		if (IsVirtualColumn(column_id.GetPrimaryIndex()) || constant_columns.count(i)) {
			continue;
		}
		auto column = GetColumn(options, global_columns, column_id.GetPrimaryIndex());
		if (!column) {
			continue;
		}
		auto &name = column->name.GetIdentifierName();
		auto entry = defaults.find(name);
		if (entry == defaults.end() || FileHasColumn(mapping, local_columns, *column)) {
			continue;
		}
		if (column_id.HasChildren()) {
			throw NotImplementedException(
			    "The %s of file \"%s\" give a value for column \"%s\", of which the scan only "
			    "reads a part - which is not supported",
			    COLUMN_DEFAULTS_OPTION, file.path, name);
		}
		auto &type = column_id.HasType() ? column_id.GetScanType() : column->type;
		auto value = entry->second;
		if (value.type() != type) {
			string error;
			auto cast = entry->second.TryCastAs(context, type, &error);
			if (!cast) {
				throw InvalidInputException("The %s of file \"%s\" give the value %s for column \"%s\", which cannot "
				                            "be cast to its type %s",
				                            COLUMN_DEFAULTS_OPTION, file.path, entry->second.ToSQLString(), name,
				                            type.ToString());
			}
			value = std::move(*cast);
		}
		reader_data.constant_map.Add(MultiFileGlobalIndex(i), std::move(value));
	}
}

static bool PrunesFile(FilterPropagateResult result) {
	return result == FilterPropagateResult::FILTER_ALWAYS_FALSE ||
	       result == FilterPropagateResult::FILTER_FALSE_OR_NULL;
}

//! Whether the statistics of a column of the file prove the check false for all of its rows. The bounds of a floating
//! point column leave out its NaNs, so a file holding NaN is only pruned when the check is false for NaN too.
static bool StatisticsPruneFile(ClientContext &context, const OpenFileInfo &file, const Identifier &column,
                                const LogicalType &type,
                                const std::function<FilterPropagateResult(const BaseStatistics &)> &check) {
	bool has_nan = false;
	auto stats = MultiFileFileValues::GetColumnStatistics(context, file, column, type, &has_nan);
	if (!stats || !PrunesFile(check(*stats))) {
		return false;
	}
	if (!has_nan) {
		return true;
	}
	auto nan = Value::DOUBLE(std::numeric_limits<double>::quiet_NaN()).DefaultCastAs(type);
	return PrunesFile(check(BaseStatistics::FromConstant(nan)));
}

bool MultiFileFileValues::CanSkipFile(ClientContext &context, const OpenFileInfo &file, const MultiFileOptions &options,
                                      const vector<MultiFileColumnDefinition> &global_columns,
                                      const vector<ColumnIndex> &global_column_ids, const TableFilterSet &filters) {
	if (!HasPruningOptions(file) && options.virtual_columns.empty()) {
		return false;
	}
	auto values = GetColumnValues(file);
	const bool has_stats = HasOption(file, COLUMN_STATISTICS_OPTION);
	for (auto &it : filters.ColumnFilters()) {
		auto projection_idx = it.GetIndex().GetIndex();
		if (projection_idx >= global_column_ids.size()) {
			continue;
		}
		auto &column_id = global_column_ids[projection_idx];
		if (column_id.HasChildren() || column_id.HasType()) {
			continue;
		}
		auto column = GetColumn(options, global_columns, column_id.GetPrimaryIndex());
		if (!column) {
			continue;
		}
		auto &name = column->name.GetIdentifierName();
		auto entry = values.find(name);
		bool add_file_row_number;
		optional_idx file_field_id;
		if (IsVirtualColumn(column_id.GetPrimaryIndex()) &&
		    options.GetComputedVirtualColumn(name, add_file_row_number, file_field_id)) {
			// not a constant of the file
			continue;
		}
		if (entry != values.end() || IsVirtualColumn(column_id.GetPrimaryIndex())) {
			auto constant = entry != values.end() ? CastColumnValue(context, file, name, entry->second, column->type)
			                                      : Value(column->type);
			if (!EvaluateTableFilterAgainstConstant(context, it.Filter(), constant)) {
				return true;
			}
			continue;
		}
		if (!has_stats) {
			continue;
		}
		auto &expr_filter = ExpressionFilter::GetExpressionFilter(it.Filter(), "MultiFileFileValues::CanSkipFile");
		if (StatisticsPruneFile(context, file, column->name, column->type, [&](const BaseStatistics &stats) {
			    return expr_filter.CheckStatistics(context, stats);
		    })) {
			return true;
		}
	}
	return false;
}

namespace {

//! The columns of the scan a filter expression references, by projection index
struct FilterColumn {
	ProjectionIndex projection;
	string name;
	LogicalType type;
	bool is_virtual;
};

struct FilterColumns {
	vector<FilterColumn> columns;
	//! Whether every column the filter references is a whole column of the scan
	bool prunable = true;
};

} // namespace

static void CollectFilterColumns(const Expression &expr, const MultiFileOptions &options,
                                 const MultiFilePushdownInfo &info, FilterColumns &result) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &colref = expr.Cast<BoundColumnRefExpression>();
		auto binding = colref.Binding();
		if (colref.Depth() != 0 || binding.table_index != info.table_index ||
		    binding.column_index.GetIndex() >= info.column_indexes.size()) {
			result.prunable = false;
			return;
		}
		auto &column_index = info.column_indexes[binding.column_index.GetIndex()];
		if (column_index.HasChildren() || column_index.HasType()) {
			result.prunable = false;
			return;
		}
		auto column_id = column_index.GetPrimaryIndex();
		FilterColumn column;
		column.projection = binding.column_index;
		column.type = colref.GetReturnType();
		column.is_virtual = IsVirtualColumn(column_id);
		if (column.is_virtual) {
			auto declared = options.GetDeclaredVirtualColumn(column_id);
			if (!declared) {
				result.prunable = false;
				return;
			}
			column.name = declared->name.GetIdentifierName();
			bool add_file_row_number;
			optional_idx file_field_id;
			if (options.GetComputedVirtualColumn(column.name, add_file_row_number, file_field_id)) {
				// not a constant of the file
				result.prunable = false;
				return;
			}
		} else if (column_id < info.column_names.size()) {
			column.name = info.column_names[column_id].GetIdentifierName();
		} else {
			result.prunable = false;
			return;
		}
		for (auto &existing : result.columns) {
			if (existing.projection == column.projection) {
				return;
			}
		}
		result.columns.push_back(std::move(column));
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { CollectFilterColumns(child, options, info, result); });
}

//! Replace the column references of a filter - with the result of the callback, which returns nullptr to keep one
static void ReplaceColumnRefs(unique_ptr<Expression> &expr,
                              const std::function<unique_ptr<Expression>(BoundColumnRefExpression &)> &replace) {
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto replacement = replace(expr->Cast<BoundColumnRefExpression>());
		if (replacement) {
			expr = std::move(replacement);
		}
		return;
	}
	ExpressionIterator::EnumerateChildren(*expr,
	                                      [&](unique_ptr<Expression> &child) { ReplaceColumnRefs(child, replace); });
}

static bool FilterPrunesFile(ClientContext &context, const OpenFileInfo &file, const Expression &filter,
                             const FilterColumns &filter_columns, const case_insensitive_map_t<Value> &values) {
	// a filter over columns the file gives values for is a constant for the file
	bool all_constant = true;
	for (auto &column : filter_columns.columns) {
		if (!column.is_virtual && values.find(column.name) == values.end()) {
			all_constant = false;
			break;
		}
	}
	if (all_constant) {
		auto expr = filter.Copy();
		ReplaceColumnRefs(expr, [&](BoundColumnRefExpression &colref) -> unique_ptr<Expression> {
			for (auto &column : filter_columns.columns) {
				if (column.projection != colref.Binding().column_index) {
					continue;
				}
				auto entry = values.find(column.name);
				auto value = entry == values.end() ? Value(column.type)
				                                   : MultiFileFileValues::CastColumnValue(context, file, column.name,
				                                                                          entry->second, column.type);
				return make_uniq<BoundConstantExpression>(std::move(value));
			}
			return nullptr;
		});
		Value result;
		if (!expr->IsFoldable() || !ExpressionExecutor::TryEvaluateScalar(context, *expr, result)) {
			return false;
		}
		return result.IsNull() || !BooleanValue::Get(result.DefaultCastAs(LogicalType::BOOLEAN));
	}
	// the statistics of the file can prove a filter over a single column false
	if (filter_columns.columns.size() != 1 ||
	    !MultiFileFileValues::HasOption(file, MultiFileFileValues::COLUMN_STATISTICS_OPTION)) {
		return false;
	}
	auto &column = filter_columns.columns[0];
	auto expr = filter.Copy();
	ReplaceColumnRefs(expr, [&](BoundColumnRefExpression &colref) -> unique_ptr<Expression> {
		return make_uniq<BoundReferenceExpression>(colref.GetReturnType(), 0ULL);
	});
	return StatisticsPruneFile(context, file, Identifier(column.name), column.type, [&](const BaseStatistics &stats) {
		return ExpressionFilter::CheckExpressionStatistics(&context, *expr, stats);
	});
}

namespace {

//! A filter split at its AND and OR conjunctions, down to leaves that each prune on their own
struct FilterNode {
	//! CONJUNCTION_AND or CONJUNCTION_OR - or INVALID for a leaf
	ExpressionType type = ExpressionType::INVALID;
	optional_ptr<const Expression> expr;
	//! The columns of a leaf
	FilterColumns columns;
	vector<FilterNode> children;
	//! Whether the node can prove itself false for a file: a leaf over whole columns, an AND with such a child, or an
	//! OR whose children all are
	bool prunable = false;
};

} // namespace

static FilterNode BuildFilterNode(const Expression &expr, const MultiFileOptions &options,
                                  const MultiFilePushdownInfo &info) {
	FilterNode node;
	node.expr = &expr;
	auto type = expr.GetExpressionType();
	if (type == ExpressionType::CONJUNCTION_AND || type == ExpressionType::CONJUNCTION_OR) {
		node.type = type;
		node.prunable = type == ExpressionType::CONJUNCTION_OR;
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			auto child_node = BuildFilterNode(child, options, info);
			if (type == ExpressionType::CONJUNCTION_AND) {
				node.prunable = node.prunable || child_node.prunable;
			} else {
				node.prunable = node.prunable && child_node.prunable;
			}
			node.children.push_back(std::move(child_node));
		});
		return node;
	}
	CollectFilterColumns(expr, options, info, node.columns);
	node.prunable = node.columns.prunable && !node.columns.columns.empty();
	return node;
}

//! A conjunction is false when one of its children is, a disjunction when all of them are
static bool FilterNodePrunesFile(ClientContext &context, const OpenFileInfo &file, const FilterNode &node,
                                 const case_insensitive_map_t<Value> &values) {
	if (!node.prunable) {
		return false;
	}
	switch (node.type) {
	case ExpressionType::CONJUNCTION_AND:
		for (auto &child : node.children) {
			if (FilterNodePrunesFile(context, file, child, values)) {
				return true;
			}
		}
		return false;
	case ExpressionType::CONJUNCTION_OR:
		for (auto &child : node.children) {
			if (!FilterNodePrunesFile(context, file, child, values)) {
				return false;
			}
		}
		return true;
	default:
		return FilterPrunesFile(context, file, *node.expr, node.columns, values);
	}
}

bool MultiFileFileValues::PruneFiles(ClientContext &context, const MultiFileOptions &options,
                                     MultiFilePushdownInfo &info, const vector<unique_ptr<Expression>> &filters,
                                     vector<OpenFileInfo> &files) {
	if (filters.empty() || files.empty()) {
		return false;
	}
	vector<FilterNode> filter_nodes;
	bool any_prunable = false;
	for (auto &filter : filters) {
		auto node = BuildFilterNode(*filter, options, info);
		any_prunable = any_prunable || node.prunable;
		filter_nodes.push_back(std::move(node));
	}
	if (!any_prunable) {
		return false;
	}
	vector<OpenFileInfo> remaining_files;
	vector<bool> pruned_by(filters.size(), false);
	for (auto &file : files) {
		if (!HasPruningOptions(file) && options.virtual_columns.empty()) {
			remaining_files.push_back(file);
			continue;
		}
		auto values = GetColumnValues(file);
		bool prune = false;
		for (idx_t i = 0; i < filters.size() && !prune; i++) {
			if (FilterNodePrunesFile(context, file, filter_nodes[i], values)) {
				prune = true;
				pruned_by[i] = true;
			}
		}
		if (!prune) {
			remaining_files.push_back(file);
		}
	}
	if (remaining_files.size() == files.size()) {
		return false;
	}
	for (idx_t i = 0; i < filters.size(); i++) {
		if (!pruned_by[i]) {
			continue;
		}
		if (!info.extra_info.file_filters.empty()) {
			info.extra_info.file_filters += "\n";
		}
		info.extra_info.file_filters += filters[i]->ToString();
	}
	if (!info.extra_info.total_files.IsValid()) {
		info.extra_info.total_files = files.size();
	}
	info.extra_info.filtered_files = remaining_files.size();
	files = std::move(remaining_files);
	return true;
}

bool MultiFileFileValues::HasExactColumnStatistics(const OpenFileInfo &file) {
	if (!HasOption(file, COLUMN_STATISTICS_EXACT_OPTION)) {
		return false;
	}
	auto &value = GetOption(file, COLUMN_STATISTICS_EXACT_OPTION);
	string error;
	auto exact = UnpackVariant(value).DefaultTryCastAs(LogicalType::BOOLEAN, &error);
	if (!exact || exact->IsNull()) {
		throw InvalidInputException("The %s of file \"%s\" must be a boolean, not %s", COLUMN_STATISTICS_EXACT_OPTION,
		                            file.path, value.ToSQLString());
	}
	return BooleanValue::Get(*exact);
}

namespace {

//! The statistics the files of a scan give for its columns in their open options, which every file declares exact:
//! the scan as one partition, as the bounds describe a column across all of its rows
class FileValuesPartitionRowGroup final : public PartitionRowGroup {
public:
	FileValuesPartitionRowGroup(ClientContext &context, vector<OpenFileInfo> files, vector<Identifier> names,
	                            vector<LogicalType> types)
	    : context(context), files(std::move(files)), names(std::move(names)), types(std::move(types)) {
	}

	unique_ptr<BaseStatistics> GetColumnStatistics(const StorageIndex &storage_index) override {
		auto column = GetColumn(storage_index);
		if (!column.IsValid()) {
			return nullptr;
		}
		auto index = column.GetIndex();
		unique_ptr<BaseStatistics> result;
		for (auto &file : files) {
			if (MultiFileFileValues::HasColumnValue(file, names[index])) {
				// the scan produces the value the file gives, not the column of the file
				return nullptr;
			}
			auto stats = MultiFileFileValues::GetColumnStatistics(context, file, names[index], types[index]);
			if (!stats || !NumericStats::HasMinMax(*stats)) {
				// a file without bounds for the column, e.g. one of only NULLs: the column has none
				return nullptr;
			}
			if (!result) {
				result = std::move(stats);
			} else {
				result->Merge(*stats);
			}
		}
		return result;
	}

	bool MinMaxIsExact(const StorageIndex &storage_index) override {
		return GetColumn(storage_index).IsValid();
	}

	bool HasPendingWrites() override {
		return false;
	}

private:
	//! The column of the scan the index names, if the statistics can bound it: column_statistics give a minimum and
	//! a maximum only for numeric columns
	optional_idx GetColumn(const StorageIndex &storage_index) const {
		auto index = storage_index.GetPrimaryIndex();
		if (storage_index.HasChildren() || index >= names.size() ||
		    BaseStatistics::GetStatsType(types[index]) != StatisticsType::NUMERIC_STATS) {
			return optional_idx();
		}
		return index;
	}

	ClientContext &context;
	vector<OpenFileInfo> files;
	vector<Identifier> names;
	vector<LogicalType> types;
};

} // namespace

namespace {

//! The column a dynamic Top-N filter of the scan is on, and whether it keeps the high values
struct TopNFileOrder {
	Identifier column;
	LogicalType type;
	bool descending = false;
};

} // namespace

bool MultiFileFileValues::TryGetRowCountPartitionStats(ClientContext &context, const MultiFileList &files,
                                                       const vector<Identifier> &names,
                                                       const vector<LogicalType> &types, bool filtered,
                                                       vector<PartitionStatistics> &result) {
	if (!TryGetRowCountPartitionStats(files, result)) {
		return false;
	}
	if (filtered) {
		// the bounds describe every row of the files, not those a filter keeps
		return true;
	}
	// the statistics answer MIN and MAX only when those of every file are exact for the rows the scan reads
	for (auto &file : files.Files()) {
		if (!HasOption(file, COLUMN_STATISTICS_OPTION) || !HasExactColumnStatistics(file) ||
		    TableFunctionQueryFilter::HasFilterQuery(file)) {
			return true;
		}
	}
	// one partition of every row, so that a file without bounds for a column leaves the scan without them
	PartitionStatistics partition;
	partition.row_start = 0;
	partition.count = 0;
	partition.count_type = CountType::COUNT_EXACT;
	for (auto &file_partition : result) {
		if (partition.count + file_partition.count < partition.count) {
			// the row counts overflow: the files stay partitions of their own, without bounds
			return true;
		}
		partition.count += file_partition.count;
	}
	partition.partition_row_group =
	    make_shared_ptr<FileValuesPartitionRowGroup>(context, files.GetAllFiles(), names, types);
	result.clear();
	result.push_back(std::move(partition));
	return true;
}

static bool GetTopNFileOrder(const MultiFileDynamicPushdownInfo &info, TopNFileOrder &result) {
	for (auto &column_index : info.column_indexes) {
		if (column_index.GetPrimaryIndex() == MultiFileReader::COLUMN_IDENTIFIER_FILE_INDEX) {
			return false;
		}
	}
	for (auto &entry : info.filters.ColumnFilters()) {
		auto filter_data = ExpressionFilter::GetOptionalDynamicFilterData(entry.Filter());
		if (!filter_data) {
			continue;
		}
		auto projection_idx = entry.GetIndex().GetIndex();
		if (projection_idx >= info.column_indexes.size()) {
			continue;
		}
		auto &column_index = info.column_indexes[projection_idx];
		auto primary = column_index.GetPrimaryIndex();
		if (IsVirtualColumn(primary) || column_index.HasChildren() || column_index.HasType() ||
		    primary >= info.column_names.size()) {
			continue;
		}
		switch (filter_data->comparison_type) {
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			result.descending = true;
			break;
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
			result.descending = false;
			break;
		default:
			continue;
		}
		result.column = info.column_names[primary];
		result.type = info.column_types[primary];
		// a Top-N has a single ordering column: the first filter decides
		return true;
	}
	return false;
}

bool MultiFileFileValues::HasTopNFileOrder(const MultiFileDynamicPushdownInfo &info) {
	TopNFileOrder order;
	return GetTopNFileOrder(info, order);
}

bool MultiFileFileValues::OrderFilesForTopN(const MultiFileDynamicPushdownInfo &info, vector<OpenFileInfo> &files) {
	TopNFileOrder order;
	if (files.size() < 2 || !GetTopNFileOrder(info, order)) {
		return false;
	}
	auto &context = info.context;
	// the bound each file is ordered by, if it has one
	vector<pair<optional<Value>, idx_t>> keys;
	for (idx_t i = 0; i < files.size(); i++) {
		bool has_nan = false;
		auto stats = GetColumnStatistics(context, files[i], order.column, order.type, &has_nan);
		optional<Value> key;
		if (stats && BaseStatistics::GetStatsType(order.type) == StatisticsType::NUMERIC_STATS) {
			if (order.descending && has_nan) {
				// NaN orders above every other value
				key = Value::DOUBLE(std::numeric_limits<double>::quiet_NaN()).DefaultCastAs(order.type);
			} else if (order.descending ? NumericStats::HasMax(*stats) : NumericStats::HasMin(*stats)) {
				key = order.descending ? NumericStats::Max(*stats) : NumericStats::Min(*stats);
			}
		} else if (stats && BaseStatistics::GetStatsType(order.type) == StatisticsType::STRING_STATS) {
			if (order.descending ? StringStats::HasMax(*stats) : StringStats::HasMin(*stats)) {
				key = Value(order.descending ? StringStats::Max(*stats) : StringStats::Min(*stats));
			}
		}
		keys.emplace_back(std::move(key), i);
	}
	auto ordered = keys;
	std::stable_sort(ordered.begin(), ordered.end(),
	                 [&](const pair<optional<Value>, idx_t> &a, const pair<optional<Value>, idx_t> &b) {
		                 if (!a.first || !b.first) {
			                 return a.first.has_value() && !b.first.has_value();
		                 }
		                 return order.descending ? *b.first < *a.first : *a.first < *b.first;
	                 });
	bool changed = false;
	vector<OpenFileInfo> result;
	for (idx_t i = 0; i < ordered.size(); i++) {
		changed = changed || ordered[i].second != i;
		result.push_back(std::move(files[ordered[i].second]));
	}
	if (!changed) {
		for (idx_t i = 0; i < result.size(); i++) {
			files[i] = std::move(result[i]);
		}
		return false;
	}
	files = std::move(result);
	return true;
}

bool MultiFileFileValues::TryGetRowCountPartitionStats(const MultiFileList &files,
                                                       vector<PartitionStatistics> &result) {
	if (files.GetExpandResult() == FileExpandResult::NO_FILES || !GetRowCount(files.GetFirstFile()).IsValid()) {
		return false;
	}
	vector<PartitionStatistics> partitions;
	idx_t row_start = 0;
	for (auto &file : files.Files()) {
		auto row_count = GetRowCount(file);
		if (!row_count.IsValid()) {
			return false;
		}
		PartitionStatistics partition;
		partition.row_start = row_start;
		partition.count = row_count.GetIndex();
		partition.count_type = CountType::COUNT_EXACT;
		row_start += partition.count;
		partitions.push_back(std::move(partition));
	}
	result = std::move(partitions);
	return true;
}

unique_ptr<NodeStatistics> MultiFileFileValues::TryGetRowCountCardinality(const MultiFileList &files, idx_t max_files) {
	if (files.GetExpandResult() == FileExpandResult::NO_FILES || !GetRowCount(files.GetFirstFile()).IsValid()) {
		return nullptr;
	}
	auto file_count = files.GetFileCount(max_files);
	if (file_count.type != FileExpansionType::ALL_FILES_EXPANDED) {
		return nullptr;
	}
	idx_t total = 0;
	for (auto &file : files.Files()) {
		auto row_count = GetRowCount(file);
		if (!row_count.IsValid()) {
			return nullptr;
		}
		total += row_count.GetIndex();
	}
	return make_uniq<NodeStatistics>(total, total);
}

} // namespace duckdb
