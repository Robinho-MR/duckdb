#include "test_capi_v2.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <string>

// ---------------------------------------------------------------------------
// V2 vcatalog type tests: a database type whose schema "main" holds types,
// found, listed, created and dropped through the callbacks of the
// vcatalog_type module.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// What the type callbacks saw, and the types the schema holds. Carried in the vcatalog's user data.
struct VTypeRecorder {
	std::recursive_mutex lock;
	//! The types of "main" by lower-case name, owned
	std::map<std::string, duckdb_v2_logical_type_handle> types;
	idx_t finds = 0;
	idx_t lists = 0;
	idx_t creates = 0;
	idx_t drops = 0;
	std::string last_find;
	std::string last_create;
	std::string last_drop;
	bool last_drop_cascade = false;
	//! Whether the type a create callback received was an ENUM
	bool created_enum = false;
	//! Whether every callback received its schema, transaction and context
	bool handles_seen = true;
	bool fail_create = false;
	//! Whether the find callback could not report a type that is not fully defined
	bool incomplete_type_rejected = false;

	~VTypeRecorder() {
		for (auto &entry : types) {
			duckdb_v2_logical_type_destroy(&entry.second);
		}
	}
};

using VTypeLock = std::lock_guard<std::recursive_mutex>;

std::string VTypeLower(const char *name, idx_t name_length) {
	std::string result(name, name_length);
	std::transform(result.begin(), result.end(), result.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return result;
}

// The schema "main" of an attached database, built on first use and destroyed on DETACH.
struct VTypeCatalogState {
	duckdb_v2_vcatalog_schema_handle main = nullptr;
};

void VTypeDestroyCatalogState(void *ptr) {
	auto state = static_cast<VTypeCatalogState *>(ptr);
	duckdb_v2_vcatalog_schema_destroy(&state->main);
	delete state;
}

VTypeRecorder &VTypeRecorderOf(duckdb_v2_vcatalog_database_handle database) {
	void *user_data = nullptr;
	duckdb_v2_vcatalog_database_get_user_data(database, &user_data, nullptr);
	return *static_cast<VTypeRecorder *>(user_data);
}

void VTypeFail(duckdb_v2_error_info_handle *err, std::string_view text) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, text.data(), text.size());
}

void VTypeAttach(duckdb_v2_vcatalog_attach_info_handle info, duckdb_v2_vcatalog_database_handle,
                 duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque state = {new VTypeCatalogState(), VTypeDestroyCatalogState, nullptr};
	if (duckdb_v2_vcatalog_attach_set_catalog_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		VTypeDestroyCatalogState(state.ptr);
	}
}

// The main schema of the database, built on first use.
duckdb_v2_vcatalog_schema_handle VTypeMainSchema(duckdb_v2_vcatalog_database_handle database,
                                                 duckdb_v2_error_info_handle *err) {
	void *catalog_state = nullptr;
	if (duckdb_v2_vcatalog_database_get_catalog_state(database, &catalog_state, err) != DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	auto &state = *static_cast<VTypeCatalogState *>(catalog_state);
	if (!state.main) {
		duckdb_v2_vcatalog_schema_builder_handle builder = nullptr;
		if (duckdb_v2_vcatalog_schema_builder_create(database, "main", 4, &builder, err) != DUCKDB_V2_ERROR_NONE) {
			return nullptr;
		}
		if (duckdb_v2_vcatalog_schema_builder_build(&builder, &state.main, err) != DUCKDB_V2_ERROR_NONE) {
			return nullptr;
		}
	}
	return state.main;
}

void VTypeSchemaFind(duckdb_v2_vcatalog_schema_find_info_handle info, duckdb_v2_vcatalog_database_handle database,
                     duckdb_v2_vcatalog_transaction_handle, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	const char *name = nullptr;
	idx_t name_length = 0;
	if (duckdb_v2_vcatalog_schema_find_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (VTypeLower(name, name_length) != "main") {
		return;
	}
	auto main = VTypeMainSchema(database, err);
	if (main) {
		duckdb_v2_vcatalog_schema_find_set_schema(info, main, err);
	}
}

void VTypeSchemaList(duckdb_v2_vcatalog_schema_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
                     duckdb_v2_vcatalog_transaction_handle, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	auto main = VTypeMainSchema(database, err);
	if (main) {
		duckdb_v2_vcatalog_schema_list_add_schema(info, main, err);
	}
}

void VTypeFind(duckdb_v2_vcatalog_type_find_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle transaction, duckdb_v2_vcatalog_schema_handle schema,
               const char *name, idx_t name_length, duckdb_v2_context_handle context,
               duckdb_v2_error_info_handle *err) {
	auto &recorder = VTypeRecorderOf(database);
	VTypeLock guard(recorder.lock);
	recorder.finds++;
	recorder.last_find.assign(name, name_length);
	if (!schema || !transaction || !context) {
		recorder.handles_seen = false;
	}
	auto key = VTypeLower(name, name_length);
	if (key == "incomplete") {
		// ANY names no fully defined type
		duckdb_v2_logical_type_handle any = nullptr;
		duckdb_v2_factory_handle factory = nullptr;
		duckdb_v2_context_get_factory(context, &factory, nullptr);
		duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY, nullptr, nullptr, nullptr, 0,
		                                      &any, nullptr);
		duckdb_v2_error_info_handle refused = nullptr;
		recorder.incomplete_type_rejected =
		    any && duckdb_v2_vcatalog_type_find_set_type(info, any, &refused) == DUCKDB_V2_ERROR_INPUT_INVALID;
		duckdb_v2_error_info_destroy(&refused);
		duckdb_v2_logical_type_destroy(&any);
		return;
	}
	auto entry = recorder.types.find(key);
	if (entry != recorder.types.end()) {
		duckdb_v2_vcatalog_type_find_set_type(info, entry->second, err);
	}
}

void VTypeList(duckdb_v2_vcatalog_type_list_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle, duckdb_v2_vcatalog_schema_handle, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	auto &recorder = VTypeRecorderOf(database);
	VTypeLock guard(recorder.lock);
	recorder.lists++;
	for (auto &entry : recorder.types) {
		if (duckdb_v2_vcatalog_type_list_add_type(info, entry.first.data(), entry.first.size(), entry.second, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

void VTypeCreate(duckdb_v2_vcatalog_entry_create_info_handle info, duckdb_v2_logical_type_handle type,
                 duckdb_v2_vcatalog_database_handle database, duckdb_v2_vcatalog_transaction_handle transaction,
                 duckdb_v2_vcatalog_schema_handle schema, duckdb_v2_context_handle context,
                 duckdb_v2_error_info_handle *err) {
	auto &recorder = VTypeRecorderOf(database);
	VTypeLock guard(recorder.lock);
	if (!schema || !transaction || !context || !type) {
		recorder.handles_seen = false;
	}
	if (recorder.fail_create) {
		VTypeFail(err, "type create refused");
		return;
	}
	const char *name = nullptr;
	idx_t name_length = 0;
	if (duckdb_v2_vcatalog_entry_create_get_name(info, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
	duckdb_v2_logical_type_get_id(type, &id, nullptr);
	recorder.created_enum = id == DUCKDB_V2_LOGICAL_TYPE_ID_ENUM;
	duckdb_v2_logical_type_handle copy = nullptr;
	if (duckdb_v2_logical_type_copy(type, &copy, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	recorder.creates++;
	recorder.last_create.assign(name, name_length);
	auto &slot = recorder.types[VTypeLower(name, name_length)];
	duckdb_v2_logical_type_destroy(&slot);
	slot = copy;
}

void VTypeDrop(duckdb_v2_vcatalog_entry_drop_info_handle info, duckdb_v2_vcatalog_database_handle database,
               duckdb_v2_vcatalog_transaction_handle transaction, duckdb_v2_vcatalog_schema_handle schema,
               const char *name, idx_t name_length, duckdb_v2_context_handle context,
               duckdb_v2_error_info_handle *err) {
	auto &recorder = VTypeRecorderOf(database);
	VTypeLock guard(recorder.lock);
	if (!schema || !transaction || !context) {
		recorder.handles_seen = false;
	}
	if (duckdb_v2_vcatalog_entry_drop_is_cascade(info, &recorder.last_drop_cascade, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	recorder.drops++;
	recorder.last_drop.assign(name, name_length);
	auto entry = recorder.types.find(VTypeLower(name, name_length));
	if (entry != recorder.types.end()) {
		duckdb_v2_logical_type_destroy(&entry->second);
		recorder.types.erase(entry);
	}
}

// Registers the vcatalog "vtype", with the type callbacks only when `with_types` is set.
void RegisterVTypeCatalog(duckdb_v2_connection_handle conn, duckdb_v2_factory_handle factory, VTypeRecorder &recorder,
                          bool with_types) {
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	REQUIRE(duckdb_v2_vcatalog_create(factory, &vcatalog, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_name(vcatalog, "vtype", 5, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_attach_callback(vcatalog, VTypeAttach, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_schema_find_callback(vcatalog, VTypeSchemaFind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_schema_list_callback(vcatalog, VTypeSchemaList, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_types) {
		REQUIRE(duckdb_v2_vcatalog_set_type_find_callback(vcatalog, VTypeFind, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_type_list_callback(vcatalog, VTypeList, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_type_create_callback(vcatalog, VTypeCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_vcatalog_set_type_drop_callback(vcatalog, VTypeDrop, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_opaque data = {&recorder, nullptr, nullptr};
	REQUIRE(duckdb_v2_vcatalog_set_user_data(vcatalog, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_vcatalog(conn, vcatalog, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vcatalog_destroy(&vcatalog);
}

// The text of the error a statement fails with, or an empty string if it succeeds.
std::string VTypeError(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	// most errors surface while the result is read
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

bool VTypeContains(const std::string &haystack, std::string_view needle) {
	return haystack.find(needle) != std::string::npos;
}

idx_t VTypeRows(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto count = DrainRowCount(result);
	duckdb_v2_result_destroy(&result);
	return count;
}

} // namespace

TEST_CASE("V2 vcatalog: types are created, found, listed and dropped through their callbacks", "[capi_v2][vcatalog]") {
	VTypeRecorder recorder;
	EnvFixture fx;
	auto conn = fx.conn;
	RegisterVTypeCatalog(conn, fx.factory, recorder, true);
	REQUIRE(RunSql(conn, "ATTACH 'p' AS v (TYPE vtype)") == DUCKDB_V2_ERROR_NONE);

	REQUIRE(RunSql(conn, "CREATE TYPE v.main.mood AS ENUM ('sad', 'ok', 'happy')") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(recorder.creates == 1);
	REQUIRE(recorder.last_create == "mood");
	REQUIRE(recorder.created_enum);
	REQUIRE(recorder.handles_seen);

	// The name resolves to the type the find callback reports
	REQUIRE(VTypeRows(conn, "SELECT UNNEST(enum_range(NULL::v.main.mood))") == 3);
	REQUIRE(recorder.last_find == "mood");
	REQUIRE(VTypeRows(conn, "SELECT 1 WHERE CAST('ok' AS v.main.MOOD) = 'ok'") == 1);
	REQUIRE(recorder.last_find == "MOOD");
	REQUIRE(VTypeContains(VTypeError(conn, "SELECT CAST('meh' AS v.main.mood)"), "Could not convert"));

	SECTION("an unqualified name resolves while the schema is on the search path") {
		REQUIRE(RunSql(conn, "USE v") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(VTypeRows(conn, "SELECT 'happy'::mood") == 1);
		REQUIRE(RunSql(conn, "USE memory") == DUCKDB_V2_ERROR_NONE);
	}
	SECTION("a name the find callback does not resolve is not found") {
		REQUIRE(VTypeContains(VTypeError(conn, "SELECT NULL::v.main.nope"), "nope"));
		REQUIRE(recorder.last_find == "nope");
	}
	SECTION("the types of the schema are listed") {
		REQUIRE(RunSql(conn, "CREATE TYPE v.main.pair AS STRUCT(a INTEGER, b VARCHAR)") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(VTypeRows(conn, "SELECT type_name FROM duckdb_types() WHERE database_name = 'v'") == 2);
		REQUIRE(recorder.lists > 0);
	}
	SECTION("IF NOT EXISTS keeps an existing type") {
		REQUIRE(RunSql(conn, "CREATE TYPE IF NOT EXISTS v.main.mood AS ENUM ('x')") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(recorder.creates == 1);
		REQUIRE(recorder.drops == 0);
		REQUIRE(VTypeRows(conn, "SELECT UNNEST(enum_range(NULL::v.main.mood))") == 3);
	}
	SECTION("CREATE without IF NOT EXISTS fails for an existing type") {
		REQUIRE(VTypeContains(VTypeError(conn, "CREATE TYPE v.main.mood AS ENUM ('x')"), "already exists"));
		REQUIRE(recorder.creates == 1);
	}
	SECTION("OR REPLACE drops the existing type first") {
		REQUIRE(RunSql(conn, "CREATE OR REPLACE TYPE v.main.mood AS ENUM ('x', 'y')") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(recorder.drops == 1);
		REQUIRE(recorder.last_drop == "mood");
		REQUIRE(recorder.creates == 2);
		REQUIRE(VTypeRows(conn, "SELECT UNNEST(enum_range(NULL::v.main.mood))") == 2);
	}
	SECTION("DROP TYPE goes to the drop callback") {
		REQUIRE(RunSql(conn, "DROP TYPE v.main.mood CASCADE") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(recorder.drops == 1);
		REQUIRE(recorder.last_drop == "mood");
		REQUIRE(recorder.last_drop_cascade);
		REQUIRE(VTypeContains(VTypeError(conn, "SELECT NULL::v.main.mood"), "mood"));
		// IF EXISTS drops nothing that is not found
		REQUIRE(RunSql(conn, "DROP TYPE IF EXISTS v.main.mood") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(recorder.drops == 1);
		REQUIRE(VTypeContains(VTypeError(conn, "DROP TYPE v.main.mood"), "mood"));
		REQUIRE(recorder.drops == 1);
	}
	SECTION("a type is found anew within a transaction after it is replaced") {
		REQUIRE(RunSql(conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(VTypeRows(conn, "SELECT UNNEST(enum_range(NULL::v.main.mood))") == 3);
		REQUIRE(RunSql(conn, "CREATE OR REPLACE TYPE v.main.mood AS ENUM ('x')") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(VTypeRows(conn, "SELECT UNNEST(enum_range(NULL::v.main.mood))") == 1);
		REQUIRE(RunSql(conn, "COMMIT") == DUCKDB_V2_ERROR_NONE);
	}
	SECTION("an error of the create callback fails the statement") {
		recorder.fail_create = true;
		REQUIRE(VTypeContains(VTypeError(conn, "CREATE TYPE v.main.other AS ENUM ('a')"), "type create refused"));
		REQUIRE(VTypeContains(VTypeError(conn, "SELECT NULL::v.main.other"), "other"));
	}
	SECTION("a type must be fully defined") {
		REQUIRE_FALSE(VTypeError(conn, "SELECT NULL::v.main.incomplete").empty());
		REQUIRE(recorder.incomplete_type_rejected);
	}
	REQUIRE(RunSql(conn, "DETACH v") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 vcatalog: CREATE TYPE and DROP TYPE need their callbacks", "[capi_v2][vcatalog]") {
	VTypeRecorder recorder;
	EnvFixture fx;
	auto conn = fx.conn;
	RegisterVTypeCatalog(conn, fx.factory, recorder, false);
	REQUIRE(RunSql(conn, "ATTACH 'p' AS v (TYPE vtype)") == DUCKDB_V2_ERROR_NONE);

	REQUIRE(VTypeContains(VTypeError(conn, "CREATE TYPE v.main.mood AS ENUM ('a')"),
	                      "Creating types is not supported in vtype databases"));
	// Without a find callback no type is found, so there is nothing to drop
	REQUIRE(VTypeContains(VTypeError(conn, "DROP TYPE v.main.mood"), "mood"));
	REQUIRE(RunSql(conn, "DROP TYPE IF EXISTS v.main.mood") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(VTypeRows(conn, "SELECT type_name FROM duckdb_types() WHERE database_name = 'v'") == 0);
	REQUIRE(recorder.finds == 0);
}

TEST_CASE("V2 vcatalog: type arguments are checked", "[capi_v2][vcatalog]") {
	EnvFixture fx;
	duckdb_v2_vcatalog_handle vcatalog = nullptr;
	REQUIRE(duckdb_v2_vcatalog_create(fx.factory, &vcatalog, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_set_type_find_callback(nullptr, VTypeFind, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_set_type_list_callback(nullptr, VTypeList, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_set_type_create_callback(nullptr, VTypeCreate, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_set_type_drop_callback(nullptr, VTypeDrop, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// A callback can be unset again
	REQUIRE(duckdb_v2_vcatalog_set_type_find_callback(vcatalog, nullptr, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vcatalog_destroy(&vcatalog);

	duckdb_v2_logical_type_handle integer = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_from_text(fx.factory, "INTEGER", 7, &integer, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vcatalog_type_find_set_type(nullptr, integer, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vcatalog_type_list_add_type(nullptr, "t", 1, integer, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_logical_type_destroy(&integer);
}

} // namespace test_capi_v2
