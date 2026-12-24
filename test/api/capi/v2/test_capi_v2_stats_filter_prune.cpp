#include "test_capi_v2.hpp"

#include <atomic>
#include <string>

// ---------------------------------------------------------------------------
// A BOOLEAN scalar function's stats callback also prunes the row groups of a filter on the function. The functions
// here count the rows they evaluate: a scan that skips a row group evaluates fewer rows.
//
// Callbacks avoid Catch assertions: a REQUIRE would throw through the C callback boundary into the engine.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

enum class PruneStats { PROVE, UNKNOWN, EMPTY };

struct PruneMode {
	PruneStats stats = PruneStats::PROVE;
	bool infallible = true;
	//! the bind declares each call site fallible
	bool call_site_fallible = false;
};

std::atomic<idx_t> g_prune_rows {0};

constexpr idx_t PRUNE_TABLE_ROWS = 4 * 122880;

// prune_lt(x BIGINT, c BIGINT) -> BOOLEAN: x < c, for non-NULL inputs
void PruneExecCb(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	idx_t count = 0;
	duckdb_v2_vector_handle x = nullptr;
	duckdb_v2_vector_handle c = nullptr;
	duckdb_v2_vector_handle out = nullptr;
	void *raw = nullptr;
	if (duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &x, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 1, &c, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view x_view {};
	duckdb_v2_vector_view c_view {};
	if (duckdb_v2_vector_get_view(x, &x_view, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_view(c, &c_view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto x_data = static_cast<const int64_t *>(x_view.data);
	auto c_data = static_cast<const int64_t *>(c_view.data);
	auto result = static_cast<bool *>(raw);
	for (idx_t i = 0; i < count; i++) {
		result[i] = x_data[SelAt(x_view.sel, i)] < c_data[SelAt(c_view.sel, i)];
	}
	g_prune_rows += count;
}

// The BIGINT bound `name` ("min" or "max") of the statistics; false when it is unknown.
bool PruneBound(duckdb_v2_stats_handle stats, const char *name, int64_t &out) {
	duckdb_v2_value_handle value = nullptr;
	if (duckdb_v2_stats_get_value(stats, &value, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	bool found = false;
	duckdb_v2_logical_type_handle type = nullptr;
	idx_t field_count = 0;
	if (duckdb_v2_value_get_logical_type(value, &type, nullptr) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_logical_type_get_param_count(type, &field_count, nullptr) == DUCKDB_V2_ERROR_NONE) {
		for (idx_t i = 0; i < field_count && !found; i++) {
			const char *field_name = nullptr;
			idx_t field_name_length = 0;
			duckdb_v2_value_handle field_type = nullptr;
			if (duckdb_v2_logical_type_get_param(type, i, &field_name, &field_name_length, &field_type, nullptr) ==
			        DUCKDB_V2_ERROR_NONE &&
			    std::string_view(field_name, field_name_length) == name) {
				duckdb_v2_value_handle field = nullptr;
				if (duckdb_v2_value_get_child(value, i, &field, nullptr) == DUCKDB_V2_ERROR_NONE) {
					found = duckdb_v2_value_get_bigint(field, &out, nullptr) == DUCKDB_V2_ERROR_NONE;
				}
				duckdb_v2_value_destroy(&field);
			}
			duckdb_v2_value_destroy(&field_type);
		}
	}
	duckdb_v2_logical_type_destroy(&type);
	duckdb_v2_value_destroy(&value);
	return found;
}

// Sets BOOLEAN result statistics that allow only `value` and no NULL.
void PruneSetOnly(duckdb_v2_factory_handle factory, duckdb_v2_stats_handle result, bool value,
                  duckdb_v2_error_info_handle *err) {
	const char *names[] = {"min", "max", "has_null", "has_no_null"};
	idx_t lengths[] = {3, 3, 8, 11};
	duckdb_v2_value_handle children[4] = {nullptr, nullptr, nullptr, nullptr};
	bool flags[] = {value, value, false, true};
	bool ok = true;
	for (idx_t i = 0; i < 4 && ok; i++) {
		ok = duckdb_v2_value_create_bool(factory, flags[i], &children[i], err) == DUCKDB_V2_ERROR_NONE;
	}
	duckdb_v2_value_handle stats_value = nullptr;
	if (ok && duckdb_v2_value_create_struct(factory, names, lengths, children, 4, &stats_value, err) ==
	              DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_stats_set_value(result, stats_value, err);
	}
	duckdb_v2_value_destroy(&stats_value);
	for (auto &child : children) {
		duckdb_v2_value_destroy(&child);
	}
}

void PruneStatsCb(duckdb_v2_scalar_function_stats_info_handle info, duckdb_v2_context_handle context,
                  duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	duckdb_v2_stats_handle x = nullptr;
	duckdb_v2_stats_handle c = nullptr;
	duckdb_v2_stats_handle result = nullptr;
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_scalar_function_stats_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_stats_get_arg_stats(info, 0, &x, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_stats_get_arg_stats(info, 1, &c, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_stats_get_result_stats(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &mode = *static_cast<PruneMode *>(user_data);
	if (mode.stats == PruneStats::UNKNOWN) {
		return;
	}
	if (mode.stats == PruneStats::EMPTY) {
		// claims there is no value at all, which must not let a filter skip anything
		if (duckdb_v2_stats_set_can_have_null(result, false, err) == DUCKDB_V2_ERROR_NONE) {
			duckdb_v2_stats_set_can_have_valid(result, false, err);
		}
		return;
	}
	bool x_null = true;
	bool c_null = true;
	int64_t x_min, x_max, c_min, c_max;
	if (duckdb_v2_stats_can_have_null(x, &x_null, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_stats_can_have_null(c, &c_null, err) != DUCKDB_V2_ERROR_NONE || x_null || c_null ||
	    !PruneBound(x, "min", x_min) || !PruneBound(x, "max", x_max) || !PruneBound(c, "min", c_min) ||
	    !PruneBound(c, "max", c_max)) {
		return;
	}
	if (x_max < c_min) {
		PruneSetOnly(factory, result, true, err);
	} else if (x_min >= c_max) {
		PruneSetOnly(factory, result, false, err);
	}
}

void PruneFallibleBindCb(duckdb_v2_function_bind_info_handle, duckdb_v2_scalar_function_bind_info_handle result,
                         duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_scalar_function_bind_set_property(result, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY,
	                                            DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_FALLIBLE, err);
}

void RegisterPrune(duckdb_v2_connection_handle conn, std::string_view name, PruneMode *mode) {
	auto bigint = MakeType(FactoryOf(conn), DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto boolean = MakeType(FactoryOf(conn), DUCKDB_V2_LOGICAL_TYPE_ID_BOOLEAN);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (std::string_view param : {std::string_view("x"), std::string_view("c")}) {
		REQUIRE(duckdb_v2_function_signature_add_parameter(sig, param.data(), param.size(), bigint, nullptr,
		                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, boolean, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data = {mode, nullptr, nullptr};
	REQUIRE(duckdb_v2_scalar_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (mode->infallible) {
		REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY,
		                                               DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE,
		                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (mode->call_site_fallible) {
		REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, PruneFallibleBindCb, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, PruneExecCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_stats_callback(function, PruneStatsCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_logical_type_destroy(&boolean);
}

void PruneExec(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	while (auto chunk = StepChunk(result)) {
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
}

int64_t PruneCount(duckdb_v2_connection_handle conn, std::string_view sql) {
	g_prune_rows = 0;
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

void PruneSetup(EnvFixture &fx) {
	PruneExec(fx.conn, "CREATE TABLE r AS SELECT range AS i FROM range(" + std::to_string(PRUNE_TABLE_ROWS) + ")");
	static PruneMode prove;
	RegisterPrune(fx.conn, "prune_lt", &prove);
	static PruneMode unknown;
	unknown.stats = PruneStats::UNKNOWN;
	RegisterPrune(fx.conn, "prune_lt_unknown", &unknown);
	static PruneMode empty;
	empty.stats = PruneStats::EMPTY;
	RegisterPrune(fx.conn, "prune_lt_empty", &empty);
	static PruneMode fallible;
	fallible.infallible = false;
	RegisterPrune(fx.conn, "prune_lt_fallible", &fallible);
	static PruneMode call_site_fallible;
	call_site_fallible.call_site_fallible = true;
	RegisterPrune(fx.conn, "prune_lt_call_site_fallible", &call_site_fallible);
}

} // namespace

TEST_CASE("V2 stats: a BOOLEAN function's statistics prune row groups", "[capi_v2][stats]") {
	EnvFixture fx;
	PruneSetup(fx);
	// only the scan prunes: the statistics propagator would fold the filter on its own
	PruneExec(fx.conn, "SET disabled_optimizers = 'statistics_propagation'");

	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt(i, 1000)") == 1000);
	REQUIRE(g_prune_rows.load() > 0);
	REQUIRE(g_prune_rows.load() < PRUNE_TABLE_ROWS);

	// the negation of a proven result is proven too
	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE NOT prune_lt(i, 1000)") ==
	        int64_t(PRUNE_TABLE_ROWS - 1000));
}

TEST_CASE("V2 stats: unknown or empty statistics never prune", "[capi_v2][stats]") {
	EnvFixture fx;
	PruneSetup(fx);
	PruneExec(fx.conn, "SET disabled_optimizers = 'statistics_propagation'");

	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt_unknown(i, 1000)") == 1000);
	REQUIRE(g_prune_rows.load() == PRUNE_TABLE_ROWS);

	// statistics that admit no value at all are no proof that a row group has no match
	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt_empty(i, 1000)") == 1000);
	REQUIRE(g_prune_rows.load() == PRUNE_TABLE_ROWS);
}

TEST_CASE("V2 stats: a fallible BOOLEAN function is not pruned", "[capi_v2][stats]") {
	EnvFixture fx;
	PruneSetup(fx);
	PruneExec(fx.conn, "SET disabled_optimizers = 'statistics_propagation'");

	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt_fallible(i, 1000)") == 1000);
	REQUIRE(g_prune_rows.load() == PRUNE_TABLE_ROWS);
}

TEST_CASE("V2 stats: a call site its bind declares fallible is not pruned", "[capi_v2][stats]") {
	EnvFixture fx;
	PruneSetup(fx);
	PruneExec(fx.conn, "SET disabled_optimizers = 'statistics_propagation'");

	// registered INFALLIBLE, but the bind of each call overrides it
	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt_call_site_fallible(i, 1000)") == 1000);
	REQUIRE(g_prune_rows.load() == PRUNE_TABLE_ROWS);
}

TEST_CASE("V2 stats: a BOOLEAN function's statistics skip the whole scan", "[capi_v2][stats]") {
	EnvFixture fx;
	PruneSetup(fx);

	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt(i, 0)") == 0);
	REQUIRE(g_prune_rows.load() == 0);
	REQUIRE(PruneCount(fx.conn, "SELECT count(*) FROM r WHERE prune_lt(i, 1000)") == 1000);
	REQUIRE(g_prune_rows.load() < PRUNE_TABLE_ROWS);
}

} // namespace test_capi_v2
