#include "test_capi_v2.hpp"

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// The widest DECIMAL a call site may construct, read at bind time: the max_decimal_width setting for a call in a
// query, a fixed width for an index key.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

//! The widths the binds of c_width_limit read, in bind order
std::vector<uint32_t> width_limit_seen;
DUCKDB_V2_ERROR width_limit_null_out_rc = DUCKDB_V2_ERROR_NONE;

void WidthLimitBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle,
                    duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	uint32_t width = 0;
	if (duckdb_v2_function_bind_get_decimal_width_limit(info, &width, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	width_limit_seen.push_back(width);
	width_limit_null_out_rc = duckdb_v2_function_bind_get_decimal_width_limit(info, nullptr, nullptr);
}

void WidthLimitExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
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

void RegisterWidthLimit(EnvFixture &fx) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "c_width_limit";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, integer, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
	// an index key only takes consistent functions
	REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
	                                               DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, WidthLimitBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, WidthLimitExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
}

} // namespace

TEST_CASE("V2 function bind: the decimal width limit of a call site", "[capi_v2]") {
	EnvFixture fx;
	RegisterWidthLimit(fx);

	// a call in a query is bound within the setting
	ExecSQL(fx.conn, "SET max_decimal_width = 50");
	width_limit_seen.clear();
	ExecSQL(fx.conn, "SELECT c_width_limit(1)");
	REQUIRE(!width_limit_seen.empty());
	for (auto width : width_limit_seen) {
		REQUIRE(width == 50);
	}
	REQUIRE(width_limit_null_out_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// the limit is never below the widest fixed-size DECIMAL
	ExecSQL(fx.conn, "SET max_decimal_width = 20");
	width_limit_seen.clear();
	ExecSQL(fx.conn, "SELECT c_width_limit(1)");
	REQUIRE(!width_limit_seen.empty());
	for (auto width : width_limit_seen) {
		REQUIRE(width == 38);
	}

	// an index key is bound within the width of its storage version, not the setting
	ExecSQL(fx.conn, "SET max_decimal_width = 50");
	ExecSQL(fx.conn, "CREATE TABLE width_t (i INTEGER)");
	width_limit_seen.clear();
	ExecSQL(fx.conn, "CREATE INDEX width_idx ON width_t (c_width_limit(i))");
	bool key_width_seen = false;
	for (auto width : width_limit_seen) {
		key_width_seen = key_width_seen || width == 38 || width == UINT32_MAX;
	}
	REQUIRE(key_width_seen);

	uint32_t width = 0;
	REQUIRE(duckdb_v2_function_bind_get_decimal_width_limit(nullptr, &width, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
