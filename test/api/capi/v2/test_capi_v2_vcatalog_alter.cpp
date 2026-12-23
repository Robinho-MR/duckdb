#include "test_capi_v2.hpp"

#include <algorithm>
#include <map>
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
	//! The name of the view over the table
	std::string view_name = "v";
	//! The type of a last column `s`, none when empty
	std::string struct_type;
	//! The comment of the table and of its columns, none when empty
	std::string table_comment;
	std::map<std::string, std::string> column_comments;
	//! Every comment the callback was asked to set
	std::vector<std::string> comments;
	//! Every alteration the callback was asked for
	std::vector<std::string> alterations;
	//! Whether the alter info refused what does not apply to the kind of alteration
	bool info_checks_passed = true;
	bool fail_alter = false;
	//! The IF [NOT] EXISTS clause of every add or drop of a column or field the callback was asked for
	std::vector<bool> if_exists;
};

struct CatalogState {
	Store *store;
	duckdb_v2_vcatalog_schema_handle schema = nullptr;
	duckdb_v2_vcatalog_entry_handle table = nullptr;
	duckdb_v2_vcatalog_entry_handle view = nullptr;
	//! The tables and views replaced by an alteration, alive until the database is detached
	std::vector<duckdb_v2_vcatalog_entry_handle> retired;
};

void DestroyCatalogState(void *ptr) {
	auto state = static_cast<CatalogState *>(ptr);
	duckdb_v2_vcatalog_entry_destroy(&state->table);
	duckdb_v2_vcatalog_entry_destroy(&state->view);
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
	if (ok && !store.struct_type.empty()) {
		duckdb_v2_logical_type_handle struct_type = nullptr;
		std::string_view struct_name = "s";
		ok = duckdb_v2_factory_create_type_from_text(factory, store.struct_type.data(), store.struct_type.size(),
		                                             &struct_type, err) == DUCKDB_V2_ERROR_NONE &&
		     duckdb_v2_vcatalog_table_builder_add_column(builder, struct_name.data(), struct_name.size(), struct_type,
		                                                 err) == DUCKDB_V2_ERROR_NONE;
		duckdb_v2_logical_type_destroy(&struct_type);
	}
	if (ok && !store.table_comment.empty()) {
		ok = duckdb_v2_vcatalog_table_builder_set_comment(builder, store.table_comment.data(),
		                                                  store.table_comment.size(), err) == DUCKDB_V2_ERROR_NONE;
	}
	for (idx_t i = 0; ok && i < store.columns.size(); i++) {
		auto comment = store.column_comments.find(store.columns[i]);
		if (comment != store.column_comments.end()) {
			ok = duckdb_v2_vcatalog_table_builder_set_column_comment(
			         builder, i, comment->second.data(), comment->second.size(), err) == DUCKDB_V2_ERROR_NONE;
		}
	}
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

// Builds the view as the store names it, over no table, so that altering the table leaves it intact
bool BuildView(CatalogState &state, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vcatalog_view_builder_handle builder = nullptr;
	auto &store = *state.store;
	std::string_view query = "SELECT 42 AS answer";
	duckdb_v2_vcatalog_entry_handle view = nullptr;
	auto ok =
	    duckdb_v2_vcatalog_view_builder_create(state.schema, store.view_name.data(), store.view_name.size(), &builder,
	                                           err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_view_builder_set_query(builder, query.data(), query.size(), err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vcatalog_view_builder_build(&builder, &view, err) == DUCKDB_V2_ERROR_NONE;
	duckdb_v2_vcatalog_view_builder_destroy(&builder);
	if (!ok) {
		return false;
	}
	if (state.view) {
		state.retired.push_back(state.view);
	}
	state.view = view;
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
	return BuildTable(context, state, err) && BuildView(state, err);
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
	} else if (std::string_view(name, name_length) == state->store->view_name) {
		duckdb_v2_vcatalog_table_find_set_entry(info, state->view, err);
	}
}

void TableList(duckdb_v2_vcatalog_table_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	if (state) {
		std::lock_guard<std::mutex> guard(state->store->lock);
		if (duckdb_v2_vcatalog_table_list_add_entry(info, state->table, err) == DUCKDB_V2_ERROR_NONE) {
			duckdb_v2_vcatalog_table_list_add_entry(info, state->view, err);
		}
	}
}

std::string Text(const char *text, idx_t length) {
	return std::string(text, length);
}

// The path of the column or field the alteration works on, joined by dots
std::string RenderPath(duckdb_v2_vcatalog_table_alter_info_handle info) {
	idx_t length = 0;
	if (duckdb_v2_vcatalog_table_alter_get_column_path_length(info, &length, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "?";
	}
	std::string result;
	for (idx_t i = 0; i < length; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		if (duckdb_v2_vcatalog_table_alter_get_column_path_element(info, i, &name, &name_length, nullptr) !=
		    DUCKDB_V2_ERROR_NONE) {
			return "?";
		}
		result += (i == 0 ? "" : ".") + Text(name, name_length);
	}
	const char *name = nullptr;
	idx_t name_length = 0;
	if (duckdb_v2_vcatalog_table_alter_get_column_path_element(info, length, &name, &name_length, nullptr) ==
	    DUCKDB_V2_ERROR_NONE) {
		return "out of bounds";
	}
	return result;
}

// The partition or sort keys of the alteration, joined by commas
std::string RenderKeys(duckdb_v2_vcatalog_table_alter_info_handle info) {
	idx_t count = 0;
	if (duckdb_v2_vcatalog_table_alter_get_key_count(info, &count, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "?";
	}
	std::string result;
	for (idx_t i = 0; i <= count; i++) {
		const char *sql = nullptr;
		idx_t sql_length = 0;
		auto rc = duckdb_v2_vcatalog_table_alter_get_key(info, i, &sql, &sql_length, nullptr);
		if (i == count) {
			return rc == DUCKDB_V2_ERROR_NONE ? "out of bounds" : result;
		}
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return "?";
		}
		result += (i == 0 ? "" : ", ") + Text(sql, sql_length);
	}
	return result;
}

// The options of the alteration as name=value:type, or the bare name without a value, joined by commas
std::string RenderOptions(duckdb_v2_vcatalog_table_alter_info_handle info) {
	idx_t count = 0;
	if (duckdb_v2_vcatalog_table_alter_get_option_count(info, &count, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "?";
	}
	std::string result;
	for (idx_t i = 0; i <= count; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_value_handle value = nullptr;
		auto rc = duckdb_v2_vcatalog_table_alter_get_option(info, i, &name, &name_length, &value, nullptr);
		if (i == count) {
			duckdb_v2_value_destroy(&value);
			return rc == DUCKDB_V2_ERROR_NONE ? "out of bounds" : result;
		}
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return "?";
		}
		result += (i == 0 ? "" : ", ") + Text(name, name_length);
		if (value) {
			bool is_null = false;
			duckdb_v2_value_is_null(value, &is_null, nullptr);
			if (is_null) {
				result += "=NULL";
			} else {
				duckdb_v2_logical_type_handle type = nullptr;
				duckdb_v2_value_get_logical_type(value, &type, nullptr);
				result += "=" + Render(value) + ":" + (type ? Render(type) : "?");
				duckdb_v2_logical_type_destroy(&type);
			}
			duckdb_v2_value_destroy(&value);
		}
	}
	return result;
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
	bool if_exists = false;
	if (duckdb_v2_vcatalog_table_alter_get_if_exists(info, &if_exists, nullptr) == DUCKDB_V2_ERROR_NONE) {
		store.if_exists.push_back(if_exists);
	}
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
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_COLUMN_TYPE: {
		const char *using_sql = nullptr;
		idx_t using_length = 0;
		bool has_using = false;
		store.info_checks_passed &= has_column && !has_new_name && has_type && !adds &&
		                            duckdb_v2_vcatalog_table_alter_get_using_expression(
		                                info, &using_sql, &using_length, &has_using, nullptr) == DUCKDB_V2_ERROR_NONE;
		rendered += "set type " + RenderPath(info) + " " + (has_type ? Render(type) : "?");
		if (has_using) {
			rendered += " using " + Text(using_sql, using_length);
		}
		break;
	}
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_COLUMN_DEFAULT:
		store.info_checks_passed &= has_column && !has_new_name && !has_type && adds;
		rendered += "set default " + RenderPath(info) + " " +
		            (has_default ? Text(default_sql, default_length) : std::string("none"));
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_COLUMN_NOT_NULL:
		store.info_checks_passed &= has_column && !has_new_name && !has_type && !adds;
		rendered += "set not null " + RenderPath(info);
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_DROP_COLUMN_NOT_NULL:
		store.info_checks_passed &= has_column && !has_new_name && !has_type && !adds;
		rendered += "drop not null " + RenderPath(info);
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_ADD_FIELD:
		store.info_checks_passed &= has_column && has_new_name && has_type && adds;
		rendered += "add field " + RenderPath(info) + " " + Text(new_name, new_name_length) + " " +
		            (has_type ? Render(type) : "?");
		if (has_default) {
			rendered += " default " + Text(default_sql, default_length);
		}
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_DROP_FIELD:
		store.info_checks_passed &= has_column && !has_new_name && !has_type && !adds;
		rendered += "drop field " + RenderPath(info);
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_FIELD:
		store.info_checks_passed &= has_column && has_new_name && !has_type && !adds;
		rendered += "rename field " + RenderPath(info) + " to " + Text(new_name, new_name_length);
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_PARTITIONED_BY:
		store.info_checks_passed &= !has_column && !has_new_name && !has_type && !adds;
		rendered += "partition by (" + RenderKeys(info) + ")";
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_SORTED_BY:
		store.info_checks_passed &= !has_column && !has_new_name && !has_type && !adds;
		rendered += "sort by (" + RenderKeys(info) + ")";
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_OPTIONS:
		store.info_checks_passed &= !has_column && !has_new_name && !has_type && !adds;
		rendered += "set (" + RenderOptions(info) + ")";
		break;
	case DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RESET_OPTIONS:
		store.info_checks_passed &= !has_column && !has_new_name && !has_type && !adds;
		rendered += "reset (" + RenderOptions(info) + ")";
		break;
	default:
		rendered += "?";
		break;
	}
	if (kind != DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_PARTITIONED_BY &&
	    kind != DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_SORTED_BY) {
		idx_t key_count = 0;
		store.info_checks_passed &=
		    duckdb_v2_vcatalog_table_alter_get_key_count(info, &key_count, nullptr) != DUCKDB_V2_ERROR_NONE;
	}
	if (kind != DUCKDB_V2_VCATALOG_TABLE_ALTERATION_SET_OPTIONS &&
	    kind != DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RESET_OPTIONS) {
		idx_t option_count = 0;
		store.info_checks_passed &=
		    duckdb_v2_vcatalog_table_alter_get_option_count(info, &option_count, nullptr) != DUCKDB_V2_ERROR_NONE;
	}
	duckdb_v2_logical_type_destroy(&type);
	store.alterations.push_back(rendered);
	BuildTable(context, *state, err);
}

// Records the comment with the one the entry had, applies it to the store and rebuilds the table
void Comment(duckdb_v2_vcatalog_comment_info_handle info, duckdb_v2_vcatalog_database_handle database,
             duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle table,
             duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	const char *column = nullptr;
	idx_t column_length = 0;
	bool on_column = false;
	const char *text = nullptr;
	idx_t text_length = 0;
	bool has_text = false;
	if (!state ||
	    duckdb_v2_vcatalog_comment_get_column_name(info, &column, &column_length, &on_column, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_comment_get_text(info, &text, &text_length, &has_text, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &store = *state->store;
	std::lock_guard<std::mutex> guard(store.lock);
	if (store.fail_alter) {
		Fail(err, "the store refused the comment");
		return;
	}
	// The comment the entry has before the statement
	const char *old = nullptr;
	idx_t old_length = 0;
	bool has_old = false;
	if (on_column) {
		auto index = static_cast<idx_t>(
		    std::find(store.columns.begin(), store.columns.end(), Text(column, column_length)) - store.columns.begin());
		if (duckdb_v2_vcatalog_entry_get_column_comment(table, index, &old, &old_length, &has_old, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
	} else if (duckdb_v2_vcatalog_entry_get_comment(table, &old, &old_length, &has_old, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto new_text = has_text ? Text(text, text_length) : std::string();
	store.comments.push_back((on_column ? Text(column, column_length) : std::string("table")) + ": " +
	                         (has_old ? Text(old, old_length) : std::string("none")) + " -> " +
	                         (has_text ? new_text : std::string("none")));
	if (on_column) {
		store.column_comments[Text(column, column_length)] = new_text;
		if (!has_text) {
			store.column_comments.erase(Text(column, column_length));
		}
	} else {
		store.table_comment = new_text;
	}
	BuildTable(context, *state, err);
}

// Records the rename of the view and rebuilds it under its new name
void ViewAlter(duckdb_v2_vcatalog_table_alter_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_entry_handle view, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto state = GetState(database, err);
	auto kind = DUCKDB_V2_VCATALOG_TABLE_ALTERATION_ADD_COLUMN;
	const char *view_name = nullptr;
	idx_t view_name_length = 0;
	const char *new_name = nullptr;
	idx_t new_name_length = 0;
	if (!state || duckdb_v2_vcatalog_table_alter_get_kind(info, &kind, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_entry_get_name(view, &view_name, &view_name_length, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vcatalog_table_alter_get_new_name(info, &new_name, &new_name_length, err) != DUCKDB_V2_ERROR_NONE) {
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
	store.info_checks_passed &=
	    kind == DUCKDB_V2_VCATALOG_TABLE_ALTERATION_RENAME_TABLE && view == state->view &&
	    duckdb_v2_vcatalog_table_alter_get_column_name(info, &column, &column_length, nullptr) != DUCKDB_V2_ERROR_NONE;
	store.alterations.push_back("view " + Text(view_name, view_name_length) + ": rename to " +
	                            Text(new_name, new_name_length));
	store.view_name = Text(new_name, new_name_length);
	BuildView(*state, err);
}

duckdb_v2_vcatalog_handle MakeVCatalog(duckdb_v2_factory_handle factory, Store &store, bool alterable, bool validates) {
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
		REQUIRE(duckdb_v2_vcatalog_set_view_alter_callback(vcatalog, ViewAlter, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_comment_callback(vcatalog, Comment, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (validates) {
		REQUIRE(duckdb_v2_vcatalog_set_validates_alterations(vcatalog, true, nullptr) == DUCKDB_V2_ERROR_NONE);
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

	explicit AlterFixture(bool alterable = true, bool validates = false) {
		auto rc = duckdb_v2_connection_register_vcatalog(fx.conn, MakeVCatalog(fx.factory, store, alterable, validates),
		                                                 nullptr);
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
		REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN a TYPE USING a + 1"), "not supported"));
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
		idx_t count = 0;
		REQUIRE(duckdb_v2_vcatalog_table_alter_get_option_count(nullptr, &count, nullptr) != DUCKDB_V2_ERROR_NONE);
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_value_handle value = nullptr;
		REQUIRE(duckdb_v2_vcatalog_table_alter_get_option(nullptr, 0, &name, &name_length, &value, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 vcatalog alter: columns, fields, partitioning and sort order", "[capi_v2][vcatalog]") {
	AlterFixture f;
	f.store.struct_type = "STRUCT(x BIGINT, y STRUCT(z BIGINT, w BIGINT)[])";
	auto conn = f.fx.conn;
	const char *statements[] = {
	    "ALTER TABLE db.t ALTER COLUMN a SET DATA TYPE INTEGER",
	    "ALTER TABLE db.t ALTER COLUMN a TYPE VARCHAR USING a::VARCHAR || 'x'",
	    "ALTER TABLE db.t ALTER COLUMN s.x TYPE INTEGER",
	    "ALTER TABLE db.t ALTER COLUMN b SET DEFAULT 7",
	    "ALTER TABLE db.t ALTER COLUMN b DROP DEFAULT",
	    "ALTER TABLE db.t ALTER COLUMN b SET NOT NULL",
	    "ALTER TABLE db.t ALTER COLUMN b DROP NOT NULL",
	    "ALTER TABLE db.t ADD COLUMN s.v VARCHAR DEFAULT 'v'",
	    "ALTER TABLE db.t ADD COLUMN s.y.element.u BIGINT",
	    "ALTER TABLE db.t DROP COLUMN s.y.element.w",
	    "ALTER TABLE db.t RENAME COLUMN s.x TO x2",
	    "ALTER TABLE db.t SET PARTITIONED BY (a, year(b))",
	    "ALTER TABLE db.t RESET PARTITIONED BY",
	    "ALTER TABLE db.t SET SORTED BY (a DESC NULLS FIRST, b)",
	    "ALTER TABLE db.t RESET SORTED BY",
	    "ALTER TABLE db.t SET ('format-version' = 3, mode = 'fast', 'k' = ('v' || 'w'), \"Up\" = 1.5, gone, n = NULL)",
	    "ALTER TABLE db.t RESET ('mode', other)",
	};
	for (auto statement : statements) {
		INFO(statement);
		REQUIRE(RunSql(conn, statement) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(f.store.alterations.size() == 17);
	auto options = f.store.alterations[15];
	auto reset = f.store.alterations[16];
	f.store.alterations[15].clear();
	f.store.alterations[16].clear();
	REQUIRE(f.store.alterations ==
	        std::vector<std::string> {
	            "t: set type a INTEGER", "t: set type a VARCHAR using (CAST(a AS VARCHAR) || 'x')",
	            "t: set type s.x INTEGER", "t: set default b 7", "t: set default b none", "t: set not null b",
	            "t: drop not null b", "t: add field s v VARCHAR default 'v'", "t: add field s.y.element u BIGINT",
	            "t: drop field s.y.element.w", "t: rename field s.x to x2", "t: partition by (a, \"year\"(b))",
	            "t: partition by ()", "t: sort by (a DESC NULLS FIRST, b)", "t: sort by ()", "", ""});
	REQUIRE(options == "t: set (Up=1.5:DECIMAL(2,1), format-version=3:INTEGER, gone=NULL, k=vw:VARCHAR, "
	                   "mode=fast:VARCHAR, n=NULL)");
	REQUIRE(reset == "t: reset (mode, other)");
	REQUIRE(f.store.info_checks_passed);
}

TEST_CASE("V2 vcatalog alter: DuckDB checks the columns and fields", "[capi_v2][vcatalog]") {
	AlterFixture f;
	f.store.struct_type = "STRUCT(x BIGINT, y STRUCT(z BIGINT)[])";
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "ALTER TABLE db.t ADD COLUMN IF NOT EXISTS s.x BIGINT") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t DROP COLUMN IF EXISTS s.missing") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t DROP COLUMN IF EXISTS z") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "ALTER TABLE db.t ADD COLUMN IF NOT EXISTS a BIGINT") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.alterations.empty());
	REQUIRE(f.store.if_exists.empty());
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN z TYPE INTEGER"), "does not have a column"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN z SET DEFAULT 1"), "does not have a column"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN z SET NOT NULL"), "does not have a column"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ALTER COLUMN s.q DROP NOT NULL"), "does not have a field"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ADD COLUMN s.x BIGINT"), "already exists"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ADD COLUMN a.x BIGINT"), "is not a struct"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ADD COLUMN s.q.r BIGINT"), "does not have a field"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t DROP COLUMN s.q"), "does not have a field"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t DROP COLUMN s.y.element.z"), "last field"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t RENAME COLUMN s.x TO y"), "already exists"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t RENAME COLUMN s.q TO r"), "does not have a field"));
	REQUIRE(f.store.alterations.empty());
}

TEST_CASE("V2 vcatalog alter: callbacks that validate alterations receive them unchecked", "[capi_v2][vcatalog]") {
	AlterFixture f(true, true);
	f.store.struct_type = "STRUCT(x BIGINT, y STRUCT(z BIGINT)[])";
	auto conn = f.fx.conn;
	// the callbacks resolve IF EXISTS and IF NOT EXISTS themselves, and see the clause
	f.store.fail_alter = true;
	const char *conditional[] = {
	    "ALTER TABLE db.t ADD COLUMN IF NOT EXISTS a BIGINT", "ALTER TABLE db.t DROP COLUMN IF EXISTS z",
	    "ALTER TABLE db.t ADD COLUMN IF NOT EXISTS s.x BIGINT", "ALTER TABLE db.t DROP COLUMN IF EXISTS s.missing"};
	for (auto statement : conditional) {
		INFO(statement);
		REQUIRE(Contains(ErrorText(conn, statement), "the store refused the alteration"));
	}
	REQUIRE(f.store.if_exists == std::vector<bool> {true, true, true, true});
	f.store.if_exists.clear();
	f.store.fail_alter = false;
	// DuckDB still refuses what it does not support
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.t ADD COLUMN g AS (a + 1)"), "generated column"));
	REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.missing RENAME TO other"), "missing"));
	REQUIRE(Contains(ErrorText(conn, "COMMENT ON VIEW db.t IS 'x'"), "is of type"));
	REQUIRE(f.store.alterations.empty());

	// What does not apply to the columns reaches the callbacks, whose errors the user sees
	f.store.fail_alter = true;
	const char *statements[] = {
	    "ALTER TABLE db.t ADD COLUMN a BIGINT",         "ALTER TABLE db.t DROP COLUMN z",
	    "ALTER TABLE db.t RENAME COLUMN z TO y",        "ALTER TABLE db.t RENAME COLUMN a TO b",
	    "ALTER TABLE db.t ALTER COLUMN z TYPE INTEGER", "ALTER TABLE db.t ALTER COLUMN z SET DEFAULT 1",
	    "ALTER TABLE db.t ALTER COLUMN z SET NOT NULL", "ALTER TABLE db.t ALTER COLUMN s.q DROP NOT NULL",
	    "ALTER TABLE db.t ADD COLUMN s.x BIGINT",       "ALTER TABLE db.t ADD COLUMN a.x BIGINT",
	    "ALTER TABLE db.t ADD COLUMN s.q.r BIGINT",     "ALTER TABLE db.t DROP COLUMN s.q",
	    "ALTER TABLE db.t DROP COLUMN s.y.element.z",   "ALTER TABLE db.t RENAME COLUMN s.x TO y",
	    "ALTER TABLE db.t RENAME COLUMN s.q TO r"};
	for (auto statement : statements) {
		INFO(statement);
		REQUIRE(Contains(ErrorText(conn, statement), "the store refused the alteration"));
	}
	// the adds and drops among them have no clause
	REQUIRE(f.store.if_exists == std::vector<bool> {false, false, false, false, false, false, false});
	REQUIRE(Contains(ErrorText(conn, "COMMENT ON COLUMN db.t.z IS 'x'"), "the store refused the comment"));
	REQUIRE(duckdb_v2_vcatalog_set_validates_alterations(nullptr, true, nullptr) != DUCKDB_V2_ERROR_NONE);
}

// Whether the comments of the table and its columns, as DuckDB shows them, are `expected`
bool CommentsAre(duckdb_v2_connection_handle conn, const std::string &expected) {
	return Rows(conn,
	            "SELECT 1 WHERE coalesce((SELECT comment FROM duckdb_tables() WHERE database_name = 'db'), "
	            "'none') || '/' || (SELECT string_agg(column_name || '=' || coalesce(comment, 'none'), ',' "
	            "ORDER BY column_index) FROM duckdb_columns() WHERE database_name = 'db' AND table_name = 't') = '" +
	                expected + "'") == 1;
}

TEST_CASE("V2 vcatalog alter: COMMENT ON goes to the comment callback", "[capi_v2][vcatalog]") {
	AlterFixture f;
	auto conn = f.fx.conn;
	REQUIRE(RunSql(conn, "COMMENT ON TABLE db.t IS 'the table'") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "COMMENT ON COLUMN db.t.A IS 'first'") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(CommentsAre(conn, "the table/a=first,b=none"));
	REQUIRE(RunSql(conn, "COMMENT ON TABLE db.t IS 'renamed'") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "COMMENT ON COLUMN db.t.a IS NULL") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "COMMENT ON TABLE db.t IS NULL") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(f.store.comments == std::vector<std::string> {"table: none -> the table", "a: none -> first",
	                                                      "table: the table -> renamed", "a: first -> none",
	                                                      "table: renamed -> none"});
	REQUIRE(CommentsAre(conn, "none/a=none,b=none"));

	// DuckDB checks the entry and the column before the callback
	f.store.comments.clear();
	REQUIRE(Contains(ErrorText(conn, "COMMENT ON TABLE db.missing IS 'x'"), "missing"));
	REQUIRE(Contains(ErrorText(conn, "COMMENT ON VIEW db.t IS 'x'"), "is of type"));
	REQUIRE(Contains(ErrorText(conn, "COMMENT ON COLUMN db.t.z IS 'x'"), "z"));
	REQUIRE(f.store.comments.empty());

	SECTION("without a comment callback, setting a comment is not supported") {
		AlterFixture plain(false);
		REQUIRE(Contains(ErrorText(plain.fx.conn, "COMMENT ON TABLE db.t IS 'x'"),
		                 "Setting comments is not supported in valter databases"));
	}
	SECTION("the getters check their arguments") {
		REQUIRE(duckdb_v2_vcatalog_set_comment_callback(nullptr, Comment, nullptr) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_comment_get_text(nullptr, nullptr, nullptr, nullptr, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_entry_get_comment(nullptr, nullptr, nullptr, nullptr, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 vcatalog alter: ALTER VIEW RENAME goes to the view alter callback", "[capi_v2][vcatalog]") {
	SECTION("the view is renamed") {
		AlterFixture f;
		auto conn = f.fx.conn;
		REQUIRE(Rows(conn, "SELECT * FROM db.v WHERE answer = 42") == 1);
		REQUIRE(RunSql(conn, "ALTER VIEW db.v RENAME TO w") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(f.store.alterations == std::vector<std::string> {"view v: rename to w"});
		REQUIRE(f.store.info_checks_passed);
		// The find callback hands out the view under its new name
		REQUIRE(Rows(conn, "SELECT view_name FROM duckdb_views() WHERE database_name = 'db' AND view_name = 'w'") == 1);
		REQUIRE(Rows(conn, "SELECT * FROM db.w WHERE answer = 42") == 1);
		REQUIRE(Contains(ErrorText(conn, "SELECT * FROM db.v"), "does not exist"));
	}
	SECTION("DuckDB resolves the view, IF EXISTS and the new name") {
		AlterFixture f;
		auto conn = f.fx.conn;
		REQUIRE(RunSql(conn, "ALTER VIEW IF EXISTS db.missing RENAME TO w") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Contains(ErrorText(conn, "ALTER VIEW db.missing RENAME TO w"), "missing"));
		REQUIRE(Contains(ErrorText(conn, "ALTER VIEW db.v RENAME TO t"), "already exists"));
		REQUIRE(Contains(ErrorText(conn, "ALTER VIEW db.t RENAME TO w"), "trying to alter type"));
		REQUIRE(Contains(ErrorText(conn, "ALTER TABLE db.v RENAME TO w"), "trying to alter type"));
		REQUIRE(f.store.alterations.empty());
	}
	SECTION("an error of the callback fails the statement") {
		AlterFixture f;
		f.store.fail_alter = true;
		REQUIRE(Contains(ErrorText(f.fx.conn, "ALTER VIEW db.v RENAME TO w"), "the store refused the alteration"));
	}
	SECTION("without a view alter callback, altering a view is not supported") {
		AlterFixture f(false);
		REQUIRE(Contains(ErrorText(f.fx.conn, "ALTER VIEW db.v RENAME TO w"),
		                 "Altering views is not supported in valter databases"));
	}
	SECTION("the setter checks its arguments") {
		REQUIRE(duckdb_v2_vcatalog_set_view_alter_callback(nullptr, ViewAlter, nullptr) != DUCKDB_V2_ERROR_NONE);
	}
}

} // namespace vcatalog_alter

} // namespace test_capi_v2
