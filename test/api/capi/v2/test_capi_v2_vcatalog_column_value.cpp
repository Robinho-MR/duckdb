#include "test_capi_v2.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog column value tests: columns the backing store fills in
// (vcatalog_table_builder_set_column_value), generated columns of CREATE TABLE
// and RETURNING. The table "items" has an id the store assigns, a value v with
// a default DuckDB evaluates, and a column "twice" the store computes as 2 * v.
// The table "counters" has a single column the store assigns.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace vcatalog_column_value {

constexpr idx_t ROW_ID_COLUMN = (static_cast<idx_t>(1) << 63) + DUCKDB_V2_TABLE_VIRTUAL_COLUMN_ROW_ID;

struct Item {
	int64_t id;
	int64_t v;
};

struct Store {
	std::mutex lock;
	std::vector<Item> items = {{1, 10}, {2, 20}};
	int64_t next_id = 100;
	//! Every modification begun: its kind and the column indexes of its batches, the identity after a '|', and an
	//! 'R' when it returns rows
	std::vector<std::string> begins;
	//! The column count and row count of every batch the counters table received
	std::vector<std::string> counter_batches;
	//! The rows the sink callback reported as returned
	std::vector<std::string> returned;
	//! What the table create callback saw: the default and the generated expression of every column
	std::vector<std::string> created_columns;
	bool builder_checks_passed = false;
	//! Whether the sink info refused the returning chunk of a statement without RETURNING
	bool returning_refused = true;
};

struct CatalogState {
	Store *store;
	duckdb_v2_vcatalog_scan_handle scan = nullptr;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	duckdb_v2_vcatalog_entry_handle items = nullptr;
	duckdb_v2_vcatalog_entry_handle counters = nullptr;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	duckdb_v2_vcatalog_scan_destroy(&state->scan);
	duckdb_v2_vcatalog_entry_destroy(&state->items);
	duckdb_v2_vcatalog_entry_destroy(&state->counters);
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

// --- The scan of "items": id, v, twice and the rowid, which is the id ---

struct ScanGlobal {
	std::vector<Item> items;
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
		global->items = store.items;
	}
	duckdb_v2_opaque state = {global, DestroyScanGlobal, nullptr};
	if (duckdb_v2_data_source_init_global_set_global_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		DestroyScanGlobal(global);
	}
}

int64_t Get(const Item &item, idx_t column) {
	switch (column) {
	case 1:
		return item.v;
	case 2:
		return 2 * item.v;
	default:
		// The id, and the rowid
		return item.id;
	}
}

// Writes `items` into the vectors of `chunk`, the vector at a position holding `columns[position]`
bool WriteItems(duckdb_v2_data_chunk_handle chunk, const std::vector<idx_t> &columns, const std::vector<Item> &items,
                duckdb_v2_error_info_handle *err) {
	for (idx_t i = 0; i < columns.size(); i++) {
		duckdb_v2_vector_handle vec = nullptr;
		void *raw = nullptr;
		if (duckdb_v2_data_chunk_get_vector(chunk, i, &vec, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE) {
			return false;
		}
		for (idx_t r = 0; r < items.size(); r++) {
			static_cast<int64_t *>(raw)[r] = Get(items[r], columns[i]);
		}
		if (i == 0 && duckdb_v2_vector_set_size(vec, items.size(), err) != DUCKDB_V2_ERROR_NONE) {
			return false;
		}
	}
	return true;
}

void ScanExec(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	idx_t column_count = 0;
	if (duckdb_v2_data_source_exec_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &global = *static_cast<ScanGlobal *>(global_ptr);
	std::vector<idx_t> columns;
	for (idx_t i = 0; i < column_count; i++) {
		idx_t column = 0;
		if (duckdb_v2_data_source_exec_get_column_index(info, i, &column, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		columns.push_back(column);
	}
	std::vector<Item> batch(global.items.begin() + static_cast<std::ptrdiff_t>(global.position), global.items.end());
	if (WriteItems(chunk, columns, batch, err)) {
		global.position = global.items.size();
	}
}

// --- The tables ---

bool SetValue(duckdb_v2_vcatalog_table_builder_handle builder, idx_t index, DUCKDB_V2_VCATALOG_COLUMN_VALUE value,
              duckdb_v2_error_info_handle *err) {
	return duckdb_v2_vcatalog_table_builder_set_column_value(builder, index, value, err) == DUCKDB_V2_ERROR_NONE;
}

bool SetDefault(duckdb_v2_vcatalog_table_builder_handle builder, idx_t index, std::string_view sql,
                duckdb_v2_error_info_handle *err) {
	return duckdb_v2_vcatalog_table_builder_set_column_default(builder, index, sql.data(), sql.size(), err) ==
	       DUCKDB_V2_ERROR_NONE;
}

bool AddColumn(duckdb_v2_vcatalog_table_builder_handle builder, std::string_view name,
               duckdb_v2_logical_type_handle type, duckdb_v2_error_info_handle *err) {
	return duckdb_v2_vcatalog_table_builder_add_column(builder, name.data(), name.size(), type, err) ==
	       DUCKDB_V2_ERROR_NONE;
}

duckdb_v2_vcatalog_entry_handle Build(duckdb_v2_vcatalog_table_builder_handle &builder, bool ok,
                                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	if (ok) {
		duckdb_v2_vcatalog_table_builder_build(&builder, &table, err);
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
	return table;
}

duckdb_v2_vcatalog_entry_handle BuildItems(duckdb_v2_logical_type_handle bigint, CatalogState &state,
                                           duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	std::string_view name = "items";
	std::string_view key = "PRIMARY KEY (id)";
	if (duckdb_v2_vcatalog_table_builder_create(state.schema, name.data(), name.size(), &builder, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	auto ok = AddColumn(builder, "id", bigint, err) && AddColumn(builder, "v", bigint, err) &&
	          AddColumn(builder, "twice", bigint, err);
	if (ok) {
		auto bad_value = static_cast<DUCKDB_V2_VCATALOG_COLUMN_VALUE>(9);
		state.store->builder_checks_passed =
		    // Out of bounds, an unknown kind, no builder
		    !SetValue(builder, 3, DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_DEFAULT, nullptr) &&
		    !SetValue(builder, 0, bad_value, nullptr) &&
		    !SetValue(nullptr, 0, DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_DEFAULT, nullptr) &&
		    // A default DuckDB evaluates must parse
		    !SetDefault(builder, 1, "((", nullptr);
	}
	ok =
	    ok && SetValue(builder, 0, DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_DEFAULT, err) &&
	    // Parses, but would not bind: DuckDB never binds it
	    SetDefault(builder, 0, "nextval('items_seq'::regclass)", err) && SetDefault(builder, 1, "7", err) &&
	    SetValue(builder, 2, DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_GENERATED, err) &&
	    duckdb_v2_vcatalog_table_builder_add_constraint(builder, key.data(), key.size(), err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_row_id(builder, true, err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_table_builder_set_scan(builder, state.scan, err) == DUCKDB_V2_ERROR_NONE;
	return Build(builder, ok, err);
}

duckdb_v2_vcatalog_entry_handle BuildCounters(duckdb_v2_logical_type_handle bigint, CatalogState &state,
                                              duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	std::string_view name = "counters";
	if (duckdb_v2_vcatalog_table_builder_create(state.schema, name.data(), name.size(), &builder, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	auto ok = AddColumn(builder, "n", bigint, err) &&
	          SetValue(builder, 0, DUCKDB_V2_VCATALOG_COLUMN_VALUE_REMOTE_DEFAULT, err) &&
	          // Not DuckDB's dialect: dropped, as DuckDB never evaluates it
	          SetDefault(builder, 0, "AUTO_INCREMENT ((", err) &&
	          duckdb_v2_vcatalog_table_builder_set_scan(builder, state.scan, err) == DUCKDB_V2_ERROR_NONE;
	return Build(builder, ok, err);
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
	auto ok = duckdb_v2_table_function_create(factory, &function, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_data_source_create(factory, &source, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_data_source_set_init_global_callback(source, ScanInitGlobal, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_data_source_set_exec_callback(source, ScanExec, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_table_function_set_data_source(function, source, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_table_function_set_projection_pushdown(function, true, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_vcatalog_scan_create(database, function, &state.scan, err) == DUCKDB_V2_ERROR_NONE &&
	          duckdb_v2_vcatalog_scan_set_bind_callback(state.scan, ScanBind, err) == DUCKDB_V2_ERROR_NONE;
	duckdb_v2_data_source_destroy(&source);
	duckdb_v2_table_function_destroy(&function);
	if (!ok) {
		return false;
	}
	auto bigint = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	state.items = BuildItems(bigint, state, err);
	if (state.items) {
		state.counters = BuildCounters(bigint, state, err);
	}
	duckdb_v2_logical_type_destroy(&bigint);
	return state.counters != nullptr;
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
	if (table_name == "items") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->items, err);
	} else if (table_name == "counters") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->counters, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state && duckdb_v2_vcatalog_table_list_add_entry(info, state->items, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_table_list_add_entry(info, state->counters, err);
	}
}

// Records the default and the generated expression of every column, then refuses the table
void TableCreate(duckdb_v2_vcatalog_entry_create_info_handle, duckdb_v2_vcatalog_table_create_info_handle table_info,
                 duckdb_v2_vcatalog_database_handle database, duckdb_v2_vcatalog_transaction_handle,
                 duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	idx_t count = 0;
	if (!state || duckdb_v2_vcatalog_table_create_get_column_count(table_info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::vector<std::string> columns;
	for (idx_t i = 0; i <= count; i++) {
		const char *sql = nullptr;
		idx_t sql_length = 0;
		bool has_default = false;
		bool generated = false;
		if (duckdb_v2_vcatalog_table_create_get_column_generated(table_info, i, &sql, &sql_length, &generated,
		                                                         nullptr) != DUCKDB_V2_ERROR_NONE) {
			// Out of bounds past the last column
			columns.push_back(i == count ? "end" : "error");
			break;
		}
		std::string column = generated ? "generated " + std::string(sql, sql_length) : "plain";
		if (duckdb_v2_vcatalog_table_create_get_column_default(table_info, i, &sql, &sql_length, &has_default, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		if (has_default) {
			column += " default " + std::string(sql, sql_length);
		}
		columns.push_back(column);
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	state->store->created_columns = columns;
	Fail(err, "recorded the table");
}

// --- The modify callbacks ---

struct ModifyState {
	Store *store;
	bool counters;
	DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind;
	bool returning;
	std::vector<idx_t> columns;
	idx_t identity_count;
};

void DestroyModifyState(void *ptr) {
	delete static_cast<ModifyState *>(ptr);
}

std::string RenderColumn(idx_t column) {
	switch (column) {
	case 0:
		return "id";
	case 1:
		return "v";
	case 2:
		return "twice";
	case ROW_ID_COLUMN:
		return "rowid";
	default:
		return "?";
	}
}

void ModifyBegin(duckdb_v2_vcatalog_table_modify_begin_info_handle info, duckdb_v2_vcatalog_database_handle database,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle table, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	auto catalog_state = GetState(database, err);
	auto kind = DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT;
	idx_t column_count = 0;
	idx_t identity_count = 0;
	bool returning = false;
	if (!catalog_state || duckdb_v2_vcatalog_table_modify_begin_get_kind(info, &kind, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_get_identity_count(info, &identity_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_is_returning(info, &returning, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *catalog_state->store;
	// The entry handles of a table compare by the table they reference, not by address: tell them apart by name
	const char *name = nullptr;
	idx_t name_length = 0;
	if (duckdb_v2_vcatalog_entry_get_name(table, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto state = new ModifyState {&store,        std::string_view(name, name_length) == "counters", kind, returning, {},
	                              identity_count};
	std::string rendered = kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT   ? "INSERT"
	                       : kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_UPDATE ? "UPDATE"
	                                                                              : "DELETE";
	for (idx_t position = 0; position < column_count + identity_count; position++) {
		idx_t column = 0;
		if (duckdb_v2_vcatalog_table_modify_begin_get_column_index(info, position, &column, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			delete state;
			return;
		}
		rendered += (position == column_count ? "|" : " ") + RenderColumn(column);
		if (position < column_count) {
			state->columns.push_back(column);
		}
	}
	if (returning) {
		rendered += " R";
	}
	{
		std::lock_guard<std::mutex> guard(store.lock);
		store.begins.push_back(rendered);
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

std::string Render(const Item &item) {
	return std::to_string(item.id) + ":" + std::to_string(item.v);
}

void ModifySink(duckdb_v2_vcatalog_table_modify_sink_info_handle info, duckdb_v2_vcatalog_database_handle,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                duckdb_v2_error_info_handle *err) {
	void *state_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	idx_t size = 0;
	idx_t vector_count = 0;
	if (duckdb_v2_vcatalog_table_modify_sink_get_state(info, &state_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_sink_get_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_size(chunk, &size, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector_count(chunk, &vector_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &state = *static_cast<ModifyState *>(state_ptr);
	auto &store = *state.store;
	duckdb_v2_data_chunk_handle returning = nullptr;
	auto has_returning =
	    duckdb_v2_vcatalog_table_modify_sink_get_returning_chunk(info, &returning, nullptr) == DUCKDB_V2_ERROR_NONE;
	std::lock_guard<std::mutex> guard(store.lock);
	if (has_returning != state.returning) {
		store.returning_refused = false;
	}
	if (state.counters) {
		store.counter_batches.push_back(std::to_string(vector_count) + "x" + std::to_string(size));
		return;
	}
	std::vector<Item> changed;
	for (idx_t r = 0; r < size; r++) {
		std::vector<int64_t> values(state.columns.size() + state.identity_count);
		for (idx_t p = 0; p < values.size(); p++) {
			if (!ReadBigint(chunk, p, r, values[p])) {
				Fail(err, "the store holds no NULL values");
				return;
			}
		}
		if (state.kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT) {
			Item item {store.next_id, 0};
			for (idx_t p = 0; p < state.columns.size(); p++) {
				(state.columns[p] == 0 ? item.id : item.v) = values[p];
			}
			if (item.id == store.next_id) {
				store.next_id++;
			}
			store.items.push_back(item);
			changed.push_back(item);
			continue;
		}
		auto rowid = values.back();
		auto entry =
		    std::find_if(store.items.begin(), store.items.end(), [&](const Item &item) { return item.id == rowid; });
		if (entry == store.items.end()) {
			continue;
		}
		if (state.kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE) {
			changed.push_back(*entry);
			store.items.erase(entry);
			continue;
		}
		for (idx_t p = 0; p < state.columns.size(); p++) {
			(state.columns[p] == 0 ? entry->id : entry->v) = values[p];
		}
		changed.push_back(*entry);
	}
	if (!state.returning) {
		return;
	}
	// The columns of the table, and the rowid of a delete
	std::vector<idx_t> columns = {0, 1, 2};
	if (state.kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE) {
		columns.push_back(ROW_ID_COLUMN);
	}
	if (WriteItems(returning, columns, changed, err)) {
		for (auto &item : changed) {
			store.returned.push_back(Render(item));
		}
	}
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, Store &store) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	std::string_view name = "vvalue";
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
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_begin_callback(vcatalog, ModifyBegin, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_sink_callback(vcatalog, ModifySink, nullptr) == DUCKDB_V2_ERROR_NONE);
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

idx_t Returned(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto count = DrainRowCount(result);
	duckdb_v2_result_destroy(&result);
	return count;
}

// The rows of the first chunk of a result of BIGINT columns, as "a,b c,d"
std::string Rendered(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	std::string rendered;
	auto chunk = StepChunk(result);
	if (chunk) {
		idx_t size = 0;
		idx_t vector_count = 0;
		REQUIRE(duckdb_v2_data_chunk_get_size(chunk, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_get_vector_count(chunk, &vector_count, nullptr) == DUCKDB_V2_ERROR_NONE);
		for (idx_t r = 0; r < size; r++) {
			rendered += r ? " " : "";
			for (idx_t c = 0; c < vector_count; c++) {
				int64_t value = 0;
				rendered += (c ? "," : "") + (ReadBigint(chunk, c, r, value) ? std::to_string(value) : "NULL");
			}
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	DrainRowCount(result);
	duckdb_v2_result_destroy(&result);
	return rendered;
}

std::string Items(Store &store) {
	std::lock_guard<std::mutex> guard(store.lock);
	auto items = store.items;
	std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.id < b.id; });
	std::string result;
	for (auto &item : items) {
		result += (result.empty() ? "" : " ") + Render(item);
	}
	return result;
}

std::vector<std::string> TakeBegins(Store &store) {
	std::lock_guard<std::mutex> guard(store.lock);
	auto result = store.begins;
	store.begins.clear();
	return result;
}

struct ValueFixture {
	Store store;
	EnvFixture fx;

	ValueFixture() {
		auto rc = duckdb_v2_connection_register_vcatalog(fx.conn, MakeVCatalog(fx.factory, store), nullptr);
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vvalue)") == DUCKDB_V2_ERROR_NONE);
	}
};

TEST_CASE("V2 vcatalog column values: the store fills in columns an INSERT leaves out", "[capi_v2][vcatalog]") {
	ValueFixture f;
	auto conn = f.fx.conn;
	// The id is not sent, and the generated column never is
	REQUIRE(Changed(conn, "INSERT INTO db.items (v) VALUES (30), (40)") == 2);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT v"});
	REQUIRE(Items(f.store) == "1:10 2:20 100:30 101:40");
	// Without a column list the values are for the columns that are not generated; a listed id is sent
	REQUIRE(Changed(conn, "INSERT INTO db.items VALUES (5, 50)") == 1);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT id v"});
	// DEFAULT in every row leaves the id out; DuckDB evaluates the default of v
	REQUIRE(Changed(conn, "INSERT INTO db.items VALUES (DEFAULT, 60), (DEFAULT, DEFAULT)") == 2);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT v"});
	REQUIRE(Changed(conn, "INSERT INTO db.items DEFAULT VALUES") == 1);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT v"});
	REQUIRE(Items(f.store) == "1:10 2:20 5:50 100:30 101:40 102:60 103:7 104:7");
	// An INSERT ... SELECT leaves out what its column list leaves out
	REQUIRE(Changed(conn, "INSERT INTO db.items (v) SELECT 70") == 1);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT v"});
	// A table with no column DuckDB fills in receives batches without columns
	REQUIRE(Changed(conn, "INSERT INTO db.counters DEFAULT VALUES") == 1);
	REQUIRE(Changed(conn, "INSERT INTO db.counters VALUES (DEFAULT), (DEFAULT)") == 2);
	REQUIRE(Changed(conn, "INSERT INTO db.counters VALUES (3)") == 1);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT", "INSERT", "INSERT id"});
	REQUIRE(f.store.counter_batches == std::vector<std::string> {"0x1", "0x2", "1x1"});
	REQUIRE(f.store.builder_checks_passed);
	REQUIRE(f.store.returning_refused);
}

TEST_CASE("V2 vcatalog column values: what DuckDB cannot write fails", "[capi_v2][vcatalog]") {
	ValueFixture f;
	auto conn = f.fx.conn;
	auto mixed = ErrorText(conn, "INSERT INTO db.items VALUES (DEFAULT, 1), (7, 2)");
	REQUIRE(mixed.find("Mixing DEFAULT and values for the column \"id\" is not supported") != std::string::npos);
	REQUIRE(ErrorText(conn, "INSERT INTO db.items (twice) VALUES (1)").find("generated column") != std::string::npos);
	REQUIRE(ErrorText(conn, "INSERT INTO db.items VALUES (1, 2, 3)").find("3 values were supplied") !=
	        std::string::npos);
	REQUIRE(ErrorText(conn, "UPDATE db.items SET twice = 1").find("generated column") != std::string::npos);
	REQUIRE(ErrorText(conn, "UPDATE db.items SET id = DEFAULT").find("Setting the column \"id\" to DEFAULT") !=
	        std::string::npos);
	REQUIRE(ErrorText(conn, "INSERT INTO db.items (v) VALUES (1) ON CONFLICT DO NOTHING")
	            .find("leaves out the column \"id\" is not supported") != std::string::npos);
	REQUIRE(ErrorText(conn,
	                  "MERGE INTO db.items t USING (SELECT 1 AS v) s ON t.v = s.v WHEN NOT MATCHED THEN INSERT (v) "
	                  "VALUES (s.v)")
	            .find("leaves out the column \"id\" is not supported") != std::string::npos);
	REQUIRE(Items(f.store) == "1:10 2:20");
	// What is left out may be written: SET v = DEFAULT evaluates the default DuckDB has
	REQUIRE(Changed(conn, "UPDATE db.items SET v = DEFAULT WHERE id = 2") == 1);
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"UPDATE v|rowid"});
	REQUIRE(Items(f.store) == "1:10 2:7");
}

TEST_CASE("V2 vcatalog column values: too many values are reported as for a native table", "[capi_v2][vcatalog]") {
	ValueFixture f;
	auto conn = f.fx.conn;
	// A native table with a generated column takes values for its other columns
	REQUIRE(RunSql(conn, "CREATE TABLE native (id BIGINT, v BIGINT, twice AS (v * 2))") == DUCKDB_V2_ERROR_NONE);
	auto native = ErrorText(conn, "INSERT INTO native VALUES (1, 2, 3)");
	CAPTURE(native);
	REQUIRE(native.find("table \"native\" has 2 columns but 3 values were supplied") != std::string::npos);
	// So does a table whose store fills in a column, without a column list in the statement
	for (auto sql : {"INSERT INTO db.items VALUES (1, 2, 3)", "INSERT INTO db.items SELECT 1, 2, 3",
	                 "INSERT INTO db.items VALUES (1, 2, 3) ON CONFLICT DO NOTHING",
	                 "INSERT INTO db.items SELECT 1, 2, 3 ON CONFLICT DO NOTHING"}) {
		auto error = ErrorText(conn, sql);
		CAPTURE(sql, error);
		REQUIRE(error.find("table \"items\" has 2 columns but 3 values were supplied") != std::string::npos);
	}
	// A column list of the statement is reported as one
	auto listed = ErrorText(conn, "INSERT INTO db.items (v) VALUES (1, 2)");
	CAPTURE(listed);
	REQUIRE(listed.find("Column name/value mismatch for insert on \"items\": expected 1 columns but 2 values were "
	                    "supplied") != std::string::npos);
	REQUIRE(Items(f.store) == "1:10 2:20");
}

TEST_CASE("V2 vcatalog column values: DESCRIBE shows the defaults of the store", "[capi_v2][vcatalog]") {
	ValueFixture f;
	auto conn = f.fx.conn;
	// The default of id is shown but never bound; that of the counters did not parse, so there is none
	REQUIRE(Returned(conn, "SELECT 1 FROM (DESCRIBE db.items) WHERE column_name = 'id' AND \"default\" LIKE "
	                       "'%nextval%items_seq%'") == 1);
	REQUIRE(Returned(conn, "SELECT 1 FROM (DESCRIBE db.items) WHERE column_name = 'v' AND \"default\" = '7'") == 1);
	REQUIRE(Returned(conn, "SELECT 1 FROM (DESCRIBE db.counters) WHERE \"default\" IS NULL") == 1);
	// The generated column is read like any other
	REQUIRE(Returned(conn, "SELECT twice FROM db.items WHERE twice = 40") == 1);
}

TEST_CASE("V2 vcatalog column values: RETURNING returns the rows the sink reports", "[capi_v2][vcatalog]") {
	ValueFixture f;
	auto conn = f.fx.conn;
	// The values the store filled in come back
	REQUIRE(Rendered(conn, "INSERT INTO db.items (v) VALUES (30), (40) RETURNING id, twice") == "100,60 101,80");
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"INSERT v R"});
	REQUIRE(Rendered(conn, "INSERT INTO db.items (v) VALUES (50) RETURNING *") == "102,50,100");
	TakeBegins(f.store);
	REQUIRE(Rendered(conn, "UPDATE db.items SET v = v + 1 WHERE id = 1 RETURNING twice, id") == "22,1");
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"UPDATE v|rowid R"});
	// A delete returns the virtual columns too
	REQUIRE(Rendered(conn, "DELETE FROM db.items WHERE id = 2 RETURNING rowid, v, twice") == "2,20,40");
	REQUIRE(TakeBegins(f.store) == std::vector<std::string> {"DELETE|rowid R"});
	// Rows the sink does not report are not returned
	REQUIRE(Rendered(conn, "DELETE FROM db.items WHERE id = 99 RETURNING id").empty());
	TakeBegins(f.store);
	REQUIRE(f.store.returned == std::vector<std::string> {"100:30", "101:40", "102:50", "1:11", "2:20"});
	REQUIRE(Items(f.store) == "1:11 100:30 101:40 102:50");
	REQUIRE(f.store.returning_refused);
}

TEST_CASE("V2 vcatalog column values: CREATE TABLE hands out generated columns", "[capi_v2][vcatalog]") {
	ValueFixture f;
	auto conn = f.fx.conn;
	REQUIRE(ErrorText(conn, "CREATE TABLE db.made (a BIGINT DEFAULT 4, b BIGINT GENERATED ALWAYS AS (a * 2), "
	                        "c AS (a + 1))")
	            .find("recorded the table") != std::string::npos);
	REQUIRE(f.store.created_columns ==
	        std::vector<std::string> {"plain default 4", "generated (a * 2)", "generated (a + 1)", "end"});
}

} // namespace vcatalog_column_value

} // namespace test_capi_v2
