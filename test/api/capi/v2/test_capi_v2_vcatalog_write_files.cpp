#include "test_capi_v2.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vcatalog write stage tests: a database type whose inserts write parquet
// files through the table modify plan callback, and whose sink callback
// receives one row of statistics per file. The files are read back with
// read_parquet, parquet_schema and parquet_metadata.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

// Named, so the unity build does not mix these helpers with those of the other vcatalog tests.
namespace vcatalog_write_files {

enum class PlanMode {
	ROWS,
	PARTITIONED,
	PARTITION_PATH,
	SINGLE_FILE,
	ROW_GROUP_BYTES,
	ROW_GROUP_BYTES_AND_ROWS,
	ENCRYPTED,
	UNKNOWN_FORMAT,
	BAD_OPTION,
	BAD_COLUMN,
	BAD_PARTITION_PATH,
	INLINED,
	INLINED_WITHOUT_FILES
};

constexpr const char *ENCRYPTION_KEY = "0123456789112345";

struct WrittenFile {
	std::string path;
	uint64_t count;
	std::string partition_keys;
	std::string extra_info;
};

// What the plan callback does, and what the callbacks saw. Carried in the vcatalog's user data.
struct FileStore {
	std::mutex lock;
	PlanMode mode = PlanMode::ROWS;
	std::string path;
	idx_t plans = 0;
	//! The columns of the table CREATE TABLE AS creates, as the plan callback saw them
	std::string create_columns;
	//! Whether the plan callback saw a table, and the create info of none
	bool plan_table_checked = true;
	//! Whether the begin callback saw the columns of the written files
	bool begin_checked = true;
	idx_t begins_writing_files = 0;
	idx_t rows_sunk = 0;
	//! For PlanMode::INLINED: the limit, the table the plan callback named, and the rows the sink received as rows
	idx_t inline_limit = 0;
	std::string plan_table_name;
	std::vector<int32_t> held_values;
	//! Whether a batch that held rows did not have the columns of the table, or a file batch claimed to hold rows
	bool holds_rows_checked = true;
	std::vector<WrittenFile> files;
	idx_t finalizes = 0;
	idx_t states_destroyed = 0;
	//! Whether the begin callback chooses the path and the field id of `begin_field` of each execution
	bool begin_chooses_path = false;
	std::string begin_dir;
	std::string begin_field;
	idx_t begin_paths = 0;
	//! What the begin callback saw when it set a generic option, or a path without a write stage
	std::string begin_generic_option_error;
	bool begin_path_without_stage_failed = false;
	//! What the plan callback saw of each UPDATE and DELETE: "<kind> <statement> <returning>"
	std::vector<std::string> row_changes;
	//! Whether the write and overwrite functions failed for every UPDATE and DELETE
	bool row_change_writes_refused = true;
	//! Whether the plan callback refuses updates and deletes
	bool refuse_row_changes = false;
};

struct CatalogState {
	FileStore *store;
	duckdb_v2_vcatalog_scan_handle scan = nullptr;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	duckdb_v2_vcatalog_entry_handle events = nullptr;
	std::vector<duckdb_v2_vcatalog_entry_handle> created;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	duckdb_v2_vcatalog_scan_destroy(&state->scan);
	duckdb_v2_vcatalog_entry_destroy(&state->events);
	for (auto &table : state->created) {
		duckdb_v2_vcatalog_entry_destroy(&table);
	}
	duckdb_v2_vcatalog_schema_destroy(&state->schema);
	delete state;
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
	duckdb_v2_opaque state = {new CatalogState {static_cast<FileStore *>(user_data)}, DestroyCatalogState, nullptr};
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

// The rows live in the files: the scan of the table finds none
void ScanExec(duckdb_v2_data_source_exec_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}

duckdb_v2_logical_type_handle MakeType(duckdb_v2_factory_handle factory, DUCKDB_V2_LOGICAL_TYPE_ID id) {
	duckdb_v2_logical_type_handle type = nullptr;
	duckdb_v2_factory_create_type_from_id(factory, id, nullptr, nullptr, nullptr, 0, &type, nullptr);
	return type;
}

duckdb_v2_logical_type_handle MakeTypeFromText(duckdb_v2_factory_handle factory, std::string_view text) {
	duckdb_v2_logical_type_handle type = nullptr;
	duckdb_v2_factory_create_type_from_text(factory, text.data(), text.size(), &type, nullptr);
	return type;
}

bool EnsureCatalog(duckdb_v2_vcatalog_database_handle database, duckdb_v2_context_handle context, CatalogState &state,
                   duckdb_v2_error_info_handle *err) {
	if (state.schema) {
		return true;
	}
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_vcatalog_schema_builder_handle schema_builder = nullptr;
	duckdb_v2_table_function_handle function = nullptr;
	duckdb_v2_data_source_handle source = nullptr;
	std::string_view main_name = "main";
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_schema_builder_create(database, main_name.data(), main_name.size(), &schema_builder, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_schema_builder_build(&schema_builder, &state.schema, err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vcatalog_schema_builder_destroy(&schema_builder);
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
	// events (id BIGINT, grp VARCHAR NOT NULL, val INTEGER), with a row id so that MERGE INTO can match its rows
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	std::string_view name = "events";
	if (duckdb_v2_vcatalog_table_builder_create(state.schema, name.data(), name.size(), &builder, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	const std::pair<std::string_view, DUCKDB_V2_LOGICAL_TYPE_ID> columns[] = {
	    {"id", DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT},
	    {"grp", DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR},
	    {"val", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER}};
	for (auto &column : columns) {
		auto type = MakeType(factory, column.second);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_builder_add_column(builder, column.first.data(), column.first.size(), type,
			                                                 err);
		}
		duckdb_v2_logical_type_destroy(&type);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_column_not_null(builder, 1, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_row_id(builder, true, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_set_scan(builder, state.scan, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_build(&builder, &state.events, err);
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
	return rc == DUCKDB_V2_ERROR_NONE;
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
	if (std::string_view(name, name_length) == "events") {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->events, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		duckdb_v2_vcatalog_table_list_add_entry(info, state->events, err);
	}
}

// CREATE TABLE AS: a table of the columns the query produces
void TableCreate(duckdb_v2_vcatalog_entry_create_info_handle info,
                 duckdb_v2_vcatalog_table_create_info_handle table_info, duckdb_v2_vcatalog_database_handle database,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle schema,
                 duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	const char *name = nullptr;
	idx_t name_length = 0;
	idx_t column_count = 0;
	duckdb_v2_vcatalog_table_builder_handle builder = nullptr;
	if (!state || duckdb_v2_vcatalog_entry_create_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_create_get_column_count(table_info, &column_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_builder_create(schema, name, name_length, &builder, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto rc = DUCKDB_V2_ERROR_NONE;
	for (idx_t i = 0; i < column_count && rc == DUCKDB_V2_ERROR_NONE; i++) {
		const char *column_name = nullptr;
		idx_t column_name_length = 0;
		duckdb_v2_logical_type_handle type = nullptr;
		rc = duckdb_v2_vcatalog_table_create_get_column_name(table_info, i, &column_name, &column_name_length, err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_create_get_column_type(table_info, i, &type, err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_vcatalog_table_builder_add_column(builder, column_name, column_name_length, type, err);
		}
		duckdb_v2_logical_type_destroy(&type);
	}
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_vcatalog_table_builder_build(&builder, &table, err);
	}
	duckdb_v2_vcatalog_table_builder_destroy(&builder);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::lock_guard<std::mutex> guard(state->store->lock);
	state->created.push_back(table);
	duckdb_v2_vcatalog_table_create_set_entry(table_info, table, err);
}

// --- The plan callback: the write stage of each mode ---

DUCKDB_V2_ERROR SetOption(duckdb_v2_vcatalog_table_modify_plan_info_handle info, std::string_view name,
                          duckdb_v2_value_handle value, duckdb_v2_error_info_handle *err) {
	auto rc = duckdb_v2_vcatalog_table_modify_plan_set_write_option(info, name.data(), name.size(), value, err);
	duckdb_v2_value_destroy(&value);
	return rc;
}

DUCKDB_V2_ERROR AddColumn(duckdb_v2_vcatalog_table_modify_plan_info_handle info, std::string_view name,
                          std::string_view expression, duckdb_v2_error_info_handle *err) {
	return duckdb_v2_vcatalog_table_modify_plan_add_write_column(info, name.data(), name.size(), expression.data(),
	                                                             expression.size(), err);
}

duckdb_v2_value_handle ValueFromText(duckdb_v2_factory_handle factory, std::string_view type_text,
                                     std::string_view text) {
	auto type = MakeTypeFromText(factory, type_text);
	duckdb_v2_value_handle varchar = nullptr;
	duckdb_v2_value_handle value = nullptr;
	duckdb_v2_value_create_varchar(factory, text.data(), text.size(), &varchar, nullptr);
	duckdb_v2_value_cast(factory, varchar, type, &value, nullptr);
	duckdb_v2_value_destroy(&varchar);
	duckdb_v2_logical_type_destroy(&type);
	return value;
}

duckdb_v2_value_handle BigintValue(duckdb_v2_factory_handle factory, int64_t payload) {
	duckdb_v2_value_handle value = nullptr;
	duckdb_v2_value_create_bigint(factory, payload, &value, nullptr);
	return value;
}

duckdb_v2_value_handle VarcharValue(duckdb_v2_factory_handle factory, std::string_view text) {
	duckdb_v2_value_handle value = nullptr;
	duckdb_v2_value_create_varchar(factory, text.data(), text.size(), &value, nullptr);
	return value;
}

std::string DescribeCreateColumns(duckdb_v2_vcatalog_table_create_info_handle create_info) {
	idx_t count = 0;
	std::string result;
	duckdb_v2_vcatalog_table_create_get_column_count(create_info, &count, nullptr);
	for (idx_t i = 0; i < count; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_vcatalog_table_create_get_column_name(create_info, i, &name, &name_length, nullptr);
		result += (i ? " " : "") + std::string(name, name_length);
	}
	return result;
}

// An UPDATE or a DELETE: the plan callback reports what it is, and can only refuse it
void PlanRowChanges(duckdb_v2_vcatalog_table_modify_plan_info_handle info, FileStore &store,
                    DUCKDB_V2_VCATALOG_TABLE_MODIFICATION kind, duckdb_v2_error_info_handle *err) {
	auto statement_type = DUCKDB_V2_STATEMENT_TYPE_INVALID;
	bool returning = false;
	if (duckdb_v2_vcatalog_table_modify_plan_get_statement_type(info, &statement_type, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_plan_is_returning(info, &returning, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto fails = [](DUCKDB_V2_ERROR rc, duckdb_v2_error_info_handle &call_err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		auto refused =
		    rc == DUCKDB_V2_ERROR_INPUT_INVALID && call_err &&
		    duckdb_v2_error_info_get_text(call_err, &text, &text_length) == DUCKDB_V2_ERROR_NONE &&
		    std::string(text, text_length).find("applies only to the plan of an insert") != std::string::npos;
		duckdb_v2_error_info_destroy(&call_err);
		return refused;
	};
	std::string_view parquet = "parquet";
	std::string_view path = "unused.parquet";
	duckdb_v2_error_info_handle write_err = nullptr;
	auto writes_refused = fails(duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(),
	                                                                             path.data(), path.size(), &write_err),
	                            write_err);
	bool is_overwrite = false;
	duckdb_v2_error_info_handle overwrite_err = nullptr;
	writes_refused =
	    fails(duckdb_v2_vcatalog_table_modify_plan_is_overwrite(info, &is_overwrite, &overwrite_err), overwrite_err) &&
	    writes_refused;
	duckdb_v2_error_info_handle limit_err = nullptr;
	writes_refused = fails(duckdb_v2_vcatalog_table_modify_plan_set_inline_row_limit(info, 1, &limit_err), limit_err) &&
	                 writes_refused;
	std::string kind_name = kind == DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_DELETE ? "DELETE" : "UPDATE";
	std::string statement_name = statement_type == DUCKDB_V2_STATEMENT_TYPE_MERGE_INTO ? "MERGE_INTO"
	                             : statement_type == DUCKDB_V2_STATEMENT_TYPE_DELETE   ? "DELETE"
	                             : statement_type == DUCKDB_V2_STATEMENT_TYPE_UPDATE   ? "UPDATE"
	                                                                                   : "OTHER";
	std::lock_guard<std::mutex> guard(store.lock);
	store.row_changes.push_back(kind_name + " " + statement_name + " " + (returning ? "true" : "false"));
	store.row_change_writes_refused = store.row_change_writes_refused && writes_refused;
	if (store.refuse_row_changes) {
		auto text = "vfiles refuses " + kind_name + " in " + statement_name;
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED);
		duckdb_v2_error_info_set_text(*err, text.data(), text.size());
	}
}

void ModifyPlan(duckdb_v2_vcatalog_table_modify_plan_info_handle info, duckdb_v2_vcatalog_database_handle database,
                duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle schema,
                duckdb_v2_vcatalog_entry_handle table, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_vcatalog_table_create_info_handle create_info = nullptr;
	if (!state || duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_plan_get_create_info(info, &create_info, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *state->store;
	auto kind = DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT;
	if (duckdb_v2_vcatalog_table_modify_plan_get_kind(info, &kind, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (kind != DUCKDB_V2_VCATALOG_TABLE_MODIFICATION_INSERT) {
		PlanRowChanges(info, store, kind, err);
		return;
	}
	PlanMode mode;
	std::string path;
	{
		std::lock_guard<std::mutex> guard(store.lock);
		store.plans++;
		// An insert has a table and no create info, a CREATE TABLE AS the other way round
		if (!schema || (table == nullptr) == (create_info == nullptr)) {
			store.plan_table_checked = false;
		}
		if (create_info) {
			store.create_columns = DescribeCreateColumns(create_info);
		}
		mode = store.mode;
		path = store.path;
		const char *table_name = nullptr;
		idx_t table_name_length = 0;
		if (duckdb_v2_vcatalog_table_modify_plan_get_table_name(info, &table_name, &table_name_length, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		store.plan_table_name.assign(table_name, table_name_length);
	}
	std::string_view parquet = "parquet";
	switch (mode) {
	case PlanMode::ROWS:
		return;
	case PlanMode::UNKNOWN_FORMAT: {
		std::string_view format = "no_such_format";
		duckdb_v2_vcatalog_table_modify_plan_write_files(info, format.data(), format.size(), path.data(), path.size(),
		                                                 err);
		return;
	}
	case PlanMode::BAD_OPTION:
		if (duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                     path.size(), err) == DUCKDB_V2_ERROR_NONE) {
			SetOption(info, "no_such_option", BigintValue(factory, 1), err);
		}
		return;
	case PlanMode::BAD_COLUMN:
		if (duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                     path.size(), err) == DUCKDB_V2_ERROR_NONE) {
			AddColumn(info, "x", "no_such_column + 1", err);
		}
		return;
	case PlanMode::SINGLE_FILE:
		duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(), path.size(),
		                                                 err);
		return;
	case PlanMode::ROW_GROUP_BYTES:
	case PlanMode::ROW_GROUP_BYTES_AND_ROWS: {
		// Row groups limited by their size in bytes only, or also by a row count
		auto rc = duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                           path.size(), err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(info, "ROW_GROUP_SIZE_BYTES", VarcharValue(factory, "100MB"), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && mode == PlanMode::ROW_GROUP_BYTES_AND_ROWS) {
			SetOption(info, "ROW_GROUP_SIZE", BigintValue(factory, 100000), err);
		}
		return;
	}
	case PlanMode::PARTITION_PATH:
	case PlanMode::BAD_PARTITION_PATH: {
		// Partitioned by grp into directories named by an expression, not grp=<value>; without PARTITION_BY it fails
		auto rc = duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                           path.size(), err);
		if (rc == DUCKDB_V2_ERROR_NONE && mode == PlanMode::PARTITION_PATH) {
			rc = SetOption(info, "PARTITION_BY", VarcharValue(factory, "grp"), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && mode == PlanMode::PARTITION_PATH) {
			rc = SetOption(info, "WRITE_PARTITION_COLUMNS", ValueFromText(factory, "BOOLEAN", "true"), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			SetOption(info, "PARTITION_PATH", VarcharValue(factory, "'part-' || upper(grp)"), err);
		}
		return;
	}
	case PlanMode::INLINED: {
		// Rotated files in a directory, the rows sorted by val descending, and small inserts held back as rows
		auto rc = duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                           path.size(), err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(info, "file_size_bytes", BigintValue(factory, 1000000), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			std::string_view order_by = "val DESC";
			rc = duckdb_v2_vcatalog_table_modify_plan_set_order_by(info, order_by.data(), order_by.size(), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			duckdb_v2_vcatalog_table_modify_plan_set_inline_row_limit(info, store.inline_limit, err);
		}
		return;
	}
	case PlanMode::INLINED_WITHOUT_FILES:
		duckdb_v2_vcatalog_table_modify_plan_set_inline_row_limit(info, 5, err);
		return;
	case PlanMode::ENCRYPTED: {
		if (duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                     path.size(), err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		// The key is a value: it appears in no SQL text
		auto key = std::string("{'footer_key_value': ") + ENCRYPTION_KEY + "}";
		SetOption(info, "ENCRYPTION_CONFIG", ValueFromText(factory, "STRUCT(footer_key_value BLOB)", key), err);
		return;
	}
	case PlanMode::PARTITIONED: {
		// The files hold id, grp and val with field ids, partitioned by a bucket computed from the id that the files
		// do not hold, and rotated after every row group; the rows are written in order of val
		auto rc = duckdb_v2_vcatalog_table_modify_plan_write_files(info, parquet.data(), parquet.size(), path.data(),
		                                                           path.size(), err);
		const std::pair<std::string_view, std::string_view> write_columns[] = {
		    {"id", "id"}, {"grp", "upper(grp)"}, {"val", "val"}, {"bucket", "id % 2"}};
		for (auto &column : write_columns) {
			if (rc == DUCKDB_V2_ERROR_NONE) {
				rc = AddColumn(info, column.first, column.second, err);
			}
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(info, "partition_by", VarcharValue(factory, "bucket"), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(info, "WRITE_PARTITION_COLUMNS", ValueFromText(factory, "BOOLEAN", "false"), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(info, "row_group_size", BigintValue(factory, 100), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(info, "row_groups_per_file", BigintValue(factory, 1), err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = SetOption(
			    info, "field_ids",
			    ValueFromText(factory, "STRUCT(id INTEGER, grp INTEGER, val INTEGER)", "{'id': 7, 'grp': 8, 'val': 9}"),
			    err);
		}
		if (rc == DUCKDB_V2_ERROR_NONE) {
			std::string_view order_by = "val";
			duckdb_v2_vcatalog_table_modify_plan_set_order_by(info, order_by.data(), order_by.size(), err);
		}
		return;
	}
	}
}

// --- The modify callbacks: record the files ---

struct ModifyState {
	FileStore *store;
};

void DestroyModifyState(void *ptr) {
	auto state = static_cast<ModifyState *>(ptr);
	{
		std::lock_guard<std::mutex> guard(state->store->lock);
		state->store->states_destroyed++;
	}
	delete state;
}

std::string ErrorMessage(duckdb_v2_error_info_handle err) {
	const char *text = nullptr;
	idx_t text_length = 0;
	if (!err || duckdb_v2_error_info_get_text(err, &text, &text_length) != DUCKDB_V2_ERROR_NONE) {
		return std::string();
	}
	return std::string(text, text_length);
}

// Writes each execution to a file of its own, with a field id of its own
void ChooseWritePath(duckdb_v2_vcatalog_table_modify_begin_info_handle info, duckdb_v2_factory_handle factory,
                     FileStore &store, bool writes_files) {
	std::lock_guard<std::mutex> guard(store.lock);
	if (!writes_files) {
		std::string_view path = "unused.parquet";
		duckdb_v2_error_info_handle path_err = nullptr;
		store.begin_path_without_stage_failed =
		    duckdb_v2_vcatalog_table_modify_begin_set_write_path(info, path.data(), path.size(), &path_err) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID &&
		    ErrorMessage(path_err).find("writes no files") != std::string::npos;
		duckdb_v2_error_info_destroy(&path_err);
		return;
	}
	auto n = ++store.begin_paths;
	auto path = store.begin_dir + "/begin_" + std::to_string(n) + ".parquet";
	auto field_ids = ValueFromText(factory, "STRUCT(" + store.begin_field + " INTEGER)",
	                               "{'" + store.begin_field + "': " + std::to_string(100 + n) + "}");
	std::string_view field_ids_name = "FIELD_IDS";
	if (duckdb_v2_vcatalog_table_modify_begin_set_write_path(info, path.data(), path.size(), nullptr) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_set_write_option(info, field_ids_name.data(), field_ids_name.size(),
	                                                           field_ids, nullptr) != DUCKDB_V2_ERROR_NONE) {
		store.begin_checked = false;
	}
	duckdb_v2_value_destroy(&field_ids);
	// A generic option shapes the plan: only the plan callback sets it
	auto bucket = VarcharValue(factory, "id");
	std::string_view partition_by = "partition_by";
	duckdb_v2_error_info_handle option_err = nullptr;
	if (duckdb_v2_vcatalog_table_modify_begin_set_write_option(info, partition_by.data(), partition_by.size(), bucket,
	                                                           &option_err) == DUCKDB_V2_ERROR_INPUT_INVALID) {
		store.begin_generic_option_error = ErrorMessage(option_err);
	}
	duckdb_v2_error_info_destroy(&option_err);
	duckdb_v2_value_destroy(&bucket);
}

void ModifyBegin(duckdb_v2_vcatalog_table_modify_begin_info_handle info, duckdb_v2_vcatalog_database_handle database,
                 duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle,
                 duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	bool writes_files = false;
	idx_t column_count = 0;
	idx_t identity_count = 0;
	duckdb_v2_factory_handle factory = nullptr;
	if (!state ||
	    duckdb_v2_vcatalog_table_modify_begin_writes_files(info, &writes_files, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_modify_begin_get_identity_count(info, &identity_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *state->store;
	if (store.begin_chooses_path) {
		ChooseWritePath(info, factory, store, writes_files);
	}
	if (writes_files) {
		// The statistics are no columns of the table; the maps arrive as text
		idx_t index = 0;
		auto varchar = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
		auto checked =
		    column_count == 7 && identity_count == 0 &&
		    duckdb_v2_vcatalog_table_modify_begin_get_column_index(info, 0, &index, nullptr) != DUCKDB_V2_ERROR_NONE &&
		    duckdb_v2_vcatalog_table_modify_begin_set_column_type(info, 5, varchar, err) == DUCKDB_V2_ERROR_NONE &&
		    duckdb_v2_vcatalog_table_modify_begin_set_column_type(info, 6, varchar, err) == DUCKDB_V2_ERROR_NONE;
		duckdb_v2_logical_type_destroy(&varchar);
		std::lock_guard<std::mutex> guard(store.lock);
		store.begins_writing_files++;
		if (!checked) {
			store.begin_checked = false;
		}
	}
	auto modify_state = new ModifyState {&store};
	duckdb_v2_opaque opaque = {modify_state, DestroyModifyState, nullptr};
	if (duckdb_v2_vcatalog_table_modify_begin_set_state(info, &opaque, err) != DUCKDB_V2_ERROR_NONE) {
		DestroyModifyState(modify_state);
	}
}

bool ReadText(duckdb_v2_data_chunk_handle chunk, idx_t position, idx_t row, std::string &out) {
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
	out = std::string(Convert(static_cast<const duckdb_v2_bytes *>(view.data)[index]));
	return true;
}

bool ReadUbigint(duckdb_v2_data_chunk_handle chunk, idx_t position, idx_t row, uint64_t &out) {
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
	out = static_cast<const uint64_t *>(view.data)[index];
	return true;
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
	bool holds_rows = false;
	if (duckdb_v2_vcatalog_table_modify_sink_holds_rows(info, &holds_rows, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *state->store;
	std::lock_guard<std::mutex> guard(store.lock);
	if (holds_rows) {
		// every column of the table, in table order
		if (column_count != 3) {
			store.holds_rows_checked = false;
			return;
		}
		duckdb_v2_vector_handle vec = nullptr;
		duckdb_v2_vector_view view {};
		if (duckdb_v2_data_chunk_get_vector(chunk, 2, &vec, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_vector_flatten(vec, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_vector_get_view(vec, &view, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		for (idx_t r = 0; r < size; r++) {
			store.held_values.push_back(static_cast<const int32_t *>(view.data)[SelAt(view.sel, r)]);
		}
		return;
	}
	if (column_count != 7) {
		store.rows_sunk += size;
		return;
	}
	for (idx_t r = 0; r < size; r++) {
		WrittenFile file;
		if (!ReadText(chunk, 0, r, file.path) || !ReadUbigint(chunk, 1, r, file.count) ||
		    !ReadText(chunk, 6, r, file.extra_info)) {
			duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
			return;
		}
		// The partition keys are NULL when the write is not partitioned
		ReadText(chunk, 5, r, file.partition_keys);
		store.files.push_back(std::move(file));
	}
}

void ModifyFinalize(duckdb_v2_vcatalog_table_modify_finalize_info_handle, duckdb_v2_vcatalog_database_handle database,
                    duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		std::lock_guard<std::mutex> guard(state->store->lock);
		state->store->finalizes++;
	}
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, FileStore &store) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	std::string_view name = "vfiles";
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
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_plan_callback(vcatalog, ModifyPlan, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_begin_callback(vcatalog, ModifyBegin, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_sink_callback(vcatalog, ModifySink, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_finalize_callback(vcatalog, ModifyFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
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
	std::string message = rc == DUCKDB_V2_ERROR_NONE ? "(no error)" : "";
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
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	std::string message;
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		if (duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE) {
			message.assign(text, text_length);
		}
	}
	duckdb_v2_error_info_destroy(&err);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	auto count = DrainChangedRows(result);
	duckdb_v2_result_destroy(&result);
	return count;
}

//! The single BIGINT a query returns
int64_t QueryBigint(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_vector_view view {};
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vector_flatten(vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vector_get_view(vec, &view, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RowValid(view, SelAt(view.sel, 0)));
	auto value = static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return value;
}

//! The files of the store as a SQL list of paths
std::string FileList(FileStore &store) {
	std::string result = "[";
	for (auto &file : store.files) {
		result += (result.size() > 1 ? ", '" : "'") + file.path + "'";
	}
	return result + "]";
}

struct FilesFixture {
	FileStore store;
	EnvFixture fx;

	FilesFixture() {
		REQUIRE(duckdb_v2_connection_register_vcatalog(fx.conn, MakeVCatalog(fx.factory, store), nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "ATTACH 'x' AS db (TYPE vfiles)") == DUCKDB_V2_ERROR_NONE);
		dir = duckdb::TestCreatePath("vcatalog_write_files");
		duckdb::TestCreateDirectory(dir);
	}

	//! A path in the directory of the test
	std::string Path(const std::string &name) const {
		return dir + "/" + name;
	}

	std::string dir;

	void Use(PlanMode mode, const std::string &path) {
		store.mode = mode;
		store.path = path;
		store.files.clear();
	}
};

TEST_CASE("V2 vcatalog write files: a partitioned and rotated parquet write", "[capi_v2][vcatalog]") {
	FilesFixture f;
	auto dir = f.Path("vcatalog_write_partitioned");
	f.Use(PlanMode::PARTITIONED, dir);
	// Flush the partitions often, so that each partition is written in many batches and rotates
	REQUIRE(RunSql(f.fx.conn, "SET partitioned_write_flush_threshold = 64") == DUCKDB_V2_ERROR_NONE);
	// The statement reports the rows the files hold
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g' || (range % 3), (10000 - range)::INTEGER "
	                           "FROM range(10000)") == 10000);
	REQUIRE(f.store.plans == 1);
	REQUIRE(f.store.plan_table_checked);
	REQUIRE(f.store.begins_writing_files == 1);
	REQUIRE(f.store.begin_checked);
	REQUIRE(f.store.rows_sunk == 0);
	REQUIRE(f.store.finalizes == 1);
	REQUIRE(f.store.states_destroyed == 1);

	// Two partitions, each rotated into files of one row group
	REQUIRE(f.store.files.size() >= 4);
	uint64_t total = 0;
	idx_t bucket_files[2] = {0, 0};
	for (auto &file : f.store.files) {
		total += file.count;
		REQUIRE(file.path.find(dir) == 0);
		REQUIRE((file.partition_keys == "{bucket=0}" || file.partition_keys == "{bucket=1}"));
		bucket_files[file.partition_keys == "{bucket=1}"]++;
		REQUIRE(file.extra_info.find("row_group_count") != std::string::npos);
	}
	REQUIRE(total == 10000);
	REQUIRE(bucket_files[0] >= 2);
	REQUIRE(bucket_files[1] >= 2);

	auto files = FileList(f.store);
	// The rows read back, with the transformed column, and without the bucket the files do not hold
	REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM read_parquet(" + files +
	                                   ", hive_partitioning = false) WHERE grp LIKE 'G_'") == 10000);
	REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(id)::BIGINT FROM read_parquet(" + files + ")") == 49995000);
	REQUIRE(QueryBigint(f.fx.conn, "SELECT max(row_group_id) FROM parquet_metadata(" + files + ")") == 0);
	REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM (DESCRIBE SELECT * FROM read_parquet(" + files +
	                                   ", hive_partitioning = false))") == 3);
	REQUIRE(QueryBigint(f.fx.conn,
	                    "SELECT count(*) FROM parquet_metadata(" + files + ") WHERE path_in_schema = 'bucket'") == 0);
	// Every file holds the rows of its bucket
	REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM read_parquet(" + files +
	                                   ", hive_partitioning = true) WHERE id % 2 <> bucket") == 0);
	// The field ids
	REQUIRE(QueryBigint(f.fx.conn, "SELECT (string_agg(name || '=' || field_id, ',' ORDER BY field_id) = "
	                               "'id=7,grp=8,val=9')::BIGINT FROM parquet_schema(" +
	                                   files + ") WHERE field_id IS NOT NULL AND file_name = '" +
	                                   f.store.files[0].path + "'") == 1);
	// The rows are sorted by val before they are written: the files of a bucket hold disjoint ranges
	REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM (SELECT filename, min(val) lo, max(val) hi, "
	                               "regexp_extract(filename, 'bucket=(\\d)', 1) b FROM read_parquet(" +
	                                   files +
	                                   ", filename = true) GROUP BY filename) x JOIN (SELECT filename, min(val) lo, "
	                                   "max(val) hi, regexp_extract(filename, 'bucket=(\\d)', 1) b FROM read_parquet(" +
	                                   files +
	                                   ", filename = true) GROUP BY filename) y ON x.b = y.b AND x.filename < "
	                                   "y.filename AND x.lo <= y.hi AND y.lo <= x.hi") == 0);
}

TEST_CASE("V2 vcatalog write files: the row group limits are the ones the write sets", "[capi_v2][vcatalog]") {
	FilesFixture f;
	auto row_groups = [&](PlanMode mode, const std::string &name) {
		auto path = f.Path(name);
		f.Use(mode, path);
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g', range::INTEGER FROM range(300000)") ==
		        300000);
		REQUIRE(f.store.files.size() == 1);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(val::BIGINT) FROM read_parquet('" + path + "')") == 44999850000);
		return QueryBigint(f.fx.conn, "SELECT count(DISTINCT row_group_id) FROM parquet_metadata('" + path + "')");
	};
	// Only ROW_GROUP_SIZE_BYTES: the row groups are cut by their size alone, without the row default of COPY
	REQUIRE(row_groups(PlanMode::ROW_GROUP_BYTES, "vcatalog_write_row_group_bytes.parquet") == 1);
	// A row count set as well still cuts them
	REQUIRE(row_groups(PlanMode::ROW_GROUP_BYTES_AND_ROWS, "vcatalog_write_row_group_rows.parquet") == 3);
	// Neither: the row default of COPY applies
	REQUIRE(row_groups(PlanMode::SINGLE_FILE, "vcatalog_write_row_group_default.parquet") == 3);
}

TEST_CASE("V2 vcatalog write files: a partition path names the partition directories", "[capi_v2][vcatalog]") {
	FilesFixture f;
	auto dir = f.Path("vcatalog_write_partition_path");
	f.Use(PlanMode::PARTITION_PATH, dir);
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g' || (range % 3), range::INTEGER "
	                           "FROM range(30)") == 30);
	REQUIRE(f.store.files.size() == 3);
	uint64_t total = 0;
	for (auto &file : f.store.files) {
		total += file.count;
		// The directory is the expression's, and the sink still gets the partition values
		auto separator = file.path.find_last_of("/\\");
		REQUIRE(separator != std::string::npos);
		auto directory = file.path.substr(0, separator);
		auto partition = directory.substr(directory.find_last_of("/\\") + 1);
		REQUIRE(file.path.find(dir) == 0);
		REQUIRE(file.partition_keys.size() == std::string("{grp=g0}").size());
		REQUIRE(partition == "part-G" + file.partition_keys.substr(6, 1));
		REQUIRE(file.count == 10);
	}
	REQUIRE(total == 30);
	// The files hold the rows of their partition
	REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM read_parquet(" + FileList(f.store) +
	                                   ", filename = true) WHERE upper(grp) <> regexp_extract(filename, "
	                                   "'part-(G\\d)', 1)") == 0);
	REQUIRE(f.store.finalizes == 1);
}

TEST_CASE("V2 vcatalog write files: encryption keys, CREATE TABLE AS and MERGE INTO", "[capi_v2][vcatalog]") {
	FilesFixture f;

	SECTION("an encryption key passed as a value") {
		auto path = f.Path("vcatalog_write_encrypted.parquet");
		f.Use(PlanMode::ENCRYPTED, path);
		// Without httpfs, only the unsafe crypto module writes encrypted files
		REQUIRE(RunSql(f.fx.conn, "SET force_mbedtls_unsafe = true") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10), (2, 'b', 20)") == 2);
		REQUIRE(f.store.plan_table_name == "events");
		REQUIRE(f.store.files.size() == 1);
		REQUIRE(f.store.files[0].count == 2);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(val)::BIGINT FROM read_parquet('" + path +
		                                   "', encryption_config = {footer_key_value: '" + ENCRYPTION_KEY + "'})") ==
		        30);
		REQUIRE(ErrorText(f.fx.conn, "SELECT * FROM read_parquet('" + path + "')") != "(no error)");
	}
	SECTION("CREATE TABLE AS writes the rows of the table it creates") {
		auto path = f.Path("vcatalog_write_ctas.parquet");
		f.Use(PlanMode::SINGLE_FILE, path);
		REQUIRE(Changed(f.fx.conn, "CREATE TABLE db.copied AS SELECT range AS a, range * 2 AS b FROM range(5)") == 5);
		REQUIRE(f.store.plan_table_checked);
		REQUIRE(f.store.create_columns == "a b");
		REQUIRE(f.store.plan_table_name == "copied");
		REQUIRE(f.store.files.size() == 1);
		REQUIRE(f.store.finalizes == 1);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(b)::BIGINT FROM read_parquet('" + path + "')") == 20);
	}
	SECTION("an insert action of MERGE INTO") {
		auto path = f.Path("vcatalog_write_merge.parquet");
		f.Use(PlanMode::SINGLE_FILE, path);
		REQUIRE(Changed(f.fx.conn, "MERGE INTO db.events USING (SELECT range AS id FROM range(4)) s ON events.id = "
		                           "s.id WHEN NOT MATCHED THEN INSERT VALUES (s.id, 'm', 1)") == 4);
		REQUIRE(f.store.files.size() == 1);
		REQUIRE(f.store.files[0].count == 4);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM read_parquet('" + path + "') WHERE grp = 'm'") == 4);
	}
	SECTION("without a write stage the sink receives the rows") {
		f.Use(PlanMode::ROWS, std::string());
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)") == 1);
		REQUIRE(f.store.rows_sunk == 1);
		REQUIRE(f.store.begins_writing_files == 0);
	}
	REQUIRE(f.store.states_destroyed == f.store.finalizes);
}

//! Prepares a statement, which the caller destroys
duckdb_v2_prepared_statement_handle Prepare(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_statement_iterator_handle iter = nullptr;
	REQUIRE(duckdb_v2_parse_sql(conn, sql.data(), sql.size(), true, &iter, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_sql_statement_handle stmt = nullptr;
	auto rc = duckdb_v2_statement_iterator_next(iter, &stmt, nullptr);
	duckdb_v2_statement_iterator_destroy(&iter);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_prepared_statement_handle prepared = nullptr;
	rc = duckdb_v2_prepared_statement_create(conn, stmt, false, &prepared, nullptr);
	duckdb_v2_sql_statement_destroy(&stmt);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	return prepared;
}

int64_t ExecutePrepared(duckdb_v2_prepared_statement_handle prepared) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = duckdb_v2_prepared_statement_execute(prepared, nullptr, nullptr, nullptr, 0, &result, &err);
	INFO(ErrorMessage(err));
	duckdb_v2_error_info_destroy(&err);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	auto count = DrainChangedRows(result);
	duckdb_v2_result_destroy(&result);
	return count;
}

//! The field id of a column of a parquet file
int64_t FieldId(duckdb_v2_connection_handle conn, const std::string &path, const std::string &column) {
	return QueryBigint(conn,
	                   "SELECT field_id::BIGINT FROM parquet_schema('" + path + "') WHERE name = '" + column + "'");
}

TEST_CASE("V2 vcatalog write files: the begin callback chooses the path of each execution", "[capi_v2][vcatalog]") {
	FilesFixture f;
	auto placeholder = f.Path("vcatalog_write_begin_placeholder.parquet");
	f.Use(PlanMode::SINGLE_FILE, placeholder);
	f.store.begin_chooses_path = true;
	f.store.begin_dir = f.Path("vcatalog_write_begin");
	duckdb::TestCreateDirectory(f.store.begin_dir);

	// A prepared CREATE TABLE AS: the plan names the placeholder, each execution writes the file its begin chose
	f.store.begin_field = "a";
	auto ctas = Prepare(f.fx.conn, "CREATE TABLE db.staged AS SELECT range AS a, range * 2 AS b FROM range(5)");
	for (idx_t n = 1; n <= 2; n++) {
		f.store.files.clear();
		REQUIRE(ExecutePrepared(ctas) == 5);
		REQUIRE(f.store.begin_paths == n);
		REQUIRE(f.store.files.size() == 1);
		auto path = f.store.begin_dir + "/begin_" + std::to_string(n) + ".parquet";
		REQUIRE(f.store.files[0].path == path);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(b)::BIGINT FROM read_parquet('" + path + "')") == 20);
		REQUIRE(FieldId(f.fx.conn, path, "a") == int64_t(100 + n));
	}
	duckdb_v2_prepared_statement_destroy(&ctas);

	// A prepared INSERT does the same
	f.store.begin_field = "id";
	auto insert = Prepare(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10), (2, 'b', 20)");
	for (idx_t n = 3; n <= 4; n++) {
		f.store.files.clear();
		REQUIRE(ExecutePrepared(insert) == 2);
		REQUIRE(f.store.files.size() == 1);
		auto path = f.store.begin_dir + "/begin_" + std::to_string(n) + ".parquet";
		REQUIRE(f.store.files[0].path == path);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(val)::BIGINT FROM read_parquet('" + path + "')") == 30);
		REQUIRE(FieldId(f.fx.conn, path, "id") == int64_t(100 + n));
	}
	duckdb_v2_prepared_statement_destroy(&insert);
	REQUIRE(f.store.begin_checked);
	REQUIRE(f.store.begin_generic_option_error.find("no option of the copy function") != std::string::npos);
	REQUIRE(QueryBigint(f.fx.conn, "SELECT count(*) FROM glob('" + placeholder + "')") == 0);

	// Without a write stage there is no path to choose
	f.Use(PlanMode::ROWS, std::string());
	REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)") == 1);
	REQUIRE(f.store.begin_path_without_stage_failed);

	REQUIRE(duckdb_v2_vcatalog_table_modify_begin_set_write_path(nullptr, "x", 1, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_begin_set_write_option(nullptr, "a", 1, nullptr, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
}

//! The number of files in a directory of the test
int64_t CountFiles(FilesFixture &f, const std::string &dir) {
	return QueryBigint(f.fx.conn, "SELECT count(*) FROM glob('" + dir + "/**')");
}

TEST_CASE("V2 vcatalog write files: an inline row limit hands small inserts to the sink as rows",
          "[capi_v2][vcatalog]") {
	FilesFixture f;
	// each section writes to a directory of its own: a write stage does not write to a directory with files
	static int section_run = 0;
	auto dir = f.Path("vcatalog_write_inlined_" + std::to_string(section_run++));
	f.Use(PlanMode::INLINED, dir);
	f.store.inline_limit = 5;

	SECTION("an insert within the limit writes no file") {
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10), (2, 'b', 30), (3, 'c', 20)") == 3);
		REQUIRE(f.store.plan_table_name == "events");
		REQUIRE(f.store.files.empty());
		REQUIRE(f.store.held_values == std::vector<int32_t> {30, 20, 10});
		REQUIRE(f.store.finalizes == 1);
		REQUIRE(CountFiles(f, dir) == 0);
	}
	SECTION("exactly the limit is held back") {
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g', range::INTEGER FROM range(5)") == 5);
		REQUIRE(f.store.held_values.size() == 5);
		REQUIRE(f.store.files.empty());
		REQUIRE(CountFiles(f, dir) == 0);
	}
	SECTION("an insert above the limit writes every row") {
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g', range::INTEGER FROM range(6)") == 6);
		REQUIRE(f.store.held_values.empty());
		REQUIRE(f.store.files.size() == 1);
		REQUIRE(f.store.files[0].count == 6);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT sum(val)::BIGINT FROM read_parquet(" + FileList(f.store) + ")") == 15);
	}
	SECTION("a large insert on many threads writes every row, including those held back first") {
		REQUIRE(RunSql(f.fx.conn, "SET threads = 4") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g', range::INTEGER FROM range(300000)") ==
		        300000);
		REQUIRE(f.store.held_values.empty());
		uint64_t total = 0;
		for (auto &file : f.store.files) {
			total += file.count;
		}
		REQUIRE(total == 300000);
		REQUIRE(QueryBigint(f.fx.conn, "SELECT count(DISTINCT id) FROM read_parquet(" + FileList(f.store) + ")") ==
		        300000);
	}
	SECTION("an insert without rows reports and leaves no file") {
		REQUIRE(Changed(f.fx.conn, "INSERT INTO db.events SELECT range, 'g', 1 FROM range(0)") == 0);
		REQUIRE(f.store.files.empty());
		REQUIRE(f.store.held_values.empty());
		REQUIRE(CountFiles(f, dir) == 0);
	}
	SECTION("CREATE TABLE AS names the table it creates") {
		REQUIRE(Changed(f.fx.conn, "CREATE TABLE db.small AS SELECT 1::BIGINT AS id, 'x' AS grp, 7 AS val") == 1);
		REQUIRE(f.store.plan_table_name == "small");
		REQUIRE(f.store.held_values == std::vector<int32_t> {7});
		REQUIRE(CountFiles(f, dir) == 0);
	}
	SECTION("a limit without a write stage fails the statement") {
		f.Use(PlanMode::INLINED_WITHOUT_FILES, dir);
		REQUIRE(ErrorText(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)").find("inline row limit") !=
		        std::string::npos);
	}
	REQUIRE(f.store.holds_rows_checked);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_set_inline_row_limit(nullptr, 1, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_get_table_name(nullptr, nullptr, nullptr, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_sink_holds_rows(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 vcatalog write files: a NULL in a NOT NULL column fails before the write stage", "[capi_v2][vcatalog]") {
	FilesFixture f;
	static int section_run = 0;
	auto dir = f.Path("vcatalog_write_not_null_" + std::to_string(section_run++));
	auto not_null = [&](std::string_view sql) {
		return ErrorText(f.fx.conn, sql).find("NOT NULL constraint failed: events.grp") != std::string::npos;
	};

	SECTION("rows written to files") {
		f.Use(PlanMode::SINGLE_FILE, dir + ".parquet");
		REQUIRE(not_null("INSERT INTO db.events VALUES (1, NULL, 10)"));
		REQUIRE(not_null("MERGE INTO db.events USING (SELECT 1 AS id) s ON events.id = s.id WHEN NOT MATCHED THEN "
		                 "INSERT VALUES (s.id, NULL, 1)"));
	}
	SECTION("rows held back for the sink") {
		f.Use(PlanMode::INLINED, dir);
		f.store.inline_limit = 5;
		REQUIRE(not_null("INSERT INTO db.events VALUES (1, 'a', 10), (2, NULL, 20)"));
		REQUIRE(f.store.held_values.empty());
		REQUIRE(CountFiles(f, dir) == 0);
	}
	REQUIRE(f.store.files.empty());
}

TEST_CASE("V2 vcatalog write files: the plan callback sees updates and deletes", "[capi_v2][vcatalog]") {
	FilesFixture f;
	f.Use(PlanMode::ROWS, std::string());

	SECTION("plain EXPLAIN plans the change, so a refusal fails it") {
		f.store.refuse_row_changes = true;
		REQUIRE(ErrorText(f.fx.conn, "EXPLAIN DELETE FROM db.events WHERE id = 1")
		            .find("vfiles refuses DELETE in "
		                  "DELETE") != std::string::npos);
		REQUIRE(ErrorText(f.fx.conn, "EXPLAIN UPDATE db.events SET val = 2").find("vfiles refuses UPDATE in UPDATE") !=
		        std::string::npos);
		REQUIRE(f.store.row_changes == std::vector<std::string> {"DELETE DELETE false", "UPDATE UPDATE false"});
		REQUIRE(f.store.row_change_writes_refused);
		// the insert part of the callback never sees an update or a delete
		REQUIRE(f.store.plans == 0);
	}

	SECTION("RETURNING is reported") {
		REQUIRE(RunSql(f.fx.conn, "EXPLAIN DELETE FROM db.events RETURNING id") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(f.fx.conn, "EXPLAIN UPDATE db.events SET val = 2 RETURNING id") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(f.store.row_changes == std::vector<std::string> {"DELETE DELETE true", "UPDATE UPDATE true"});
	}

	SECTION("the update and delete actions of MERGE INTO report MERGE INTO") {
		REQUIRE(RunSql(f.fx.conn,
		               "EXPLAIN MERGE INTO db.events USING (SELECT range AS id FROM range(4)) s ON "
		               "events.id = s.id WHEN MATCHED AND s.id = 1 THEN UPDATE SET val = 2 WHEN MATCHED "
		               "THEN DELETE WHEN NOT MATCHED THEN INSERT VALUES (s.id, 'm', 1)") == DUCKDB_V2_ERROR_NONE);
		auto changes = f.store.row_changes;
		std::sort(changes.begin(), changes.end());
		REQUIRE(changes == std::vector<std::string> {"DELETE MERGE_INTO false", "UPDATE MERGE_INTO false"});
		REQUIRE(f.store.plans == 1);
	}

	SECTION("an insert-only MERGE INTO plans no row changes") {
		REQUIRE(RunSql(f.fx.conn,
		               "EXPLAIN MERGE INTO db.events USING (SELECT range AS id FROM range(4)) s ON "
		               "events.id = s.id WHEN NOT MATCHED THEN INSERT VALUES (s.id, 'm', 1)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(f.store.row_changes.empty());
		REQUIRE(f.store.plans == 1);
	}

	SECTION("a refused MERGE INTO leaves later statements their own type") {
		f.store.refuse_row_changes = true;
		REQUIRE(ErrorText(f.fx.conn, "EXPLAIN MERGE INTO db.events USING (SELECT 1 AS id) s ON events.id = s.id WHEN "
		                             "MATCHED THEN DELETE")
		            .find("vfiles refuses DELETE in MERGE_INTO") != std::string::npos);
		f.store.refuse_row_changes = false;
		REQUIRE(RunSql(f.fx.conn, "EXPLAIN DELETE FROM db.events") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(f.store.row_changes.back() == "DELETE DELETE false");
	}

	// The plan getters check their arguments
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_get_kind(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_get_statement_type(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_is_returning(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 vcatalog write files: errors of the write stage fail the statement", "[capi_v2][vcatalog]") {
	FilesFixture f;
	auto path = f.Path("vcatalog_write_errors.parquet");
	f.Use(PlanMode::UNKNOWN_FORMAT, path);
	REQUIRE(ErrorText(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)").find("no_such_format") !=
	        std::string::npos);
	f.Use(PlanMode::BAD_OPTION, path);
	REQUIRE(ErrorText(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)").find("no_such_option") !=
	        std::string::npos);
	f.Use(PlanMode::BAD_COLUMN, path);
	REQUIRE(ErrorText(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)").find("no_such_column") !=
	        std::string::npos);
	f.Use(PlanMode::BAD_PARTITION_PATH, path);
	REQUIRE(ErrorText(f.fx.conn, "INSERT INTO db.events VALUES (1, 'a', 10)")
	            .find("PARTITION_PATH requires "
	                  "PARTITION_BY") != std::string::npos);
	REQUIRE(f.store.begins_writing_files == 0);
	REQUIRE(f.store.states_destroyed == 0);

	// The plan functions check their arguments
	REQUIRE(duckdb_v2_vcatalog_set_table_modify_plan_callback(nullptr, ModifyPlan, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_write_files(nullptr, "parquet", 7, "x", 1, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_set_write_option(nullptr, "a", 1, nullptr, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_add_write_column(nullptr, "a", 1, "1", 1, nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_plan_set_order_by(nullptr, "a", 1, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_table_modify_begin_writes_files(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
}

} // namespace vcatalog_write_files

} // namespace test_capi_v2
