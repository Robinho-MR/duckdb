#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_data_source_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/operator/persistent/physical_merge_into.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_helper.hpp"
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
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/common/serializer/json_serializer.hpp"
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
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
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
	duckdb_v2_vcatalog_index_find_callback_fn index_find_cb = nullptr;
	duckdb_v2_vcatalog_index_list_callback_fn index_list_cb = nullptr;
	duckdb_v2_vcatalog_index_create_callback_fn index_create_cb = nullptr;
	duckdb_v2_vcatalog_index_drop_callback_fn index_drop_cb = nullptr;
	duckdb_v2_vcatalog_schema_list_callback_fn schema_list_cb = nullptr;
	duckdb_v2_vcatalog_table_find_callback_fn table_find_cb = nullptr;
	duckdb_v2_vcatalog_table_list_callback_fn table_list_cb = nullptr;
	duckdb_v2_vcatalog_schema_create_callback_fn schema_create_cb = nullptr;
	duckdb_v2_vcatalog_schema_drop_callback_fn schema_drop_cb = nullptr;
	duckdb_v2_vcatalog_table_create_callback_fn table_create_cb = nullptr;
	duckdb_v2_vcatalog_table_drop_callback_fn table_drop_cb = nullptr;
	duckdb_v2_vcatalog_table_alter_callback_fn table_alter_cb = nullptr;
	duckdb_v2_vcatalog_view_create_callback_fn view_create_cb = nullptr;
	duckdb_v2_vcatalog_view_drop_callback_fn view_drop_cb = nullptr;
	duckdb_v2_vcatalog_query_pushdown_callback_fn query_pushdown_cb = nullptr;
	duckdb_v2_vcatalog_detach_callback_fn detach_cb = nullptr;
	duckdb_v2_vcatalog_checkpoint_callback_fn checkpoint_cb = nullptr;
	duckdb_v2_vcatalog_database_size_callback_fn database_size_cb = nullptr;
	//! Whether references with an AT clause are passed on to the find callbacks
	bool time_travel = false;
	duckdb_v2_vcatalog_table_modify_begin_callback_fn modify_begin_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_sink_callback_fn modify_sink_cb = nullptr;
	duckdb_v2_vcatalog_table_modify_finalize_callback_fn modify_finalize_cb = nullptr;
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

//! The engine's id of a column of the row identity given as the API numbers it
static auto CV2RowIdentityEngineId(idx_t column) -> column_t {
	return column == CV2_VCATALOG_ROW_ID_INDEX ? COLUMN_IDENTIFIER_ROW_ID : column;
}

//! The API's index of a column of the row identity given by its engine id
static auto CV2RowIdentityIndex(column_t column) -> idx_t {
	return column == COLUMN_IDENTIFIER_ROW_ID ? CV2_VCATALOG_ROW_ID_INDEX : column;
}

//! A table of a vcatalog schema. Built and owned by the implementation, like its schema.
class CV2VCatalogTable final : public TableCatalogEntry {
public:
	CV2VCatalogTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
	                 shared_ptr<CV2UserData> state_p, shared_ptr<const CV2VCatalogScan> scan_p,
	                 virtual_column_map_t virtual_columns_p, vector<column_t> row_identity_p,
	                 vector<ColumnValueSource> value_sources_p)
	    : TableCatalogEntry(catalog, schema, info), state(std::move(state_p)), scan(std::move(scan_p)),
	      virtual_columns(std::move(virtual_columns_p)), row_identity(std::move(row_identity_p)),
	      value_sources(std::move(value_sources_p)), columns(std::move(info.columns)) {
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

	ColumnValueSource GetColumnValueSource(LogicalIndex column) const override {
		return value_sources[column.index];
	}

	//! The backing store checks its own constraints: an update writes the columns it assigns, and nothing else
	void BindUpdateConstraints(Binder &binder, LogicalGet &get, LogicalProjection &proj, LogicalUpdate &update,
	                           ClientContext &context) override {
	}

	//! The primary key and the UNIQUE constraints, which ON CONFLICT and MERGE INTO match rows by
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
			for (auto &index : unique.GetLogicalIndexes(columns)) {
				index_info.column_set.insert(columns.GetColumn(index).Physical().index);
			}
			result.index_info.push_back(std::move(index_info));
		}
		return result;
	}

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
	//! Keyed by the engine's ids: the rowid by COLUMN_IDENTIFIER_ROW_ID, the others by their index in the API
	const virtual_column_map_t virtual_columns;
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
	if (entry.type == CatalogType::INDEX_ENTRY) {
		return GetState(entry.Cast<CV2VCatalogIndex>().state);
	}
	return IsTableEntry(entry) ? GetState(entry.Cast<CV2VCatalogTable>().state)
	                           : GetState(entry.Cast<CV2VCatalogView>().state);
}

//! Throws unless the entry was built in `schema`
static void VerifyEntry(CatalogEntry &entry, const CV2VCatalogSchema &schema) {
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

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;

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

	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
	                                    PhysicalOperator &plan) override;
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

	//! The transaction of this database a catalog transaction runs in.
	CV2VCatalogTransaction &GetTransaction(CatalogTransaction transaction);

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

	optional_ptr<CatalogEntry> ResolveSchema(CatalogTransaction transaction, const string &name,
	                                         optional_ptr<BoundAtClause> at_clause = nullptr);

	//! Throws unless the vcatalog can modify the rows of its tables, naming the statement
	void CheckModifiable(const char *statement) const;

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
		// As DuckDB's own main schema, which EXPORT DATABASE leaves to the database it imports into
		info.internal = StringUtil::CIEquals(name.GetIdentifierName(), DEFAULT_SCHEMA);
	}

	unique_ptr<CV2VCatalogSchema> Build() {
		return make_uniq<CV2VCatalogSchema>(catalog, info, std::move(state));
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
		if (has_row_id) {
			virtual_columns.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE)));
		}
		for (idx_t i = 0; i < added_virtual_columns.size(); i++) {
			virtual_columns.insert(make_pair(CV2_VCATALOG_VIRTUAL_COLUMN_START + i, added_virtual_columns[i]));
		}
		// Virtual columns are told apart from the declared ones by their place among the columns the scan is asked for
		if (!virtual_columns.empty() && scan && scan->function && !scan->function->projection_pushdown) {
			throw InvalidInputException("The table %s has virtual columns, so its scan function requires projection "
			                            "pushdown.",
			                            info.GetTableName());
		}
		vector<column_t> identity;
		for (auto column : row_identity) {
			identity.push_back(CV2RowIdentityEngineId(column));
		}
		// The table takes the columns of the info it is created from
		auto table_info = unique_ptr_cast<CreateInfo, CreateTableInfo>(info.Copy());
		return make_uniq<CV2VCatalogTable>(schema.ParentCatalog(), schema, *table_info, std::move(state),
		                                   std::move(scan), std::move(virtual_columns), std::move(identity),
		                                   value_sources);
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
	                          optional_ptr<BoundAtClause> at_clause)
	    : catalog(catalog), transaction(transaction), name(name), at_clause(at_clause) {
	}

	CV2VirtualCatalog &catalog;
	CV2VCatalogTransaction &transaction;
	const string &name;
	optional_ptr<BoundAtClause> at_clause;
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
                                                            optional_ptr<BoundAtClause> at_clause) {
	auto find_cb = definition.schema_find_cb;
	if (!find_cb) {
		return nullptr;
	}
	CV2VCatalogSchemaFindInfo info(*this, GetTransaction(transaction), name, at_clause);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      find_cb(Convert(&info), Convert(this), Convert(&info.transaction), context, err);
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
		list_cb(Convert(&info), Convert(this), Convert(&info.transaction), callback_context, err);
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

optional_ptr<CatalogEntry> CV2VCatalogSchema::LookupEntry(CatalogTransaction transaction,
                                                          const EntryLookupInfo &lookup_info) {
	if (lookup_info.GetCatalogType() == CatalogType::INDEX_ENTRY) {
		return ParentCatalog().Cast<CV2VirtualCatalog>().ResolveIndex(transaction, *this, lookup_info.GetEntryName());
	}
	if (!IsTableOrView(lookup_info.GetCatalogType())) {
		return nullptr;
	}
	return ParentCatalog().Cast<CV2VirtualCatalog>().ResolveTable(transaction, *this, lookup_info.GetEntryName(),
	                                                              lookup_info.GetAtClause());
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
	ParentCatalog().Cast<CV2VirtualCatalog>().ListTables(context, *this, type, callback);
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

void CV2VirtualCatalog::DropEntry(CatalogTransaction transaction, CatalogEntry &entry, bool cascade) {
	CV2VCatalogEntryDropInfo info(GetTransaction(transaction), cascade);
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
	case CatalogType::INDEX_ENTRY: {
		auto drop_cb = definition.index_drop_cb;
		check(drop_cb, "indexes");
		InvokeCatalogCallback(
		    transaction.GetContext(), [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
			    drop_cb(Convert(&info), Convert(this), Convert(&vcatalog_transaction), Convert(&entry), context, err);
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
		                      create_cb(Convert(&create_info), Convert(&schema_info), Convert(this),
		                                Convert(&create_info.transaction), context, err);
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
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name);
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
		ThrowNotSupported("Dropping entries other than tables and views");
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
	if (!IsTableEntry(*entry)) {
		throw CatalogException("Existing object %s is of type %s, trying to alter type %s", name,
		                       CatalogTypeToString(entry->type), CatalogTypeToString(CatalogType::TABLE_ENTRY));
	}
	auto &table = entry->Cast<CV2VCatalogTable>();
	// IF EXISTS and IF NOT EXISTS of a column are resolved against the columns of the table
	switch (info.alter_table_type) {
	case AlterTableType::RENAME_TABLE: {
		auto &rename = info.Cast<RenameTableInfo>();
		auto existing = ResolveTable(transaction, schema, rename.new_table_name.GetIdentifierName());
		if (existing) {
			throw CatalogException("Could not rename %s to %s: another entry with this name already exists!", name,
			                       rename.new_table_name);
		}
		break;
	}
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
	CV2VCatalogAlterInfo alter_info(info);
	auto &vcatalog_transaction = GetTransaction(transaction);
	InvokeCatalogCallback(transaction.GetContext(),
	                      [&](duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
		                      alter_cb(Convert(&alter_info), Convert(this), Convert(&vcatalog_transaction),
		                               Convert(entry.get()), context, err);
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
	CV2VCatalogEntryCreateInfo create_info(GetTransaction(transaction), name);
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
	                           vector<idx_t> columns_p, vector<idx_t> identity_p, vector<LogicalType> column_types_p)
	    : table(table), kind(kind), columns(std::move(columns_p)), identity(std::move(identity_p)),
	      column_types(std::move(column_types_p)) {
		D_ASSERT(column_types.size() == columns.size() + identity.size());
	}

	//! The column at a position of the sink chunk, as the API numbers it
	idx_t GetColumnIndex(idx_t position) const {
		CheckPosition(position);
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
	explicit CV2VCatalogModifyInfo(void *state) : state(state) {
	}

	void *state;
	optional_ptr<DataChunk> chunk;
	//! The chunk the sink callback reports the changed rows in, for a statement with RETURNING
	optional_ptr<DataChunk> returning_chunk;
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

class CV2VCatalogModifyGlobalState final : public GlobalSinkState {
public:
	//! The table modified: the one created, for a CREATE TABLE AS, and none when it created nothing
	optional_ptr<CV2VCatalogTable> table;
	//! Whether the modification began: the table of a CREATE TABLE AS created and the begin callback run
	bool begun = false;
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

	//! Begins nothing: sink states are made on any thread, concurrently with other pipelines of the statement, e.g. the
	//! other actions of a MERGE INTO. The first Sink or the Finalize begins the modification.
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		return make_uniq<CV2VCatalogModifyGlobalState>();
	}

	//! Creates the table of a CREATE TABLE AS and runs the begin callback
	void Begin(ClientContext &context, CV2VCatalogModifyGlobalState &result) const {
		result.begun = true;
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
			for (idx_t i = 0; i < modified->GetColumns().LogicalColumnCount(); i++) {
				table_columns.push_back(i);
			}
			if (table_columns.size() != source_columns.size()) {
				throw InvalidInputException("The table %s created for CREATE TABLE AS has %llu columns, but the query "
				                            "produces %llu.",
				                            modified->name, table_columns.size(), source_columns.size());
			}
		}
		vector<LogicalType> column_types;
		for (auto column : table_columns) {
			column_types.push_back(modified->GetColumn(LogicalIndex(column)).Type());
		}
		vector<idx_t> identity;
		for (idx_t i = 0; i < identity_columns.size(); i++) {
			identity.push_back(CV2RowIdentityIndex(modified->GetRowIdColumns()[i]));
			column_types.push_back(children[0].get().GetTypes()[identity_columns[i]]);
		}
		CV2VCatalogModifyBeginInfo info(*modified, kind, std::move(table_columns), std::move(identity),
		                                std::move(column_types));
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
		result.chunk.Initialize(Allocator::Get(context), result.sink_types);
		if (return_chunk) {
			vector<LogicalType> returning_types(types.size());
			for (idx_t i = 0; i < types.size(); i++) {
				returning_types[returning_positions[i]] = types[i];
			}
			result.returning_chunk.Initialize(Allocator::Get(context), returning_types);
			result.returned = make_uniq<ColumnDataCollection>(context, types);
		}
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &input_chunk, OperatorSinkInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2VCatalogModifyGlobalState>();
		if (!gstate.begun) {
			Begin(context.client, gstate);
		}
		auto count = input_chunk.size();
		if (count == 0 || !gstate.table) {
			return SinkResultType::NEED_MORE_INPUT;
		}
		auto &chunk = gstate.chunk;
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
		CV2VCatalogModifyInfo info(GetState(gstate.state));
		info.chunk = chunk;
		if (return_chunk) {
			gstate.returning_chunk.Reset();
			info.returning_chunk = gstate.returning_chunk;
		}
		auto &transaction = catalog.GetTransaction(catalog.GetCatalogTransaction(context.client));
		auto sink_cb = catalog.definition.modify_sink_cb;
		InvokeCatalogCallback(
		    context.client, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
			    sink_cb(ConvertToSinkInfo(&info), Convert(&catalog), Convert(&transaction),
			            Convert(static_cast<CatalogEntry *>(gstate.table.get())), callback_context, err);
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
		if (!gstate.begun) {
			Begin(context, gstate);
		}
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
		auto count = gstate.reported_row_count.IsValid() ? gstate.reported_row_count.GetIndex() : gstate.row_count;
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

void CV2VirtualCatalog::CheckModifiable(const char *statement) const {
	if (!definition.modify_begin_cb || !definition.modify_sink_cb) {
		throw NotImplementedException("%s is not supported in %s databases", statement, definition.name);
	}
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
	auto &result = planner
	                   .Make<PhysicalVCatalogModify>(op.types, op.estimated_cardinality, *this,
	                                                 DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT)
	                   .Cast<PhysicalVCatalogModify>();
	result.table = op.table.Cast<CV2VCatalogTable>();
	SetReturning(result, op.return_chunk);
	auto &left_out = op.storage_filled_columns;
	for (auto &column : op.table.GetColumns().Physical()) {
		// A column the statement leaves out and the backing store fills in is not sent
		if (std::find(left_out.begin(), left_out.end(), column.Physical()) != left_out.end()) {
			continue;
		}
		result.columns.push_back(column.Logical().index);
		result.source_columns.push_back(column.Physical().index);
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
			order.push_back(CV2RowIdentityIndex(entry.first));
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
	duckdb_yyjson::yyjson_mut_val *root;
	try {
		root = JsonSerializer::Serialize(*node, doc, true, true, false);
	} catch (...) {
		duckdb_yyjson::yyjson_mut_doc_free(doc);
		throw;
	}
	// frees the document
	CV2VCatalogQueryPushdownInfo info(JsonSerializer::WriteToString(doc, root), bound);
	auto &transaction = GetTransaction(GetCatalogTransaction(context));
	InvokeCatalogCallback(context, [&](duckdb_v2_context_handle callback_context, duckdb_v2_error_info_handle *err) {
		definition.query_pushdown_cb(Convert(&info), Convert(this), Convert(&transaction), callback_context, err);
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
	return WithErrorHandler(err, [&]() {
		auto &catalog_entry = *Convert(entry);
		if (catalog_entry.type == duckdb::CatalogType::INDEX_ENTRY) {
			*kind = DUCKDB_V2_VCATALOG_ENTRY_KIND_INDEX;
			return;
		}
		*kind = IsTableEntry(catalog_entry) ? DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE : DUCKDB_V2_VCATALOG_ENTRY_KIND_VIEW;
	});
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
			*sql = alter.default_sql.data();
			*sql_length = alter.default_sql.size();
		}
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

DUCKDB_V2_ERROR duckdb_v2_vcatalog_entry_create_get_name(duckdb_v2_vcatalog_entry_create_info_handle info,
                                                         const char **name, idx_t *name_length,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->name); });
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
			throw InvalidInputException("Unknown column value kind %d.", static_cast<int>(value));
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
