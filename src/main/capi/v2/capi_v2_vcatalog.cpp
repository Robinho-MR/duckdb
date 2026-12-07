#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/common/serializer/json_serializer.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_update.hpp"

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
	duckdb_v2_vcatalog_view_create_callback_fn view_create_cb = nullptr;
	duckdb_v2_vcatalog_view_drop_callback_fn view_drop_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_begin_callback_fn modify_begin_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_sink_callback_fn modify_sink_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_finalize_callback_fn modify_finalize_cb = nullptr;
	duckdb_v2_vcatalog_table_alter_callback_fn table_alter_cb = nullptr;
	duckdb_v2_vcatalog_index_find_callback_fn index_find_cb = nullptr;
	duckdb_v2_vcatalog_index_list_callback_fn index_list_cb = nullptr;
	duckdb_v2_vcatalog_index_create_callback_fn index_create_cb = nullptr;
	duckdb_v2_vcatalog_index_drop_callback_fn index_drop_cb = nullptr;
	duckdb_v2_vcatalog_query_pushdown_callback_fn query_pushdown_cb = nullptr;
	shared_ptr<CV2UserData> user_data;

	void *GetUserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}
};

//! Invokes a callback with a live error slot, rethrowing the error it reports.
template <class FN>
static void InvokeCatalogCallback(FN &&callback) {
	CV2ErrorInfo err;
	auto err_ptr = Convert(&err);
	callback(&err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
}

//! Invokes a catalog callback with the context it runs for.
template <class FN>
static void InvokeCatalogCallback(ClientContext &context, FN &&callback) {
	CV2CallbackContext callback_context(context);
	InvokeCatalogCallback([&](duckdb_v2_error_info_handle *err) { callback(Convert(&callback_context), err); });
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
	CV2VCatalogSchema(Catalog &catalog, CreateSchemaInfo &info, shared_ptr<CV2UserData> state_p)
	    : SchemaCatalogEntry(catalog, info), state(std::move(state_p)) {
	}

	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;

	//! Without a context there is no transaction to list in
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
	}

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override;

	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
	                                       TableCatalogEntry &table) override;

	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) override {
		ThrowNotSupported("Creating functions");
	}

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override;

	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CreateViewInfo &info) override;

	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) override {
		ThrowNotSupported("Creating sequences");
	}

	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CreateTypeInfo &info) override {
		ThrowNotSupported("Creating types");
	}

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
//! How a table is scanned: with a function, bound by a callback of the table in place of the function's own
struct CV2VCatalogTableScan {
	shared_ptr<TableFunction> function;
	duckdb_v2_vcatalog_table_scan_bind_callback_fn bind_cb = nullptr;
};

//! A table of a vcatalog schema. Built and owned by the implementation, like its schema.
class CV2VCatalogTable final : public TableCatalogEntry {
public:
	CV2VCatalogTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
	                 shared_ptr<CV2UserData> state_p, CV2VCatalogTableScan scan_p, bool has_row_id_p)
	    : TableCatalogEntry(catalog, schema, info), state(std::move(state_p)), scan(std::move(scan_p)),
	      has_row_id(has_row_id_p), columns(std::move(info.columns)) {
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

	//! The scan function produces the columns of the table, and the row id if the table has one
	virtual_column_map_t GetVirtualColumns() const override {
		virtual_column_map_t result;
		if (has_row_id) {
			result.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE)));
		}
		return result;
	}

	//! UPDATE and DELETE find their rows by the row id
	vector<column_t> GetRowIdColumns() const override {
		if (!has_row_id) {
			throw NotImplementedException("UPDATE and DELETE are not supported for the table %s, which has no row id",
			                              name);
		}
		return TableCatalogEntry::GetRowIdColumns();
	}

	//! The backing store checks its own constraints: an update writes the columns it assigns, and nothing else
	void BindUpdateConstraints(Binder &binder, LogicalGet &get, LogicalProjection &proj, LogicalUpdate &update,
	                           ClientContext &context) override {
	}

	//! The primary key, which ON CONFLICT and MERGE INTO match rows by
	TableStorageInfo GetStorageInfo(ClientContext &context) override {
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
			if (unique.HasIndex()) {
				index_info.column_set.insert(GetColumns().GetColumn(unique.GetIndex()).Physical().index);
			} else {
				for (auto &column_name : unique.GetColumnNames()) {
					index_info.column_set.insert(GetColumns().GetColumn(column_name).Physical().index);
				}
			}
			result.index_info.push_back(std::move(index_info));
		}
		return result;
	}

	//! Throws unless the table can be handed to DuckDB as a table of `schema`.
	void Verify(const CV2VCatalogSchema &schema) const {
		if (&ParentSchema() != &schema) {
			throw InvalidInputException("The table %s was built in a different schema.", name);
		}
	}

public:
	//! Shared with the builder, and with every other table it built
	const shared_ptr<CV2UserData> state;
	const CV2VCatalogTableScan scan;
	//! Whether the table has the rowid virtual column, which UPDATE and DELETE find the rows by
	const bool has_row_id;

private:
	const ColumnList columns;
};

static auto Convert(duckdb_v2_vcatalog_table_handle table) -> CV2VCatalogTable * {
	return reinterpret_cast<CV2VCatalogTable *>(table);
}
static auto Convert(CV2VCatalogTable *table) -> duckdb_v2_vcatalog_table_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_handle>(table);
}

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
	void Verify(const CV2VCatalogSchema &schema) const {
		if (&ParentSchema() != &schema) {
			throw InvalidInputException("The view %s was built in a different schema.", name);
		}
	}

public:
	//! Shared with the builder, and with every other view it built
	const shared_ptr<CV2UserData> state;
};

static auto Convert(duckdb_v2_vcatalog_view_handle view) -> CV2VCatalogView * {
	return reinterpret_cast<CV2VCatalogView *>(view);
}
static auto Convert(CV2VCatalogView *view) -> duckdb_v2_vcatalog_view_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_view_handle>(view);
}

//----------------------------------------------------------------------------------------------------------------------
// Index
//----------------------------------------------------------------------------------------------------------------------
//! An index of a vcatalog schema. Built and owned by the implementation, like its schema.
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

	//! Throws unless the index can be handed to DuckDB as an index of `schema`.
	void Verify(const CV2VCatalogSchema &schema_p) const {
		if (&ParentSchema() != &schema_p) {
			throw InvalidInputException("The index %s was built in a different schema.", name);
		}
	}

public:
	//! Shared with the builder, and with every other index it built
	const shared_ptr<CV2UserData> state;

private:
	const Identifier table_name;
};

static auto Convert(duckdb_v2_vcatalog_index_handle index) -> CV2VCatalogIndex * {
	return reinterpret_cast<CV2VCatalogIndex *>(index);
}
static auto Convert(CV2VCatalogIndex *index) -> duckdb_v2_vcatalog_index_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_index_handle>(index);
}

class CV2VCatalogTransaction;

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
			                        return ResolveSchema(transaction, lookup.GetEntryName());
		                        });
	}

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;

	optional_ptr<CatalogEntry> ResolveTable(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                        const string &name);
	void ListTables(ClientContext &context, CV2VCatalogSchema &schema,
	                const std::function<void(CatalogEntry &)> &callback);

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                       CreateTableInfo &info);
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                      CreateViewInfo &info);
	void DropTableOrView(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info);

	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
	                                    PhysicalOperator &plan) override;
	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
	                             optional_ptr<PhysicalOperator> plan) override;
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &plan) override;
	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
	                             PhysicalOperator &plan) override;
	unique_ptr<LogicalOperator> BindCreateIndex(Binder &binder, CreateStatement &stmt, TableCatalogEntry &table,
	                                            unique_ptr<LogicalOperator> plan) override;

	//! Throws unless the vcatalog can modify the rows of its tables, naming the statement
	void CheckModifiable(const char *statement) const;
	void AlterTable(CatalogTransaction transaction, CV2VCatalogSchema &schema, AlterTableInfo &info);
	optional_ptr<CatalogEntry> ResolveIndex(CatalogTransaction transaction, CV2VCatalogSchema &schema,
	                                        const string &name);
	void ListIndexes(ClientContext &context, CV2VCatalogSchema &schema,
	                 const std::function<void(CatalogEntry &)> &callback);
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
	                                       CV2VCatalogTable &table);
	void DropIndex(ClientContext &context, CV2VCatalogSchema &schema, DropInfo &info);
	//! The transaction of this database a catalog transaction runs in.
	CV2VCatalogTransaction &GetTransaction(CatalogTransaction transaction);

	DatabaseSize GetDatabaseSize(ClientContext &context) override {
		return DatabaseSize();
	}

	bool InMemory() override {
		return false;
	}

	string GetDBPath() override {
		return path;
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

	//! Only called while the database is being attached: the remote catalog count depends on it
	void EnableQueryPushdown() {
		if (!definition.query_pushdown_cb) {
			throw InvalidInputException("The vcatalog \"%s\" has no query pushdown callback.", definition.name);
		}
		query_pushdown = true;
	}

	bool Supports(RemoteCapability capability) const override {
		return query_pushdown &&
		       (capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE);
	}

	bool SupportsPushdown(const QueryNode &node) override {
		return node.type == QueryNodeType::SELECT_NODE || node.type == QueryNodeType::SET_OPERATION_NODE;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override;

public:
	const CV2VCatalogDefinition definition;
	const string path;

private:
	void DropSchema(ClientContext &context, DropInfo &info) override;

	//! Drops an entry the find callbacks handed out, through the drop callback of its kind.
	void DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade);
	//! Resolves a create finding `existing` under its name: throws unless the statement provides for it, and returns
	//! whether to go on creating, having dropped the existing entry, rather than to keep it.
	bool ReplaceExisting(CatalogTransaction transaction, CatalogEntry &existing, CatalogType type,
	                     OnCreateConflict on_conflict);

	optional_ptr<CatalogEntry> ResolveSchema(CatalogTransaction transaction, const string &name);

private:
	//! Destroyed after every transaction state: the attached database destroys its transaction manager first
	unique_ptr<CV2UserData> catalog_state;
	//! Only set while the database is being attached
	Identifier default_schema = Identifier(DEFAULT_SCHEMA);
	//! Only set while the database is being attached
	bool query_pushdown = false;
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
	CV2VCatalogSchemaBuilder(CV2VirtualCatalog &catalog, const Identifier &name) : catalog(catalog) {
		info.SetSchema(name);
	}

	unique_ptr<CV2VCatalogSchema> Build() {
		return make_uniq<CV2VCatalogSchema>(catalog, info, state);
	}

public:
	shared_ptr<CV2UserData> state;

private:
	CV2VirtualCatalog &catalog;
	CreateSchemaInfo info;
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
		if (info.columns.ColumnExists(column.Name())) {
			throw InvalidInputException("The table %s already has a column named %s.", info.GetTableName(),
			                            column.Name());
		}
		info.columns.AddColumn(std::move(column));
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
		auto expressions = Parser::GetBuiltinParser().ParseExpressionList(sql);
		if (expressions.size() != 1) {
			throw InvalidInputException("The default of a column must be a single expression.");
		}
		info.columns.GetColumnMutable(LogicalIndex(index)).SetDefaultValue(std::move(expressions[0]));
	}

	void AddPrimaryKeyColumn(idx_t index) {
		if (index >= info.columns.LogicalColumnCount()) {
			throw InvalidInputException("Column index out of bounds.");
		}
		if (std::find(primary_key.begin(), primary_key.end(), index) != primary_key.end()) {
			throw InvalidInputException("The column %s is already part of the primary key of the table %s.",
			                            info.columns.GetColumn(LogicalIndex(index)).Name(), info.GetTableName());
		}
		primary_key.push_back(index);
	}

	unique_ptr<CV2VCatalogTable> Build() const {
		if (info.columns.empty()) {
			throw InvalidInputException("The table %s has no columns.", info.GetTableName());
		}
		if (has_row_id && scan.function && !scan.function->projection_pushdown) {
			throw InvalidInputException("The scan function of the table %s must have projection pushdown to produce "
			                            "its row id.",
			                            info.GetTableName());
		}
		// The table takes the columns of the info it is created from
		auto table_info = unique_ptr_cast<CreateInfo, CreateTableInfo>(info.Copy());
		if (!primary_key.empty()) {
			vector<Identifier> names;
			for (auto index : primary_key) {
				names.push_back(info.columns.GetColumn(LogicalIndex(index)).Name());
			}
			if (primary_key.size() == 1) {
				table_info->constraints.push_back(
				    make_uniq<UniqueConstraint>(LogicalIndex(primary_key[0]), std::move(names[0]), true));
			} else {
				table_info->constraints.push_back(make_uniq<UniqueConstraint>(std::move(names), true));
			}
		}
		return make_uniq<CV2VCatalogTable>(schema.ParentCatalog(), schema, *table_info, state, scan, has_row_id);
	}

	void SetScanFunction(duckdb_v2_table_function_handle function) {
		auto &catalog = schema.ParentCatalog();
		scan.function = make_shared_ptr<TableFunction>(
		    CV2BuildTableScanFunction(function, catalog.GetDatabase(), Identifier(catalog.GetCatalogType() + "_scan")));
	}

public:
	shared_ptr<CV2UserData> state;
	CV2VCatalogTableScan scan;
	bool has_row_id = false;

private:
	CV2VCatalogSchema &schema;
	CreateTableInfo info;
	vector<idx_t> primary_key;
};

static auto Convert(duckdb_v2_vcatalog_table_builder_handle builder) -> CV2VCatalogTableBuilder * {
	return reinterpret_cast<CV2VCatalogTableBuilder *>(builder);
}
static auto Convert(CV2VCatalogTableBuilder *builder) -> duckdb_v2_vcatalog_table_builder_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_builder_handle>(builder);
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

	unique_ptr<CV2VCatalogView> Build() const {
		if (!info->query) {
			throw InvalidInputException("The view %s has no query.", info->GetViewName());
		}
		// The view takes the query of the info it is created from
		auto view_info = unique_ptr_cast<CreateInfo, CreateViewInfo>(info->Copy());
		return make_uniq<CV2VCatalogView>(schema.ParentCatalog(), schema, *view_info, state);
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

//! Adds the columns of `table` an index expression refers to, throwing for a column the table does not have
static void CollectIndexColumns(const ParsedExpression &expr, const TableCatalogEntry &table,
                                vector<column_t> &column_ids) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		auto &column_name = expr.Cast<ColumnRefExpression>().GetColumnName();
		if (!table.ColumnExists(column_name)) {
			throw InvalidInputException("The table %s has no column named %s.", table.name, column_name);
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

//! Builds indexes of a table of a vcatalog schema, which share its state.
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

	unique_ptr<CV2VCatalogIndex> Build() const {
		auto index_info = unique_ptr_cast<CreateInfo, CreateIndexInfo>(info->Copy());
		return make_uniq<CV2VCatalogIndex>(table.ParentCatalog(), table.ParentSchema(), *index_info, state);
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

//----------------------------------------------------------------------------------------------------------------------
// Attach Info
//----------------------------------------------------------------------------------------------------------------------
class CV2VCatalogAttachInfo {
public:
	CV2VCatalogAttachInfo(CV2VirtualCatalog &catalog, const string &name, const string &path, bool read_only,
	                      const unordered_map<string, Value> &options)
	    : catalog(catalog), name(name), path(path), read_only(read_only), options(options) {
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

private:
	const unordered_map<string, Value> &options;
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

	unique_ptr<CV2UserData> transaction_state;
};

//! Backs the begin info handle.
class CV2VCatalogBeginInfo {
public:
	CV2VCatalogBeginInfo(CV2VCatalogTransaction &transaction, bool read_only)
	    : transaction(transaction), read_only(read_only) {
	}

	CV2VCatalogTransaction &transaction;
	const bool read_only;
};

static auto Convert(duckdb_v2_vcatalog_transaction_begin_info_handle info) -> CV2VCatalogBeginInfo * {
	return reinterpret_cast<CV2VCatalogBeginInfo *>(info);
}
static auto Convert(CV2VCatalogBeginInfo *info) -> duckdb_v2_vcatalog_transaction_begin_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_transaction_begin_info_handle>(info);
}

//! Backs the commit and rollback info handles.
class CV2VCatalogEndInfo {
public:
	explicit CV2VCatalogEndInfo(CV2VCatalogTransaction &transaction) : transaction(transaction) {
	}

	CV2VCatalogTransaction &transaction;
};

static auto Convert(duckdb_v2_vcatalog_transaction_commit_info_handle info) -> CV2VCatalogEndInfo * {
	return reinterpret_cast<CV2VCatalogEndInfo *>(info);
}
static auto Convert(duckdb_v2_vcatalog_transaction_rollback_info_handle info) -> CV2VCatalogEndInfo * {
	return reinterpret_cast<CV2VCatalogEndInfo *>(info);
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
	CV2VCatalogSchemaFindInfo(CV2VirtualCatalog &catalog, CV2VCatalogTransaction &transaction, const string &name)
	    : catalog(catalog), transaction(transaction), name(name) {
	}

	CV2VirtualCatalog &catalog;
	CV2VCatalogTransaction &transaction;
	const string &name;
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

optional_ptr<CatalogEntry> CV2VirtualCatalog::ResolveSchema(CatalogTransaction transaction, const string &name) {
	auto find_cb = definition.schema_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogSchemaFindInfo info(*this, GetTransaction(transaction), name);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      find_cb(Convert(&info), Convert(this), context, err);
	                      });
	return info.result.get();
}

void CV2VirtualCatalog::ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) {
	auto list_cb = definition.schema_list_cb;
	if (!list_cb) {
		return;
	}
	CV2VCatalogSchemaListInfo info(*this, Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>());
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), callback_context, err);
	});
	// Visited once the callback returned, so the engine's callback cannot run inside the implementation's
	for (auto &schema : info.schemas) {
		callback(schema.get());
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Finding and Listing Tables
//----------------------------------------------------------------------------------------------------------------------
//! Backs the table find info handle.
class CV2VCatalogTableFindInfo {
public:
	CV2VCatalogTableFindInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema, const string &name)
	    : transaction(transaction), schema(schema), name(name) {
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogSchema &schema;
	const string &name;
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
	CV2VCatalogTableListInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema)
	    : transaction(transaction), schema(schema) {
	}

	void AddEntry(CatalogEntry &entry) {
		if (added.insert(entry).second) {
			entries.push_back(entry);
		}
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogSchema &schema;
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
                                                           const string &name) {
	auto find_cb = definition.table_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogTableFindInfo info(GetTransaction(transaction), schema, name);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      find_cb(Convert(&info), Convert(this), context, err);
	                      });
	return info.result.get();
}

void CV2VirtualCatalog::ListTables(ClientContext &context, CV2VCatalogSchema &schema,
                                   const std::function<void(CatalogEntry &)> &callback) {
	auto list_cb = definition.table_list_cb;
	if (!list_cb) {
		return;
	}
	CV2VCatalogTableListInfo info(Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>(), schema);
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), callback_context, err);
	});
	for (auto &entry : info.entries) {
		callback(entry.get());
	}
}

//! Tables and views share a namespace, and the callbacks finding and listing them
static bool IsTableOrView(CatalogType type) {
	return type == CatalogType::TABLE_ENTRY || type == CatalogType::VIEW_ENTRY;
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::LookupEntry(CatalogTransaction transaction,
                                                          const EntryLookupInfo &lookup_info) {
	if (lookup_info.GetCatalogType() == CatalogType::INDEX_ENTRY) {
		return ParentCatalog().Cast<CV2VirtualCatalog>().ResolveIndex(transaction, *this, lookup_info.GetEntryName());
	}
	if (!IsTableOrView(lookup_info.GetCatalogType())) {
		return nullptr;
	}
	return ParentCatalog().Cast<CV2VirtualCatalog>().ResolveTable(transaction, *this, lookup_info.GetEntryName());
}

void CV2VCatalogSchema::Scan(ClientContext &context, CatalogType type,
                             const std::function<void(CatalogEntry &)> &callback) {
	if (type == CatalogType::INDEX_ENTRY) {
		ParentCatalog().Cast<CV2VirtualCatalog>().ListIndexes(context, *this, callback);
		return;
	}
	if (!IsTableOrView(type)) {
		return;
	}
	ParentCatalog().Cast<CV2VirtualCatalog>().ListTables(context, *this, callback);
}

//----------------------------------------------------------------------------------------------------------------------
// Creating and Dropping Entries
//----------------------------------------------------------------------------------------------------------------------
//! Backs the create info handle every create callback receives: what creating a schema, a table and a view have in
//! common.
class CV2VCatalogEntryCreateInfo {
public:
	CV2VCatalogEntryCreateInfo(CV2VCatalogTransaction &transaction, const Identifier &name)
	    : transaction(transaction), name(name) {
	}

	CV2VCatalogTransaction &transaction;
	const Identifier &name;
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
	explicit CV2VCatalogSchemaCreateInfo(CV2VirtualCatalog &catalog) : catalog(catalog) {
	}

	CV2VirtualCatalog &catalog;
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
				constraints.push_back(UniqueConstraint(std::move(names), unique.IsPrimaryKey()).ToString());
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
	optional_ptr<CV2VCatalogTable> result;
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
	optional_ptr<CV2VCatalogView> result;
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
	CV2VCatalogEntryDropInfo(CV2VCatalogTransaction &transaction, bool cascade)
	    : transaction(transaction), cascade(cascade) {
	}

	CV2VCatalogTransaction &transaction;
	const bool cascade;
};

static auto Convert(duckdb_v2_vcatalog_entry_drop_info_handle info) -> CV2VCatalogEntryDropInfo * {
	return reinterpret_cast<CV2VCatalogEntryDropInfo *>(info);
}
static auto Convert(CV2VCatalogEntryDropInfo *info) -> duckdb_v2_vcatalog_entry_drop_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_entry_drop_info_handle>(info);
}

//! Backs the schema, table and view drop info handles.
template <class ENTRY>
class CV2VCatalogDropInfo {
public:
	explicit CV2VCatalogDropInfo(ENTRY &entry) : entry(entry) {
	}

	ENTRY &entry;
};

static auto Convert(duckdb_v2_vcatalog_schema_drop_info_handle info) -> CV2VCatalogDropInfo<CV2VCatalogSchema> * {
	return reinterpret_cast<CV2VCatalogDropInfo<CV2VCatalogSchema> *>(info);
}
static auto Convert(CV2VCatalogDropInfo<CV2VCatalogSchema> *info) -> duckdb_v2_vcatalog_schema_drop_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_schema_drop_info_handle>(info);
}
static auto Convert(duckdb_v2_vcatalog_table_drop_info_handle info) -> CV2VCatalogDropInfo<CV2VCatalogTable> * {
	return reinterpret_cast<CV2VCatalogDropInfo<CV2VCatalogTable> *>(info);
}
static auto Convert(CV2VCatalogDropInfo<CV2VCatalogTable> *info) -> duckdb_v2_vcatalog_table_drop_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_drop_info_handle>(info);
}
static auto Convert(duckdb_v2_vcatalog_view_drop_info_handle info) -> CV2VCatalogDropInfo<CV2VCatalogView> * {
	return reinterpret_cast<CV2VCatalogDropInfo<CV2VCatalogView> *>(info);
}
static auto Convert(CV2VCatalogDropInfo<CV2VCatalogView> *info) -> duckdb_v2_vcatalog_view_drop_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_view_drop_info_handle>(info);
}
static auto Convert(duckdb_v2_vcatalog_index_drop_info_handle info) -> CV2VCatalogDropInfo<CV2VCatalogIndex> * {
	return reinterpret_cast<CV2VCatalogDropInfo<CV2VCatalogIndex> *>(info);
}
static auto Convert(CV2VCatalogDropInfo<CV2VCatalogIndex> *info) -> duckdb_v2_vcatalog_index_drop_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_index_drop_info_handle>(info);
}

void CV2VirtualCatalog::DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade) {
	CV2VCatalogEntryDropInfo info(GetTransaction(transaction), cascade);
	// Invokes the drop callback of the kind of the entry, if the vcatalog has one
	auto drop = [&](auto drop_cb, auto &kind_entry, const char *what) {
		if (!drop_cb) {
			throw NotImplementedException("Dropping %s is not supported in %s databases", what, definition.name);
		}
		CV2VCatalogDropInfo<std::remove_reference_t<decltype(kind_entry)>> kind_info(kind_entry);
		InvokeCatalogCallback(transaction.GetContext(),
		                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			                      drop_cb(Convert(&info), Convert(&kind_info), Convert(this), context, err);
		                      });
	};
	switch (entry.type) {
	case CatalogType::SCHEMA_ENTRY:
		drop(definition.schema_drop_cb, entry.Cast<CV2VCatalogSchema>(), "schemas");
		break;
	case CatalogType::TABLE_ENTRY:
		drop(definition.table_drop_cb, entry.Cast<CV2VCatalogTable>(), "tables");
		break;
	case CatalogType::VIEW_ENTRY:
		drop(definition.view_drop_cb, entry.Cast<CV2VCatalogView>(), "views");
		break;
	case CatalogType::INDEX_ENTRY:
		drop(definition.index_drop_cb, entry.Cast<CV2VCatalogIndex>(), "indexes");
		break;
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
		if (existing.type != type) {
			throw CatalogException("Existing object %s is of type %s, trying to replace with type %s", existing.name,
			                       CatalogTypeToString(existing.type), CatalogTypeToString(type));
		}
		DropEntry(transaction, existing, false);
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
	if (info.IsNested()) {
		throw NotImplementedException("Nested schemas are not supported in %s databases", definition.name);
	}
	auto &name = info.SchemaName();
	auto existing = ResolveSchema(transaction, name.GetIdentifierName());
	if (existing && !ReplaceExisting(transaction, *existing, CatalogType::SCHEMA_ENTRY, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name);
	CV2VCatalogSchemaCreateInfo schema_info(*this);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&schema_info), Convert(this), context, err);
	                      });
	if (!schema_info.result) {
		throw InvalidInputException("The schema create callback did not report the schema %s.", name);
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
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name);
	CV2VCatalogTableCreateInfo table_info(schema, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&table_info), Convert(this), context, err);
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
	auto &name = info.GetViewName();
	auto existing = ResolveTable(transaction, schema, name.GetIdentifierName());
	if (existing && !ReplaceExisting(transaction, *existing, CatalogType::VIEW_ENTRY, info.on_conflict)) {
		return nullptr;
	}
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name);
	CV2VCatalogViewCreateInfo view_info(schema, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&view_info), Convert(this), context, err);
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
	if (entry->type != info.type) {
		throw CatalogException("Existing object %s is of type %s, trying to drop type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(info.type));
	}
	DropEntry(transaction, *entry, info.cascade);
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) {
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateTable(transaction, *this, info.Base());
}

optional_ptr<CatalogEntry> CV2VCatalogSchema::CreateView(CatalogTransaction transaction, CreateViewInfo &info) {
	return ParentCatalog().Cast<CV2VirtualCatalog>().CreateView(transaction, *this, info);
}

void CV2VCatalogSchema::DropEntry(ClientContext &context, DropInfo &info) {
	if (info.type == CatalogType::INDEX_ENTRY) {
		ParentCatalog().Cast<CV2VirtualCatalog>().DropIndex(context, *this, info);
		return;
	}
	if (!IsTableOrView(info.type)) {
		ThrowNotSupported("Dropping entries other than tables, views and indexes");
	}
	ParentCatalog().Cast<CV2VirtualCatalog>().DropTableOrView(context, *this, info);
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
	if (!scan.function) {
		throw NotImplementedException("The table %s cannot be read: it has no scan function.", name);
	}
	auto &database = ParentCatalog().Cast<CV2VirtualCatalog>();
	CV2VCatalogTableScanBindInfo info(Transaction::Get(context, database).Cast<CV2VCatalogTransaction>(), *this);
	if (scan.bind_cb) {
		InvokeCatalogCallback(context,
		                      [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
			                      scan.bind_cb(Convert(&info), Convert(&database), callback_context, err);
		                      });
	}
	auto function = *scan.function;
	function.SetSerializeCallback(CV2VCatalogScanSerialize);
	function.SetDeserializeCallback(CV2VCatalogScanDeserialize);
	function.verify_serialization = false;
	bind_data = CV2BindTableScan(function, *this, std::move(info.result));
	return function;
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
			CV2VCatalogBeginInfo info(*transaction, read_only);
			InvokeCatalogCallback(
			    [&](duckdb_v2_error_info_handle *err) { begin_cb(Convert(&info), Convert(&catalog), err); });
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
				CV2VCatalogEndInfo info(vcatalog_transaction);
				InvokeCatalogCallback([&](duckdb_v2_error_info_handle *err) {
					commit_cb(reinterpret_cast<duckdb_v2_vcatalog_transaction_commit_info_handle>(&info),
					          Convert(&catalog), err);
				});
			} catch (std::exception &ex) {
				error = ErrorData(ex);
			}
		}
		if (error.HasError()) {
			// DuckDB does not roll back a transaction whose commit failed; the commit error is the one reported
			TryRollback(vcatalog_transaction);
		}
		RemoveTransaction(transaction);
		return error;
	}

	void RollbackTransaction(ClientContext &context, Transaction &transaction) override {
		auto error = TryRollback(transaction.Cast<CV2VCatalogTransaction>());
		RemoveTransaction(transaction);
		if (error.HasError()) {
			error.Throw();
		}
	}

	void Checkpoint(ClientContext &context, bool force) override {
	}

private:
	ErrorData TryRollback(CV2VCatalogTransaction &transaction) {
		auto rollback_cb = catalog.definition.rollback_cb;
		if (!rollback_cb) {
			return ErrorData();
		}
		try {
			CV2VCatalogEndInfo info(transaction);
			InvokeCatalogCallback([&](duckdb_v2_error_info_handle *err) {
				rollback_cb(reinterpret_cast<duckdb_v2_vcatalog_transaction_rollback_info_handle>(&info),
				            Convert(&catalog), err);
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
	CV2VCatalogModifyBeginInfo(CV2VCatalogTransaction &transaction, CV2VCatalogTable &table,
	                           DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind, vector<idx_t> columns_p)
	    : transaction(transaction), table(table), kind(kind), columns(std::move(columns_p)) {
		for (auto column : columns) {
			column_types.push_back(table.GetColumn(LogicalIndex(column)).Type());
		}
	}

	idx_t GetColumnPosition(idx_t position) const {
		if (position >= columns.size()) {
			throw InvalidInputException("Column position out of bounds.");
		}
		return position;
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogTable &table;
	const DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind;
	//! The columns of the table the modification writes, in the order the sink callback receives them
	const vector<idx_t> columns;
	//! The types the sink callback receives the columns in
	vector<LogicalType> column_types;
	//! Whether the statement returns the rows the modification changes
	bool returning = false;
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
	CV2VCatalogModifyInfo(CV2VCatalogTransaction &transaction, void *state) : transaction(transaction), state(state) {
	}

	CV2VCatalogTransaction &transaction;
	void *state;
	optional_ptr<DataChunk> chunk;
	//! The chunk the sink callback reports the changed rows in, for a statement with RETURNING
	optional_ptr<DataChunk> returning_chunk;
	optional_idx row_count;
};

static auto Convert(duckdb_v2_vcatalog_table_modify_sink_info_handle info) -> CV2VCatalogModifyInfo * {
	return reinterpret_cast<CV2VCatalogModifyInfo *>(info);
}
static auto Convert(duckdb_v2_vcatalog_table_modify_finalize_info_handle info) -> CV2VCatalogModifyInfo * {
	return reinterpret_cast<CV2VCatalogModifyInfo *>(info);
}

class CV2VCatalogModifyGlobalState final : public GlobalSinkState {
public:
	unique_ptr<CV2UserData> state;
	vector<LogicalType> sink_types;
	DataChunk chunk;
	idx_t row_count = 0;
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

//! Runs a modification of a table of a vcatalog through its begin, sink and finalize callbacks. Not a parallel sink:
//! the callbacks of one modification never run concurrently.
class PhysicalVCatalogModify final : public PhysicalOperator {
public:
	PhysicalVCatalogModify(PhysicalPlan &physical_plan, vector<LogicalType> types, idx_t estimated_cardinality,
	                       CV2VirtualCatalog &catalog, DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      catalog(catalog), kind(kind) {
	}

	CV2VirtualCatalog &catalog;
	const DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind;
	//! The table modified; null for a CREATE TABLE AS, which creates it first
	optional_ptr<CV2VCatalogTable> table;
	//! The schema a CREATE TABLE AS creates its table in, and how
	optional_ptr<CV2VCatalogSchema> create_schema;
	unique_ptr<BoundCreateTableInfo> create_info;
	//! The columns of the table written, and where the input holds their values
	vector<idx_t> columns;
	vector<idx_t> source_columns;
	//! Where the input holds the row ids, for an update or a delete
	optional_idx row_id_column;
	//! Whether the operator returns the changed rows, in its types, rather than their count
	bool return_chunk = false;

public:
	bool IsSink() const override {
		return true;
	}

	bool ParallelSink() const override {
		return false;
	}

	bool IsSource() const override {
		return true;
	}

	string GetName() const override {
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

	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		auto result = make_uniq<CV2VCatalogModifyGlobalState>();
		auto catalog_transaction = catalog.GetCatalogTransaction(context);
		auto modified = table;
		auto table_columns = columns;
		if (!modified) {
			auto schema = create_schema;
			auto created = schema->CreateTable(catalog_transaction, *create_info);
			if (!created) {
				// CREATE TABLE IF NOT EXISTS AS found the table: nothing is inserted
				result->sink_types.clear();
				return std::move(result);
			}
			modified = created->Cast<CV2VCatalogTable>();
			for (idx_t i = 0; i < modified->GetColumns().LogicalColumnCount(); i++) {
				table_columns.push_back(i);
			}
			if (table_columns.size() != source_columns.size()) {
				throw InvalidInputException("The table %s created for CREATE TABLE AS has %llu columns, but the "
				                            "query produces %llu.",
				                            modified->name, table_columns.size(), source_columns.size());
			}
		}
		CV2VCatalogModifyBeginInfo info(catalog.GetTransaction(catalog_transaction), *modified, kind,
		                                std::move(table_columns));
		info.returning = return_chunk;
		InvokeCatalogCallback(
		    context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
			    catalog.definition.modify_begin_cb(Convert(&info), Convert(&catalog), callback_context, err);
		    });
		result->state = std::move(info.state);
		result->sink_types = std::move(info.column_types);
		if (row_id_column.IsValid()) {
			result->sink_types.push_back(LogicalType::ROW_TYPE);
		}
		if (!result->sink_types.empty()) {
			result->chunk.Initialize(Allocator::Get(context), result->sink_types);
		}
		if (return_chunk) {
			result->returning_chunk.Initialize(Allocator::Get(context), types);
			result->returned = make_uniq<ColumnDataCollection>(context, types);
		}
		return std::move(result);
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &input_chunk, OperatorSinkInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2VCatalogModifyGlobalState>();
		auto count = input_chunk.size();
		if (count == 0) {
			return SinkResultType::NEED_MORE_INPUT;
		}
		if (gstate.sink_types.empty()) {
			// A delete still counts its rows; a CREATE TABLE IF NOT EXISTS AS that created nothing does not
			if (row_id_column.IsValid()) {
				throw InternalException("A vcatalog modification with row ids has no sink types");
			}
			if (!create_info) {
				gstate.row_count += count;
			}
			return SinkResultType::NEED_MORE_INPUT;
		}
		auto &chunk = gstate.chunk;
		chunk.Reset();
		for (idx_t i = 0; i < chunk.ColumnCount(); i++) {
			auto source = i < source_columns.size() ? source_columns[i] : row_id_column.GetIndex();
			auto &source_vector = input_chunk.data[source];
			if (source_vector.GetType() == gstate.sink_types[i]) {
				chunk.data[i].Reference(source_vector);
			} else {
				VectorOperations::Cast(context.client, source_vector, chunk.data[i], count);
			}
		}
		chunk.SetCardinalityUnsafe(count);
		CV2VCatalogModifyInfo info(catalog.GetTransaction(catalog.GetCatalogTransaction(context.client)),
		                           GetState(gstate.state));
		info.chunk = chunk;
		if (return_chunk) {
			gstate.returning_chunk.Reset();
			info.returning_chunk = gstate.returning_chunk;
		}
		InvokeCatalogCallback(context.client, [&](duckdb_v2_context_handle callback_context,
		                                          duckdb_v2_error_info_handle *err) {
			catalog.definition.modify_sink_cb(reinterpret_cast<duckdb_v2_vcatalog_table_modify_sink_info_handle>(&info),
			                                  Convert(&catalog), callback_context, err);
		});
		if (return_chunk) {
			AppendReturnedRows(gstate, count);
		}
		gstate.row_count += count;
		return SinkResultType::NEED_MORE_INPUT;
	}

	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2VCatalogModifyGlobalState>();
		auto finalize_cb = catalog.definition.modify_finalize_cb;
		if (finalize_cb && !gstate.sink_types.empty()) {
			CV2VCatalogModifyInfo info(catalog.GetTransaction(catalog.GetCatalogTransaction(context)),
			                           GetState(gstate.state));
			InvokeCatalogCallback(
			    context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
				    finalize_cb(reinterpret_cast<duckdb_v2_vcatalog_table_modify_finalize_info_handle>(&info),
				                Convert(&catalog), callback_context, err);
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
			auto &state = input.global_state.Cast<CV2VCatalogModifySourceState>();
			if (!gstate.returned) {
				return SourceResultType::FINISHED;
			}
			if (!state.initialized) {
				gstate.returned->InitializeScan(state.scan_state);
				state.initialized = true;
			}
			gstate.returned->Scan(state.scan_state, chunk);
			return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
		}
		auto count = gstate.reported_row_count.IsValid() ? gstate.reported_row_count.GetIndex() : gstate.row_count;
		chunk.data[0].Append(Value::BIGINT(NumericCast<int64_t>(count)));
		return SourceResultType::FINISHED;
	}

private:
	//! Keeps the rows the sink callback reported for a batch of `count` rows
	void AppendReturnedRows(CV2VCatalogModifyGlobalState &gstate, idx_t count) const {
		auto &returning = gstate.returning_chunk;
		auto row_count = returning.ColumnCount() == 0 ? 0 : returning.data[0].size();
		if (row_count > count) {
			throw InvalidInputException("The sink callback of a modification of %s reported %llu returned rows for a "
			                            "batch of %llu rows.",
			                            catalog.definition.name, row_count, count);
		}
		returning.SetChildCardinality(row_count);
		if (row_count > 0) {
			gstate.returned->Append(returning);
		}
	}
};

void CV2VirtualCatalog::CheckModifiable(const char *statement) const {
	if (!definition.modify_begin_cb || !definition.modify_sink_cb) {
		throw NotImplementedException("%s is not supported in %s databases", statement, definition.name);
	}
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
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = op.table.Cast<CV2VCatalogTable>();
	result.return_chunk = op.return_chunk;
	for (idx_t i = 0; i < op.table.GetColumns().LogicalColumnCount(); i++) {
		result.columns.push_back(i);
		result.source_columns.push_back(i);
	}
	result.children.push_back(*plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner,
                                                       LogicalCreateTable &op, PhysicalOperator &plan) {
	CheckModifiable("CREATE TABLE AS");
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT)
	                   .Cast<PhysicalVCatalogModify>();
	result.create_schema = op.schema.Cast<CV2VCatalogSchema>();
	result.create_info = std::move(op.info);
	for (idx_t i = 0; i < plan.GetTypes().size(); i++) {
		result.source_columns.push_back(i);
	}
	result.children.push_back(plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner,
                                                LogicalDelete &op, PhysicalOperator &plan) {
	CheckModifiable("DELETE");
	auto &table = op.table.Cast<CV2VCatalogTable>();
	if (!table.has_row_id) {
		throw NotImplementedException("DELETE is not supported for the table %s, which has no row id", table.name);
	}
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = table;
	result.return_chunk = op.return_chunk;
	result.row_id_column = op.expressions[0]->Cast<BoundReferenceExpression>().Index();
	result.children.push_back(plan);
	return result;
}

PhysicalOperator &CV2VirtualCatalog::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner,
                                                LogicalUpdate &op, PhysicalOperator &plan) {
	CheckModifiable("UPDATE");
	auto &table = op.table.Cast<CV2VCatalogTable>();
	if (!table.has_row_id) {
		throw NotImplementedException("UPDATE is not supported for the table %s, which has no row id", table.name);
	}
	if (op.capture_old_rows) {
		throw NotImplementedException("Triggers are not supported in %s databases", definition.name);
	}
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_UPDATE)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = table;
	result.return_chunk = op.return_chunk;
	for (idx_t i = 0; i < op.expressions.size(); i++) {
		auto &expr = *op.expressions[i];
		// The binder projects every assigned value, defaults included
		if (expr.GetExpressionType() != ExpressionType::BOUND_REF) {
			throw InternalException("UPDATE of a vcatalog table assigns an expression that is not a reference");
		}
		result.columns.push_back(op.columns[i].index);
		result.source_columns.push_back(expr.Cast<BoundReferenceExpression>().Index());
	}
	// The row ids come last
	result.row_id_column = plan.GetTypes().size() - 1;
	result.children.push_back(plan);
	return result;
}

//----------------------------------------------------------------------------------------------------------------------
// Altering Tables
//----------------------------------------------------------------------------------------------------------------------
//! Backs the table alter info handle.
class CV2VCatalogAlterInfo {
public:
	CV2VCatalogAlterInfo(CV2VCatalogTransaction &transaction, CV2VCatalogTable &table, AlterTableInfo &info)
	    : transaction(transaction), table(table), info(info) {
		if (info.alter_table_type == AlterTableType::ADD_COLUMN) {
			auto &column = info.Cast<AddColumnInfo>().new_column;
			if (column.HasDefaultValue()) {
				default_sql = column.DefaultValue().ToString();
			}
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
		default:
			throw InternalException("Unsupported alteration of a vcatalog table");
		}
	}

	const string &GetColumnName() const {
		switch (info.alter_table_type) {
		case AlterTableType::RENAME_COLUMN:
			return info.Cast<RenameColumnInfo>().old_name.GetIdentifierName();
		case AlterTableType::REMOVE_COLUMN:
			return info.Cast<RemoveColumnInfo>().removed_column.GetIdentifierName();
		default:
			throw InvalidInputException("The alteration has no existing column.");
		}
	}

	const string &GetNewName() const {
		switch (info.alter_table_type) {
		case AlterTableType::RENAME_TABLE:
			return info.Cast<RenameTableInfo>().new_table_name.GetIdentifierName();
		case AlterTableType::RENAME_COLUMN:
			return info.Cast<RenameColumnInfo>().new_name.GetIdentifierName();
		case AlterTableType::ADD_COLUMN:
			return info.Cast<AddColumnInfo>().new_column.Name().GetIdentifierName();
		default:
			throw InvalidInputException("The alteration has no new name.");
		}
	}

	const ColumnDefinition &GetNewColumn() const {
		if (info.alter_table_type != AlterTableType::ADD_COLUMN) {
			throw InvalidInputException("The alteration adds no column.");
		}
		return info.Cast<AddColumnInfo>().new_column;
	}

	CV2VCatalogTransaction &transaction;
	CV2VCatalogTable &table;
	AlterTableInfo &info;
	//! The default of an added column as SQL, empty without one
	string default_sql;
};

static auto Convert(duckdb_v2_vcatalog_table_alter_info_handle info) -> CV2VCatalogAlterInfo * {
	return reinterpret_cast<CV2VCatalogAlterInfo *>(info);
}
static auto Convert(CV2VCatalogAlterInfo *info) -> duckdb_v2_vcatalog_table_alter_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_table_alter_info_handle>(info);
}

void CV2VirtualCatalog::AlterTable(CatalogTransaction transaction, CV2VCatalogSchema &schema, AlterTableInfo &info) {
	switch (info.alter_table_type) {
	case AlterTableType::RENAME_TABLE:
	case AlterTableType::RENAME_COLUMN:
	case AlterTableType::ADD_COLUMN:
	case AlterTableType::REMOVE_COLUMN:
		break;
	default:
		throw NotImplementedException("This ALTER TABLE is not supported in %s databases: only renaming a table or a "
		                              "column, adding a column and dropping one are",
		                              definition.name);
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
	if (entry->type != CatalogType::TABLE_ENTRY) {
		throw CatalogException("Existing object %s is of type %s, trying to alter type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(CatalogType::TABLE_ENTRY));
	}
	auto &table = entry->Cast<CV2VCatalogTable>();
	// IF EXISTS and IF NOT EXISTS of a column are resolved against the columns of the table
	switch (info.alter_table_type) {
	case AlterTableType::RENAME_COLUMN: {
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
		if (table.ColumnExists(add.new_column.Name())) {
			if (add.if_column_not_exists) {
				return;
			}
			throw CatalogException("Column with name %s already exists!", add.new_column.Name());
		}
		if (add.new_column.Generated()) {
			throw NotImplementedException("Generated columns are not supported in %s databases", definition.name);
		}
		break;
	}
	case AlterTableType::REMOVE_COLUMN: {
		auto &remove = info.Cast<RemoveColumnInfo>();
		if (!table.ColumnExists(remove.removed_column)) {
			if (remove.if_column_exists) {
				return;
			}
			throw CatalogException("Table does not have a column with name %s", remove.removed_column);
		}
		if (table.GetColumns().LogicalColumnCount() == 1) {
			throw CatalogException("Cannot drop column: table only has one column remaining!");
		}
		break;
	}
	default:
		break;
	}
	CV2VCatalogAlterInfo alter_info(GetTransaction(transaction), table, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      alter_cb(Convert(&alter_info), Convert(this), context, err);
	                      });
}

void CV2VCatalogSchema::Alter(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE) {
		ThrowNotSupported("Altering entries other than tables");
	}
	ParentCatalog().Cast<CV2VirtualCatalog>().AlterTable(transaction, *this, info.Cast<AlterTableInfo>());
}

//----------------------------------------------------------------------------------------------------------------------
// Indexes
//----------------------------------------------------------------------------------------------------------------------
//! Backs the index find info handle.
class CV2VCatalogIndexFindInfo {
public:
	CV2VCatalogIndexFindInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema, const string &name)
	    : transaction(transaction), schema(schema), name(name) {
	}

	CV2VCatalogTransaction &transaction;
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
	CV2VCatalogIndexListInfo(CV2VCatalogTransaction &transaction, CV2VCatalogSchema &schema)
	    : transaction(transaction), schema(schema) {
	}

	void AddIndex(CV2VCatalogIndex &index) {
		if (added.insert(index).second) {
			indexes.push_back(index);
		}
	}

	CV2VCatalogTransaction &transaction;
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
	CV2VCatalogIndexFindInfo info(GetTransaction(transaction), schema, name);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      find_cb(Convert(&info), Convert(this), context, err);
	                      });
	return info.result.get();
}

void CV2VirtualCatalog::ListIndexes(ClientContext &context, CV2VCatalogSchema &schema,
                                    const std::function<void(CatalogEntry &)> &callback) {
	auto list_cb = definition.index_list_cb;
	if (!list_cb) {
		return;
	}
	CV2VCatalogIndexListInfo info(Transaction::Get(context, *this).Cast<CV2VCatalogTransaction>(), schema);
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		list_cb(Convert(&info), Convert(this), callback_context, err);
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
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name);
	CV2VCatalogIndexCreateInfo index_info(table, info);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      create_cb(Convert(&create_info), Convert(&index_info), Convert(this), context, err);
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
	InvokeCatalogCallback([&](duckdb_v2_error_info_handle *err) {
		definition.attach_cb(Convert(&attach_info), Convert(catalog.get()), Convert(&callback_context), err);
	});
	attach_info.CheckOptionsRecognized();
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

	//! Validates the configuration and registers the vcatalog on `target`.
	void Register(DatabaseInstance &target) {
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
		auto &config = DBConfig::GetConfig(target);
		if (StorageExtension::Find(config, definition.name)) {
			throw InvalidInputException("A database type named \"%s\" is already registered.", definition.name);
		}
		auto extension = make_shared_ptr<StorageExtension>();
		extension->attach = AttachVCatalog;
		extension->create_transaction_manager = CreateVCatalogTransactionManager;
		extension->storage_info = make_shared_ptr<CV2VCatalogStorageInfo>(definition);
		StorageExtension::Register(config, definition.name, std::move(extension));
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
	CV2VCatalogQueryPushdownInfo(string json_p, const BoundStatement &bound)
	    : json(std::move(json_p)), names(bound.names), types(bound.types) {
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

public:
	const string json;
	const vector<Identifier> names;
	const vector<LogicalType> types;

	bool claimed = false;
	QualifiedName function_name;
	vector<Value> arguments;
	vector<pair<Identifier, Value>> named_arguments;
};

static auto Convert(duckdb_v2_vcatalog_query_pushdown_info_handle info) -> CV2VCatalogQueryPushdownInfo * {
	return reinterpret_cast<CV2VCatalogQueryPushdownInfo *>(info);
}
static auto Convert(CV2VCatalogQueryPushdownInfo *info) -> duckdb_v2_vcatalog_query_pushdown_info_handle {
	return reinterpret_cast<duckdb_v2_vcatalog_query_pushdown_info_handle>(info);
}

using CV2BaseTableCallback = std::function<void(BaseTableRef &ref, const identifier_set_t &cte_scope)>;

static void CV2WalkBaseTables(QueryNode &node, const identifier_set_t &outer_scope,
                              const CV2BaseTableCallback &callback);

static void CV2WalkBaseTables(ParsedExpression &expr, const identifier_set_t &cte_scope,
                              const CV2BaseTableCallback &callback) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		CV2WalkBaseTables(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, cte_scope, callback);
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { CV2WalkBaseTables(child, cte_scope, callback); });
}

static void CV2WalkBaseTables(TableRef &ref, const identifier_set_t &cte_scope, const CV2BaseTableCallback &callback) {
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
	default:
		ParsedExpressionIterator::EnumerateTableRefChildren(
		    ref, [&](unique_ptr<ParsedExpression> &child) { CV2WalkBaseTables(*child, cte_scope, callback); },
		    [&](TableRef &child) { CV2WalkBaseTables(child, cte_scope, callback); });
		break;
	}
}

//! Calls the callback for every base table reference of the query, with the names of the CTEs visible where it is
static void CV2WalkBaseTables(QueryNode &node, const identifier_set_t &outer_scope,
                              const CV2BaseTableCallback &callback) {
	auto cte_scope = outer_scope;
	for (auto &cte : node.cte_map.map) {
		if (cte.second->query_node) {
			auto definition_scope = cte_scope;
			// a CTE sees the CTEs defined before it, and itself
			definition_scope.insert(cte.first);
			CV2WalkBaseTables(*cte.second->query_node, definition_scope, callback);
		}
		cte_scope.insert(cte.first);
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
		CV2WalkBaseTables(*recursive.right, cte_scope, callback);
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
	CV2WalkBaseTables(node, identifier_set_t(), [&](BaseTableRef &base, const identifier_set_t &cte_scope) {
		auto &name = base.GetQualifiedName();
		if (name.Path().size() == 1 && cte_scope.count(name.Name()) > 0) {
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

unique_ptr<TableRef> CV2VirtualCatalog::RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) {
	auto local_node = node->Copy();
	CV2QualifyTables(*local_node, GetName());
	BoundStatement bound;
	try {
		auto bind_node = local_node->Copy();
		bound = Binder::CreateBinder(context)->Bind(*bind_node);
	} catch (std::exception &) {
		// DuckDB reports the error when it binds the query itself
		return CV2ExecuteLocally(std::move(local_node));
	}
	auto doc = duckdb_yyjson::yyjson_mut_doc_new(nullptr);
	auto root = JsonSerializer::Serialize(*node, doc, true, true, false);
	CV2VCatalogQueryPushdownInfo info(JsonSerializer::WriteToString(doc, root), bound);
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		definition.query_pushdown_cb(Convert(&info), Convert(this), callback_context, err);
	});
	if (!info.claimed) {
		return CV2ExecuteLocally(std::move(local_node));
	}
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
	const Identifier relation("remote_query");
	function->alias = relation;
	// take the columns of the function in order, as the types and under the names of the query
	auto select_node = make_uniq<SelectNode>();
	for (idx_t i = 0; i < info.types.size(); i++) {
		Identifier column_name("c" + to_string(i));
		function->column_name_alias.push_back(column_name);
		auto column = make_uniq<ColumnRefExpression>(column_name, relation);
		auto cast = make_uniq<CastExpression>(info.types[i], std::move(column));
		cast->SetAlias(info.names[i]);
		select_node->select_list.push_back(std::move(cast));
	}
	select_node->from_table = std::move(function);
	return CV2ExecuteLocally(std::move(select_node));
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_transaction_begin_is_read_only(duckdb_v2_vcatalog_transaction_begin_info_handle info,
                                                                  bool *read_only, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(read_only);
	return WithErrorHandler(err, [&]() { *read_only = Convert(info)->read_only; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_transaction_begin_set_transaction_state(duckdb_v2_vcatalog_transaction_begin_info_handle info,
                                                           duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { SetState(Convert(info)->transaction.transaction_state, *data); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_transaction_commit_get_transaction_state(duckdb_v2_vcatalog_transaction_commit_info_handle info,
                                                            void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetState(Convert(info)->transaction.transaction_state); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_transaction_rollback_get_transaction_state(duckdb_v2_vcatalog_transaction_rollback_info_handle info,
                                                              void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetState(Convert(info)->transaction.transaction_state); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_builder_build(duckdb_v2_vcatalog_schema_builder_handle builder,
                                                        duckdb_v2_vcatalog_schema_handle *schema,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(schema);
	*schema = nullptr;
	return WithErrorHandler(err, [&]() { *schema = Convert(Convert(builder)->Build().release()); });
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

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_schema_find_get_transaction_state(duckdb_v2_vcatalog_schema_find_info_handle info, void **data,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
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
		request.result = Convert(schema);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_list_get_transaction_state(duckdb_v2_vcatalog_schema_list_info_handle info,
                                                                     void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_scan_function(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                   duckdb_v2_table_function_handle function,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(builder)->SetScanFunction(function); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_builder_set_scan_bind_callback(duckdb_v2_vcatalog_table_builder_handle builder,
                                                        duckdb_v2_vcatalog_table_scan_bind_callback_fn callback,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	return WithErrorHandler(err, [&]() { Convert(builder)->scan.bind_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_build(duckdb_v2_vcatalog_table_builder_handle builder,
                                                       duckdb_v2_vcatalog_table_handle *table,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(table);
	*table = nullptr;
	return WithErrorHandler(err, [&]() { *table = Convert(Convert(builder)->Build().release()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_destroy(duckdb_v2_vcatalog_table_handle *table) {
	return WithErrorHandler(nullptr, [&]() {
		if (!table) {
			return;
		}
		if (*table) {
			delete Convert(*table);
			*table = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_get_name(duckdb_v2_vcatalog_table_handle table, const char **name,
                                                  idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &table_name = Convert(table)->name.GetIdentifierName();
		*name = table_name.data();
		*name_length = table_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_get_schema(duckdb_v2_vcatalog_table_handle table,
                                                    duckdb_v2_vcatalog_schema_handle *schema,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err,
	                        [&]() { *schema = Convert(&Convert(table)->ParentSchema().Cast<CV2VCatalogSchema>()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_get_state(duckdb_v2_vcatalog_table_handle table, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetState(Convert(table)->state); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_get_column_count(duckdb_v2_vcatalog_table_handle table, idx_t *count,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(table)->GetColumns().LogicalColumnCount(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_get_column_name(duckdb_v2_vcatalog_table_handle table, idx_t index,
                                                         const char **name, idx_t *name_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err,
	                        [&]() { SetStringOut(name, name_length, Convert(table)->GetColumnChecked(index).Name()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_get_column_type(duckdb_v2_vcatalog_table_handle table, idx_t index,
                                                         duckdb_v2_logical_type_handle *type,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(table)->GetColumnChecked(index).Type()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_is_column_not_null(duckdb_v2_vcatalog_table_handle table, idx_t index,
                                                            bool *not_null, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_ARG(not_null);
	return WithErrorHandler(err, [&]() { *not_null = Convert(table)->IsColumnNotNull(index); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_find_get_transaction_state(duckdb_v2_vcatalog_table_find_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_find_get_schema(duckdb_v2_vcatalog_table_find_info_handle info,
                                                         duckdb_v2_vcatalog_schema_handle *schema,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->schema); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_find_set_table(duckdb_v2_vcatalog_table_find_info_handle info,
                                                        duckdb_v2_vcatalog_table_handle table,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		Convert(table)->Verify(request.schema);
		request.result = Convert(table);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_list_get_transaction_state(duckdb_v2_vcatalog_table_list_info_handle info,
                                                                    void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_list_get_schema(duckdb_v2_vcatalog_table_list_info_handle info,
                                                         duckdb_v2_vcatalog_schema_handle *schema,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->schema); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_list_add_table(duckdb_v2_vcatalog_table_list_info_handle info,
                                                        duckdb_v2_vcatalog_table_handle table,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		Convert(table)->Verify(listing.schema);
		listing.AddEntry(*Convert(table));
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_builder_build(duckdb_v2_vcatalog_view_builder_handle builder,
                                                      duckdb_v2_vcatalog_view_handle *view,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(view);
	*view = nullptr;
	return WithErrorHandler(err, [&]() { *view = Convert(Convert(builder)->Build().release()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_destroy(duckdb_v2_vcatalog_view_handle *view) {
	return WithErrorHandler(nullptr, [&]() {
		if (!view) {
			return;
		}
		if (*view) {
			delete Convert(*view);
			*view = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_get_name(duckdb_v2_vcatalog_view_handle view, const char **name,
                                                 idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(view);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &view_name = Convert(view)->name.GetIdentifierName();
		*name = view_name.data();
		*name_length = view_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_get_schema(duckdb_v2_vcatalog_view_handle view,
                                                   duckdb_v2_vcatalog_schema_handle *schema,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(view);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err,
	                        [&]() { *schema = Convert(&Convert(view)->ParentSchema().Cast<CV2VCatalogSchema>()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_get_state(duckdb_v2_vcatalog_view_handle view, void **data,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(view);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetState(Convert(view)->state); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_find_set_view(duckdb_v2_vcatalog_table_find_info_handle info,
                                                       duckdb_v2_vcatalog_view_handle view,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(view);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		Convert(view)->Verify(request.schema);
		request.result = Convert(view);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_list_add_view(duckdb_v2_vcatalog_table_list_info_handle info,
                                                       duckdb_v2_vcatalog_view_handle view,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(view);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		Convert(view)->Verify(listing.schema);
		listing.AddEntry(*Convert(view));
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_scan_bind_get_transaction_state(duckdb_v2_vcatalog_table_scan_bind_info_handle info,
                                                         void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_scan_bind_get_table(duckdb_v2_vcatalog_table_scan_bind_info_handle info,
                                                             duckdb_v2_vcatalog_table_handle *table,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() { *table = Convert(&Convert(info)->table); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_create_get_name(duckdb_v2_vcatalog_entry_create_info_handle info,
                                                         const char **name, idx_t *name_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->name); });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_entry_create_get_transaction_state(duckdb_v2_vcatalog_entry_create_info_handle info, void **data,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_get_schema(duckdb_v2_vcatalog_table_create_info_handle info,
                                                           duckdb_v2_vcatalog_schema_handle *schema,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->schema); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_create_set_table(duckdb_v2_vcatalog_table_create_info_handle info,
                                                          duckdb_v2_vcatalog_table_handle table,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		Convert(table)->Verify(request.schema);
		request.result = Convert(table);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_create_get_schema(duckdb_v2_vcatalog_view_create_info_handle info,
                                                          duckdb_v2_vcatalog_schema_handle *schema,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->schema); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_create_set_view(duckdb_v2_vcatalog_view_create_info_handle info,
                                                        duckdb_v2_vcatalog_view_handle view,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(view);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		Convert(view)->Verify(request.schema);
		request.result = Convert(view);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_drop_is_cascade(duckdb_v2_vcatalog_entry_drop_info_handle info, bool *cascade,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(cascade);
	return WithErrorHandler(err, [&]() { *cascade = Convert(info)->cascade; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_entry_drop_get_transaction_state(duckdb_v2_vcatalog_entry_drop_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_schema_drop_get_schema(duckdb_v2_vcatalog_schema_drop_info_handle info,
                                                          duckdb_v2_vcatalog_schema_handle *schema,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->entry); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_drop_get_table(duckdb_v2_vcatalog_table_drop_info_handle info,
                                                        duckdb_v2_vcatalog_table_handle *table,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() { *table = Convert(&Convert(info)->entry); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_view_drop_get_view(duckdb_v2_vcatalog_view_drop_info_handle info,
                                                      duckdb_v2_vcatalog_view_handle *view,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(view);
	return WithErrorHandler(err, [&]() { *view = Convert(&Convert(info)->entry); });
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
	return WithErrorHandler(
	    err, [&]() { Convert(vcatalog)->Register(GetExtensionLoader(extension).GetDatabaseInstance()); });
}

//----------------------------------------------------------------------------------------------------------------------
// vcatalog_modify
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_set_table_alter_callback(duckdb_v2_vcatalog_handle vcatalog,
                                                            duckdb_v2_vcatalog_table_alter_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(vcatalog);
	return WithErrorHandler(err, [&]() { Convert(vcatalog)->definition.table_alter_cb = callback; });
}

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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_column_default(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                    idx_t index, const char *sql, idx_t sql_length,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	return WithErrorHandler(
	    err, [&]() { Convert(builder)->SetColumnDefault(index, duckdb::string(Convert(sql, sql_length))); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_add_primary_key_column(duckdb_v2_vcatalog_table_builder_handle builder,
                                                                        idx_t index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	return WithErrorHandler(err, [&]() { Convert(builder)->AddPrimaryKeyColumn(index); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_builder_set_row_id(duckdb_v2_vcatalog_table_builder_handle builder,
                                                            bool has_row_id, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	return WithErrorHandler(err, [&]() { Convert(builder)->has_row_id = has_row_id; });
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_get_transaction_state(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                            void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_begin_get_table(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                                duckdb_v2_vcatalog_table_handle *table,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() { *table = Convert(&Convert(info)->table); });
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
duckdb_v2_vcatalog_table_modify_begin_get_column_index(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                       idx_t position, idx_t *index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() {
		auto &begin = *Convert(info);
		*index = begin.columns[begin.GetColumnPosition(position)];
	});
}

DUCKDB_V2_ERROR
duckdb_v2_vcatalog_table_modify_begin_set_column_type(duckdb_v2_vcatalog_table_modify_begin_info_handle info,
                                                      idx_t position, duckdb_v2_logical_type_handle type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &begin = *Convert(info);
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("The type of a column must be a fully defined concrete type.");
		}
		begin.column_types[begin.GetColumnPosition(position)] = column_type;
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
duckdb_v2_vcatalog_table_modify_sink_get_transaction_state(duckdb_v2_vcatalog_table_modify_sink_info_handle info,
                                                           void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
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
			throw InvalidInputException("The statement of this modification does not return rows.");
		}
		*chunk = Convert(modify.returning_chunk.get());
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_modify_finalize_get_transaction_state(
    duckdb_v2_vcatalog_table_modify_finalize_info_handle info, void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_transaction_state(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                                     void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_table(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                         duckdb_v2_vcatalog_table_handle *table,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() { *table = Convert(&Convert(info)->table); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_kind(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                        DUCKDB_V2_VCATALOG_TABLE_ALTERATION *kind,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() { *kind = Convert(info)->GetKind(); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_name(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                               const char **name, idx_t *name_length,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->GetColumnName()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_new_name(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                            const char **name, idx_t *name_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->GetNewName()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_type(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                               duckdb_v2_logical_type_handle *type,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(info)->GetNewColumn().Type()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_table_alter_get_column_default(duckdb_v2_vcatalog_table_alter_info_handle info,
                                                                  const char **sql, idx_t *sql_length, bool *present,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(sql);
	DUCKDB_CHECK_ARG(sql_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &alter = *Convert(info);
		*present = alter.GetNewColumn().HasDefaultValue();
		if (*present) {
			SetStringOut(sql, sql_length, alter.default_sql);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_builder_create_from_sql(duckdb_v2_vcatalog_table_handle table, const char *sql,
                                                                 idx_t sql_length,
                                                                 duckdb_v2_vcatalog_index_builder_handle *builder,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(table);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	DUCKDB_CHECK_ARG(builder);
	*builder = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result =
		    duckdb::make_uniq<CV2VCatalogIndexBuilder>(*Convert(table), duckdb::string(Convert(sql, sql_length)));
		*builder = Convert(result.release());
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_builder_build(duckdb_v2_vcatalog_index_builder_handle builder,
                                                       duckdb_v2_vcatalog_index_handle *index,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(builder);
	DUCKDB_CHECK_ARG(index);
	*index = nullptr;
	return WithErrorHandler(err, [&]() { *index = Convert(Convert(builder)->Build().release()); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_destroy(duckdb_v2_vcatalog_index_handle *index) {
	return WithErrorHandler(nullptr, [&]() {
		if (!index) {
			return;
		}
		if (*index) {
			delete Convert(*index);
			*index = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_get_name(duckdb_v2_vcatalog_index_handle index, const char **name,
                                                  idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(index);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(index)->name); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_get_state(duckdb_v2_vcatalog_index_handle index, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(index);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetState(Convert(index)->state); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_find_get_transaction_state(duckdb_v2_vcatalog_index_find_info_handle info,
                                                                    void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_find_get_schema(duckdb_v2_vcatalog_index_find_info_handle info,
                                                         duckdb_v2_vcatalog_schema_handle *schema,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->schema); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_find_get_name(duckdb_v2_vcatalog_index_find_info_handle info,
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_find_set_index(duckdb_v2_vcatalog_index_find_info_handle info,
                                                        duckdb_v2_vcatalog_index_handle index,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		Convert(index)->Verify(request.schema);
		request.result = Convert(index);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_list_get_transaction_state(duckdb_v2_vcatalog_index_list_info_handle info,
                                                                    void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = GetTransactionState(Convert(info)->transaction); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_list_get_schema(duckdb_v2_vcatalog_index_list_info_handle info,
                                                         duckdb_v2_vcatalog_schema_handle *schema,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() { *schema = Convert(&Convert(info)->schema); });
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_list_add_index(duckdb_v2_vcatalog_index_list_info_handle info,
                                                        duckdb_v2_vcatalog_index_handle index,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() {
		auto &listing = *Convert(info);
		Convert(index)->Verify(listing.schema);
		listing.AddIndex(*Convert(index));
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_create_get_table(duckdb_v2_vcatalog_index_create_info_handle info,
                                                          duckdb_v2_vcatalog_table_handle *table,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	return WithErrorHandler(err, [&]() { *table = Convert(&Convert(info)->table); });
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
		SetStringOut(sql, sql_length, expressions[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_create_set_index(duckdb_v2_vcatalog_index_create_info_handle info,
                                                          duckdb_v2_vcatalog_index_handle index,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() {
		auto &request = *Convert(info);
		Convert(index)->Verify(request.table.ParentSchema().Cast<CV2VCatalogSchema>());
		request.result = Convert(index);
	});
}

DUCKDB_V2_ERROR duckdb_v2_vcatalog_index_drop_get_index(duckdb_v2_vcatalog_index_drop_info_handle info,
                                                        duckdb_v2_vcatalog_index_handle *index,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() { *index = Convert(&Convert(info)->entry); });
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
	return WithErrorHandler(err, [&]() { SetStringOut(json, json_length, Convert(info)->json); });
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
