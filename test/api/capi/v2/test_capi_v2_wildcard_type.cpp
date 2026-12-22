#include "test_capi_v2.hpp"

#include <string>

// ---------------------------------------------------------------------------
// V2 wildcard types: a DECIMAL, STRUCT, TUPLE or UNION without parameters, accepted as a function parameter type that
// resolves to the argument's type, and as a return type that the function resolves. Everything else rejects them.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

duckdb_v2_logical_type_handle MakeWildcard(duckdb_v2_factory_handle factory, DUCKDB_V2_LOGICAL_TYPE_ID id) {
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_factory_create_wildcard_type(factory, id, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(type != nullptr);
	return type;
}

// The type of a result column, rendered as SQL text
std::string ColumnTypeText(duckdb_v2_result_handle result, idx_t index) {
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

// Observations of the resolve types callback, asserted after the query
struct WildcardProbe {
	std::string arg_type;
	idx_t arg_param_count = 0;
	DUCKDB_V2_ERROR set_wildcard_return_rc = DUCKDB_V2_ERROR_NONE;
};
WildcardProbe wildcard_probe;

// Latches the argument type and returns DECIMAL(width, 0) of a DECIMAL argument: a rounding-like result type
void DecimalResolveTypes(duckdb_v2_function_bind_info_handle info,
                         duckdb_v2_scalar_function_resolve_types_info_handle out, duckdb_v2_context_handle context,
                         duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle arg_type = nullptr;
	if (duckdb_v2_function_bind_get_arg_type(info, 0, &arg_type, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	wildcard_probe.arg_type = Render(arg_type);
	duckdb_v2_logical_type_get_param_count(arg_type, &wildcard_probe.arg_param_count, nullptr);
	duckdb_v2_value_handle width = nullptr;
	const char *param_name = nullptr;
	idx_t param_name_length = 0;
	duckdb_v2_logical_type_get_param(arg_type, 0, &param_name, &param_name_length, &width, nullptr);
	duckdb_v2_logical_type_destroy(&arg_type);

	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	// the return type cannot stay a wildcard
	duckdb_v2_logical_type_handle wildcard = nullptr;
	duckdb_v2_factory_create_wildcard_type(factory, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL, &wildcard, nullptr);
	wildcard_probe.set_wildcard_return_rc =
	    duckdb_v2_scalar_function_resolve_types_set_return_type(out, wildcard, nullptr);
	duckdb_v2_logical_type_destroy(&wildcard);

	duckdb_v2_value_handle zero = nullptr;
	duckdb_v2_value_create_uint(factory, 0, &zero, nullptr);
	duckdb_v2_value_handle params[] = {width, zero};
	duckdb_v2_logical_type_handle result_type = nullptr;
	duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL, nullptr, nullptr, params, 2,
	                                      &result_type, err);
	duckdb_v2_value_destroy(&width);
	duckdb_v2_value_destroy(&zero);
	if (result_type) {
		duckdb_v2_scalar_function_resolve_types_set_return_type(out, result_type, err);
		duckdb_v2_logical_type_destroy(&result_type);
	}
}

// Latches the argument type, and leaves the return type as declared
void LatchResolveTypes(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_resolve_types_info_handle,
                       duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle arg_type = nullptr;
	if (duckdb_v2_function_bind_get_arg_type(info, 0, &arg_type, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	wildcard_probe.arg_type = Render(arg_type);
	duckdb_v2_logical_type_get_param_count(arg_type, &wildcard_probe.arg_param_count, nullptr);
	duckdb_v2_logical_type_destroy(&arg_type);
}

// Writes NULL rows: the tests read the result types, not the values
void NullExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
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

duckdb_v2_scalar_function_handle MakeWildcardScalar(duckdb_v2_connection_handle conn, std::string_view name,
                                                    duckdb_v2_logical_type_handle parameter,
                                                    duckdb_v2_logical_type_handle return_type,
                                                    duckdb_v2_scalar_function_resolve_types_callback_fn resolve) {
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, parameter, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, return_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (resolve) {
		REQUIRE(duckdb_v2_scalar_function_set_resolve_types_callback(function, resolve, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, NullExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	return function;
}

} // namespace

TEST_CASE("V2 wildcard type: construction and inspection", "[capi_v2][wildcard_type]") {
	EnvFixture fx;
	struct Kind {
		DUCKDB_V2_LOGICAL_TYPE_ID id;
		const char *text;
	};
	for (auto kind :
	     {Kind {DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL, "DECIMAL"}, Kind {DUCKDB_V2_LOGICAL_TYPE_ID_STRUCT, "STRUCT"},
	      Kind {DUCKDB_V2_LOGICAL_TYPE_ID_TUPLE, "TUPLE"}, Kind {DUCKDB_V2_LOGICAL_TYPE_ID_UNION, "UNION"}}) {
		auto wildcard = MakeWildcard(fx.factory, kind.id);
		DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
		REQUIRE(duckdb_v2_logical_type_get_id(wildcard, &id, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(id == kind.id);
		REQUIRE(Render(wildcard) == kind.text);
		// a wildcard has no parameters
		idx_t count = 42;
		REQUIRE(duckdb_v2_logical_type_get_param_count(wildcard, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(count == 0);
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_value_handle value = nullptr;
		REQUIRE(duckdb_v2_logical_type_get_param(wildcard, 0, &name, &name_length, &value, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(value == nullptr);
		duckdb_v2_logical_type_destroy(&wildcard);
	}

	// only the kinds that the binder resolves have a wildcard
	for (auto id : {DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, DUCKDB_V2_LOGICAL_TYPE_ID_LIST, DUCKDB_V2_LOGICAL_TYPE_ID_ARRAY,
	                DUCKDB_V2_LOGICAL_TYPE_ID_MAP, DUCKDB_V2_LOGICAL_TYPE_ID_ENUM, DUCKDB_V2_LOGICAL_TYPE_ID_VARIANT,
	                DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_INVALID}) {
		duckdb_v2_logical_type_handle type = nullptr;
		REQUIRE(duckdb_v2_factory_create_wildcard_type(fx.factory, id, &type, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(type == nullptr);
	}
	// create_type_from_id still requires the parameters of a DECIMAL
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_from_id(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL, nullptr, nullptr,
	                                              nullptr, 0, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_factory_create_wildcard_type(nullptr, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL, &type, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 wildcard type: rejected wherever data or a concrete type is made", "[capi_v2][wildcard_type]") {
	EnvFixture fx;
	auto wildcard = MakeWildcard(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL);
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_value_create_null(fx.factory, wildcard, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_value_create_type(fx.factory, wildcard, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_value_create_list(fx.factory, wildcard, nullptr, 0, &value, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	auto one = MakeInt32Value(fx.factory, 1);
	REQUIRE(duckdb_v2_value_cast(fx.factory, one, wildcard, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(value == nullptr);

	duckdb_v2_data_chunk_handle chunk = nullptr;
	REQUIRE(duckdb_v2_data_chunk_create(fx.factory, &wildcard, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(chunk == nullptr);

	duckdb_v2_stats_handle stats = nullptr;
	REQUIRE(duckdb_v2_stats_create(fx.factory, wildcard, &stats, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	int64_t cost = 0;
	REQUIRE(duckdb_v2_cast_get_implicit_cast_cost(fx.factory, integer, wildcard, &cost, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	duckdb_v2_logical_type_handle derived = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_with_alias(fx.factory, wildcard, "money", 5, &derived, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_logical_type_handle pair[] = {integer, wildcard};
	REQUIRE(duckdb_v2_factory_create_common_type(fx.factory, pair, 2, &derived, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(derived == nullptr);

	// a wildcard parameter has no default value
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, wildcard, one,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_scalar_function_destroy(&function);

	// a wildcard return type needs a resolve types callback
	function = MakeWildcardScalar(fx.conn, "wildcard_unresolved", wildcard, wildcard, nullptr);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_scalar_function_destroy(&function);

	duckdb_v2_value_destroy(&one);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&wildcard);
}

TEST_CASE("V2 wildcard type: a DECIMAL parameter resolves to its argument", "[capi_v2][wildcard_type]") {
	EnvFixture fx;
	auto wildcard = MakeWildcard(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL);
	auto function = MakeWildcardScalar(fx.conn, "wildcard_round", wildcard, wildcard, DecimalResolveTypes);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&wildcard);

	// a DECIMAL argument keeps its type, and the function resolves its return type from it
	wildcard_probe = {};
	{
		QueryResult result;
		REQUIRE(Query(fx.conn, "SELECT wildcard_round(1.25)", &result) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(ColumnTypeText(result, 0) == "DECIMAL(3,0)");
	}
	REQUIRE(wildcard_probe.arg_type == "DECIMAL(3,2)");
	REQUIRE(wildcard_probe.arg_param_count == 2);
	REQUIRE(wildcard_probe.set_wildcard_return_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// an integer column reaches the DECIMAL by an implicit cast, as the DECIMAL that holds its values
	wildcard_probe = {};
	{
		QueryResult result;
		REQUIRE(Query(fx.conn, "SELECT wildcard_round(i) FROM (VALUES (7::SMALLINT)) t(i)", &result) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(ColumnTypeText(result, 0) == "DECIMAL(5,0)");
	}
	REQUIRE(wildcard_probe.arg_type == "DECIMAL(5,0)");

	// a string is not a DECIMAL, unlike for an ANY parameter
	REQUIRE(RunSql(fx.conn, "SELECT wildcard_round('1.25'::VARCHAR)") == DUCKDB_V2_ERROR_QUERY_BINDER);
	// an untyped NULL folds the call to NULL before the types are resolved, as for every function
	REQUIRE(RunSql(fx.conn, "SELECT wildcard_round(NULL)") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 wildcard type: STRUCT and UNION parameters, and a return type left unresolved",
          "[capi_v2][wildcard_type]") {
	EnvFixture fx;
	auto struct_wildcard = MakeWildcard(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_STRUCT);
	auto union_wildcard = MakeWildcard(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_UNION);
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	auto function = MakeWildcardScalar(fx.conn, "wildcard_struct", struct_wildcard, integer, LatchResolveTypes);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	function = MakeWildcardScalar(fx.conn, "wildcard_union", union_wildcard, integer, LatchResolveTypes);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	// returns a wildcard, but its resolve types callback leaves it
	function = MakeWildcardScalar(fx.conn, "wildcard_forgotten", struct_wildcard, struct_wildcard, LatchResolveTypes);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);

	wildcard_probe = {};
	REQUIRE(RunSql(fx.conn, "SELECT wildcard_struct({'a': 1, 'b': 'x'})") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(wildcard_probe.arg_type == "STRUCT(a INTEGER, b VARCHAR)");
	REQUIRE(wildcard_probe.arg_param_count == 2);

	wildcard_probe = {};
	REQUIRE(RunSql(fx.conn, "SELECT wildcard_union(union_value(k := 1))") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(wildcard_probe.arg_type == "UNION(k INTEGER)");

	REQUIRE(RunSql(fx.conn, "SELECT wildcard_struct(42)") == DUCKDB_V2_ERROR_QUERY_BINDER);
	REQUIRE(RunSql(fx.conn, "SELECT wildcard_forgotten({'a': 1})") != DUCKDB_V2_ERROR_NONE);

	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&union_wildcard);
	duckdb_v2_logical_type_destroy(&struct_wildcard);
}

} // namespace test_capi_v2
