#include "test_capi_v2.hpp"

#include <cstring>

// ---------------------------------------------------------------------------
// V2 custom type tests: bind a name to a base type, register it, and refer to
// it from SQL. A custom type shares its base type's representation, so values
// flow through the base type's accessors; only the name it goes by changes.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// Create a custom type on the connection with the given name and base type.
duckdb_v2_custom_type_handle MakeCustomType(duckdb_v2_connection_handle conn, std::string_view name,
                                            duckdb_v2_logical_type_handle base) {
	duckdb_v2_custom_type_handle type = nullptr;
	REQUIRE(duckdb_v2_custom_type_create(FactoryOf(conn), &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_type_set_name(type, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_type_set_base_type(type, base, nullptr) == DUCKDB_V2_ERROR_NONE);
	return type;
}

// Run a query producing a single VARCHAR cell.
std::string QueryText(duckdb_v2_connection_handle conn, std::string_view sql) {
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

// Whether a query fails, either at bind time or while its (lazily executed) stream is stepped.
bool TypeQueryFails(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql, &result);
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, nullptr);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc != DUCKDB_V2_ERROR_NONE || status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED ||
		    status == DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
			break;
		}
		if (status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, nullptr);
		}
	}
	duckdb_v2_result_destroy(&result);
	return rc != DUCKDB_V2_ERROR_NONE;
}

} // namespace

TEST_CASE("V2 custom type: register on connection and use in SQL", "[capi_v2][custom_type]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	auto type = MakeCustomType(fx.conn, "TEMPERATURE", integer);
	REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_type_destroy(&type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(type == nullptr);
	duckdb_v2_logical_type_destroy(&integer);

	// The name resolves in SQL, and a value of it reports the custom name rather than the base type's.
	REQUIRE(QueryText(fx.conn, "SELECT typeof(CAST(42 AS temperature))") == "TEMPERATURE");
	// The representation is the base type's, so the base type's operations still apply.
	REQUIRE(QueryText(fx.conn, "SELECT (CAST(42 AS temperature)::INTEGER + 1)::VARCHAR") == "43");
	// And it can be used as a column type.
	ExecSQL(fx.conn, "CREATE TABLE readings (t temperature)");
	ExecSQL(fx.conn, "INSERT INTO readings VALUES (7), (9)");
	REQUIRE(QueryText(fx.conn, "SELECT sum(t::INTEGER)::VARCHAR FROM readings") == "16");
	REQUIRE(QueryText(fx.conn, "SELECT typeof(t) FROM readings LIMIT 1") == "TEMPERATURE");
}

TEST_CASE("V2 custom type: base type keeps its parameters", "[capi_v2][custom_type]") {
	EnvFixture fx;

	// A parameterised base type carries its parameters into the custom type.
	auto decimal =
	    MakeType(fx.factory, "decimal", nullptr, {MakeInt32Value(fx.factory, 5), MakeInt32Value(fx.factory, 2)});
	auto type = MakeCustomType(fx.conn, "MONEY", decimal);
	REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_custom_type_destroy(&type);
	duckdb_v2_logical_type_destroy(&decimal);

	REQUIRE(QueryText(fx.conn, "SELECT typeof(CAST(1.5 AS money))") == "MONEY");
	// The base type's width and scale still apply.
	REQUIRE(QueryText(fx.conn, "SELECT CAST(1.005 AS money)::VARCHAR") == "1.01");
	REQUIRE(TypeQueryFails(fx.conn, "SELECT CAST(1000 AS money)"));
}

TEST_CASE("V2 custom type: registration refusals", "[capi_v2][custom_type]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);

	// No name.
	{
		duckdb_v2_custom_type_handle type = nullptr;
		REQUIRE(duckdb_v2_custom_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_set_base_type(type, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_custom_type_destroy(&type);
	}

	// No base type.
	{
		duckdb_v2_custom_type_handle type = nullptr;
		REQUIRE(duckdb_v2_custom_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
		std::string_view name_str = "no_base";
		REQUIRE(duckdb_v2_custom_type_set_name(type, name_str.data(), name_str.size(), nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_custom_type_destroy(&type);
	}

	// ANY is a signature wildcard, not something a registered type can be built on.
	{
		auto type = MakeCustomType(fx.conn, "any_base", any);
		REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_custom_type_destroy(&type);
	}

	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&any);
}

TEST_CASE("V2 custom type: null arguments and destroy null-safety", "[capi_v2][custom_type]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	duckdb_v2_custom_type_handle type = nullptr;
	REQUIRE(duckdb_v2_custom_type_create(nullptr, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(type == nullptr);
	REQUIRE(duckdb_v2_custom_type_create(fx.factory, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_connection_register_custom_type(nullptr, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	REQUIRE(duckdb_v2_custom_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	// A view with a null pointer but a non-zero length is rejected; the empty view is a legitimate (empty) name,
	// which registration then refuses.
	REQUIRE(duckdb_v2_custom_type_set_name(type, nullptr, 4, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_custom_type_set_name(type, nullptr, 0, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name_str3 = "x";
	REQUIRE(duckdb_v2_custom_type_set_name(nullptr, name_str3.data(), name_str3.size(), nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_custom_type_set_base_type(type, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_custom_type_set_base_type(nullptr, integer, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_custom_type_destroy(&type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(type == nullptr);

	// Destroy is null-safe on both the pointer and the handle behind it.
	REQUIRE(duckdb_v2_custom_type_destroy(&type) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_type_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);

	duckdb_v2_logical_type_destroy(&integer);
}

namespace {

// Refuses a length below 1, and counts the types it checked in the int the user data points to.
void BindFixedLength(duckdb_v2_logical_type_handle type, void *user_data, duckdb_v2_error_info_handle *err) {
	(*static_cast<int *>(user_data))++;
	const char *name = nullptr;
	idx_t name_length = 0;
	duckdb_v2_value_handle length = nullptr;
	int32_t value = 0;
	if (duckdb_v2_logical_type_get_param(type, 0, &name, &name_length, &length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto rc = duckdb_v2_value_get_int(length, &value, err);
	duckdb_v2_value_destroy(&length);
	if (rc == DUCKDB_V2_ERROR_NONE && value < 1) {
		std::string_view message = "the length must be positive";
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_error_info_set_text(*err, message.data(), message.size());
	}
}

} // namespace

TEST_CASE("V2 custom type: parameters and the bind callback", "[capi_v2][custom_type]") {
	static int destroyed;
	destroyed = 0;
	{
		EnvFixture fx;
		auto blob = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BLOB);
		auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
		auto type = MakeCustomType(fx.conn, "FIXEDLEN", blob);
		std::string_view length = "length";
		REQUIRE(duckdb_v2_custom_type_add_parameter(type, length.data(), length.size(), integer, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		// A parameter name is given once
		REQUIRE(duckdb_v2_custom_type_add_parameter(type, length.data(), length.size(), integer, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_add_parameter(type, length.data(), 0, integer, nullptr) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_add_parameter(type, length.data(), length.size(), nullptr, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		auto checked = new int(0);
		duckdb_v2_opaque opaque {checked,
		                         [](void *data) {
			                         destroyed++;
			                         delete static_cast<int *>(data);
		                         },
		                         nullptr};
		REQUIRE(duckdb_v2_custom_type_set_user_data(type, &opaque, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_set_bind_callback(type, BindFixedLength, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, type, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_destroy(&type) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_logical_type_destroy(&integer);
		duckdb_v2_logical_type_destroy(&blob);

		// The type prints with its values
		REQUIRE(QueryText(fx.conn, "SELECT typeof(NULL::FIXEDLEN(4))") == "FIXEDLEN(4)");
		REQUIRE(QueryText(fx.conn, "SELECT typeof(NULL::FIXEDLEN(2)[])") == "FIXEDLEN(2)[]");
		REQUIRE(*checked >= 2);
		// The bind callback refuses a type, and DuckDB a missing, NULL or ill-typed value
		REQUIRE(TypeQueryFails(fx.conn, "SELECT NULL::FIXEDLEN(0)"));
		REQUIRE(TypeQueryFails(fx.conn, "SELECT NULL::FIXEDLEN"));
		REQUIRE(TypeQueryFails(fx.conn, "SELECT NULL::FIXEDLEN(NULL)"));
		REQUIRE(TypeQueryFails(fx.conn, "SELECT NULL::FIXEDLEN('x')"));
		REQUIRE(TypeQueryFails(fx.conn, "SELECT NULL::FIXEDLEN(1, 2)"));

		// The bound type gives back its value, positionally
		std::string_view text = "FIXEDLEN(16)";
		duckdb_v2_logical_type_handle bound = nullptr;
		REQUIRE(duckdb_v2_factory_create_type_from_text(fx.factory, text.data(), text.size(), &bound, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		idx_t count = 0;
		REQUIRE(duckdb_v2_logical_type_get_param_count(bound, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(count == 1);
		const char *name = nullptr;
		idx_t name_length = 1;
		duckdb_v2_value_handle value = nullptr;
		REQUIRE(duckdb_v2_logical_type_get_param(bound, 0, &name, &name_length, &value, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(name_length == 0);
		int32_t got = 0;
		REQUIRE(duckdb_v2_value_get_int(value, &got, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(got == 16);
		duckdb_v2_value_destroy(&value);
		duckdb_v2_logical_type_destroy(&bound);

		REQUIRE(duckdb_v2_custom_type_add_parameter(nullptr, length.data(), length.size(), nullptr, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_set_bind_callback(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_custom_type_set_user_data(nullptr, nullptr, nullptr) != DUCKDB_V2_ERROR_NONE);
		// the registered type keeps the user data until the database closes
		REQUIRE(destroyed == 0);
	}
	REQUIRE(destroyed == 1);
}

} // namespace test_capi_v2
