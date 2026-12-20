#include "test_capi_v2.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 index type tests: order strategies. A toy "nearest" index over an INTEGER
// key answers ORDER BY test_dist(k, q) LIMIT n exactly, so every query can be
// compared with the same query over a copy of the table without the index.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// The strategy ids of the nearest index types.
constexpr idx_t NEAREST_ASC = 1;
constexpr idx_t NEAREST_DESC = 2;
// test_dist(q, k): the key is the second argument.
constexpr idx_t NEAREST_KEY_SECOND = 3;
constexpr idx_t NEAREST_APPROX = 4;
constexpr idx_t NEAREST_EQUAL = 5;
constexpr idx_t NEAREST_APPROX_DESC = 6;

using NearestRow = std::pair<int32_t, int64_t>;

// test_dist(a, b): an asymmetric distance without ties between different keys.
double TestDist(int32_t a, int32_t b) {
	auto diff = static_cast<double>(a) - static_cast<double>(b);
	return 2 * (diff < 0 ? -diff : diff) + (a > b ? 1 : 0);
}

// How the tests steer the nearest index types, and what their callbacks saw. It is the user data of an index type.
struct NearestRecord {
	// Row ids per scan callback.
	idx_t batch_size = 3;
	// Leave out the nearest row, as an approximate search may.
	bool skip_best = false;
	bool decline = false;
	bool fail_scan = false;
	// Set as the row limit of every scan, if not 0.
	idx_t row_limit = 0;
	// Request the row filter in every scan init, and produce only rows of it.
	bool request_row_filter = false;
	// The scan callbacks that found a row filter, and the last one they found.
	idx_t row_filter_scans = 0;
	std::vector<int64_t> row_filter;
	idx_t ordered_inits = 0;
	idx_t filter_inits = 0;
	idx_t scan_calls = 0;
	idx_t produced_rows = 0;
	idx_t scan_destroys = 0;
	// What the last ordered scan init found.
	idx_t limit = 0;
	bool has_limit = false;
	idx_t strategy_id = 0;
	idx_t key_index = 99;
	int32_t argument = 0;
	bool argument_is_null = false;
	idx_t filter_key_count = 0;
	idx_t order_count = 0;
	// What the last scan of filters found.
	bool filter_has_limit = true;
	bool filter_has_order = true;
};

struct NearestIndex {
	std::vector<NearestRow> rows;
};

// The row ids of an ordered scan, in its order.
struct NearestCursor {
	NearestRecord *record;
	std::vector<int64_t> row_ids;
	idx_t offset = 0;
};

NearestRecord &NearestRecordOf(duckdb_v2_index_info_handle info) {
	void *data = nullptr;
	duckdb_v2_index_info_get_user_data(info, &data, nullptr);
	return *static_cast<NearestRecord *>(data);
}

NearestIndex &NearestIndexOf(duckdb_v2_index_info_handle info) {
	void *state = nullptr;
	duckdb_v2_index_info_get_state(info, &state, nullptr);
	return *static_cast<NearestIndex *>(state);
}

std::vector<NearestRow> ReadNearestRows(duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids) {
	idx_t count = 0;
	duckdb_v2_data_chunk_get_size(keys, &count, nullptr);
	duckdb_v2_vector_handle key = nullptr;
	duckdb_v2_data_chunk_get_vector(keys, 0, &key, nullptr);
	duckdb_v2_vector_view key_view {};
	duckdb_v2_vector_get_view(key, &key_view, nullptr);
	duckdb_v2_vector_view row_id_view {};
	duckdb_v2_vector_get_view(row_ids, &row_id_view, nullptr);
	std::vector<NearestRow> rows;
	for (idx_t i = 0; i < count; i++) {
		rows.emplace_back(static_cast<const int32_t *>(key_view.data)[SelAt(key_view.sel, i)],
		                  static_cast<const int64_t *>(row_id_view.data)[SelAt(row_id_view.sel, i)]);
	}
	return rows;
}

void NearestCreate(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	duckdb_v2_index_info_set_state(info, new NearestIndex(), nullptr);
}

void NearestDestroy(duckdb_v2_index_info_handle info) {
	delete &NearestIndexOf(info);
}

void NearestAppend(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                   duckdb_v2_error_info_handle *) {
	auto &rows = NearestIndexOf(info).rows;
	for (auto &row : ReadNearestRows(keys, row_ids)) {
		rows.push_back(row);
	}
}

void NearestDelete(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                   duckdb_v2_error_info_handle *) {
	auto &rows = NearestIndexOf(info).rows;
	for (auto &row : ReadNearestRows(keys, row_ids)) {
		rows.erase(std::remove(rows.begin(), rows.end(), row), rows.end());
	}
}

void NearestClear(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	NearestIndexOf(info).rows.clear();
}

void DestroyNearestCursor(void *data) {
	auto cursor = static_cast<NearestCursor *>(data);
	cursor->record->scan_destroys++;
	delete cursor;
}

void NearestScanInit(duckdb_v2_index_info_handle info, duckdb_v2_index_scan_init_info_handle init,
                     duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
	auto &record = NearestRecordOf(info);
	if (record.request_row_filter) {
		duckdb_v2_index_scan_init_info_request_row_filter(init, nullptr);
	}
	duckdb_v2_index_scan_keys_handle order = nullptr;
	duckdb_v2_index_scan_init_info_get_order(init, &order, nullptr);
	idx_t limit = 0;
	bool has_limit = false;
	duckdb_v2_index_scan_init_info_get_limit(init, &limit, &has_limit, nullptr);
	duckdb_v2_index_scan_keys_handle keys = nullptr;
	duckdb_v2_index_scan_init_info_get_scan_keys(init, &keys, nullptr);
	if (!order) {
		// The index only answers ordered scans.
		record.filter_inits++;
		record.filter_has_limit = has_limit;
		record.filter_has_order = false;
		duckdb_v2_index_scan_init_info_decline(init, nullptr);
		return;
	}
	record.ordered_inits++;
	record.limit = limit;
	record.has_limit = has_limit;
	duckdb_v2_index_scan_keys_get_count(keys, &record.filter_key_count, nullptr);
	duckdb_v2_index_scan_keys_get_count(order, &record.order_count, nullptr);
	duckdb_v2_index_scan_keys_get_strategy(order, 0, &record.strategy_id, nullptr);
	duckdb_v2_index_scan_keys_get_key_index(order, 0, &record.key_index, nullptr);
	duckdb_v2_value_handle value = nullptr;
	duckdb_v2_index_scan_keys_get_argument(order, 0, 0, &value, nullptr);
	bool is_null = false;
	duckdb_v2_value_is_null(value, &is_null, nullptr);
	record.argument_is_null = is_null;
	int32_t q = 0;
	if (!is_null) {
		GetTypedValue(value, &q);
	}
	duckdb_v2_value_destroy(&value);
	record.argument = q;
	if (record.row_limit > 0) {
		duckdb_v2_index_scan_init_info_set_row_limit(init, record.row_limit, nullptr);
	}
	if (record.decline || is_null) {
		duckdb_v2_index_scan_init_info_decline(init, nullptr);
		return;
	}

	auto rows = NearestIndexOf(info).rows;
	const bool key_second = record.strategy_id == NEAREST_KEY_SECOND;
	auto dist = [&](const NearestRow &row) {
		return key_second ? TestDist(q, row.first) : TestDist(row.first, q);
	};
	std::sort(rows.begin(), rows.end(), [&](const NearestRow &a, const NearestRow &b) { return dist(a) < dist(b); });
	if (record.strategy_id == NEAREST_DESC || record.strategy_id == NEAREST_APPROX_DESC) {
		std::reverse(rows.begin(), rows.end());
	}
	auto cursor = new NearestCursor {&record};
	for (idx_t i = record.skip_best ? 1 : 0; i < rows.size(); i++) {
		cursor->row_ids.push_back(rows[i].second);
	}
	duckdb_v2_opaque scan_state {cursor, DestroyNearestCursor, nullptr};
	duckdb_v2_index_scan_init_info_set_scan_state(init, &scan_state, nullptr);
}

void NearestScan(duckdb_v2_index_info_handle info, duckdb_v2_index_scan_info_handle scan, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	auto &record = NearestRecordOf(info);
	void *state = nullptr;
	duckdb_v2_index_scan_info_get_scan_state(scan, &state, nullptr);
	auto &cursor = *static_cast<NearestCursor *>(state);
	record.scan_calls++;
	if (record.fail_scan) {
		const char *text = "the nearest index cannot scan";
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_error_info_set_text(*err, text, strlen(text));
		return;
	}
	duckdb_v2_vector_handle row_ids = nullptr;
	duckdb_v2_index_scan_info_get_row_ids(scan, &row_ids, nullptr);
	void *data = nullptr;
	duckdb_v2_vector_get_data_mutable(row_ids, &data, nullptr);
	auto row_id_data = static_cast<int64_t *>(data);
	const int64_t *filter = nullptr;
	idx_t filter_count = 0;
	bool has_filter = false;
	duckdb_v2_index_scan_info_get_row_filter(scan, &filter, &filter_count, &has_filter, nullptr);
	if (has_filter) {
		record.row_filter_scans++;
		record.row_filter.assign(filter, filter + filter_count);
	}
	idx_t written = 0;
	while (written < record.batch_size && cursor.offset < cursor.row_ids.size()) {
		auto row_id = cursor.row_ids[cursor.offset++];
		if (has_filter && !std::binary_search(filter, filter + filter_count, row_id)) {
			continue;
		}
		row_id_data[written++] = row_id;
	}
	record.produced_rows += written;
	duckdb_v2_index_scan_info_set_count(scan, written, nullptr);
}

// test_dist(a INTEGER, b INTEGER) -> DOUBLE, NULL if either is.
void TestDistExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *) {
	duckdb_v2_vector_view views[2] {};
	for (idx_t i = 0; i < 2; i++) {
		duckdb_v2_vector_handle argument = nullptr;
		duckdb_v2_scalar_function_exec_get_arg(info, i, &argument, nullptr);
		duckdb_v2_vector_get_view(argument, &views[i], nullptr);
	}
	idx_t count = 0;
	duckdb_v2_scalar_function_exec_get_row_count(info, &count, nullptr);
	duckdb_v2_vector_handle result = nullptr;
	duckdb_v2_scalar_function_exec_get_result(info, &result, nullptr);
	void *data = nullptr;
	duckdb_v2_vector_get_data_mutable(result, &data, nullptr);
	auto result_data = static_cast<double *>(data);
	uint64_t *validity = nullptr;
	duckdb_v2_vector_flat_get_validity_mutable(result, &validity, nullptr);
	for (idx_t row = 0; row < count; row++) {
		const auto a = SelAt(views[0].sel, row);
		const auto b = SelAt(views[1].sel, row);
		if (!RowValid(views[0], a) || !RowValid(views[1], b)) {
			validity[row / 64] &= ~(uint64_t(1) << (row % 64));
			continue;
		}
		result_data[row] =
		    TestDist(static_cast<const int32_t *>(views[0].data)[a], static_cast<const int32_t *>(views[1].data)[b]);
	}
}

void RegisterTestDist(duckdb_v2_connection_handle conn) {
	auto factory = FactoryOf(conn);
	auto result_type = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_DOUBLE);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *name = "test_dist";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle signature = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &signature, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (auto parameter_name : {"a", "b"}) {
		auto integer = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
		REQUIRE(duckdb_v2_function_signature_add_parameter(signature, parameter_name, strlen(parameter_name), integer,
		                                                   nullptr, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_logical_type_destroy(&integer);
	}
	REQUIRE(duckdb_v2_function_signature_set_return_type(signature, result_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, TestDistExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_scalar_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&result_type);
}

duckdb_v2_index_strategy_handle AddStrategy(duckdb_v2_index_type_handle type, DUCKDB_V2_INDEX_STRATEGY_KIND kind,
                                            idx_t strategy_id, const char *function_name, idx_t key_argument) {
	duckdb_v2_index_strategy_handle strategy = nullptr;
	REQUIRE(duckdb_v2_index_type_add_strategy(type, kind, strategy_id, &strategy, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_strategy_set_function_name(strategy, function_name, strlen(function_name), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_strategy_set_key_argument(strategy, key_argument, nullptr) == DUCKDB_V2_ERROR_NONE);
	return strategy;
}

// Registers a nearest index type: exact, or approximate with an ascending and a descending strategy.
void RegisterNearestType(EnvFixture &fx, const char *name, NearestRecord &record, bool approximate) {
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data {&record, nullptr, nullptr};
	REQUIRE(duckdb_v2_index_type_set_user_data(type, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_create_callback(type, NearestCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_destroy_callback(type, NearestDestroy, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_append_callback(type, NearestAppend, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_delete_callback(type, NearestDelete, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_clear_callback(type, NearestClear, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_scan_init_callback(type, NearestScanInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_scan_callback(type, NearestScan, nullptr) == DUCKDB_V2_ERROR_NONE);
	const auto order = DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER;
	if (approximate) {
		auto strategy = AddStrategy(type, order, NEAREST_APPROX, "test_dist", 0);
		REQUIRE(duckdb_v2_index_strategy_set_approximate(strategy, true, nullptr) == DUCKDB_V2_ERROR_NONE);
		auto descending = AddStrategy(type, order, NEAREST_APPROX_DESC, "test_dist", 0);
		REQUIRE(duckdb_v2_index_strategy_set_approximate(descending, true, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_index_strategy_set_descending(descending, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	} else {
		AddStrategy(type, order, NEAREST_ASC, "test_dist", 0);
		auto descending = AddStrategy(type, order, NEAREST_DESC, "test_dist", 0);
		REQUIRE(duckdb_v2_index_strategy_set_descending(descending, true, nullptr) == DUCKDB_V2_ERROR_NONE);
		AddStrategy(type, order, NEAREST_KEY_SECOND, "test_dist", 1);
		AddStrategy(type, DUCKDB_V2_INDEX_STRATEGY_KIND_FILTER, NEAREST_EQUAL, "=", 0);
	}
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_index_type_destroy(&type);
}

// Creates `tbl` (k INTEGER, v INTEGER) with the keys 0 to 99 shuffled, v = 10 * k, a NULL key, and an index of the
// index type on k; and `plain`, a copy without the index.
void CreateNearestTables(EnvFixture &fx, const char *index_type) {
	ExecSQL(fx.conn, "CREATE TABLE tbl (k INTEGER, v INTEGER)");
	ExecSQL(fx.conn, "INSERT INTO tbl SELECT (i * 37) % 100, ((i * 37) % 100) * 10 FROM range(100) t(i)");
	ExecSQL(fx.conn, "INSERT INTO tbl VALUES (NULL, -1)");
	ExecSQL(fx.conn, "CREATE TABLE plain AS SELECT * FROM tbl");
	ExecSQL(fx.conn, std::string("CREATE INDEX nearest_idx ON tbl USING ") + index_type + " (k)");
}

struct NearestFixture {
	explicit NearestFixture(bool approximate = false) {
		RegisterTestDist(fx.conn);
		RegisterNearestType(fx, approximate ? "nearest_approx" : "nearest", record, approximate);
		CreateNearestTables(fx, approximate ? "nearest_approx" : "nearest");
	}

	EnvFixture fx;
	NearestRecord record;
};

// The first column of a query, an INTEGER, in result order; NULL is reported as INT32_MIN.
std::vector<int32_t> QueryInts(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	const auto rc = Query(conn, sql, &result, &err);
	std::string error;
	if (err) {
		const char *text = nullptr;
		idx_t length = 0;
		duckdb_v2_error_info_get_text(err, &text, &length);
		error = std::string(text, length);
		duckdb_v2_error_info_destroy(&err);
	}
	INFO(error);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	std::vector<int32_t> values;
	while (auto chunk = StepChunk(result)) {
		idx_t count = 0;
		duckdb_v2_data_chunk_get_size(chunk, &count, nullptr);
		duckdb_v2_vector_handle vector = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, nullptr);
		duckdb_v2_vector_view view {};
		duckdb_v2_vector_get_view(vector, &view, nullptr);
		for (idx_t i = 0; i < count; i++) {
			auto index = SelAt(view.sel, i);
			values.push_back(RowValid(view, index) ? static_cast<const int32_t *>(view.data)[index] : INT32_MIN);
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return values;
}

// Runs a query over `tbl` and the same query over `plain`, and returns the result of the first after checking that
// they are the same.
std::vector<int32_t> QueryBoth(duckdb_v2_connection_handle conn, const std::string &sql_over_tbl) {
	auto indexed = QueryInts(conn, sql_over_tbl);
	auto sql = sql_over_tbl;
	for (auto pos = sql.find(" tbl"); pos != std::string::npos; pos = sql.find(" tbl", pos)) {
		sql.replace(pos, 4, " plain");
	}
	REQUIRE(indexed == QueryInts(conn, sql));
	return indexed;
}

// Whether the EXPLAIN of a query mentions `needle`.
bool ExplainMentions(duckdb_v2_connection_handle conn, const std::string &sql, const std::string &needle) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, "EXPLAIN " + sql, &result) == DUCKDB_V2_ERROR_NONE);
	bool found = false;
	while (auto chunk = StepChunk(result)) {
		idx_t count = 0;
		duckdb_v2_data_chunk_get_size(chunk, &count, nullptr);
		duckdb_v2_vector_handle vector = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, 1, &vector, nullptr);
		duckdb_v2_vector_view view {};
		duckdb_v2_vector_get_view(vector, &view, nullptr);
		for (idx_t i = 0; i < count; i++) {
			auto bytes = static_cast<const duckdb_v2_bytes *>(view.data)[SelAt(view.sel, i)];
			if (std::string(Convert(bytes)).find(needle) != std::string::npos) {
				found = true;
			}
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return found;
}

} // namespace

TEST_CASE("V2 index type: an order strategy answers ORDER BY ... LIMIT", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	const std::string sql = "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 5";

	REQUIRE(ExplainMentions(conn, sql, "Index Order Scan"));
	REQUIRE(ExplainMentions(conn, sql, "nearest_idx"));
	REQUIRE(QueryBoth(conn, sql) == std::vector<int32_t> {420, 410, 430, 400, 440});
	REQUIRE(n.record.ordered_inits == 1);
	REQUIRE(n.record.strategy_id == NEAREST_ASC);
	REQUIRE(n.record.key_index == 0);
	REQUIRE(n.record.argument == 42);
	REQUIRE(n.record.has_limit);
	REQUIRE(n.record.limit == 5);
	REQUIRE(n.record.filter_key_count == 0);
	REQUIRE(n.record.order_count == 1);
	// The scan stopped once five rows passed, two batches of three.
	REQUIRE(n.record.scan_calls == 2);
	REQUIRE(n.record.produced_rows == 6);
	REQUIRE(n.record.scan_destroys == 1);

	// OFFSET adds to the rows the scan must find.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 2 OFFSET 3") ==
	        std::vector<int32_t> {400, 440});
	REQUIRE(n.record.limit == 5);

	// The key as the second argument matches the strategy declared for it.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(42, k) LIMIT 3") ==
	        std::vector<int32_t> {420, 430, 410});
	REQUIRE(n.record.strategy_id == NEAREST_KEY_SECOND);

	// Other columns and expressions ride along.
	REQUIRE(QueryBoth(conn, "SELECT v + 1 FROM tbl ORDER BY test_dist(k, 7) LIMIT 2") == std::vector<int32_t> {71, 61});
	REQUIRE(QueryBoth(conn, "SELECT v FROM (SELECT v, test_dist(k, 7) AS d FROM tbl) ORDER BY d LIMIT 2") ==
	        std::vector<int32_t> {70, 60});
}

TEST_CASE("V2 index type: an ordered scan in descending order", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 10) DESC LIMIT 3") ==
	        std::vector<int32_t> {990, 980, 970});
	REQUIRE(n.record.strategy_id == NEAREST_DESC);
	REQUIRE(n.record.ordered_inits == 1);
	// NULLS FIRST does not match: the row with a NULL key comes first and is not in the index.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 10) DESC NULLS FIRST LIMIT 3") ==
	        std::vector<int32_t> {-1, 990, 980});
	REQUIRE(n.record.ordered_inits == 1);
}

TEST_CASE("V2 index type: an ordered scan applies the filters of the table scan", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE v % 20 = 0 ORDER BY test_dist(k, 42) LIMIT 3") ==
	        std::vector<int32_t> {420, 400, 440});
	REQUIRE(n.record.ordered_inits == 1);
	// A filter on the key that matches a filter strategy arrives as a scan key too.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE k = 50 ORDER BY test_dist(k, 42) LIMIT 1") ==
	        std::vector<int32_t> {500});
	REQUIRE(n.record.ordered_inits == 2);
	REQUIRE(n.record.filter_key_count == 1);

	// A filter that keeps fewer rows than the limit exhausts the index: the table is scanned instead.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE v > 950 ORDER BY test_dist(k, 0) LIMIT 10") ==
	        std::vector<int32_t> {960, 970, 980, 990});
	REQUIRE(n.record.ordered_inits == 3);
	// A filter that only a table scan of the remaining rows can tell, e.g. one with a subquery, prevents the match.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE v IN (SELECT v FROM plain WHERE v < 30) "
	                        "ORDER BY test_dist(k, 42) LIMIT 2") == std::vector<int32_t> {20, 10});
	REQUIRE(n.record.ordered_inits == 3);
}

TEST_CASE("V2 index type: an ordered scan falls back for NULL keys and large limits", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	// k > rows: the index runs out, and the row with a NULL key comes last.
	auto all = QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 3) LIMIT 200");
	REQUIRE(all.size() == 101);
	REQUIRE(all.back() == -1);
	REQUIRE(n.record.ordered_inits == 1);
	REQUIRE(n.record.produced_rows == 100);
	// Exactly as many rows as the index holds.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 3) LIMIT 100").size() == 100);
	// A NULL argument: every value is NULL, and the index declines.
	REQUIRE(QueryInts(conn, "SELECT count(*)::INTEGER FROM (SELECT v FROM tbl ORDER BY test_dist(k, NULL) LIMIT 3)") ==
	        std::vector<int32_t> {3});
}

TEST_CASE("V2 index type: an ordered scan follows changes to the table", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	ExecSQL(conn, "DELETE FROM tbl WHERE k = 42");
	ExecSQL(conn, "DELETE FROM plain WHERE k = 42");
	ExecSQL(conn, "UPDATE tbl SET v = 5 WHERE k = 41");
	ExecSQL(conn, "UPDATE plain SET v = 5 WHERE k = 41");
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 3") ==
	        std::vector<int32_t> {5, 430, 400});

	// Rows the transaction added are scanned as well.
	ExecSQL(conn, "BEGIN");
	ExecSQL(conn, "INSERT INTO tbl VALUES (42, 7)");
	ExecSQL(conn, "INSERT INTO plain VALUES (42, 7)");
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 3") == std::vector<int32_t> {7, 5, 430});
	ExecSQL(conn, "ROLLBACK");
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 1") == std::vector<int32_t> {5});
}

TEST_CASE("V2 index type: min_by and max_by with k use an order strategy", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	REQUIRE(QueryBoth(conn, "SELECT unnest(min_by(v, test_dist(k, 42), 3)) FROM tbl") ==
	        std::vector<int32_t> {420, 410, 430});
	REQUIRE(n.record.ordered_inits == 1);
	REQUIRE(n.record.limit == 3);
	REQUIRE(QueryBoth(conn, "SELECT unnest(arg_max(v, test_dist(k, 10), 2)) FROM tbl") ==
	        std::vector<int32_t> {990, 980});
	REQUIRE(n.record.strategy_id == NEAREST_DESC);
	REQUIRE(QueryBoth(conn, "SELECT min_by(v, test_dist(k, 42)) FROM tbl") == std::vector<int32_t> {420});
	REQUIRE(n.record.limit == 1);
	REQUIRE(n.record.ordered_inits == 3);
	// With GROUP BY, or two different orders, the aggregate does not match.
	REQUIRE(QueryBoth(conn, "SELECT min_by(v, test_dist(k, 42)) FROM tbl GROUP BY v > 500 ORDER BY 1") ==
	        std::vector<int32_t> {420, 510});
	REQUIRE(QueryBoth(conn, "SELECT min_by(v, test_dist(k, 42)) + max_by(v, test_dist(k, 10)) FROM tbl") ==
	        std::vector<int32_t> {1410});
	REQUIRE(n.record.ordered_inits == 3);
}

TEST_CASE("V2 index type: an ordered scan in a prepared statement", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	ExecSQL(conn, "PREPARE nearest_query AS SELECT v FROM tbl ORDER BY test_dist(k, $1) LIMIT 2");
	ExecSQL(conn, "PREPARE plain_query AS SELECT v FROM plain ORDER BY test_dist(k, $1) LIMIT 2");
	for (int32_t q : {42, 3, 99}) {
		auto indexed = QueryInts(conn, "EXECUTE nearest_query(" + std::to_string(q) + ")");
		REQUIRE(indexed == QueryInts(conn, "EXECUTE plain_query(" + std::to_string(q) + ")"));
		REQUIRE(n.record.argument == q);
	}
	REQUIRE(n.record.ordered_inits == 3);
}

TEST_CASE("V2 index type: what an ordered scan does not match", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	// Two order keys, a non-constant argument, another function, no limit.
	QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42), v LIMIT 3");
	QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, v) LIMIT 3");
	QueryBoth(conn, "SELECT v FROM tbl ORDER BY abs(k - 42) LIMIT 3");
	REQUIRE(QueryBoth(conn, "SELECT count(*)::INTEGER FROM (SELECT v FROM tbl ORDER BY test_dist(k, 42))") ==
	        std::vector<int32_t> {101});
	// A join between the top-k and the table.
	QueryBoth(conn, "SELECT t.v FROM tbl t JOIN plain p USING (k) ORDER BY test_dist(t.k, 42) LIMIT 3");
	REQUIRE(n.record.ordered_inits == 0);
	REQUIRE_FALSE(ExplainMentions(conn, "SELECT v FROM tbl ORDER BY abs(k - 42) LIMIT 3", "Index Order Scan"));

	// The optimizer rule can be disabled.
	ExecSQL(conn, "SET disabled_optimizers = 'index_order_scan'");
	REQUIRE_FALSE(ExplainMentions(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 3", "Index Order Scan"));
	QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 3");
	REQUIRE(n.record.ordered_inits == 0);
}

TEST_CASE("V2 index type: an ordered scan that declines, fails or exceeds its row limit", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	const std::string sql = "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 4";
	n.record.decline = true;
	QueryBoth(conn, sql);
	REQUIRE(n.record.ordered_inits == 1);
	REQUIRE(n.record.scan_calls == 0);
	n.record.decline = false;

	// Abandoned once it produced more distinct row ids than its row limit.
	n.record.row_limit = 2;
	QueryBoth(conn, sql);
	REQUIRE(n.record.ordered_inits == 2);
	REQUIRE(n.record.scan_calls == 1);
	REQUIRE(n.record.scan_destroys == 1);
	n.record.row_limit = 0;

	n.record.fail_scan = true;
	REQUIRE(RunSql(conn, sql) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(n.record.scan_destroys == 2);
}

TEST_CASE("V2 index type: an ordered scan with the row filter of the table scan", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	n.record.request_row_filter = true;
	const std::string filtered = "SELECT v FROM tbl WHERE v % 40 = 0 ORDER BY test_dist(k, 42) LIMIT 3";
	// 25 rows pass: the scan produces only those, and one batch holds the result.
	REQUIRE(QueryBoth(conn, filtered) == std::vector<int32_t> {400, 440, 360});
	REQUIRE(n.record.ordered_inits == 1);
	REQUIRE(n.record.scan_calls == 1);
	REQUIRE(n.record.row_filter_scans == 1);
	REQUIRE(n.record.row_filter.size() == 25);
	REQUIRE(std::is_sorted(n.record.row_filter.begin(), n.record.row_filter.end()));
	REQUIRE(std::adjacent_find(n.record.row_filter.begin(), n.record.row_filter.end()) == n.record.row_filter.end());
	REQUIRE(QueryBoth(conn, "SELECT unnest(min_by(v, test_dist(k, 42), 3)) FROM tbl WHERE v % 40 = 0") ==
	        std::vector<int32_t> {400, 440, 360});
	REQUIRE(n.record.row_filter_scans == 2);

	// Without filters there is no row filter.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 3") ==
	        std::vector<int32_t> {420, 410, 430});
	REQUIRE(n.record.ordered_inits == 3);
	REQUIRE(n.record.row_filter_scans == 2);

	// No more rows pass than the query needs: they are the result, and the index is not scanned.
	const auto scan_calls = n.record.scan_calls;
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE v > 950 ORDER BY test_dist(k, 0) LIMIT 10") ==
	        std::vector<int32_t> {960, 970, 980, 990});
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE v = 5 ORDER BY test_dist(k, 0) LIMIT 10").empty());
	REQUIRE(n.record.ordered_inits == 5);
	REQUIRE(n.record.scan_calls == scan_calls);

	// A deleted row is not in the row filter; a row the transaction added is scanned with the table.
	ExecSQL(conn, "DELETE FROM tbl WHERE k = 40");
	ExecSQL(conn, "DELETE FROM plain WHERE k = 40");
	ExecSQL(conn, "BEGIN");
	ExecSQL(conn, "INSERT INTO tbl VALUES (41, 400)");
	ExecSQL(conn, "INSERT INTO plain VALUES (41, 400)");
	REQUIRE(QueryBoth(conn, filtered) == std::vector<int32_t> {400, 440, 360});
	REQUIRE(n.record.row_filter.size() == 24);
	ExecSQL(conn, "ROLLBACK");
	REQUIRE(QueryBoth(conn, filtered) == std::vector<int32_t> {440, 360, 480});

	// Without the request, the scan runs as before.
	n.record.request_row_filter = false;
	const auto row_filter_scans = n.record.row_filter_scans;
	REQUIRE(QueryBoth(conn, filtered) == std::vector<int32_t> {440, 360, 480});
	REQUIRE(n.record.row_filter_scans == row_filter_scans);
}

TEST_CASE("V2 index type: what the row filter refuses", "[capi_v2][index_type]") {
	REQUIRE(duckdb_v2_index_scan_init_info_request_row_filter(nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	const int64_t *row_ids = nullptr;
	idx_t count = 0;
	bool present = false;
	REQUIRE(duckdb_v2_index_scan_info_get_row_filter(nullptr, &row_ids, &count, &present, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 index type: an approximate order strategy", "[capi_v2][index_type]") {
	NearestFixture n(true);
	auto &conn = n.fx.conn;
	// The index leaves out the nearest row: the query ranks the rows it gets.
	n.record.skip_best = true;
	const std::string sql = "SELECT v FROM tbl ORDER BY test_dist(k, 42) LIMIT 3";
	REQUIRE(ExplainMentions(conn, sql, "(approximate)"));
	REQUIRE(QueryInts(conn, sql) == std::vector<int32_t> {410, 430, 400});
	REQUIRE(n.record.strategy_id == NEAREST_APPROX);

	// Approximate strategies also match the reversed spellings.
	REQUIRE(QueryInts(conn, "SELECT v FROM tbl ORDER BY -test_dist(k, 42) DESC LIMIT 3") ==
	        std::vector<int32_t> {410, 430, 400});
	REQUIRE(QueryInts(conn, "SELECT v FROM tbl ORDER BY 100 - test_dist(k, 42) DESC LIMIT 3") ==
	        std::vector<int32_t> {410, 430, 400});
	REQUIRE(QueryInts(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) + 1 LIMIT 3") ==
	        std::vector<int32_t> {410, 430, 400});
	REQUIRE(n.record.ordered_inits == 4);
	REQUIRE(n.record.strategy_id == NEAREST_APPROX);

	// A distance spelt as "c - similarity" in ascending order is the similarity in descending order, as
	// "1 - array_cosine_similarity(a, b)" spells a cosine distance: it matches the descending strategy.
	REQUIRE(QueryInts(conn, "SELECT v FROM tbl ORDER BY 1 - test_dist(k, 42) LIMIT 2") ==
	        std::vector<int32_t> {980, 970});
	REQUIRE(n.record.strategy_id == NEAREST_APPROX_DESC);
	REQUIRE(QueryInts(conn, "SELECT v FROM tbl ORDER BY -test_dist(k, 42) LIMIT 2") == std::vector<int32_t> {980, 970});
	REQUIRE(n.record.ordered_inits == 6);

	// Turned off, the query is exact.
	ExecSQL(conn, "SET enable_approximate_index_scan = false");
	REQUIRE_FALSE(ExplainMentions(conn, sql, "Index Order Scan"));
	REQUIRE(QueryBoth(conn, sql) == std::vector<int32_t> {420, 410, 430});
	REQUIRE(n.record.ordered_inits == 6);
	// Also for a statement prepared while it was on.
	ExecSQL(conn, "SET enable_approximate_index_scan = true");
	ExecSQL(conn, "PREPARE approx_query AS " + sql);
	ExecSQL(conn, "SET enable_approximate_index_scan = false");
	REQUIRE(QueryInts(conn, "EXECUTE approx_query") == std::vector<int32_t> {420, 410, 430});
	REQUIRE(n.record.ordered_inits == 6);
}

TEST_CASE("V2 index type: exact strategies do not match reversed spellings", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	// "x + c" orders as x; "-x" and "c - x" are only exact up to NaN.
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl ORDER BY test_dist(k, 42) + 1 LIMIT 3") ==
	        std::vector<int32_t> {420, 410, 430});
	REQUIRE(n.record.ordered_inits == 1);
	QueryBoth(conn, "SELECT v FROM tbl ORDER BY -test_dist(k, 42) DESC LIMIT 3");
	QueryBoth(conn, "SELECT v FROM tbl ORDER BY 100 - test_dist(k, 42) DESC LIMIT 3");
	REQUIRE(n.record.ordered_inits == 1);
}

TEST_CASE("V2 index type: what order strategies refuse", "[capi_v2][index_type]") {
	EnvFixture fx;
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto filter = AddStrategy(type, DUCKDB_V2_INDEX_STRATEGY_KIND_FILTER, 1, "=", 0);
	REQUIRE(duckdb_v2_index_strategy_set_descending(filter, true, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_strategy_set_approximate(filter, true, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_strategy_set_descending(nullptr, true, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_strategy_set_approximate(nullptr, true, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_scan_keys_handle order = nullptr;
	REQUIRE(duckdb_v2_index_scan_init_info_get_order(nullptr, &order, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	idx_t limit = 0;
	bool has_limit = false;
	REQUIRE(duckdb_v2_index_scan_init_info_get_limit(nullptr, &limit, &has_limit, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_type_destroy(&type);

	// Two order strategies for the same function and direction.
	NearestRecord record;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *name = "nearest_twice";
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_create_callback(type, NearestCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_append_callback(type, NearestAppend, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_delete_callback(type, NearestDelete, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_clear_callback(type, NearestClear, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_scan_init_callback(type, NearestScanInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_scan_callback(type, NearestScan, nullptr) == DUCKDB_V2_ERROR_NONE);
	AddStrategy(type, DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER, 1, "test_dist", 0);
	auto second = AddStrategy(type, DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER, 2, "test_dist", 0);
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// In the other direction it is another strategy.
	REQUIRE(duckdb_v2_index_strategy_set_descending(second, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_index_type_destroy(&type);
}

TEST_CASE("V2 index type: a scan of filters has no order and no limit", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE k = 5") == std::vector<int32_t> {50});
	REQUIRE(n.record.filter_inits == 1);
	REQUIRE_FALSE(n.record.filter_has_order);
	REQUIRE_FALSE(n.record.filter_has_limit);
}

// ---------------------------------------------------------------------------
// The order strategy per row of another input: a LATERAL top-k, or a min_by
// with k grouped by the columns of the outer side, becomes an index order join.
// ---------------------------------------------------------------------------

namespace {

// `q` (id, x): the outer rows, with a repeated and a NULL x. One thread, as the record is not synchronised.
void CreateOuterTable(duckdb_v2_connection_handle conn) {
	ExecSQL(conn, "SET threads = 1");
	ExecSQL(conn, "CREATE TABLE q AS SELECT * FROM (VALUES (1, 42), (2, 7), (3, 42), (4, 98)) t(id, x)");
}

std::string Lateral(const std::string &inner) {
	return "SELECT q.id * 10000 + s.v FROM q, LATERAL (" + inner + ") s ORDER BY 1";
}

} // namespace

TEST_CASE("V2 index type: an order strategy answers a LATERAL top-k per row", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	CreateOuterTable(conn);
	const auto sql = Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x) LIMIT 2");
	REQUIRE(ExplainMentions(conn, sql, "Index Order Join"));
	REQUIRE(ExplainMentions(conn, sql, "nearest_idx"));
	REQUIRE(QueryBoth(conn, sql) == std::vector<int32_t> {10410, 10420, 20060, 20070, 30410, 30420, 40970, 40980});
	// one ordered scan per distinct outer value, each asked for the limit
	REQUIRE(n.record.ordered_inits == 3);
	REQUIRE(n.record.limit == 2);
	REQUIRE(n.record.order_count == 1);

	// LIMIT 1, the key as the second argument, an expression of the outer side, and descending order
	REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x) LIMIT 1")) ==
	        std::vector<int32_t> {10420, 20070, 30420, 40980});
	REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl ORDER BY test_dist(q.x, k) LIMIT 1")) ==
	        std::vector<int32_t> {10420, 20070, 30420, 40980});
	REQUIRE(n.record.strategy_id == NEAREST_KEY_SECOND);
	REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x + q.id) LIMIT 1")) ==
	        std::vector<int32_t> {10430, 20090, 30450, 40990});
	const auto descending = Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x) DESC LIMIT 1");
	REQUIRE(ExplainMentions(conn, descending, "Index Order Join"));
	REQUIRE(QueryBoth(conn, descending) == std::vector<int32_t> {10990, 20990, 30990, 40000});
	REQUIRE(n.record.strategy_id == NEAREST_DESC);

	// both plans of the dependent join
	ExecSQL(conn, "SET delim_join_as_cte = false");
	REQUIRE(ExplainMentions(conn, sql, "Index Order Join"));
	REQUIRE(QueryBoth(conn, sql) == std::vector<int32_t> {10410, 10420, 20060, 20070, 30410, 30420, 40970, 40980});
	ExecSQL(conn, "RESET delim_join_as_cte");

	// min_by with k grouped by the outer side
	const auto grouped = "SELECT q.id * 10000 + list_sum(min_by(v, test_dist(k, q.x), 3))::INTEGER FROM q, tbl "
	                     "GROUP BY q.id ORDER BY 1";
	REQUIRE(ExplainMentions(conn, grouped, "Index Order Join"));
	REQUIRE(QueryBoth(conn, grouped) == std::vector<int32_t> {11260, 20210, 31260, 42940});

	// turned off with the ordered scan
	ExecSQL(conn, "SET disabled_optimizers = 'index_order_scan'");
	REQUIRE_FALSE(ExplainMentions(conn, sql, "Index Order Join"));
	ExecSQL(conn, "RESET disabled_optimizers");
}

TEST_CASE("V2 index type: an index order join falls back to scanning the table", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	CreateOuterTable(conn);

	// the filters of the inner table, with and without the row filter
	for (bool row_filter : {false, true}) {
		n.record.request_row_filter = row_filter;
		REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl WHERE v % 20 = 0 ORDER BY test_dist(k, q.x) LIMIT 2")) ==
		        std::vector<int32_t> {10400, 10420, 20060, 20080, 30400, 30420, 40960, 40980});
	}
	n.record.request_row_filter = false;

	// fewer rows in the index pass than the limit: every outer row scans the table, the row with a NULL key included
	const auto inits = n.record.ordered_inits;
	const auto few = Lateral("SELECT v FROM tbl WHERE v > 950 OR k IS NULL ORDER BY test_dist(k, q.x) LIMIT 10");
	REQUIRE(ExplainMentions(conn, few, "Index Order Join"));
	REQUIRE(QueryBoth(conn, few).size() == 20);
	REQUIRE(n.record.ordered_inits == inits + 3);
	REQUIRE(QueryBoth(conn, "SELECT count(*)::INTEGER FROM q, LATERAL (SELECT v FROM tbl WHERE v > 950 OR k IS NULL "
	                        "ORDER BY test_dist(k, q.x) LIMIT 10) s WHERE s.v = -1") == std::vector<int32_t> {4});

	// a NULL outer value: every row of the table ranks the same, the index is not asked
	ExecSQL(conn, "INSERT INTO q VALUES (5, NULL)");
	const auto null_inits = n.record.ordered_inits;
	const auto with_null = "SELECT count(*)::INTEGER FROM q, LATERAL (SELECT v FROM tbl ORDER BY test_dist(k, q.x) "
	                       "LIMIT 2) s";
	REQUIRE(ExplainMentions(conn, with_null, "Index Order Join"));
	REQUIRE(QueryInts(conn, with_null) == std::vector<int32_t> {10});
	REQUIRE(n.record.ordered_inits == null_inits + 3);
	ExecSQL(conn, "DELETE FROM q WHERE id = 5");

	// declined scans
	n.record.decline = true;
	REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x) LIMIT 2")) ==
	        std::vector<int32_t> {10410, 10420, 20060, 20070, 30410, 30420, 40970, 40980});
	n.record.decline = false;

	// rows the transaction added or deleted
	ExecSQL(conn, "BEGIN");
	ExecSQL(conn, "INSERT INTO tbl VALUES (42, 4242), (7, 707)");
	ExecSQL(conn, "INSERT INTO plain VALUES (42, 4242), (7, 707)");
	ExecSQL(conn, "DELETE FROM tbl WHERE k = 98");
	ExecSQL(conn, "DELETE FROM plain WHERE k = 98");
	REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x) LIMIT 2")) ==
	        std::vector<int32_t> {10420, 14242, 20070, 20707, 30420, 34242, 40970, 40990});
	ExecSQL(conn, "ROLLBACK");
	ExecSQL(conn, "BEGIN");
	ExecSQL(conn, "DELETE FROM tbl WHERE k = 42");
	ExecSQL(conn, "DELETE FROM plain WHERE k = 42");
	REQUIRE(QueryBoth(conn, Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x) LIMIT 2")) ==
	        std::vector<int32_t> {10410, 10430, 20060, 20070, 30410, 30430, 40970, 40980});
	ExecSQL(conn, "ROLLBACK");
}

TEST_CASE("V2 index type: what an index order join does not match", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	CreateOuterTable(conn);
	// a condition between the sides other than the order
	const auto correlated = Lateral("SELECT v FROM tbl WHERE v > q.id * 100 ORDER BY test_dist(k, q.x) LIMIT 2");
	REQUIRE_FALSE(ExplainMentions(conn, correlated, "Index Order Join"));
	REQUIRE(QueryBoth(conn, correlated) ==
	        std::vector<int32_t> {10410, 10420, 20210, 20220, 30410, 30420, 40970, 40980});
	// groups that read the inner side
	const auto inner_groups = "SELECT list_sum(min_by(v, test_dist(k, q.x), 2))::INTEGER FROM q, tbl GROUP BY v % 2 "
	                          "ORDER BY 1";
	REQUIRE_FALSE(ExplainMentions(conn, inner_groups, "Index Order Join"));
	// an order that reads the inner side elsewhere than the key
	const auto other_column = Lateral("SELECT v FROM tbl ORDER BY test_dist(k, q.x + v) LIMIT 1");
	REQUIRE_FALSE(ExplainMentions(conn, other_column, "Index Order Join"));
	// the join function cannot be called
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(Query(conn, "SELECT * FROM index_order_join()", &result, &err) != DUCKDB_V2_ERROR_NONE);
	const char *text = nullptr;
	idx_t length = 0;
	duckdb_v2_error_info_get_text(err, &text, &length);
	REQUIRE(std::string(text, length).find("Cannot call function") != std::string::npos);
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_result_destroy(&result);
}

TEST_CASE("V2 index type: an ordered scan with a long IN list", "[capi_v2][index_type]") {
	NearestFixture n;
	auto &conn = n.fx.conn;
	// a long IN list of constants becomes a SEMI join with the constants: the scan applies it as a filter
	const std::string in_list = "v IN (400, 410, 430, 440, 450, 460, 470, 480, 490, 500, 10, NULL, 400)";
	const auto sql = "SELECT v FROM tbl WHERE " + in_list + " ORDER BY test_dist(k, 42) LIMIT 3";
	REQUIRE(ExplainMentions(conn, sql, "Index Order Scan"));
	REQUIRE(QueryBoth(conn, sql) == std::vector<int32_t> {410, 430, 400});
	REQUIRE(n.record.ordered_inits == 1);
	REQUIRE(QueryBoth(conn, "SELECT unnest(min_by(v, test_dist(k, 42), 2)) FROM tbl WHERE " + in_list) ==
	        std::vector<int32_t> {410, 430});
	REQUIRE(n.record.ordered_inits == 2);
	// fewer rows match than the limit: the table is scanned
	REQUIRE(QueryBoth(conn, "SELECT v FROM tbl WHERE " + in_list + " ORDER BY test_dist(k, 42) LIMIT 20").size() == 11);
}

} // namespace test_capi_v2
