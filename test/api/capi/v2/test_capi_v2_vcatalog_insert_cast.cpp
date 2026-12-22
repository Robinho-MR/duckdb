#include "test_capi_v2.hpp"

#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog insert cast tests: a database type with a STRUCT column whose
// written values keep their own type, and an insert cast callback that fills
// in the field a statement leaves out. The tables have no rows; the sink
// records what it receives.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

// Named, so the unity build does not mix these helpers with those of the other vcatalog tests.
namespace vcatalog_insert_cast {

enum class CastMode { FILL_FIELDS, NO_EXPRESSION, UNKNOWN_FUNCTION, FAIL };

struct CastStore {
	std::mutex lock;
	CastMode mode = CastMode::FILL_FIELDS;
	//! Every call of the insert cast callback: the column, the source type and the default
	std::vector<std::string> calls;
	//! Every row the sink received, its values joined by '|'
	std::vector<std::string> rows;
	//! Whether the info refused SQL that is not a single expression
	bool parse_checked = true;
	//! Whether the builder refused a column out of bounds
	bool builder_checked = false;
};

struct CatalogState {
	CastStore *store;
	duckdb_v2_vcatalog_scan_handle scan = nullptr;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	//! "flagged" has an insert cast on its column s, "plain" does not
	duckdb_v2_vcatalog_entry_handle flagged = nullptr;
	duckdb_v2_vcatalog_entry_handle plain = nullptr;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	duckdb_v2_vcatalog_scan_destroy(&state->scan);
	duckdb_v2_vcatalog_entry_destroy(&state->flagged);
	duckdb_v2_vcatalog_entry_destroy(&state->plain);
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

//! The two-call text protocol without assertions, for use inside callbacks
template <class CALL>
std::string TextOf(CALL call) {
	idx_t length = 0;
	if (call(nullptr, 0, &length) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	std::vector<char> buffer(length + 1);
	if (call(buffer.data(), buffer.size(), &length) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	return std::string(buffer.data(), length);
}

void Attach(duckdb_v2_vcatalog_attach_info_handle info, duckdb_v2_vcatalog_database_handle database,
            duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_vcatalog_database_get_user_data(database, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque state = {new CatalogState {static_cast<CastStore *>(user_data)}, DestroyCatalogState, nullptr};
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

//! The tables have no rows: the scan ends at once
void ScanExec(duckdb_v2_data_source_exec_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}

duckdb_v2_vcatalog_entry_handle BuildTable(duckdb_v2_factory_handle factory, CatalogState &state, std::string_view name,
                                           bool insert_cast, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	if (duckdb_v2_vcatalog_table_builder_create(state.schema, name.data(), name.size(), &builder, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	duckdb_v2_logical_type_handle bigint = nullptr;
	duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, nullptr, nullptr, nullptr, 0,
	                                      &bigint, nullptr);
	auto structure =
	    MakeStructType(factory, {"a", "b"}, {DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER});
	std::string_view id = "id";
	std::string_view s = "s";
	std::string_view s_default = "NULL";
	auto rc = duckdb_v2_vcatalog_table_builder_add_column(builder, id.data(), id.size(), bigint, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_add_column(builder, s.data(), s.size(), structure, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_column_default(builder, 1, s_default.data(), s_default.size(), err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE && insert_cast) {
		state.store->builder_checked =
		    duckdb_v2_vcatalog_table_builder_set_column_insert_cast(builder, 2, true, nullptr) !=
		        DUCKDB_V2_ERROR_NONE &&
		    duckdb_v2_vcatalog_table_builder_set_column_insert_cast(nullptr, 1, true, nullptr) != DUCKDB_V2_ERROR_NONE;
		rc = duckdb_v2_vcatalog_table_builder_set_column_insert_cast(builder, 1, true, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_row_id(builder, true, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_scan(builder, state.scan, err);
	}
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	if (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_table_builder_build(&builder, &table, err);
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_logical_type_destroy(&structure);
	return table;
}

bool EnsureCatalog(duckdb_v2_vcatalog_database_handle database, duckdb_v2_context_handle context, CatalogState &state,
                   duckdb_v2_error_info_handle *err) {
	if (state.schema) {
		return true;
	}
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_vcatalog_schema_builder_handle builder = nullptr;
	duckdb_v2_table_function_handle function = nullptr;
	duckdb_v2_data_source_handle source = nullptr;
	std::string_view main_name = "main";
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_schema_builder_create(database, main_name.data(), main_name.size(), &builder, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_schema_builder_build(&builder, &state.schema, err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_schema_builder_destroy(&builder);
		return false;
	}
	auto rc = duckdb_v2_table_function_create(factory, &function, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_data_source_create(factory, &source, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_data_source_set_exec_callback(source, ScanExec, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_table_function_set_data_source(function, source, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_table_function_set_projection_pushdown(function, true, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_scan_create(database, function, &state.scan, err);
	}
	duckdb_v2_data_source_destroy(&source);
	duckdb_v2_table_function_destroy(&function);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	state.flagged = BuildTable(factory, state, "flagged", true, err);
	if (!state.flagged) {
		return false;
	}
	state.plain = BuildTable(factory, state, "plain", false, err);
	return state.plain != nullptr;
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
	auto table_name = std::string_view(name, name_length);
	if (table_name == "flagged") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->flagged, err);
	} else if (table_name == "plain") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->plain, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state && duckdb_v2_vcatalog_table_list_add_entry(info, state->flagged, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_table_list_add_entry(info, state->plain, err);
	}
}

void ModifyBegin(duckdb_v2_vcatalog_table_modify_begin_info_handle, duckdb_v2_vcatalog_database_handle,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *) {
}

void ModifySink(duckdb_v2_vcatalog_table_modify_sink_info_handle info, duckdb_v2_vcatalog_database_handle database,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	duckdb_v2_data_chunk_handle chunk = nullptr;
	idx_t size = 0;
	idx_t column_count = 0;
	if (!state || duckdb_v2_vcatalog_table_modify_sink_get_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_size(chunk, &size, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector_count(chunk, &column_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	for (idx_t r = 0; r < size; r++) {
		std::string row;
		for (idx_t c = 0; c < column_count; c++) {
			duckdb_v2_vector_handle vec = nullptr;
			duckdb_v2_value_handle value = nullptr;
			if (duckdb_v2_data_chunk_get_vector(chunk, c, &vec, err) != DUCKDB_V2_ERROR_NONE ||
			    duckdb_v2_vector_get_value(vec, r, &value, err) != DUCKDB_V2_ERROR_NONE) {
				return;
			}
			row += (c ? "|" : "") + TextOf([&](char *buffer, idx_t capacity, idx_t *length) {
				       return duckdb_v2_value_to_string(value, buffer, capacity, length, nullptr);
			       });
			duckdb_v2_value_destroy(&value);
		}
		state->store->rows.push_back(row);
	}
}

void InsertCast(duckdb_v2_vcatalog_insert_cast_info_handle info, duckdb_v2_vcatalog_database_handle database,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                idx_t column, duckdb_v2_logical_type_handle source_type, const char *default_sql,
                idx_t default_sql_length, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (!state) {
		return;
	}
	auto type = TextOf([&](char *buffer, idx_t capacity, idx_t *length) {
		return duckdb_v2_logical_type_to_text(source_type, buffer, capacity, length, nullptr);
	});
	auto column_default = default_sql ? std::string(default_sql, default_sql_length) : std::string("<none>");
	std::lock_guard<std::mutex> guard(state->store->lock);
	auto &store = *state->store;
	store.calls.push_back(std::to_string(column) + " " + type + " " + column_default);
	std::string_view two_expressions = "1, 2";
	if (duckdb_v2_vcatalog_insert_cast_set_expression(info, two_expressions.data(), two_expressions.size(), nullptr) ==
	    DUCKDB_V2_ERROR_NONE) {
		store.parse_checked = false;
	}
	std::string sql;
	switch (store.mode) {
	case CastMode::FILL_FIELDS:
		// Only a STRUCT of the field a gets the field b filled in; NULL stays NULL
		if (type != "STRUCT(a INTEGER)") {
			return;
		}
		sql = "CASE WHEN __input IS NULL THEN NULL ELSE {'a': __input.a, 'b': 5} END";
		break;
	case CastMode::NO_EXPRESSION:
		return;
	case CastMode::UNKNOWN_FUNCTION:
		sql = "no_such_function(__input)";
		break;
	case CastMode::FAIL:
		Fail(err, "the store refused the insert cast");
		return;
	}
	duckdb_v2_vcatalog_insert_cast_set_expression(info, sql.data(), sql.size(), err);
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, std::string_view name, CastStore &store,
                                       bool with_callback) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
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
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_begin_callback(vcatalog, ModifyBegin, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_sink_callback(vcatalog, ModifySink, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_callback) {
		REQUIRE(duckdb_v2_vcatalog_set_table_insert_cast_callback(vcatalog, InsertCast, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_vcatalog_set_table_insert_cast_callback(nullptr, InsertCast, nullptr) != DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque data = {&store, nullptr, nullptr};
	REQUIRE(duckdb_v2_vcatalog_set_user_data(vcatalog, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	return vcatalog;
}

//! The rows the statement wrote, joined by ' ', or its error text
std::string Outcome(duckdb_v2_connection_handle conn, CastStore &store, std::string_view sql) {
	{
		std::lock_guard<std::mutex> guard(store.lock);
		store.rows.clear();
	}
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
	std::string outcome;
	if (rc != DUCKDB_V2_ERROR_NONE) {
		const char *text = nullptr;
		idx_t text_length = 0;
		outcome = "error";
		if (err && duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE) {
			outcome = "error: " + std::string(text, text_length);
		}
	} else {
		std::lock_guard<std::mutex> guard(store.lock);
		for (auto &row : store.rows) {
			outcome += (outcome.empty() ? "" : " ") + row;
		}
	}
	duckdb_v2_error_info_destroy(&err);
	return outcome;
}

std::vector<std::string> TakeCalls(CastStore &store) {
	std::lock_guard<std::mutex> guard(store.lock);
	auto result = std::move(store.calls);
	store.calls.clear();
	return result;
}

struct CastFixture {
	CastStore store;
	EnvFixture fx;

	explicit CastFixture(bool with_callback = true) {
		auto rc = duckdb_v2_connection_register_vcatalog(
		    fx.conn, MakeVCatalog(fx.factory, "vcast", store, with_callback), nullptr);
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vcast)") == DUCKDB_V2_ERROR_NONE);
	}

	std::string Run(std::string_view sql) {
		return Outcome(fx.conn, store, sql);
	}
};

} // namespace vcatalog_insert_cast

using namespace vcatalog_insert_cast;

TEST_CASE("V2 vcatalog insert cast: a STRUCT column keeps the source type", "[capi_v2][vcatalog]") {
	CastFixture f;
	// The field the statement leaves out gets its default; the column id has no insert cast
	REQUIRE(f.Run("INSERT INTO db.flagged VALUES (1, {'a': 2})") == "1|{'a': 2, 'b': 5}");
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	// An explicit NULL stays NULL
	REQUIRE(f.Run("INSERT INTO db.flagged VALUES (2, NULL)") == "2|NULL");
	REQUIRE(TakeCalls(f.store).size() == 1);
	// A column the statement leaves out gets its default, without the callback
	REQUIRE(f.Run("INSERT INTO db.flagged (id) VALUES (3)") == "3|NULL");
	REQUIRE(TakeCalls(f.store).empty());
	REQUIRE(f.Run("INSERT INTO db.flagged SELECT 4, {'a': 7}") == "4|{'a': 7, 'b': 5}");
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	REQUIRE(f.Run("MERGE INTO db.flagged USING (SELECT 5 AS id, {'a': 8} AS s) src ON flagged.id = src.id "
	              "WHEN NOT MATCHED THEN INSERT VALUES (src.id, src.s)") == "5|{'a': 8, 'b': 5}");
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	// UPDATE ... SET binds through the callback too; SET ... = DEFAULT does not
	REQUIRE(f.Run("UPDATE db.flagged SET s = {'a': 9}").empty());
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	REQUIRE(f.Run("UPDATE db.flagged SET s = DEFAULT").empty());
	REQUIRE(TakeCalls(f.store).empty());
	// A table without an insert cast never invokes the callback
	REQUIRE(f.Run("INSERT INTO db.plain VALUES (6, {'a': 1, 'b': 2})") == "6|{'a': 1, 'b': 2}");
	REQUIRE(TakeCalls(f.store).empty());
	REQUIRE(f.store.parse_checked);
	REQUIRE(f.store.builder_checked);
}

TEST_CASE("V2 vcatalog insert cast: an UPDATE writes the value the insert cast computes", "[capi_v2][vcatalog]") {
	CastFixture f;
	// A flagged column next to a plain one, and to the row identity, in the same SET
	REQUIRE(f.Run("UPDATE db.flagged SET id = id + 1, s = {'a': 9}").empty());
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	REQUIRE(f.Run("UPDATE db.flagged SET s = {'a': 9}, id = 3 WHERE id = 2").empty());
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	REQUIRE(f.Run("UPDATE db.flagged SET s = {'a': 9} RETURNING id, s").empty());
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	REQUIRE(f.Run("MERGE INTO db.flagged USING (SELECT 1 AS id, {'a': 8} AS s) src ON flagged.id = src.id "
	              "WHEN MATCHED THEN UPDATE SET s = src.s")
	            .empty());
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL"});
	REQUIRE(f.Run("MERGE INTO db.flagged USING (SELECT 1 AS id, {'a': 8} AS s) src ON flagged.id = src.id "
	              "WHEN MATCHED THEN UPDATE SET s = src.s, id = src.id + 1 "
	              "WHEN NOT MATCHED THEN INSERT VALUES (src.id, src.s)") == "1|{'a': 8, 'b': 5}");
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER) NULL", "1 STRUCT(a INTEGER) NULL"});
}

TEST_CASE("V2 vcatalog insert cast: without an expression the value is cast to the column", "[capi_v2][vcatalog]") {
	CastFixture f;
	f.store.mode = CastMode::NO_EXPRESSION;
	REQUIRE(f.Run("INSERT INTO db.flagged VALUES (1, {'a': 2, 'b': 3})") == "1|{'a': 2, 'b': 3}");
	REQUIRE(TakeCalls(f.store) == std::vector<std::string> {"1 STRUCT(a INTEGER, b INTEGER) NULL"});
	REQUIRE(f.Run("INSERT INTO db.flagged VALUES (2, NULL)") == "2|NULL");
}

TEST_CASE("V2 vcatalog insert cast: a bad expression or a failing callback fails the statement",
          "[capi_v2][vcatalog]") {
	CastFixture f;
	f.store.mode = CastMode::UNKNOWN_FUNCTION;
	auto outcome = f.Run("INSERT INTO db.flagged VALUES (1, {'a': 2})");
	REQUIRE_THAT(outcome, Catch::Contains("no_such_function"));
	REQUIRE(f.store.rows.empty());
	f.store.mode = CastMode::FAIL;
	REQUIRE_THAT(f.Run("INSERT INTO db.flagged VALUES (1, {'a': 2})"),
	             Catch::Contains("the store refused the insert cast"));
	REQUIRE(f.store.rows.empty());
}

TEST_CASE("V2 vcatalog insert cast: without a callback a flagged column binds as any other", "[capi_v2][vcatalog]") {
	CastFixture f(false);
	// The literals are coerced to the type of the column alike, in both tables
	const char *values[] = {"{'a': 2, 'b': 3}",       "{'a': 2}", "{'b': 3, 'a': 2}",
	                        "'{''a'': 2, ''b'': 3}'", "NULL",     "{'a': 2.5, 'b': '3'}"};
	for (auto value : values) {
		auto flagged = f.Run(std::string("INSERT INTO db.flagged VALUES (1, ") + value + ")");
		auto plain = f.Run(std::string("INSERT INTO db.plain VALUES (1, ") + value + ")");
		INFO(value);
		REQUIRE(flagged == plain);
		auto flagged_update = f.Run(std::string("UPDATE db.flagged SET s = ") + value);
		auto plain_update = f.Run(std::string("UPDATE db.plain SET s = ") + value);
		REQUIRE(flagged_update == plain_update);
	}
	REQUIRE(f.Run("INSERT INTO db.flagged VALUES (1, {'a': 2, 'b': 3})") == "1|{'a': 2, 'b': 3}");
	REQUIRE(TakeCalls(f.store).empty());
}

} // namespace test_capi_v2
