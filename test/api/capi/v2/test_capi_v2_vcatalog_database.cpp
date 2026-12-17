#include "test_capi_v2.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog database access tests: table functions that find a database
// attached with a vcatalog and reach its transaction, and that tell DuckDB
// what their statement returns and which databases they access.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace vcatalog_database {

struct Store {
	std::mutex lock;
	//! The name of the table and of its columns, all BIGINT
	std::string table_name = "t";
	std::vector<std::string> columns = {"a", "b"};
	//! What the probe function saw, one entry per bind
	std::vector<std::string> probes;
	idx_t begins = 0;
};

struct CatalogState {
	Store *store;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	//! The tables replaced by an alteration, alive until the database is detached
	std::vector<duckdb_v2_vcatalog_entry_handle> retired;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	duckdb_v2_vcatalog_entry_destroy(&state->table);
	for (auto &table : state->retired) {
		duckdb_v2_vcatalog_entry_destroy(&table);
	}
	duckdb_v2_vcatalog_schema_destroy(&state->schema);
	delete state;
}

void Fail(duckdb_v2_error_info_handle *err, std::string_view text) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, text.data(), text.size());
}

CatalogState *GetState(duckdb_v2_vcatalog_database_handle database, duckdb_v2_error_info_handle *err) {
	void *state = nullptr;
	if (duckdb_v2_vcatalog_database_get_catalog_state(database, &state, err) != DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	return static_cast<CatalogState *>(state);
}

void Attach(duckdb_v2_vcatalog_attach_info_handle info, duckdb_v2_vcatalog_database_handle database,
            duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_vcatalog_database_get_user_data(database, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque state = {new CatalogState {static_cast<Store *>(user_data)}, DestroyCatalogState, nullptr};
	if (duckdb_v2_vcatalog_attach_set_catalog_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		DestroyCatalogState(state.ptr);
	}
}

// The transaction state is the store itself, so that the probe recognizes it
void Begin(duckdb_v2_vcatalog_transaction_begin_info_handle info, duckdb_v2_vcatalog_database_handle database,
           duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (!state) {
		return;
	}
	state->store->begins++;
	duckdb_v2_opaque transaction_state = {state->store, nullptr, nullptr};
	duckdb_v2_vcatalog_transaction_begin_set_transaction_state(info, &transaction_state, err);
}

void Commit(duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_database_handle, duckdb_v2_context_handle,
            duckdb_v2_error_info_handle *) {
}

void Rollback(duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_database_handle, duckdb_v2_context_handle,
              duckdb_v2_error_info_handle *) {
}

// Builds the table as the store describes it
bool BuildTable(duckdb_v2_context_handle context, CatalogState &state, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	auto &store = *state.store;
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_builder_create(state.schema, store.table_name.data(), store.table_name.size(),
	                                            &builder, err) != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	auto bigint = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto ok = true;
	for (auto &column : store.columns) {
		ok = ok && duckdb_v2_vcatalog_table_builder_add_column(builder, column.data(), column.size(), bigint, err) ==
		               DUCKDB_V2_ERROR_NONE;
	}
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	if (ok) {
		ok = duckdb_v2_vcatalog_table_builder_build(&builder, &table, err) == DUCKDB_V2_ERROR_NONE;
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
	if (!ok) {
		return false;
	}
	if (state.table) {
		state.retired.push_back(state.table);
	}
	state.table = table;
	return true;
}

bool EnsureCatalog(duckdb_v2_vcatalog_database_handle database, duckdb_v2_context_handle context, CatalogState &state,
                   duckdb_v2_error_info_handle *err) {
	if (state.schema) {
		return true;
	}
	duckdb_v2_vcatalog_schema_builder_handle builder = nullptr;
	std::string_view main_name = "main";
	if (duckdb_v2_vcatalog_schema_builder_create(database, main_name.data(), main_name.size(), &builder, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_schema_builder_build(&builder, &state.schema, err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_schema_builder_destroy(&builder);
		return false;
	}
	return BuildTable(context, state, err);
}

void SchemaFind(duckdb_v2_vcatalog_schema_find_info_handle info, duckdb_v2_vcatalog_database_handle database,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	const char *name = nullptr;
	idx_t name_length = 0;
	auto state = GetState(database, err);
	if (!state || duckdb_v2_vcatalog_schema_find_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	if (std::string_view(name, name_length) != "main" || !EnsureCatalog(database, context, *state, err)) {
		return;
	}
	duckdb_v2_vcatalog_schema_find_set_schema(info, state->schema, err);
}

void SchemaList(duckdb_v2_vcatalog_schema_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (!state) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	if (EnsureCatalog(database, context, *state, err)) {
		duckdb_v2_vcatalog_schema_list_add_schema(info, state->schema, err);
	}
}

void TableFind(duckdb_v2_vcatalog_table_find_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	const char *name = nullptr;
	idx_t name_length = 0;
	auto state = GetState(database, err);
	if (!state || duckdb_v2_vcatalog_table_find_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	if (std::string_view(name, name_length) == state->store->table_name) {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->table, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		std::lock_guard<std::mutex> guard(state->store->lock);
		duckdb_v2_vcatalog_table_list_add_entry(info, state->table, err);
	}
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, Store &store) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	std::string_view name = "vdb";
	REQUIRE(duckdb_v2_vcatalog_create(factory, &vcatalog, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_name(vcatalog, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_attach_callback(vcatalog, Attach, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_transaction_begin_callback(vcatalog, Begin, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_transaction_commit_callback(vcatalog, Commit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_transaction_rollback_callback(vcatalog, Rollback, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_schema_find_callback(vcatalog, SchemaFind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_schema_list_callback(vcatalog, SchemaList, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_find_callback(vcatalog, TableFind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_list_callback(vcatalog, TableList, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque data = {&store, nullptr, nullptr};
	REQUIRE(duckdb_v2_vcatalog_set_user_data(vcatalog, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	return vcatalog;
}

//! The store of the probes, which run outside of the vcatalog
Store *probe_store = nullptr;

bool ArgText(duckdb_v2_function_bind_info_handle info, idx_t index, std::string &result,
             duckdb_v2_error_info_handle *err) {
	duckdb_v2_value_handle value = nullptr;
	const char *text = nullptr;
	idx_t length = 0;
	auto ok = duckdb_v2_function_bind_get_arg_value(info, index, &value, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_value_get_varchar(value, &text, &length, err) == DUCKDB_V2_ERROR_NONE;
	if (ok) {
		result.assign(text, length);
	}
	duckdb_v2_value_destroy(&value);
	return ok;
}

bool AddBigintColumn(duckdb_v2_table_function_bind_info_handle result, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_logical_type_handle bigint = nullptr;
	std::string_view name = "n";
	auto ok = duckdb_v2_context_get_factory(context, &factory, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, nullptr, nullptr,
	                                                nullptr, 0, &bigint, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_table_function_bind_add_result_column(result, name.data(), name.size(), bigint, err) ==
	              DUCKDB_V2_ERROR_NONE;
	duckdb_v2_logical_type_destroy(&bigint);
	return ok;
}

// probe(database, mode): finds the vdb database `database` and records what its transaction looks like. With mode
// 'write' it asks for the transaction as a writer.
void ProbeBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
               duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	std::string name;
	std::string mode;
	if (!ArgText(info, 0, name, err) || !ArgText(info, 1, mode, err) || !AddBigintColumn(result, context, err)) {
		return;
	}
	std::string record = name + ":";
	duckdb_v2_vcatalog_database_handle database = nullptr;
	std::string_view type = "vdb";
	if (duckdb_v2_vcatalog_database_find(context, type.data(), type.size(), name.data(), name.size(), &database, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!database) {
		probe_store->probes.push_back(record + " none");
		return;
	}
	bool auto_commit = false;
	bool modifies_before = false;
	bool modifies_after = false;
	void *state = nullptr;
	if (duckdb_v2_context_is_auto_commit(context, &auto_commit, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_database_transaction_modifies(database, context, &modifies_before, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_database_get_transaction_state(database, context, mode == "write", &state, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_database_transaction_modifies(database, context, &modifies_after, err) !=
	        DUCKDB_V2_ERROR_NONE) {
		return;
	}
	record += auto_commit ? " auto" : " explicit";
	record += modifies_before ? " writing" : " reading";
	record += state == probe_store ? " state" : " other";
	record += modifies_after ? " writing" : " reading";
	probe_store->probes.push_back(record);
}

// One row with the value 7
struct OneRow {
	bool done = false;
};

void DeleteOneRow(void *ptr) {
	delete static_cast<OneRow *>(ptr);
}

void OneRowInit(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque state = {new OneRow(), DeleteOneRow, nullptr};
	duckdb_v2_data_source_init_global_set_global_state(info, &state, err);
}

void OneRowExec(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                duckdb_v2_error_info_handle *err) {
	void *global = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vec = nullptr;
	void *raw = nullptr;
	if (duckdb_v2_data_source_exec_get_global_state(info, &global, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &state = *static_cast<OneRow *>(global);
	if (state.done) {
		return;
	}
	state.done = true;
	static_cast<int64_t *>(raw)[0] = 7;
	duckdb_v2_vector_set_size(vec, 1, err);
}

// outcome(kind): a single row of 7, returned as the statement result `kind` says
void ResultBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
                duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	std::string kind;
	if (!ArgText(info, 0, kind, err) || !AddBigintColumn(result, context, err)) {
		return;
	}
	auto statement_result = kind == "changed"   ? DUCKDB_V2_TABLE_STATEMENT_RESULT_CHANGED_ROWS
	                        : kind == "nothing" ? DUCKDB_V2_TABLE_STATEMENT_RESULT_NOTHING
	                        : kind == "invalid" ? static_cast<DUCKDB_V2_TABLE_STATEMENT_RESULT>(42)
	                                            : DUCKDB_V2_TABLE_STATEMENT_RESULT_QUERY_RESULT;
	duckdb_v2_table_function_bind_set_statement_result(result, statement_result, err);
}

// touch(database, access): registers that the call reads, writes or alters `database`
void TouchBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
               duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	std::string name;
	std::string access_name;
	if (!ArgText(info, 0, name, err) || !ArgText(info, 1, access_name, err) || !AddBigintColumn(result, context, err)) {
		return;
	}
	auto access = access_name == "write"   ? DUCKDB_V2_TABLE_DATABASE_ACCESS_MODIFY_DATA
	              : access_name == "alter" ? DUCKDB_V2_TABLE_DATABASE_ACCESS_ALTER_CATALOG
	              : access_name == "read"  ? DUCKDB_V2_TABLE_DATABASE_ACCESS_READ
	                                       : static_cast<DUCKDB_V2_TABLE_DATABASE_ACCESS>(42);
	duckdb_v2_table_function_bind_register_database_access(result, name.data(), name.size(), access, err);
}

void RegisterFunction(EnvFixture &fx, std::string_view name, duckdb_v2_table_function_bind_callback_fn bind,
                      idx_t parameters) {
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	duckdb_v2_table_function_handle function = nullptr;
	duckdb_v2_function_signature_handle signature = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_get_signature(function, &signature, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *parameter_names[] = {"a", "b"};
	for (idx_t i = 0; i < parameters; i++) {
		REQUIRE(duckdb_v2_function_signature_add_parameter(signature, parameter_names[i], 1, varchar, nullptr,
		                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_table_function_set_bind_callback(function, bind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(function), OneRowInit, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(function), OneRowExec, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&function);
	duckdb_v2_logical_type_destroy(&varchar);
}

std::string ErrorText(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE && status != DUCKDB_V2_RESULT_STEP_STATUS_FINISHED) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		duckdb_v2_data_chunk_destroy(&chunk);
		if (rc == DUCKDB_V2_ERROR_NONE && status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	duckdb_v2_result_destroy(&result);
	std::string message;
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		if (duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE) {
			message.assign(text, text_length);
		}
	}
	duckdb_v2_error_info_destroy(&err);
	return message;
}

idx_t Rows(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto count = DrainRowCount(result);
	duckdb_v2_result_destroy(&result);
	return count;
}

bool Contains(const std::string &text, std::string_view part) {
	return text.find(part) != std::string::npos;
}

DUCKDB_V2_RESULT_TYPE ResultType(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	DrainRowCount(result);
	auto type = DUCKDB_V2_RESULT_TYPE_QUERY_RESULT;
	REQUIRE(duckdb_v2_result_get_result_type(result, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_result_destroy(&result);
	return type;
}

struct DatabaseFixture {
	Store store;
	Store other_store;
	EnvFixture fx;

	DatabaseFixture() {
		probe_store = &store;
		auto vcatalog = MakeVCatalog(fx.factory, store);
		auto rc = duckdb_v2_connection_register_vcatalog(fx.conn, vcatalog, nullptr);
		duckdb_v2_vcatalog_destroy(&vcatalog);
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vdb)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'y' AS db2 (TYPE vdb)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH ':memory:' AS plain") == DUCKDB_V2_ERROR_NONE);
		RegisterFunction(fx, "probe", ProbeBind, 2);
		RegisterFunction(fx, "outcome", ResultBind, 1);
		RegisterFunction(fx, "touch", TouchBind, 2);
	}
	~DatabaseFixture() {
		probe_store = nullptr;
	}
};

TEST_CASE("V2 vcatalog database: a function finds a database and reaches its transaction", "[capi_v2][vcatalog]") {
	DatabaseFixture f;
	auto conn = f.fx.conn;
	REQUIRE(Rows(conn, "SELECT * FROM probe('db', 'read')") == 1);
	REQUIRE(Rows(conn, "SELECT * FROM probe('missing', 'read')") == 1);
	REQUIRE(Rows(conn, "SELECT * FROM probe('plain', 'read')") == 1);
	REQUIRE(f.store.probes ==
	        std::vector<std::string> {"db: auto reading state reading", "missing: none", "plain: none"});
	REQUIRE(f.store.begins == 1);

	// Asked for as a writer, the transaction writes to the database from then on
	f.store.probes.clear();
	REQUIRE(RunSql(conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(conn, "SELECT * FROM probe('db', 'write')") == 1);
	REQUIRE(Rows(conn, "SELECT * FROM probe('db', 'read')") == 1);
	REQUIRE(Contains(ErrorText(conn, "SELECT * FROM probe('db2', 'write')"), "write to"));
	REQUIRE(RunSql(conn, "ROLLBACK") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.probes ==
	        std::vector<std::string> {"db: explicit reading state writing", "db: explicit writing state writing"});

	// A read-only transaction cannot write
	REQUIRE(RunSql(conn, "BEGIN TRANSACTION READ ONLY") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(!ErrorText(conn, "SELECT * FROM probe('db', 'write')").empty());
	REQUIRE(RunSql(conn, "ROLLBACK") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 vcatalog database: a function sets what its statement returns", "[capi_v2][vcatalog]") {
	DatabaseFixture f;
	auto conn = f.fx.conn;
	REQUIRE(Rows(conn, "CALL outcome('rows')") == 1);
	REQUIRE(ResultType(conn, "CALL outcome('rows')") == DUCKDB_V2_RESULT_TYPE_QUERY_RESULT);
	REQUIRE(ResultType(conn, "CALL outcome('nothing')") == DUCKDB_V2_RESULT_TYPE_NOTHING);
	REQUIRE(ResultType(conn, "FROM outcome('changed')") == DUCKDB_V2_RESULT_TYPE_CHANGED_ROWS);
	duckdb_v2_result_handle changed = nullptr;
	REQUIRE(Query(conn, "CALL outcome('changed')", &changed) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(DrainChangedRows(changed) == 7);
	duckdb_v2_result_destroy(&changed);
	// In a larger query, the function produces its rows
	REQUIRE(Rows(conn, "SELECT * FROM outcome('nothing'), range(3)") == 3);
	REQUIRE(Contains(ErrorText(conn, "CALL outcome('invalid')"), "not a statement result"));
}

TEST_CASE("V2 vcatalog database: a function registers the databases it accesses", "[capi_v2][vcatalog]") {
	DatabaseFixture f;
	auto conn = f.fx.conn;
	REQUIRE(Rows(conn, "SELECT * FROM touch('plain', 'read')") == 1);
	REQUIRE(Rows(conn, "SELECT * FROM touch('plain', 'write')") == 1);
	REQUIRE(Contains(ErrorText(conn, "SELECT * FROM touch('missing', 'read')"), "missing"));
	REQUIRE(Contains(ErrorText(conn, "SELECT * FROM touch('plain', 'other')"), "not a database access"));
	// DuckDB checks the transaction against what the function accesses
	REQUIRE(RunSql(conn, "BEGIN TRANSACTION READ ONLY") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(conn, "SELECT * FROM touch('plain', 'read')") == 1);
	REQUIRE(!ErrorText(conn, "SELECT * FROM touch('plain', 'write')").empty());
	REQUIRE(RunSql(conn, "ROLLBACK") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(conn, "SELECT * FROM touch('plain', 'write')") == 1);
	REQUIRE(Contains(ErrorText(conn, "SELECT * FROM touch('memory', 'alter')"), "write to"));
	REQUIRE(RunSql(conn, "ROLLBACK") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 vcatalog database: the functions check their arguments", "[capi_v2][vcatalog]") {
	DatabaseFixture f;
	duckdb_v2_vcatalog_database_handle database = nullptr;
	bool flag = false;
	void *state = nullptr;
	REQUIRE(duckdb_v2_vcatalog_database_find(nullptr, "vdb", 3, "db", 2, &database, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_database_transaction_modifies(nullptr, nullptr, &flag, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_database_get_transaction_state(nullptr, nullptr, false, &state, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_context_is_auto_commit(nullptr, &flag, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_bind_set_statement_result(nullptr, DUCKDB_V2_TABLE_STATEMENT_RESULT_NOTHING,
	                                                           nullptr) != DUCKDB_V2_ERROR_NONE);
}

} // namespace vcatalog_database

} // namespace test_capi_v2
