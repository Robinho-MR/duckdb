#include "test_capi_v2.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 template types: placeholders in the parameter and return types of a scalar or aggregate function, which a call
// binds to the common type of the arguments they occur in. Everything that makes data rejects them.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

duckdb_v2_logical_type_handle MakeTemplate(duckdb_v2_factory_handle factory, std::string_view name) {
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_factory_create_template_type(factory, name.data(), name.size(), &type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(type != nullptr);
	return type;
}

duckdb_v2_logical_type_handle TemplateListOf(duckdb_v2_factory_handle factory, duckdb_v2_logical_type_handle child) {
	return MakeType(factory, "list", nullptr, {MakeTypeValue(factory, child)});
}

// The type of a result column, rendered as SQL text
std::string TemplateColumnTypeText(duckdb_v2_result_handle result, idx_t index) {
	duckdb_v2_schema_handle schema = nullptr;
	REQUIRE(duckdb_v2_result_get_schema(result, &schema, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *name = nullptr;
	idx_t name_length = 0;
	duckdb_v2_logical_type_handle type = nullptr; // borrowed
	REQUIRE(duckdb_v2_schema_get_field(schema, index, &name, &name_length, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto text = Render(type);
	duckdb_v2_schema_destroy(&schema);
	return text;
}

// The argument types the bind callback of the last call saw
std::vector<std::string> template_bound_types;

void TemplateRecordBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle,
                        duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	template_bound_types.clear();
	idx_t fixed = 0;
	idx_t variadic = 0;
	if (duckdb_v2_function_bind_get_arg_count(info, &fixed, &variadic, nullptr, nullptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < fixed + variadic; i++) {
		duckdb_v2_logical_type_handle type = nullptr;
		if (duckdb_v2_function_bind_get_arg_type(info, i, &type, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		template_bound_types.push_back(Render(type));
		duckdb_v2_logical_type_destroy(&type);
	}
}

// Writes NULL rows: the tests read the result types, not the values
void TemplateNullExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	idx_t count = 0;
	uint64_t *validity = nullptr;
	if (duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_flat_get_validity_mutable(result, &validity, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		validity[i / 64] &= ~(uint64_t(1) << (i % 64));
	}
}

duckdb_v2_scalar_function_handle MakeScalar(duckdb_v2_connection_handle conn, std::string_view name,
                                            const std::vector<duckdb_v2_logical_type_handle> &parameters,
                                            duckdb_v2_logical_type_handle return_type) {
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (idx_t i = 0; i < parameters.size(); i++) {
		auto parameter_name = "p" + std::to_string(i);
		REQUIRE(duckdb_v2_function_signature_add_parameter(
		            sig, parameter_name.data(), parameter_name.size(), parameters[i], nullptr,
		            DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, return_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, TemplateRecordBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, TemplateNullExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	return function;
}

// The text of the error a statement fails to bind with
std::string TemplateBindErrorText(duckdb_v2_connection_handle conn, std::string_view sql, DUCKDB_V2_ERROR &rc) {
	duckdb_v2_error_info_handle err = nullptr;
	QueryResult result;
	rc = Query(conn, sql, &result, &err);
	std::string text;
	if (err) {
		const char *data = nullptr;
		idx_t length = 0;
		REQUIRE(duckdb_v2_error_info_get_text(err, &data, &length) == DUCKDB_V2_ERROR_NONE);
		text = std::string(data, length);
		duckdb_v2_error_info_destroy(&err);
	}
	return text;
}

} // namespace

TEST_CASE("V2 template type: construction and inspection", "[capi_v2][template_type]") {
	EnvFixture fx;
	auto t = MakeTemplate(fx.factory, "T");
	DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
	REQUIRE(duckdb_v2_logical_type_get_id(t, &id, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(id == DUCKDB_V2_LOGICAL_TYPE_ID_TEMPLATE);
	REQUIRE(Render(t) == "T");
	// a template has no parameters
	idx_t count = 42;
	REQUIRE(duckdb_v2_logical_type_get_param_count(t, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(count == 0);
	const char *name = nullptr;
	idx_t name_length = 0;
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_logical_type_get_param(t, 0, &name, &name_length, &value, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(value == nullptr);

	// a template nests in a type parameter
	auto list = TemplateListOf(fx.factory, t);
	REQUIRE(Render(list) == "T[]");
	duckdb_v2_logical_type_destroy(&list);

	// the name is required, and only create_template_type makes a template
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_factory_create_template_type(fx.factory, "", 0, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_factory_create_template_type(fx.factory, nullptr, 0, &type, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_factory_create_template_type(fx.factory, nullptr, 1, &type, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_factory_create_template_type(nullptr, "T", 1, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_factory_create_type_from_id(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_TEMPLATE, nullptr, nullptr,
	                                              nullptr, 0, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(type == nullptr);
	duckdb_v2_logical_type_destroy(&t);
}

TEST_CASE("V2 template type: rejected wherever data or a concrete type is made", "[capi_v2][template_type]") {
	EnvFixture fx;
	auto t = MakeTemplate(fx.factory, "T");
	auto list = TemplateListOf(fx.factory, t);
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	for (auto type : {t, list}) {
		duckdb_v2_value_handle value = nullptr;
		REQUIRE(duckdb_v2_value_create_null(fx.factory, type, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		auto one = MakeInt32Value(fx.factory, 1);
		REQUIRE(duckdb_v2_value_cast(fx.factory, one, type, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(value == nullptr);
		duckdb_v2_value_destroy(&one);

		duckdb_v2_data_chunk_handle chunk = nullptr;
		REQUIRE(duckdb_v2_data_chunk_create(fx.factory, &type, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(chunk == nullptr);
		duckdb_v2_stats_handle stats = nullptr;
		REQUIRE(duckdb_v2_stats_create(fx.factory, type, &stats, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		int64_t cost = 0;
		REQUIRE(duckdb_v2_cast_get_implicit_cast_cost(fx.factory, integer, type, &cost, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_logical_type_handle derived = nullptr;
		REQUIRE(duckdb_v2_factory_create_type_with_alias(fx.factory, type, "thing", 5, &derived, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_logical_type_handle pair[] = {integer, type};
		REQUIRE(duckdb_v2_factory_create_common_type(fx.factory, pair, 2, &derived, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(derived == nullptr);
	}

	// a templated parameter has no default value
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto one = MakeInt32Value(fx.factory, 1);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, t, one, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_value_destroy(&one);
	duckdb_v2_scalar_function_destroy(&function);

	// a template that only the return type uses is determined by no call
	function = MakeScalar(fx.conn, "tmpl_return_only", {integer}, t);
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, &err) == DUCKDB_V2_ERROR_INPUT_INVALID);
	const char *text = nullptr;
	idx_t text_length = 0;
	REQUIRE(duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE);
	REQUIRE_THAT(std::string(text, text_length),
	             Catch::Contains("The return type T uses the template type 'T', which no parameter determines"));
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_scalar_function_destroy(&function);

	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&list);
	duckdb_v2_logical_type_destroy(&t);
}

TEST_CASE("V2 template type: a scalar call binds the template to the common type", "[capi_v2][template_type]") {
	EnvFixture fx;
	auto t = MakeTemplate(fx.factory, "T");
	auto list = TemplateListOf(fx.factory, t);
	auto function = MakeScalar(fx.conn, "tmpl_with", {t, list}, list);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&list);
	duckdb_v2_logical_type_destroy(&t);

	{
		QueryResult result;
		REQUIRE(Query(fx.conn, "SELECT tmpl_with(1::INTEGER, [2.5::DECIMAL(3,1)])", &result) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(TemplateColumnTypeText(result, 0) == "DECIMAL(11,1)[]");
	}
	REQUIRE(template_bound_types == std::vector<std::string> {"DECIMAL(11,1)", "DECIMAL(11,1)[]"});

	// an ARRAY reaches the LIST(T) parameter as a LIST
	{
		QueryResult result;
		REQUIRE(Query(fx.conn, "SELECT tmpl_with(1::SMALLINT, [1, 2]::INTEGER[2])", &result) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(TemplateColumnTypeText(result, 0) == "INTEGER[]");
	}
	REQUIRE(template_bound_types == std::vector<std::string> {"INTEGER", "INTEGER[]"});
	REQUIRE(RunSql(fx.conn, "SELECT tmpl_with(i, [i, 2]) FROM range(3) t(i)") == DUCKDB_V2_ERROR_NONE);

	// the occurrences have no common type
	DUCKDB_V2_ERROR rc = DUCKDB_V2_ERROR_NONE;
	auto text = TemplateBindErrorText(fx.conn, "SELECT tmpl_with([1]::INTEGER[], [1]::INTEGER[])", rc);
	REQUIRE(rc == DUCKDB_V2_ERROR_QUERY_BINDER);
	REQUIRE_THAT(text, Catch::Contains("Cannot deduce template type 'T', it was inferred to be:"));
	REQUIRE_THAT(text, Catch::Contains("- 'INTEGER[]', from first occurrence"));
	REQUIRE_THAT(text, Catch::Contains("- 'INTEGER', which is incompatible with the previously inferred type"));
}

} // namespace test_capi_v2
