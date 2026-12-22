#include "test_capi_v2.hpp"

#include "duckdb/common/vector/vector_writer.hpp"

#include <algorithm>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 bound expression tests: a scalar function creates the collation key of its argument while binding, keeps it in
// its bind data, creates an executor in its init callback and runs the key in its exec callback.
//
// Callbacks avoid Catch assertions, as a REQUIRE would throw through the C callback boundary. They latch what they
// observe into file-scope statics, which the test asserts on after the query.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

void DestroyKey(void *data) {
	auto key = static_cast<duckdb_v2_bound_expression_handle>(data);
	duckdb_v2_bound_expression_destroy(&key);
}

bool KeysEqual(void *a, void *b) {
	bool equal = false;
	auto rc = duckdb_v2_bound_expression_is_equal(static_cast<duckdb_v2_bound_expression_handle>(a),
	                                              static_cast<duckdb_v2_bound_expression_handle>(b), &equal, nullptr);
	return rc == DUCKDB_V2_ERROR_NONE && equal;
}

void DestroyExecutor(void *data) {
	auto executor = static_cast<duckdb_v2_bound_expression_executor_handle>(data);
	duckdb_v2_bound_expression_executor_destroy(&executor);
}

DUCKDB_V2_ERROR CreateArgKey(duckdb_v2_function_bind_info_handle info, duckdb_v2_bound_expression_handle *key,
                             duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle type = nullptr;
	auto rc = duckdb_v2_function_bind_get_arg_type(info, 0, &type, err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return rc;
	}
	rc = duckdb_v2_function_bind_create_collation_key(info, type, key, err);
	duckdb_v2_logical_type_destroy(&type);
	return rc;
}

// The return type of the call is the type of the key.
void KeyResolveTypes(duckdb_v2_function_bind_info_handle info,
                     duckdb_v2_scalar_function_resolve_types_info_handle result, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	duckdb_v2_bound_expression_handle key = nullptr;
	if (CreateArgKey(info, &key, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_logical_type_handle key_type = nullptr;
	if (duckdb_v2_bound_expression_get_return_type(key, &key_type, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_scalar_function_resolve_types_set_return_type(result, key_type, err);
	}
	duckdb_v2_logical_type_destroy(&key_type);
	duckdb_v2_bound_expression_destroy(&key);
}

void KeyBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
             duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_bound_expression_handle key = nullptr;
	if (CreateArgKey(info, &key, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque bind_data = {key, DestroyKey, KeysEqual};
	duckdb_v2_scalar_function_bind_set_bind_data(result, &bind_data, err);
}

void KeyInit(duckdb_v2_scalar_function_init_info_handle info, duckdb_v2_context_handle context,
             duckdb_v2_error_info_handle *err) {
	void *key = nullptr;
	if (duckdb_v2_scalar_function_init_get_bind_data(info, &key, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_bound_expression_executor_handle executor = nullptr;
	if (duckdb_v2_bound_expression_executor_create(static_cast<duckdb_v2_bound_expression_handle>(key), context,
	                                               &executor, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque init_data = {executor, DestroyExecutor, nullptr};
	duckdb_v2_scalar_function_init_set_init_data(info, &init_data, err);
}

void KeyExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
             duckdb_v2_error_info_handle *err) {
	void *executor = nullptr;
	duckdb_v2_vector_handle input = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_init_data(info, &executor, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &input, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_bound_expression_executor_execute(static_cast<duckdb_v2_bound_expression_executor_handle>(executor),
	                                            input, 0, count, result, err);
}

// Registers `name(x ANY) -> ANY`, returning the collation key of x.
void RegisterKeyFunction(EnvFixture &fx, std::string_view name) {
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, any, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_resolve_types_callback(function, KeyResolveTypes, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, KeyBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_init_callback(function, KeyInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, KeyExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&any);
}

// Renders the first cell of a query as text.
std::string BxQueryCell(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_vector_get_value(vec, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto out = Render(value);
	duckdb_v2_value_destroy(&value);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

//----------------------------------------------------------------------------------------------------------------------
// The probe: runs the edge cases of the API on vectors it builds itself
//----------------------------------------------------------------------------------------------------------------------

struct ProbeState {
	bool ran = false;
	//! The first call that failed unexpectedly
	std::string failure;

	DUCKDB_V2_ERROR any_key_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wildcard_key_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_info_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_context_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_executor_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wrong_input_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wrong_result_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR past_end_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR offset_past_end_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR too_large_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR zero_rc = DUCKDB_V2_ERROR_API;
	idx_t zero_size_before = 0;
	idx_t zero_size_after = 0;
	idx_t failed_size_before = 0;
	idx_t failed_size_after = 0;

	bool copy_equal = false;
	bool varchar_integer_equal = true;
	std::string key_type;
	std::string integer_key_type;

	std::vector<std::string> window;
	idx_t window_size = 0;
	std::vector<std::string> constant;
	idx_t constant_size = 0;
	std::vector<std::string> dictionary;
	idx_t dictionary_size = 0;
	std::vector<std::string> after_destroy;

	//! Copies of the key of each bound call, owned
	std::vector<duckdb_v2_bound_expression_handle> keys;

	void Reset() {
		for (auto &key : keys) {
			duckdb_v2_bound_expression_destroy(&key);
		}
		*this = ProbeState();
	}
};

ProbeState probe;

void ProbeFail(const std::string &what) {
	if (probe.failure.empty()) {
		probe.failure = what;
	}
}

bool ProbeCheck(DUCKDB_V2_ERROR rc, const char *what) {
	if (rc != DUCKDB_V2_ERROR_NONE) {
		ProbeFail(what);
		return false;
	}
	return true;
}

std::string BxTypeText(duckdb_v2_logical_type_handle type) {
	std::string out;
	idx_t len = 0;
	if (duckdb_v2_logical_type_to_text(type, nullptr, 0, &len, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	out.resize(len + 1);
	if (duckdb_v2_logical_type_to_text(type, &out[0], out.size(), &len, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	out.resize(len);
	return out;
}

std::string BxKeyTypeText(duckdb_v2_bound_expression_handle key) {
	duckdb_v2_logical_type_handle type = nullptr;
	if (!ProbeCheck(duckdb_v2_bound_expression_get_return_type(key, &type, nullptr), "get_return_type")) {
		return std::string();
	}
	auto out = BxTypeText(type);
	duckdb_v2_logical_type_destroy(&type);
	return out;
}

// Reads `count` rows of a vector as text, NULL as "NULL".
std::vector<std::string> BxReadRows(duckdb_v2_vector_handle vec, idx_t count) {
	std::vector<std::string> rows;
	for (idx_t i = 0; i < count; i++) {
		duckdb_v2_value_handle value = nullptr;
		if (!ProbeCheck(duckdb_v2_vector_get_value(vec, i, &value, nullptr), "vector_get_value")) {
			return rows;
		}
		std::string text;
		idx_t len = 0;
		if (ProbeCheck(duckdb_v2_value_to_string(value, nullptr, 0, &len, nullptr), "value_to_string")) {
			text.resize(len + 1);
			ProbeCheck(duckdb_v2_value_to_string(value, &text[0], text.size(), &len, nullptr), "value_to_string");
			text.resize(len);
		}
		duckdb_v2_value_destroy(&value);
		rows.push_back(text);
	}
	return rows;
}

idx_t BxSizeOf(duckdb_v2_vector_handle vec) {
	idx_t size = 0;
	ProbeCheck(duckdb_v2_vector_get_size(vec, &size, nullptr), "vector_get_size");
	return size;
}

auto BxHandle(duckdb::Vector &vec) -> duckdb_v2_vector_handle {
	return reinterpret_cast<duckdb_v2_vector_handle>(&vec);
}

void ProbeBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
               duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	if (!ProbeCheck(duckdb_v2_context_get_factory(context, &factory, nullptr), "context_get_factory")) {
		return;
	}
	duckdb_v2_bound_expression_handle key = nullptr;
	if (CreateArgKey(info, &key, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	probe.key_type = BxKeyTypeText(key);

	duckdb_v2_bound_expression_handle copy = nullptr;
	if (ProbeCheck(duckdb_v2_bound_expression_copy(key, &copy, nullptr), "bound_expression_copy")) {
		probe.copy_equal = KeysEqual(key, copy);
		probe.keys.push_back(copy);
	}

	duckdb_v2_logical_type_handle integer = nullptr;
	duckdb_v2_logical_type_handle any = nullptr;
	duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, nullptr, nullptr, nullptr, 0,
	                                      &integer, nullptr);
	duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY, nullptr, nullptr, nullptr, 0, &any,
	                                      nullptr);
	duckdb_v2_bound_expression_handle integer_key = nullptr;
	if (ProbeCheck(duckdb_v2_function_bind_create_collation_key(info, integer, &integer_key, nullptr),
	               "integer collation key")) {
		probe.integer_key_type = BxKeyTypeText(integer_key);
		probe.varchar_integer_equal = KeysEqual(key, integer_key);
	}
	duckdb_v2_bound_expression_destroy(&integer_key);

	duckdb_v2_bound_expression_handle any_key = nullptr;
	duckdb_v2_error_info_handle any_err = nullptr;
	probe.any_key_rc = duckdb_v2_function_bind_create_collation_key(info, any, &any_key, &any_err);
	if (any_key) {
		ProbeFail("an ANY key was returned");
		duckdb_v2_bound_expression_destroy(&any_key);
	}
	duckdb_v2_error_info_destroy(&any_err);
	duckdb_v2_logical_type_handle wildcard = nullptr;
	duckdb_v2_factory_create_wildcard_type(factory, DUCKDB_V2_LOGICAL_TYPE_ID_DECIMAL, &wildcard, nullptr);
	duckdb_v2_bound_expression_handle wildcard_key = nullptr;
	probe.wildcard_key_rc = duckdb_v2_function_bind_create_collation_key(info, wildcard, &wildcard_key, nullptr);
	duckdb_v2_bound_expression_destroy(&wildcard_key);
	duckdb_v2_logical_type_destroy(&wildcard);
	duckdb_v2_bound_expression_handle null_key = nullptr;
	probe.null_info_rc = duckdb_v2_function_bind_create_collation_key(nullptr, integer, &null_key, nullptr);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&any);

	duckdb_v2_opaque bind_data = {key, DestroyKey, KeysEqual};
	duckdb_v2_scalar_function_bind_set_bind_data(result, &bind_data, err);
}

void ProbeEdgeCases(duckdb_v2_bound_expression_handle key, duckdb_v2_bound_expression_executor_handle executor,
                    duckdb_v2_context_handle context) {
	duckdb_v2_bound_expression_executor_handle no_executor = nullptr;
	probe.null_context_rc = duckdb_v2_bound_expression_executor_create(key, nullptr, &no_executor, nullptr);
	if (no_executor) {
		ProbeFail("an executor without a context was returned");
		duckdb_v2_bound_expression_executor_destroy(&no_executor);
	}

	duckdb::Vector input(duckdb::Value("AbC"), duckdb::count_t(4));
	duckdb::Vector result(duckdb::LogicalType::VARCHAR);
	probe.failed_size_before = BxSizeOf(BxHandle(result));
	probe.null_executor_rc =
	    duckdb_v2_bound_expression_executor_execute(nullptr, BxHandle(input), 0, 1, BxHandle(result), nullptr);

	duckdb::Vector integer_input(duckdb::Value::INTEGER(1), duckdb::count_t(4));
	probe.wrong_input_rc =
	    duckdb_v2_bound_expression_executor_execute(executor, BxHandle(integer_input), 0, 1, BxHandle(result), nullptr);
	duckdb::Vector integer_result(duckdb::LogicalType::INTEGER);
	probe.wrong_result_rc =
	    duckdb_v2_bound_expression_executor_execute(executor, BxHandle(input), 0, 1, BxHandle(integer_result), nullptr);
	probe.past_end_rc =
	    duckdb_v2_bound_expression_executor_execute(executor, BxHandle(input), 2, 3, BxHandle(result), nullptr);
	probe.offset_past_end_rc =
	    duckdb_v2_bound_expression_executor_execute(executor, BxHandle(input), 5, 0, BxHandle(result), nullptr);

	duckdb::Vector large(duckdb::Value("AbC"), duckdb::count_t(STANDARD_VECTOR_SIZE + 1));
	probe.too_large_rc = duckdb_v2_bound_expression_executor_execute(executor, BxHandle(large), 0,
	                                                                 STANDARD_VECTOR_SIZE + 1, BxHandle(result), nullptr);
	probe.failed_size_after = BxSizeOf(BxHandle(result));

	// a window of 0 rows leaves the result as it was
	if (!ProbeCheck(duckdb_v2_bound_expression_executor_execute(executor, BxHandle(input), 0, 2, BxHandle(result), nullptr),
	                "execute before the empty window")) {
		return;
	}
	probe.zero_size_before = BxSizeOf(BxHandle(result));
	probe.zero_rc = duckdb_v2_bound_expression_executor_execute(executor, BxHandle(input), 4, 0, BxHandle(result), nullptr);
	probe.zero_size_after = BxSizeOf(BxHandle(result));

	// the result stays valid after its executor is gone
	duckdb_v2_bound_expression_executor_handle second = nullptr;
	if (!ProbeCheck(duckdb_v2_bound_expression_executor_create(key, context, &second, nullptr), "executor_create")) {
		return;
	}
	duckdb::Vector kept(duckdb::LogicalType::VARCHAR);
	auto rc = duckdb_v2_bound_expression_executor_execute(second, BxHandle(input), 1, 2, BxHandle(kept), nullptr);
	duckdb_v2_bound_expression_executor_destroy(&second);
	if (second) {
		ProbeFail("executor_destroy left the slot set");
	}
	if (ProbeCheck(rc, "execute with the second executor")) {
		probe.after_destroy = BxReadRows(BxHandle(kept), BxSizeOf(BxHandle(kept)));
	}
}

// A window across the first boundary of a standard vector, as long as the vector size allows.
idx_t WindowCount() {
	return std::min<idx_t>(4, STANDARD_VECTOR_SIZE);
}
idx_t WindowStart() {
	return STANDARD_VECTOR_SIZE - WindowCount() / 2;
}

std::vector<std::string> ExpectedWindow(const std::string &prefix) {
	std::vector<std::string> rows;
	for (idx_t i = 0; i < WindowCount(); i++) {
		rows.push_back(prefix + std::to_string(WindowStart() + i));
	}
	return rows;
}

void ProbeWindows(duckdb_v2_bound_expression_executor_handle executor) {
	// a window across the vector-size boundary of a vector larger than a standard vector
	const idx_t big_count = 5000;
	duckdb::Vector big(duckdb::LogicalType::VARCHAR, big_count);
	{
		auto writer = duckdb::FlatVector::Writer<duckdb::string_t>(big, big_count);
		for (idx_t i = 0; i < big_count; i++) {
			auto text = "Row" + std::to_string(i);
			writer.WriteValue(duckdb::string_t(text));
		}
	}
	duckdb::Vector window(duckdb::LogicalType::VARCHAR);
	if (ProbeCheck(duckdb_v2_bound_expression_executor_execute(executor, BxHandle(big), WindowStart(), WindowCount(),
	                                                           BxHandle(window), nullptr),
	               "execute on the large vector")) {
		probe.window_size = BxSizeOf(BxHandle(window));
		probe.window = BxReadRows(BxHandle(window), probe.window_size);
	}

	// an offset into a CONSTANT vector
	duckdb::Vector constant(duckdb::Value("MiXeD"), duckdb::count_t(10));
	duckdb::Vector constant_result(duckdb::LogicalType::VARCHAR);
	if (ProbeCheck(duckdb_v2_bound_expression_executor_execute(executor, BxHandle(constant), 3, WindowCount(),
	                                                           BxHandle(constant_result), nullptr),
	               "execute on the constant vector")) {
		probe.constant_size = BxSizeOf(BxHandle(constant_result));
		probe.constant = BxReadRows(BxHandle(constant_result), probe.constant_size);
	}

	// an offset into a DICTIONARY vector, with a NULL in the dictionary
	duckdb::Vector flat(duckdb::LogicalType::VARCHAR, 3);
	{
		auto writer = duckdb::FlatVector::Writer<duckdb::string_t>(flat, 3);
		writer.WriteValue(duckdb::string_t("Xa"));
		writer.WriteNull();
		writer.WriteValue(duckdb::string_t("Zc"));
	}
	duckdb::SelectionVector sel(5);
	sel.set_index(0, 2);
	sel.set_index(1, 0);
	sel.set_index(2, 1);
	sel.set_index(3, 2);
	sel.set_index(4, 0);
	duckdb::Vector dictionary(flat, sel, 5);
	duckdb::Vector dictionary_result(duckdb::LogicalType::VARCHAR);
	if (ProbeCheck(duckdb_v2_bound_expression_executor_execute(executor, BxHandle(dictionary), 1,
	                                                           std::min<idx_t>(3, STANDARD_VECTOR_SIZE),
	                                                           BxHandle(dictionary_result), nullptr),
	               "execute on the dictionary vector")) {
		probe.dictionary_size = BxSizeOf(BxHandle(dictionary_result));
		probe.dictionary = BxReadRows(BxHandle(dictionary_result), probe.dictionary_size);
	}
}

void ProbeExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
               duckdb_v2_error_info_handle *err) {
	void *key = nullptr;
	void *executor = nullptr;
	duckdb_v2_vector_handle input = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_bind_data(info, &key, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_init_data(info, &executor, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &input, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto key_handle = static_cast<duckdb_v2_bound_expression_handle>(key);
	auto executor_handle = static_cast<duckdb_v2_bound_expression_executor_handle>(executor);
	if (!probe.ran) {
		probe.ran = true;
		ProbeEdgeCases(key_handle, executor_handle, context);
		ProbeWindows(executor_handle);
	}
	duckdb_v2_bound_expression_executor_execute(executor_handle, input, 0, count, result, err);
}

void RegisterProbe(EnvFixture &fx) {
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, "bx_probe", 8, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, varchar, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, varchar, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, ProbeBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_init_callback(function, KeyInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, ProbeExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&varchar);
}

} // namespace

// ===========================================================================
// The key through SQL
// ===========================================================================

TEST_CASE("V2 bound expression: the collation key of a function argument", "[capi_v2][bound_expression]") {
	EnvFixture fx;
	RegisterKeyFunction(fx, "bx_key");

	SECTION("without a collation the key is the input") {
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key('AbC')") == "AbC");
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key(42)") == "42");
		REQUIRE(BxQueryCell(fx.conn, "SELECT typeof(bx_key(42))") == "INTEGER");
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key(NULL::VARCHAR)") == "NULL");
	}
	SECTION("the default collation") {
		REQUIRE(RunSql(fx.conn, "SET default_collation = 'nocase'") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key('AbC')") == "abc");
		REQUIRE(BxQueryCell(fx.conn, "SELECT typeof(bx_key('AbC'))") == "VARCHAR");
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key(42)") == "42");
		// nested types collate their fields and elements
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key({'a': 'XyZ'})") == "{'a': xyz}");
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key(['AbC', NULL, 'D'])") == "[abc, NULL, d]");
	}
	SECTION("the key runs on every row of a column") {
		REQUIRE(RunSql(fx.conn, "SET default_collation = 'nocase'") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "CREATE TABLE t AS SELECT 'Row' || i AS s FROM range(5000) r(i)") ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(BxQueryCell(fx.conn, "SELECT count(*) FROM t WHERE bx_key(s)::BLOB <> lower(s)::BLOB") == "0");
		REQUIRE(BxQueryCell(fx.conn, "SELECT count(*) FROM t WHERE bx_key(s)::BLOB = s::BLOB") == "0");
	}
	SECTION("an interval key is normalized") {
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key(INTERVAL '40 days')::VARCHAR = "
		                           "normalized_interval(INTERVAL '40 days')::VARCHAR") == "true");
		REQUIRE(BxQueryCell(fx.conn, "SELECT bx_key(INTERVAL '40 days')::VARCHAR") != "40 days");
	}
}

// ===========================================================================
// The API's edge cases, on vectors the probe builds
// ===========================================================================

TEST_CASE("V2 bound expression: executor windows and edge cases", "[capi_v2][bound_expression]") {
	EnvFixture fx;
	RegisterProbe(fx);
	probe.Reset();
	REQUIRE(RunSql(fx.conn, "SET default_collation = 'nocase'") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(BxQueryCell(fx.conn, "SELECT bx_probe('HeLLo')") == "hello");
	REQUIRE(probe.ran);
	INFO(probe.failure);
	REQUIRE(probe.failure.empty());

	// keys
	REQUIRE(probe.key_type == "VARCHAR");
	REQUIRE(probe.integer_key_type == "INTEGER");
	REQUIRE(probe.copy_equal);
	REQUIRE_FALSE(probe.varchar_integer_equal);
	REQUIRE(probe.any_key_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.wildcard_key_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.null_info_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// rejected calls
	REQUIRE(probe.null_context_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.null_executor_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.wrong_input_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.wrong_result_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.past_end_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.offset_past_end_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.too_large_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(probe.failed_size_after == probe.failed_size_before);

	// an empty window changes nothing
	REQUIRE(probe.zero_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(probe.zero_size_before == 2);
	REQUIRE(probe.zero_size_after == 2);

	// windows
	REQUIRE(probe.window_size == WindowCount());
	REQUIRE(probe.window == ExpectedWindow("row"));
	REQUIRE(probe.constant_size == WindowCount());
	REQUIRE(probe.constant == std::vector<std::string>(WindowCount(), "mixed"));
	std::vector<std::string> dictionary {"xa", "NULL", "zc"};
	dictionary.resize(std::min<idx_t>(3, STANDARD_VECTOR_SIZE));
	REQUIRE(probe.dictionary_size == dictionary.size());
	REQUIRE(probe.dictionary == dictionary);
	REQUIRE(probe.after_destroy == std::vector<std::string> {"abc", "abc"});

	// the key of a call is created under the settings of the client binding it
	REQUIRE(RunSql(fx.conn, "RESET default_collation") == DUCKDB_V2_ERROR_NONE);
	probe.ran = false;
	REQUIRE(BxQueryCell(fx.conn, "SELECT bx_probe('HeLLo')") == "HeLLo");
	REQUIRE(probe.keys.size() >= 2);
	REQUIRE_FALSE(KeysEqual(probe.keys.front(), probe.keys.back()));
	REQUIRE(probe.window == ExpectedWindow("Row"));
	probe.Reset();
}

} // namespace test_capi_v2
