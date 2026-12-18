#include "test_capi_v2.hpp"

#include <string>
#include <string_view>

// ---------------------------------------------------------------------------
// V2 log type tests: register a log type of our own and enable logging for it.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

duckdb_v2_log_type_handle MakeLogType(duckdb_v2_factory_handle factory, const char *name) {
	duckdb_v2_log_type_handle log_type = nullptr;
	REQUIRE(duckdb_v2_log_type_create(factory, &log_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (name) {
		std::string_view name_str = name;
		REQUIRE(duckdb_v2_log_type_set_name(log_type, name_str.data(), name_str.size(), nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	return log_type;
}

DUCKDB_V2_ERROR RegisterLogType(duckdb_v2_instance_handle instance, duckdb_v2_log_type_handle log_type) {
	auto rc = duckdb_v2_instance_register_log_type(instance, log_type, nullptr);
	duckdb_v2_log_type_destroy(&log_type);
	return rc;
}

} // namespace

TEST_CASE("V2 log type: a registered type can be enabled and written to", "[capi_v2][log_type]") {
	EnvFixture fx;

	// Unknown until it is registered
	REQUIRE(RunSql(fx.conn, "CALL enable_logging('V2RegisteredLogType')") != DUCKDB_V2_ERROR_NONE);

	auto log_type = MakeLogType(fx.factory, "V2RegisteredLogType");
	REQUIRE(duckdb_v2_log_type_set_level(log_type, DUCKDB_V2_LOG_LEVEL_WARNING, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterLogType(fx.instance, log_type) == DUCKDB_V2_ERROR_NONE);

	REQUIRE(RunSql(fx.conn, "CALL enable_logging('V2RegisteredLogType')") == DUCKDB_V2_ERROR_NONE);
	std::string_view type = "V2RegisteredLogType";
	std::string_view message = "hello";
	REQUIRE(duckdb_v2_connection_log(fx.conn, DUCKDB_V2_LOG_LEVEL_WARNING, type.data(), type.size(), message.data(),
	                                 message.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 1 / (count(*) = 1)::INTEGER FROM duckdb_logs WHERE type = "
	                        "'V2RegisteredLogType' AND message = 'hello'") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 log type: a message type makes the entries structured", "[capi_v2][log_type]") {
	EnvFixture fx;

	auto log_type = MakeLogType(fx.factory, "V2StructuredLogType");
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	// A flat type is rejected
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, bigint, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_logical_type_destroy(&bigint);

	auto message_type = MakeStructType(fx.factory, {"kind", "n"},
	                                   {DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT});
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, message_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&message_type);
	REQUIRE(RegisterLogType(fx.instance, log_type) == DUCKDB_V2_ERROR_NONE);

	REQUIRE(RunSql(fx.conn, "CALL enable_logging('V2StructuredLogType')") == DUCKDB_V2_ERROR_NONE);
	std::string_view type = "V2StructuredLogType";
	std::string_view message = "{'kind': 'first', 'n': 42}";
	REQUIRE(duckdb_v2_connection_log(fx.conn, DUCKDB_V2_LOG_LEVEL_INFO, type.data(), type.size(), message.data(),
	                                 message.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	// The fields are columns of duckdb_logs_parsed
	REQUIRE(RunSql(fx.conn, "SELECT CASE WHEN count(*) = 1 THEN 1 ELSE error('no parsed entry') END "
	                        "FROM duckdb_logs_parsed('V2StructuredLogType') WHERE kind = 'first' AND n = 42") ==
	        DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 log type: registration is validated", "[capi_v2][log_type]") {
	EnvFixture fx;

	// A name is required
	REQUIRE(RegisterLogType(fx.instance, MakeLogType(fx.factory, nullptr)) != DUCKDB_V2_ERROR_NONE);

	// A name is taken for good, also by the log types DuckDB provides
	REQUIRE(RegisterLogType(fx.instance, MakeLogType(fx.factory, "V2DuplicateLogType")) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterLogType(fx.instance, MakeLogType(fx.factory, "V2DuplicateLogType")) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterLogType(fx.instance, MakeLogType(fx.factory, "QueryLog")) != DUCKDB_V2_ERROR_NONE);

	// Invalid arguments
	REQUIRE(duckdb_v2_log_type_create(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_instance_register_log_type(fx.instance, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	auto log_type = MakeLogType(fx.factory, "V2InvalidLevelLogType");
	REQUIRE(duckdb_v2_log_type_set_level(log_type, static_cast<DUCKDB_V2_LOG_LEVEL>(7), nullptr) !=
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_log_type_destroy(&log_type);
	REQUIRE(log_type == nullptr);
	idx_t query_id = 1;
	bool present = true;
	REQUIRE(duckdb_v2_context_get_query_id(nullptr, &query_id, &present, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// Destroying twice, or nothing, is fine
	REQUIRE(duckdb_v2_log_type_destroy(&log_type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_log_type_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
}

} // namespace test_capi_v2
