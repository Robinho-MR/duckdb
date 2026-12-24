#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_data_source_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/bind_helpers.hpp"
#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/operator/join/physical_join.hpp"
#include "duckdb/execution/operator/order/physical_order.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/persistent/physical_merge_into.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/comment_on_column_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder/relation_binder.hpp"
#include "duckdb/common/serializer/json_serializer.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/match_recognize_ref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

namespace duckdb::capiv2 {

//! What every database attached with a vcatalog shares: its name, callbacks and user data.
struct CV2VCatalogDefinition {
	string name;
	duckdb_v2_vcatalog_attach_callback_fn attach_cb = nullptr;
	duckdb_v2_vcatalog_transaction_begin_callback_fn begin_cb = nullptr;
	duckdb_v2_vcatalog_transaction_commit_callback_fn commit_cb = nullptr;
	duckdb_v2_vcatalog_transaction_rollback_callback_fn rollback_cb = nullptr;
	duckdb_v2_vcatalog_schema_find_callback_fn schema_find_cb = nullptr;
	duckdb_v2_vcatalog_schema_list_callback_fn schema_list_cb = nullptr;
	duckdb_v2_vcatalog_table_find_callback_fn table_find_cb = nullptr;
	duckdb_v2_vcatalog_table_list_callback_fn table_list_cb = nullptr;
	duckdb_v2_vcatalog_schema_create_callback_fn schema_create_cb = nullptr;
	duckdb_v2_vcatalog_schema_drop_callback_fn schema_drop_cb = nullptr;
	duckdb_v2_vcatalog_table_create_callback_fn table_create_cb = nullptr;
	duckdb_v2_vcatalog_table_drop_callback_fn table_drop_cb = nullptr;
	duckdb_v2_vcatalog_table_alter_callback_fn table_alter_cb = nullptr;
	duckdb_v2_vcatalog_comment_callback_fn comment_cb = nullptr;
	//! Whether the alter and comment callbacks validate alterations against the columns of the table
	bool validates_alterations = false;
	duckdb_v2_vcatalog_view_create_callback_fn view_create_cb = nullptr;
	duckdb_v2_vcatalog_view_drop_callback_fn view_drop_cb = nullptr;
	//! Whether the table and view drop callbacks check the kind of entry a statement names
	bool validates_drop_kinds = false;
	duckdb_v2_vcatalog_table_modify_begin_callback_fn modify_begin_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_sink_callback_fn modify_sink_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_finalize_callback_fn modify_finalize_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_init_local_callback_fn modify_init_local_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_combine_callback_fn modify_combine_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_plan_callback_fn modify_plan_cb = nullptr;
	duckdb_v2_vcatalog_detach_callback_fn detach_cb = nullptr;
	duckdb_v2_vcatalog_checkpoint_callback_fn checkpoint_cb = nullptr;
	duckdb_v2_vcatalog_database_size_callback_fn database_size_cb = nullptr;
	//! Whether references with an AT clause are passed on to the find callbacks
	bool time_travel = false;
	//! Whether schemas can hold schemas
	bool nested_schemas = false;
	duckdb_v2_vcatalog_function_find_callback_fn function_find_cb = nullptr;
	duckdb_v2_vcatalog_function_list_callback_fn function_list_cb = nullptr;
	duckdb_v2_vcatalog_macro_create_callback_fn macro_create_cb = nullptr;
	duckdb_v2_vcatalog_function_drop_callback_fn function_drop_cb = nullptr;
	duckdb_v2_vcatalog_query_pushdown_callback_fn query_pushdown_cb = nullptr;
	duckdb_v2_vcatalog_index_find_callback_fn index_find_cb = nullptr;
	duckdb_v2_vcatalog_index_list_callback_fn index_list_cb = nullptr;
	duckdb_v2_vcatalog_index_create_callback_fn index_create_cb = nullptr;
	duckdb_v2_vcatalog_index_drop_callback_fn index_drop_cb = nullptr;
	duckdb_v2_vcatalog_table_cardinality_callback_fn table_cardinality_cb = nullptr;
	duckdb_v2_vcatalog_type_find_callback_fn type_find_cb = nullptr;
	duckdb_v2_vcatalog_type_list_callback_fn type_list_cb = nullptr;
	duckdb_v2_vcatalog_type_create_callback_fn type_create_cb = nullptr;
	duckdb_v2_vcatalog_type_drop_callback_fn type_drop_cb = nullptr;
	//! Prepended to the names of the modify operators, with an underscore; empty for none
	string operator_prefix;
	shared_ptr<CV2UserData> user_data;

	void *GetUserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}
};

//! Invokes a catalog callback with the context it runs for, rethrowing the error it reports.
template <class FN>
static void InvokeCatalogCallback(ClientContext &context, FN &&callback) {
	CV2CallbackContext callback_context(context);
	InvokeWithErrorSlot([&](duckdb_v2_error_info_handle *err) { callback(Convert(&callback_context), err); });
}

static void *GetState(const unique_ptr<CV2UserData> &state) {
	return state ? state->GetData() : nullptr;
}

static void *GetState(const shared_ptr<CV2UserData> &state) {
	return state ? state->GetData() : nullptr;
}

//----------------------------------------------------------------------------------------------------------------------
// Schema
//----------------------------------------------------------------------------------------------------------------------
//! A schema of a vcatalog database. Built and owned by the implementation, which hands it to DuckDB from its find and
//! list callbacks.
class CV2VCatalogSchema final : public SchemaCatalogEntry {
public:
	CV2VCatalogSchema(Catalog &catalog, CreateSchemaInfo &info, shared_ptr<CV2UserData> state_p,
	                  optional_ptr<CV2VCatalogSchema> parent)
	    : SchemaCatalogEntry(catalog, info, parent.get()), state(std::move(state_p)) {
	}

	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;

	//! Without a context there is no transaction to list in
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
	}

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override;

	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
	                                       TableCatalogEntry &table) override;

	//! Macros are created through the macro create callback; functions are handed out by the implementation
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) override;

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override;

	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CreateViewInfo &info) override;

	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) override {
		ThrowNotSupported("Creating sequences");
	}

	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CreateTypeInfo &info) override;

	void DropEntry(ClientContext &context, DropInfo &info) override;

	void Alter(CatalogTransaction transaction, AlterInfo &info) override;

public:
	//! Shared with the builder, and with every other schema it built
	const shared_ptr<CV2UserData> state;

private:
	[[noreturn]] void ThrowNotSupported(const char *what) const {
		throw NotImplementedException("%s is not supported in %s databases", what, catalog.GetCatalogType());
	}
};

static auto Convert(duckdb_v2_vcatalog_schema_handle schema) -> CV2VCatalogSchema * {
	return reinterpret_cast<CV2VCatalogSchema *>(schema);
}
static auto Convert(CV2VCatalogSchema *schema) -> duckdb_v2_vcatalog_schema_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_schema_handle>(schema);
}

//----------------------------------------------------------------------------------------------------------------------
// Table
//----------------------------------------------------------------------------------------------------------------------
//! How tables are scanned: with a function, bound by a callback in place of the function's own
struct CV2VCatalogScan {
	shared_ptr<TableFunction> function;
	duckdb_v2_vcatalog_table_scan_bind_callback_fn bind_cb = nullptr;
};

static auto Convert(duckdb_v2_vcatalog_scan_handle scan) -> CV2VCatalogScan * {
	return reinterpret_cast<CV2VCatalogScan *>(scan);
}
static auto Convert(CV2VCatalogScan *scan) -> duckdb_v2_vcatalog_scan_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_scan_handle>(scan);
}

//! The index a scan sees for the `rowid` of a table built with one
static constexpr column_t CV2_VCATALOG_ROW_ID_INDEX =
    UINT64_C(9223372036854775808) + DUCKDB_V2_TABLE_VIRTUAL_COLUMN_ROW_ID;

//! The API's index of a virtual column and the engine's id of it, where they differ: the `rowid`, and the virtual
//! columns of the reader a table in reader mode is scanned with
using CV2VirtualColumnIds = vector<pair<idx_t, column_t>>;

//! The engine's id of a column of the row identity given as the API numbers it
static auto CV2RowIdentityEngineId(idx_t column, const CV2VirtualColumnIds &ids) -> column_t {
	for (auto &entry : ids) {
		if (entry.first == column) {
			return entry.second;
		}
	}
	return column;
}

//! The API's index of a column of the row identity given by its engine id
static auto CV2RowIdentityIndex(column_t column, const CV2VirtualColumnIds &ids) -> idx_t {
	for (auto &entry : ids) {
		if (entry.second == column) {
			return entry.first;
		}
	}
	return column;
}

//! The engine's id of a virtual column a table in reader mode declares: one of the reader's virtual columns
static auto CV2ReaderVirtualColumnId(const Identifier &table, const TableColumn &column) -> column_t {
	struct ReaderColumn {
		const char *name;
		LogicalTypeId type;
		column_t id;
	};
	static constexpr ReaderColumn READER_COLUMNS[] = {
	    {"filename", LogicalTypeId::VARCHAR, MultiFileReader::COLUMN_IDENTIFIER_FILENAME},
	    {"file_row_number", LogicalTypeId::BIGINT, MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER},
	    {"file_index", LogicalTypeId::UBIGINT, MultiFileReader::COLUMN_IDENTIFIER_FILE_INDEX}};
	for (auto &reader_column : READER_COLUMNS) {
		if (column.name == reader_column.name) {
			if (column.type.id() != reader_column.type) {
				throw InvalidInputException("The virtual column %s of the table %s must have the type %s.", column.name,
				                            table, LogicalTypeIdToString(reader_column.type));
			}
			return reader_column.id;
		}
	}
	throw InvalidInputException("The table %s is scanned by a reader, so its virtual columns can only be the reader's "
	                            "filename, file_row_number and file_index, not %s.",
	                            table, column.name);
}

//! A table of a vcatalog schema. Built and owned by the implementation, like its schema.
class CV2VCatalogTable final : public TableCatalogEntry {
public:
	CV2VCatalogTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
	                 shared_ptr<CV2UserData> state_p, shared_ptr<const CV2VCatalogScan> scan_p,
	                 virtual_column_map_t virtual_columns_p, CV2VirtualColumnIds virtual_column_ids_p,
	                 vector<column_t> row_identity_p, vector<ColumnValueSource> value_sources_p)
	    : TableCatalogEntry(catalog, schema, info), state(std::move(state_p)), scan(std::move(scan_p)),
	      virtual_columns(std::move(virtual_columns_p)), virtual_column_ids(std::move(virtual_column_ids_p)),
	      row_identity(std::move(row_identity_p)), value_sources(std::move(value_sources_p)),
	      columns(std::move(info.columns)) {
		D_ASSERT(value_sources.size() == columns.LogicalColumnCount());
	}

	const ColumnList &GetColumns() const override {
		return columns;
	}

	const ColumnDefinition &GetColumnChecked(idx_t index) const {
		if (index >= columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		return columns.GetColumn(LogicalIndex(index));
	}

	bool IsColumnNotNull(idx_t index) const {
		GetColumnChecked(index);
		for (auto &constraint : GetConstraints()) {
			if (constraint->type == ConstraintType::NOT_NULL &&
			    constraint->Cast<NotNullConstraint>().index.index == index) {
				return true;
			}
		}
		return false;
	}

	unique_ptr<BaseStatistics> GetStatistics(ClientContext &context, column_t column_id) override {
		return nullptr;
	}

	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override;

	//! The scan function produces the columns of the table, and the virtual columns the table was built with
	virtual_column_map_t GetVirtualColumns() const override {
		return virtual_columns;
	}

	//! UPDATE, DELETE and MERGE INTO find their rows by the row identity. Without one, they reach the catalog, which
	//! refuses them.
	vector<column_t> GetRowIdColumns() const override {
		return row_identity;
	}

	bool HasRowIdentity() const {
		return !row_identity.empty();
	}

	//! The API's index of a virtual column given by its engine id
	idx_t GetVirtualColumnIndex(column_t column) const {
		return CV2RowIdentityIndex(column, virtual_column_ids);
	}

	ColumnValueSource GetColumnValueSource(LogicalIndex column) const override {
		return value_sources[column.index];
	}

	//! The backing store checks its own constraints: an update writes the columns it assigns, and nothing else
	void BindUpdateConstraints(Binder &binder, LogicalGet &get, LogicalProjection &proj, LogicalUpdate &update,
	                           ClientContext &context) override {
	}

	//! The primary key and the UNIQUE constraints, which ON CONFLICT and MERGE INTO match rows by, and the number of
	//! rows the table cardinality callback reports, if any
	TableStorageInfo GetStorageInfo(ClientContext &context) override;

	//! Throws unless the table can be handed to DuckDB as a table of `schema`.
	void VerifyParent(const CV2VCatalogSchema &schema) const {
		if (&ParentSchema() != &schema) {
			throw InvalidInputException("The table %s was built in a different schema.", name);
		}
	}

public:
	const shared_ptr<CV2UserData> state;
	const shared_ptr<const CV2VCatalogScan> scan;

private:
	//! Keyed by the engine's ids: the rowid by COLUMN_IDENTIFIER_ROW_ID, the others by their index in the API, or in
	//! reader mode by the reader's ids
	const virtual_column_map_t virtual_columns;
	//! The virtual columns whose engine id is not their index in the API
	const CV2VirtualColumnIds virtual_column_ids;
	//! The engine's ids of the columns of the row identity, in order
	const vector<column_t> row_identity;
	//! Who fills in each column a statement does not write
	const vector<ColumnValueSource> value_sources;
	const ColumnList columns;
};

//----------------------------------------------------------------------------------------------------------------------
// View
//----------------------------------------------------------------------------------------------------------------------
//! A view of a vcatalog schema. Built and owned by the implementation, like its schema.
class CV2VCatalogView final : public ViewCatalogEntry {
public:
	CV2VCatalogView(Catalog &catalog, SchemaCatalogEntry &schema, CreateViewInfo &info, shared_ptr<CV2UserData> state_p)
	    : ViewCatalogEntry(catalog, schema, info), state(std::move(state_p)) {
	}

	//! Throws unless the view can be handed to DuckDB as a view of `schema`.
	void VerifyParent(const CV2VCatalogSchema &schema) const {
		if (&ParentSchema() != &schema) {
			throw InvalidInputException("The view %s was built in a different schema.", name);
		}
	}

public:
	const shared_ptr<CV2UserData> state;
};

//----------------------------------------------------------------------------------------------------------------------
// Functions and Macros
//----------------------------------------------------------------------------------------------------------------------
//! A function or macro of a vcatalog schema, of the kind of its base. Built and owned by the implementation, like its
//! schema.
template <class BASE, class INFO>
class CV2VCatalogFunction final : public BASE {
public:
	CV2VCatalogFunction(Catalog &catalog, SchemaCatalogEntry &schema, INFO &info, shared_ptr<CV2UserData> state_p)
	    : BASE(catalog, schema, info), state(std::move(state_p)) {
	}

public:
	const shared_ptr<CV2UserData> state;
};

using CV2VCatalogTableFunction = CV2VCatalogFunction<TableFunctionCatalogEntry, CreateTableFunctionInfo>;
using CV2VCatalogScalarFunction = CV2VCatalogFunction<ScalarFunctionCatalogEntry, CreateScalarFunctionInfo>;
using CV2VCatalogMacro = CV2VCatalogFunction<ScalarMacroCatalogEntry, CreateMacroInfo>;
using CV2VCatalogTableMacro = CV2VCatalogFunction<TableMacroCatalogEntry, CreateMacroInfo>;

//! The namespace a function lookup of `type` searches: scalar functions and macros, or table functions and table
//! macros. INVALID for a type that is not a function.
static auto FunctionNamespace(CatalogType type) -> CatalogType {
	switch (type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
	case CatalogType::WINDOW_FUNCTION_ENTRY:
	case CatalogType::MACRO_ENTRY:
		return CatalogType::SCALAR_FUNCTION_ENTRY;
	case CatalogType::TABLE_FUNCTION_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return CatalogType::TABLE_FUNCTION_ENTRY;
	default:
		return CatalogType::INVALID;
	}
}

//! Whether an entry handle is a function or macro of a vcatalog schema
static auto IsFunctionEntry(const CatalogEntry &entry) -> bool {
	switch (entry.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
	case CatalogType::TABLE_FUNCTION_ENTRY:
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return true;
	default:
		return false;
	}
}

static auto GetFunctionState(CatalogEntry &entry) -> void * {
	switch (entry.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		return GetState(entry.Cast<CV2VCatalogScalarFunction>().state);
	case CatalogType::TABLE_FUNCTION_ENTRY:
		return GetState(entry.Cast<CV2VCatalogTableFunction>().state);
	case CatalogType::MACRO_ENTRY:
		return GetState(entry.Cast<CV2VCatalogMacro>().state);
	case CatalogType::TABLE_MACRO_ENTRY:
		return GetState(entry.Cast<CV2VCatalogTableMacro>().state);
	default:
		throw InternalException("Unsupported entry type in GetFunctionState");
	}
}

static auto ToEntryKind(CatalogType type) -> DUCKDB_V2_VCATALOG_ENTRY_KIND {
	switch (type) {
	case CatalogType::TABLE_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE;
	case CatalogType::VIEW_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_VIEW;
	case CatalogType::INDEX_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_INDEX;
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_SCALAR_FUNCTION;
	case CatalogType::TABLE_FUNCTION_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE_FUNCTION;
	case CatalogType::MACRO_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_MACRO;
	case CatalogType::TABLE_MACRO_ENTRY:
		return DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE_MACRO;
	default:
		throw InternalException("Unsupported entry type in ToEntryKind");
	}
}

//! Throws unless the entry is a function or macro built in `schema`, of the namespace `kind` when it is valid
static void VerifyFunctionEntry(CatalogEntry &entry, const SchemaCatalogEntry &schema, CatalogType kind) {
	if (!IsFunctionEntry(entry)) {
		throw InvalidInputException("The entry %s is not a function or a macro.", entry.name);
	}
	if (&entry.ParentSchema() != &schema) {
		throw InvalidInputException("The function %s was built in a different schema.", entry.name);
	}
	if (kind != CatalogType::INVALID && FunctionNamespace(entry.type) != kind) {
		throw InvalidInputException(kind == CatalogType::TABLE_FUNCTION_ENTRY
		                                ? "The entry %s is not a table function or a table macro."
		                                : "The entry %s is not a scalar function or a macro.",
		                            entry.name);
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Index
//----------------------------------------------------------------------------------------------------------------------
//! An index of a vcatalog schema. Built and owned by the implementation, like its table.
class CV2VCatalogIndex final : public IndexCatalogEntry {
public:
	CV2VCatalogIndex(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &info,
	                 shared_ptr<CV2UserData> state_p)
	    : IndexCatalogEntry(catalog, schema, info), state(std::move(state_p)), table_name(info.table) {
	}

	Identifier GetSchemaName() const override {
		return schema.name;
	}

	Identifier GetTableName() const override {
		return table_name;
	}

	//! The SQL the index was built from
	string ToSQL() const override {
		return sql;
	}

	//! Throws unless the index can be handed to DuckDB as an index of `schema`.
	void VerifyParent(const CV2VCatalogSchema &schema_p) const {
		if (&ParentSchema() != &schema_p) {
			throw InvalidInputException("The index %s was built in a different schema.", name);
		}
	}

public:
	const shared_ptr<CV2UserData> state;

private:
	const Identifier table_name;
};

//! The index behind an entry handle, which must be of the index kind
static auto GetIndex(CatalogEntry &entry) -> CV2VCatalogIndex & {
	if (entry.type != CatalogType::INDEX_ENTRY) {
		throw InvalidInputException("The entry %s is not an index.", entry.name);
	}
	return entry.Cast<CV2VCatalogIndex>();
}

//! Tables and views are told apart by their catalog type
static auto Convert(duckdb_v2_vcatalog_entry_handle entry) -> CatalogEntry * {
	return reinterpret_cast<CatalogEntry *>(entry);
}
static auto Convert(CatalogEntry *entry) -> duckdb_v2_vcatalog_entry_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_entry_handle>(entry);
}

static auto IsTableEntry(const CatalogEntry &entry) -> bool {
	return entry.type == CatalogType::TABLE_ENTRY;
}

//! The table behind an entry handle, which must be of the table kind
static auto GetTable(CatalogEntry &entry) -> CV2VCatalogTable & {
	if (!IsTableEntry(entry)) {
		throw InvalidInputException("The entry %s is not a table.", entry.name);
	}
	return entry.Cast<CV2VCatalogTable>();
}

static auto GetEntryState(CatalogEntry &entry) -> void * {
	if (IsFunctionEntry(entry)) {
		return GetFunctionState(entry);
	}
	if (entry.type == CatalogType::INDEX_ENTRY) {
		return GetState(entry.Cast<CV2VCatalogIndex>().state);
	}
	return IsTableEntry(entry) ? GetState(entry.Cast<CV2VCatalogTable>().state)
	                           : GetState(entry.Cast<CV2VCatalogView>().state);
}

//! Throws unless the entry is a table or a view built in `schema`
static void VerifyEntry(CatalogEntry &entry, const CV2VCatalogSchema &schema) {
	if (IsFunctionEntry(entry)) {
		throw InvalidInputException("The entry %s is not a table or a view.", entry.name);
	}
	if (entry.type == CatalogType::INDEX_ENTRY) {
		throw InvalidInputException("The entry %s is an index, not a table or a view.", entry.name);
	}
	if (IsTableEntry(entry)) {
		entry.Cast<CV2VCatalogTable>().VerifyParent(schema);
	} else {
		entry.Cast<CV2VCatalogView>().VerifyParent(schema);
	}
}

class CV2VCatalogTransaction;
class CV2VCatalogModifyPlanInfo;
class CV2VCatalogTableCreateInfo;
class CV2VCatalogQueryPushdownInfo;

//----------------------------------------------------------------------------------------------------------------------
// Catalog
//----------------------------------------------------------------------------------------------------------------------
class CV2VirtualCatalog final : public Catalog {
public:
	CV2VirtualCatalog(AttachedDatabase &db, CV2VCatalogDefinition definition_p, string path_p)
	    : Catalog(db), definition(std::move(definition_p)), path(std::move(path_p)) {
	}

	void Initialize(bool load_builtin) override {
	}

	string GetCatalogType() override {
		return definition.name;
	}

	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override;

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &schema_lookup,
	                                              OnEntryNotFound if_not_found) override {
		return LookupSchemaPath(transaction, schema_lookup, if_not_found,
		                        [&](const EntryLookupInfo &lookup) -> optional_ptr<CatalogEntry> {
			                        return ResolveSchema(transaction, lookup.GetEntryName(), lookup.GetAtClause());
		                        });
	}

	bool SupportsTimeTravel() const override {
		return definition.time_travel;
	}

	bool SupportsNestedSchemas() const override {
		return definition.nested_schemas;
	}

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;
	//! The schemas the list callback reports, in the order it added them
	vector<reference<CV2VCatalogSchema>> ListSchemas(ClientContext &context);

	optional_ptr<CatalogEntry> ResolveTable(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                        const string &name, optional_ptr<BoundAtClause> at_clause = nullptr);
	void ListTables(ClientContext &context, CV2VCatalogSchema &schema, CatalogType kind,
	                const std::function<void(CatalogEntry &)> &callback);

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                       CreateTableInfo &info);
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                      CreateViewInfo &info);
	void DropTableOrView(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info);
	void AlterTable(CatalogTransaction transaction, CV2VCatalogSchema &schema, AlterTableInfo &info);
	void SetComment(CatalogTransaction transaction, CV2VCatalogSchema &schema, AlterInfo &info);

	//! Resolves a function or macro of the namespace `kind` (SCALAR_FUNCTION_ENTRY or TABLE_FUNCTION_ENTRY)
	optional_ptr<CatalogEntry> ResolveFunction(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                           const string &name, CatalogType kind);
	void ListFunctions(ClientContext &context, CV2VCatalogSchema &schema, CatalogType kind,
	                   const std::function<void(CatalogEntry &)> &callback);
	optional_ptr<CatalogEntry> CreateMacro(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                       CreateMacroInfo &info);
	void DropFunction(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info);

	optional_ptr<CatalogEntry> ResolveType(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                       const string &name);
	void ListTypes(ClientContext &context, CV2VCatalogSchema &schema,
	               const std::function<void(CatalogEntry &)> &callback);
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                      CreateTypeInfo &info);
	void DropType(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info);

	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
	                                    PhysicalOperator &plan) override;
	//! Invokes the plan callback of an insert, and returns the write stage it declared, if any
	unique_ptr<CV2VCatalogModifyPlanInfo> PlanWriteFiles(ClientContext &context, CV2VCatalogSchema &schema,
	                                                     optional_ptr<CV2VCatalogTable> table,
	                                                     optional_ptr<CV2VCatalogTableCreateInfo> create_info);
	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
	                             optional_ptr<PhysicalOperator> plan) override;
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &plan) override;
	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
	                             PhysicalOperator &plan) override;
	PhysicalOperator &PlanMergeInto(ClientContext &context, PhysicalPlanGenerator &planner, LogicalMergeInto &op,
	                                PhysicalOperator &plan) override;

	unique_ptr<LogicalOperator> BindCreateIndex(Binder &binder, CreateStatement &stmt, TableCatalogEntry &table,
	                                            unique_ptr<LogicalOperator> plan) override;

	optional_ptr<CatalogEntry> ResolveIndex(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                        const string &name);
	void ListIndexes(ClientContext &context, CV2VCatalogSchema &schema,
	                 const std::function<void(CatalogEntry &)> &callback);
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
	                                       CV2VCatalogTable &table);
	void DropIndex(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info);

	DatabaseSize GetDatabaseSize(ClientContext &context) override;

	void OnDetach(ClientContext &context) override;

	bool InMemory() override {
		return false;
	}

	string GetDBPath() override {
		return reported_path ? *reported_path : path;
	}

	void SetReportedPath(string reported_path_p) {
		reported_path = std::move(reported_path_p);
	}

	void *GetCatalogState() const {
		return GetState(catalog_state);
	}

	void SetCatalogState(unique_ptr<CV2UserData> state) {
		catalog_state = std::move(state);
	}

	optional<Identifier> GetDefaultSchema() const override {
		return default_schema;
	}

	void SetDefaultSchema(Identifier name) {
		default_schema = std::move(name);
	}

	//! The transaction of this database a catalog transaction runs in.
	CV2VCatalogTransaction &GetTransaction(CatalogTransaction transaction);

	//! Only called while the database is being attached: the remote catalog count depends on it
	void EnableQueryPushdown() {
		if (!definition.query_pushdown_cb) {
			throw InvalidInputException("The vcatalog \"%s\" has no query pushdown callback.", definition.name);
		}
		query_pushdown = true;
	}

	void EnableStatementPushdown() {
		EnableQueryPushdown();
		statement_pushdown = true;
	}

	void EnableConnect() {
		if (!definition.query_pushdown_cb) {
			throw InvalidInputException("The vcatalog \"%s\" has no query pushdown callback.", definition.name);
		}
		connect = true;
	}

	bool Supports(RemoteCapability capability) const override {
		switch (capability) {
		case RemoteCapability::IS_REMOTE:
			return query_pushdown || connect;
		case RemoteCapability::EXECUTE_QUERY_NODE:
			return query_pushdown;
		case RemoteCapability::EXECUTE_STATEMENT:
			return statement_pushdown;
		case RemoteCapability::CONNECT:
			return connect;
		default:
			return false;
		}
	}

	//! Whether the query calls a table function of this catalog: DuckDB evaluates those, the backing store does not
	//! know them
	bool CallsOwnFunction(const QueryNode &node) const {
		bool found = false;
		auto copy = node.Copy();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    *copy, [](unique_ptr<ParsedExpression> &) {},
		    [&](TableRef &ref) {
			    if (ref.type != TableReferenceType::TABLE_FUNCTION) {
				    return;
			    }
			    auto &function = ref.Cast<TableFunctionRef>().function;
			    if (!function || function->GetExpressionClass() != ExpressionClass::FUNCTION) {
				    return;
			    }
			    auto &path = function->Cast<FunctionExpression>().GetQualifiedName().Path();
			    for (idx_t i = 0; i + 1 < path.size(); i++) {
				    found = found || path[i] == GetName();
			    }
		    });
		return found;
	}

	bool SupportsPushdown(const QueryNode &node) override {
		if (CallsOwnFunction(node)) {
			return false;
		}
		if (statement_pushdown) {
			return true;
		}
		// a recursive CTE is offered as part of the query that defines it
		return node.type == QueryNodeType::SELECT_NODE || node.type == QueryNodeType::SET_OPERATION_NODE ||
		       node.type == QueryNodeType::RECURSIVE_CTE_NODE;
	}

	bool SupportsPushdown(const SQLStatement &statement) override {
		return statement_pushdown;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override;
	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) override;
	unique_ptr<TableRef> RemoteExecute(ClientContext &context, const string &sql) override;
	bool OfferPushdown(ClientContext &context, CV2VCatalogQueryPushdownInfo &info);

public:
	const CV2VCatalogDefinition definition;
	const string path;

private:
	//! The path the attach callback set for the database to report instead of `path`
	optional<string> reported_path;

	void DropSchema(ClientContext &context, DropInfo &info) override;

	//! Drops an entry the find callbacks handed out, through the drop callback of its kind.
	void DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade);
	//! As above, for a statement naming the kind `requested_type`, which differs from the kind of the entry only for
	//! a vcatalog whose callbacks validate drop kinds
	void DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade, CatalogType requested_type);
	//! Resolves a create finding `existing` under its name: throws unless the statement provides for it, and returns
	//! whether to go on creating, having dropped the existing entry, rather than to keep it.
	bool ReplaceExisting(CatalogTransaction transaction, CatalogEntry &existing, CatalogType type,
	                     OnCreateConflict on_conflict);

public:
	//! Resolves a schema of the database, or with a parent one nested in it
	optional_ptr<CatalogEntry> ResolveSchema(CatalogTransaction transaction, const string &name,
	                                         optional_ptr<BoundAtClause> at_clause = nullptr,
	                                         optional_ptr<CV2VCatalogSchema> parent = nullptr);

private:
	//! Throws unless the vcatalog can modify the rows of its tables, naming the statement
	void CheckModifiable(const char *statement) const;

private:
	//! Destroyed after every transaction state: the attached database destroys its transaction manager first
	unique_ptr<CV2UserData> catalog_state;
	//! Only set while the database is being attached
	Identifier default_schema = Identifier(DEFAULT_SCHEMA);
	//! Only set while the database is being attached
	bool query_pushdown = false;
	bool statement_pushdown = false;
	bool connect = false;
};

static auto Convert(duckdb_v2_vcatalog_database_handle database) -> CV2VirtualCatalog * {
	return reinterpret_cast<CV2VirtualCatalog *>(database);
}
static auto Convert(CV2VirtualCatalog *database) -> duckdb_v2_vcatalog_database_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_database_handle>(database);
}

//----------------------------------------------------------------------------------------------------------------------
// Entry Builders
//----------------------------------------------------------------------------------------------------------------------
//! Builds schemas of a vcatalog database, which share its state.
class CV2VCatalogSchemaBuilder {
public:
	CV2VCatalogSchemaBuilder(CV2VirtualCatalog &catalog, const Identifier &name) : catalog(catalog), name(name) {
		info.SetSchema(name);
	}

	unique_ptr<CV2VCatalogSchema> Build() {
		// As DuckDB's own main schema, which EXPORT DATABASE leaves to the database it imports into
		info.internal = !parent && StringUtil::CIEquals(name.GetIdentifierName(), DEFAULT_SCHEMA);
		return make_uniq<CV2VCatalogSchema>(catalog, info, std::move(state), parent);
	}

	void SetParent(CV2VCatalogSchema &parent_p);

public:
	shared_ptr<CV2UserData> state;

private:
	CV2VirtualCatalog &catalog;
	Identifier name;
	CreateSchemaInfo info;
	optional_ptr<CV2VCatalogSchema> parent;
};

static auto Convert(duckdb_v2_vcatalog_schema_builder_handle builder) -> CV2VCatalogSchemaBuilder * {
	return reinterpret_cast<CV2VCatalogSchemaBuilder *>(builder);
}
static auto Convert(CV2VCatalogSchemaBuilder *builder) -> duckdb_v2_vcatalog_schema_builder_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_schema_builder_handle>(builder);
}

//! Builds tables of a vcatalog schema, which share its state.
class CV2VCatalogTableBuilder {
public:
	CV2VCatalogTableBuilder(CV2VCatalogSchema &schema, const Identifier &name) : schema(schema), info(schema, name) {
	}

	void AddColumn(ColumnDefinition column) {
		if (info.columns.ColumnExists(column.Name()) || HasVirtualColumn(column.Name())) {
			throw InvalidInputException("The table %s already has a column named %s.", info.GetTableName(),
			                            column.Name());
		}
		info.columns.AddColumn(std::move(column));
		value_sources.push_back(ColumnValueSource::DUCKDB_DEFAULT);
	}

	void SetColumnValue(idx_t index, ColumnValueSource source) {
		if (index >= info.columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		value_sources[index] = source;
	}

	//! Declares a virtual column, returning the index the scan sees it under
	idx_t AddVirtualColumn(const Identifier &name, const LogicalType &type) {
		if (info.columns.ColumnExists(name) || HasVirtualColumn(name)) {
			throw InvalidInputException("The table %s already has a column named %s.", info.GetTableName(), name);
		}
		auto index = CV2_VCATALOG_VIRTUAL_COLUMN_START + added_virtual_columns.size();
		added_virtual_columns.push_back(TableColumn(name, type));
		return index;
	}

	void SetRowIdentity(vector<idx_t> identity) {
		for (idx_t i = 0; i < identity.size(); i++) {
			VerifyIdentityColumn(identity[i]);
			for (idx_t j = 0; j < i; j++) {
				if (identity[i] == identity[j]) {
					throw InvalidInputException("The column %llu appears twice in the row identity.", identity[i]);
				}
			}
		}
		row_identity = std::move(identity);
	}

	void SetRowId(bool has_row_id_p) {
		has_row_id = has_row_id_p;
		if (has_row_id) {
			row_identity = {CV2_VCATALOG_ROW_ID_INDEX};
			return;
		}
		for (auto column : row_identity) {
			if (column == CV2_VCATALOG_ROW_ID_INDEX) {
				row_identity.clear();
				return;
			}
		}
	}

	void SetColumnNotNull(idx_t index) {
		if (index >= info.columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		for (auto &constraint : info.constraints) {
			if (constraint->type == ConstraintType::NOT_NULL &&
			    constraint->Cast<NotNullConstraint>().index.index == index) {
				return;
			}
		}
		info.constraints.push_back(make_uniq<NotNullConstraint>(LogicalIndex(index)));
	}

	void SetColumnDefault(idx_t index, const string &sql) {
		if (index >= info.columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		auto &column = info.columns.GetColumnMutable(LogicalIndex(index));
		vector<unique_ptr<ParsedExpression>> expressions;
		try {
			auto parser = Parser::GetBuiltinParser();
			expressions = parser.ParseExpressionList(sql);
		} catch (std::exception &) {
			if (value_sources[index] == ColumnValueSource::DUCKDB_DEFAULT) {
				throw;
			}
			// DuckDB never evaluates the default of a column the storage fills in: it is only shown
			column.SetDefaultValue(nullptr);
			return;
		}
		if (expressions.size() != 1) {
			if (value_sources[index] != ColumnValueSource::DUCKDB_DEFAULT) {
				column.SetDefaultValue(nullptr);
				return;
			}
			throw InvalidInputException("The default of a column must be a single expression.");
		}
		column.SetDefaultValue(std::move(expressions[0]));
	}

	void SetColumnComment(idx_t index, const string &comment) {
		if (index >= info.columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		info.columns.GetColumnMutable(LogicalIndex(index)).SetComment(Value(comment));
	}

	void SetComment(const string &comment) {
		info.comment = Value(comment);
	}

	//! Takes a table constraint written as SQL, read against the columns added so far
	void AddConstraint(const string &sql) {
		string statement = "CREATE TABLE t(";
		for (auto &column : info.columns.Logical()) {
			statement += SQLQuotedIdentifier::ToString(column.Name()) + " INTEGER, ";
		}
		statement += sql + ")";
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(statement);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT) {
			throw InvalidInputException("The SQL of a constraint must be a single table constraint.");
		}
		auto &create = parser.statements[0]->Cast<CreateStatement>().info;
		if (create->type != CatalogType::TABLE_ENTRY) {
			throw InvalidInputException("The SQL of a constraint must be a single table constraint.");
		}
		auto &parsed = create->Cast<CreateTableInfo>();
		if (parsed.columns.LogicalColumnCount() != info.columns.LogicalColumnCount() ||
		    parsed.constraints.size() != 1) {
			throw InvalidInputException("The SQL of a constraint must be a single table constraint.");
		}
		auto &constraint = parsed.constraints[0];
		if (constraint->type == ConstraintType::NOT_NULL) {
			throw InvalidInputException("Declare a column NOT NULL with its own setter.");
		}
		switch (constraint->type) {
		case ConstraintType::UNIQUE: {
			auto &unique = constraint->Cast<UniqueConstraint>();
			VerifyColumns(unique.GetColumnNames());
			VerifyDistinct(unique.GetColumnNames(), unique.IsPrimaryKey() ? "primary key" : "unique constraint");
			if (unique.IsPrimaryKey() && HasPrimaryKey()) {
				throw InvalidInputException("The table %s has more than one primary key.", info.GetTableName());
			}
			if (unique.IsPrimaryKey()) {
				// As in CREATE TABLE, the columns of a primary key are NOT NULL
				for (auto name : unique.GetColumnNames()) {
					SetColumnNotNull(info.columns.GetColumnIndex(name).index);
				}
			}
			break;
		}
		case ConstraintType::CHECK: {
			auto &check = constraint->Cast<CheckConstraint>();
			if (check.HasLambda()) {
				throw NotImplementedException("Lambda functions are currently not supported in CHECK constraints.");
			}
			VerifyColumns(check.GetReferencedColumns(info.GetTableName()));
			break;
		}
		case ConstraintType::FOREIGN_KEY: {
			auto &fk = constraint->Cast<ForeignKeyConstraint>();
			VerifyColumns(fk.fk_columns);
			VerifyDistinct(fk.fk_columns, "foreign key");
			// As in CREATE TABLE, a reference to a table of this catalog is stored without the catalog
			if (fk.referenced_table.Path().size() >= 3 &&
			    fk.referenced_table.Catalog() == schema.ParentCatalog().GetName()) {
				fk.referenced_table.StripCatalog();
			}
			break;
		}
		default:
			break;
		}
		info.constraints.push_back(std::move(constraint));
	}

	//! Takes the table over from the builder, which is destroyed afterwards
	unique_ptr<CV2VCatalogTable> Build() {
		if (info.columns.empty()) {
			throw InvalidInputException("The table %s has no columns.", info.GetTableName());
		}
		virtual_column_map_t virtual_columns;
		CV2VirtualColumnIds virtual_column_ids;
		if (has_row_id) {
			virtual_columns.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE)));
			virtual_column_ids.emplace_back(CV2_VCATALOG_ROW_ID_INDEX, COLUMN_IDENTIFIER_ROW_ID);
		}
		// A table in reader mode is scanned by the reader, whose virtual columns it declares
		bool reader_mode = scan && scan->function && CV2IsReaderScanFunction(*scan->function);
		if (reader_mode && has_row_id) {
			throw InvalidInputException("The table %s is scanned by a reader, so it cannot have a rowid.",
			                            info.GetTableName());
		}
		for (idx_t i = 0; i < added_virtual_columns.size(); i++) {
			auto index = CV2_VCATALOG_VIRTUAL_COLUMN_START + i;
			auto id = reader_mode ? CV2ReaderVirtualColumnId(info.GetTableName(), added_virtual_columns[i]) : index;
			virtual_columns.insert(make_pair(id, added_virtual_columns[i]));
			if (id != index) {
				virtual_column_ids.emplace_back(index, id);
			}
		}
		// Virtual columns are told apart from the declared ones by their place among the columns the scan is asked for
		if (!virtual_columns.empty() && !reader_mode && scan && scan->function &&
		    !scan->function->projection_pushdown) {
			throw InvalidInputException("The table %s has virtual columns, so its scan function requires projection "
			                            "pushdown.",
			                            info.GetTableName());
		}
		vector<column_t> identity;
		for (auto column : row_identity) {
			identity.push_back(CV2RowIdentityEngineId(column, virtual_column_ids));
		}
		// The table takes the columns of the info it is created from
		auto table_info = unique_ptr_cast<CreateInfo, CreateTableInfo>(info.Copy());
		return make_uniq<CV2VCatalogTable>(schema.ParentCatalog(), schema, *table_info, std::move(state),
		                                   std::move(scan), std::move(virtual_columns), std::move(virtual_column_ids),
		                                   std::move(identity), value_sources);
	}

public:
	shared_ptr<CV2UserData> state;
	shared_ptr<const CV2VCatalogScan> scan;

private:
	bool HasVirtualColumn(const Identifier &name) const {
		for (auto &column : added_virtual_columns) {
			if (column.name == name) {
				return true;
			}
		}
		return false;
	}

	void VerifyIdentityColumn(idx_t column) const {
		if (column < info.columns.LogicalColumnCount()) {
			return;
		}
		if (column == CV2_VCATALOG_ROW_ID_INDEX && has_row_id) {
			return;
		}
		if (column >= CV2_VCATALOG_VIRTUAL_COLUMN_START &&
		    column - CV2_VCATALOG_VIRTUAL_COLUMN_START < added_virtual_columns.size()) {
			return;
		}
		throw InvalidInputException("The column %llu of the row identity is neither a column nor a virtual column of "
		                            "the table %s.",
		                            column, info.GetTableName());
	}

	bool HasPrimaryKey() const {
		for (auto &constraint : info.constraints) {
			if (constraint->type == ConstraintType::UNIQUE && constraint->Cast<UniqueConstraint>().IsPrimaryKey()) {
				return true;
			}
		}
		return false;
	}

	void VerifyColumn(const Identifier &name) const {
		if (!info.columns.ColumnExists(name)) {
			throw InvalidInputException("The constraint refers to the column \"%s\", which the table %s does not have.",
			                            name.GetIdentifierName(), info.GetTableName());
		}
	}

	void VerifyColumns(const vector<Identifier> &names) const {
		for (auto &name : names) {
			VerifyColumn(name);
		}
	}

	void VerifyDistinct(const vector<Identifier> &names, const char *what) const {
		for (idx_t i = 0; i < names.size(); i++) {
			for (idx_t j = 0; j < i; j++) {
				if (names[i] == names[j]) {
					throw InvalidInputException("The column \"%s\" appears twice in the %s.",
					                            names[i].GetIdentifierName(), what);
				}
			}
		}
	}

private:
	CV2VCatalogSchema &schema;
	CreateTableInfo info;
	//! The virtual columns added, in order
	vector<TableColumn> added_virtual_columns;
	bool has_row_id = false;
	//! The row identity as the API numbers its columns
	vector<idx_t> row_identity;
	//! Who fills in each column a statement does not write
	vector<ColumnValueSource> value_sources;
};

static auto Convert(duckdb_v2_vcatalog_table_builder_handle builder) -> CV2VCatalogTableBuilder * {
	return reinterpret_cast<CV2VCatalogTableBuilder *>(builder);
}
static auto Convert(CV2VCatalogTableBuilder *builder) -> duckdb_v2_vcatalog_table_builder_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_builder_handle>(builder);
}

//! Builds functions and macros of a vcatalog schema.
class CV2VCatalogFunctionBuilder {
public:
	CV2VCatalogFunctionBuilder(CV2VCatalogSchema &schema, unique_ptr<CreateFunctionInfo> info_p)
	    : schema(schema), info(std::move(info_p)) {
		if (info->GetFunctionName().GetIdentifierName().empty()) {
			throw InvalidInputException("A function of a schema needs a name.");
		}
		// Whatever the function or statement says, the entry is one of this schema
		info->SetQualifiedName(schema.GetQualifiedName(info->GetFunctionName()));
		info->temporary = false;
		info->internal = false;
	}

	//! Takes the name and the overloads of the macro from a CREATE MACRO statement.
	static unique_ptr<CV2VCatalogFunctionBuilder> FromSQL(CV2VCatalogSchema &schema, const string &sql) {
		// A builder has no connection to parse for, so syntax added by extensions is not available
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT) {
			throw InvalidInputException("The SQL of a macro must be a single CREATE MACRO statement.");
		}
		auto &create = parser.statements[0]->Cast<CreateStatement>().info;
		if (create->type != CatalogType::MACRO_ENTRY && create->type != CatalogType::TABLE_MACRO_ENTRY) {
			throw InvalidInputException("The SQL of a macro must be a single CREATE MACRO statement.");
		}
		auto &macro_info = create->Cast<CreateMacroInfo>();
		// Nothing binds the macro, so its parameter types are resolved here: only built-in types are known
		for (auto &macro : macro_info.macros) {
			for (idx_t i = 0; i < macro->types.size(); i++) {
				auto &type = macro->types[i];
				if (!type.IsUnbound()) {
					continue;
				}
				auto bound = UnboundType::TryDefaultBind(type);
				if (bound.IsUnbound() || bound.id() == LogicalTypeId::INVALID) {
					throw InvalidInputException("The type of parameter %s of macro %s is not a built-in type.",
					                            macro->parameters[i]->ToString(),
					                            macro_info.GetFunctionName().GetIdentifierName());
				}
				type = std::move(bound);
			}
		}
		return make_uniq<CV2VCatalogFunctionBuilder>(
		    schema, unique_ptr_cast<CreateInfo, CreateFunctionInfo>(std::move(create)));
	}

	//! Takes the entry over from the builder, which is destroyed afterwards
	unique_ptr<CatalogEntry> Build() {
		auto &catalog = schema.ParentCatalog();
		switch (info->type) {
		case CatalogType::TABLE_FUNCTION_ENTRY:
			return make_uniq<CV2VCatalogTableFunction>(catalog, schema, info->Cast<CreateTableFunctionInfo>(),
			                                           std::move(state));
		case CatalogType::SCALAR_FUNCTION_ENTRY:
			return make_uniq<CV2VCatalogScalarFunction>(catalog, schema, info->Cast<CreateScalarFunctionInfo>(),
			                                            std::move(state));
		case CatalogType::MACRO_ENTRY:
			return make_uniq<CV2VCatalogMacro>(catalog, schema, info->Cast<CreateMacroInfo>(), std::move(state));
		case CatalogType::TABLE_MACRO_ENTRY:
			return make_uniq<CV2VCatalogTableMacro>(catalog, schema, info->Cast<CreateMacroInfo>(), std::move(state));
		default:
			throw InternalException("Unsupported function type in CV2VCatalogFunctionBuilder");
		}
	}

public:
	shared_ptr<CV2UserData> state;

private:
	CV2VCatalogSchema &schema;
	unique_ptr<CreateFunctionInfo> info;
};

static auto Convert(duckdb_v2_vcatalog_function_builder_handle builder) -> CV2VCatalogFunctionBuilder * {
	return reinterpret_cast<CV2VCatalogFunctionBuilder *>(builder);
}
static auto Convert(CV2VCatalogFunctionBuilder *builder) -> duckdb_v2_vcatalog_function_builder_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_function_builder_handle>(builder);
}

//! Builds views of a vcatalog schema, which share its state.
class CV2VCatalogViewBuilder {
public:
	CV2VCatalogViewBuilder(CV2VCatalogSchema &schema, const Identifier &name)
	    : schema(schema), info(make_uniq<CreateViewInfo>(schema, name)) {
	}

	//! Takes the name, the column aliases and the query of the view from a CREATE VIEW statement.
	CV2VCatalogViewBuilder(CV2VCatalogSchema &schema, const string &sql) : schema(schema) {
		// A builder has no connection to parse for, so syntax added by extensions is not available
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT ||
		    parser.statements[0]->Cast<CreateStatement>().info->type != CatalogType::VIEW_ENTRY) {
			throw InvalidInputException("The SQL of a view must be a single CREATE VIEW statement.");
		}
		info =
		    unique_ptr_cast<CreateInfo, CreateViewInfo>(std::move(parser.statements[0]->Cast<CreateStatement>().info));
		// Whatever the statement says, the view is one of this schema
		info->SetQualifiedName(schema.GetQualifiedName(info->GetViewName()));
		info->temporary = false;
	}

	void SetQuery(const string &sql) {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
			throw InvalidInputException("The query of a view must be a single SELECT statement.");
		}
		info->query = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
		info->sql = sql;
	}

	void AddColumnAlias(Identifier alias) {
		info->aliases.push_back(std::move(alias));
	}

	void SetComment(const string &comment) {
		info->comment = Value(comment);
	}

	void SetColumnComment(const string &name, const string &comment) {
		if (name.empty()) {
			throw InvalidInputException("The name of a column must not be empty.");
		}
		info->column_comments_map[Identifier(name)] = Value(comment);
	}

	//! Takes the view over from the builder, which is destroyed afterwards
	unique_ptr<CV2VCatalogView> Build() {
		if (!info->query) {
			throw InvalidInputException("The view %s has no query.", info->GetViewName());
		}
		// The view takes the query of the info it is created from
		auto view_info = unique_ptr_cast<CreateInfo, CreateViewInfo>(info->Copy());
		return make_uniq<CV2VCatalogView>(schema.ParentCatalog(), schema, *view_info, std::move(state));
	}

public:
	shared_ptr<CV2UserData> state;

private:
	CV2VCatalogSchema &schema;
	unique_ptr<CreateViewInfo> info;
};

static auto Convert(duckdb_v2_vcatalog_view_builder_handle builder) -> CV2VCatalogViewBuilder * {
	return reinterpret_cast<CV2VCatalogViewBuilder *>(builder);
}
static auto Convert(CV2VCatalogViewBuilder *builder) -> duckdb_v2_vcatalog_view_builder_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_view_builder_handle>(builder);
}

//----------------------------------------------------------------------------------------------------------------------
// Attach Info
//----------------------------------------------------------------------------------------------------------------------
class CV2VCatalogAttachInfo {
public:
	CV2VCatalogAttachInfo(CV2VirtualCatalog &catalog, const string &name, const string &path, bool read_only,
	                      const unordered_map<string, Value> &options)
	    : catalog(catalog), name(name), path(path), read_only(read_only), options(options) {
		for (auto &entry : options) {
			option_names.push_back(entry.first);
		}
		std::sort(option_names.begin(), option_names.end());
	}

	const string &GetOptionName(idx_t index) const {
		if (index >= option_names.size()) {
			throw InvalidInputException("Option index out of bounds.");
		}
		return option_names[index];
	}

	//! Finds the option named `option_name`, marking it as recognized.
	optional_ptr<const Value> FindOption(const string &option_name) {
		for (auto &entry : options) {
			if (StringUtil::CIEquals(entry.first, option_name)) {
				recognized_options.insert(entry.first);
				return &entry.second;
			}
		}
		return nullptr;
	}

	void CheckOptionsRecognized() const {
		for (auto &entry : options) {
			if (recognized_options.find(entry.first) == recognized_options.end()) {
				throw BinderException("Unrecognized option for attach \"%s\"", entry.first);
			}
		}
	}

public:
	CV2VirtualCatalog &catalog;
	const string &name;
	const string &path;
	const bool read_only;
	//! Whether the attach callback marked the database read-only
	bool set_read_only = false;

	idx_t GetOptionCount() const {
		return option_names.size();
	}

private:
	const unordered_map<string, Value> &options;
	//! The names of the options, in order
	vector<string> option_names;
	unordered_set<string> recognized_options;
};

static auto Convert(duckdb_v2_vcatalog_attach_info_handle info) -> CV2VCatalogAttachInfo * {
	return reinterpret_cast<CV2VCatalogAttachInfo *>(info);
}
static auto Convert(CV2VCatalogAttachInfo *info) -> duckdb_v2_vcatalog_attach_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_attach_info_handle>(info);
}

//----------------------------------------------------------------------------------------------------------------------
// Transaction
//----------------------------------------------------------------------------------------------------------------------
class CV2VCatalogTransaction final : public Transaction {
public:
	CV2VCatalogTransaction(TransactionManager &manager, Context &context) : Transaction(manager, context) {
	}

	//! The entry of a type the implementation resolved a name of the schema to, kept until the transaction ends
	CatalogEntry &GetTypeEntry(Catalog &catalog, SchemaCatalogEntry &schema, const string &name,
	                           const LogicalType &type) {
		lock_guard<mutex> guard(type_lock);
		auto &entry = type_entries[make_pair(reference<SchemaCatalogEntry>(schema), name)];
		if (entry && entry->Cast<TypeCatalogEntry>().user_type == type) {
			return *entry;
		}
		if (entry) {
			// a statement of this transaction may still refer to the entry it found before
			retired_type_entries.push_back(std::move(entry));
		}
		CreateTypeInfo info(name, type);
		entry = make_uniq<TypeCatalogEntry>(catalog, schema, info);
		return *entry;
	}

	unique_ptr<CV2UserData> transaction_state;

private:
	struct TypeKeyLess {
		bool operator()(const pair<reference<SchemaCatalogEntry>, string> &a,
		                const pair<reference<SchemaCatalogEntry>, string> &b) const {
			if (&a.first.get() != &b.first.get()) {
				return &a.first.get() < &b.first.get();
			}
			return a.second < b.second;
		}
	};

	mutex type_lock;
	map<pair<reference<SchemaCatalogEntry>, string>, unique_ptr<CatalogEntry>, TypeKeyLess> type_entries;
	vector<unique_ptr<CatalogEntry>> retired_type_entries;
};

static auto Convert(duckdb_v2_vcatalog_transaction_handle transaction) -> CV2VCatalogTransaction * {
	return reinterpret_cast<CV2VCatalogTransaction *>(transaction);
}
static auto Convert(CV2VCatalogTransaction *transaction) -> duckdb_v2_vcatalog_transaction_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_transaction_handle>(transaction);
}

//! Backs the begin info handle.
class CV2VCatalogBeginInfo {
public:
	CV2VCatalogBeginInfo(CV2VCatalogTransaction &transaction, bool read_only, bool auto_commit, timestamp_t start_time)
	    : transaction(transaction), read_only(read_only), auto_commit(auto_commit), start_time(start_time) {
	}

	CV2VCatalogTransaction &transaction;
	const bool read_only;
	const bool auto_commit;
	const timestamp_t start_time;
};

static auto Convert(duckdb_v2_vcatalog_transaction_begin_info_handle info) -> CV2VCatalogBeginInfo * {
	return reinterpret_cast<CV2VCatalogBeginInfo *>(info);
}
static auto Convert(CV2VCatalogBeginInfo *info) -> duckdb_v2_vcatalog_transaction_begin_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_transaction_begin_info_handle>(info);
}

//----------------------------------------------------------------------------------------------------------------------
// AT Clause
//----------------------------------------------------------------------------------------------------------------------
static auto Convert(duckdb_v2_vcatalog_at_clause_handle at_clause) -> BoundAtClause * {
	return reinterpret_cast<BoundAtClause *>(at_clause);
}
static auto Convert(BoundAtClause *at_clause) -> duckdb_v2_vcatalog_at_clause_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_at_clause_handle>(at_clause);
}

//----------------------------------------------------------------------------------------------------------------------
// Finding and Listing Schemas
//----------------------------------------------------------------------------------------------------------------------
static void *GetTransactionState(CV2VCatalogTransaction &transaction) {
	return GetState(transaction.transaction_state);
}

//! Throws unless `schema` was created in `catalog`.
static void CheckSchemaOf(CV2VirtualCatalog &catalog, CV2VCatalogSchema &schema) {
	if (&schema.ParentCatalog() != &catalog) {
		throw InvalidInputException("The schema %s was built in a different database.", schema.name);
	}
}

//! Backs the schema find info handle.
class CV2VCatalogSchemaFindInfo {
public:
	CV2VCatalogSchemaFindInfo(CV2VirtualCatalog &catalog, CV2VCatalogTransaction &transaction, const string &name,
	                          optional_ptr<BoundAtClause> at_clause, optional_ptr<CV2VCatalogSchema> parent)
	    : catalog(catalog), transaction(transaction), name(name), at_clause(at_clause), parent(parent) {
	}

	CV2VirtualCatalog &catalog;
	CV2VCatalogTransaction &transaction;
	const string &name;
	optional_ptr<BoundAtClause> at_clause;
	optional_ptr<CV2VCatalogSchema> parent;
	optional_ptr<CV2VCatalogSchema> result;
};

static auto Convert(duckdb_v2_vcatalog_schema_find_info_handle info) -> CV2VCatalogSchemaFindInfo * {
	return reinterpret_cast<CV2VCatalogSchemaFindInfo *>(info);
}
static auto Convert(CV2VCatalogSchemaFindInfo *info) -> duckdb_v2_vcatalog_schema_find_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_schema_find_info_handle>(info);
}

//! Backs the schema list info handle.
class CV2VCatalogSchemaListInfo {
public:
	CV2VCatalogSchemaListInfo(CV2VirtualCatalog &catalog, CV2VCatalogTransaction &transaction)
	    : catalog(catalog), transaction(transaction) {
	}

	void AddSchema(CV2VCatalogSchema &schema) {
		if (added.insert(schema).second) {
			schemas.push_back(schema);
		}
	}

	CV2VirtualCatalog &catalog;
	CV2VCatalogTransaction &transaction;
	vector<reference<CV2VCatalogSchema>> schemas;

private:
	reference_set_t<CV2VCatalogSchema> added;
};

static auto Convert(duckdb_v2_vcatalog_schema_list_info_handle info) -> CV2VCatalogSchemaListInfo * {
	return reinterpret_cast<CV2VCatalogSchemaListInfo *>(info);
}
static auto Convert(CV2VCatalogSchemaListInfo *info) -> duckdb_v2_vcatalog_schema_list_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_schema_list_info_handle>(info);
}

CV2VCatalogTransaction &CV2VirtualCatalog::GetTransaction(CatalogTransaction transaction) {
	if (transaction.transaction && &transaction.transaction->manager == &GetAttached().GetTransactionManager()) {
		return transaction.transaction->Cast<CV2VCatalogTransaction>();
	}
	// Only DuckDB's own catalogs are used without a connection
	return Transaction::Get(transaction.GetContext(), *this).Cast<CV2VCatalogTransaction>();
}

//----------------------------------------------------------------------------------------------------------------------
// Detach and Database Size
//----------------------------------------------------------------------------------------------------------------------
void CV2VirtualCatalog::OnDetach(ClientContext &context) {
	auto detach_cb = definition.detach_cb;
	if (!detach_cb) {
		return;
	}
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		detach_cb(Convert(this), callback_context, err);
	});
}

//! Backs the database size info handle.
class CV2VCatalogDatabaseSizeInfo {
public:
	idx_t bytes = 0;
};

static auto Convert(duckdb_v2_vcatalog_database_size_info_handle info) -> CV2VCatalogDatabaseSizeInfo * {
	return reinterpret_cast<CV2VCatalogDatabaseSizeInfo *>(info);
}
static auto Convert(CV2VCatalogDatabaseSizeInfo *info) -> duckdb_v2_vcatalog_database_size_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_database_size_info_handle>(info);
}

DatabaseSize CV2VirtualCatalog::GetDatabaseSize(ClientContext &context) {
	DatabaseSize result;
	auto size_cb = definition.database_size_cb;
	if (!size_cb) {
		return result;
	}
	auto &transaction = Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>();
	CV2VCatalogDatabaseSizeInfo info;
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		size_cb(Convert(&info), Convert(this), Convert(&transaction), callback_context, err);
	});
	result.bytes = info.bytes;
	return result;
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::ResolveSchema(CatalogTransaction transaction, const string &name,
                                                            optional_ptr<BoundAtClause> at_clause,
                                                            optional_ptr<CV2VCatalogSchema> parent) {
	auto find_cb = definition.schema_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogSchemaFindInfo info(*this, GetTransaction(transaction), name, at_clause, parent);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      find_cb(Convert(&info), Convert(this), Convert(&info.transaction), context, err);
	                      });
	return info.result.get();
}

vector<reference<CV2VCatalogSchema>> CV2VirtualCatalog::ListSchemas(ClientContext &context) {
	auto list_cb = definition.schema_list_cb;
	if (!list_cb) {
		return {};
	}
	CV2VCatalogSchemaListInfo info(*this, Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>());
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), Convert(&info.transaction), callback_context, err);
	});
	return std::move(info.schemas);
}

void CV2VirtualCatalog::ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) {
	// Visited once the callback returned, so the engine's callback cannot run inside the implementation's
	auto schemas = ListSchemas(context);
	// As DuckDB's own catalogs, visit the tree depth first, each schema before those nested in it
	reference_map_t<SchemaCatalogEntry, vector<reference<CV2VCatalogSchema>>> children;
	reference_set_t<SchemaCatalogEntry> listed;
	for (auto &schema : schemas) {
		listed.insert(schema.get());
	}
	vector<reference<CV2VCatalogSchema>> roots;
	for (auto &schema : schemas) {
		auto parent = schema.get().GetParentSchema();
		if (parent && listed.count(*parent)) {
			children[*parent].push_back(schema);
		} else {
			roots.push_back(schema);
		}
	}
	vector<reference<CV2VCatalogSchema>> pending(roots.rbegin(), roots.rend());
	while (!pending.empty()) {
		auto &schema = pending.back().get();
		pending.pop_back();
		callback(schema);
		auto entry = children.find(schema);
		if (entry != children.end()) {
			pending.insert(pending.end(), entry->second.rbegin(), entry->second.rend());
		}
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Finding and Listing Tables
//----------------------------------------------------------------------------------------------------------------------
//! Backs the table find info handle.
class CV2VCatalogTableFindInfo {
public:
	CV2VCatalogTableFindInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema, const string &name,
	                         optional_ptr<BoundAtClause> at_clause)
	    : transaction(transaction), schema(schema), name(name), at_clause(at_clause) {
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogSchema &schema;
	const string &name;
	optional_ptr<BoundAtClause> at_clause;
	//! The table or view found
	optional_ptr<CatalogEntry> result;
};

static auto Convert(duckdb_v2_vcatalog_table_find_info_handle info) -> CV2VCatalogTableFindInfo * {
	return reinterpret_cast<CV2VCatalogTableFindInfo *>(info);
}
static auto Convert(CV2VCatalogTableFindInfo *info) -> duckdb_v2_vcatalog_table_find_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_find_info_handle>(info);
}

//! Backs the table list info handle.
class CV2VCatalogTableListInfo {
public:
	CV2VCatalogTableListInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema, CatalogType kind)
	    : transaction(transaction), schema(schema), kind(kind) {
	}

	void AddEntry(CatalogEntry &entry) {
		if (added.insert(entry).second) {
			entries.push_back(entry);
		}
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogSchema &schema;
	//! Whether tables or views are listed
	const CatalogType kind;
	//! The tables and views listed
	vector<reference<CatalogEntry>> entries;

private:
	reference_set_t<CatalogEntry> added;
};

static auto Convert(duckdb_v2_vcatalog_table_list_info_handle info) -> CV2VCatalogTableListInfo * {
	return reinterpret_cast<CV2VCatalogTableListInfo *>(info);
}
static auto Convert(CV2VCatalogTableListInfo *info) -> duckdb_v2_vcatalog_table_list_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_list_info_handle>(info);
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::ResolveTable(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                           const string &name, optional_ptr<BoundAtClause> at_clause) {
	auto find_cb = definition.table_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogTableFindInfo info(GetTransaction(transaction), schema, name, at_clause);
	InvokeCatalogCallback(
	    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		    find_cb(Convert(&info), Convert(this), Convert(&info.transaction), Convert(&schema), context, err);
	    });
	return info.result.get();
}

void CV2VirtualCatalog::ListTables(ClientContext &context, CV2VCatalogSchema &schema, CatalogType kind,
                                   const std::function<void(CatalogEntry &)> &callback) {
	auto list_cb = definition.table_list_cb;
	if (!list_cb) {
		return;
	}
	CV2VCatalogTableListInfo info(Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>(), schema, kind);
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), Convert(&info.transaction), Convert(&schema), callback_context, err);
	});
	for (auto &entry : info.entries) {
		// Listing tables includes views, as in other catalogs; listing views excludes tables
		if (kind == CatalogType::TABLE_ENTRY || entry.get().type == kind) {
			callback(entry.get());
		}
	}
}

//! Tables and views share a namespace, and the callbacks finding and listing them
static bool IsTableOrView(CatalogType type) {
	return type == CatalogType::TABLE_ENTRY || type == CatalogType::VIEW_ENTRY;
}

//----------------------------------------------------------------------------------------------------------------------
// Finding and Listing Types
//----------------------------------------------------------------------------------------------------------------------
//! Backs the type find info handle.
class CV2VCatalogTypeFindInfo {
public:
	//! The type found
	unique_ptr<LogicalType> result;
};

static auto Convert(duckdb_v2_vcatalog_type_find_info_handle info) -> CV2VCatalogTypeFindInfo * {
	return reinterpret_cast<CV2VCatalogTypeFindInfo *>(info);
}
static auto Convert(CV2VCatalogTypeFindInfo *info) -> duckdb_v2_vcatalog_type_find_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_type_find_info_handle>(info);
}

//! Backs the type list info handle.
class CV2VCatalogTypeListInfo {
public:
	void AddType(string name, LogicalType type) {
		if (added.insert(name).second) {
			types.emplace_back(std::move(name), std::move(type));
		}
	}

	//! The types listed, by name
	vector<pair<string, LogicalType>> types;

private:
	unordered_set<string> added;
};

static auto Convert(duckdb_v2_vcatalog_type_list_info_handle info) -> CV2VCatalogTypeListInfo * {
	return reinterpret_cast<CV2VCatalogTypeListInfo *>(info);
}
static auto Convert(CV2VCatalogTypeListInfo *info) -> duckdb_v2_vcatalog_type_list_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_type_list_info_handle>(info);
}

//! A user type names a fully defined type
static void VerifyUserType(const LogicalType &type) {
	if (!type.IsComplete()) {
		throw InvalidInputException("A type must name a fully defined concrete type.");
	}
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::ResolveType(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                          const string &name) {
	auto find_cb = definition.type_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	auto &vcatalog_transaction = GetTransaction(transaction);
	CV2VCatalogTypeFindInfo info;
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      find_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&schema),
		                              name.c_str(), name.size(), context, err);
	                      });
	if (!info.result) {
		return nullptr;
	}
	return vcatalog_transaction.GetTypeEntry(*this, schema, name, *info.result);
}

void CV2VirtualCatalog::ListTypes(ClientContext &context, CV2VCatalogSchema &schema,
                                  const std::function<void(CatalogEntry &)> &callback) {
	auto list_cb = definition.type_list_cb;
	if (!list_cb) {
		return;
	}
	auto &vcatalog_transaction = Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>();
	CV2VCatalogTypeListInfo info;
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&schema), callback_context, err);
	});
	for (auto &type : info.types) {
		callback(vcatalog_transaction.GetTypeEntry(*this, schema, type.first, type.second));
	}
}

//! Backs the function find info handle.
class CV2VCatalogFunctionFindInfo {
public:
	CV2VCatalogFunctionFindInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema, const string &name,
	                            CatalogType kind)
	    : transaction(transaction), schema(schema), name(name), kind(kind) {
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogSchema &schema;
	const string &name;
	//! The namespace searched: SCALAR_FUNCTION_ENTRY or TABLE_FUNCTION_ENTRY
	const CatalogType kind;
	optional_ptr<CatalogEntry> result;
};

static auto Convert(duckdb_v2_vcatalog_function_find_info_handle info) -> CV2VCatalogFunctionFindInfo * {
	return reinterpret_cast<CV2VCatalogFunctionFindInfo *>(info);
}
static auto Convert(CV2VCatalogFunctionFindInfo *info) -> duckdb_v2_vcatalog_function_find_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_function_find_info_handle>(info);
}

//! Backs the function list info handle.
class CV2VCatalogFunctionListInfo {
public:
	CV2VCatalogFunctionListInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema, CatalogType kind)
	    : transaction(transaction), schema(schema), kind(kind) {
	}

	void AddEntry(CatalogEntry &entry) {
		if (added.insert(entry).second) {
			entries.push_back(entry);
		}
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogSchema &schema;
	//! The namespace listed: SCALAR_FUNCTION_ENTRY or TABLE_FUNCTION_ENTRY
	const CatalogType kind;
	vector<reference<CatalogEntry>> entries;

private:
	reference_set_t<CatalogEntry> added;
};

static auto Convert(duckdb_v2_vcatalog_function_list_info_handle info) -> CV2VCatalogFunctionListInfo * {
	return reinterpret_cast<CV2VCatalogFunctionListInfo *>(info);
}
static auto Convert(CV2VCatalogFunctionListInfo *info) -> duckdb_v2_vcatalog_function_list_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_function_list_info_handle>(info);
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::ResolveFunction(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                              const string &name, CatalogType kind) {
	auto find_cb = definition.function_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogFunctionFindInfo info(GetTransaction(transaction), schema, name, kind);
	InvokeCatalogCallback(
	    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		    find_cb(Convert(&info), Convert(this), Convert(&info.transaction), Convert(&schema), context, err);
	    });
	return info.result.get();
}

void CV2VirtualCatalog::ListFunctions(ClientContext &context, CV2VCatalogSchema &schema, CatalogType kind,
                                      const std::function<void(CatalogEntry &)> &callback) {
	auto list_cb = definition.function_list_cb;
	if (!list_cb) {
		return;
	}
	CV2VCatalogFunctionListInfo info(Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>(), schema, kind);
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), Convert(&info.transaction), Convert(&schema), callback_context, err);
	});
	for (auto &entry : info.entries) {
		if (FunctionNamespace(entry.get().type) == kind) {
			callback(entry.get());
		}
	}
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::LookupEntry(CatalogTransaction transaction,
                                                          const EntryLookupInfo &lookup_info) {
	auto &catalog = ParentCatalog().Cast<CV2VirtualCatalog>();
	auto type = lookup_info.GetCatalogType();
	if (type == CatalogType::TYPE_ENTRY) {
		return catalog.ResolveType(transaction, *this, lookup_info.GetEntryName());
	}
	if (type == CatalogType::INDEX_ENTRY) {
		return catalog.ResolveIndex(transaction, *this, lookup_info.GetEntryName());
	}
	if (IsTableOrView(type)) {
		return catalog.ResolveTable(transaction, *this, lookup_info.GetEntryName(), lookup_info.GetAtClause());
	}
	auto kind = FunctionNamespace(type);
	if (kind != CatalogType::INVALID) {
		return catalog.ResolveFunction(transaction, *this, lookup_info.GetEntryName(), kind);
	}
	if (type == CatalogType::SCHEMA_ENTRY && catalog.SupportsNestedSchemas()) {
		return catalog.ResolveSchema(transaction, lookup_info.GetEntryName(), lookup_info.GetAtClause(), this);
	}
	return nullptr;
}

void CV2VCatalogSchema::Scan(ClientContext &context, CatalogType type,
                             const std::function<void(CatalogEntry &)> &callback) {
	if (type == CatalogType::INDEX_ENTRY) {
		ParentCatalog().Cast<CV2VirtualCatalog>().ListIndexes(context, *this, callback);
		return;
	}
	auto &catalog = ParentCatalog().Cast<CV2VirtualCatalog>();
	if (type == CatalogType::TYPE_ENTRY) {
		catalog.ListTypes(context, *this, callback);
		return;
	}
	if (IsTableOrView(type)) {
		catalog.ListTables(context, *this, type, callback);
		return;
	}
	// As in DuckDB's own schemas, a function type lists its whole namespace, and the caller picks the entries
	auto kind = FunctionNamespace(type);
	if (kind != CatalogType::INVALID) {
		catalog.ListFunctions(context, *this, kind, callback);
		return;
	}
	if (type == CatalogType::SCHEMA_ENTRY && catalog.SupportsNestedSchemas()) {
		for (auto &schema : catalog.ListSchemas(context)) {
			if (schema.get().GetParentSchema().get() == this) {
				callback(schema.get());
			}
		}
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Creating and Dropping Entries
//----------------------------------------------------------------------------------------------------------------------
//! Backs the create info handle every create callback receives: what creating a schema, a table and a view have in
//! common.
class CV2VCatalogEntryCreateInfo {
public:
	CV2VCatalogEntryCreateInfo(CV2VCatalogTransaction &transaction, const Identifier &name, const CreateInfo &info)
	    : transaction(transaction), name(name), info(info) {
	}

	//! The statement as DuckDB's SQL, without the name of the database
	const string &GetSQL() {
		if (!sql) {
			auto copy = info.Copy();
			copy->StripCatalogQualification();
			sql = copy->ToString();
		}
		return *sql;
	}

	CV2VCatalogTransaction &transaction;
	const Identifier &name;

private:
	const CreateInfo &info;
	optional<string> sql;
};

static auto Convert(duckdb_v2_vcatalog_entry_create_info_handle info) -> CV2VCatalogEntryCreateInfo * {
	return reinterpret_cast<CV2VCatalogEntryCreateInfo *>(info);
}
static auto Convert(CV2VCatalogEntryCreateInfo *info) -> duckdb_v2_vcatalog_entry_create_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_entry_create_info_handle>(info);
}

//! Backs the schema create info handle.
class CV2VCatalogSchemaCreateInfo {
public:
	CV2VCatalogSchemaCreateInfo(CV2VirtualCatalog &catalog, optional_ptr<CV2VCatalogSchema> parent)
	    : catalog(catalog), parent(parent) {
	}

	CV2VirtualCatalog &catalog;
	optional_ptr<CV2VCatalogSchema> parent;
	optional_ptr<CV2VCatalogSchema> result;
};

static auto Convert(duckdb_v2_vcatalog_schema_create_info_handle info) -> CV2VCatalogSchemaCreateInfo * {
	return reinterpret_cast<CV2VCatalogSchemaCreateInfo *>(info);
}
static auto Convert(CV2VCatalogSchemaCreateInfo *info) -> duckdb_v2_vcatalog_schema_create_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_schema_create_info_handle>(info);
}

//! Backs the table create info handle.
//! The expression of a generated column, without the cast to its type that DuckDB adds when the type is declared
static string GeneratedSQL(const ColumnDefinition &column) {
	reference<const ParsedExpression> expression = column.GeneratedExpression();
	if (column.Type().id() != LogicalTypeId::ANY &&
	    expression.get().GetExpressionType() == ExpressionType::OPERATOR_CAST) {
		expression = expression.get().Cast<CastExpression>().Child();
	}
	return expression.get().ToString();
}

class CV2VCatalogTableCreateInfo {
public:
	CV2VCatalogTableCreateInfo(CV2VCatalogSchema &schema, const CreateTableInfo &info)
	    : schema(schema), columns(info.columns), not_null(columns.LogicalColumnCount(), false) {
		for (auto &column : columns.Logical()) {
			defaults.push_back(column.HasDefaultValue() ? column.DefaultValue().ToString() : string());
			generated.push_back(column.Generated() ? GeneratedSQL(column) : string());
		}
		for (auto &constraint : info.constraints) {
			switch (constraint->type) {
			case ConstraintType::NOT_NULL:
				not_null[constraint->Cast<NotNullConstraint>().index.index] = true;
				break;
			case ConstraintType::UNIQUE: {
				// Written with the names of its columns, whichever way the statement declared it
				auto &unique = constraint->Cast<UniqueConstraint>();
				vector<Identifier> names;
				for (auto &index : unique.GetLogicalIndexes(columns)) {
					names.push_back(columns.GetColumn(index).Name());
				}
				constraints.push_back(
				    UniqueConstraint(std::move(names), unique.IsPrimaryKey(), unique.check_mode).ToString());
				break;
			}
			default:
				constraints.push_back(constraint->ToString());
				break;
			}
		}
	}

	const ColumnDefinition &GetColumn(idx_t index) const {
		if (index >= columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		return columns.GetColumn(LogicalIndex(index));
	}

	CV2VCatalogSchema &schema;
	const ColumnList &columns;
	//! Whether a column is declared NOT NULL
	vector<bool> not_null;
	//! The default of a column as SQL, empty without one
	vector<string> defaults;
	//! The expression of a generated column as SQL, empty for other columns
	vector<string> generated;
	//! The other constraints of the table as SQL
	vector<string> constraints;
	optional_ptr<CatalogEntry> result;
};

static auto Convert(duckdb_v2_vcatalog_table_create_info_handle info) -> CV2VCatalogTableCreateInfo * {
	return reinterpret_cast<CV2VCatalogTableCreateInfo *>(info);
}
static auto Convert(CV2VCatalogTableCreateInfo *info) -> duckdb_v2_vcatalog_table_create_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_create_info_handle>(info);
}

//! Backs the view create info handle.
class CV2VCatalogViewCreateInfo {
public:
	CV2VCatalogViewCreateInfo(CV2VCatalogSchema &schema, const CreateViewInfo &info)
	    : schema(schema), query(info.query->ToString()), aliases(info.aliases) {
	}

	CV2VCatalogSchema &schema;
	const string query;
	const vector<Identifier> &aliases;
	optional_ptr<CatalogEntry> result;
};

static auto Convert(duckdb_v2_vcatalog_view_create_info_handle info) -> CV2VCatalogViewCreateInfo * {
	return reinterpret_cast<CV2VCatalogViewCreateInfo *>(info);
}
static auto Convert(CV2VCatalogViewCreateInfo *info) -> duckdb_v2_vcatalog_view_create_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_view_create_info_handle>(info);
}

//! Backs the drop info handle every drop callback receives: what dropping a schema, a table and a view have in common.
class CV2VCatalogEntryDropInfo {
public:
	CV2VCatalogEntryDropInfo(CV2VCatalogTransaction &transaction, bool cascade, CatalogType requested_type)
	    : transaction(transaction), cascade(cascade), requested_type(requested_type) {
	}

	CV2VCatalogTransaction &transaction;
	const bool cascade;
	//! The kind of entry the statement names
	const CatalogType requested_type;
};

static auto Convert(duckdb_v2_vcatalog_entry_drop_info_handle info) -> CV2VCatalogEntryDropInfo * {
	return reinterpret_cast<CV2VCatalogEntryDropInfo *>(info);
}
static auto Convert(CV2VCatalogEntryDropInfo *info) -> duckdb_v2_vcatalog_entry_drop_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_entry_drop_info_handle>(info);
}

//! Backs the macro create info handle: the definition of each overload, as SQL.
class CV2VCatalogMacroCreateInfo {
public:
	struct Parameter {
		string name;
		//! UNKNOWN for a parameter declared without a type
		LogicalType type;
		optional<string> default_sql;
	};
	struct Overload {
		string body;
		vector<Parameter> parameters;
	};

	CV2VCatalogMacroCreateInfo(CV2VCatalogSchema &schema, const CreateMacroInfo &info)
	    : schema(schema), kind(info.type) {
		for (auto &macro : info.macros) {
			Overload overload;
			if (macro->type == MacroType::SCALAR_MACRO) {
				overload.body = macro->Cast<ScalarMacroFunction>().expression->ToString();
			} else {
				overload.body = macro->Cast<TableMacroFunction>().query_node->ToString();
			}
			for (idx_t i = 0; i < macro->parameters.size(); i++) {
				Parameter parameter;
				auto &name = macro->parameters[i]->Cast<ColumnRefExpression>().GetColumnName();
				parameter.name = name.GetIdentifierName();
				parameter.type = i < macro->types.size() ? macro->types[i] : LogicalType::UNKNOWN;
				auto entry = macro->default_parameters.find(name);
				if (entry != macro->default_parameters.end()) {
					parameter.default_sql = entry->second->ToString();
				}
				overload.parameters.push_back(std::move(parameter));
			}
			overloads.push_back(std::move(overload));
		}
	}

	const Overload &GetOverload(idx_t index) const {
		if (index >= overloads.size()) {
			throw InvalidInputException("Overload index out of bounds.");
		}
		return overloads[index];
	}

	const Parameter &GetParameter(idx_t overload, idx_t index) const {
		auto &parameters = GetOverload(overload).parameters;
		if (index >= parameters.size()) {
			throw InvalidInputException("Parameter index out of bounds.");
		}
		return parameters[index];
	}

	CV2VCatalogSchema &schema;
	//! MACRO_ENTRY or TABLE_MACRO_ENTRY
	const CatalogType kind;
	vector<Overload> overloads;
	optional_ptr<CatalogEntry> result;
};

static auto Convert(duckdb_v2_vcatalog_macro_create_info_handle info) -> CV2VCatalogMacroCreateInfo * {
	return reinterpret_cast<CV2VCatalogMacroCreateInfo *>(info);
}
static auto Convert(CV2VCatalogMacroCreateInfo *info) -> duckdb_v2_vcatalog_macro_create_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_macro_create_info_handle>(info);
}

void CV2VirtualCatalog::DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade) {
	DropEntry(transaction, entry, cascade, entry.type);
}

void CV2VirtualCatalog::DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade,
                                  CatalogType requested_type) {
	CV2VCatalogEntryDropInfo info(GetTransaction(transaction), cascade, requested_type);
	auto check = [&](auto drop_cb, const char *what) {
		if (!drop_cb) {
			throw NotImplementedException("Dropping %s is not supported in %s databases", what, definition.name);
		}
	};
	auto &vcatalog_transaction = info.transaction;
	switch (entry.type) {
	case CatalogType::SCHEMA_ENTRY: {
		if (entry.internal) {
			// As DuckDB's own catalog refuses it, before the implementation is asked
			throw CatalogException("Cannot drop entry %s because it is an internal system entry", entry.name);
		}
		auto drop_cb = definition.schema_drop_cb;
		check(drop_cb, "schemas");
		InvokeCatalogCallback(transaction.GetContext(),
		                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			                      drop_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction),
			                              Convert(&entry.Cast<CV2VCatalogSchema>()), context, err);
		                      });
		break;
	}
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY: {
		auto is_table = IsTableEntry(entry);
		auto drop_cb = is_table ? definition.table_drop_cb : definition.view_drop_cb;
		check(drop_cb, is_table ? "tables" : "views");
		InvokeCatalogCallback(
		    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			    drop_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&entry), context, err);
		    });
		break;
	}
	case CatalogType::SCALAR_FUNCTION_ENTRY:
	case CatalogType::TABLE_FUNCTION_ENTRY:
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY: {
		auto drop_cb = definition.function_drop_cb;
		check(drop_cb, "functions");
		InvokeCatalogCallback(
		    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			    drop_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&entry), context, err);
		    });
		break;
	}
	case CatalogType::INDEX_ENTRY: {
		auto drop_cb = definition.index_drop_cb;
		check(drop_cb, "indexes");
		InvokeCatalogCallback(
		    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			    drop_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&entry), context, err);
		    });
		break;
	}
	case CatalogType::TYPE_ENTRY: {
		auto drop_cb = definition.type_drop_cb;
		check(drop_cb, "types");
		auto &schema = entry.ParentSchema().Cast<CV2VCatalogSchema>();
		auto &name = entry.name.GetIdentifierName();
		InvokeCatalogCallback(transaction.GetContext(),
		                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			                      drop_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction),
			                              Convert(&schema), name.c_str(), name.size(), context, err);
		                      });
		break;
	}
	default:
		throw InternalException("Unsupported entry type in CV2VirtualCatalog::DropEntry");
	}
}

bool CV2VirtualCatalog::ReplaceExisting(CatalogTransaction transaction, CatalogEntry &existing, CatalogType type,
                                        OnCreateConflict on_conflict) {
	switch (on_conflict) {
	case OnCreateConflict::IGNORE_ON_CONFLICT:
		return false;
	case OnCreateConflict::REPLACE_ON_CONFLICT:
		if (existing.type != type &&
		    !(definition.validates_drop_kinds && IsTableOrView(existing.type) && IsTableOrView(type))) {
			throw CatalogException("Existing object %s is of type %s, trying to replace with type %s", existing.name,
			                       CatalogTypeToString(existing.type), CatalogTypeToString(type));
		}
		DropEntry(transaction, existing, false, type);
		return true;
	default:
		throw CatalogException::EntryAlreadyExists(type, existing.name);
	}
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) {
	auto create_cb = definition.schema_create_cb;
	if (!create_cb) {
		throw NotImplementedException("Creating schemas is not supported in %s databases", definition.name);
	}
	optional_ptr<CV2VCatalogSchema> parent;
	if (info.IsNested()) {
		if (!SupportsNestedSchemas()) {
			throw NotImplementedException("Nested schemas are not supported in %s databases", definition.name);
		}
		vector<Identifier> path {Identifier(GetName())};
		for (auto &parent_name : info.ParentSchemas()) {
			path.push_back(parent_name);
		}
		EntryLookupInfo lookup(CatalogType::SCHEMA_ENTRY, QualifiedName::FromPath(std::move(path)));
		parent = &LookupSchema(transaction, lookup, OnEntryNotFound::THROW_EXCEPTION)->Cast<CV2VCatalogSchema>();
	}
	auto &name = info.SchemaName();
	auto existing = ResolveSchema(transaction, name.GetIdentifierName(), nullptr, parent);
	if (existing && !ReplaceExisting(transaction, *existing, CatalogType::SCHEMA_ENTRY, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name, info);
	CV2VCatalogSchemaCreateInfo schema_info(*this, parent);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&schema_info), Convert(this),
		                                Convert(&create_info.transaction), context, err);
	                      });
	if (!schema_info.result) {
		throw InvalidInputException("The schema create callback did not report the schema %s.", name);
	}
	if (schema_info.result->GetParentSchema().get() != parent.get()) {
		throw InvalidInputException("The schema create callback reported the schema %s with a different parent.", name);
	}
	return schema_info.result.get();
}

void CV2VirtualCatalog::DropSchema(ClientContext &context, DropInfo &info) {
	auto transaction = GetCatalogTransaction(context);
	EntryLookupInfo lookup(CatalogType::SCHEMA_ENTRY, info.GetQualifiedName());
	auto schema = LookupSchema(transaction, lookup, info.if_not_found);
	if (!schema) {
		return;
	}
	DropEntry(transaction, *schema, info.cascade);
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::CreateTable(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                          CreateTableInfo &info) {
	auto create_cb = definition.table_create_cb;
	if (!create_cb) {
		throw NotImplementedException("Creating tables is not supported in %s databases", definition.name);
	}
	auto &name = info.GetTableName();
	auto existing = ResolveTable(transaction, schema, name.GetIdentifierName());
	if (existing && !ReplaceExisting(transaction, *existing, CatalogType::TABLE_ENTRY, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name, info);
	CV2VCatalogTableCreateInfo table_info(schema, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&table_info), Convert(this),
		                                Convert(&create_info.transaction), Convert(&schema), context, err);
	                      });
	if (!table_info.result) {
		throw InvalidInputException("The table create callback did not report the table %s.", name);
	}
	return table_info.result.get();
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::CreateView(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                         CreateViewInfo &info) {
	auto create_cb = definition.view_create_cb;
	if (!create_cb) {
		throw NotImplementedException("Creating views is not supported in %s databases", definition.name);
	}
	if (info.security_type != ViewSecurityType::REGULAR_VIEW) {
		throw NotImplementedException("Creating secure views is not supported in %s databases", definition.name);
	}
	auto &name = info.GetViewName();
	auto existing = ResolveTable(transaction, schema, name.GetIdentifierName());
	if (existing && !ReplaceExisting(transaction, *existing, CatalogType::VIEW_ENTRY, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name, info);
	CV2VCatalogViewCreateInfo view_info(schema, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&view_info), Convert(this),
		                                Convert(&create_info.transaction), Convert(&schema), context, err);
	                      });
	if (!view_info.result) {
		throw InvalidInputException("The view create callback did not report the view %s.", name);
	}
	return view_info.result.get();
}

void CV2VirtualCatalog::DropTableOrView(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info) {
	auto transaction = GetCatalogTransaction(context);
	auto &name = info.GetQualifiedName().Name();
	auto entry = ResolveTable(transaction, schema, name.GetIdentifierName());
	if (!entry) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException::MissingEntry(info.type, name, string());
	}
	if (entry->type != info.type && !definition.validates_drop_kinds) {
		throw CatalogException("Existing object %s is of type %s, trying to drop type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(info.type));
	}
	DropEntry(transaction, *entry, info.cascade, info.type);
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::CreateMacro(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                          CreateMacroInfo &info) {
	auto create_cb = definition.macro_create_cb;
	if (!create_cb) {
		throw NotImplementedException("Creating macros is not supported in %s databases", definition.name);
	}
	auto &name = info.GetFunctionName();
	auto existing = ResolveFunction(transaction, schema, name.GetIdentifierName(), FunctionNamespace(info.type));
	if (existing && !ReplaceExisting(transaction, *existing, info.type, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name, info);
	CV2VCatalogMacroCreateInfo macro_info(schema, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&macro_info), Convert(this),
		                                Convert(&create_info.transaction), Convert(&schema), context, err);
	                      });
	if (!macro_info.result) {
		throw InvalidInputException("The macro create callback did not report the macro %s.", name);
	}
	return macro_info.result.get();
}

void CV2VirtualCatalog::DropFunction(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info) {
	auto transaction = GetCatalogTransaction(context);
	auto &name = info.GetQualifiedName().Name();
	auto entry = ResolveFunction(transaction, schema, name.GetIdentifierName(), FunctionNamespace(info.type));
	if (!entry) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException::MissingEntry(info.type, name, string());
	}
	if (entry->type != info.type) {
		throw CatalogException("Existing object %s is of type %s, trying to drop type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(info.type));
	}
	DropEntry(transaction, *entry, info.cascade);
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) {
	if (info.type != CatalogType::MACRO_ENTRY && info.type != CatalogType::TABLE_MACRO_ENTRY) {
		ThrowNotSupported("Creating functions");
	}
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateMacro(transaction, *this, info.Cast<CreateMacroInfo>());
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::CreateType(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                         CreateTypeInfo &info) {
	auto create_cb = definition.type_create_cb;
	if (!create_cb) {
		throw NotImplementedException("Creating types is not supported in %s databases", definition.name);
	}
	VerifyUserType(info.type);
	auto &name = info.GetTypeName();
	auto existing = ResolveType(transaction, schema, name.GetIdentifierName());
	if (existing && !ReplaceExisting(transaction, *existing, CatalogType::TYPE_ENTRY, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), ConvertBorrowed(info.type), Convert(this),
		                                Convert(&create_info.transaction), Convert(&schema), context, err);
	                      });
	return create_info.transaction.GetTypeEntry(*this, schema, name.GetIdentifierName(), info.type);
}

void CV2VirtualCatalog::DropType(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info) {
	auto transaction = GetCatalogTransaction(context);
	auto &name = info.GetQualifiedName().Name();
	auto entry = ResolveType(transaction, schema, name.GetIdentifierName());
	if (!entry) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException::MissingEntry(info.type, name, string());
	}
	DropEntry(transaction, *entry, info.cascade);
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateType(CatalogTransaction transaction, CreateTypeInfo &info) {
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateType(transaction, *this, info);
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) {
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateTable(transaction, *this, info.Base());
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateView(CatalogTransaction transaction, CreateViewInfo &info) {
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateView(transaction, *this, info);
}

void CV2VCatalogSchema::DropEntry(ClientContext &context, DropInfo &info) {
	if (info.type == CatalogType::TYPE_ENTRY) {
		ParentCatalog().Cast<CV2VirtualCatalog>().DropType(context, *this, info);
		return;
	}
	if (FunctionNamespace(info.type) != CatalogType::INVALID) {
		ParentCatalog().Cast<CV2VirtualCatalog>().DropFunction(context, *this, info);
		return;
	}
	if (info.type == CatalogType::INDEX_ENTRY) {
		ParentCatalog().Cast<CV2VirtualCatalog>().DropIndex(context, *this, info);
		return;
	}
	if (!IsTableOrView(info.type)) {
		ThrowNotSupported("Dropping entries other than tables, views, types, functions and macros");
	}
	ParentCatalog().Cast<CV2VirtualCatalog>().DropTableOrView(context, *this, info);
}

//----------------------------------------------------------------------------------------------------------------------
// Altering Tables
//----------------------------------------------------------------------------------------------------------------------
//! Backs the table alter info handle.
class CV2VCatalogAlterInfo {
public:
	explicit CV2VCatalogAlterInfo(AlterTableInfo &info) : info(info) {
		switch (info.alter_table_type) {
		case AlterTableType::RENAME_COLUMN:
			column_path.push_back(info.Cast<RenameColumnInfo>().old_name);
			break;
		case AlterTableType::REMOVE_COLUMN:
			column_path.push_back(info.Cast<RemoveColumnInfo>().removed_column);
			break;
		case AlterTableType::ADD_COLUMN: {
			auto &column = info.Cast<AddColumnInfo>().new_column;
			if (column.HasDefaultValue()) {
				default_sql = column.DefaultValue().ToString();
			}
			break;
		}
		case AlterTableType::ALTER_COLUMN_TYPE: {
			auto &change = info.Cast<ChangeColumnTypeInfo>();
			column_path = change.column_path;
			if (change.expression && !IsCastOfColumn(*change.expression, change.column_path, change.target_type)) {
				using_sql = change.expression->ToString();
			}
			break;
		}
		case AlterTableType::SET_DEFAULT: {
			auto &set_default = info.Cast<SetDefaultInfo>();
			column_path = set_default.column_path;
			if (set_default.expression) {
				default_sql = set_default.expression->ToString();
			}
			break;
		}
		case AlterTableType::SET_NOT_NULL:
			column_path = info.Cast<SetNotNullInfo>().column_path;
			break;
		case AlterTableType::DROP_NOT_NULL:
			column_path = info.Cast<DropNotNullInfo>().column_path;
			break;
		case AlterTableType::ADD_FIELD: {
			auto &add = info.Cast<AddFieldInfo>();
			column_path = add.column_path;
			if (add.new_field.HasDefaultValue()) {
				default_sql = add.new_field.DefaultValue().ToString();
			}
			break;
		}
		case AlterTableType::REMOVE_FIELD:
			column_path = info.Cast<RemoveFieldInfo>().column_path;
			break;
		case AlterTableType::RENAME_FIELD:
			column_path = info.Cast<RenameFieldInfo>().column_path;
			break;
		case AlterTableType::SET_PARTITIONED_BY:
			for (auto &key : info.Cast<SetPartitionedByInfo>().partition_keys) {
				keys.push_back(key->ToString());
			}
			break;
		case AlterTableType::SET_SORTED_BY:
			for (auto &order : info.Cast<SetSortedByInfo>().orders) {
				keys.push_back(order.ToString());
			}
			break;
		default:
			break;
		}
	}

	DUCKDB_V2_VCATALOG_TABLE_ALTERATION GetKind() const {
		switch (info.alter_table_type) {
		case AlterTableType::RENAME_TABLE:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_TABLE;
		case AlterTableType::RENAME_COLUMN:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_COLUMN;
		case AlterTableType::ADD_COLUMN:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_ADD_COLUMN;
		case AlterTableType::REMOVE_COLUMN:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_DROP_COLUMN;
		case AlterTableType::ALTER_COLUMN_TYPE:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_COLUMN_TYPE;
		case AlterTableType::SET_DEFAULT:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_COLUMN_DEFAULT;
		case AlterTableType::SET_NOT_NULL:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_COLUMN_NOT_NULL;
		case AlterTableType::DROP_NOT_NULL:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_DROP_COLUMN_NOT_NULL;
		case AlterTableType::ADD_FIELD:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_ADD_FIELD;
		case AlterTableType::REMOVE_FIELD:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_DROP_FIELD;
		case AlterTableType::RENAME_FIELD:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_FIELD;
		case AlterTableType::SET_PARTITIONED_BY:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_PARTITIONED_BY;
		case AlterTableType::SET_SORTED_BY:
			return DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_SORTED_BY;
		default:
			throw InternalException("Unsupported alteration of a vcatalog table");
		}
	}

	const vector<Identifier> &GetColumnPath() const {
		if (column_path.empty()) {
			throw InvalidInputException("The alteration has no existing column.");
		}
		return column_path;
	}

	const string &GetColumnName() const {
		return GetColumnPath()[0].GetIdentifierName();
	}

	const string &GetNewName() const {
		switch (info.alter_table_type) {
		case AlterTableType::RENAME_TABLE:
			return info.Cast<RenameTableInfo>().new_table_name.GetIdentifierName();
		case AlterTableType::RENAME_COLUMN:
			return info.Cast<RenameColumnInfo>().new_name.GetIdentifierName();
		case AlterTableType::ADD_COLUMN:
			return info.Cast<AddColumnInfo>().new_column.Name().GetIdentifierName();
		case AlterTableType::ADD_FIELD:
			return info.Cast<AddFieldInfo>().new_field.Name().GetIdentifierName();
		case AlterTableType::RENAME_FIELD:
			return info.Cast<RenameFieldInfo>().new_name.GetIdentifierName();
		default:
			throw InvalidInputException("The alteration has no new name.");
		}
	}

	const LogicalType &GetColumnType() const {
		switch (info.alter_table_type) {
		case AlterTableType::ADD_COLUMN:
			return info.Cast<AddColumnInfo>().new_column.Type();
		case AlterTableType::ADD_FIELD:
			return info.Cast<AddFieldInfo>().new_field.Type();
		case AlterTableType::ALTER_COLUMN_TYPE:
			return info.Cast<ChangeColumnTypeInfo>().target_type;
		default:
			throw InvalidInputException("The alteration has no column type.");
		}
	}

	//! The default of an added column or field, or the new default of a column; null without one
	optional_ptr<const string> GetColumnDefault() const {
		switch (info.alter_table_type) {
		case AlterTableType::ADD_COLUMN:
		case AlterTableType::ADD_FIELD:
		case AlterTableType::SET_DEFAULT:
			break;
		default:
			throw InvalidInputException("The alteration has no column default.");
		}
		return default_sql.empty() ? nullptr : &default_sql;
	}

	//! The USING expression of a type change, null when the values are the column cast to the new type
	optional_ptr<const string> GetUsingExpression() const {
		if (info.alter_table_type != AlterTableType::ALTER_COLUMN_TYPE) {
			throw InvalidInputException("The alteration does not set the type of a column.");
		}
		return using_sql.empty() ? nullptr : &using_sql;
	}

	//! IF EXISTS of a drop, IF NOT EXISTS of an add
	bool GetIfExists() const {
		switch (info.alter_table_type) {
		case AlterTableType::ADD_COLUMN:
			return info.Cast<AddColumnInfo>().if_column_not_exists;
		case AlterTableType::REMOVE_COLUMN:
			return info.Cast<RemoveColumnInfo>().if_column_exists;
		case AlterTableType::ADD_FIELD:
			return info.Cast<AddFieldInfo>().if_field_not_exists;
		case AlterTableType::REMOVE_FIELD:
			return info.Cast<RemoveFieldInfo>().if_column_exists;
		default:
			throw InvalidInputException("The alteration has no IF EXISTS or IF NOT EXISTS clause.");
		}
	}

	const vector<string> &GetKeys() const {
		if (info.alter_table_type != AlterTableType::SET_PARTITIONED_BY &&
		    info.alter_table_type != AlterTableType::SET_SORTED_BY) {
			throw InvalidInputException("The alteration sets no partitioning or sort order.");
		}
		return keys;
	}

	AlterTableInfo &info;

private:
	//! Whether `expression` is the cast of the column to the new type the binder puts in place of a missing USING
	static bool IsCastOfColumn(const ParsedExpression &expression, const vector<Identifier> &path,
	                           const LogicalType &type) {
		CastExpression cast(type, make_uniq<ColumnRefExpression>(path));
		return expression.Equals(cast);
	}

	vector<Identifier> column_path;
	//! The default of the column or field as SQL, empty without one
	string default_sql;
	//! The USING expression as SQL, empty without one
	string using_sql;
	vector<string> keys;
};

static auto Convert(duckdb_v2_vcatalog_table_alter_info_handle info) -> CV2VCatalogAlterInfo * {
	return reinterpret_cast<CV2VCatalogAlterInfo *>(info);
}
static auto Convert(CV2VCatalogAlterInfo *info) -> duckdb_v2_vcatalog_table_alter_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_alter_info_handle>(info);
}

//! The children of a nested type, by the names a column path uses for them
static child_list_t<LogicalType> GetFieldsOf(const LogicalType &type) {
	child_list_t<LogicalType> result;
	switch (type.id()) {
	case LogicalTypeId::STRUCT:
		return StructType::GetChildTypes(type);
	case LogicalTypeId::LIST:
		result.emplace_back("element", ListType::GetChildType(type));
		break;
	case LogicalTypeId::ARRAY:
		result.emplace_back("element", ArrayType::GetChildType(type));
		break;
	case LogicalTypeId::MAP:
		result.emplace_back("key", MapType::KeyType(type));
		result.emplace_back("value", MapType::ValueType(type));
		break;
	default:
		break;
	}
	return result;
}

//! The type of the field at `path` of `table`, or nothing when the table has no such column or field
static optional<LogicalType> GetFieldType(CV2VCatalogTable &table, const vector<Identifier> &path) {
	if (path.empty() || !table.ColumnExists(path[0])) {
		return nullopt;
	}
	LogicalType type = table.GetColumn(path[0]).Type();
	for (idx_t depth = 1; depth < path.size(); depth++) {
		bool found = false;
		for (auto &field : GetFieldsOf(type)) {
			if (field.first == path[depth]) {
				type = field.second;
				found = true;
				break;
			}
		}
		if (!found) {
			return nullopt;
		}
	}
	return type;
}

static string PathToString(const vector<Identifier> &path) {
	vector<string> names;
	for (auto &name : path) {
		names.push_back(name.GetIdentifierName());
	}
	return StringUtil::Join(names, ".");
}

void CV2VirtualCatalog::AlterTable(CatalogTransaction transaction, CV2VCatalogSchema &schema, AlterTableInfo &info) {
	switch (info.alter_table_type) {
	case AlterTableType::RENAME_TABLE:
	case AlterTableType::RENAME_COLUMN:
	case AlterTableType::ADD_COLUMN:
	case AlterTableType::REMOVE_COLUMN:
	case AlterTableType::ALTER_COLUMN_TYPE:
	case AlterTableType::SET_DEFAULT:
	case AlterTableType::SET_NOT_NULL:
	case AlterTableType::DROP_NOT_NULL:
	case AlterTableType::ADD_FIELD:
	case AlterTableType::REMOVE_FIELD:
	case AlterTableType::RENAME_FIELD:
	case AlterTableType::SET_PARTITIONED_BY:
	case AlterTableType::SET_SORTED_BY:
		break;
	default:
		throw NotImplementedException("This ALTER TABLE is not supported in %s databases", definition.name);
	}
	auto alter_cb = definition.table_alter_cb;
	if (!alter_cb) {
		throw NotImplementedException("Altering tables is not supported in %s databases", definition.name);
	}
	auto &name = info.GetQualifiedName().Name();
	auto entry = ResolveTable(transaction, schema, name.GetIdentifierName());
	if (!entry) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, name, string());
	}
	if (!IsTableEntry(*entry)) {
		throw CatalogException("Existing object %s is of type %s, trying to alter type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(CatalogType::TABLE_ENTRY));
	}
	auto &table = entry->Cast<CV2VCatalogTable>();
	auto require_column = [&](const vector<Identifier> &path) {
		if (path.empty() || !table.ColumnExists(path[0])) {
			throw BinderException("Table %s does not have a column with name %s", table.name,
			                      path.empty() ? string() : path[0].GetIdentifierName());
		}
		if (!GetFieldType(table, path)) {
			throw BinderException("Column %s does not have a field %s", path[0], PathToString(path));
		}
	};
	// IF EXISTS and IF NOT EXISTS of a column or a field are resolved against the columns of the table, unless the
	// callbacks validate alterations
	const bool validate = !definition.validates_alterations;
	switch (info.alter_table_type) {
	case AlterTableType::RENAME_TABLE: {
		if (!validate) {
			break;
		}
		auto &rename = info.Cast<RenameTableInfo>();
		auto existing = ResolveTable(transaction, schema, rename.new_table_name.GetIdentifierName());
		// a rename that only changes the case of the name finds the table itself
		if (existing && existing.get() != entry.get() && existing->name != entry->name) {
			throw CatalogException("Could not rename %s to %s: another entry with this name already exists!", name,
			                       rename.new_table_name);
		}
		break;
	}
	case AlterTableType::RENAME_COLUMN: {
		if (!validate) {
			break;
		}
		auto &rename = info.Cast<RenameColumnInfo>();
		if (!table.ColumnExists(rename.old_name)) {
			throw BinderException("Table %s does not have a column with name %s", table.name, rename.old_name);
		}
		if (table.ColumnExists(rename.new_name)) {
			throw CatalogException("Column with name %s already exists!", rename.new_name);
		}
		break;
	}
	case AlterTableType::ADD_COLUMN: {
		auto &add = info.Cast<AddColumnInfo>();
		if (validate && table.ColumnExists(add.new_column.Name())) {
			if (add.if_column_not_exists) {
				return;
			}
			throw CatalogException("Column with name %s already exists!", add.new_column.Name());
		}
		if (add.new_column.Generated()) {
			throw NotImplementedException("Adding a generated column is not supported in %s databases",
			                              definition.name);
		}
		if (add.add_column_constraints.add_not_null || add.add_column_constraints.add_unique) {
			throw NotImplementedException("Adding a column with a constraint is not supported in %s databases",
			                              definition.name);
		}
		break;
	}
	case AlterTableType::REMOVE_COLUMN: {
		auto &remove = info.Cast<RemoveColumnInfo>();
		if (validate && !table.ColumnExists(remove.removed_column)) {
			if (remove.if_column_exists) {
				return;
			}
			throw CatalogException("Table does not have a column with name %s", remove.removed_column);
		}
		if (validate && table.GetColumns().LogicalColumnCount() == 1) {
			throw CatalogException("Cannot drop column: table only has one column remaining!");
		}
		break;
	}
	case AlterTableType::ALTER_COLUMN_TYPE: {
		auto &change = info.Cast<ChangeColumnTypeInfo>();
		if (validate) {
			require_column(change.column_path);
		}
		if (change.target_type.id() == LogicalTypeId::UNKNOWN) {
			throw NotImplementedException("Changing the type of a column without naming the type is not supported in "
			                              "%s databases",
			                              definition.name);
		}
		break;
	}
	case AlterTableType::SET_DEFAULT:
		if (validate) {
			require_column(info.Cast<SetDefaultInfo>().column_path);
		}
		break;
	case AlterTableType::SET_NOT_NULL:
		if (validate) {
			require_column(info.Cast<SetNotNullInfo>().column_path);
		}
		break;
	case AlterTableType::DROP_NOT_NULL:
		if (validate) {
			require_column(info.Cast<DropNotNullInfo>().column_path);
		}
		break;
	case AlterTableType::ADD_FIELD: {
		auto &add = info.Cast<AddFieldInfo>();
		if (!validate) {
			break;
		}
		require_column(add.column_path);
		auto parent = GetFieldType(table, add.column_path);
		if (parent->id() != LogicalTypeId::STRUCT) {
			throw BinderException("Column %s is not a struct - ALTER TABLE can only add fields to structs",
			                      PathToString(add.column_path));
		}
		auto field_path = add.column_path;
		field_path.push_back(add.new_field.Name());
		if (GetFieldType(table, field_path)) {
			if (add.if_field_not_exists) {
				return;
			}
			throw CatalogException("Duplicate field %s - field already exists in struct %s", add.new_field.Name(),
			                       PathToString(add.column_path));
		}
		break;
	}
	case AlterTableType::REMOVE_FIELD: {
		auto &remove = info.Cast<RemoveFieldInfo>();
		if (remove.column_path.size() < 2) {
			throw InternalException("Dropping a field needs the path of the field");
		}
		if (!validate) {
			break;
		}
		if (!GetFieldType(table, remove.column_path)) {
			if (remove.if_column_exists) {
				return;
			}
			require_column(remove.column_path);
		}
		auto parent_path = remove.column_path;
		parent_path.pop_back();
		auto parent = GetFieldType(table, parent_path);
		if (parent->id() != LogicalTypeId::STRUCT) {
			throw CatalogException("Cannot drop field %s from column %s - it's not a struct", remove.column_path.back(),
			                       remove.column_path.front());
		}
		if (StructType::GetChildCount(*parent) == 1) {
			throw CatalogException("Cannot drop field %s from column %s - it is the last field of the struct",
			                       remove.column_path.back().GetIdentifierName(),
			                       remove.column_path.front().GetIdentifierName());
		}
		break;
	}
	case AlterTableType::RENAME_FIELD: {
		auto &rename = info.Cast<RenameFieldInfo>();
		if (rename.column_path.size() < 2) {
			throw InternalException("Renaming a field needs the path of the field");
		}
		if (!validate) {
			break;
		}
		require_column(rename.column_path);
		auto parent_path = rename.column_path;
		parent_path.pop_back();
		if (GetFieldType(table, parent_path)->id() != LogicalTypeId::STRUCT) {
			throw BinderException("Column %s is not a struct - ALTER TABLE can only rename fields of structs",
			                      PathToString(parent_path));
		}
		auto new_path = parent_path;
		new_path.push_back(rename.new_name);
		if (GetFieldType(table, new_path)) {
			throw CatalogException("Duplicate field %s - field already exists in struct %s", rename.new_name,
			                       PathToString(parent_path));
		}
		break;
	}
	default:
		break;
	}
	CV2VCatalogAlterInfo alter_info(info);
	auto &vcatalog_transaction = GetTransaction(transaction);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      alter_cb(Convert(&alter_info), Convert(this), Convert(&vcatalog_transaction),
		                               Convert(entry.get()), context, err);
	                      });
}

//! Backs the comment info handle.
class CV2VCatalogCommentInfo {
public:
	//! The column commented on, empty for the entry itself
	string column_name;
	bool on_column = false;
	string text;
	bool has_text = false;
};

static auto Convert(duckdb_v2_vcatalog_comment_info_handle info) -> CV2VCatalogCommentInfo * {
	return reinterpret_cast<CV2VCatalogCommentInfo *>(info);
}
static auto Convert(CV2VCatalogCommentInfo *info) -> duckdb_v2_vcatalog_comment_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_comment_info_handle>(info);
}

void CV2VirtualCatalog::SetComment(CatalogTransaction transaction, CV2VCatalogSchema &schema, AlterInfo &info) {
	auto comment_cb = definition.comment_cb;
	if (!comment_cb) {
		throw NotImplementedException("Setting comments is not supported in %s databases", definition.name);
	}
	auto on_column = info.type == AlterType::SET_COLUMN_COMMENT;
	auto expected_type = on_column ? info.Cast<SetColumnCommentInfo>().catalog_entry_type
	                               : info.Cast<SetCommentInfo>().entry_catalog_type;
	auto &comment_value =
	    on_column ? info.Cast<SetColumnCommentInfo>().comment_value : info.Cast<SetCommentInfo>().comment_value;
	auto &name = info.GetQualifiedName().Name();
	auto entry = ResolveTable(transaction, schema, name.GetIdentifierName());
	if (!entry) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException::MissingEntry(expected_type, name, string());
	}
	if (expected_type != CatalogType::TABLE_ENTRY && expected_type != CatalogType::VIEW_ENTRY) {
		throw NotImplementedException("Setting comments on entries other than tables and views is not supported in %s "
		                              "databases",
		                              definition.name);
	}
	if (entry->type != expected_type) {
		throw CatalogException("Existing object %s is of type %s, trying to comment on type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(expected_type));
	}
	CV2VCatalogCommentInfo comment_info;
	if (on_column) {
		auto &column = info.Cast<SetColumnCommentInfo>().column_name;
		comment_info.on_column = true;
		if (IsTableEntry(*entry)) {
			auto &table = entry->Cast<CV2VCatalogTable>();
			if (table.ColumnExists(column)) {
				comment_info.column_name = table.GetColumn(column).Name().GetIdentifierName();
			} else if (definition.validates_alterations) {
				// the comment callback refuses a column the table does not have
				comment_info.column_name = column.GetIdentifierName();
			} else {
				throw BinderException("Table %s does not have a column with name %s", table.name, column);
			}
		} else {
			// a column of a view is named by the name its query gives it, also when it has an alias
			comment_info.column_name = entry->Cast<CV2VCatalogView>().ResolveColumnName(column).GetIdentifierName();
		}
	}
	if (!comment_value.IsNull()) {
		comment_info.text = comment_value.ToString();
		comment_info.has_text = true;
	}
	auto &vcatalog_transaction = GetTransaction(transaction);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      comment_cb(Convert(&comment_info), Convert(this), Convert(&vcatalog_transaction),
		                                 Convert(entry.get()), context, err);
	                      });
}

void CV2VCatalogSchema::Alter(CatalogTransaction transaction, AlterInfo &info) {
	auto &catalog = ParentCatalog().Cast<CV2VirtualCatalog>();
	switch (info.type) {
	case AlterType::ALTER_TABLE:
		catalog.AlterTable(transaction, *this, info.Cast<AlterTableInfo>());
		break;
	case AlterType::SET_COMMENT:
	case AlterType::SET_COLUMN_COMMENT:
		catalog.SetComment(transaction, *this, info);
		break;
	default:
		ThrowNotSupported("Altering entries other than tables");
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Scanning Tables
//----------------------------------------------------------------------------------------------------------------------
//! Backs the table scan bind info handle.
class CV2VCatalogTableScanBindInfo {
public:
	CV2VCatalogTableScanBindInfo(CV2VCatalogTransaction &transaction, CV2VCatalogTable &table)
	    : transaction(transaction), table(table) {
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogTable &table;
	CV2TableScanBindResult result;
};

static auto Convert(duckdb_v2_vcatalog_table_scan_bind_info_handle info) -> CV2VCatalogTableScanBindInfo * {
	return reinterpret_cast<CV2VCatalogTableScanBindInfo *>(info);
}
static auto Convert(CV2VCatalogTableScanBindInfo *info) -> duckdb_v2_vcatalog_table_scan_bind_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_scan_bind_info_handle>(info);
}

//! A scan of a table is bound through the table, which a serialized plan cannot reach: copying it fails, and e.g. CTE
//! inlining keeps the CTE materialized instead
static void CV2VCatalogScanSerialize(Serializer &, const optional_ptr<const FunctionData>, const BoundTableFunction &) {
	throw NotImplementedException("Scans of virtual catalog tables cannot be serialized");
}

static unique_ptr<FunctionData> CV2VCatalogScanDeserialize(Deserializer &, BoundTableFunction &) {
	throw NotImplementedException("Scans of virtual catalog tables cannot be deserialized");
}

TableFunction CV2VCatalogTable::GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) {
	if (!scan || !scan->function) {
		throw NotImplementedException("The table %s cannot be read: it has no scan.", name);
	}
	auto &database = ParentCatalog().Cast<CV2VirtualCatalog>();
	CV2VCatalogTableScanBindInfo info(Transaction::Get(context, database).Cast<CV2VCatalogTransaction>(), *this);
	// a scan function in reader mode is bound with the reader registered when the table is scanned
	info.result.reader = CV2LookupTableScanReader(context, *scan->function);
	if (scan->bind_cb) {
		auto bind_cb = scan->bind_cb;
		InvokeCatalogCallback(context,
		                      [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
			                      bind_cb(Convert(&info), Convert(&database), Convert(&info.transaction),
			                              Convert(static_cast<CatalogEntry *>(this)), callback_context, err);
		                      });
	}
	auto function = *scan->function;
	function.SetSerializeCallback(CV2VCatalogScanSerialize);
	function.SetDeserializeCallback(CV2VCatalogScanDeserialize);
	function.verify_serialization = false;
	bind_data = CV2BindTableScan(context, function, *this, std::move(info.result));
	return function;
}

TableStorageInfo CV2VCatalogTable::GetStorageInfo(ClientContext &context) {
	TableStorageInfo result;
	for (auto &constraint : GetConstraints()) {
		if (constraint->type != ConstraintType::UNIQUE) {
			continue;
		}
		auto &unique = constraint->Cast<UniqueConstraint>();
		IndexInfo index_info;
		index_info.is_unique = true;
		index_info.is_primary = unique.IsPrimaryKey();
		index_info.is_foreign = false;
		for (auto &index : unique.GetLogicalIndexes(columns)) {
			index_info.column_set.insert(columns.GetColumn(index).Physical().index);
		}
		result.index_info.push_back(std::move(index_info));
	}
	auto &database = ParentCatalog().Cast<CV2VirtualCatalog>();
	auto cardinality_cb = database.definition.table_cardinality_cb;
	if (!cardinality_cb) {
		return result;
	}
	auto &transaction = Transaction::Get(context, database).Cast<CV2VCatalogTransaction>();
	idx_t cardinality = 0;
	bool present = false;
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		cardinality_cb(Convert(&database), Convert(&transaction), Convert(static_cast<CatalogEntry *>(this)),
		               callback_context, &cardinality, &present, err);
	});
	if (present) {
		result.cardinality = cardinality;
	}
	return result;
}

class CV2VCatalogTransactionManager final : public TransactionManager {
public:
	CV2VCatalogTransactionManager(AttachedDatabase &db, CV2VirtualCatalog &catalog)
	    : TransactionManager(db), catalog(catalog) {
	}

	//! Runs under the lock of the client's MetaTransaction.
	Transaction &StartTransaction(Context &context, MetaTransaction &meta_transaction) override {
		auto transaction = make_uniq<CV2VCatalogTransaction>(*this, context);
		auto begin_cb = catalog.definition.begin_cb;
		if (begin_cb) {
			auto read_only = db.IsReadOnly() || meta_transaction.IsReadOnly();
			auto client = context.TryGetClientContext();
			// Without a connection nothing began the transaction explicitly
			auto auto_commit = !client || client->transaction.IsAutoCommit();
			CV2VCatalogBeginInfo info(*transaction, read_only, auto_commit,
			                          meta_transaction.GetCurrentTransactionStartTimestamp());
			unique_ptr<CV2CallbackContext> callback_context;
			if (client) {
				callback_context = make_uniq<CV2CallbackContext>(*client);
			}
			InvokeWithErrorSlot([&](duckdb_v2_error_info_handle *err) {
				begin_cb(Convert(&info), Convert(&catalog), Convert(callback_context.get()), err);
			});
		}
		auto &result = *transaction;
		lock_guard<mutex> guard(transaction_lock);
		transactions[result] = std::move(transaction);
		return result;
	}

	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override {
		auto &vcatalog_transaction = transaction.Cast<CV2VCatalogTransaction>();
		ErrorData error;
		auto commit_cb = catalog.definition.commit_cb;
		if (commit_cb) {
			try {
				InvokeCatalogCallback(
				    context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
					    commit_cb(Convert(&vcatalog_transaction), Convert(&catalog), callback_context, err);
				    });
			} catch (std::exception &ex) {
				error = ErrorData(ex);
			}
		}
		if (error.HasError()) {
			// DuckDB does not roll back a transaction whose commit failed; the commit error is the one reported
			TryRollback(context, vcatalog_transaction);
		}
		RemoveTransaction(transaction);
		return error;
	}

	void RollbackTransaction(ClientContext &context, Transaction &transaction) override {
		auto error = TryRollback(context, transaction.Cast<CV2VCatalogTransaction>());
		RemoveTransaction(transaction);
		if (error.HasError()) {
			error.Throw();
		}
	}

	//! Runs in no transaction of the database
	void Checkpoint(ClientContext &context, bool force) override {
		auto checkpoint_cb = catalog.definition.checkpoint_cb;
		if (!checkpoint_cb) {
			return;
		}
		InvokeCatalogCallback(context,
		                      [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
			                      checkpoint_cb(Convert(&catalog), force, callback_context, err);
		                      });
	}

private:
	ErrorData TryRollback(ClientContext &context, CV2VCatalogTransaction &transaction) {
		auto rollback_cb = catalog.definition.rollback_cb;
		if (!rollback_cb) {
			return ErrorData();
		}
		try {
			InvokeCatalogCallback(context,
			                      [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
				                      rollback_cb(Convert(&transaction), Convert(&catalog), callback_context, err);
			                      });
		} catch (std::exception &ex) {
			return ErrorData(ex);
		}
		return ErrorData();
	}

	//! Destroys the transaction, and with it its state, after releasing the lock: the state's destructor may block.
	void RemoveTransaction(Transaction &transaction) {
		unique_ptr<CV2VCatalogTransaction> removed;
		lock_guard<mutex> guard(transaction_lock);
		auto entry = transactions.find(transaction);
		if (entry == transactions.end()) {
			return;
		}
		removed = std::move(entry->second);
		transactions.erase(entry);
	}

private:
	CV2VirtualCatalog &catalog;
	mutex transaction_lock;
	reference_map_t<Transaction, unique_ptr<CV2VCatalogTransaction>> transactions;
};

//----------------------------------------------------------------------------------------------------------------------
// Modifying Rows
//----------------------------------------------------------------------------------------------------------------------
//! Backs the table modify begin info handle.
class CV2VCatalogModifyBeginInfo {
public:
	CV2VCatalogModifyBeginInfo(CV2VCatalogTable &table, DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind,
	                           vector<idx_t> columns_p, vector<idx_t> identity_p, vector<LogicalType> column_types_p,
	                           bool preserves_order, bool writes_files)
	    : table(table), kind(kind), columns(std::move(columns_p)), identity(std::move(identity_p)),
	      column_types(std::move(column_types_p)), preserves_order(preserves_order), writes_files(writes_files) {
		D_ASSERT(column_types.size() == columns.size() + identity.size());
	}

	//! The column at a position of the sink chunk, as the API numbers it
	idx_t GetColumnIndex(idx_t position) const {
		CheckPosition(position);
		if (writes_files) {
			throw InvalidInputException("The modification writes files: the sink receives the statistics of the files "
			                            "written, not columns of the table.");
		}
		return position < columns.size() ? columns[position] : identity[position - columns.size()];
	}

	void CheckPosition(idx_t position) const {
		if (position >= column_types.size()) {
			throw InvalidInputException("Column position out of bounds.");
		}
	}

	CV2VCatalogTable &table;
	const DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind;
	//! The columns of the table the modification writes, in the order the sink callback receives them
	const vector<idx_t> columns;
	//! The columns of the row identity the sink callback receives after them
	const vector<idx_t> identity;
	//! The types the sink callback receives the columns in
	vector<LogicalType> column_types;
	//! Whether the statement returns the rows the modification changes
	bool returning = false;
	//! Whether the modification preserves the order of its rows
	const bool preserves_order;
	//! The number of threads the modification asks for
	idx_t max_threads = 1;
	//! Whether the sink receives one row of statistics per file written instead of the rows
	const bool writes_files;
	unique_ptr<CV2UserData> state;
};

static auto Convert(duckdb_v2_vcatalog_table_modify_begin_info_handle info) -> CV2VCatalogModifyBeginInfo * {
	return reinterpret_cast<CV2VCatalogModifyBeginInfo *>(info);
}
static auto Convert(CV2VCatalogModifyBeginInfo *info) -> duckdb_v2_vcatalog_table_modify_begin_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_modify_begin_info_handle>(info);
}

//! Backs the table modify sink and finalize info handles.
class CV2VCatalogModifyInfo {
public:
	explicit CV2VCatalogModifyInfo(void *state, void *local_state = nullptr) : state(state), local_state(local_state) {
	}

	void *state;
	void *local_state;
	optional_ptr<DataChunk> chunk;
	//! The chunk the sink callback reports the changed rows in, for a statement with RETURNING
	optional_ptr<DataChunk> returning_chunk;
	//! The batch index of the rows and the lowest one not complete, in a modification that has batch indexes
	optional_idx batch_index;
	optional_idx min_batch_index;
	//! The tasks the sink callback added: the batch is not taken until they ran
	vector<unique_ptr<AsyncTask>> tasks;
	optional_idx row_count;
};

static auto Convert(duckdb_v2_vcatalog_table_modify_sink_info_handle info) -> CV2VCatalogModifyInfo * {
	return reinterpret_cast<CV2VCatalogModifyInfo *>(info);
}
static auto ConvertToSinkInfo(CV2VCatalogModifyInfo *info) -> duckdb_v2_vcatalog_table_modify_sink_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_modify_sink_info_handle>(info);
}
static auto Convert(duckdb_v2_vcatalog_table_modify_finalize_info_handle info) -> CV2VCatalogModifyInfo * {
	return reinterpret_cast<CV2VCatalogModifyInfo *>(info);
}
static auto ConvertToFinalizeInfo(CV2VCatalogModifyInfo *info) -> duckdb_v2_vcatalog_table_modify_finalize_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_modify_finalize_info_handle>(info);
}

//! Backs the table modify plan info handle: the write stage an insert declares.
class CV2VCatalogModifyPlanInfo {
public:
	CV2VCatalogModifyPlanInfo(ClientContext &context, optional_ptr<CV2VCatalogTableCreateInfo> create_info)
	    : context(context), create_info(create_info) {
	}

	void WriteFiles(const string &format, string path_p) {
		auto &system_catalog = Catalog::GetSystemCatalog(context);
		auto entry = system_catalog.GetEntry<CopyFunctionCatalogEntry>(
		    context, QualifiedName(system_catalog.GetName(), Identifier::DefaultSchema(), Identifier(format)),
		    OnEntryNotFound::RETURN_NULL);
		if (!entry) {
			throw MissingExtensionException("No copy function \"%s\" is registered. Try loading the extension that "
			                                "provides it",
			                                format);
		}
		if (!entry->function.copy_to_bind) {
			throw InvalidInputException("The copy function \"%s\" cannot write files", format);
		}
		function = entry;
		path = std::move(path_p);
	}

	void SetWriteOption(const string &name_p, Value value) {
		auto name = StringUtil::Lower(name_p);
		if (name == "return_files" || name == "return_stats" || name == "return_column_types" ||
		    name == "partition_path" || name == "format") {
			throw InvalidInputException("The write option %s is not supported for the files of a modification", name_p);
		}
		options[Identifier(name)].push_back(std::move(value));
	}

	void AddWriteColumn(string name, const string &sql) {
		auto expressions = Parser(context).ParseExpressionList(sql);
		if (expressions.size() != 1) {
			throw ParserException("A write column is computed by exactly one expression: %s", sql);
		}
		write_columns.emplace_back(Identifier(std::move(name)), std::move(expressions[0]));
	}

	void SetOrderBy(const string &sql) {
		order_by.clear();
		if (!sql.empty()) {
			order_by = Parser(context).ParseOrderList(sql);
		}
	}

	ClientContext &context;
	//! The table a CREATE TABLE AS creates
	optional_ptr<CV2VCatalogTableCreateInfo> create_info;
	//! The copy function the rows are written with; none without a write stage
	optional_ptr<CopyFunctionCatalogEntry> function;
	string path;
	identifier_map_t<vector<Value>> options;
	vector<pair<Identifier, unique_ptr<ParsedExpression>>> write_columns;
	vector<OrderByNode> order_by;
};

static auto Convert(duckdb_v2_vcatalog_table_modify_plan_info_handle info) -> CV2VCatalogModifyPlanInfo * {
	return reinterpret_cast<CV2VCatalogModifyPlanInfo *>(info);
}
static auto Convert(CV2VCatalogModifyPlanInfo *info) -> duckdb_v2_vcatalog_table_modify_plan_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_modify_plan_info_handle>(info);
}

//! Turns the column references of expressions bound against the generic binding `index` into references by position
static void ResolveInputReferences(TableIndex index, const vector<LogicalType> &types, unique_ptr<Expression> &expr) {
	if (expr->HasParameter()) {
		throw BinderException("The write stage of a modification cannot use parameters: %s", expr->ToString());
	}
	ColumnBindingResolver resolver(LogicalOperator::GenerateColumnBindings(index, types.size()), types);
	resolver.VisitExpression(&expr);
}

//! Plans the files an insert writes, below the modification: sorting the rows, computing the write columns, and the
//! copy with RETURN_STATS, which emits one row per file written
static PhysicalOperator &PlanWriteStage(ClientContext &context, PhysicalPlanGenerator &planner,
                                        CV2VCatalogModifyPlanInfo &info, const Identifier &table_name,
                                        const vector<Identifier> &input_names, PhysicalOperator &input) {
	D_ASSERT(info.function);
	auto &function = info.function->function;
	auto binder = Binder::CreateBinder(context);
	auto input_types = input.GetTypes();
	reference<PhysicalOperator> plan = input;
	if (!info.order_by.empty()) {
		vector<OrderByNode> orders;
		auto &config = DBConfig::GetConfig(context);
		for (auto &order : info.order_by) {
			auto type = config.ResolveOrder(context, order.type);
			orders.emplace_back(type, config.ResolveNullOrder(context, type, order.null_order),
			                    order.expression->Copy());
		}
		auto index = binder->GenerateTableIndex();
		auto bound_orders = BindOrderByNodes(*binder, index, table_name, input_names, input_types, orders);
		for (auto &order : bound_orders) {
			ResolveInputReferences(index, input_types, order.expression);
		}
		auto projections = PhysicalJoin::FillProjectionMap(plan.get(), {});
		auto &order = planner.Make<PhysicalOrder>(plan.get().GetTypes(), std::move(bound_orders),
		                                          std::move(projections), plan.get().estimated_cardinality);
		order.children.push_back(plan);
		plan = order;
	}
	auto names = input_names;
	auto types = input_types;
	if (!info.write_columns.empty()) {
		auto index = binder->GenerateTableIndex();
		auto column_binder = Binder::CreateBinder(context, binder.get());
		column_binder->bind_context.AddGenericBinding(index, table_name, input_names, input_types);
		RelationBinder expression_binder(*column_binder, context, "a write column");
		vector<unique_ptr<Expression>> expressions;
		names.clear();
		types.clear();
		for (auto &column : info.write_columns) {
			auto expr = expression_binder.Bind(*column.second);
			ResolveInputReferences(index, input_types, expr);
			names.push_back(column.first);
			types.push_back(expr->GetReturnType());
			expressions.push_back(std::move(expr));
		}
		auto &projection =
		    planner.Make<PhysicalProjection>(types, std::move(expressions), plan.get().estimated_cardinality);
		projection.children.push_back(plan);
		plan = projection;
	}

	// The copy is bound as COPY binds it, over a stand-in for the rows
	auto copy_info = make_uniq<CopyInfo>();
	copy_info->is_from = false;
	copy_info->format = info.function->name.GetIdentifierName();
	copy_info->file_path = info.path;
	copy_info->options = info.options;
	copy_info->options[Identifier("return_stats")] = {Value::BOOLEAN(true)};
	binder->CastCopyOptions(*copy_info, function);
	auto stand_in_index = binder->GenerateTableIndex();
	vector<unique_ptr<Expression>> stand_in_columns;
	for (auto &type : types) {
		stand_in_columns.push_back(make_uniq<BoundConstantExpression>(Value(type)));
	}
	auto stand_in = make_uniq<LogicalProjection>(stand_in_index, std::move(stand_in_columns));
	auto stand_in_ptr = stand_in.get();
	BoundStatement query;
	query.names = names;
	query.types = types;
	query.plan = std::move(stand_in);
	auto copy = binder->BindCopyToFile(function, std::move(copy_info), std::move(query), CopyToType::COPY_TO_FILE);
	if (copy->children[0].get() != stand_in_ptr) {
		// The copy function projects the rows, e.g. to cast the types it cannot write
		auto &projection = copy->children[0]->Cast<LogicalProjection>();
		vector<LogicalType> projected_types;
		for (auto &expr : projection.expressions) {
			ResolveInputReferences(stand_in_index, types, expr);
			projected_types.push_back(expr->GetReturnType());
		}
		auto &physical_projection = planner.Make<PhysicalProjection>(
		    std::move(projected_types), std::move(projection.expressions), plan.get().estimated_cardinality);
		physical_projection.children.push_back(plan);
		plan = physical_projection;
	}
	copy->children.clear();
	copy->SetEstimatedCardinality(plan.get().estimated_cardinality);
	copy->ResolveOperatorTypes();
	copy->file_path = FileSystem::GetFileSystem(context).ExpandPath(copy->file_path);
	auto &result = planner.CreatePlan(*copy, plan);
	if (!info.order_by.empty() && result.type == PhysicalOperatorType::COPY_TO_FILE) {
		// The rows arrive sorted: a partitioned or per-thread write would interleave them
		auto &physical_copy = result.Cast<PhysicalCopyToFile>();
		if (physical_copy.function.execution_mode) {
			physical_copy.parallel =
			    physical_copy.function.execution_mode(true, false) == CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
		}
	}
	return result;
}

//! Backs the table modify init local info handle.
class CV2VCatalogModifyInitLocalInfo {
public:
	explicit CV2VCatalogModifyInitLocalInfo(void *state) : state(state) {
	}

	void *state;
	unique_ptr<CV2UserData> local_state;
};

static auto Convert(duckdb_v2_vcatalog_table_modify_init_local_info_handle info) -> CV2VCatalogModifyInitLocalInfo * {
	return reinterpret_cast<CV2VCatalogModifyInitLocalInfo *>(info);
}
static auto Convert(CV2VCatalogModifyInitLocalInfo *info) -> duckdb_v2_vcatalog_table_modify_init_local_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_modify_init_local_info_handle>(info);
}

//! Backs the table modify combine info handle.
class CV2VCatalogModifyCombineInfo {
public:
	CV2VCatalogModifyCombineInfo(void *state, void *local_state) : state(state), local_state(local_state) {
	}

	void *state;
	void *local_state;
};

static auto Convert(duckdb_v2_vcatalog_table_modify_combine_info_handle info) -> CV2VCatalogModifyCombineInfo * {
	return reinterpret_cast<CV2VCatalogModifyCombineInfo *>(info);
}
static auto Convert(CV2VCatalogModifyCombineInfo *info) -> duckdb_v2_vcatalog_table_modify_combine_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_modify_combine_info_handle>(info);
}

//! A task the sink callback added: the batch is taken once it has run.
class CV2VCatalogModifyTask final : public AsyncTask {
public:
	CV2VCatalogModifyTask(duckdb_v2_vcatalog_table_modify_task_callback_fn task_cb, CV2UserData data)
	    : task_cb(task_cb), data(std::move(data)) {
	}

	void Execute() override {
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		task_cb(data.GetData(), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
	}

private:
	duckdb_v2_vcatalog_table_modify_task_callback_fn task_cb;
	CV2UserData data;
};

class PhysicalVCatalogModify;

class CV2VCatalogModifyGlobalState final : public GlobalSinkState {
public:
	CV2VCatalogModifyGlobalState(ClientContext &context, const PhysicalVCatalogModify &op) : context(context), op(op) {
	}

	//! Asked when the pipeline is scheduled, which begins the modification
	idx_t MaxThreads(idx_t source_max_threads) override;

	ClientContext &context;
	const PhysicalVCatalogModify &op;
	//! Held while the modification begins
	mutex begin_lock;
	//! Whether the modification began: the table of a CREATE TABLE AS created and the begin callback run
	bool begun = false;
	//! The table modified: the one created, for a CREATE TABLE AS, and none when it created nothing
	optional_ptr<CV2VCatalogTable> table;
	unique_ptr<CV2UserData> state;
	vector<LogicalType> sink_types;
	idx_t max_threads = 1;
	atomic<idx_t> row_count {0};
	optional_idx reported_row_count;
	//! The rows the sink callback reported, for a statement with RETURNING
	DataChunk returning_chunk;
	unique_ptr<ColumnDataCollection> returned;
};

class CV2VCatalogModifySourceState final : public GlobalSourceState {
public:
	ColumnDataScanState scan_state;
	bool initialized = false;
};

class CV2VCatalogModifyLocalState final : public LocalSinkState {
public:
	unique_ptr<CV2UserData> state;
	//! The batch in the types the sink callback receives
	DataChunk chunk;
};

//! Runs a modification of a table of a vcatalog through its begin, sink and finalize callbacks. A parallel sink when
//! the vcatalog has an init local callback; otherwise the callbacks of one modification never run concurrently.
class PhysicalVCatalogModify final : public PhysicalOperator {
public:
	PhysicalVCatalogModify(PhysicalPlan &physical_plan, vector<LogicalType> types, idx_t estimated_cardinality,
	                       CV2VirtualCatalog &catalog, DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      catalog(catalog), kind(kind), parallel(catalog.definition.modify_init_local_cb != nullptr) {
	}

	CV2VirtualCatalog &catalog;
	const DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind;
	//! Whether the threads of the modification sink concurrently
	const bool parallel;
	//! Whether the modification preserves the order of its rows, and whether they carry a batch index for it
	bool preserve_order = false;
	bool use_batch_index = false;
	//! The table modified; null for a CREATE TABLE AS, which creates it first
	optional_ptr<CV2VCatalogTable> table;
	//! The schema a CREATE TABLE AS creates its table in, and how
	mutable optional_ptr<CV2VCatalogSchema> create_schema;
	unique_ptr<BoundCreateTableInfo> create_info;
	//! The columns of the table written, and where the input holds their values
	vector<idx_t> columns;
	vector<idx_t> source_columns;
	//! Where the input holds the columns of the row identity, for an update or a delete
	vector<idx_t> identity_columns;
	//! Whether the operator returns the changed rows, in its types, rather than their count
	bool return_chunk = false;
	//! For each column the operator returns, its position in the chunk the sink callback reports the rows in
	vector<idx_t> returning_positions;
	//! Whether the input is the statistics of the files a write stage below wrote, one row per file
	bool writes_files = false;

public:
	//! Makes the copy of a write stage the input: the sink receives the statistics of the files it writes
	void AttachWriteStage(PhysicalOperator &copy) {
		writes_files = true;
		for (idx_t i = 0; i < copy.GetTypes().size(); i++) {
			columns.push_back(i);
			source_columns.push_back(i);
		}
		children.push_back(copy);
	}

	bool IsSink() const override {
		return true;
	}

	bool ParallelSink() const override {
		return parallel;
	}

	bool SinkOrderDependent() const override {
		return preserve_order;
	}

	OperatorPartitionInfo RequiredPartitionInfo() const override {
		if (HasBatchIndex()) {
			return OperatorPartitionInfo::BatchIndex();
		}
		return OperatorPartitionInfo::NoPartitionInfo();
	}

	//! Whether the batches of the modification carry a batch index
	bool HasBatchIndex() const {
		return parallel && preserve_order && use_batch_index;
	}

	//! The lowest batch index not complete yet. A thread's own minimum is that of its last batch change, and a batch
	//! sunk again after a task must see the threads that moved on since.
	static optional_idx CurrentMinBatchIndex(ExecutionContext &context, const CV2VCatalogModifyLocalState &lstate) {
		auto minimum = lstate.partition_info.min_batch_index;
		if (!minimum.IsValid() || !context.pipeline || context.pipeline->IsExternalInput()) {
			return minimum;
		}
		return MaxValue(minimum.GetIndex(), context.pipeline->GetMinimumBatchIndex());
	}

	bool IsSource() const override {
		return true;
	}

	string GetName() const override {
		auto &prefix = catalog.definition.operator_prefix;
		return prefix.empty() ? GetBaseName() : prefix + "_" + GetBaseName();
	}

	string GetBaseName() const {
		switch (kind) {
		case DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT:
			return create_info ? "CREATE_TABLE_AS" : "INSERT";
		case DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE:
			return "DELETE";
		default:
			return "UPDATE";
		}
	}

	InsertionOrderPreservingMap<string> ParamsToString() const override {
		InsertionOrderPreservingMap<string> result;
		result["Table"] =
		    table ? table->name.GetIdentifierName() : create_info->Base().GetTableName().GetIdentifierName();
		return result;
	}

	//! Begins nothing: sink states are made on any thread, concurrently with other pipelines of the statement, e.g. the
	//! other actions of a MERGE INTO. Scheduling the pipeline, its first thread or the Finalize begins the
	//! modification.
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		return make_uniq<CV2VCatalogModifyGlobalState>(context, *this);
	}

	//! Creates the table of a CREATE TABLE AS and runs the begin callback, once
	void Begin(CV2VCatalogModifyGlobalState &result) const {
		lock_guard<mutex> guard(result.begin_lock);
		if (result.begun) {
			return;
		}
		result.begun = true;
		auto &context = result.context;
		auto catalog_transaction = catalog.GetCatalogTransaction(context);
		auto modified = table;
		auto table_columns = columns;
		if (!modified) {
			auto created = create_schema->CreateTable(catalog_transaction, *create_info);
			if (!created) {
				// CREATE TABLE IF NOT EXISTS AS found the table: nothing is inserted
				return;
			}
			modified = created->Cast<CV2VCatalogTable>();
			if (!writes_files) {
				for (idx_t i = 0; i < modified->GetColumns().LogicalColumnCount(); i++) {
					table_columns.push_back(i);
				}
				if (table_columns.size() != source_columns.size()) {
					throw InvalidInputException("The table %s created for CREATE TABLE AS has %llu columns, but the "
					                            "query produces %llu.",
					                            modified->name, table_columns.size(), source_columns.size());
				}
			}
		}
		vector<LogicalType> column_types;
		if (writes_files) {
			column_types = children[0].get().GetTypes();
		} else {
			for (auto column : table_columns) {
				column_types.push_back(modified->GetColumn(LogicalIndex(column)).Type());
			}
		}
		vector<idx_t> identity;
		for (idx_t i = 0; i < identity_columns.size(); i++) {
			identity.push_back(modified->GetVirtualColumnIndex(modified->GetRowIdColumns()[i]));
			column_types.push_back(children[0].get().GetTypes()[identity_columns[i]]);
		}
		CV2VCatalogModifyBeginInfo info(*modified, kind, std::move(table_columns), std::move(identity),
		                                std::move(column_types), preserve_order, writes_files);
		info.returning = return_chunk;
		auto &transaction = catalog.GetTransaction(catalog_transaction);
		auto begin_cb = catalog.definition.modify_begin_cb;
		InvokeCatalogCallback(context,
		                      [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
			                      begin_cb(Convert(&info), Convert(&catalog), Convert(&transaction),
			                               Convert(static_cast<CatalogEntry *>(modified.get())), callback_context, err);
		                      });
		result.table = modified;
		result.state = std::move(info.state);
		result.sink_types = std::move(info.column_types);
		if (return_chunk) {
			vector<LogicalType> returning_types(types.size());
			for (idx_t i = 0; i < types.size(); i++) {
				returning_types[returning_positions[i]] = types[i];
			}
			result.returning_chunk.Initialize(Allocator::Get(context), returning_types);
			result.returned = make_uniq<ColumnDataCollection>(context, types);
		}
		// an ordered modification without batch indexes keeps its rows in order by running on one thread, and one that
		// returns rows reports them into the one chunk of the global state
		result.max_threads = (preserve_order && !HasBatchIndex()) || return_chunk ? 1 : info.max_threads;
	}

	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override {
		auto &gstate = sink_state->Cast<CV2VCatalogModifyGlobalState>();
		Begin(gstate);
		auto result = make_uniq<CV2VCatalogModifyLocalState>();
		if (!gstate.table) {
			return std::move(result);
		}
		result->chunk.Initialize(Allocator::Get(context.client), gstate.sink_types);
		auto init_local_cb = catalog.definition.modify_init_local_cb;
		if (parallel && init_local_cb) {
			CV2VCatalogModifyInitLocalInfo info(GetState(gstate.state));
			auto &transaction = catalog.GetTransaction(catalog.GetCatalogTransaction(context.client));
			InvokeCatalogCallback(
			    context.client, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
				    init_local_cb(Convert(&info), Convert(&catalog), Convert(&transaction),
				                  Convert(static_cast<CatalogEntry *>(gstate.table.get())), callback_context, err);
			    });
			result->state = std::move(info.local_state);
		}
		return std::move(result);
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &input_chunk, OperatorSinkInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2VCatalogModifyGlobalState>();
		auto &lstate = input.local_state.Cast<CV2VCatalogModifyLocalState>();
		auto count = input_chunk.size();
		if (count == 0 || !gstate.table) {
			return SinkResultType::NEED_MORE_INPUT;
		}
		auto &chunk = lstate.chunk;
		chunk.Reset();
		for (idx_t i = 0; i < chunk.ColumnCount(); i++) {
			auto source = i < source_columns.size() ? source_columns[i] : identity_columns[i - source_columns.size()];
			auto &source_vector = input_chunk.data[source];
			if (source_vector.GetType() == gstate.sink_types[i]) {
				chunk.data[i].Reference(source_vector);
			} else {
				VectorOperations::Cast(context.client, source_vector, chunk.data[i], count);
			}
		}
		chunk.SetCardinalityUnsafe(count);
		auto &transaction = catalog.GetTransaction(catalog.GetCatalogTransaction(context.client));
		auto sink_cb = catalog.definition.modify_sink_cb;
		while (true) {
			CV2VCatalogModifyInfo info(GetState(gstate.state), GetState(lstate.state));
			info.chunk = chunk;
			if (return_chunk) {
				gstate.returning_chunk.Reset();
				info.returning_chunk = gstate.returning_chunk;
			}
			if (HasBatchIndex()) {
				info.batch_index = lstate.partition_info.batch_index;
				info.min_batch_index = CurrentMinBatchIndex(context, lstate);
			}
			InvokeCatalogCallback(
			    context.client, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
				    sink_cb(ConvertToSinkInfo(&info), Convert(&catalog), Convert(&transaction),
				            Convert(static_cast<CatalogEntry *>(gstate.table.get())), callback_context, err);
			    });
			if (info.tasks.empty()) {
				break;
			}
			// the batch is not taken: block until the tasks have run, after which it is sunk again
			AsyncResult blocked(std::move(info.tasks));
			if (input.interrupt_state.CanCallback() && context.pipeline) {
				annotated_lock_guard<annotated_mutex> guard(gstate.lock);
				if (gstate.CanBlock()) {
					blocked.ScheduleTasks(input.interrupt_state, context.pipeline->executor);
					return SinkResultType::BLOCKED;
				}
			}
			blocked.ExecuteTasksSynchronously();
			context.client.FastInterruptCheck();
		}
		if (return_chunk) {
			AppendReturnedRows(gstate, count);
		}
		if (writes_files) {
			// Each row is a file written: the statement reports the rows the files hold
			for (auto entry : input_chunk.data[1].Values<uint64_t>()) {
				if (entry.IsValid()) {
					gstate.row_count += entry.GetValue();
				}
			}
		} else {
			gstate.row_count += count;
		}
		return SinkResultType::NEED_MORE_INPUT;
	}

	SinkCombineResultType Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2VCatalogModifyGlobalState>();
		auto &lstate = input.local_state.Cast<CV2VCatalogModifyLocalState>();
		auto combine_cb = catalog.definition.modify_combine_cb;
		if (parallel && combine_cb && gstate.table) {
			CV2VCatalogModifyCombineInfo info(GetState(gstate.state), GetState(lstate.state));
			auto &transaction = catalog.GetTransaction(catalog.GetCatalogTransaction(context.client));
			InvokeCatalogCallback(
			    context.client, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
				    combine_cb(Convert(&info), Convert(&catalog), Convert(&transaction),
				               Convert(static_cast<CatalogEntry *>(gstate.table.get())), callback_context, err);
			    });
		}
		// the thread is done with its local state
		lstate.state.reset();
		return SinkCombineResultType::FINISHED;
	}

	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2VCatalogModifyGlobalState>();
		Begin(gstate);
		auto finalize_cb = catalog.definition.modify_finalize_cb;
		if (finalize_cb && gstate.table) {
			CV2VCatalogModifyInfo info(GetState(gstate.state));
			auto &transaction = catalog.GetTransaction(catalog.GetCatalogTransaction(context));
			InvokeCatalogCallback(
			    context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
				    finalize_cb(ConvertToFinalizeInfo(&info), Convert(&catalog), Convert(&transaction),
				                Convert(static_cast<CatalogEntry *>(gstate.table.get())), callback_context, err);
			    });
			gstate.reported_row_count = info.row_count;
		}
		return SinkFinalizeType::READY;
	}

	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override {
		return make_uniq<CV2VCatalogModifySourceState>();
	}

	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		auto &gstate = sink_state->Cast<CV2VCatalogModifyGlobalState>();
		if (return_chunk) {
			if (!gstate.returned) {
				return SourceResultType::FINISHED;
			}
			auto &state = input.global_state.Cast<CV2VCatalogModifySourceState>();
			if (!state.initialized) {
				gstate.returned->InitializeScan(state.scan_state);
				state.initialized = true;
			}
			gstate.returned->Scan(state.scan_state, chunk);
			return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
		}
		auto count =
		    gstate.reported_row_count.IsValid() ? gstate.reported_row_count.GetIndex() : gstate.row_count.load();
		chunk.data[0].Append(Value::BIGINT(NumericCast<int64_t>(count)));
		return SourceResultType::FINISHED;
	}

private:
	//! Keeps the rows the sink callback reported for a batch of `count` rows
	void AppendReturnedRows(CV2VCatalogModifyGlobalState &gstate, idx_t count) const {
		auto &returning = gstate.returning_chunk;
		auto row_count = returning.data[0].size();
		if (row_count > count) {
			throw InvalidInputException("The sink callback of a modification of %s reported %llu returned rows for a "
			                            "batch of %llu rows.",
			                            gstate.table->name, row_count, count);
		}
		if (row_count == 0) {
			return;
		}
		returning.SetChildCardinality(row_count);
		DataChunk output;
		output.InitializeEmpty(types);
		for (idx_t i = 0; i < types.size(); i++) {
			output.data[i].Reference(returning.data[returning_positions[i]]);
		}
		output.SetCardinalityUnsafe(row_count);
		gstate.returned->Append(output);
	}
};

idx_t CV2VCatalogModifyGlobalState::MaxThreads(idx_t source_max_threads) {
	op.Begin(*this);
	return MinValue<idx_t>(source_max_threads, max_threads);
}

void CV2VirtualCatalog::CheckModifiable(const char *statement) const {
	if (!definition.modify_begin_cb || !definition.modify_sink_cb) {
		throw NotImplementedException("%s is not supported in %s databases", statement, definition.name);
	}
}

unique_ptr<CV2VCatalogModifyPlanInfo>
CV2VirtualCatalog::PlanWriteFiles(ClientContext &context, CV2VCatalogSchema &schema,
                                  optional_ptr<CV2VCatalogTable> table,
                                  optional_ptr<CV2VCatalogTableCreateInfo> create_info) {
	auto plan_cb = definition.modify_plan_cb;
	if (!plan_cb) {
		return nullptr;
	}
	auto info = make_uniq<CV2VCatalogModifyPlanInfo>(context, create_info);
	auto &transaction = GetTransaction(GetCatalogTransaction(context));
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		plan_cb(Convert(info.get()), Convert(this), Convert(&transaction), Convert(&schema),
		        table ? Convert(static_cast<CatalogEntry *>(table.get())) : nullptr, callback_context, err);
	});
	if (!info->function) {
		return nullptr;
	}
	return info;
}

//! Throws unless an UPDATE or a DELETE can find the rows of `table` to change
static void CheckRowIdentity(const CV2VCatalogTable &table, const char *statement) {
	if (!table.HasRowIdentity()) {
		throw NotImplementedException("%s is not supported for the table %s, which has no row identity", statement,
		                              table.name);
	}
}

//! Makes the operator return the changed rows, the table's columns in order unless the caller reorders them
static void SetReturning(PhysicalVCatalogModify &op, bool return_chunk) {
	op.return_chunk = return_chunk;
	if (!return_chunk) {
		return;
	}
	op.returning_positions.clear();
	for (idx_t i = 0; i < op.table->GetColumns().PhysicalColumnCount(); i++) {
		op.returning_positions.push_back(i);
	}
}

//! Where the input of an UPDATE, a DELETE or an action of a MERGE INTO holds the row identity: the last columns
static vector<idx_t> TrailingColumns(const PhysicalOperator &plan, idx_t count) {
	auto column_count = plan.GetTypes().size();
	if (column_count < count) {
		throw InternalException("The input of a vcatalog modification lacks the row identity");
	}
	vector<idx_t> result;
	for (idx_t i = column_count - count; i < column_count; i++) {
		result.push_back(i);
	}
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner,
                                                LogicalInsert &op, optional_ptr<PhysicalOperator> plan) {
	CheckModifiable("INSERT");
	if (op.on_conflict_info.action_type != OnConflictAction::THROW) {
		throw NotImplementedException("ON CONFLICT is not yet supported for INSERT in %s databases", definition.name);
	}
	if (!plan) {
		throw InternalException("INSERT into a vcatalog table without a child plan");
	}
	auto &table = op.table.Cast<CV2VCatalogTable>();
	auto write_stage = PlanWriteFiles(context, table.schema.Cast<CV2VCatalogSchema>(), table, nullptr);
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = table;
	if (write_stage) {
		if (op.return_chunk) {
			throw NotImplementedException("RETURNING is not supported for an INSERT into %s, which writes files",
			                              table.name);
		}
		if (!op.storage_filled_columns.empty()) {
			throw NotImplementedException("An INSERT into %s, which writes files, must give every column", table.name);
		}
		vector<Identifier> names;
		for (auto &column : table.GetColumns().Physical()) {
			names.push_back(column.Name());
		}
		result.AttachWriteStage(PlanWriteStage(context, planner, *write_stage, table.name, names, *plan));
		return result;
	}
	SetReturning(result, op.return_chunk);
	auto &left_out = op.storage_filled_columns;
	for (auto &column : table.GetColumns().Physical()) {
		// A column the statement leaves out and the backing store fills in is not sent
		if (std::find(left_out.begin(), left_out.end(), column.Physical()) != left_out.end()) {
			continue;
		}
		result.columns.push_back(column.Logical().index);
		result.source_columns.push_back(column.Physical().index);
	}
	result.preserve_order = PhysicalPlanGenerator::PreserveInsertionOrder(context, *plan);
	result.use_batch_index = PhysicalPlanGenerator::UseBatchIndex(context, *plan);
	result.children.push_back(*plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner,
                                                       LogicalCreateTable &op, PhysicalOperator &plan) {
	CheckModifiable("CREATE TABLE AS");
	auto &schema = op.schema.Cast<CV2VCatalogSchema>();
	auto &create_table = op.info->Base();
	CV2VCatalogTableCreateInfo create_info(schema, create_table);
	auto write_stage = PlanWriteFiles(context, schema, nullptr, &create_info);
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT)
	                   .Cast<PhysicalVCatalogModify>();
	result.create_schema = schema;
	if (write_stage) {
		auto names = StringsToIdentifiers(create_table.columns.GetColumnNames());
		result.AttachWriteStage(
		    PlanWriteStage(context, planner, *write_stage, create_table.GetTableName(), names, plan));
		result.create_info = std::move(op.info);
		return result;
	}
	result.create_info = std::move(op.info);
	for (idx_t i = 0; i < plan.GetTypes().size(); i++) {
		result.source_columns.push_back(i);
	}
	result.preserve_order = PhysicalPlanGenerator::PreserveInsertionOrder(context, plan);
	result.use_batch_index = PhysicalPlanGenerator::UseBatchIndex(context, plan);
	result.children.push_back(plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner,
                                                LogicalDelete &op, PhysicalOperator &plan) {
	CheckModifiable("DELETE");
	auto &table = op.table.Cast<CV2VCatalogTable>();
	CheckRowIdentity(table, "DELETE");
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = table;
	SetReturning(result, op.return_chunk);
	if (op.return_chunk) {
		// The operator returns the virtual columns in the order of the table's map, the callback in API order
		auto column_count = table.GetColumns().PhysicalColumnCount();
		vector<column_t> order;
		for (auto &entry : table.GetVirtualColumns()) {
			order.push_back(table.GetVirtualColumnIndex(entry.first));
		}
		for (auto column : order) {
			idx_t rank = 0;
			for (auto other : order) {
				rank += other < column;
			}
			result.returning_positions.push_back(column_count + rank);
		}
	}
	if (op.expressions.size() != table.GetRowIdColumns().size()) {
		throw InternalException("DELETE from a vcatalog table does not reference its row identity");
	}
	for (auto &expr : op.expressions) {
		result.identity_columns.push_back(expr->Cast<BoundReferenceExpression>().Index());
	}
	result.children.push_back(plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner,
                                                LogicalUpdate &op, PhysicalOperator &plan) {
	CheckModifiable("UPDATE");
	auto &table = op.table.Cast<CV2VCatalogTable>();
	CheckRowIdentity(table, "UPDATE");
	if (op.capture_old_rows) {
		throw NotImplementedException("Triggers are not supported in %s databases", definition.name);
	}
	if (op.update_is_del_and_insert) {
		throw NotImplementedException("UPDATE as a delete and an insert is not supported in %s databases",
		                              definition.name);
	}
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_UPDATE)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = table;
	SetReturning(result, op.return_chunk);
	for (idx_t i = 0; i < op.expressions.size(); i++) {
		auto &expr = *op.expressions[i];
		// The binder projects every assigned value, defaults included
		if (expr.GetExpressionType() != ExpressionType::BOUND_REF) {
			throw InternalException("UPDATE of a vcatalog table assigns an expression that is not a reference");
		}
		result.columns.push_back(table.GetColumns().GetColumn(op.columns[i]).Logical().index);
		result.source_columns.push_back(expr.Cast<BoundReferenceExpression>().Index());
	}
	// The binder appends the row identity as the last columns, with the values the scan read
	result.identity_columns = TrailingColumns(plan, table.GetRowIdColumns().size());
	result.children.push_back(plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanMergeInto(ClientContext &context, PhysicalPlanGenerator &planner,
                                                   LogicalMergeInto &op, PhysicalOperator &plan) {
	CheckModifiable("MERGE INTO");
	// A MERGE INTO tells the rows that match by their row identity, also when it only inserts
	CheckRowIdentity(op.table.Cast<CV2VCatalogTable>(), "MERGE INTO");
	// Each action is planned as the INSERT, UPDATE or DELETE it is
	auto &result = Catalog::PlanMergeInto(context, planner, op, plan).Cast<PhysicalMergeInto>();
	// The actions are modifications of their own: they run one after the other, as the statement's other callbacks do
	result.serialize_actions = true;
	return result;
}

//----------------------------------------------------------------------------------------------------------------------
// Indexes
//----------------------------------------------------------------------------------------------------------------------
//! Adds the columns of `table` an index expression refers to, throwing for a column the table does not have
static void CollectIndexColumns(const ParsedExpression &expr, const TableCatalogEntry &table,
                                vector<column_t> &column_ids) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		auto &column_name = expr.Cast<ColumnRefExpression>().GetColumnName();
		if (!table.ColumnExists(column_name)) {
			throw BinderException("Table %s does not have a column with name %s", table.name, column_name);
		}
		auto oid = table.GetColumn(column_name).Oid();
		if (std::find(column_ids.begin(), column_ids.end(), oid) == column_ids.end()) {
			column_ids.push_back(oid);
		}
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectIndexColumns(child, table, column_ids); });
}

//! Builds an index of a table of a vcatalog schema from a CREATE INDEX statement.
class CV2VCatalogIndexBuilder {
public:
	CV2VCatalogIndexBuilder(CV2VCatalogTable &table_p, const string &sql) : table(table_p) {
		// A builder has no connection to parse for, so syntax added by extensions is not available
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT ||
		    parser.statements[0]->Cast<CreateStatement>().info->type != CatalogType::INDEX_ENTRY) {
			throw InvalidInputException("The SQL of an index must be a single CREATE INDEX statement.");
		}
		auto &statement = parser.statements[0]->Cast<CreateStatement>();
		info = unique_ptr_cast<CreateInfo, CreateIndexInfo>(std::move(statement.info));
		info->sql = sql;
		// Whatever the statement says, the index is one of this table
		info->SetQualification(Identifier(table.ParentCatalog().GetName()), table.ParentSchema().name);
		info->table = table.name;
		info->temporary = false;
		if (info->parsed_expressions.empty()) {
			for (auto &expr : info->expressions) {
				info->parsed_expressions.push_back(expr->Copy());
			}
		}
		for (auto &expr : info->parsed_expressions) {
			CollectIndexColumns(*expr, table, info->column_ids);
		}
	}

	//! Takes the index over from the builder, which is destroyed afterwards
	unique_ptr<CV2VCatalogIndex> Build() {
		return make_uniq<CV2VCatalogIndex>(table.ParentCatalog(), table.ParentSchema(), *info, std::move(state));
	}

public:
	shared_ptr<CV2UserData> state;

private:
	CV2VCatalogTable &table;
	unique_ptr<CreateIndexInfo> info;
};

static auto Convert(duckdb_v2_vcatalog_index_builder_handle builder) -> CV2VCatalogIndexBuilder * {
	return reinterpret_cast<CV2VCatalogIndexBuilder *>(builder);
}
static auto Convert(CV2VCatalogIndexBuilder *builder) -> duckdb_v2_vcatalog_index_builder_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_index_builder_handle>(builder);
}

//! Backs the index find info handle.
class CV2VCatalogIndexFindInfo {
public:
	CV2VCatalogIndexFindInfo(CV2VCatalogSchema &schema, const string &name) : schema(schema), name(name) {
	}

	CV2VCatalogSchema &schema;
	const string &name;
	optional_ptr<CV2VCatalogIndex> result;
};

static auto Convert(duckdb_v2_vcatalog_index_find_info_handle info) -> CV2VCatalogIndexFindInfo * {
	return reinterpret_cast<CV2VCatalogIndexFindInfo *>(info);
}
static auto Convert(CV2VCatalogIndexFindInfo *info) -> duckdb_v2_vcatalog_index_find_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_index_find_info_handle>(info);
}

//! Backs the index list info handle.
class CV2VCatalogIndexListInfo {
public:
	explicit CV2VCatalogIndexListInfo(CV2VCatalogSchema &schema) : schema(schema) {
	}

	void AddIndex(CV2VCatalogIndex &index) {
		if (added.insert(index).second) {
			indexes.push_back(index);
		}
	}

	CV2VCatalogSchema &schema;
	vector<reference<CV2VCatalogIndex>> indexes;

private:
	reference_set_t<CV2VCatalogIndex> added;
};

static auto Convert(duckdb_v2_vcatalog_index_list_info_handle info) -> CV2VCatalogIndexListInfo * {
	return reinterpret_cast<CV2VCatalogIndexListInfo *>(info);
}
static auto Convert(CV2VCatalogIndexListInfo *info) -> duckdb_v2_vcatalog_index_list_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_index_list_info_handle>(info);
}

//! Drops the qualification of the column references of an index expression
static void UnqualifyColumnReferences(ParsedExpression &expr) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		auto &names = expr.Cast<ColumnRefExpression>().ColumnNamesMutable();
		auto name = std::move(names.back());
		names.clear();
		names.push_back(std::move(name));
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, UnqualifyColumnReferences);
}

//! Backs the index create info handle.
class CV2VCatalogIndexCreateInfo {
public:
	CV2VCatalogIndexCreateInfo(CV2VCatalogTable &table, const CreateIndexInfo &info)
	    : table(table), unique(info.constraint_type == IndexConstraintType::UNIQUE) {
		auto &source = info.parsed_expressions.empty() ? info.expressions : info.parsed_expressions;
		for (auto &expr : source) {
			auto copy = expr->Copy();
			UnqualifyColumnReferences(*copy);
			expressions.push_back(copy->ToString());
		}
	}

	CV2VCatalogTable &table;
	const bool unique;
	vector<string> expressions;
	optional_ptr<CV2VCatalogIndex> result;
};

static auto Convert(duckdb_v2_vcatalog_index_create_info_handle info) -> CV2VCatalogIndexCreateInfo * {
	return reinterpret_cast<CV2VCatalogIndexCreateInfo *>(info);
}
static auto Convert(CV2VCatalogIndexCreateInfo *info) -> duckdb_v2_vcatalog_index_create_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_index_create_info_handle>(info);
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::ResolveIndex(CatalogTransaction transaction, CV2VCatalogSchema &schema,
                                                           const string &name) {
	auto find_cb = definition.index_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogIndexFindInfo info(schema, name);
	auto &vcatalog_transaction = GetTransaction(transaction);
	InvokeCatalogCallback(
	    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		    find_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&schema), context, err);
	    });
	return info.result.get();
}

void CV2VirtualCatalog::ListIndexes(ClientContext &context, CV2VCatalogSchema &schema,
                                    const std::function<void(CatalogEntry &)> &callback) {
	auto list_cb = definition.index_list_cb;
	if (!list_cb) {
		return;
	}
	CV2VCatalogIndexListInfo info(schema);
	auto &vcatalog_transaction = Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>();
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&schema), callback_context, err);
	});
	for (auto &index : info.indexes) {
		callback(index.get());
	}
}

optional_ptr<CatalogEntry> CV2VirtualCatalog::CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
                                                          CV2VCatalogTable &table) {
	auto create_cb = definition.index_create_cb;
	if (!create_cb) {
		throw NotImplementedException("Creating indexes is not supported in %s databases", definition.name);
	}
	auto &schema = table.ParentSchema().Cast<CV2VCatalogSchema>();
	auto &name = info.GetIndexName();
	auto existing = ResolveIndex(transaction, schema, name.GetIdentifierName());
	if (existing) {
		if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
			return nullptr;
		}
		throw CatalogException::EntryAlreadyExists(CatalogType::INDEX_ENTRY, name);
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name, info);
	CV2VCatalogIndexCreateInfo index_info(table, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&index_info), Convert(this),
		                                Convert(&create_info.transaction), Convert(&table), context, err);
	                      });
	return index_info.result.get();
}

void CV2VirtualCatalog::DropIndex(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info) {
	auto transaction = GetCatalogTransaction(context);
	auto &name = info.GetQualifiedName().Name();
	auto entry = ResolveIndex(transaction, schema, name.GetIdentifierName());
	if (!entry) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw CatalogException::MissingEntry(CatalogType::INDEX_ENTRY, name, string());
	}
	DropEntry(transaction, *entry, info.cascade);
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
                                                          TableCatalogEntry &table) {
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateIndex(transaction, info, table.Cast<CV2VCatalogTable>());
}

//! Creates an index of a vcatalog table through the index create callback: DuckDB builds nothing itself
class PhysicalVCatalogCreateIndex final : public PhysicalOperator {
public:
	PhysicalVCatalogCreateIndex(PhysicalPlan &physical_plan, unique_ptr<CreateIndexInfo> info_p,
	                            CV2VCatalogTable &table_p)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, {LogicalType::BIGINT}, 1),
	      info(std::move(info_p)), table(table_p) {
	}

	unique_ptr<CreateIndexInfo> info;
	CV2VCatalogTable &table;

public:
	bool IsSource() const override {
		return true;
	}

	string GetName() const override {
		return "CREATE_INDEX";
	}

	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		auto &catalog = table.ParentCatalog().Cast<CV2VirtualCatalog>();
		catalog.CreateIndex(catalog.GetCatalogTransaction(context.client), *info, table);
		return SourceResultType::FINISHED;
	}
};

class LogicalVCatalogCreateIndex final : public LogicalExtensionOperator {
public:
	LogicalVCatalogCreateIndex(unique_ptr<CreateIndexInfo> info_p, CV2VCatalogTable &table_p)
	    : info(std::move(info_p)), table(table_p) {
	}

	unique_ptr<CreateIndexInfo> info;
	CV2VCatalogTable &table;

public:
	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override {
		return planner.Make<PhysicalVCatalogCreateIndex>(std::move(info), table);
	}

	void Serialize(Serializer &serializer) const override {
		throw NotImplementedException("Cannot serialize the creation of an index of a vcatalog table");
	}

	string GetExtensionName() const override {
		return "vcatalog";
	}

protected:
	void ResolveTypes() override {
		types = {LogicalType::BIGINT};
	}
};

unique_ptr<LogicalOperator> CV2VirtualCatalog::BindCreateIndex(Binder &binder, CreateStatement &stmt,
                                                               TableCatalogEntry &table,
                                                               unique_ptr<LogicalOperator> plan) {
	if (!definition.index_create_cb) {
		throw NotImplementedException("Creating indexes is not supported in %s databases", definition.name);
	}
	auto info = unique_ptr_cast<CreateInfo, CreateIndexInfo>(std::move(stmt.info));
	vector<column_t> column_ids;
	for (auto &expr : info->parsed_expressions.empty() ? info->expressions : info->parsed_expressions) {
		CollectIndexColumns(*expr, table, column_ids);
	}
	return make_uniq<LogicalVCatalogCreateIndex>(std::move(info), table.Cast<CV2VCatalogTable>());
}

//----------------------------------------------------------------------------------------------------------------------
// Storage Extension
//----------------------------------------------------------------------------------------------------------------------
class CV2VCatalogStorageInfo final : public StorageExtensionInfo {
public:
	explicit CV2VCatalogStorageInfo(CV2VCatalogDefinition definition_p) : definition(std::move(definition_p)) {
	}

	const CV2VCatalogDefinition definition;
};

static unique_ptr<Catalog> AttachVCatalog(optional_ptr<StorageExtensionInfo> storage_info, ClientContext &context,
                                          AttachedDatabase &db, const string &name, AttachInfo &info,
                                          AttachOptions &options) {
	auto &definition = static_cast<CV2VCatalogStorageInfo &>(*storage_info).definition;
	// Created first, so the callback receives it; a failed ATTACH destroys it, and with it the catalog state
	auto catalog = make_uniq<CV2VirtualCatalog>(db, definition, info.path);
	CV2VCatalogAttachInfo attach_info(*catalog, name, info.path, options.access_mode == AccessMode::READ_ONLY,
	                                  options.options);
	CV2CallbackContext callback_context(context);
	InvokeWithErrorSlot([&](duckdb_v2_error_info_handle *err) {
		definition.attach_cb(Convert(&attach_info), Convert(catalog.get()), Convert(&callback_context), err);
	});
	attach_info.CheckOptionsRecognized();
	if (attach_info.set_read_only) {
		db.SetReadOnlyDatabase();
	}
	return std::move(catalog);
}

static unique_ptr<TransactionManager> CreateVCatalogTransactionManager(optional_ptr<StorageExtensionInfo> storage_info,
                                                                       AttachedDatabase &db, Catalog &catalog) {
	return make_uniq<CV2VCatalogTransactionManager>(db, catalog.Cast<CV2VirtualCatalog>());
}

//----------------------------------------------------------------------------------------------------------------------
// Builder
//----------------------------------------------------------------------------------------------------------------------
class CV2VCatalog {
public:
	explicit CV2VCatalog(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and registers the vcatalog on `target`, attributed to `extension_name` if set.
	void Register(DatabaseInstance &target, const string &extension_name = string()) {
		CheckRegistrationTarget(db, target, "vcatalog");
		if (definition.name.empty()) {
			throw InvalidInputException("A name must be set for the vcatalog.");
		}
		if (!definition.attach_cb) {
			throw InvalidInputException("An attach callback must be set for the vcatalog.");
		}
		// DuckDB's own storage is selected by this name, so a vcatalog registered under it could never be attached
		if (StringUtil::CIEquals(definition.name, "duckdb")) {
			throw InvalidInputException("\"%s\" is the name of DuckDB's own database type.", definition.name);
		}
		// ATTACH reads these names as the extension they alias, so a vcatalog registered under one is never used
		if (!StringUtil::CIEquals(ExtensionHelper::ApplyExtensionAlias(definition.name), definition.name)) {
			throw InvalidInputException("\"%s\" is an alias of the extension %s, so it cannot name a vcatalog.",
			                            definition.name, ExtensionHelper::ApplyExtensionAlias(definition.name));
		}
		auto &config = DBConfig::GetConfig(target);
		if (StorageExtension::Find(config, definition.name)) {
			throw InvalidInputException("A database type named \"%s\" is already registered.", definition.name);
		}
		auto extension = make_shared_ptr<StorageExtension>();
		extension->attach = AttachVCatalog;
		extension->create_transaction_manager = CreateVCatalogTransactionManager;
		extension->storage_info = make_shared_ptr<CV2VCatalogStorageInfo>(definition);
		config.GetCallbackManager().Register(definition.name, std::move(extension), extension_name);
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	CV2VCatalogDefinition definition;
};

static auto Convert(duckdb_v2_vcatalog_handle vcatalog) -> CV2VCatalog * {
	return reinterpret_cast<CV2VCatalog *>(vcatalog);
}
static auto Convert(CV2VCatalog *vcatalog) -> duckdb_v2_vcatalog_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_handle>(vcatalog);
}

static void SetState(unique_ptr<CV2UserData> &state, const duckdb_v2_opaque &data) {
	state = make_uniq<CV2UserData>(data.ptr, data.destroy, data.equals);
}

//----------------------------------------------------------------------------------------------------------------------
// Query Pushdown
//----------------------------------------------------------------------------------------------------------------------
//! Backs the query pushdown info handle.
class CV2VCatalogQueryPushdownInfo {
public:
	CV2VCatalogQueryPushdownInfo(DUCKDB_V2_VCATALOG_PUSHDOWN_KIND kind, string sql_p, optional_ptr<QueryNode> node,
	                             vector<Identifier> names_p, vector<LogicalType> types_p)
	    : kind(kind), sql(std::move(sql_p)), names(std::move(names_p)), types(std::move(types_p)), node(node) {
	}

	void RequireFunctionName(const char *function_name) const {
		if (!claimed) {
			throw InvalidInputException("%s requires duckdb_v2_vcatalog_query_pushdown_set_function_name to be called "
			                            "first.",
			                            function_name);
		}
	}

	idx_t CheckColumnIndex(idx_t index) const {
		if (index >= types.size()) {
			throw InvalidInputException("Column index %llu is out of range: the query has %llu columns.", index,
			                            types.size());
		}
		return index;
	}

	//! The query as the JSON json_serialize_sql produces, serialized on first use
	const string &GetJSON() {
		if (!node) {
			throw InvalidInputException("Only a query offered for pushdown has a JSON form; use "
			                            "duckdb_v2_vcatalog_query_pushdown_get_sql for a statement.");
		}
		if (!json) {
			auto doc = duckdb_yyjson::yyjson_mut_doc_new(nullptr);
			duckdb_yyjson::yyjson_mut_val *root;
			try {
				root = JsonSerializer::Serialize(*node, doc, true, true, false);
			} catch (...) {
				duckdb_yyjson::yyjson_mut_doc_free(doc);
				throw;
			}
			// frees the document
			json = JsonSerializer::WriteToString(doc, root);
		}
		return *json;
	}

public:
	const DUCKDB_V2_VCATALOG_PUSHDOWN_KIND kind;
	//! What is offered as DuckDB's SQL
	const string sql;
	//! The columns DuckDB would produce; empty when they are not known
	const vector<Identifier> names;
	const vector<LogicalType> types;

	bool claimed = false;
	QualifiedName function_name;
	vector<Value> arguments;
	vector<pair<Identifier, Value>> named_arguments;

private:
	optional_ptr<QueryNode> node;
	optional<string> json;
};

static auto Convert(duckdb_v2_vcatalog_query_pushdown_info_handle info) -> CV2VCatalogQueryPushdownInfo * {
	return reinterpret_cast<CV2VCatalogQueryPushdownInfo *>(info);
}
static auto Convert(CV2VCatalogQueryPushdownInfo *info) -> duckdb_v2_vcatalog_query_pushdown_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_query_pushdown_info_handle>(info);
}

//! The CTEs a table name can bind to
struct CV2CTEScope {
	//! CTEs a one-part name binds to
	identifier_set_t ctes;
	//! Recursive CTEs whose "recurring.<name>" table is visible
	identifier_set_t recurring;
};

using CV2BaseTableCallback = std::function<void(BaseTableRef &ref, const CV2CTEScope &cte_scope)>;

static void CV2WalkBaseTables(QueryNode &node, const CV2CTEScope &outer_scope, const CV2BaseTableCallback &callback);

static void CV2WalkBaseTables(ParsedExpression &expr, const CV2CTEScope &cte_scope,
                              const CV2BaseTableCallback &callback) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		CV2WalkBaseTables(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, cte_scope, callback);
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { CV2WalkBaseTables(child, cte_scope, callback); });
}

static void CV2WalkBaseTables(TableRef &ref, const CV2CTEScope &cte_scope, const CV2BaseTableCallback &callback) {
	auto walk_expr = [&](unique_ptr<ParsedExpression> &expr) {
		if (expr) {
			CV2WalkBaseTables(*expr, cte_scope, callback);
		}
	};
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE:
		callback(ref.Cast<BaseTableRef>(), cte_scope);
		break;
	case TableReferenceType::JOIN: {
		auto &join = ref.Cast<JoinRef>();
		CV2WalkBaseTables(*join.left, cte_scope, callback);
		CV2WalkBaseTables(*join.right, cte_scope, callback);
		if (join.condition) {
			CV2WalkBaseTables(*join.condition, cte_scope, callback);
		}
		break;
	}
	case TableReferenceType::SUBQUERY:
		CV2WalkBaseTables(*ref.Cast<SubqueryRef>().subquery->node, cte_scope, callback);
		break;
	case TableReferenceType::PIVOT: {
		auto &pivot = ref.Cast<PivotRef>();
		CV2WalkBaseTables(*pivot.source, cte_scope, callback);
		for (auto &expr : pivot.aggregates) {
			walk_expr(expr);
		}
		for (auto &column : pivot.pivots) {
			for (auto &expr : column.pivot_expressions) {
				walk_expr(expr);
			}
			for (auto &entry : column.entries) {
				walk_expr(entry.expr);
			}
			if (column.subquery) {
				CV2WalkBaseTables(*column.subquery, cte_scope, callback);
			}
		}
		break;
	}
	case TableReferenceType::MATCH_RECOGNIZE: {
		auto &match = ref.Cast<MatchRecognizeRef>();
		auto &config = *match.config;
		for (auto &expr : config.partition_expressions) {
			walk_expr(expr);
		}
		for (auto &expr : config.measures_expression_list) {
			walk_expr(expr);
		}
		for (auto &expr : config.defines_expression_list) {
			walk_expr(expr);
		}
		for (auto &order : config.order_by_expressions) {
			walk_expr(order.expression);
		}
		walk_expr(config.pattern);
		if (match.input) {
			CV2WalkBaseTables(*match.input, cte_scope, callback);
		}
		break;
	}
	case TableReferenceType::SHOW_REF: {
		auto &show = ref.Cast<ShowRef>();
		if (show.query) {
			CV2WalkBaseTables(*show.query, cte_scope, callback);
		}
		break;
	}
	default:
		// the iterator also reports the reference itself, which must not be walked again
		ParsedExpressionIterator::EnumerateTableRefChildren(ref, walk_expr, [](TableRef &) {});
		break;
	}
}

//! Calls the callback for every base table reference of the query, with the names of the CTEs visible where it is
static void CV2WalkBaseTables(QueryNode &node, const CV2CTEScope &outer_scope, const CV2BaseTableCallback &callback) {
	auto cte_scope = outer_scope;
	for (auto &cte : node.cte_map.map) {
		if (cte.second->query_node) {
			// a CTE sees the CTEs defined before it, but not itself unless it is recursive
			CV2WalkBaseTables(*cte.second->query_node, cte_scope, callback);
		}
		cte_scope.ctes.insert(cte.first);
	}
	auto walk_expr = [&](unique_ptr<ParsedExpression> &expr) {
		if (expr) {
			CV2WalkBaseTables(*expr, cte_scope, callback);
		}
	};
	switch (node.type) {
	case QueryNodeType::SELECT_NODE: {
		auto &select = node.Cast<SelectNode>();
		for (auto &expr : select.select_list) {
			walk_expr(expr);
		}
		if (select.from_table) {
			CV2WalkBaseTables(*select.from_table, cte_scope, callback);
		}
		walk_expr(select.where_clause);
		for (auto &expr : select.groups.group_expressions) {
			walk_expr(expr);
		}
		walk_expr(select.having);
		walk_expr(select.qualify);
		break;
	}
	case QueryNodeType::SET_OPERATION_NODE:
		for (auto &child : node.Cast<SetOperationNode>().children) {
			CV2WalkBaseTables(*child, cte_scope, callback);
		}
		break;
	case QueryNodeType::RECURSIVE_CTE_NODE: {
		auto &recursive = node.Cast<RecursiveCTENode>();
		CV2WalkBaseTables(*recursive.left, cte_scope, callback);
		// only the recursive term sees the CTE and its recurring table
		auto recursive_scope = cte_scope;
		recursive_scope.ctes.insert(recursive.ctename);
		recursive_scope.recurring.insert(recursive.ctename);
		CV2WalkBaseTables(*recursive.right, recursive_scope, callback);
		break;
	}
	default:
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, walk_expr, [&](TableRef &ref) { CV2WalkBaseTables(ref, cte_scope, callback); });
		return;
	}
	ParsedExpressionIterator::EnumerateQueryNodeModifiers(node, walk_expr);
}

//! Qualifies the base tables of a query with the catalog name the pushdown optimizer stripped from them
static void CV2QualifyTables(QueryNode &node, const Identifier &catalog_name) {
	CV2WalkBaseTables(node, CV2CTEScope(), [&](BaseTableRef &base, const CV2CTEScope &cte_scope) {
		auto &name = base.GetQualifiedName();
		if (name.Path().size() == 1 && cte_scope.ctes.count(name.Name()) > 0) {
			return;
		}
		if (name.Path().size() == 2 && name.Schema() == "recurring" && cte_scope.recurring.count(name.Name()) > 0) {
			return;
		}
		if (name.Path().size() > 2) {
			return;
		}
		vector<Identifier> schema_path;
		if (!name.Schema().empty()) {
			schema_path.push_back(name.Schema());
		}
		base.SetQualifiedName(QualifiedName::FromCatalogSchema(catalog_name, std::move(schema_path), name.Name()));
	});
}

static unique_ptr<TableRef> CV2ExecuteLocally(unique_ptr<QueryNode> node) {
	auto select = make_uniq<SelectStatement>();
	select->node = std::move(node);
	return make_uniq<SubqueryRef>(std::move(select));
}

//! The table function a claimed query is replaced by
static unique_ptr<TableFunctionRef> CV2PushdownFunction(CV2VCatalogQueryPushdownInfo &info) {
	vector<unique_ptr<ParsedExpression>> children;
	for (auto &argument : info.arguments) {
		children.push_back(ConstantExpression::FromValue(argument));
	}
	for (auto &named_argument : info.named_arguments) {
		auto child = ConstantExpression::FromValue(named_argument.second);
		child->SetAlias(named_argument.first);
		children.push_back(std::move(child));
	}
	auto function = make_uniq<TableFunctionRef>();
	function->function = make_uniq<FunctionExpression>(info.function_name, std::move(children));
	return function;
}

//! Offers what is pushed down to the callback. Returns whether it claimed it.
bool CV2VirtualCatalog::OfferPushdown(ClientContext &context, CV2VCatalogQueryPushdownInfo &info) {
	// the SQL of CONNECT can arrive outside a transaction
	optional_ptr<CV2VCatalogTransaction> transaction;
	if (context.transaction.HasActiveTransaction()) {
		transaction = &GetTransaction(GetCatalogTransaction(context));
	}
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		definition.query_pushdown_cb(Convert(&info), Convert(this), transaction ? Convert(transaction.get()) : nullptr,
		                             callback_context, err);
	});
	return info.claimed;
}

unique_ptr<TableRef> CV2VirtualCatalog::RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) {
	auto local_node = node->Copy();
	CV2QualifyTables(*local_node, GetName());
	const bool is_query = node->type == QueryNodeType::SELECT_NODE || node->type == QueryNodeType::SET_OPERATION_NODE ||
	                      node->type == QueryNodeType::RECURSIVE_CTE_NODE;
	BoundStatement bound;
	bool bound_ok = false;
	if (is_query) {
		try {
			auto bind_node = local_node->Copy();
			bound = Binder::CreateBinder(context)->Bind(*bind_node);
			bound_ok = true;
		} catch (std::exception &) {
			if (!statement_pushdown) {
				// DuckDB reports the error when it binds the query itself
				return CV2ExecuteLocally(std::move(local_node));
			}
			// the backing store speaks DuckDB's SQL: it may know what DuckDB cannot bind here
		}
	}
	if (!is_query && !statement_pushdown) {
		throw InternalException("A modification was offered for pushdown without statement pushdown");
	}
	CV2VCatalogQueryPushdownInfo info(DUCKDB_V2_VCATALOG_PUSHDOWN_KIND_QUERY, node->ToString(), node.get(),
	                                  bound_ok ? bound.names : vector<Identifier>(),
	                                  bound_ok ? bound.types : vector<LogicalType>());
	if (!OfferPushdown(context, info)) {
		if (!is_query) {
			// DuckDB binds the modification itself, through the modify callbacks
			return nullptr;
		}
		return CV2ExecuteLocally(std::move(local_node));
	}
	auto function = CV2PushdownFunction(info);
	if (info.types.empty()) {
		// the columns are not known: the function produces them as they are
		return std::move(function);
	}
	const Identifier relation("remote_query");
	function->alias = relation;
	// take the columns of the function in order, as the types and under the names of the query
	bool names_are_unique = true;
	case_insensitive_set_t seen_names;
	for (auto &name : info.names) {
		if (name.empty() || !seen_names.insert(name.GetIdentifierName()).second) {
			names_are_unique = false;
			break;
		}
	}
	auto select_node = make_uniq<SelectNode>();
	for (idx_t i = 0; i < info.types.size(); i++) {
		Identifier column_name = names_are_unique ? info.names[i] : Identifier("c" + to_string(i));
		function->column_name_alias.push_back(column_name);
		auto column = make_uniq<ColumnRefExpression>(column_name, relation);
		auto cast = make_uniq<CastExpression>(info.types[i], std::move(column));
		cast->SetAlias(info.names[i]);
		select_node->select_list.push_back(std::move(cast));
	}
	select_node->from_table = std::move(function);
	return CV2ExecuteLocally(std::move(select_node));
}

unique_ptr<TableRef> CV2VirtualCatalog::RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) {
	CV2VCatalogQueryPushdownInfo info(DUCKDB_V2_VCATALOG_PUSHDOWN_KIND_STATEMENT, statement->ToString(), nullptr, {},
	                                  {});
	if (!OfferPushdown(context, info)) {
		// DuckDB binds the statement itself, through the create, drop and alter callbacks
		return nullptr;
	}
	return std::move(CV2PushdownFunction(info));
}

unique_ptr<TableRef> CV2VirtualCatalog::RemoteExecute(ClientContext &context, const string &sql) {
	CV2VCatalogQueryPushdownInfo info(DUCKDB_V2_VCATALOG_PUSHDOWN_KIND_CONNECT, sql, nullptr, {}, {});
	if (!OfferPushdown(context, info)) {
		throw NotImplementedException("The %s database \"%s\" did not take the statement: %s", definition.name,
		                              GetName(), sql);
	}
	return std::move(CV2PushdownFunction(info));
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_vcatalog_create(duckdb_v2_factory_handle factory, duckdb_v2_vcatalog_handle *vcatalog,
                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(vcatalog);
	*vcatalog = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2VCatalog>(Convert(factory)->GetDatabase());
		*vcatalog = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_destroy(duckdb_v2_vcatalog_handle *vcatalog) {
	return WithErrorHandler(nullptr, [&]() {
		if (!vcatalog) {
			return;
		}
		if (*vcatalog) {
			delete Convert(*vcatalog);
			*vcatalog = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_name(duckdb_v2_vcatalog_handle vcatalog, const char *name, idx_t name_length,
                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(vcatalog)->definition.name = duckdb::string(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_user_data(duckdb_v2_vcatalog_handle vcatalog, duckdb_v2_opaque *data,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(vcatalog)->definition.user_data =
		    duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_attach_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                       duckdb_v2_vcatalog_attach_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.attach_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_cardinality_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                  duckdb_v2_vcatalog_table_cardinality_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_cardinality_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_transaction_begin_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                  duckdb_v2_vcatalog_transaction_begin_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.begin_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_transaction_commit_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                   duckdb_v2_vcatalog_transaction_commit_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.commit_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_transaction_rollback_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                     duckdb_v2_vcatalog_transaction_rollback_callback_fn callback,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.rollback_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_detach_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                       duckdb_v2_vcatalog_detach_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.detach_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_checkpoint_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_checkpoint_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.checkpoint_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_database_size_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                              duckdb_v2_vcatalog_database_size_callback_fn callback,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.database_size_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_size_set_bytes(duckdb_v2_vcatalog_database_size_info_handle info,
                                                           uint64_t bytes, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->bytes = bytes; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_nested_schemas(duckdb_v2_vcatalog_handle vcatalog, bool supported,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.nested_schemas = supported; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_time_travel(duckdb_v2_vcatalog_handle vcatalog, bool supported,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.time_travel = supported; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_at_clause_get_unit(duckdb_v2_vcatalog_at_clause_handle at_clause, const char **unit,
                                                      idx_t *unit_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(at_clause);
	DUCKDB_CHECK_ARG(unit);
	DUCKDB_CHECK_ARG(unit_length);
	return WithErrorHandler(err, [&]() {
		auto &unit_name = Convert(at_clause)->Unit().GetIdentifierName();
		*unit = unit_name.data();
		*unit_length = unit_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_at_clause_get_value(duckdb_v2_vcatalog_at_clause_handle at_clause,
                                                       duckdb_v2_value_handle *value,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(at_clause);
	DUCKDB_CHECK_ARG(value);
	*value = nullptr;
	return WithErrorHandler(err, [&]() { *value = Convert(new duckdb::Value(Convert(at_clause)->GetValue())); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_get_name(duckdb_v2_vcatalog_attach_info_handle info, const char **name,
                                                   idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &attach_name = Convert(info)->name;
		*name = attach_name.data();
		*name_length = attach_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_get_path(duckdb_v2_vcatalog_attach_info_handle info, const char **path,
                                                   idx_t *path_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(path);
	DUCKDB_CHECK_ARG(path_length);
	return WithErrorHandler(err, [&]() {
		auto &attach_path = Convert(info)->path;
		*path = attach_path.data();
		*path_length = attach_path.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_is_read_only(duckdb_v2_vcatalog_attach_info_handle info, bool *read_only,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(read_only);
	return WithErrorHandler(err, [&]() { *read_only = Convert(info)->read_only; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_get_option_count(duckdb_v2_vcatalog_attach_info_handle info, idx_t *count,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->GetOptionCount(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_get_option_name(duckdb_v2_vcatalog_attach_info_handle info, idx_t index,
                                                          const char **name, idx_t *name_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->GetOptionName(index)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_get_option(duckdb_v2_vcatalog_attach_info_handle info, const char *name,
                                                     idx_t name_length, duckdb_v2_value_handle *value, bool *present,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto option = Convert(info)->FindOption(duckdb::string(Convert(name, name_length)));
		*present = option != nullptr;
		if (option) {
			*value = Convert(new duckdb::Value(*option));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_set_catalog_state(duckdb_v2_vcatalog_attach_info_handle info,
                                                            duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		duckdb::unique_ptr<CV2UserData> state;
		SetState(state, *data);
		Convert(info)->catalog.SetCatalogState(std::move(state));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_set_default_schema(duckdb_v2_vcatalog_attach_info_handle info,
                                                             const char *name, idx_t name_length,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() {
		if (name_length == 0) {
			throw duckdb::InvalidInputException("The name of the default schema cannot be empty.");
		}
		Convert(info)->catalog.SetDefaultSchema(duckdb::Identifier(ConvertIdentifierName(name, name_length)));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_set_path(duckdb_v2_vcatalog_attach_info_handle info, const char *path,
                                                   idx_t path_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(path, path_length);
	return WithErrorHandler(err, [&]() { Convert(info)->catalog.SetReportedPath(duckdb::string(path, path_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_set_read_only(duckdb_v2_vcatalog_attach_info_handle info,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->set_read_only = true; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_transaction_begin_get_start_time(duckdb_v2_vcatalog_transaction_begin_info_handle info,
                                                    int64_t *micros, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(micros);
	return WithErrorHandler(err, [&]() { *micros = Convert(info)->start_time.value; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_transaction_begin_is_read_only(duckdb_v2_vcatalog_transaction_begin_info_handle info,
                                                                  bool *read_only, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(read_only);
	return WithErrorHandler(err, [&]() { *read_only = Convert(info)->read_only; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_transaction_begin_is_auto_commit(duckdb_v2_vcatalog_transaction_begin_info_handle info,
                                                    bool *auto_commit, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(auto_commit);
	return WithErrorHandler(err, [&]() { *auto_commit = Convert(info)->auto_commit; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_transaction_begin_set_transaction_state(duckdb_v2_vcatalog_transaction_begin_info_handle info,
                                                           duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { SetState(Convert(info)->transaction.transaction_state, *data); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_schema_find_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_schema_find_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.schema_find_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_schema_list_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_schema_list_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.schema_list_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_find(duckdb_v2_context_handle context, const char *vcatalog_name,
                                                 idx_t vcatalog_name_length, const char *database_name,
                                                 idx_t database_name_length,
                                                 duckdb_v2_vcatalog_database_handle *database,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_STR_ARG(vcatalog_name, vcatalog_name_length);
	DUCKDB_CHECK_STR_ARG(database_name, database_name_length);
	DUCKDB_CHECK_ARG(database);
	*database = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		auto extension = duckdb::StorageExtension::Find(duckdb::DBConfig::GetConfig(client),
		                                                duckdb::string(Convert(vcatalog_name, vcatalog_name_length)));
		if (!extension || extension->attach != AttachVCatalog) {
			return;
		}
		auto attached = duckdb::DatabaseManager::Get(client).GetDatabase(
		    client, duckdb::Identifier(ConvertIdentifierName(database_name, database_name_length)));
		if (!attached || attached->GetStorageExtension().get() != extension.get()) {
			return;
		}
		*database = Convert(&attached->GetCatalog().Cast<CV2VirtualCatalog>());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_transaction_modifies(duckdb_v2_vcatalog_database_handle database,
                                                                 duckdb_v2_context_handle context, bool *out_modifies,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(database);
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(out_modifies);
	*out_modifies = false;
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		auto &attached = Convert(database)->GetAttached();
		auto transaction = duckdb::MetaTransaction::Get(client).TryGetTransaction(attached);
		*out_modifies = transaction && !transaction->IsReadOnly();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_get_transaction_state(duckdb_v2_vcatalog_database_handle database,
                                                                  duckdb_v2_context_handle context, bool modifies,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(database);
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		auto &attached = Convert(database)->GetAttached();
		auto &meta_transaction = duckdb::MetaTransaction::Get(client);
		if (modifies) {
			if (attached.IsReadOnly()) {
				throw duckdb::InvalidInputException("Cannot write to the read-only database %s.", attached.GetName());
			}
			meta_transaction.ModifyDatabase(client, attached,
			                                duckdb::DatabaseModificationType::INSERT_DATA |
			                                    duckdb::DatabaseModificationType::UPDATE_DATA |
			                                    duckdb::DatabaseModificationType::DELETE_DATA);
		}
		auto &transaction = meta_transaction.GetTransaction(client, attached).Cast<CV2VCatalogTransaction>();
		*data = GetTransactionState(transaction);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_get_user_data(duckdb_v2_vcatalog_database_handle database, void **data,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(database);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(database)->definition.GetUserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_get_catalog_state(duckdb_v2_vcatalog_database_handle database, void **data,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(database);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(database)->GetCatalogState(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_builder_create(duckdb_v2_vcatalog_database_handle database, const char *name,
                                                         idx_t name_length,
                                                         duckdb_v2_vcatalog_schema_builder_handle *builder,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(database);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2VCatalogSchemaBuilder>(
		    *Convert(database), duckdb::Identifier(ConvertIdentifierName(name, name_length)));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_builder_destroy(duckdb_v2_vcatalog_schema_builder_handle *builder) {
	return WithErrorHandler(nullptr, [&]() {
		if (!builder) {
			return;
		}
		if (*builder) {
			delete Convert(*builder);
			*builder = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_builder_set_state(duckdb_v2_vcatalog_schema_builder_handle builder,
                                                            duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(builder)->state = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

void CV2VCatalogSchemaBuilder::SetParent(CV2VCatalogSchema &parent_p) {
	if (!catalog.SupportsNestedSchemas()) {
		throw duckdb::InvalidInputException("The schema %s cannot have a parent: %s databases have no nested schemas.",
		                                    name, catalog.GetCatalogType());
	}
	CheckSchemaOf(catalog, parent_p);
	parent = parent_p;
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_builder_set_parent(duckdb_v2_vcatalog_schema_builder_handle builder,
                                                             duckdb_v2_vcatalog_schema_handle parent,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(parent);
	return WithErrorHandler(err, [&]() { Convert(builder)->SetParent(*Convert(parent)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_builder_build(duckdb_v2_vcatalog_schema_builder_handle *builder,
                                                        duckdb_v2_vcatalog_schema_handle *schema,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(*builder);
	DUCKDB_CHECK_ARG(schema);
	*schema = nullptr;
	// Consumed whatever the outcome
	duckdb::unique_ptr<CV2VCatalogSchemaBuilder> owned(Convert(*builder));
	*builder = nullptr;
	return WithErrorHandler(err, [&]() { *schema = Convert(owned->Build().release()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_destroy(duckdb_v2_vcatalog_schema_handle *schema) {
	return WithErrorHandler(nullptr, [&]() {
		if (!schema) {
			return;
		}
		if (*schema) {
			delete Convert(*schema);
			*schema = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_get_name(duckdb_v2_vcatalog_schema_handle schema, const char **name,
                                                   idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &schema_name = Convert(schema)->name.GetIdentifierName();
		*name = schema_name.data();
		*name_length = schema_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_get_database(duckdb_v2_vcatalog_schema_handle schema,
                                                       duckdb_v2_vcatalog_database_handle *database,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_ARG(database);
	return WithErrorHandler(
	    err, [&]() { *database = Convert(&Convert(schema)->ParentCatalog().Cast<CV2VirtualCatalog>()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_get_state(duckdb_v2_vcatalog_schema_handle schema, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetState(Convert(schema)->state); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_transaction_get_state(duckdb_v2_vcatalog_transaction_handle transaction, void **data,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(transaction);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(*Convert(transaction)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_find_get_at_clause(duckdb_v2_vcatalog_schema_find_info_handle info,
                                                             duckdb_v2_vcatalog_at_clause_handle *at_clause,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(at_clause);
	*at_clause = nullptr;
	return WithErrorHandler(err, [&]() { *at_clause = Convert(Convert(info)->at_clause.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_find_get_parent(duckdb_v2_vcatalog_schema_find_info_handle info,
                                                          duckdb_v2_vcatalog_schema_handle *parent,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(parent);
	*parent = nullptr;
	return WithErrorHandler(err, [&]() { *parent = Convert(Convert(info)->parent.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_find_get_name(duckdb_v2_vcatalog_schema_find_info_handle info,
                                                        const char **name, idx_t *name_length,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &lookup_name = Convert(info)->name;
		*name = lookup_name.data();
		*name_length = lookup_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_find_set_schema(duckdb_v2_vcatalog_schema_find_info_handle info,
                                                          duckdb_v2_vcatalog_schema_handle schema,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		CheckSchemaOf(request.catalog, *Convert(schema));
		if (Convert(schema)->GetParentSchema().get() != request.parent.get()) {
			throw duckdb::InvalidInputException("The schema %s has another parent than the schema it was found in.",
			                                    Convert(schema)->name);
		}
		request.result = Convert(schema);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_list_add_schema(duckdb_v2_vcatalog_schema_list_info_handle info,
                                                          duckdb_v2_vcatalog_schema_handle schema,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		CheckSchemaOf(listing.catalog, *Convert(schema));
		listing.AddSchema(*Convert(schema));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_table_find_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_table_find_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_find_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_table_list_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_table_list_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_list_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_create(duckdb_v2_vcatalog_schema_handle schema, const char *name,
                                                        idx_t name_length,
                                                        duckdb_v2_vcatalog_table_builder_handle *builder,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2VCatalogTableBuilder>(
		    *Convert(schema), duckdb::Identifier(ConvertIdentifierName(name, name_length)));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_destroy(duckdb_v2_vcatalog_table_builder_handle *builder) {
	return WithErrorHandler(nullptr, [&]() {
		if (!builder) {
			return;
		}
		if (*builder) {
			delete Convert(*builder);
			*builder = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_add_column(duckdb_v2_vcatalog_table_builder_handle builder,
                                                            const char *name, idx_t name_length,
                                                            duckdb_v2_logical_type_handle type,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("The type of a column must be a fully defined concrete type.");
		}
		Convert(builder)->AddColumn(
		    duckdb::ColumnDefinition(duckdb::Identifier(ConvertIdentifierName(name, name_length)), column_type));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_column_not_null(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                     idx_t index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	return WithErrorHandler(err, [&]() { Convert(builder)->SetColumnNotNull(index); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_state(duckdb_v2_vcatalog_table_builder_handle builder,
                                                           duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(builder)->state = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_scan(duckdb_v2_vcatalog_table_builder_handle builder,
                                                          duckdb_v2_vcatalog_scan_handle scan,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(scan);
	// A snapshot: the table is not affected by what is done to the scan afterwards
	return WithErrorHandler(
	    err, [&]() { Convert(builder)->scan = duckdb::make_shared_ptr<CV2VCatalogScan>(*Convert(scan)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_column_default(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                    idx_t index, const char *sql, idx_t sql_length,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	return WithErrorHandler(
	    err, [&]() { Convert(builder)->SetColumnDefault(index, duckdb::string(Convert(sql, sql_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_add_constraint(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                const char *sql, idx_t sql_length,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	return WithErrorHandler(err, [&]() { Convert(builder)->AddConstraint(duckdb::string(Convert(sql, sql_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_comment(duckdb_v2_vcatalog_table_builder_handle builder,
                                                             const char *comment, idx_t comment_length,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(comment, comment_length);
	return WithErrorHandler(err,
	                        [&]() { Convert(builder)->SetComment(duckdb::string(Convert(comment, comment_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_column_comment(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                    idx_t index, const char *comment,
                                                                    idx_t comment_length,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(comment, comment_length);
	return WithErrorHandler(
	    err, [&]() { Convert(builder)->SetColumnComment(index, duckdb::string(Convert(comment, comment_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_set_comment(duckdb_v2_vcatalog_view_builder_handle builder,
                                                            const char *comment, idx_t comment_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(comment, comment_length);
	return WithErrorHandler(err,
	                        [&]() { Convert(builder)->SetComment(duckdb::string(Convert(comment, comment_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_scan_create(duckdb_v2_vcatalog_database_handle database,
                                               duckdb_v2_table_function_handle function,
                                               duckdb_v2_vcatalog_scan_handle *scan, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(database);
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(scan);
	*scan = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &catalog = *Convert(database);
		auto result = duckdb::make_uniq<CV2VCatalogScan>();
		result->function = duckdb::make_shared_ptr<duckdb::TableFunction>(CV2BuildTableScanFunction(
		    function, catalog.GetDatabase(), duckdb::Identifier(catalog.GetCatalogType() + "_scan")));
		*scan = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_scan_destroy(duckdb_v2_vcatalog_scan_handle *scan) {
	return WithErrorHandler(nullptr, [&]() {
		if (!scan) {
			return;
		}
		if (*scan) {
			delete Convert(*scan);
			*scan = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_scan_set_bind_callback(duckdb_v2_vcatalog_scan_handle scan,
                                                          duckdb_v2_vcatalog_table_scan_bind_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scan);
	return WithErrorHandler(err, [&]() { Convert(scan)->bind_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_build(duckdb_v2_vcatalog_table_builder_handle *builder,
                                                       duckdb_v2_vcatalog_entry_handle *entry,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(*builder);
	DUCKDB_CHECK_ARG(entry);
	*entry = nullptr;
	// Consumed whatever the outcome
	duckdb::unique_ptr<CV2VCatalogTableBuilder> owned(Convert(*builder));
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		duckdb::unique_ptr<duckdb::CatalogEntry> table = owned->Build();
		*entry = Convert(table.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_destroy(duckdb_v2_vcatalog_entry_handle *entry) {
	return WithErrorHandler(nullptr, [&]() {
		if (!entry) {
			return;
		}
		if (*entry) {
			duckdb::unique_ptr<duckdb::CatalogEntry> owned(Convert(*entry));
			*entry = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_kind(duckdb_v2_vcatalog_entry_handle entry,
                                                  DUCKDB_V2_VCATALOG_ENTRY_KIND *kind,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = ToEntryKind(Convert(entry)->type); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_name(duckdb_v2_vcatalog_entry_handle entry, const char **name,
                                                  idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &entry_name = Convert(entry)->name.GetIdentifierName();
		*name = entry_name.data();
		*name_length = entry_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_schema(duckdb_v2_vcatalog_entry_handle entry,
                                                    duckdb_v2_vcatalog_schema_handle *schema,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err,
	                        [&]() { *schema = Convert(&Convert(entry)->ParentSchema().Cast<CV2VCatalogSchema>()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_state(duckdb_v2_vcatalog_entry_handle entry, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetEntryState(*Convert(entry)); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_column_count(duckdb_v2_vcatalog_entry_handle entry, idx_t *count,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = GetTable(*Convert(entry)).GetColumns().LogicalColumnCount(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_column_name(duckdb_v2_vcatalog_entry_handle entry, idx_t index,
                                                         const char **name, idx_t *name_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(
	    err, [&]() { SetStringOut(name, name_length, GetTable(*Convert(entry)).GetColumnChecked(index).Name()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_column_type(duckdb_v2_vcatalog_entry_handle entry, idx_t index,
                                                         duckdb_v2_logical_type_handle *type,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(GetTable(*Convert(entry)).GetColumnChecked(index).Type()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_is_column_not_null(duckdb_v2_vcatalog_entry_handle entry, idx_t index,
                                                            bool *not_null, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(not_null);
	return WithErrorHandler(err, [&]() { *not_null = GetTable(*Convert(entry)).IsColumnNotNull(index); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_find_get_at_clause(duckdb_v2_vcatalog_table_find_info_handle info,
                                                            duckdb_v2_vcatalog_at_clause_handle *at_clause,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(at_clause);
	*at_clause = nullptr;
	return WithErrorHandler(err, [&]() { *at_clause = Convert(Convert(info)->at_clause.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_find_get_name(duckdb_v2_vcatalog_table_find_info_handle info,
                                                       const char **name, idx_t *name_length,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &lookup_name = Convert(info)->name;
		*name = lookup_name.data();
		*name_length = lookup_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_find_set_entry(duckdb_v2_vcatalog_table_find_info_handle info,
                                                        duckdb_v2_vcatalog_entry_handle entry,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		VerifyEntry(*Convert(entry), request.schema);
		request.result = Convert(entry);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_list_add_entry(duckdb_v2_vcatalog_table_list_info_handle info,
                                                        duckdb_v2_vcatalog_entry_handle entry,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		VerifyEntry(*Convert(entry), listing.schema);
		listing.AddEntry(*Convert(entry));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_list_get_kind(duckdb_v2_vcatalog_table_list_info_handle info,
                                                       DUCKDB_V2_VCATALOG_ENTRY_KIND *kind,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() {
		*kind = Convert(info)->kind == duckdb::CatalogType::TABLE_ENTRY ? DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE
		                                                                : DUCKDB_V2_VCATALOG_ENTRY_KIND_VIEW;
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_create(duckdb_v2_vcatalog_schema_handle schema, const char *name,
                                                       idx_t name_length,
                                                       duckdb_v2_vcatalog_view_builder_handle *builder,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2VCatalogViewBuilder>(
		    *Convert(schema), duckdb::Identifier(ConvertIdentifierName(name, name_length)));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_create_from_sql(duckdb_v2_vcatalog_schema_handle schema,
                                                                const char *sql, idx_t sql_length,
                                                                duckdb_v2_vcatalog_view_builder_handle *builder,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result =
		    duckdb::make_uniq<CV2VCatalogViewBuilder>(*Convert(schema), duckdb::string(Convert(sql, sql_length)));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_destroy(duckdb_v2_vcatalog_view_builder_handle *builder) {
	return WithErrorHandler(nullptr, [&]() {
		if (!builder) {
			return;
		}
		if (*builder) {
			delete Convert(*builder);
			*builder = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_set_query(duckdb_v2_vcatalog_view_builder_handle builder,
                                                          const char *sql, idx_t sql_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	return WithErrorHandler(err, [&]() { Convert(builder)->SetQuery(duckdb::string(Convert(sql, sql_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_add_column_alias(duckdb_v2_vcatalog_view_builder_handle builder,
                                                                 const char *name, idx_t name_length,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(builder)->AddColumnAlias(duckdb::Identifier(ConvertIdentifierName(name, name_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_set_state(duckdb_v2_vcatalog_view_builder_handle builder,
                                                          duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(builder)->state = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_build(duckdb_v2_vcatalog_view_builder_handle *builder,
                                                      duckdb_v2_vcatalog_entry_handle *entry,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(*builder);
	DUCKDB_CHECK_ARG(entry);
	*entry = nullptr;
	// Consumed whatever the outcome
	duckdb::unique_ptr<CV2VCatalogViewBuilder> owned(Convert(*builder));
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		duckdb::unique_ptr<duckdb::CatalogEntry> view = owned->Build();
		*entry = Convert(view.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_scan_bind_set_bind_data(duckdb_v2_vcatalog_table_scan_bind_info_handle info,
                                                                 duckdb_v2_opaque *data,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(info)->result.bind_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_scan_bind_set_cardinality(duckdb_v2_vcatalog_table_scan_bind_info_handle info,
                                                                   idx_t cardinality, bool is_exact,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &result = Convert(info)->result;
		result.cardinality = cardinality;
		result.cardinality_is_exact = is_exact;
		result.cardinality_set = true;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_scan_bind_set_order_preservation(duckdb_v2_vcatalog_table_scan_bind_info_handle info,
                                                          DUCKDB_V2_ORDER_PRESERVATION order,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err,
	                        [&]() { Convert(info)->result.order_preservation = CV2ConvertOrderPreservation(order); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_scan_bind_set_reader_option(duckdb_v2_vcatalog_table_scan_bind_info_handle info,
                                                     const char *name, idx_t name_length, duckdb_v2_value_handle value,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &result = Convert(info)->result;
		if (!result.reader) {
			throw duckdb::InvalidInputException(
			    "Only a scan function that lists the files of a reader has reader options: see "
			    "duckdb_v2_table_function_set_file_reader.");
		}
		CV2SetReaderOption(*result.reader, result.reader_options, duckdb::string(Convert(name, name_length)),
		                   *Convert(value));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_schema_create_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                              duckdb_v2_vcatalog_schema_create_callback_fn callback,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.schema_create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_schema_drop_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_schema_drop_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.schema_drop_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_table_create_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                             duckdb_v2_vcatalog_table_create_callback_fn callback,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_table_drop_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_table_drop_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_drop_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_table_alter_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_table_alter_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_alter_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_validates_alterations(duckdb_v2_vcatalog_handle vcatalog, bool validates,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.validates_alterations = validates; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_kind(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                        DUCKDB_V2_VCATALOG_TABLE_ALTERATION *kind,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = Convert(info)->GetKind(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_if_exists(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                             bool *if_exists, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(if_exists);
	return WithErrorHandler(err, [&]() { *if_exists = Convert(info)->GetIfExists(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_name(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                               const char **name, idx_t *name_length,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &column_name = Convert(info)->GetColumnName();
		*name = column_name.data();
		*name_length = column_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_new_name(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                            const char **name, idx_t *name_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &new_name = Convert(info)->GetNewName();
		*name = new_name.data();
		*name_length = new_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_type(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                               duckdb_v2_logical_type_handle *type,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(info)->GetColumnType()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_default(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                                  const char **sql, idx_t *sql_length, bool *present,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto column_default = Convert(info)->GetColumnDefault();
		*present = column_default != nullptr;
		if (column_default) {
			SetStringOut(sql, sql_length, *column_default);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_path_length(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                                      idx_t *length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(length);
	return WithErrorHandler(err, [&]() { *length = Convert(info)->GetColumnPath().size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_path_element(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                                       idx_t index, const char **name,
                                                                       idx_t *name_length,
                                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &path = Convert(info)->GetColumnPath();
		if (index >= path.size()) {
			throw duckdb::InvalidInputException("Column path index out of bounds.");
		}
		SetStringOut(name, name_length, path[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_using_expression(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                                    const char **sql, idx_t *sql_length, bool *present,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto expression = Convert(info)->GetUsingExpression();
		*present = expression != nullptr;
		if (expression) {
			SetStringOut(sql, sql_length, *expression);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_key_count(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                             idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->GetKeys().size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_key(duckdb_v2_vcatalog_table_alter_info_handle info, idx_t index,
                                                       const char **sql, idx_t *sql_length,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() {
		auto &keys = Convert(info)->GetKeys();
		if (index >= keys.size()) {
			throw duckdb::InvalidInputException("Key index out of bounds.");
		}
		SetStringOut(sql, sql_length, keys[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_comment_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                        duckdb_v2_vcatalog_comment_callback_fn callback,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.comment_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_comment_get_column_name(duckdb_v2_vcatalog_comment_info_handle info,
                                                           const char **name, idx_t *name_length, bool *present,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &comment = *Convert(info);
		*present = comment.on_column;
		if (comment.on_column) {
			SetStringOut(name, name_length, comment.column_name);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_comment_get_text(duckdb_v2_vcatalog_comment_info_handle info, const char **text,
                                                    idx_t *text_length, bool *present,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(text);
	DUCKDB_CHECK_ARG(text_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &comment = *Convert(info);
		*present = comment.has_text;
		if (comment.has_text) {
			SetStringOut(text, text_length, comment.text);
		}
	});
}

//! Hands out a comment, a VARCHAR or NULL Value, as borrowed text
static void SetCommentOut(const duckdb::Value &comment, const char **text, idx_t *text_length, bool *present) {
	*present = !comment.IsNull();
	if (*present) {
		if (comment.type().id() != duckdb::LogicalTypeId::VARCHAR) {
			throw duckdb::InvalidInputException("The comment is not text.");
		}
		SetStringOut(text, text_length, duckdb::StringValue::Get(comment));
	}
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_comment(duckdb_v2_vcatalog_entry_handle entry, const char **comment,
                                                     idx_t *comment_length, bool *present,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(comment);
	DUCKDB_CHECK_ARG(comment_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() { SetCommentOut(Convert(entry)->comment, comment, comment_length, present); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_get_column_comment(duckdb_v2_vcatalog_entry_handle entry, idx_t index,
                                                            const char **comment, idx_t *comment_length, bool *present,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(entry);
	DUCKDB_CHECK_ARG(comment);
	DUCKDB_CHECK_ARG(comment_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		SetCommentOut(GetTable(*Convert(entry)).GetColumnChecked(index).Comment(), comment, comment_length, present);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_set_column_comment(duckdb_v2_vcatalog_view_builder_handle builder,
                                                                   const char *name, idx_t name_length,
                                                                   const char *comment, idx_t comment_length,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_STR_ARG(comment, comment_length);
	return WithErrorHandler(err, [&]() {
		Convert(builder)->SetColumnComment(duckdb::string(Convert(name, name_length)),
		                                   duckdb::string(Convert(comment, comment_length)));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_view_create_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_view_create_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.view_create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_view_drop_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                          duckdb_v2_vcatalog_view_drop_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.view_drop_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_validates_drop_kinds(duckdb_v2_vcatalog_handle vcatalog, bool validates,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.validates_drop_kinds = validates; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_type_find_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                          duckdb_v2_vcatalog_type_find_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.type_find_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_type_list_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                          duckdb_v2_vcatalog_type_list_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.type_list_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_type_create_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_type_create_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.type_create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_type_drop_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                          duckdb_v2_vcatalog_type_drop_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.type_drop_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_type_find_set_type(duckdb_v2_vcatalog_type_find_info_handle info,
                                                      duckdb_v2_logical_type_handle type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto type_ref = Convert(type);
		VerifyUserType(*type_ref);
		Convert(info)->result = duckdb::make_uniq<duckdb::LogicalType>(*type_ref);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_type_list_add_type(duckdb_v2_vcatalog_type_list_info_handle info, const char *name,
                                                      idx_t name_length, duckdb_v2_logical_type_handle type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto type_ref = Convert(type);
		VerifyUserType(*type_ref);
		Convert(info)->AddType(std::string(ConvertIdentifierName(name, name_length)), *type_ref);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_create_get_name(duckdb_v2_vcatalog_entry_create_info_handle info,
                                                         const char **name, idx_t *name_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->name); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_create_get_parent(duckdb_v2_vcatalog_schema_create_info_handle info,
                                                            duckdb_v2_vcatalog_schema_handle *parent,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(parent);
	*parent = nullptr;
	return WithErrorHandler(err, [&]() { *parent = Convert(Convert(info)->parent.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_create_set_schema(duckdb_v2_vcatalog_schema_create_info_handle info,
                                                            duckdb_v2_vcatalog_schema_handle schema,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		CheckSchemaOf(request.catalog, *Convert(schema));
		request.result = Convert(schema);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_column_count(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                 idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->columns.LogicalColumnCount(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_column_name(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                idx_t index, const char **name, idx_t *name_length,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->GetColumn(index).Name()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_column_type(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                idx_t index, duckdb_v2_logical_type_handle *type,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(info)->GetColumn(index).Type()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_is_column_not_null(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                   idx_t index, bool *not_null,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(not_null);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		request.GetColumn(index);
		*not_null = request.not_null[index];
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_column_default(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                   idx_t index, const char **sql, idx_t *sql_length,
                                                                   bool *present, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		*present = request.GetColumn(index).HasDefaultValue();
		if (*present) {
			SetStringOut(sql, sql_length, request.defaults[index]);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_column_generated(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                     idx_t index, const char **sql, idx_t *sql_length,
                                                                     bool *present, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		*present = request.GetColumn(index).Generated();
		if (*present) {
			SetStringOut(sql, sql_length, request.generated[index]);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_constraint_count(duckdb_v2_vcatalog_table_create_info_handle info,
                                                                     idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->constraints.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_constraint(duckdb_v2_vcatalog_table_create_info_handle info,
                                                               idx_t index, const char **sql, idx_t *sql_length,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() {
		auto &constraints = Convert(info)->constraints;
		if (index >= constraints.size()) {
			throw duckdb::InvalidInputException("Constraint index out of bounds.");
		}
		SetStringOut(sql, sql_length, constraints[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_set_entry(duckdb_v2_vcatalog_table_create_info_handle info,
                                                          duckdb_v2_vcatalog_entry_handle entry,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		GetTable(*Convert(entry)).VerifyParent(request.schema);
		request.result = Convert(entry);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_create_get_query(duckdb_v2_vcatalog_view_create_info_handle info,
                                                         const char **sql, idx_t *sql_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() { SetStringOut(sql, sql_length, Convert(info)->query); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_create_get_column_alias_count(duckdb_v2_vcatalog_view_create_info_handle info,
                                                                      idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->aliases.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_create_get_column_alias(duckdb_v2_vcatalog_view_create_info_handle info,
                                                                idx_t index, const char **name, idx_t *name_length,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &aliases = Convert(info)->aliases;
		if (index >= aliases.size()) {
			throw duckdb::InvalidInputException("Column alias index out of bounds.");
		}
		SetStringOut(name, name_length, aliases[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_create_set_entry(duckdb_v2_vcatalog_view_create_info_handle info,
                                                         duckdb_v2_vcatalog_entry_handle entry,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		if (Convert(entry)->type != duckdb::CatalogType::VIEW_ENTRY) {
			throw duckdb::InvalidInputException("The entry %s is not a view.", Convert(entry)->name);
		}
		Convert(entry)->Cast<CV2VCatalogView>().VerifyParent(request.schema);
		request.result = Convert(entry);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_drop_is_cascade(duckdb_v2_vcatalog_entry_drop_info_handle info, bool *cascade,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(cascade);
	return WithErrorHandler(err, [&]() { *cascade = Convert(info)->cascade; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_drop_get_requested_kind(duckdb_v2_vcatalog_entry_drop_info_handle info,
                                                                 DUCKDB_V2_VCATALOG_ENTRY_KIND *kind,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() {
		switch (Convert(info)->requested_type) {
		case duckdb::CatalogType::TABLE_ENTRY:
			*kind = DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE;
			break;
		case duckdb::CatalogType::VIEW_ENTRY:
			*kind = DUCKDB_V2_VCATALOG_ENTRY_KIND_VIEW;
			break;
		default:
			throw duckdb::InvalidInputException("The drop is neither of a table nor of a view.");
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_register_vcatalog(duckdb_v2_connection_handle conn,
                                                       duckdb_v2_vcatalog_handle vcatalog,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->Register(*Convert(conn)->context->db); });
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_vcatalog(duckdb_v2_extension_handle extension,
                                                      duckdb_v2_vcatalog_handle vcatalog,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		Convert(vcatalog)->Register(loader.GetDatabaseInstance(),
		                            loader.GetRegisteredExtensionName().GetIdentifierName());
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Modifying Rows
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_modify_begin_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                   duckdb_v2_vcatalog_table_modify_begin_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.modify_begin_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_modify_sink_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                  duckdb_v2_vcatalog_table_modify_sink_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.modify_sink_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_modify_finalize_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                      duckdb_v2_vcatalog_table_modify_finalize_callback_fn callback,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.modify_finalize_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_modify_init_local_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                        duckdb_v2_vcatalog_table_modify_init_local_callback_fn callback,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.modify_init_local_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_modify_combine_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                     duckdb_v2_vcatalog_table_modify_combine_callback_fn callback,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.modify_combine_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_operator_prefix(duckdb_v2_vcatalog_handle vcatalog, const char *prefix,
                                                       idx_t prefix_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	DUCKDB_CHECK_STR_ARG(prefix, prefix_length);
	return WithErrorHandler(err, [&]() {
		auto value = duckdb::string(prefix, prefix_length);
		if (value.empty()) {
			throw duckdb::InvalidInputException("The operator prefix of a vcatalog must not be empty.");
		}
		for (auto c : value) {
			if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && c != '_') {
				throw duckdb::InvalidInputException(
				    "Invalid operator prefix \"%s\": it may contain only upper-case letters, "
				    "digits and underscores.",
				    value);
			}
		}
		Convert(vcatalog)->definition.operator_prefix = std::move(value);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_add_virtual_column(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                    const char *name, idx_t name_length,
                                                                    duckdb_v2_logical_type_handle type,
                                                                    idx_t *column_index,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(column_index);
	return WithErrorHandler(err, [&]() {
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("The type of a column must be a fully defined concrete type.");
		}
		*column_index = Convert(builder)->AddVirtualColumn(duckdb::Identifier(ConvertIdentifierName(name, name_length)),
		                                                   column_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_row_identity(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                  const idx_t *columns, idx_t count,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	if (count > 0) {
		DUCKDB_CHECK_ARG(columns);
	}
	return WithErrorHandler(err, [&]() {
		duckdb::vector<idx_t> identity;
		for (idx_t i = 0; i < count; i++) {
			identity.push_back(columns[i]);
		}
		Convert(builder)->SetRowIdentity(std::move(identity));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_column_value(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                  idx_t index, DUCKDB_V2_VCATALOG_COLUMN_VALUE value,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	return WithErrorHandler(err, [&]() {
		duckdb::ColumnValueSource source;
		switch (value) {
		case DUCKDB_V2_VCATALOG_COLUMN_VALUE_DUCKDB:
			source = duckdb::ColumnValueSource::DUCKDB_DEFAULT;
			break;
		case DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_DEFAULT:
			source = duckdb::ColumnValueSource::REMOTE_DEFAULT;
			break;
		case DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_GENERATED:
			source = duckdb::ColumnValueSource::REMOTE_GENERATED;
			break;
		default:
			throw duckdb::InvalidInputException("Unknown column value kind %d.", static_cast<int>(value));
		}
		Convert(builder)->SetColumnValue(index, source);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_row_id(duckdb_v2_vcatalog_table_builder_handle builder,
                                                            bool has_row_id, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	return WithErrorHandler(err, [&]() { Convert(builder)->SetRowId(has_row_id); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_begin_get_kind(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                               DUCKDB_V2_VCATALOG_TABLE_MODIFICATION *kind,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = Convert(info)->kind; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_is_returning(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                   bool *returning, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(returning);
	return WithErrorHandler(err, [&]() { *returning = Convert(info)->returning; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_get_column_count(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                       idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->columns.size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_get_identity_count(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                         idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->identity.size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_get_column_index(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                       idx_t position, idx_t *index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() { *index = Convert(info)->GetColumnIndex(position); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_set_column_type(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                      idx_t position, duckdb_v2_logical_type_handle type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &begin = *Convert(info);
		begin.CheckPosition(position);
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("The type of a column must be a fully defined concrete type.");
		}
		begin.column_types[position] = column_type;
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_begin_set_state(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                                duckdb_v2_opaque *data,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { SetState(Convert(info)->state, *data); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_set_max_threads(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                      idx_t max_threads, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		if (max_threads == 0) {
			throw duckdb::InvalidInputException("A modification runs on at least one thread.");
		}
		Convert(info)->max_threads = max_threads;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_preserves_order(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                      bool *preserves_order, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(preserves_order);
	return WithErrorHandler(err, [&]() { *preserves_order = Convert(info)->preserves_order; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_init_local_get_state(duckdb_v2_vcatalog_table_modify_init_local_info_handle info,
                                                     void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->state; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_init_local_set_local_state(duckdb_v2_vcatalog_table_modify_init_local_info_handle info,
                                                           duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { SetState(Convert(info)->local_state, *data); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_sink_get_local_state(duckdb_v2_vcatalog_table_modify_sink_info_handle info, void **data,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->local_state; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_sink_get_batch_index(duckdb_v2_vcatalog_table_modify_sink_info_handle info,
                                                     idx_t *batch_index, idx_t *min_batch_index,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(batch_index);
	DUCKDB_CHECK_ARG(min_batch_index);
	return WithErrorHandler(err, [&]() {
		auto &sink = *Convert(info);
		if (!sink.batch_index.IsValid() || !sink.min_batch_index.IsValid()) {
			throw duckdb::InvalidInputException("The rows of this modification have no batch index.");
		}
		*batch_index = sink.batch_index.GetIndex();
		*min_batch_index = sink.min_batch_index.GetIndex();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_sink_add_task(duckdb_v2_vcatalog_table_modify_sink_info_handle info,
                                                              duckdb_v2_vcatalog_table_modify_task_callback_fn task,
                                                              duckdb_v2_opaque *data,
                                                              duckdb_v2_error_info_handle *err) {
	// the data is taken over, also when the call fails
	CV2UserData task_data;
	if (data) {
		task_data = CV2UserData(data->ptr, data->destroy);
	}
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(task);
	return WithErrorHandler(err, [&]() {
		Convert(info)->tasks.push_back(duckdb::make_uniq<CV2VCatalogModifyTask>(task, std::move(task_data)));
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_combine_get_state(duckdb_v2_vcatalog_table_modify_combine_info_handle info, void **data,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->state; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_combine_get_local_state(duckdb_v2_vcatalog_table_modify_combine_info_handle info,
                                                        void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->local_state; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_sink_get_state(duckdb_v2_vcatalog_table_modify_sink_info_handle info,
                                                               void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->state; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_sink_get_chunk(duckdb_v2_vcatalog_table_modify_sink_info_handle info,
                                                               duckdb_v2_data_chunk_handle *chunk,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(chunk);
	return WithErrorHandler(err, [&]() { *chunk = Convert(Convert(info)->chunk.get()); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_sink_get_returning_chunk(duckdb_v2_vcatalog_table_modify_sink_info_handle info,
                                                         duckdb_v2_data_chunk_handle *chunk,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(chunk);
	*chunk = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &modify = *Convert(info);
		if (!modify.returning_chunk) {
			throw duckdb::InvalidInputException("The statement of this modification does not return rows.");
		}
		*chunk = Convert(modify.returning_chunk.get());
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_finalize_get_state(duckdb_v2_vcatalog_table_modify_finalize_info_handle info,
                                                   void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->state; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_finalize_set_row_count(duckdb_v2_vcatalog_table_modify_finalize_info_handle info,
                                                       idx_t count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->row_count = count; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_set_table_modify_plan_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                  duckdb_v2_vcatalog_table_modify_plan_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.modify_plan_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_writes_files(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                   bool *writes_files, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(writes_files);
	return WithErrorHandler(err, [&]() { *writes_files = Convert(info)->writes_files; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_plan_get_create_info(duckdb_v2_vcatalog_table_modify_plan_info_handle info,
                                                     duckdb_v2_vcatalog_table_create_info_handle *create_info,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(create_info);
	*create_info = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &plan = *Convert(info);
		*create_info = plan.create_info ? Convert(plan.create_info.get()) : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_plan_write_files(duckdb_v2_vcatalog_table_modify_plan_info_handle info,
                                                                 const char *format, idx_t format_length,
                                                                 const char *path, idx_t path_length,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(format, format_length);
	DUCKDB_CHECK_STR_ARG(path, path_length);
	return WithErrorHandler(err, [&]() {
		Convert(info)->WriteFiles(duckdb::string(ConvertIdentifierName(format, format_length)),
		                          duckdb::string(ConvertIdentifierName(path, path_length)));
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_plan_set_write_option(duckdb_v2_vcatalog_table_modify_plan_info_handle info,
                                                      const char *name, idx_t name_length,
                                                      duckdb_v2_value_handle option, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(option);
	return WithErrorHandler(err, [&]() {
		Convert(info)->SetWriteOption(duckdb::string(ConvertIdentifierName(name, name_length)), *Convert(option));
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_plan_add_write_column(duckdb_v2_vcatalog_table_modify_plan_info_handle info,
                                                      const char *name, idx_t name_length, const char *expression,
                                                      idx_t expression_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_STR_ARG(expression, expression_length);
	return WithErrorHandler(err, [&]() {
		Convert(info)->AddWriteColumn(duckdb::string(ConvertIdentifierName(name, name_length)),
		                              duckdb::string(ConvertIdentifierName(expression, expression_length)));
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_plan_set_order_by(duckdb_v2_vcatalog_table_modify_plan_info_handle info,
                                                  const char *order_by, idx_t order_by_length,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(order_by, order_by_length);
	return WithErrorHandler(
	    err, [&]() { Convert(info)->SetOrderBy(duckdb::string(ConvertIdentifierName(order_by, order_by_length))); });
}

//----------------------------------------------------------------------------------------------------------------------
// Functions and Macros
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_function_find_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                              duckdb_v2_vcatalog_function_find_callback_fn callback,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.function_find_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_function_list_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                              duckdb_v2_vcatalog_function_list_callback_fn callback,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.function_list_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_macro_create_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                             duckdb_v2_vcatalog_macro_create_callback_fn callback,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.macro_create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_function_drop_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                              duckdb_v2_vcatalog_function_drop_callback_fn callback,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.function_drop_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_builder_create_from_table_function(
    duckdb_v2_vcatalog_schema_handle schema, duckdb_v2_table_function_handle function,
    duckdb_v2_vcatalog_function_builder_handle *builder, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &target = *Convert(schema);
		auto info = CV2BuildTableFunctionInfo(function, target.ParentCatalog().GetDatabase());
		auto result = duckdb::make_uniq<CV2VCatalogFunctionBuilder>(target, std::move(info));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_builder_create_from_scalar_function(
    duckdb_v2_vcatalog_schema_handle schema, duckdb_v2_scalar_function_handle function,
    duckdb_v2_vcatalog_function_builder_handle *builder, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &target = *Convert(schema);
		auto info = CV2BuildScalarFunctionInfo(function, target.ParentCatalog().GetDatabase());
		auto result = duckdb::make_uniq<CV2VCatalogFunctionBuilder>(target, std::move(info));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_builder_create_from_sql(duckdb_v2_vcatalog_schema_handle schema,
                                                                    const char *sql, idx_t sql_length,
                                                                    duckdb_v2_vcatalog_function_builder_handle *builder,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(schema);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = CV2VCatalogFunctionBuilder::FromSQL(*Convert(schema), duckdb::string(Convert(sql, sql_length)));
		*builder = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_builder_destroy(duckdb_v2_vcatalog_function_builder_handle *builder) {
	return WithErrorHandler(nullptr, [&]() {
		if (!builder) {
			return;
		}
		if (*builder) {
			delete Convert(*builder);
			*builder = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_builder_set_state(duckdb_v2_vcatalog_function_builder_handle builder,
                                                              duckdb_v2_opaque *data,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(builder)->state = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_builder_build(duckdb_v2_vcatalog_function_builder_handle *builder,
                                                          duckdb_v2_vcatalog_entry_handle *entry,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(*builder);
	DUCKDB_CHECK_ARG(entry);
	*entry = nullptr;
	// Consumed whatever the outcome
	duckdb::unique_ptr<CV2VCatalogFunctionBuilder> owned(Convert(*builder));
	*builder = nullptr;
	return WithErrorHandler(err, [&]() { *entry = Convert(owned->Build().release()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_find_get_name(duckdb_v2_vcatalog_function_find_info_handle info,
                                                          const char **name, idx_t *name_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->name); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_find_get_kind(duckdb_v2_vcatalog_function_find_info_handle info,
                                                          DUCKDB_V2_VCATALOG_ENTRY_KIND *kind,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = ToEntryKind(Convert(info)->kind); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_find_set_entry(duckdb_v2_vcatalog_function_find_info_handle info,
                                                           duckdb_v2_vcatalog_entry_handle entry,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		VerifyFunctionEntry(*Convert(entry), request.schema, request.kind);
		request.result = Convert(entry);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_list_get_kind(duckdb_v2_vcatalog_function_list_info_handle info,
                                                          DUCKDB_V2_VCATALOG_ENTRY_KIND *kind,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = ToEntryKind(Convert(info)->kind); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_function_list_add_entry(duckdb_v2_vcatalog_function_list_info_handle info,
                                                           duckdb_v2_vcatalog_entry_handle entry,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		VerifyFunctionEntry(*Convert(entry), listing.schema, duckdb::CatalogType::INVALID);
		listing.AddEntry(*Convert(entry));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_kind(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                         DUCKDB_V2_VCATALOG_ENTRY_KIND *kind,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = ToEntryKind(Convert(info)->kind); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_overload_count(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                                   idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->overloads.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_body(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                         idx_t overload, const char **sql, idx_t *sql_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() { SetStringOut(sql, sql_length, Convert(info)->GetOverload(overload).body); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_parameter_count(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                                    idx_t overload, idx_t *count,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->GetOverload(overload).parameters.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_parameter_name(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                                   idx_t overload, idx_t index, const char **name,
                                                                   idx_t *name_length,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(
	    err, [&]() { SetStringOut(name, name_length, Convert(info)->GetParameter(overload, index).name); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_parameter_type(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                                   idx_t overload, idx_t index,
                                                                   duckdb_v2_logical_type_handle *type,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &parameter_type = Convert(info)->GetParameter(overload, index).type;
		if (parameter_type.id() != duckdb::LogicalTypeId::UNKNOWN) {
			*type = Convert(parameter_type);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_get_parameter_default(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                                      idx_t overload, idx_t index, const char **sql,
                                                                      idx_t *sql_length, bool *present,
                                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &parameter = Convert(info)->GetParameter(overload, index);
		*present = parameter.default_sql.has_value();
		if (*present) {
			SetStringOut(sql, sql_length, *parameter.default_sql);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_macro_create_set_entry(duckdb_v2_vcatalog_macro_create_info_handle info,
                                                          duckdb_v2_vcatalog_entry_handle entry,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		VerifyFunctionEntry(*Convert(entry), request.schema, duckdb::CatalogType::INVALID);
		if (Convert(entry)->type != request.kind) {
			throw duckdb::InvalidInputException("The entry %s is not a %s.", Convert(entry)->name,
			                                    request.kind == duckdb::CatalogType::MACRO_ENTRY ? "macro"
			                                                                                     : "table macro");
		}
		request.result = Convert(entry);
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Query Pushdown
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_query_pushdown_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                               duckdb_v2_vcatalog_query_pushdown_callback_fn callback,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.query_pushdown_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_enable_query_pushdown(duckdb_v2_vcatalog_attach_info_handle info,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->catalog.EnableQueryPushdown(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_get_query(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                            const char **json, idx_t *json_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(json);
	DUCKDB_CHECK_ARG(json_length);
	return WithErrorHandler(err, [&]() { SetStringOut(json, json_length, Convert(info)->GetJSON()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_get_column_count(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                                   idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->types.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_get_column_name(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                                  idx_t index, const char **name, idx_t *name_length,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &pushdown = *Convert(info);
		SetStringOut(name, name_length, pushdown.names[pushdown.CheckColumnIndex(index)].GetIdentifierName());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_get_column_type(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                                  idx_t index, duckdb_v2_logical_type_handle *type,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &pushdown = *Convert(info);
		*type = Convert(pushdown.types[pushdown.CheckColumnIndex(index)]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_set_function_name(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                                    duckdb_v2_qname_handle name,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	return WithErrorHandler(err, [&]() {
		auto &pushdown = *Convert(info);
		pushdown.function_name = *Convert(name);
		pushdown.claimed = true;
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_add_argument(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                               duckdb_v2_value_handle value,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &pushdown = *Convert(info);
		pushdown.RequireFunctionName("duckdb_v2_vcatalog_query_pushdown_add_argument");
		pushdown.arguments.push_back(*Convert(value));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_add_named_argument(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                                     const char *name, idx_t name_length,
                                                                     duckdb_v2_value_handle value,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		if (name_length == 0) {
			throw duckdb::InvalidInputException("The name of a named argument cannot be empty.");
		}
		auto &pushdown = *Convert(info);
		pushdown.RequireFunctionName("duckdb_v2_vcatalog_query_pushdown_add_named_argument");
		pushdown.named_arguments.emplace_back(duckdb::Identifier(ConvertIdentifierName(name, name_length)),
		                                      *Convert(value));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_create_get_sql(duckdb_v2_vcatalog_entry_create_info_handle info,
                                                        const char **sql, idx_t *sql_length,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() { SetStringOut(sql, sql_length, Convert(info)->GetSQL()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_enable_statement_pushdown(duckdb_v2_vcatalog_attach_info_handle info,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->catalog.EnableStatementPushdown(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_attach_enable_connect(duckdb_v2_vcatalog_attach_info_handle info,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->catalog.EnableConnect(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_database_find_connected(duckdb_v2_context_handle context, const char *vcatalog_name,
                                                           idx_t vcatalog_name_length,
                                                           duckdb_v2_vcatalog_database_handle *database,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_STR_ARG(vcatalog_name, vcatalog_name_length);
	DUCKDB_CHECK_ARG(database);
	*database = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		auto connected = client.TryGetConnectedCatalog();
		if (!connected) {
			return;
		}
		auto extension = duckdb::StorageExtension::Find(duckdb::DBConfig::GetConfig(client),
		                                                duckdb::string(Convert(vcatalog_name, vcatalog_name_length)));
		if (!extension || extension->attach != AttachVCatalog ||
		    connected->GetStorageExtension().get() != extension.get()) {
			return;
		}
		*database = Convert(&connected->GetCatalog().Cast<CV2VirtualCatalog>());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_get_kind(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                           DUCKDB_V2_VCATALOG_PUSHDOWN_KIND *kind,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = Convert(info)->kind; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_query_pushdown_get_sql(duckdb_v2_vcatalog_query_pushdown_info_handle info,
                                                          const char **sql, idx_t *sql_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() { SetStringOut(sql, sql_length, Convert(info)->sql); });
}

//----------------------------------------------------------------------------------------------------------------------
// Indexes
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_index_find_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_index_find_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.index_find_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_index_list_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_index_list_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.index_list_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_index_create_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                             duckdb_v2_vcatalog_index_create_callback_fn callback,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.index_create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_index_drop_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                           duckdb_v2_vcatalog_index_drop_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.index_drop_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_builder_create(duckdb_v2_vcatalog_entry_handle table, const char *sql,
                                                        idx_t sql_length,
                                                        duckdb_v2_vcatalog_index_builder_handle *builder,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto owned = duckdb::make_uniq<CV2VCatalogIndexBuilder>(GetTable(*Convert(table)),
		                                                        duckdb::string(Convert(sql, sql_length)));
		*builder = Convert(owned.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_builder_destroy(duckdb_v2_vcatalog_index_builder_handle *builder) {
	return WithErrorHandler(nullptr, [&]() {
		if (!builder) {
			return;
		}
		if (*builder) {
			delete Convert(*builder);
			*builder = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_builder_set_state(duckdb_v2_vcatalog_index_builder_handle builder,
                                                           duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(builder)->state = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_builder_build(duckdb_v2_vcatalog_index_builder_handle *builder,
                                                       duckdb_v2_vcatalog_entry_handle *entry,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(*builder);
	DUCKDB_CHECK_ARG(entry);
	*entry = nullptr;
	// Consumed whatever the outcome
	duckdb::unique_ptr<CV2VCatalogIndexBuilder> owned(Convert(*builder));
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		duckdb::unique_ptr<duckdb::CatalogEntry> index = owned->Build();
		*entry = Convert(index.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_find_get_name(duckdb_v2_vcatalog_index_find_info_handle info,
                                                       const char **name, idx_t *name_length,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &request_name = Convert(info)->name;
		*name = request_name.data();
		*name_length = request_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_find_set_entry(duckdb_v2_vcatalog_index_find_info_handle info,
                                                        duckdb_v2_vcatalog_entry_handle entry,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		auto &index = GetIndex(*Convert(entry));
		index.VerifyParent(request.schema);
		request.result = &index;
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_list_add_entry(duckdb_v2_vcatalog_index_list_info_handle info,
                                                        duckdb_v2_vcatalog_entry_handle entry,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		auto &index = GetIndex(*Convert(entry));
		index.VerifyParent(listing.schema);
		listing.AddIndex(index);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_create_is_unique(duckdb_v2_vcatalog_index_create_info_handle info,
                                                          bool *unique, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(unique);
	return WithErrorHandler(err, [&]() { *unique = Convert(info)->unique; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_create_get_expression_count(duckdb_v2_vcatalog_index_create_info_handle info,
                                                                     idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->expressions.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_create_get_expression(duckdb_v2_vcatalog_index_create_info_handle info,
                                                               idx_t index, const char **sql, idx_t *sql_length,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	return WithErrorHandler(err, [&]() {
		auto &expressions = Convert(info)->expressions;
		if (index >= expressions.size()) {
			throw duckdb::InvalidInputException("Expression index out of bounds.");
		}
		*sql = expressions[index].data();
		*sql_length = expressions[index].size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_create_set_entry(duckdb_v2_vcatalog_index_create_info_handle info,
                                                          duckdb_v2_vcatalog_entry_handle entry,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(entry);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		auto &index = GetIndex(*Convert(entry));
		index.VerifyParent(request.table.ParentSchema().Cast<CV2VCatalogSchema>());
		request.result = &index;
	});
}
