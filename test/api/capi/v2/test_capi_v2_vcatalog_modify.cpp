#include "test_capi_v2.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog modify tests: a database type whose tables take INSERT, UPDATE
// and DELETE through the modify callbacks. One table is identified by a
// virtual column together with a table column, one by its row id.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

// Named, so the unity build does not mix these helpers with those of the other vcatalog tests.
namespace vcatalog_modify {

constexpr idx_t VIRTUAL_COLUMN_START = static_cast<idx_t>(1) << 63;
constexpr idx_t ROW_ID_COLUMN = VIRTUAL_COLUMN_START + DUCKDB_V2_TABLE_VIRTUAL_COLUMN_ROW_ID;

struct ModRow {
	int64_t rowid;
	int64_t k;
	int32_t v;
};

// The rows of the database, and what the callbacks saw. Carried in the vcatalog's user data.
struct ModStore {
	std::mutex lock;
	std::vector<ModRow> rows = {{0, 1, 10}, {1, 2, 20}, {2, 3, 30}};
	int64_t next_rowid = 3;
	//! The column index the builder gave the virtual column "shard"
	idx_t shard_column = 0;
	//! Every modification begun: its kind, then the column indexes of its batches, the identity after a '|'
	std::vector<std::string> begins;
	//! The statement type and the kind of every modification begun, e.g. "MERGE_INTO UPDATE"
	std::vector<std::string> statements;
	//! The identity values of every row an update or delete received
	std::vector<std::string> identities;
	idx_t finalizes = 0;
	idx_t modify_states_destroyed = 0;
	idx_t commits = 0;
	idx_t rollbacks = 0;
	//! Whether the table builders refused what they should
	bool builder_checks_passed = false;
	//! Whether the begin info refused positions out of range
	bool positions_checked = true;
	bool fail_sink = false;
	//! Whether an update of "by_rowid" writes every column
	bool update_all_columns = false;
	//! The row count finalize reports for a delete, if not zero
	idx_t delete_row_count = 0;
	//! The rows inserted into "nested", which the store only counts
	idx_t nested_rows = 0;
	//! Whether the source of every modification begun scans the table modified
	std::vector<bool> source_scans_target;
};

struct CatalogState {
	ModStore *store;
	duckdb_v2_vcatalog_scan_handle scan = nullptr;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	//! "keyed", identified by (shard, k), and "by_rowid", identified by its row id
	duckdb_v2_vcatalog_entry_handle keyed = nullptr;
	duckdb_v2_vcatalog_entry_handle by_rowid = nullptr;
	//! "nested" (s STRUCT(a BIGINT) NOT NULL, l BIGINT[] NOT NULL), only inserted into
	duckdb_v2_vcatalog_entry_handle nested = nullptr;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	duckdb_v2_vcatalog_scan_destroy(&state->scan);
	duckdb_v2_vcatalog_entry_destroy(&state->keyed);
	duckdb_v2_vcatalog_entry_destroy(&state->by_rowid);
	duckdb_v2_vcatalog_entry_destroy(&state->nested);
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
	duckdb_v2_opaque state = {new CatalogState {static_cast<ModStore *>(user_data)}, DestroyCatalogState, nullptr};
	if (duckdb_v2_vcatalog_attach_set_catalog_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		DestroyCatalogState(state.ptr);
	}
}

void Begin(duckdb_v2_vcatalog_transaction_begin_info_handle, duckdb_v2_vcatalog_database_handle,
           duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}

void Commit(duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_database_handle database,
            duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		std::lock_guard<std::mutex> guard(state->store->lock);
		state->store->commits++;
	}
}

void Rollback(duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_database_handle database,
              duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		std::lock_guard<std::mutex> guard(state->store->lock);
		state->store->rollbacks++;
	}
}

// --- The scan: every table shows the rows of the store ---

struct ScanGlobal {
	std::vector<ModRow> rows;
	idx_t position = 0;
};

void DestroyScanGlobal(void *ptr) {
	delete static_cast<ScanGlobal *>(ptr);
}

void ScanBind(duckdb_v2_vcatalog_table_scan_bind_info_handle info, duckdb_v2_vcatalog_database_handle database,
              duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
              duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (!state) {
		return;
	}
	duckdb_v2_opaque bind_data = {state, nullptr, nullptr};
	duckdb_v2_vcatalog_table_scan_bind_set_bind_data(info, &bind_data, err);
}

void ScanInitGlobal(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	void *bind_ptr = nullptr;
	if (duckdb_v2_data_source_init_global_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *static_cast<CatalogState *>(bind_ptr)->store;
	auto global = new ScanGlobal();
	{
		std::lock_guard<std::mutex> guard(store.lock);
		global->rows = store.rows;
	}
	duckdb_v2_opaque state = {global, DestroyScanGlobal, nullptr};
	if (duckdb_v2_data_source_init_global_set_global_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		DestroyScanGlobal(global);
	}
}

void ScanExec(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	void *bind_ptr = nullptr;
	void *global_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	idx_t column_count = 0;
	if (duckdb_v2_data_source_exec_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto shard_column = static_cast<CatalogState *>(bind_ptr)->store->shard_column;
	auto &global = *static_cast<ScanGlobal *>(global_ptr);
	auto rows = std::min<idx_t>(global.rows.size() - global.position, 2);
	for (idx_t i = 0; i < column_count; i++) {
		idx_t column = 0;
		duckdb_v2_vector_handle vec = nullptr;
		void *raw = nullptr;
		if (duckdb_v2_data_source_exec_get_column_index(info, i, &column, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_data_chunk_get_vector(chunk, i, &vec, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		for (idx_t r = 0; r < rows; r++) {
			auto &row = global.rows[global.position + r];
			if (column == 1) {
				static_cast<int32_t *>(raw)[r] = row.v;
			} else if (column == 0) {
				static_cast<int64_t *>(raw)[r] = row.k;
			} else if (column == ROW_ID_COLUMN) {
				static_cast<int64_t *>(raw)[r] = row.rowid;
			} else if (column == shard_column) {
				static_cast<int64_t *>(raw)[r] = row.k % 2;
			}
		}
		if (i == 0 && duckdb_v2_vector_set_size(vec, rows, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	global.position += rows;
}

duckdb_v2_logical_type_handle MakeType(duckdb_v2_factory_handle factory, DUCKDB_V2_LOGICAL_TYPE_ID id) {
	duckdb_v2_logical_type_handle type = nullptr;
	duckdb_v2_factory_create_type_from_id(factory, id, nullptr, nullptr, nullptr, 0, &type, nullptr);
	return type;
}

// Whether a builder of a table with the columns k and v refuses the row identities and virtual columns it should.
bool CheckBuilder(duckdb_v2_vcatalog_table_builder_handle builder, duckdb_v2_factory_handle factory) {
	auto type = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	idx_t index = 0;
	idx_t out_of_range[] = {2};
	idx_t twice[] = {0, 0};
	idx_t row_id[] = {ROW_ID_COLUMN};
	idx_t undeclared_virtual[] = {VIRTUAL_COLUMN_START + 7};
	idx_t key[] = {0, 1};
	std::string_view clashing = "K";
	auto passed =
	    // A virtual column cannot take the name of a column
	    duckdb_v2_vcatalog_table_builder_add_virtual_column(builder, clashing.data(), clashing.size(), type, &index,
	                                                        nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_add_virtual_column(builder, clashing.data(), clashing.size(), nullptr, &index,
	                                                        nullptr) != DUCKDB_V2_ERROR_NONE &&
	    // The identity is a non-empty set of columns the table has
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, out_of_range, 1, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, twice, 2, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, row_id, 1, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, undeclared_virtual, 1, nullptr) !=
	        DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, nullptr, 1, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(nullptr, key, 2, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_id(nullptr, true, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    // A table with a row id can name it
	    duckdb_v2_vcatalog_table_builder_set_row_id(builder, true, nullptr) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, row_id, 1, nullptr) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_identity(builder, key, 2, nullptr) == DUCKDB_V2_ERROR_NONE;
	duckdb_v2_logical_type_destroy(&type);
	return passed;
}

enum class Identity { SHARD_AND_KEY, ROW_ID };

duckdb_v2_vcatalog_entry_handle BuildTable(duckdb_v2_factory_handle factory, CatalogState &state, std::string_view name,
                                           Identity identity, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	if (duckdb_v2_vcatalog_table_builder_create(state.schema, name.data(), name.size(), &builder, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	auto bigint = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto integer = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	std::string_view k = "k";
	std::string_view v = "v";
	std::string_view shard = "shard";
	std::string_view v_default = "7";
	auto rc = duckdb_v2_vcatalog_table_builder_add_column(builder, k.data(), k.size(), bigint, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_add_column(builder, v.data(), v.size(), integer, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_column_default(builder, 1, v_default.data(), v_default.size(), err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE && identity == Identity::SHARD_AND_KEY) {
		state.store->builder_checks_passed = CheckBuilder(builder, factory);
		idx_t shard_column = 0;
		rc = duckdb_v2_vcatalog_table_builder_set_row_id(builder, false, err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_builder_add_virtual_column(builder, shard.data(), shard.size(), bigint,
			                                                         &shard_column, err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			state.store->shard_column = shard_column;
			idx_t columns[] = {shard_column, 0};
			rc = duckdb_v2_vcatalog_table_builder_set_row_identity(builder, columns, 2, err);
		}
	}
	if (rc == DUCKDB_V2_ERROR_NONE && identity == Identity::ROW_ID) {
		rc = duckdb_v2_vcatalog_table_builder_set_row_id(builder, true, err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_builder_set_column_not_null(builder, 1, err);
		}
	}
	if (rc == DUCKDB_V2_ERROR_NONE && identity == Identity::ROW_ID) {
		rc = duckdb_v2_vcatalog_table_builder_set_update_all_columns(builder, state.store->update_all_columns, err);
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
	duckdb_v2_logical_type_destroy(&integer);
	return table;
}

duckdb_v2_vcatalog_entry_handle BuildNestedTable(duckdb_v2_factory_handle factory, CatalogState &state,
                                                 duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	std::string_view name = "nested";
	if (duckdb_v2_vcatalog_table_builder_create(state.schema, name.data(), name.size(), &builder, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	const std::pair<std::string_view, std::string_view> columns[] = {{"s", "STRUCT(a BIGINT)"}, {"l", "BIGINT[]"}};
	auto rc = DUCKDB_V2_ERROR_NONE;
	for (idx_t i = 0; i < 2 && rc == DUCKDB_V2_ERROR_NONE; i++) {
		duckdb_v2_logical_type_handle type = nullptr;
		rc = duckdb_v2_factory_create_type_from_text(factory, columns[i].second.data(), columns[i].second.size(), &type,
		                                             err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_builder_add_column(builder, columns[i].first.data(), columns[i].first.size(),
			                                                 type, err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_builder_set_column_not_null(builder, i, err);
		}
		duckdb_v2_logical_type_destroy(&type);
	}
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	if (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_table_builder_build(&builder, &table, err);
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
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
		rc = duckdb_v2_data_source_set_init_global_callback(source, ScanInitGlobal, err);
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
	if (rc != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_scan_set_bind_callback(state.scan, ScanBind, err) != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	state.keyed = BuildTable(factory, state, "keyed", Identity::SHARD_AND_KEY, err);
	if (!state.keyed) {
		return false;
	}
	state.by_rowid = BuildTable(factory, state, "by_rowid", Identity::ROW_ID, err);
	if (!state.by_rowid) {
		return false;
	}
	state.nested = BuildNestedTable(factory, state, err);
	return state.nested != nullptr;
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
	if (table_name == "keyed") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->keyed, err);
	} else if (table_name == "by_rowid") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->by_rowid, err);
	} else if (table_name == "nested") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->nested, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state && duckdb_v2_vcatalog_table_list_add_entry(info, state->keyed, err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_list_add_entry(info, state->by_rowid, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_table_list_add_entry(info, state->nested, err);
	}
}

// --- The modify callbacks ---

struct ModifyState {
	ModStore *store;
	DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind;
	std::vector<idx_t> columns;
	std::vector<idx_t> identity;
	idx_t affected = 0;
	//! Whether the rows go to "nested", whose values keep their types
	bool nested = false;
};

void DestroyModifyState(void *ptr) {
	auto state = static_cast<ModifyState *>(ptr);
	{
		std::lock_guard<std::mutex> guard(state->store->lock);
		state->store->modify_states_destroyed++;
	}
	delete state;
}

std::string RenderColumn(idx_t column, idx_t shard_column) {
	if (column == ROW_ID_COLUMN) {
		return "rowid";
	}
	if (column == shard_column) {
		return "shard";
	}
	return column == 0 ? "k" : column == 1 ? "v" : "?";
}

void ModifyBegin(duckdb_v2_vcatalog_table_modify_begin_info_handle info, duckdb_v2_vcatalog_database_handle database,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle table,
                 duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	auto catalog_state = GetState(database, err);
	auto kind = DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT;
	idx_t column_count = 0;
	idx_t identity_count = 0;
	duckdb_v2_factory_handle factory = nullptr;
	if (!catalog_state || duckdb_v2_vcatalog_table_modify_begin_get_kind(info, &kind, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_get_identity_count(info, &identity_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto statement_type = DUCKDB_V2_STATEMENT_TYPE_INVALID;
	if (duckdb_v2_vcatalog_table_modify_begin_get_statement_type(info, &statement_type, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *catalog_state->store;
	bool scans_target = false;
	if (duckdb_v2_vcatalog_table_modify_begin_source_scans_target(info, &scans_target, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	{
		std::lock_guard<std::mutex> guard(store.lock);
		store.source_scans_target.push_back(scans_target);
	}
	auto state = new ModifyState {&store, kind, {}, {}};
	state->nested = table == catalog_state->nested;
	std::string rendered = kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT   ? "INSERT"
	                       : kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_UPDATE ? "UPDATE"
	                                                                              : "DELETE";
	auto bigint = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	for (idx_t position = 0; position < column_count + identity_count; position++) {
		idx_t column = 0;
		if (duckdb_v2_vcatalog_table_modify_begin_get_column_index(info, position, &column, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			break;
		}
		rendered += (position == column_count ? "|" : " ") + RenderColumn(column, store.shard_column);
		(position < column_count ? state->columns : state->identity).push_back(column);
		// Every value arrives as a BIGINT, the INTEGER column v included
		if (!state->nested && duckdb_v2_vcatalog_table_modify_begin_set_column_type(info, position, bigint, err) !=
		                          DUCKDB_V2_ERROR_NONE) {
			break;
		}
	}
	idx_t column = 0;
	auto end = column_count + identity_count;
	auto checked =
	    duckdb_v2_vcatalog_table_modify_begin_get_column_index(info, end, &column, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_modify_begin_set_column_type(info, end, bigint, nullptr) != DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_modify_begin_set_column_type(info, 0, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE;
	duckdb_v2_logical_type_destroy(&bigint);
	{
		std::lock_guard<std::mutex> guard(store.lock);
		store.begins.push_back(rendered);
		std::string statement = statement_type == DUCKDB_V2_STATEMENT_TYPE_INSERT       ? "INSERT"
		                        : statement_type == DUCKDB_V2_STATEMENT_TYPE_UPDATE     ? "UPDATE"
		                        : statement_type == DUCKDB_V2_STATEMENT_TYPE_DELETE     ? "DELETE"
		                        : statement_type == DUCKDB_V2_STATEMENT_TYPE_MERGE_INTO ? "MERGE_INTO"
		                                                                                : "OTHER";
		store.statements.push_back(statement + " " + rendered.substr(0, rendered.find_first_of(" |")));
		if (!checked && end > 0) {
			store.positions_checked = false;
		}
	}
	duckdb_v2_opaque opaque = {state, DestroyModifyState, nullptr};
	if (duckdb_v2_vcatalog_table_modify_begin_set_state(info, &opaque, err) != DUCKDB_V2_ERROR_NONE) {
		DestroyModifyState(state);
	}
}

bool ReadBigint(duckdb_v2_data_chunk_handle chunk, idx_t position, idx_t row, int64_t &out) {
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_vector_view view {};
	if (duckdb_v2_data_chunk_get_vector(chunk, position, &vec, nullptr) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_flatten(vec, nullptr) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_view(vec, &view, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	auto index = SelAt(view.sel, row);
	if (!RowValid(view, index)) {
		return false;
	}
	out = static_cast<const int64_t *>(view.data)[index];
	return true;
}

int64_t Get(const ModRow &row, idx_t column, idx_t shard_column) {
	if (column == ROW_ID_COLUMN) {
		return row.rowid;
	}
	if (column == shard_column) {
		return row.k % 2;
	}
	return column == 0 ? row.k : row.v;
}

void ModifySink(duckdb_v2_vcatalog_table_modify_sink_info_handle info, duckdb_v2_vcatalog_database_handle,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                duckdb_v2_error_info_handle *err) {
	void *state_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	idx_t size = 0;
	if (duckdb_v2_vcatalog_table_modify_sink_get_state(info, &state_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_sink_get_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_size(chunk, &size, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &state = *static_cast<ModifyState *>(state_ptr);
	auto &store = *state.store;
	std::lock_guard<std::mutex> guard(store.lock);
	if (store.fail_sink) {
		Fail(err, "the store refused the rows");
		return;
	}
	if (state.nested) {
		store.nested_rows += size;
		state.affected += size;
		return;
	}
	for (idx_t r = 0; r < size; r++) {
		std::vector<int64_t> values(state.columns.size() + state.identity.size());
		for (idx_t p = 0; p < values.size(); p++) {
			if (!ReadBigint(chunk, p, r, values[p])) {
				Fail(err, "the store holds no NULL values");
				return;
			}
		}
		if (state.kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT) {
			ModRow row {store.next_rowid++, 0, 0};
			for (idx_t p = 0; p < state.columns.size(); p++) {
				if (state.columns[p] == 0) {
					row.k = values[p];
				} else {
					row.v = static_cast<int32_t>(values[p]);
				}
			}
			store.rows.push_back(row);
			state.affected++;
			continue;
		}
		std::string identity;
		for (idx_t p = 0; p < state.identity.size(); p++) {
			identity += (p ? "," : "") + std::to_string(values[state.columns.size() + p]);
		}
		store.identities.push_back(identity);
		auto matches = [&](const ModRow &row) {
			for (idx_t p = 0; p < state.identity.size(); p++) {
				if (Get(row, state.identity[p], store.shard_column) != values[state.columns.size() + p]) {
					return false;
				}
			}
			return true;
		};
		if (state.kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE) {
			auto erased = std::remove_if(store.rows.begin(), store.rows.end(), matches);
			state.affected += static_cast<idx_t>(store.rows.end() - erased);
			store.rows.erase(erased, store.rows.end());
			continue;
		}
		for (auto &row : store.rows) {
			if (!matches(row)) {
				continue;
			}
			for (idx_t p = 0; p < state.columns.size(); p++) {
				if (state.columns[p] == 0) {
					row.k = values[p];
				} else {
					row.v = static_cast<int32_t>(values[p]);
				}
			}
			state.affected++;
		}
	}
}

void ModifyFinalize(duckdb_v2_vcatalog_table_modify_finalize_info_handle info, duckdb_v2_vcatalog_database_handle,
                    duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	void *state_ptr = nullptr;
	if (duckdb_v2_vcatalog_table_modify_finalize_get_state(info, &state_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &state = *static_cast<ModifyState *>(state_ptr);
	std::lock_guard<std::mutex> guard(state.store->lock);
	state.store->finalizes++;
	if (state.kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE && state.store->delete_row_count) {
		duckdb_v2_vcatalog_table_modify_finalize_set_row_count(info, state.store->delete_row_count, err);
	}
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, std::string_view name, ModStore &store,
                                       bool modifiable) {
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
	if (modifiable) {
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_begin_callback(vcatalog, ModifyBegin, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_sink_callback(vcatalog, ModifySink, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_finalize_callback(vcatalog, ModifyFinalize, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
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

int64_t Changed(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto count = DrainChangedRows(result);
	duckdb_v2_result_destroy(&result);
	return count;
}

std::string Rows(ModStore &store) {
	std::lock_guard<std::mutex> guard(store.lock);
	auto rows = store.rows;
	std::sort(rows.begin(), rows.end(), [](const ModRow &a, const ModRow &b) { return a.k < b.k; });
	std::string result;
	for (auto &row : rows) {
		result += (result.empty() ? "" : " ") + std::to_string(row.k) + ":" + std::to_string(row.v);
	}
	return result;
}

std::vector<std::string> SortedIdentities(ModStore &store) {
	std::lock_guard<std::mutex> guard(store.lock);
	auto result = store.identities;
	std::sort(result.begin(), result.end());
	store.identities.clear();
	return result;
}

struct ModFixture {
	ModStore store;
	EnvFixture fx;

	ModFixture() {
		auto rc =
		    duckdb_v2_connection_register_vcatalog(fx.conn, MakeVCatalog(fx.factory, "vmod", store, true), nullptr);
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vmod)") == DUCKDB_V2_ERROR_NONE);
	}
};

TEST_CASE("V2 vcatalog modify: rows are inserted through the modify callbacks", "[capi_v2][vcatalog]") {
	ModFixture f;
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.keyed VALUES (4, 40), (5, 50)") == 2);
	REQUIRE(f.store.begins == std::vector<std::string> {"INSERT k v"});
	REQUIRE(f.store.finalizes == 1);
	REQUIRE(f.store.modify_states_destroyed == 1);
	REQUIRE(Rows(f.store) == "1:10 2:20 3:30 4:40 5:50");
	// A column left out gets its default
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.by_rowid (k) VALUES (6)") == 1);
	REQUIRE(Rows(f.store) == "1:10 2:20 3:30 4:40 5:50 6:7");
	REQUIRE(f.store.builder_checks_passed);
	REQUIRE(f.store.positions_checked);
}

TEST_CASE("V2 vcatalog modify: updates and deletes receive the row identity", "[capi_v2][vcatalog]") {
	ModFixture f;

	SECTION("a virtual column and a table column") {
		// The identity is the key as it was before the update
		REQUIRE(Changed(f.fx.conn, "UPDATE db.keyed SET k = k + 10, v = v + 1 WHERE k >= 2") == 2);
		REQUIRE(f.store.begins == std::vector<std::string> {"UPDATE k v|shard k"});
		REQUIRE(SortedIdentities(f.store) == std::vector<std::string> {"0,2", "1,3"});
		REQUIRE(Rows(f.store) == "1:10 12:21 13:31");
		REQUIRE(Changed(f.fx.conn, "DELETE FROM db.keyed WHERE shard = 1") == 2);
		REQUIRE(f.store.begins.back() == "DELETE|shard k");
		REQUIRE(SortedIdentities(f.store) == std::vector<std::string> {"1,1", "1,13"});
		REQUIRE(Rows(f.store) == "12:21");
	}
	SECTION("the row id") {
		REQUIRE(Changed(f.fx.conn, "UPDATE db.by_rowid SET v = 0 WHERE rowid = 1") == 1);
		REQUIRE(f.store.begins == std::vector<std::string> {"UPDATE v|rowid"});
		REQUIRE(SortedIdentities(f.store) == std::vector<std::string> {"1"});
		REQUIRE(Changed(f.fx.conn, "DELETE FROM db.by_rowid WHERE v > 0") == 2);
		REQUIRE(f.store.begins.back() == "DELETE|rowid");
		REQUIRE(SortedIdentities(f.store) == std::vector<std::string> {"0", "2"});
		REQUIRE(Rows(f.store) == "2:0");
	}
	SECTION("an update writes every column") {
		f.store.update_all_columns = true;
		REQUIRE(Changed(f.fx.conn, "UPDATE db.by_rowid SET v = k + 100 WHERE rowid = 1") == 1);
		// the assigned columns first, then the others
		REQUIRE(f.store.begins == std::vector<std::string> {"UPDATE v k|rowid"});
		REQUIRE(Rows(f.store) == "1:10 2:102 3:30");
		REQUIRE(duckdb_v2_vcatalog_table_builder_set_update_all_columns(nullptr, true, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
	}
	SECTION("an update assigns a default") {
		REQUIRE(Changed(f.fx.conn, "UPDATE db.by_rowid SET v = DEFAULT WHERE k = 1") == 1);
		REQUIRE(Rows(f.store) == "1:7 2:20 3:30");
	}
	SECTION("the finalize callback reports the row count") {
		f.store.delete_row_count = 42;
		REQUIRE(Changed(f.fx.conn, "DELETE FROM db.keyed WHERE k = 1") == 42);
		REQUIRE(Rows(f.store) == "2:20 3:30");
	}
	REQUIRE(f.store.modify_states_destroyed == f.store.begins.size());
}

TEST_CASE("V2 vcatalog modify: the begin info tells the statement", "[capi_v2][vcatalog]") {
	ModFixture f;
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.keyed VALUES (4, 40)") == 1);
	REQUIRE(Changed(f.fx.conn, "UPDATE db.keyed SET v = v + 1 WHERE k = 4") == 1);
	REQUIRE(Changed(f.fx.conn, "DELETE FROM db.keyed WHERE k = 4") == 1);
	REQUIRE(f.store.statements == std::vector<std::string> {"INSERT INSERT", "UPDATE UPDATE", "DELETE DELETE"});
	f.store.statements.clear();
	// Every action of a MERGE INTO is a modification of its own, of the kind of the action
	REQUIRE(Changed(f.fx.conn, "MERGE INTO db.keyed USING (VALUES (1, 11), (2, -1), (9, 90)) s(sk, sv) ON k = sk "
	                           "WHEN MATCHED AND sv < 0 THEN DELETE WHEN MATCHED THEN UPDATE SET v = sv "
	                           "WHEN NOT MATCHED THEN INSERT VALUES (sk, sv)") == 3);
	auto statements = f.store.statements;
	std::sort(statements.begin(), statements.end());
	REQUIRE(statements == std::vector<std::string> {"MERGE_INTO DELETE", "MERGE_INTO INSERT", "MERGE_INTO UPDATE"});
	REQUIRE(Rows(f.store) == "1:11 3:30 9:90");
	REQUIRE(duckdb_v2_vcatalog_table_modify_begin_get_statement_type(nullptr, nullptr, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 vcatalog modify: a sink error fails the statement and rolls back", "[capi_v2][vcatalog]") {
	ModFixture f;
	auto rollbacks = f.store.rollbacks;
	f.store.fail_sink = true;
	REQUIRE(ErrorText(f.fx.conn, "INSERT INTO db.keyed VALUES (4, 40)").find("the store refused the rows") !=
	        std::string::npos);
	REQUIRE(f.store.rollbacks == rollbacks + 1);
	REQUIRE(f.store.finalizes == 0);
	REQUIRE(f.store.modify_states_destroyed == 1);
	f.store.fail_sink = false;

	// The transaction callbacks see an explicit transaction through
	REQUIRE(RunSql(f.fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.keyed VALUES (4, 40)") == 1);
	REQUIRE(Changed(f.fx.conn, "DELETE FROM db.keyed WHERE k = 1") == 1);
	auto commits = f.store.commits;
	REQUIRE(RunSql(f.fx.conn, "COMMIT") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.commits == commits + 1);
	REQUIRE(Rows(f.store) == "2:20 3:30 4:40");
}

TEST_CASE("V2 vcatalog modify: modifications need the callbacks", "[capi_v2][vcatalog]") {
	ModStore store;
	EnvFixture fx;
	REQUIRE(duckdb_v2_connection_register_vcatalog(fx.conn, MakeVCatalog(fx.factory, "vread", store, false), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vread)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(ErrorText(fx.conn, "INSERT INTO db.keyed VALUES (4, 40)").find("INSERT is not supported") !=
	        std::string::npos);
	REQUIRE(ErrorText(fx.conn, "DELETE FROM db.keyed").find("DELETE is not supported") != std::string::npos);
	REQUIRE(ErrorText(fx.conn, "UPDATE db.by_rowid SET v = 1").find("UPDATE is not supported") != std::string::npos);
	REQUIRE(Rows(store) == "1:10 2:20 3:30");

	// The callbacks need a vcatalog; a NULL callback unsets one
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_begin_callback(nullptr, ModifyBegin, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_sink_callback(nullptr, ModifySink, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_finalize_callback(nullptr, ModifyFinalize, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
}

// --- Parallel modifications: the sink callbacks of several threads, a local state each ---

struct ParallelObserved {
	std::atomic<idx_t> inits {0};
	std::atomic<idx_t> combines {0};
	std::atomic<idx_t> locals_destroyed {0};
	std::atomic<idx_t> combined_rows {0};
	std::atomic<idx_t> batches_with_index {0};
	std::atomic<idx_t> batches_refused_index {0};
	std::atomic<idx_t> tasks_run {0};
	std::atomic<bool> bad_batch_index {false};
	std::atomic<bool> state_mismatch {false};
	bool preserves_order = false;
	bool refused_zero_threads = false;
	bool block_once = false;
};
ParallelObserved *parallel_observed = nullptr;

struct ParallelLocal {
	void *modify_state;
	idx_t rows = 0;
	bool blocked = false;
};

void DestroyParallelLocal(void *ptr) {
	parallel_observed->locals_destroyed++;
	delete static_cast<ParallelLocal *>(ptr);
}

void ParallelBegin(duckdb_v2_vcatalog_table_modify_begin_info_handle info, duckdb_v2_vcatalog_database_handle database,
                   duckdb_v2_vcatalog_transaction_handle transaction, duckdb_v2_vcatalog_entry_handle table,
                   duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	ModifyBegin(info, database, transaction, table, context, err);
	bool preserves_order = false;
	if (duckdb_v2_vcatalog_table_modify_begin_preserves_order(info, &preserves_order, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	parallel_observed->preserves_order = preserves_order;
	parallel_observed->refused_zero_threads =
	    duckdb_v2_vcatalog_table_modify_begin_set_max_threads(info, 0, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID;
	duckdb_v2_vcatalog_table_modify_begin_set_max_threads(info, 4, err);
}

void ParallelInitLocal(duckdb_v2_vcatalog_table_modify_init_local_info_handle info, duckdb_v2_vcatalog_database_handle,
                       duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	void *state = nullptr;
	if (duckdb_v2_vcatalog_table_modify_init_local_get_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	parallel_observed->inits++;
	duckdb_v2_opaque local = {new ParallelLocal {state}, DestroyParallelLocal, nullptr};
	duckdb_v2_vcatalog_table_modify_init_local_set_local_state(info, &local, err);
}

void CountTask(void *, duckdb_v2_error_info_handle *) {
	parallel_observed->tasks_run++;
}

void ParallelSink(duckdb_v2_vcatalog_table_modify_sink_info_handle info, duckdb_v2_vcatalog_database_handle database,
                  duckdb_v2_vcatalog_transaction_handle transaction, duckdb_v2_vcatalog_entry_handle table,
                  duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	void *state = nullptr;
	void *local_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	idx_t size = 0;
	if (duckdb_v2_vcatalog_table_modify_sink_get_state(info, &state, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_sink_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_sink_get_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_size(chunk, &size, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<ParallelLocal *>(local_ptr);
	if (local.modify_state != state) {
		parallel_observed->state_mismatch = true;
	}
	if (parallel_observed->block_once && !local.blocked) {
		// The batch is not taken: the sink callback receives it again once the task has run
		local.blocked = true;
		duckdb_v2_opaque data = {nullptr, nullptr, nullptr};
		duckdb_v2_vcatalog_table_modify_sink_add_task(info, CountTask, &data, err);
		return;
	}
	idx_t batch_index = 0;
	idx_t min_batch_index = 0;
	auto rc = duckdb_v2_vcatalog_table_modify_sink_get_batch_index(info, &batch_index, &min_batch_index, nullptr);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		parallel_observed->batches_with_index++;
		if (batch_index < min_batch_index) {
			parallel_observed->bad_batch_index = true;
		}
	} else if (rc == DUCKDB_V2_ERROR_INPUT_INVALID) {
		parallel_observed->batches_refused_index++;
	}
	local.rows += size;
	ModifySink(info, database, transaction, table, context, err);
}

void ParallelCombine(duckdb_v2_vcatalog_table_modify_combine_info_handle info, duckdb_v2_vcatalog_database_handle,
                     duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	void *state = nullptr;
	void *local_ptr = nullptr;
	if (duckdb_v2_vcatalog_table_modify_combine_get_state(info, &state, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_combine_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<ParallelLocal *>(local_ptr);
	if (local.modify_state != state) {
		parallel_observed->state_mismatch = true;
	}
	parallel_observed->combines++;
	parallel_observed->combined_rows += local.rows;
}

struct ParallelFixture {
	ParallelObserved observed;
	ModStore store;
	EnvFixture fx;

	ParallelFixture() {
		parallel_observed = &observed;
		auto vcatalog = MakeVCatalog(fx.factory, "vpar", store, true);
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_begin_callback(vcatalog, ParallelBegin, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_sink_callback(vcatalog, ParallelSink, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_init_local_callback(vcatalog, ParallelInitLocal, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_table_modify_combine_callback(vcatalog, ParallelCombine, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_connection_register_vcatalog(fx.conn, vcatalog, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vpar)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "SET threads = 4") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "CREATE TABLE src AS SELECT range AS k, range::INTEGER AS v FROM range(300000)") ==
		        DUCKDB_V2_ERROR_NONE);
	}
	~ParallelFixture() {
		parallel_observed = nullptr;
	}
};

TEST_CASE("V2 vcatalog modify: a parallel insert has a local state per thread", "[capi_v2][vcatalog]") {
	ParallelFixture f;
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.keyed SELECT k + 10, v FROM src") == 300000);
	REQUIRE(f.observed.preserves_order);
	REQUIRE(f.observed.refused_zero_threads);
	REQUIRE(f.observed.inits > 1);
	REQUIRE(f.observed.combines == f.observed.inits);
	REQUIRE(f.observed.locals_destroyed == f.observed.inits);
	REQUIRE(f.observed.combined_rows == 300000);
	REQUIRE_FALSE(f.observed.state_mismatch);
	// An ordered insert from a source with batch indexes passes them on with every batch
	REQUIRE(f.observed.batches_with_index > 0);
	REQUIRE(f.observed.batches_refused_index == 0);
	REQUIRE_FALSE(f.observed.bad_batch_index);
	REQUIRE(f.store.modify_states_destroyed == 1);
	std::lock_guard<std::mutex> guard(f.store.lock);
	REQUIRE(f.store.rows.size() == 300003);
}

TEST_CASE("V2 vcatalog modify: a delete has no batch indexes", "[capi_v2][vcatalog]") {
	ParallelFixture f;
	REQUIRE(Changed(f.fx.conn, "DELETE FROM db.by_rowid WHERE k >= 2") == 2);
	REQUIRE_FALSE(f.observed.preserves_order);
	REQUIRE(f.observed.batches_with_index == 0);
	REQUIRE(f.observed.batches_refused_index > 0);
	REQUIRE(f.observed.combines == f.observed.inits);
	REQUIRE(Rows(f.store) == "1:10");
}

TEST_CASE("V2 vcatalog modify: a sink blocks on a task before it takes a batch", "[capi_v2][vcatalog]") {
	ParallelFixture f;
	f.observed.block_once = true;
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.keyed SELECT k + 10, v FROM src") == 300000);
	REQUIRE(f.observed.tasks_run > 0);
	REQUIRE(f.observed.tasks_run <= f.observed.inits);
	REQUIRE(f.observed.combined_rows == 300000);
}

TEST_CASE("V2 vcatalog modify: the parallel functions check their arguments", "[capi_v2][vcatalog]") {
	void *data = nullptr;
	idx_t index = 0;
	bool flag = false;
	duckdb_v2_opaque opaque = {nullptr, nullptr, nullptr};
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_init_local_callback(nullptr, ParallelInitLocal, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_combine_callback(nullptr, ParallelCombine, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_begin_set_max_threads(nullptr, 2, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_begin_preserves_order(nullptr, &flag, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_init_local_get_state(nullptr, &data, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_init_local_set_local_state(nullptr, &opaque, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_sink_get_local_state(nullptr, &data, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_sink_get_batch_index(nullptr, &index, &index, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_sink_add_task(nullptr, CountTask, &opaque, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_combine_get_state(nullptr, &data, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_table_modify_combine_get_local_state(nullptr, &data, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 vcatalog modify: DuckDB enforces the NOT NULL columns of the table", "[capi_v2][vcatalog]") {
	ModFixture f;
	auto conn = f.fx.conn;
	auto not_null = [&](std::string_view sql, std::string_view column) {
		auto error = ErrorText(conn, sql);
		CAPTURE(sql, error);
		return error.find("NOT NULL constraint failed: " + std::string(column)) != std::string::npos;
	};

	SECTION("INSERT") {
		REQUIRE(not_null("INSERT INTO db.by_rowid VALUES (4, NULL)", "by_rowid.v"));
		REQUIRE(not_null("INSERT INTO db.by_rowid SELECT range, CASE WHEN range = 3000 THEN NULL ELSE 1 END FROM "
		                 "range(5000)",
		                 "by_rowid.v"));
		// A NULL in a column without NOT NULL reaches the store, which refuses it itself
		REQUIRE(ErrorText(conn, "INSERT INTO db.by_rowid VALUES (NULL, 4)").find("the store holds no NULL values") !=
		        std::string::npos);
	}
	SECTION("UPDATE checks the columns it assigns") {
		REQUIRE(not_null("UPDATE db.by_rowid SET v = NULL WHERE k = 1", "by_rowid.v"));
		REQUIRE(Changed(conn, "UPDATE db.by_rowid SET k = k + 10 WHERE k = 1") == 1);
	}
	SECTION("MERGE INTO") {
		REQUIRE(not_null("MERGE INTO db.by_rowid USING (SELECT 9 AS k, NULL::INTEGER AS v) s ON by_rowid.k = s.k "
		                 "WHEN NOT MATCHED THEN INSERT VALUES (s.k, s.v)",
		                 "by_rowid.v"));
		REQUIRE(not_null("MERGE INTO db.by_rowid USING (SELECT 1 AS k) s ON by_rowid.k = s.k WHEN MATCHED THEN "
		                 "UPDATE SET v = NULL",
		                 "by_rowid.v"));
	}
	SECTION("a NULL struct or list, but not a NULL inside one") {
		REQUIRE(not_null("INSERT INTO db.nested VALUES (NULL, [1])", "nested.s"));
		REQUIRE(not_null("INSERT INTO db.nested VALUES ({'a': 1}, NULL)", "nested.l"));
		REQUIRE(Changed(conn, "INSERT INTO db.nested VALUES ({'a': NULL}, [NULL]), ({'a': 2}, [])") == 2);
		REQUIRE(f.store.nested_rows == 2);
	}
}

TEST_CASE("V2 vcatalog modify: the begin info tells whether the source scans the table", "[capi_v2][vcatalog]") {
	ModFixture f;
	REQUIRE(RunSql(f.fx.conn, "CREATE TABLE other AS SELECT * FROM (VALUES (1), (4)) t(k)") == DUCKDB_V2_ERROR_NONE);
	// What the modifications the statement begins answer
	auto scans = [&](std::string_view sql) {
		{
			std::lock_guard<std::mutex> guard(f.store.lock);
			f.store.source_scans_target.clear();
		}
		REQUIRE(RunSql(f.fx.conn, sql) == DUCKDB_V2_ERROR_NONE);
		std::lock_guard<std::mutex> guard(f.store.lock);
		return f.store.source_scans_target;
	};
	using Answers = std::vector<bool>;
	auto all_true = [](const Answers &answers) {
		return !answers.empty() && std::all_of(answers.begin(), answers.end(), [](bool answer) { return answer; });
	};

	// The optimizer removes the scan of a filter that is never true
	REQUIRE(scans("DELETE FROM db.by_rowid WHERE k = NULL") == Answers {false});
	REQUIRE(scans("UPDATE db.by_rowid SET v = 0 WHERE false") == Answers {false});
	REQUIRE(scans("UPDATE db.by_rowid SET v = 1 WHERE k = 1") == Answers {true});
	REQUIRE(scans("UPDATE db.by_rowid SET v = other.k FROM other WHERE by_rowid.k = other.k") == Answers {true});
	REQUIRE(scans("DELETE FROM db.by_rowid USING other WHERE by_rowid.k = other.k") == Answers {true});
	REQUIRE(scans("DELETE FROM db.by_rowid WHERE k = 2") == Answers {true});

	// An insert scans the table only when its query reads it, also in a subquery
	REQUIRE(scans("INSERT INTO db.by_rowid SELECT k + 10, 1 FROM other") == Answers {false});
	REQUIRE(scans("INSERT INTO db.by_rowid SELECT k + 20, v FROM db.by_rowid") == Answers {true});
	REQUIRE(scans("INSERT INTO db.by_rowid SELECT k + 30, 2 FROM other WHERE k IN (SELECT k FROM db.by_rowid)") ==
	        Answers {true});

	// Every action of a MERGE INTO answers for the whole source of the statement
	REQUIRE(
	    all_true(scans("MERGE INTO db.by_rowid USING other ON by_rowid.k = other.k WHEN MATCHED THEN UPDATE SET v = 3 "
	                   "WHEN NOT MATCHED THEN INSERT VALUES (other.k, 4)")));
	REQUIRE(all_true(scans("MERGE INTO db.by_rowid USING (SELECT k FROM db.by_rowid WHERE k = 3) s ON by_rowid.k = s.k "
	                       "WHEN MATCHED THEN DELETE")));

	REQUIRE(scans("DELETE FROM db.by_rowid") == Answers {true});
}

} // namespace vcatalog_modify

} // namespace test_capi_v2
