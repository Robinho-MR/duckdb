#include "test_capi_v2.hpp"

#include <string>

// ---------------------------------------------------------------------------
// The fallibility of a call site, set at bind time (scalar and aggregate) and from statistics (aggregate).
//
// The rewrite of GROUP BY k ORDER BY k LIMIT n into a top-key filter below the aggregate is only done when no
// aggregate function and no expression above the aggregate can throw, so the plan shows the fallibility of a call.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// Whether the physical plan of `sql` (an EXPLAIN statement) mentions `needle`.
bool FallExplainContains(duckdb_v2_connection_handle conn, std::string_view sql, std::string_view needle) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	bool found = false;
	while (auto chunk = StepChunk(result)) {
		idx_t rows = 0;
		duckdb_v2_data_chunk_get_size(chunk, &rows, nullptr);
		duckdb_v2_vector_handle vec = nullptr;
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 1, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_vector_view view {};
		REQUIRE(duckdb_v2_vector_get_view(vec, &view, nullptr) == DUCKDB_V2_ERROR_NONE);
		for (idx_t row = 0; row < rows; row++) {
			auto bytes = static_cast<const duckdb_v2_bytes *>(view.data)[SelAt(view.sel, row)];
			if (std::string(Convert(bytes)).find(needle) != std::string::npos) {
				found = true;
			}
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return found;
}

// The first cell of the result of `sql`, read as an integer of type T.
template <class T>
T FallQueryFirst(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vector_view view {};
	REQUIRE(duckdb_v2_vector_get_view(vec, &view, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto out = static_cast<const T *>(view.data)[SelAt(view.sel, 0)];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

void FallCreateTable(EnvFixture &fx) {
	// 1,000 groups of 5 rows: a LIMIT of 3 is a small part of the groups
	ExecSQL(fx.conn, "CREATE TABLE fall_t AS SELECT ((i * 37) % 1000)::INTEGER AS k, i::INTEGER AS v FROM range(5000) "
	                 "r(i)");
}

constexpr const char *TOP_KEY_FILTER = "Top Key Filter";

// ---------------------------------------------------------------------------
// c_fall_scalar(x INTEGER, mode VARCHAR) -> INTEGER returns x. Registered fallible; a constant mode 'safe' declares
// the call infallible, 'unsafe' declares it fallible again.
// ---------------------------------------------------------------------------

DUCKDB_V2_ERROR fall_scalar_rc = DUCKDB_V2_ERROR_API;
DUCKDB_V2_ERROR fall_scalar_wrong_key_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR fall_scalar_wrong_value_rc = DUCKDB_V2_ERROR_NONE;

void FallScalarBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
                    duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_value_handle mode = nullptr;
	if (duckdb_v2_function_bind_get_arg_value(info, 1, &mode, nullptr) != DUCKDB_V2_ERROR_NONE) {
		// not a constant: the registered fallibility applies
		return;
	}
	const char *str = nullptr;
	idx_t str_length = 0;
	std::string text;
	if (duckdb_v2_value_get_varchar(mode, &str, &str_length, nullptr) == DUCKDB_V2_ERROR_NONE) {
		text.assign(str, str_length);
	}
	duckdb_v2_value_destroy(&mode);
	if (text == "safe") {
		fall_scalar_rc = duckdb_v2_scalar_function_bind_set_property(
		    result, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE, err);
	} else if (text == "unsafe") {
		fall_scalar_rc = duckdb_v2_scalar_function_bind_set_property(
		    result, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_FALLIBLE, err);
	}
	// keys other than stability and fallibility, and values of another key, are refused
	fall_scalar_wrong_key_rc = duckdb_v2_scalar_function_bind_set_property(
	    result, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_DEFAULT, nullptr);
	fall_scalar_wrong_value_rc = duckdb_v2_scalar_function_bind_set_property(
	    result, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE, nullptr);
}

void FallScalarExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle in = nullptr;
	duckdb_v2_vector_handle out = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_arg(info, 0, &in, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view view {};
	void *raw = nullptr;
	if (duckdb_v2_vector_get_view(in, &view, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int32_t *>(raw)[i] = static_cast<const int32_t *>(view.data)[SelAt(view.sel, i)];
	}
}

void RegisterFallScalar(EnvFixture &fx) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "c_fall_scalar";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, integer, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "mode", 4, varchar, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, FallScalarBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, FallScalarExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&varchar);
}

// ---------------------------------------------------------------------------
// c_fall_sum_<mode>(x INTEGER) -> BIGINT: an int64 sum, registered fallible. The mode, the user data, says where
// the call site declares its fallibility.
// ---------------------------------------------------------------------------

enum class FallMode { REGISTERED, BIND_INFALLIBLE, STATS_INFALLIBLE, STATS_OVERRIDES_BIND };

FallMode fall_modes[] = {FallMode::REGISTERED, FallMode::BIND_INFALLIBLE, FallMode::STATS_INFALLIBLE,
                         FallMode::STATS_OVERRIDES_BIND};

DUCKDB_V2_ERROR fall_bind_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR fall_bind_wrong_key_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR fall_stats_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR fall_stats_wrong_key_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR fall_stats_wrong_value_rc = DUCKDB_V2_ERROR_NONE;

void FallSumBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle result,
                 duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	void *data = nullptr;
	if (duckdb_v2_function_bind_get_user_data(info, &data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto mode = *static_cast<const FallMode *>(data);
	if (mode == FallMode::BIND_INFALLIBLE || mode == FallMode::STATS_OVERRIDES_BIND) {
		fall_bind_rc = duckdb_v2_aggregate_function_bind_set_property(
		    result, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE, err);
	}
	// only the fallibility of an aggregate call site can be set
	fall_bind_wrong_key_rc = duckdb_v2_aggregate_function_bind_set_property(
	    result, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT, nullptr);
}

void FallSumStats(duckdb_v2_aggregate_function_stats_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	void *data = nullptr;
	if (duckdb_v2_aggregate_function_stats_get_user_data(info, &data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto mode = *static_cast<const FallMode *>(data);
	if (mode == FallMode::STATS_INFALLIBLE) {
		fall_stats_rc = duckdb_v2_aggregate_function_stats_set_property(
		    info, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE, err);
	} else if (mode == FallMode::STATS_OVERRIDES_BIND) {
		fall_stats_rc = duckdb_v2_aggregate_function_stats_set_property(
		    info, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_FALLIBLE, err);
	}
	fall_stats_wrong_key_rc = duckdb_v2_aggregate_function_stats_set_property(
	    info, DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC, DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC_NO, nullptr);
	fall_stats_wrong_value_rc = duckdb_v2_aggregate_function_stats_set_property(
	    info, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY, DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC_NO, nullptr);
}

void FallSumSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int64_t), err);
}

void FallSumInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void FallSumUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle arg = nullptr;
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_update_get_arg(info, 0, &arg, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view view {};
	if (duckdb_v2_vector_get_view(arg, &view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto *values = static_cast<const int32_t *>(view.data);
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(states[i]) += values[SelAt(view.sel, i)];
	}
}

void FallSumCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	void **sources = nullptr;
	void **targets = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_combine_get_sources(info, &sources, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_targets(info, &targets, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void FallSumFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	idx_t offset = 0;
	duckdb_v2_vector_handle result = nullptr;
	void *raw = nullptr;
	if (duckdb_v2_aggregate_function_finalize_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result_offset(info, &offset, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int64_t *>(raw)[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

void RegisterFallSum(EnvFixture &fx, std::string_view name, FallMode &mode) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, integer, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque data {&mode, nullptr, nullptr};
	REQUIRE(duckdb_v2_aggregate_function_set_user_data(function, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, FallSumBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_stats_callback(function, FallSumStats, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, FallSumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, FallSumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, FallSumUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, FallSumCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, FallSumFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&bigint);
}

std::string FallTopKeyQuery(std::string_view select) {
	return "EXPLAIN SELECT k, " + std::string(select) + " FROM fall_t GROUP BY k ORDER BY k LIMIT 3";
}

} // namespace

TEST_CASE("V2 scalar: a constant argument sets the fallibility of the call at bind time",
          "[capi_v2][scalar_function]") {
	EnvFixture fx;
	FallCreateTable(fx);
	RegisterFallScalar(fx);

	// the engine's own infallible expression keeps the rewrite, and so does a call declared infallible
	REQUIRE(FallExplainContains(fx.conn, FallTopKeyQuery("count(*)"), TOP_KEY_FILTER));
	fall_scalar_rc = DUCKDB_V2_ERROR_API;
	REQUIRE(FallExplainContains(fx.conn, FallTopKeyQuery("count(*), c_fall_scalar(k, 'safe')"), TOP_KEY_FILTER));
	REQUIRE(fall_scalar_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(fall_scalar_wrong_key_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(fall_scalar_wrong_value_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// declared fallible, or left at the registered fallibility, the call can throw on a partial group
	fall_scalar_rc = DUCKDB_V2_ERROR_API;
	REQUIRE_FALSE(
	    FallExplainContains(fx.conn, FallTopKeyQuery("count(*), c_fall_scalar(k, 'unsafe')"), TOP_KEY_FILTER));
	REQUIRE(fall_scalar_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE_FALSE(FallExplainContains(fx.conn, FallTopKeyQuery("count(*), c_fall_scalar(k, 'other')"), TOP_KEY_FILTER));

	// the call still computes its result
	REQUIRE(FallQueryFirst<int32_t>(fx.conn, "SELECT c_fall_scalar(41, 'safe')") == 41);
}

TEST_CASE("V2 aggregate: the fallibility of a call site is set at bind time and from statistics",
          "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	FallCreateTable(fx);
	RegisterFallSum(fx, "c_fall_sum_registered", fall_modes[0]);
	RegisterFallSum(fx, "c_fall_sum_bind", fall_modes[1]);
	RegisterFallSum(fx, "c_fall_sum_stats", fall_modes[2]);
	RegisterFallSum(fx, "c_fall_sum_override", fall_modes[3]);

	// the engine's infallible sum(INTEGER) keeps the rewrite
	REQUIRE(FallExplainContains(fx.conn, FallTopKeyQuery("sum(v)"), TOP_KEY_FILTER));
	// registered fallible
	REQUIRE_FALSE(FallExplainContains(fx.conn, FallTopKeyQuery("c_fall_sum_registered(v)"), TOP_KEY_FILTER));
	REQUIRE(fall_bind_wrong_key_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(fall_stats_wrong_key_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(fall_stats_wrong_value_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// declared infallible at bind time
	fall_bind_rc = DUCKDB_V2_ERROR_API;
	REQUIRE(FallExplainContains(fx.conn, FallTopKeyQuery("c_fall_sum_bind(v)"), TOP_KEY_FILTER));
	REQUIRE(fall_bind_rc == DUCKDB_V2_ERROR_NONE);

	// declared infallible from statistics
	fall_stats_rc = DUCKDB_V2_ERROR_API;
	REQUIRE(FallExplainContains(fx.conn, FallTopKeyQuery("c_fall_sum_stats(v)"), TOP_KEY_FILTER));
	REQUIRE(fall_stats_rc == DUCKDB_V2_ERROR_NONE);

	// the statistics override the bind
	fall_bind_rc = DUCKDB_V2_ERROR_API;
	fall_stats_rc = DUCKDB_V2_ERROR_API;
	REQUIRE_FALSE(FallExplainContains(fx.conn, FallTopKeyQuery("c_fall_sum_override(v)"), TOP_KEY_FILTER));
	REQUIRE(fall_bind_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(fall_stats_rc == DUCKDB_V2_ERROR_NONE);

	// the results are those of the sum
	REQUIRE(FallQueryFirst<int64_t>(fx.conn, "SELECT c_fall_sum_stats(v) FROM fall_t") == 12497500);
	REQUIRE(FallQueryFirst<int64_t>(fx.conn, "SELECT c_fall_sum_bind(v) FROM fall_t") == 12497500);

	// null handles are refused
	REQUIRE(duckdb_v2_aggregate_function_bind_set_property(nullptr, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY,
	                                                       DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE,
	                                                       nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_stats_set_property(nullptr, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY,
	                                                        DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE,
	                                                        nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
