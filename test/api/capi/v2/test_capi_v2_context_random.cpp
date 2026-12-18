#include "test_capi_v2.hpp"

#include <cstring>

// ---------------------------------------------------------------------------
// V2 context: the client's random engine, drawn from and seeded by scalar
// functions, and shared with random() and setseed().
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// Writes `value` into every row of the exec callback's result.
void RandomWriteAll(duckdb_v2_scalar_function_exec_info_handle info, int64_t value, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle out = nullptr;
	idx_t count = 0;
	void *raw = nullptr;
	if (duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int64_t *>(raw)[i] = value;
	}
}

// seed_draw() -> BIGINT: a seed drawn from the client's random engine, as a BIGINT with the same bits.
void SeedDrawExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                  duckdb_v2_error_info_handle *err) {
	uint64_t seed = 0;
	if (duckdb_v2_context_random_next_seed(context, &seed, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	int64_t value = 0;
	std::memcpy(&value, &seed, sizeof(value));
	RandomWriteAll(info, value, err);
}

// seed_set(BIGINT) -> BIGINT: seeds the client's random engine with the first row's argument, and returns 0.
void SeedSetExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                 duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle arg = nullptr;
	duckdb_v2_vector_view view {};
	if (duckdb_v2_scalar_function_exec_get_arg(info, 0, &arg, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_view(arg, &view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto seed = static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)];
	if (duckdb_v2_context_random_set_seed(context, static_cast<uint64_t>(seed), err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	RandomWriteAll(info, 0, err);
}

void RegisterRandomScalar(EnvFixture &fx, std::string_view name, duckdb_v2_scalar_function_exec_callback_fn exec,
                          bool with_argument) {
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_argument) {
		std::string_view param = "seed";
		REQUIRE(duckdb_v2_function_signature_add_parameter(sig, param.data(), param.size(), bigint, nullptr,
		                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, exec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
	                                               DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&bigint);
}

// Runs a query producing a single BIGINT cell.
int64_t RandomQueryI64(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	auto out = static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

} // namespace

TEST_CASE("V2 context: the client's random engine", "[capi_v2][context]") {
	EnvFixture fx;
	RegisterRandomScalar(fx, "seed_draw", SeedDrawExec, false);
	RegisterRandomScalar(fx, "seed_set", SeedSetExec, true);

	// Seeding makes the drawn seeds repeat.
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_set(42)") == 0);
	const auto first = RandomQueryI64(fx.conn, "SELECT seed_draw()");
	const auto second = RandomQueryI64(fx.conn, "SELECT seed_draw()");
	REQUIRE(first != second);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_set(42)") == 0);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_draw()") == first);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_draw()") == second);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_set(43)") == 0);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_draw()") != first);

	// The engine is the one random() and setseed() use.
	const auto random_sql = "SELECT (random() * 1000000000)::BIGINT";
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_set(7)") == 0);
	const auto random_value = RandomQueryI64(fx.conn, random_sql);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_set(7)") == 0);
	REQUIRE(RandomQueryI64(fx.conn, random_sql) == random_value);
	REQUIRE(RunSql(fx.conn, "SELECT setseed(0.25)") == DUCKDB_V2_ERROR_NONE);
	const auto after_setseed = RandomQueryI64(fx.conn, "SELECT seed_draw()");
	REQUIRE(RunSql(fx.conn, "SELECT setseed(0.25)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RandomQueryI64(fx.conn, "SELECT seed_draw()") == after_setseed);

	// Null arguments are refused.
	uint64_t seed = 0;
	REQUIRE(duckdb_v2_context_random_next_seed(nullptr, &seed, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_context_random_set_seed(nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
