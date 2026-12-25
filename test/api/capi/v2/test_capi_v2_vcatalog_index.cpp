#include "test_capi_v2.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog index tests: a database type with one table whose CREATE INDEX
// and DROP INDEX statements go to the index callbacks. The callbacks record
// what they are asked, and keep the index entries they build.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace vcatalog_index {

struct Store {
	std::mutex lock;
	//! The name of the table and of its columns, all BIGINT
	std::string table_name = "t";
	std::vector<std::string> columns = {"a", "b"};
	//! Every index the create and drop callbacks were asked for
	std::vector<std::string> created;
	std::vector<std::string> dropped;
	//! Whether the entry and info functions refused what does not apply
	bool checks_passed = true;
	bool fail_create = false;
	//! Whether the table exists from the start, or is created by a CREATE TABLE
	bool table_exists = true;
	//! Whether the index create callback reports the entry it built, which is optional
	bool report_index = true;
	//! Whether the database has a schema create callback
	bool schema_create = true;
	//! Whether COPY FROM DATABASE into the database skips the entries it declines
	bool copy_skip_unsupported = false;
	//! The constraints the table was created with
	std::vector<std::string> table_constraints;
};

struct CatalogState {
	Store *store;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	duckdb_v2_vcatalog_scan_handle scan = nullptr;
	//! The indexes by name
	std::vector<std::pair<std::string, duckdb_v2_vcatalog_entry_handle>> indexes;
	//! The indexes dropped, alive until the database is detached
	std::vector<duckdb_v2_vcatalog_entry_handle> retired;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	for (auto &index : state->indexes) {
		duckdb_v2_vcatalog_entry_destroy(&index.second);
	}
	for (auto &index : state->retired) {
		duckdb_v2_vcatalog_entry_destroy(&index);
	}
	duckdb_v2_vcatalog_entry_destroy(&state->table);
	duckdb_v2_vcatalog_scan_destroy(&state->scan);
	duckdb_v2_vcatalog_schema_destroy(&state->schema);
	delete state;
}

void Fail(duckdb_v2_error_info_handle *err, std::string_view text,
          DUCKDB_V2_ERROR code = DUCKDB_V2_ERROR_INPUT_INVALID) {
	duckdb_v2_error_info_set_code(*err, code);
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

void Begin(duckdb_v2_vcatalog_transaction_begin_info_handle, duckdb_v2_vcatalog_database_handle,
           duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}

void Commit(duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_database_handle, duckdb_v2_context_handle,
            duckdb_v2_error_info_handle *) {
}

void Rollback(duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_database_handle, duckdb_v2_context_handle,
              duckdb_v2_error_info_handle *) {
}

// A scan that produces no rows: CREATE INDEX binds a scan of the table
void ScanExec(duckdb_v2_data_source_exec_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}

bool MakeScan(duckdb_v2_vcatalog_database_handle database, duckdb_v2_factory_handle factory, CatalogState &state,
              duckdb_v2_error_info_handle *err) {
	duckdb_v2_table_function_handle function = nullptr;
	duckdb_v2_data_source_handle source = nullptr;
	auto ok = duckdb_v2_table_function_create(factory, &function, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_data_source_create(factory, &source, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_data_source_set_exec_callback(source, ScanExec, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_table_function_set_data_source(function, source, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_vcatalog_scan_create(database, function, &state.scan, err) == DUCKDB_V2_ERROR_NONE;
	duckdb_v2_data_source_destroy(&source);
	duckdb_v2_table_function_destroy(&function);
	return ok;
}

// Builds the table t(a BIGINT, b BIGINT)
bool BuildTable(duckdb_v2_vcatalog_database_handle database, duckdb_v2_context_handle context, CatalogState &state,
                duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	auto &store = *state.store;
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    !MakeScan(database, factory, state, err) ||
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
	ok = ok && duckdb_v2_vcatalog_table_builder_set_scan(builder, state.scan, err) == DUCKDB_V2_ERROR_NONE;
	if (ok) {
		ok = duckdb_v2_vcatalog_table_builder_build(&builder, &state.table, err) == DUCKDB_V2_ERROR_NONE;
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
	return ok;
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
	return !state.store->table_exists || BuildTable(database, context, state, err);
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
	if (state->table && std::string_view(name, name_length) == state->store->table_name) {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->table, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		std::lock_guard<std::mutex> guard(state->store->lock);
		if (state->table) {
			duckdb_v2_vcatalog_table_list_add_entry(info, state->table, err);
		}
	}
}

// The store has the main schema only, which COPY FROM DATABASE finds before it calls this
void SchemaCreate(duckdb_v2_vcatalog_entry_create_info_handle, duckdb_v2_vcatalog_schema_create_info_handle,
                  duckdb_v2_vcatalog_database_handle, duckdb_v2_vcatalog_transaction_handle, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	Fail(err, "the store has a single schema", DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED);
}

// Creates the table of the store, which has the columns of the store whatever the statement asks for
void TableCreate(duckdb_v2_vcatalog_entry_create_info_handle info,
                 duckdb_v2_vcatalog_table_create_info_handle table_info, duckdb_v2_vcatalog_database_handle database,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle,
                 duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	const char *name = nullptr;
	idx_t name_length = 0;
	auto state = GetState(database, err);
	if (!state || duckdb_v2_vcatalog_entry_create_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	if (std::string_view(name, name_length).rfind("unsupported", 0) == 0) {
		// declines the table
		Fail(err, "the store cannot store this table", DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED);
		return;
	}
	if (state->table || std::string_view(name, name_length) != state->store->table_name) {
		Fail(err, "the store has a single table");
		return;
	}
	idx_t constraint_count = 0;
	if (duckdb_v2_vcatalog_table_create_get_constraint_count(table_info, &constraint_count, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < constraint_count; i++) {
		const char *sql = nullptr;
		idx_t sql_length = 0;
		if (duckdb_v2_vcatalog_table_create_get_constraint(table_info, i, &sql, &sql_length, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		state->store->table_constraints.emplace_back(sql, sql_length);
	}
	if (!BuildTable(database, context, *state, err)) {
		return;
	}
	state->store->table_exists = true;
	duckdb_v2_vcatalog_table_create_set_entry(table_info, state->table, err);
}

std::string Text(const char *text, idx_t length) {
	return std::string(text, length);
}

duckdb_v2_vcatalog_entry_handle FindIndex(CatalogState &state, const std::string &name) {
	for (auto &index : state.indexes) {
		if (index.first == name) {
			return index.second;
		}
	}
	return nullptr;
}

void IndexFind(duckdb_v2_vcatalog_index_find_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	const char *name = nullptr;
	idx_t name_length = 0;
	auto state = GetState(database, err);
	if (!state || duckdb_v2_vcatalog_index_find_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	auto index = FindIndex(*state, Text(name, name_length));
	if (index) {
		duckdb_v2_vcatalog_index_find_set_entry(info, index, err);
	}
}

void IndexList(duckdb_v2_vcatalog_index_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (!state) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	for (auto &index : state->indexes) {
		if (duckdb_v2_vcatalog_index_list_add_entry(info, index.second, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	// A table is not an index, and an index added twice is listed once
	if (!state->indexes.empty()) {
		state->store->checks_passed &=
		    duckdb_v2_vcatalog_index_list_add_entry(info, state->table, nullptr) != DUCKDB_V2_ERROR_NONE &&
		    duckdb_v2_vcatalog_index_list_add_entry(info, state->indexes[0].second, nullptr) == DUCKDB_V2_ERROR_NONE;
	}
}

// Records the index, and builds its entry from the CREATE INDEX statement the store would run
void IndexCreate(duckdb_v2_vcatalog_entry_create_info_handle info,
                 duckdb_v2_vcatalog_index_create_info_handle index_info, duckdb_v2_vcatalog_database_handle database,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle table, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	const char *name = nullptr;
	idx_t name_length = 0;
	bool unique = false;
	idx_t count = 0;
	if (!state || duckdb_v2_vcatalog_entry_create_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_index_create_is_unique(index_info, &unique, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_index_create_get_expression_count(index_info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *state->store;
	std::lock_guard<std::mutex> guard(store.lock);
	if (store.fail_create) {
		Fail(err, "the store refused the index");
		return;
	}
	if (!store.report_index) {
		store.created.push_back(std::string("CREATE ") + (unique ? "UNIQUE " : "") + "INDEX " +
		                        Text(name, name_length));
		return;
	}
	std::string expressions;
	for (idx_t i = 0; i < count; i++) {
		const char *sql = nullptr;
		idx_t sql_length = 0;
		if (duckdb_v2_vcatalog_index_create_get_expression(index_info, i, &sql, &sql_length, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		expressions += (i ? ", " : "") + Text(sql, sql_length);
	}
	const char *sql = nullptr;
	idx_t sql_length = 0;
	store.checks_passed &= duckdb_v2_vcatalog_index_create_get_expression(index_info, count, &sql, &sql_length,
	                                                                      nullptr) != DUCKDB_V2_ERROR_NONE;
	auto index_name = Text(name, name_length);
	auto statement = std::string("CREATE ") + (unique ? "UNIQUE " : "") + "INDEX " + index_name + " ON elsewhere.t(" +
	                 expressions + ")";
	store.created.push_back(statement);

	duckdb_v2_vcatalog_index_builder_handle builder = nullptr;
	duckdb_v2_vcatalog_entry_handle index = nullptr;
	// A builder takes a single CREATE INDEX, of columns of a table
	std::string_view select_sql = "SELECT 1";
	std::string_view missing_sql = "CREATE INDEX x ON t(missing)";
	auto schema = static_cast<duckdb_v2_vcatalog_schema_handle>(nullptr);
	store.checks_passed &=
	    duckdb_v2_vcatalog_index_builder_create(table, select_sql.data(), select_sql.size(), &builder, nullptr) !=
	        DUCKDB_V2_ERROR_NONE &&
	    !builder &&
	    duckdb_v2_vcatalog_index_builder_create(table, missing_sql.data(), missing_sql.size(), &builder, nullptr) !=
	        DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_entry_get_schema(table, &schema, nullptr) == DUCKDB_V2_ERROR_NONE && schema == state->schema;
	duckdb_v2_opaque index_state = {&store, nullptr, nullptr};
	if (duckdb_v2_vcatalog_index_builder_create(table, statement.data(), statement.size(), &builder, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_index_builder_set_state(builder, &index_state, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_index_builder_build(&builder, &index, err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_index_builder_destroy(&builder);
		return;
	}
	// What an index entry reports, and refuses
	auto kind = DUCKDB_V2_VCATALOG_ENTRY_KIND_TABLE;
	void *entry_state = nullptr;
	idx_t columns = 0;
	store.checks_passed &=
	    duckdb_v2_vcatalog_entry_get_kind(index, &kind, nullptr) == DUCKDB_V2_ERROR_NONE &&
	    kind == DUCKDB_V2_VCATALOG_ENTRY_KIND_INDEX &&
	    duckdb_v2_vcatalog_entry_get_state(index, &entry_state, nullptr) == DUCKDB_V2_ERROR_NONE &&
	    entry_state == &store &&
	    duckdb_v2_vcatalog_entry_get_column_count(index, &columns, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_index_create_set_entry(index_info, table, nullptr) != DUCKDB_V2_ERROR_NONE;
	state->indexes.emplace_back(index_name, index);
	duckdb_v2_vcatalog_index_create_set_entry(index_info, index, err);
}

void IndexDrop(duckdb_v2_vcatalog_entry_drop_info_handle, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle index, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	const char *name = nullptr;
	idx_t name_length = 0;
	if (!state || duckdb_v2_vcatalog_entry_get_name(index, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	state->store->dropped.push_back(Text(name, name_length));
	for (auto it = state->indexes.begin(); it != state->indexes.end(); it++) {
		if (it->second == index) {
			state->retired.push_back(index);
			state->indexes.erase(it);
			break;
		}
	}
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, Store &store, bool with_indexes) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	std::string_view name = "vindex";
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
	REQUIRE(duckdb_v2_vcatalog_set_table_create_callback(vcatalog, TableCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (store.schema_create) {
		REQUIRE(duckdb_v2_vcatalog_set_schema_create_callback(vcatalog, SchemaCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (with_indexes) {
		REQUIRE(duckdb_v2_vcatalog_set_index_find_callback(vcatalog, IndexFind, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_index_list_callback(vcatalog, IndexList, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_index_create_callback(vcatalog, IndexCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_index_drop_callback(vcatalog, IndexDrop, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (store.copy_skip_unsupported) {
		REQUIRE(duckdb_v2_vcatalog_set_copy_database_skip_unsupported(vcatalog, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_opaque data = {&store, nullptr, nullptr};
	REQUIRE(duckdb_v2_vcatalog_set_user_data(vcatalog, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	return vcatalog;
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

struct IndexFixture {
	Store store;
	EnvFixture fx;

	explicit IndexFixture(bool with_indexes = true, bool table_exists = true, bool copy_skip_unsupported = false,
	                      bool schema_create = true) {
		store.table_exists = table_exists;
		store.copy_skip_unsupported = copy_skip_unsupported;
		store.schema_create = schema_create;
		auto vcatalog = MakeVCatalog(fx.factory, store, with_indexes);
		auto rc = duckdb_v2_connection_register_vcatalog(fx.conn, vcatalog, nullptr);
		duckdb_v2_vcatalog_destroy(&vcatalog);
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vindex)") == DUCKDB_V2_ERROR_NONE);
	}
};

TEST_CASE("V2 vcatalog index: CREATE and DROP INDEX go to the index callbacks", "[capi_v2][vcatalog]") {
	IndexFixture f;
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "CREATE INDEX by_a ON db.t (a)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE UNIQUE INDEX by_both ON db.main.t (t.b, (a + b))") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.created == std::vector<std::string> {"CREATE INDEX by_a ON elsewhere.t(a)",
	                                                     "CREATE UNIQUE INDEX by_both ON elsewhere.t(b, (a + b))"});
	REQUIRE(f.store.checks_passed);
	// The indexes are listed as the entries were built: of the table they were built for, whatever the SQL names
	REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_indexes() WHERE database_name = 'db' AND table_name = 't'") == 2);
	REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_indexes() WHERE index_name = 'by_both' AND is_unique AND "
	                   "sql = 'CREATE UNIQUE INDEX by_both ON elsewhere.t(b, (a + b))'") == 1);
	REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_indexes() WHERE index_name = 'by_a' AND NOT is_unique") == 1);
	REQUIRE(f.store.checks_passed);

	REQUIRE(RunSql(conn, "DROP INDEX db.by_a") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.dropped == std::vector<std::string> {"by_a"});
	REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_indexes() WHERE database_name = 'db'") == 1);
}

TEST_CASE("V2 vcatalog index: DuckDB resolves IF EXISTS and IF NOT EXISTS", "[capi_v2][vcatalog]") {
	IndexFixture f;
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "CREATE INDEX i ON db.t (a)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE INDEX IF NOT EXISTS i ON db.t (b)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Contains(ErrorText(conn, "CREATE INDEX i ON db.t (b)"), "already exists"));
	REQUIRE(f.store.created.size() == 1);
	REQUIRE(RunSql(conn, "DROP INDEX IF EXISTS db.missing") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Contains(ErrorText(conn, "DROP INDEX db.missing"), "does not exist"));
	REQUIRE(f.store.dropped.empty());
	// An index is not a table, and a table not an index
	REQUIRE(Contains(ErrorText(conn, "SELECT * FROM db.i"), "does not exist"));
	REQUIRE(!ErrorText(conn, "DROP INDEX db.t").empty());
	REQUIRE(f.store.dropped.empty());
}

TEST_CASE("V2 vcatalog index: what the callbacks cannot do fails", "[capi_v2][vcatalog]") {
	SECTION("an error of the create callback fails the statement") {
		IndexFixture f;
		f.store.fail_create = true;
		REQUIRE(Contains(ErrorText(f.fx.conn, "CREATE INDEX i ON db.t (a)"), "the store refused the index"));
		REQUIRE(Rows(f.fx.conn, "SELECT 1 FROM duckdb_indexes() WHERE database_name = 'db'") == 0);
	}
	SECTION("an index of a column the table does not have is refused by DuckDB") {
		IndexFixture f;
		REQUIRE(!ErrorText(f.fx.conn, "CREATE INDEX i ON db.t (missing)").empty());
		REQUIRE(f.store.created.empty());
	}
	SECTION("without index callbacks, indexes are not supported and none are listed") {
		IndexFixture f(false);
		REQUIRE(Contains(ErrorText(f.fx.conn, "CREATE INDEX i ON db.t (a)"),
		                 "Creating indexes is not supported in vindex databases"));
		REQUIRE(Contains(ErrorText(f.fx.conn, "DROP INDEX db.i"), "does not exist"));
		REQUIRE(Rows(f.fx.conn, "SELECT 1 FROM duckdb_indexes() WHERE database_name = 'db'") == 0);
	}
	SECTION("the functions check their arguments") {
		IndexFixture f;
		REQUIRE(duckdb_v2_vcatalog_set_index_find_callback(nullptr, IndexFind, nullptr) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_index_builder_build(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_index_builder_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_index_create_is_unique(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 vcatalog index: COPY FROM DATABASE creates the indexes through the index callback",
          "[capi_v2][vcatalog]") {
	auto report_index = GENERATE(true, false);
	IndexFixture f(true, false);
	f.store.report_index = report_index;
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "ATTACH ':memory:' AS src") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE TABLE src.t (a BIGINT, b BIGINT)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE INDEX i ON src.t (a)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE UNIQUE INDEX u ON src.t (b, a)") == DUCKDB_V2_ERROR_NONE);
	// DuckDB builds no index storage of its own for a vcatalog table, and the entry is optional
	REQUIRE(ErrorText(conn, "COPY FROM DATABASE src TO db (SCHEMA)").empty());
	std::lock_guard<std::mutex> guard(f.store.lock);
	REQUIRE(f.store.table_exists);
	auto created = f.store.created;
	std::sort(created.begin(), created.end());
	if (report_index) {
		REQUIRE(created == std::vector<std::string> {"CREATE INDEX i ON elsewhere.t(a)",
		                                             "CREATE UNIQUE INDEX u ON elsewhere.t(b, a)"});
	} else {
		REQUIRE(created == std::vector<std::string> {"CREATE INDEX i", "CREATE UNIQUE INDEX u"});
	}
	REQUIRE(f.store.checks_passed);
}

TEST_CASE("V2 vcatalog index: an existing schema needs no schema create callback", "[capi_v2][vcatalog]") {
	IndexFixture f(true, false, false, false);
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "CREATE SCHEMA IF NOT EXISTS db.main") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Contains(ErrorText(conn, "CREATE SCHEMA db.main"), "already exists"));
	REQUIRE(Contains(ErrorText(conn, "CREATE SCHEMA db.other"), "Creating schemas is not supported"));
	REQUIRE(RunSql(conn, "ATTACH ':memory:' AS src") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE TABLE src.t (a BIGINT, b BIGINT)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE INDEX i ON src.t (a)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(ErrorText(conn, "COPY FROM DATABASE src TO db (SCHEMA)").empty());
	std::lock_guard<std::mutex> guard(f.store.lock);
	REQUIRE(f.store.table_exists);
	REQUIRE(f.store.created == std::vector<std::string> {"CREATE INDEX i ON elsewhere.t(a)"});
	REQUIRE(f.store.checks_passed);
}

TEST_CASE("V2 vcatalog index: the table a foreign key references gets its own constraints only",
          "[capi_v2][vcatalog]") {
	IndexFixture f(true, false);
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "ATTACH ':memory:' AS src") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE TABLE src.t (a BIGINT, b BIGINT, PRIMARY KEY (a, b))") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "CREATE TABLE src.child (a BIGINT, b BIGINT, FOREIGN KEY (a, b) REFERENCES src.t (a, b))") ==
	        DUCKDB_V2_ERROR_NONE);
	// t is created first, the store then refuses the second table
	REQUIRE(Contains(ErrorText(conn, "COPY FROM DATABASE src TO db (SCHEMA)"), "the store has a single table"));
	std::lock_guard<std::mutex> guard(f.store.lock);
	REQUIRE(f.store.table_constraints == std::vector<std::string> {"PRIMARY KEY(a, b)"});
}

//! Fills src with what the vindex database cannot store, and with the table t and its index
void FillCopySource(duckdb_v2_connection_handle conn) {
	const char *statements[] = {"ATTACH ':memory:' AS src",
	                            "CREATE SCHEMA src.other",
	                            "CREATE TABLE src.other.o (i BIGINT)",
	                            "CREATE INDEX oi ON src.other.o (i)",
	                            "CREATE SEQUENCE src.seq",
	                            "CREATE MACRO src.m(a) AS a + 1",
	                            "CREATE TYPE src.mood AS ENUM ('happy')",
	                            "CREATE TABLE src.t (a BIGINT, b BIGINT)",
	                            "CREATE INDEX i ON src.t (a)",
	                            "CREATE TABLE src.unsupported_t (a BIGINT)",
	                            "CREATE INDEX ui ON src.unsupported_t (a)",
	                            "CREATE VIEW src.v AS SELECT 42 AS x"};
	for (auto statement : statements) {
		REQUIRE(RunSql(conn, statement) == DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 vcatalog index: COPY FROM DATABASE skips what the database declines only when asked to",
          "[capi_v2][vcatalog]") {
	SECTION("by default the first entry the database cannot create fails the statement") {
		IndexFixture f(true, false);
		FillCopySource(f.fx.conn);
		REQUIRE(!ErrorText(f.fx.conn, "COPY FROM DATABASE src TO db (SCHEMA)").empty());
		REQUIRE(f.store.created.empty());
	}
	SECTION("with skipping, each declined entry is skipped with a warning") {
		IndexFixture f(true, false, true);
		auto conn = f.fx.conn;
		FillCopySource(conn);
		REQUIRE(RunSql(conn, "CALL enable_logging(level = 'warning', storage = 'memory')") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(ErrorText(conn, "COPY FROM DATABASE src TO db (SCHEMA)").empty());
		{
			std::lock_guard<std::mutex> guard(f.store.lock);
			REQUIRE(f.store.created == std::vector<std::string> {"CREATE INDEX i ON elsewhere.t(a)"});
		}
		// the entries of the skipped schema and the index of the skipped table have no warning of their own
		REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_logs() WHERE message LIKE 'COPY FROM DATABASE:%'") == 6);
		const char *expected[] = {
		    "COPY FROM DATABASE: skipped schema \"other\": the store has a single schema",
		    "COPY FROM DATABASE: skipped sequence \"seq\": Creating sequences is not supported in vindex databases",
		    "COPY FROM DATABASE: skipped macro \"m\": Creating % is not supported in vindex databases",
		    "COPY FROM DATABASE: skipped type \"mood\": Creating types is not supported in vindex databases",
		    "COPY FROM DATABASE: skipped table \"unsupported_t\": the store cannot store this table",
		    "COPY FROM DATABASE: skipped view \"v\": Creating views is not supported in vindex databases"};
		// the messages of DuckDB's own refusals are matched loosely
		for (auto message : expected) {
			INFO(message);
			REQUIRE(Rows(conn, std::string("SELECT 1 FROM duckdb_logs() WHERE message LIKE '") + message + "'") == 1);
		}
		// copying the data skips the tables the database does not have
		REQUIRE(RunSql(conn, "CALL truncate_duckdb_logs()") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(conn, "ATTACH ':memory:' AS src2") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(conn, "CREATE SCHEMA src2.other") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(conn, "CREATE TABLE src2.other.o (i BIGINT)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(conn, "CREATE TABLE src2.missing_t (i BIGINT)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(ErrorText(conn, "COPY FROM DATABASE src2 TO db (DATA)").empty());
		REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_logs() WHERE message LIKE 'COPY FROM DATABASE:%'") == 1);
		REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_logs() WHERE message = 'COPY FROM DATABASE: skipped the rows of table "
		                   "\"missing_t\": the table does not exist in the target database'") == 1);
	}
	SECTION("with skipping, other errors still fail the statement") {
		IndexFixture f(true, false, true);
		f.store.fail_create = true;
		REQUIRE(RunSql(f.fx.conn, "ATTACH ':memory:' AS src") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(f.fx.conn, "CREATE TABLE src.t (a BIGINT, b BIGINT)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(f.fx.conn, "CREATE INDEX i ON src.t (a)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Contains(ErrorText(f.fx.conn, "COPY FROM DATABASE src TO db (SCHEMA)"), "the store refused the index"));
	}
	SECTION("the setter checks its arguments") {
		REQUIRE(duckdb_v2_vcatalog_set_copy_database_skip_unsupported(nullptr, true, nullptr) != DUCKDB_V2_ERROR_NONE);
	}
}

} // namespace vcatalog_index

} // namespace test_capi_v2
