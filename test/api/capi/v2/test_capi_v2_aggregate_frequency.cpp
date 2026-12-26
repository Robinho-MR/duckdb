#include "test_capi_v2.hpp"

#include <atomic>
#include <cstring>
#include <unordered_map>

// ---------------------------------------------------------------------------
// V2 aggregates computed from the frequencies of their argument's values
// (`duckdb_v2_aggregate_function_bind_set_frequency_expression`).
//
// freq_peak(BIGINT) -> BIGINT returns how often the most frequent value occurs, 0 without values. Its callbacks keep
// a map from value to count; the bind declares the same result as an expression over the value counts, which a GROUP
// BY or an ungrouped aggregate computes instead. The callbacks count their updates, so a test can tell which of the
// two computed a query.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

using PeakMap = std::unordered_map<int64_t, int64_t>;

//! The expressions the bind declares, passed as user data
struct FrequencyConfig {
	const char *expression;
	const char *ordered_expression;
	//! Declares the expressions a second time, recording the code of that call
	bool set_twice;
};

std::atomic<idx_t> peak_updates {0};
std::atomic<int> second_set_rc {DUCKDB_V2_ERROR_NONE};

void PeakBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle result,
              duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	void *data = nullptr;
	if (duckdb_v2_function_bind_get_user_data(info, &data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto &config = *static_cast<const FrequencyConfig *>(data);
	const auto ordered_length = config.ordered_expression ? strlen(config.ordered_expression) : 0;
	if (duckdb_v2_aggregate_function_bind_set_frequency_expression(result, config.expression, strlen(config.expression),
	                                                               config.ordered_expression, ordered_length,
	                                                               err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (config.set_twice) {
		second_set_rc = duckdb_v2_aggregate_function_bind_set_frequency_expression(
		    result, config.expression, strlen(config.expression), nullptr, 0, nullptr);
	}
}

void PeakSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(PeakMap *), err);
}

PeakMap *&PeakState(void *state) {
	return *static_cast<PeakMap **>(state);
}

void PeakInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		PeakState(states[i]) = nullptr;
	}
}

void PeakUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	peak_updates++;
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
	const auto *data = static_cast<const int64_t *>(view.data);
	for (idx_t i = 0; i < count; i++) {
		const auto idx = SelAt(view.sel, i);
		if (!RowValid(view, idx)) {
			continue;
		}
		auto &map = PeakState(states[i]);
		if (!map) {
			map = new PeakMap();
		}
		(*map)[data[idx]]++;
	}
}

void PeakCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	void **sources = nullptr;
	void **targets = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_combine_get_sources(info, &sources, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_targets(info, &targets, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		auto source = PeakState(sources[i]);
		if (!source) {
			continue;
		}
		auto &target = PeakState(targets[i]);
		if (!target) {
			target = new PeakMap();
		}
		for (auto &entry : *source) {
			(*target)[entry.first] += entry.second;
		}
	}
}

void PeakFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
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
		int64_t peak = 0;
		if (auto map = PeakState(states[i])) {
			for (auto &entry : *map) {
				peak = entry.second > peak ? entry.second : peak;
			}
		}
		static_cast<int64_t *>(raw)[offset + i] = peak;
	}
}

void PeakDestroy(duckdb_v2_aggregate_function_destroy_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_destroy_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_destroy_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		delete PeakState(states[i]);
		PeakState(states[i]) = nullptr;
	}
}

//! Registers `name`(BIGINT [, BIGINT]) -> `return_type` on the frequency callbacks, declaring `config` at bind
void RegisterFrequencyAggregate(EnvFixture &fx, std::string_view name, const FrequencyConfig &config,
                                DUCKDB_V2_LOGICAL_TYPE_ID return_type = DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT,
                                bool two_arguments = false) {
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto result_type = MakeType(fx.factory, return_type);

	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (std::string_view parameter : {"x", "y"}) {
		if (parameter == "y" && !two_arguments) {
			break;
		}
		REQUIRE(duckdb_v2_function_signature_add_parameter(sig, parameter.data(), parameter.size(), bigint, nullptr,
		                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, result_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data {const_cast<FrequencyConfig *>(&config), nullptr, nullptr};
	REQUIRE(duckdb_v2_aggregate_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, PeakBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, PeakSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, PeakInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, PeakUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, PeakCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, PeakFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_destroy_callback(function, PeakDestroy, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_logical_type_destroy(&result_type);
}

// Run a query and read the BIGINT cell of its first row.
int64_t FreqQueryI64(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	const auto idx = SelAt(view.sel, 0);
	REQUIRE(RowValid(view, idx));
	auto out = static_cast<const int64_t *>(view.data)[idx];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

// Run a query that must fail to bind, returning its error text.
std::string FreqBindError(duckdb_v2_connection_handle conn, std::string_view sql,
                          DUCKDB_V2_ERROR expected = DUCKDB_V2_ERROR_QUERY_BINDER) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(Query(conn, sql, &result, &err) == expected);
	duckdb_v2_result_destroy(&result);
	REQUIRE(err != nullptr);
	const char *text = nullptr;
	idx_t text_length = 0;
	REQUIRE(duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE);
	std::string out(text, text_length);
	duckdb_v2_error_info_destroy(&err);
	return out;
}

const FrequencyConfig peak_config {"COALESCE(max($frequency), 0)", nullptr, false};
// For a call with ORDER BY: the number of distinct values, so that a test can tell the two forms apart.
const FrequencyConfig ordered_peak_config {"COALESCE(max($frequency), 0)", "count($order_key)", false};

void CreateFrequencyTable(EnvFixture &fx) {
	ExecSQL(fx.conn,
	        "CREATE TABLE freq AS SELECT r % 5 AS g, CASE WHEN r % 11 = 0 THEN NULL ELSE (r * r) % 13 END AS v "
	        "FROM range(3000) t(r)");
}

// The expected peaks per group, computed with plain SQL
constexpr const char *EXPECTED_PEAKS = "(SELECT g, max(c) AS p FROM (SELECT g, v, count(*) AS c FROM freq WHERE v IS "
                                       "NOT NULL GROUP BY g, v) GROUP BY g)";

} // namespace

TEST_CASE("V2 aggregate frequency: GROUP BY computes the call from the value counts", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterFrequencyAggregate(fx, "freq_peak", peak_config);
	CreateFrequencyTable(fx);

	peak_updates = 0;
	REQUIRE(FreqQueryI64(fx.conn, std::string("SELECT count(*) FROM (SELECT g, freq_peak(v) AS p FROM freq GROUP BY g) "
	                                          "JOIN ") +
	                                  EXPECTED_PEAKS + " e USING (g, p)") == 5);
	// ungrouped, an empty input and only NULL values
	REQUIRE(
	    FreqQueryI64(fx.conn, "SELECT freq_peak(v) FROM freq") ==
	    FreqQueryI64(fx.conn, "SELECT max(c) FROM (SELECT v, count(*) AS c FROM freq WHERE v IS NOT NULL GROUP BY v)"));
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(v) FROM freq WHERE false") == 0);
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(NULL::BIGINT) FROM range(10)") == 0);
	// FILTER applies to the counts, DISTINCT counts each value once
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(v) FILTER (WHERE g = 2) FROM freq") ==
	        FreqQueryI64(fx.conn, "SELECT p FROM " + std::string(EXPECTED_PEAKS) + " WHERE g = 2"));
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(DISTINCT v) FROM freq") == 1);
	REQUIRE(FreqQueryI64(fx.conn, "SELECT count(*) FROM (SELECT g, freq_peak(v) FILTER (WHERE false) AS p FROM freq "
	                              "GROUP BY g) WHERE p = 0") == 5);
	// grouping sets are expanded first
	REQUIRE(FreqQueryI64(fx.conn, "SELECT count(*) FROM (SELECT g, freq_peak(v) FROM freq GROUP BY ROLLUP (g))") == 6);
	// the callbacks never ran
	REQUIRE(peak_updates == 0);

	// with the optimizer disabled too
	ExecSQL(fx.conn, "SET enable_optimizer = false");
	REQUIRE(FreqQueryI64(fx.conn, std::string("SELECT count(*) FROM (SELECT g, freq_peak(v) AS p FROM freq GROUP BY g) "
	                                          "JOIN ") +
	                                  EXPECTED_PEAKS + " e USING (g, p)") == 5);
	REQUIRE(peak_updates == 0);
}

TEST_CASE("V2 aggregate frequency: windows and list_aggregate run the callbacks", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterFrequencyAggregate(fx, "freq_peak", peak_config);
	CreateFrequencyTable(fx);
	const auto peak = FreqQueryI64(fx.conn, "SELECT freq_peak(v) FROM freq");

	peak_updates = 0;
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(v) OVER () FROM freq LIMIT 1") == peak);
	REQUIRE(peak_updates > 0);

	peak_updates = 0;
	REQUIRE(FreqQueryI64(fx.conn, "SELECT list_aggregate([1, 2, 2, NULL, 3, 2]::BIGINT[], 'freq_peak')") == 3);
	REQUIRE(peak_updates > 0);
}

TEST_CASE("V2 aggregate frequency: a call with ORDER BY uses the ordered expression", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterFrequencyAggregate(fx, "freq_ordered", ordered_peak_config);
	RegisterFrequencyAggregate(fx, "freq_peak", peak_config);
	CreateFrequencyTable(fx);
	const auto distinct_values = FreqQueryI64(fx.conn, "SELECT count(DISTINCT v) FROM freq");
	const auto peak = FreqQueryI64(fx.conn, "SELECT freq_peak(v) FROM freq");

	peak_updates = 0;
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_ordered(v) FROM freq") == peak);
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_ordered(v ORDER BY g DESC) FROM freq") == distinct_values);
	// without an ordered form, the order does not matter
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(v ORDER BY g DESC) FROM freq") == peak);
	REQUIRE(peak_updates == 0);
}

TEST_CASE("V2 aggregate frequency: a deserialized plan binds and lowers the call again",
          "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterFrequencyAggregate(fx, "freq_peak", peak_config);
	CreateFrequencyTable(fx);

	ExecSQL(fx.conn, "SET debug_verify_serializer = true");
	peak_updates = 0;
	REQUIRE(FreqQueryI64(fx.conn, std::string("SELECT count(*) FROM (SELECT g, freq_peak(v) AS p FROM freq GROUP BY g) "
	                                          "JOIN ") +
	                                  EXPECTED_PEAKS + " e USING (g, p)") == 5);
	REQUIRE(peak_updates == 0);
	// a window keeps the callbacks after the round trip
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_peak(v) OVER () FROM freq LIMIT 1") ==
	        FreqQueryI64(fx.conn, "SELECT freq_peak(v) FROM freq"));
	REQUIRE(peak_updates > 0);
}

TEST_CASE("V2 aggregate frequency: errors in the expression fail the bind", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	static const FrequencyConfig syntax {"max($frequency", nullptr, false};
	static const FrequencyConfig wrong_type {"max($frequency)::INTEGER", nullptr, false};
	static const FrequencyConfig outside {"$frequency + max($frequency)", nullptr, false};
	static const FrequencyConfig column {"max(x)", nullptr, false};
	static const FrequencyConfig nested {"max(count($value))", nullptr, false};
	static const FrequencyConfig order_key {"count($order_key)", nullptr, false};
	static const FrequencyConfig unknown {"max($weight)", nullptr, false};
	static const FrequencyConfig subquery {"(SELECT 1::BIGINT)", nullptr, false};
	static const FrequencyConfig no_aggregate {"42::BIGINT", nullptr, false};
	static const FrequencyConfig distinct {"max(DISTINCT $frequency)", nullptr, false};
	static const FrequencyConfig ordered_wrong_type {"max($frequency)", "min($order_key)", false};
	RegisterFrequencyAggregate(fx, "freq_syntax", syntax);
	RegisterFrequencyAggregate(fx, "freq_wrong_type", wrong_type);
	RegisterFrequencyAggregate(fx, "freq_outside", outside);
	RegisterFrequencyAggregate(fx, "freq_column", column);
	RegisterFrequencyAggregate(fx, "freq_nested", nested);
	RegisterFrequencyAggregate(fx, "freq_order_key", order_key);
	RegisterFrequencyAggregate(fx, "freq_unknown", unknown);
	RegisterFrequencyAggregate(fx, "freq_subquery", subquery);
	RegisterFrequencyAggregate(fx, "freq_no_aggregate", no_aggregate);
	RegisterFrequencyAggregate(fx, "freq_distinct", distinct);
	RegisterFrequencyAggregate(fx, "freq_ordered_wrong_type", ordered_wrong_type);
	RegisterFrequencyAggregate(fx, "freq_two_args", peak_config, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, true);

	auto require_error = [&](std::string_view function, std::string_view args, std::string_view message) {
		auto text = FreqBindError(fx.conn, "SELECT " + std::string(function) + "(" + std::string(args) + ")");
		INFO(text);
		REQUIRE(text.find(function) != std::string::npos);
		REQUIRE(text.find(message) != std::string::npos);
	};
	// errors surface whether or not the call would be lowered, e.g. in a window
	require_error("freq_syntax", "1", "syntax error");
	require_error("freq_wrong_type", "1", "returns INTEGER, but the call returns BIGINT");
	require_error("freq_outside", "1", "$frequency can only be read inside an aggregate");
	require_error("freq_column", "1", "x");
	require_error("freq_nested", "1", "nested");
	require_error("freq_order_key", "1", "$order_key can only be read by the ordered frequency expression");
	require_error("freq_unknown", "1", "not $weight");
	require_error("freq_subquery", "1", "subquery");
	require_error("freq_no_aggregate", "1", "must contain an aggregate");
	require_error("freq_distinct", "1", "DISTINCT");
	require_error("freq_ordered_wrong_type", "1", "the ordered frequency expression returns BLOB");
	require_error("freq_two_args", "1, 2", "exactly one argument");
	auto window_text = FreqBindError(fx.conn, "SELECT freq_column(1) OVER ()");
	REQUIRE(window_text.find("freq_column") != std::string::npos);
}

TEST_CASE("V2 aggregate frequency: setter refusals", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	static const FrequencyConfig twice {"max($frequency)", nullptr, true};
	static const FrequencyConfig empty {"", nullptr, false};
	RegisterFrequencyAggregate(fx, "freq_twice", twice);
	RegisterFrequencyAggregate(fx, "freq_empty", empty);

	second_set_rc = DUCKDB_V2_ERROR_NONE;
	REQUIRE(FreqQueryI64(fx.conn, "SELECT freq_twice(r) FROM range(4) t(r)") == 1);
	REQUIRE(second_set_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	auto text = FreqBindError(fx.conn, "SELECT freq_empty(1)", DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(text.find("cannot be empty") != std::string::npos);

	REQUIRE(duckdb_v2_aggregate_function_bind_set_frequency_expression(nullptr, "max($frequency)", 15, nullptr, 0,
	                                                                   nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
