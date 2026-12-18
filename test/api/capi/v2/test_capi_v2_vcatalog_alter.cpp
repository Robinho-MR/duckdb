#include "test_capi_v2.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog alter tests: a database type with one table whose ALTER TABLE
// statements go to the table alter callback. The callback records what it is
// asked and rebuilds the table as it is after the alteration.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace vcatalog_alter {

struct Store {
	std::mutex lock;
	//! The name of the table and of its columns, all BIGINT
	std::string table_name = "t";
	std::vector<std::string> columns = {"a", "b"};
	//! Every alteration the callback was asked for
	std::vector<std::string> alterations;
	//! Whether the alter info refused what does not apply to the kind of alteration
	bool info_checks_passed = true;
	bool fail_alter = false;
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

void Begin(duckdb_v2_vcatalog_transaction_begin_info_handle, duckdb_v2_vcatalog_database_handle,
           duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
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

std::string Text(const char *text, idx_t length) {
	return std::string(text, length);
}

// Records the alteration, applies it to the store and rebuilds the table
void TableAlter(duckdb_v2_vcatalog_table_alter_info_handle info, duckdb_v2_vcatalog_database_handle database,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle table,
                duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	auto kind = DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_TABLE;
	const char *table_name = nullptr;
	idx_t table_name_length = 0;
	if (!state || duckdb_v2_vcatalog_table_alter_get_kind(info, &kind, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_entry_get_name(table, &table_name, &table_name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *state->store;
	std::lock_guard<std::mutex> guard(store.lock);
	if (store.fail_alter) {
		Fail(err, "the store refused the alteration");
		return;
	}
	const char *column = nullptr;
	idx_t column_length = 0;
	const char *new_name = nullptr;
	idx_t new_name_length = 0;
	auto has_column =
	    duckdb_v2_vcatalog_table_alter_get_column_name(info, &column, &column_length, nullptr) == DUCKDB_V2_ERROR_NONE;
	auto has_new_name =
	    duckdb_v2_vcatalog_table_alter_get_new_name(info, &new_name, &new_name_length, nullptr) == DUCKDB_V2_ERROR_NONE;
	duckdb_v2_logical_type_handle type = nullptr;
	auto has_type = duckdb_v2_vcatalog_table_alter_get_column_type(info, &type, nullptr) == DUCKDB_V2_ERROR_NONE;
	const char *default_sql = nullptr;
	idx_t default_length = 0;
	bool has_default = false;
	auto adds = duckdb_v2_vcatalog_table_alter_get_column_default(info, &default_sql, &default_length, &has_default,
	                                                              nullptr) == DUCKDB_V2_ERROR_NONE;
	std::string rendered = Text(table_name, table_name_length) + ": ";
	switch (kind) {
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_TABLE:
		store.info_checks_passed &= !has_column && has_new_name && !has_type && !adds;
		rendered += "rename to " + Text(new_name, new_name_length);
		store.table_name = Text(new_name, new_name_length);
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_COLUMN:
		store.info_checks_passed &= has_column && has_new_name && !has_type && !adds;
		rendered += "rename " + Text(column, column_length) + " to " + Text(new_name, new_name_length);
		std::replace(store.columns.begin(), store.columns.end(), Text(column, column_length),
		             Text(new_name, new_name_length));
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_ADD_COLUMN:
		store.info_checks_passed &= !has_column && has_new_name && has_type && adds;
		rendered += "add " + Text(new_name, new_name_length) + " " + (has_type ? Render(type) : "?");
		if (has_default) {
			rendered += " default " + Text(default_sql, default_length);
		}
		store.columns.push_back(Text(new_name, new_name_length));
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_DROP_COLUMN:
		store.info_checks_passed &= has_column && !has_new_name && !has_type && !adds;
		rendered += "drop " + Text(column, column_length);
		store.columns.erase(std::find(store.columns.begin(), store.columns.end(), Text(column, column_length)));
		break;
	default:
		rendered += "?";
		break;
	}
	duckdb_v2_logical_type_destroy(&type);
	store.alterations.push_back(rendered);
	BuildTable(context, *state, err);
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, Store &store, bool alterable) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	std::string_view name = "valter";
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
	if (alterable) {
		REQUIRE(duckdb_v2_vcatalog_set_table_alter_callback(vcatalog, TableAlter, nullptr) == DUCKDB_V2_ERROR_NONE);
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

struct AlterFixture {
	Store store;
	EnvFixture fx;

	explicit AlterFixture(bool alterable = true) {
		auto rc = duckdb_v2_connection_register_vcatalog(fx.conn, MakeVCatalog(fx.factory, store, alterable), nullptr);
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE valter)") == DUCKDB_V2_ERROR_NONE);
	}
};

TEST_CASE("V2 vcatalog alter: ALTER TABLE goes to the alter callback", "[capi_v2][vcatalog]") {
	AlterFixture f;
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "ALTER TABLE db.t ADD COLUMN c INTEGER DEFAULT 42") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t ADD COLUMN d VARCHAR") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t RENAME COLUMN a TO x") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t DROP COLUMN b") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t RENAME TO u") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.alterations == std::vector<std::string> {"t: add c INTEGER default 42", "t: add d VARCHAR",
	                                                         "t: rename a to x", "t: drop b", "t: rename to u"});
	REQUIRE(f.store.info_checks_passed);
	// The find callback hands out the table as it is now
	REQUIRE(Rows(conn, "SELECT column_name FROM duckdb_columns() WHERE database_name = 'db' AND table_name = 'u'") ==
	        3);
	REQUIRE(Rows(conn, "SELECT 1 FROM duckdb_columns() WHERE database_name = 'db' AND column_name = 'x'") == 1);
}

TEST_CASE("V2 vcatalog alter: DuckDB resolves IF EXISTS and IF NOT EXISTS", "[capi_v2][vcatalog]") {
	AlterFixture f;
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "ALTER TABLE IF EXISTS db.missing RENAME TO other") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t ADD COLUMN IF NOT EXISTS a BIGINT") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t DROP COLUMN IF EXISTS z") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.alterations.empty());
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.missing RENAME TO other"), "missing"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ADD COLUMN a BIGINT"), "already exists"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t DROP COLUMN z"), "does not have a column with name"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t RENAME COLUMN z TO y"), "does not have a column with name"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t RENAME COLUMN a TO b"), "already exists"));
	REQUIRE(RunSql(conn, "ALTER TABLE db.t DROP COLUMN b") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t DROP COLUMN a"), "only has one column remaining"));
	REQUIRE(f.store.alterations == std::vector<std::string> {"t: drop b"});
}

TEST_CASE("V2 vcatalog alter: what the callback cannot do fails", "[capi_v2][vcatalog]") {
	SECTION("other alterations are not supported") {
		AlterFixture f;
		auto conn = f.fx.conn;
		REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN a SET DEFAULT 1"), "not supported"));
		REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN a TYPE VARCHAR"), "not supported"));
		REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ADD COLUMN g AS (a + 1)"), "generated column"));
		REQUIRE(f.store.alterations.empty());
	}
	SECTION("an error of the callback fails the statement") {
		AlterFixture f;
		f.store.fail_alter = true;
		REQUIRE(Contains(ErrorText(f.fx.conn, "ALTER TABLE db.t RENAME TO u"), "the store refused the alteration"));
	}
	SECTION("without an alter callback, altering is not supported") {
		AlterFixture f(false);
		REQUIRE(Contains(ErrorText(f.fx.conn, "ALTER TABLE db.t RENAME TO u"),
		                 "Altering tables is not supported in valter databases"));
	}
	SECTION("the setter checks its arguments") {
		AlterFixture f;
		REQUIRE(duckdb_v2_vcatalog_set_table_alter_callback(nullptr, TableAlter, nullptr) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_table_alter_get_kind(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
	}
}

} // namespace vcatalog_alter

} // namespace test_capi_v2
