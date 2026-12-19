#include "test_capi_v2.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 context: the client state a function reads from its context - the text of the statement, the transaction id,
// the default database and the search path.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

struct {
	std::string query;
	uint64_t transaction_id = 0;
	std::string default_database;
	DUCKDB_V2_ERROR default_database_rc = DUCKDB_V2_ERROR_NONE;
	std::vector<std::string> paths[3];
	DUCKDB_V2_ERROR unknown_part_rc = DUCKDB_V2_ERROR_NONE;
} client_probe;

// Reads a search path value: one "catalog.schema" string per entry, "NULL" for an entry without a catalog.
std::vector<std::string> ReadSearchPath(duckdb_v2_value_handle path) {
	std::vector<std::string> result;
	idx_t count = 0;
	REQUIRE(duckdb_v2_value_get_child_count(path, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (idx_t i = 0; i < count; i++) {
		duckdb_v2_value_handle entry = nullptr;
		REQUIRE(duckdb_v2_value_get_child(path, i, &entry, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_value_handle catalog = nullptr;
		duckdb_v2_value_handle schema = nullptr;
		REQUIRE(duckdb_v2_value_get_child(entry, 0, &catalog, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_value_get_child(entry, 1, &schema, nullptr) == DUCKDB_V2_ERROR_NONE);
		bool catalog_null = false;
		REQUIRE(duckdb_v2_value_is_null(catalog, &catalog_null, nullptr) == DUCKDB_V2_ERROR_NONE);
		std::string text;
		if (catalog_null) {
			duckdb_v2_value_destroy(&catalog);
			text = "NULL";
		} else {
			text = ConsumeValue<std::string>(catalog);
		}
		result.push_back(text + "." + ConsumeValue<std::string>(schema));
		duckdb_v2_value_destroy(&entry);
	}
	return result;
}

// client_probe() -> INTEGER: records the client state of its context, returns 0.
void ClientProbeExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *err) {
	duckdb_v2_value_handle text = nullptr;
	if (duckdb_v2_context_get_query_text(context, &text, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_get_transaction_id(context, &client_probe.transaction_id, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	client_probe.query = ConsumeValue<std::string>(text);
	duckdb_v2_value_handle database = nullptr;
	duckdb_v2_error_info_handle database_err = nullptr;
	client_probe.default_database_rc = duckdb_v2_context_get_default_database(context, &database, &database_err);
	if (client_probe.default_database_rc == DUCKDB_V2_ERROR_NONE) {
		client_probe.default_database = ConsumeValue<std::string>(database);
	} else {
		duckdb_v2_error_info_destroy(&database_err);
	}
	const DUCKDB_V2_SEARCH_PATH parts[] = {DUCKDB_V2_SEARCH_PATH_DEFAULT, DUCKDB_V2_SEARCH_PATH_SET,
	                                       DUCKDB_V2_SEARCH_PATH_FULL};
	for (idx_t i = 0; i < 3; i++) {
		duckdb_v2_value_handle path = nullptr;
		if (duckdb_v2_context_get_search_path(context, parts[i], &path, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		client_probe.paths[i] = ReadSearchPath(path);
		duckdb_v2_value_destroy(&path);
	}
	duckdb_v2_value_handle unknown = nullptr;
	duckdb_v2_error_info_handle unknown_err = nullptr;
	client_probe.unknown_part_rc =
	    duckdb_v2_context_get_search_path(context, static_cast<DUCKDB_V2_SEARCH_PATH>(9), &unknown, &unknown_err);
	if (unknown_err) {
		duckdb_v2_error_info_destroy(&unknown_err);
	}
	duckdb_v2_vector_handle out = nullptr;
	idx_t count = 0;
	void *raw = nullptr;
	if (duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int32_t *>(raw)[i] = 0;
	}
}

// Runs a query producing a single VARCHAR cell.
std::string ClientQueryText(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	auto out = std::string(Convert(static_cast<const duckdb_v2_bytes *>(view.data)[SelAt(view.sel, 0)]));
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

// The entries of a search path part in the "catalog.schema" form of ReadSearchPath, read through SQL.
std::string Joined(const std::vector<std::string> &entries, bool schema_only) {
	std::string result;
	for (auto &entry : entries) {
		if (!result.empty()) {
			result += ",";
		}
		result += schema_only ? entry.substr(entry.find('.') + 1) : entry;
	}
	return result;
}

void RegisterClientProbe(EnvFixture &fx) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "client_probe";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, ClientProbeExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
	                                               DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
}

} // namespace

TEST_CASE("V2 context: the text of the statement and the transaction id", "[capi_v2][context]") {
	EnvFixture fx;
	client_probe = {};
	RegisterClientProbe(fx);

	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(client_probe.query == "SELECT client_probe()");
	// The text current_query() reports in the same statement
	auto text = ClientQueryText(fx.conn, "SELECT current_query() || client_probe()::VARCHAR");
	REQUIRE(client_probe.query + "0" == text);

	// Every statement of a transaction has the id txid_current() reports
	REQUIRE(RunSql(fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	const auto id = client_probe.transaction_id;
	REQUIRE(std::to_string(id) == ClientQueryText(fx.conn, "SELECT txid_current()::VARCHAR"));
	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(client_probe.transaction_id == id);
	REQUIRE(RunSql(fx.conn, "COMMIT") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(client_probe.transaction_id != id);

	// Null arguments are refused
	duckdb_v2_value_handle value = nullptr;
	uint64_t txid = 0;
	REQUIRE(duckdb_v2_context_get_query_text(nullptr, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_context_get_transaction_id(nullptr, &txid, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_context_get_default_database(nullptr, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_context_get_search_path(nullptr, DUCKDB_V2_SEARCH_PATH_FULL, &value, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 context: the default database and the search path", "[capi_v2][context]") {
	EnvFixture fx;
	client_probe = {};
	RegisterClientProbe(fx);

	// A fresh connection: no entries set, the default schema names no catalog
	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(client_probe.default_database_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(client_probe.default_database == ClientQueryText(fx.conn, "SELECT current_database()"));
	REQUIRE(client_probe.paths[0] == std::vector<std::string> {"NULL.main"});
	REQUIRE(client_probe.paths[1].empty());
	REQUIRE(Joined(client_probe.paths[2], true) ==
	        ClientQueryText(fx.conn, "SELECT array_to_string(current_schemas(true), ',')"));
	REQUIRE(client_probe.paths[2].front() == "temp.main");

	// Entries set by SET search_path, and the default schema USE selects
	REQUIRE(RunSql(fx.conn, "ATTACH ':memory:' AS other") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "CREATE SCHEMA other.s1") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "CREATE SCHEMA \"Odd.Name\"") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SET search_path = 'other.s1,\"Odd.Name\"'") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Joined(client_probe.paths[1], true) ==
	        ClientQueryText(fx.conn, "SELECT array_to_string(current_schemas(false), ',')"));
	REQUIRE(client_probe.paths[1].front() == "other.s1");
	REQUIRE(Joined(client_probe.paths[2], true) ==
	        ClientQueryText(fx.conn, "SELECT array_to_string(current_schemas(true), ',')"));
	REQUIRE(client_probe.paths[0].size() == 1);
	REQUIRE(client_probe.paths[0][0].substr(client_probe.paths[0][0].find('.') + 1) ==
	        ClientQueryText(fx.conn, "SELECT current_schema()"));

	REQUIRE(RunSql(fx.conn, "USE other") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT client_probe()") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(client_probe.default_database == "other");
	REQUIRE(client_probe.paths[0] == std::vector<std::string> {"other.main"});

	// An unknown part is refused
	REQUIRE(client_probe.unknown_part_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
