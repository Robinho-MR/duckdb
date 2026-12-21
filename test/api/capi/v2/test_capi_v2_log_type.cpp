#include "test_capi_v2.hpp"

#include <string>
#include <string_view>
#include <vector>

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

duckdb_v2_value_handle Varchar(duckdb_v2_factory_handle factory, std::string_view text) {
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_value_create_varchar(factory, text.data(), text.size(), &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	return value;
}

//! A {'catalog': ..., 'query': ..., 'elapsed_ms': ...} value, as a structured log entry holds it
duckdb_v2_value_handle MakeEntry(duckdb_v2_factory_handle factory, std::string_view catalog, std::string_view query,
                                 int64_t elapsed_ms) {
	duckdb_v2_value_handle children[3] = {Varchar(factory, catalog), Varchar(factory, query), nullptr};
	REQUIRE(duckdb_v2_value_create_bigint(factory, elapsed_ms, &children[2], nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *names[3] = {"catalog", "query", "elapsed_ms"};
	idx_t lengths[3] = {7, 5, 10};
	duckdb_v2_value_handle entry = nullptr;
	REQUIRE(duckdb_v2_value_create_struct(factory, names, lengths, children, 3, &entry, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	for (auto &child : children) {
		duckdb_v2_value_destroy(&child);
	}
	return entry;
}

duckdb_v2_logical_type_handle TypeOf(duckdb_v2_value_handle value) {
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_value_get_logical_type(value, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	return type;
}

std::string ToText(duckdb_v2_value_handle value) {
	idx_t length = 0;
	REQUIRE(duckdb_v2_value_to_string(value, nullptr, 0, &length, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string text(length, '\0');
	REQUIRE(duckdb_v2_value_to_string(value, &text[0], length + 1, &length, nullptr) == DUCKDB_V2_ERROR_NONE);
	return text;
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

TEST_CASE("V2 log type: a message type parses its entries into fields", "[capi_v2][log_type]") {
	EnvFixture fx;

	auto entry = MakeEntry(fx.factory, "lake", "SELECT 'it''s', 2 FROM t", 3);
	auto type = TypeOf(entry);
	auto log_type = MakeLogType(fx.factory, "V2StructuredLogType");
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&type);
	REQUIRE(RegisterLogType(fx.instance, log_type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 1 / is_structured::INTEGER FROM duckdb_log_types() WHERE name = "
	                        "'V2StructuredLogType'") == DUCKDB_V2_ERROR_NONE);

	// The message is the text of the STRUCT value, which duckdb_logs_parsed casts back
	REQUIRE(RunSql(fx.conn, "CALL enable_logging('V2StructuredLogType')") == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "V2StructuredLogType";
	auto message = ToText(entry);
	duckdb_v2_value_destroy(&entry);
	REQUIRE(duckdb_v2_connection_log(fx.conn, DUCKDB_V2_LOG_LEVEL_INFO, name.data(), name.size(), message.data(),
	                                 message.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 1 / (count(*) = 1 AND bool_and(catalog = 'lake' AND query = "
	                        "'SELECT ''it''''s'', 2 FROM t' AND elapsed_ms = 3))::INTEGER FROM "
	                        "duckdb_logs_parsed('V2StructuredLogType')") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 log type: the message type is checked and applies at registration", "[capi_v2][log_type]") {
	EnvFixture fx;
	auto log_type = MakeLogType(fx.factory, "V2NotStructuredLogType");

	// Only a STRUCT type gives entries fields: flat types and other nested types are refused
	std::vector<duckdb_v2_logical_type_handle> refused = {
	    MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR),
	    MakeListType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT),
	    MakeMapType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT)};
	for (auto &type : refused) {
		REQUIRE(duckdb_v2_log_type_set_message_type(log_type, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_logical_type_destroy(&type);
	}
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// A type registered before the call keeps plain text entries, one registered after it is structured
	REQUIRE(duckdb_v2_instance_register_log_type(fx.instance, log_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto first = MakeStructType(fx.factory, {"kind"}, {DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR});
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, first, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&first);
	// Calling again replaces the type
	auto second = MakeStructType(fx.factory, {"kind", "n"},
	                             {DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT});
	REQUIRE(duckdb_v2_log_type_set_message_type(log_type, second, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_log_type_set_message_type(nullptr, second, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_logical_type_destroy(&second);
	std::string_view earlier = "V2NotStructuredLogType";
	std::string_view later = "V2LaterStructuredLogType";
	REQUIRE(duckdb_v2_log_type_set_name(log_type, later.data(), later.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterLogType(fx.instance, log_type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 1 / (count(*) = 2 AND bool_and(is_structured = (name = "
	                        "'V2LaterStructuredLogType')))::INTEGER FROM duckdb_log_types() WHERE name IN "
	                        "('V2NotStructuredLogType', 'V2LaterStructuredLogType')") == DUCKDB_V2_ERROR_NONE);

	REQUIRE(RunSql(fx.conn, "CALL enable_logging(['V2NotStructuredLogType', 'V2LaterStructuredLogType'])") ==
	        DUCKDB_V2_ERROR_NONE);
	std::string_view message = "{'kind': first, 'n': 42}";
	for (auto type : {earlier, later}) {
		REQUIRE(duckdb_v2_connection_log(fx.conn, DUCKDB_V2_LOG_LEVEL_INFO, type.data(), type.size(), message.data(),
		                                 message.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	// The later type has the fields of the replacing type, the earlier one a single message column
	REQUIRE(RunSql(fx.conn, "SELECT 1 / (count(*) = 1 AND bool_and(kind = 'first' AND n = 42))::INTEGER FROM "
	                        "duckdb_logs_parsed('V2LaterStructuredLogType')") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 1 / (count(*) = 1 AND bool_and(message = '{''kind'': first, ''n'': 42}'))::INTEGER "
	                        "FROM duckdb_logs_parsed('V2NotStructuredLogType')") == DUCKDB_V2_ERROR_NONE);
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
