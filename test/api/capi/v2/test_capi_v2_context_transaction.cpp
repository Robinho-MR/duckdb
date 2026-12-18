#include "test_capi_v2.hpp"

#include <string>

// ---------------------------------------------------------------------------
// V2 context: the start time of the context's transaction, read from a scalar
// function's exec callback.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

struct {
	bool no_context = false;
} txn_probe;

// txn_start() -> BIGINT: the start time of the caller's transaction, in microseconds since the epoch.
void TxnStartExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                  duckdb_v2_error_info_handle *err) {
	if (!context) {
		txn_probe.no_context = true;
		return;
	}
	int64_t micros = 0;
	if (duckdb_v2_context_get_transaction_start_time(context, &micros, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_handle out = nullptr;
	idx_t count = 0;
	void *raw = nullptr;
	if (duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int64_t *>(raw)[i] = micros;
	}
}

// Runs a query producing a single BIGINT cell.
int64_t TxnQueryI64(duckdb_v2_connection_handle conn, std::string_view sql) {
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

TEST_CASE("V2 context: transaction start time", "[capi_v2][context]") {
	EnvFixture fx;
	txn_probe = {};
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "txn_start";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, TxnStartExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
	                                               DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&bigint);

	// Every statement of a transaction sees the start time get_current_timestamp() returns.
	REQUIRE(RunSql(fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	const auto start = TxnQueryI64(fx.conn, "SELECT txn_start()");
	REQUIRE(RunSql(fx.conn, "CREATE TABLE starts AS SELECT txn_start() AS t FROM range(5000)") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TxnQueryI64(fx.conn, "SELECT count(*) FROM starts WHERE t <> " + std::to_string(start)) == 0);
	REQUIRE(TxnQueryI64(fx.conn, "SELECT epoch_us(get_current_timestamp())") == start);
	REQUIRE(RunSql(fx.conn, "COMMIT") == DUCKDB_V2_ERROR_NONE);
	// An auto-commit statement runs in a transaction of its own, which starts later.
	REQUIRE(TxnQueryI64(fx.conn, "SELECT (txn_start() >= " + std::to_string(start) + ")::BIGINT") == 1);
	REQUIRE(TxnQueryI64(fx.conn, "SELECT (txn_start() = epoch_us(get_current_timestamp()))::BIGINT") == 1);
	REQUIRE_FALSE(txn_probe.no_context);

	// Null arguments are refused.
	int64_t micros = 0;
	REQUIRE(duckdb_v2_context_get_transaction_start_time(nullptr, &micros, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
