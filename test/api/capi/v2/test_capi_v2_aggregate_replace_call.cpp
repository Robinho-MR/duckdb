#include "test_capi_v2.hpp"

#include <string>

// ---------------------------------------------------------------------------
// Replacing an aggregate call site from its statistics callback with a call of another aggregate on the same
// arguments, as core's sum becomes sum_no_overflow when the bounds of its input allow it.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// Whether the physical plan of `sql` (an EXPLAIN statement) mentions `needle`.
bool ReplExplainContains(duckdb_v2_connection_handle conn, std::string_view sql, std::string_view needle) {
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

int64_t ReplQueryBigint(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vector_view view {};
	REQUIRE(duckdb_v2_vector_get_view(vec, &view, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto out = static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

// ---------------------------------------------------------------------------
// int64 sums over INTEGER. The user data names the aggregate the statistics callback replaces the call site with,
// empty for none.
// ---------------------------------------------------------------------------

struct ReplTarget {
	std::string name;
	//! Whether the callback replaces the call site a second time
	bool twice = false;
	//! Whether the callback also declares the call site infallible
	bool infallible = false;
};

DUCKDB_V2_ERROR repl_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR repl_twice_rc = DUCKDB_V2_ERROR_NONE;
DUCKDB_V2_ERROR repl_empty_rc = DUCKDB_V2_ERROR_NONE;
idx_t repl_fast_updates = 0;

void ReplStats(duckdb_v2_aggregate_function_stats_info_handle info, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	void *data = nullptr;
	if (duckdb_v2_aggregate_function_stats_get_user_data(info, &data, err) != DUCKDB_V2_ERROR_NONE || !data) {
		return;
	}
	auto &target = *static_cast<const ReplTarget *>(data);
	if (target.name.empty()) {
		return;
	}
	repl_empty_rc = duckdb_v2_aggregate_function_stats_replace_call(info, "", 0, nullptr);
	repl_rc = duckdb_v2_aggregate_function_stats_replace_call(info, target.name.data(), target.name.size(), err);
	if (target.infallible) {
		duckdb_v2_aggregate_function_stats_set_property(info, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY,
		                                                DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE, err);
	}
	if (target.twice) {
		repl_twice_rc =
		    duckdb_v2_aggregate_function_stats_replace_call(info, target.name.data(), target.name.size(), nullptr);
	}
}

void ReplSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int64_t), err);
}

void ReplInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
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

void ReplUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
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

void ReplFastUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	repl_fast_updates++;
	ReplUpdate(info, err);
}

void ReplCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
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

template <class RESULT>
void ReplFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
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
		static_cast<RESULT *>(raw)[offset + i] = static_cast<RESULT>(*static_cast<const int64_t *>(states[i]));
	}
}

void RegisterReplSum(EnvFixture &fx, std::string_view name, ReplTarget *target, DUCKDB_V2_LOGICAL_TYPE_ID result_id,
                     duckdb_v2_aggregate_function_update_callback_fn update,
                     duckdb_v2_aggregate_function_finalize_callback_fn finalize) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto result_type = MakeType(fx.factory, result_id);
	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, integer, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, result_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	// the int64 state exports as a BIGINT
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, bigint, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
	                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&bigint);
	if (target) {
		duckdb_v2_opaque data {target, nullptr, nullptr};
		REQUIRE(duckdb_v2_aggregate_function_set_user_data(function, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_aggregate_function_set_stats_callback(function, ReplStats, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, ReplSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, ReplInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, update, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, ReplCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, finalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&result_type);
}

ReplTarget repl_to_fast {"c_repl_fast", true};
ReplTarget repl_to_double {"c_repl_double"};
ReplTarget repl_to_missing {"c_repl_missing"};
ReplTarget repl_to_fast_infallible {"c_repl_fast", false, true};

} // namespace

TEST_CASE("V2 aggregate: the statistics callback replaces the call site", "[capi_v2]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "CREATE TABLE repl_t AS SELECT (i % 10)::INTEGER AS k, i::INTEGER AS v FROM range(5000) r(i)");
	RegisterReplSum(fx, "c_repl_fast", nullptr, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, ReplFastUpdate,
	                ReplFinalize<int64_t>);
	RegisterReplSum(fx, "c_repl_double", nullptr, DUCKDB_V2_LOGICAL_TYPE_ID_DOUBLE, ReplUpdate, ReplFinalize<double>);
	RegisterReplSum(fx, "c_repl_sum", &repl_to_fast, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, ReplUpdate,
	                ReplFinalize<int64_t>);
	RegisterReplSum(fx, "c_repl_wrong_type", &repl_to_double, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, ReplUpdate,
	                ReplFinalize<int64_t>);
	RegisterReplSum(fx, "c_repl_unknown", &repl_to_missing, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, ReplUpdate,
	                ReplFinalize<int64_t>);
	RegisterReplSum(fx, "c_repl_infallible", &repl_to_fast_infallible, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, ReplUpdate,
	                ReplFinalize<int64_t>);

	// the plan shows the replacement, and the replacement runs
	REQUIRE(ReplExplainContains(fx.conn, "EXPLAIN SELECT c_repl_sum(v) FROM repl_t", "c_repl_fast"));
	REQUIRE(repl_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(repl_twice_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(repl_empty_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	repl_fast_updates = 0;
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT c_repl_sum(v) FROM repl_t") == 12497500);
	REQUIRE(repl_fast_updates > 0);
	// grouped, filtered and DISTINCT call sites keep their modifiers
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT c_repl_sum(v) FROM repl_t GROUP BY k ORDER BY k LIMIT 1") == 1247500);
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT c_repl_sum(v) FILTER (WHERE v < 10) FROM repl_t") == 45);
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT c_repl_sum(DISTINCT k) FROM repl_t") == 45);

	// an exported state is not replaced, as the engine computes no statistics for it; it rebinds the aggregate by name
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT finalize(c_repl_sum(v) EXPORT_STATE) FROM repl_t") == 12497500);
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT finalize(c_repl_fast(v) EXPORT_STATE) FROM repl_t") == 12497500);
	// grouping sets combine the exported states of the replaced call site
	REQUIRE(ReplQueryBigint(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT k, c_repl_sum(v) s FROM repl_t GROUP BY "
	                                 "GROUPING SETS ((k), ()))") == 2 * 12497500);

	// the fallibility the statistics set applies to the replacement, which is registered fallible
	REQUIRE(!ReplExplainContains(fx.conn, "EXPLAIN SELECT k, c_repl_sum(v) FROM repl_t GROUP BY k ORDER BY k LIMIT 3",
	                             "Top Key Filter"));
	REQUIRE(ReplExplainContains(
	    fx.conn, "EXPLAIN SELECT k, c_repl_infallible(v) FROM repl_t GROUP BY k ORDER BY k LIMIT 3", "Top Key Filter"));
	REQUIRE(ReplExplainContains(fx.conn, "EXPLAIN SELECT c_repl_infallible(v) FROM repl_t", "c_repl_fast"));

	// the replacement must return the call site's type, and must exist
	REQUIRE(RunSql(fx.conn, "SELECT c_repl_wrong_type(v) FROM repl_t") != DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT c_repl_unknown(v) FROM repl_t") != DUCKDB_V2_ERROR_NONE);

	REQUIRE(duckdb_v2_aggregate_function_stats_replace_call(nullptr, "x", 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
