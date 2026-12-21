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

//! Records whether entries of V2GatedLogType would be recorded, at its level and below it, when the option is set
struct ShouldLogSeen {
	bool at_level = false;
	bool below_level = true;
	bool other_type = true;
};

void RecordShouldLog(duckdb_v2_custom_option_update_info_handle info, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_custom_option_update_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &seen = *static_cast<ShouldLogSeen *>(user_data);
	std::string_view type = "V2GatedLogType";
	std::string_view other = "V2OtherGatedLogType";
	if (duckdb_v2_context_should_log(context, DUCKDB_V2_LOG_LEVEL_INFO, type.data(), type.size(), &seen.at_level,
	                                 err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_should_log(context, DUCKDB_V2_LOG_LEVEL_DEBUG, type.data(), type.size(), &seen.below_level,
	                                 err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_context_should_log(context, DUCKDB_V2_LOG_LEVEL_INFO, other.data(), other.size(), &seen.other_type, err);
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
	// Destroying twice, or nothing, is fine
	REQUIRE(duckdb_v2_log_type_destroy(&log_type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_log_type_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 log type: a context reports whether an entry would be recorded", "[capi_v2][log_type]") {
	EnvFixture fx;
	REQUIRE(RegisterLogType(fx.instance, MakeLogType(fx.factory, "V2GatedLogType")) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterLogType(fx.instance, MakeLogType(fx.factory, "V2OtherGatedLogType")) == DUCKDB_V2_ERROR_NONE);

	// The answers are read in the update callback of an option, which runs with a context
	auto seen = new ShouldLogSeen();
	duckdb_v2_custom_option_handle option = nullptr;
	REQUIRE(duckdb_v2_custom_option_create(fx.factory, &option, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "v2_gated_option";
	REQUIRE(duckdb_v2_custom_option_set_name(option, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	REQUIRE(duckdb_v2_custom_option_set_type(option, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_opaque user_data = {seen, [](void *ptr) { delete static_cast<ShouldLogSeen *>(ptr); }, nullptr};
	REQUIRE(duckdb_v2_custom_option_set_user_data(option, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_option_set_update_callback(option, RecordShouldLog, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_custom_option(fx.conn, option, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_custom_option_destroy(&option);

	// Logging is off: nothing would be recorded
	seen->at_level = true;
	REQUIRE(RunSql(fx.conn, "SET v2_gated_option = 1") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(!seen->at_level);

	// Enabled for the type at its level: entries at the level would be, entries below it and of other types not
	REQUIRE(RunSql(fx.conn, "CALL enable_logging('V2GatedLogType')") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SET v2_gated_option = 2") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(seen->at_level);
	REQUIRE(!seen->below_level);
	REQUIRE(!seen->other_type);

	// Invalid arguments
	bool should_log = true;
	REQUIRE(duckdb_v2_context_should_log(nullptr, DUCKDB_V2_LOG_LEVEL_INFO, nullptr, 0, &should_log, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
