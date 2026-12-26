#include "test_capi_v2.hpp"

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 aggregate window callbacks. win_sum(BIGINT) -> BIGINT is a sum that a
// framed window computes from prefix sums over the partition: the window init
// callback builds them as the shared state, and the window callback reads the
// frames from them. Update and finalize compute the same sum for GROUP BY and
// for the windows that cannot use the callbacks. The results are compared with
// the built-in sum over the same windows.
//
// Callbacks avoid Catch assertions: they report failures through the error
// slot, and the query error is asserted on.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

std::atomic<int> win_init_runs {0};
std::atomic<int> win_window_runs {0};
std::atomic<int> win_shared_created {0};
std::atomic<int> win_shared_destroyed {0};
std::atomic<int> win_local_created {0};
std::atomic<int> win_local_destroyed {0};

void WinResetCounters() {
	win_init_runs = 0;
	win_window_runs = 0;
	win_shared_created = 0;
	win_shared_destroyed = 0;
	win_local_created = 0;
	win_local_destroyed = 0;
}

void WinFail(duckdb_v2_error_info_handle *err, std::string_view message) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, message.data(), message.size());
}

struct WinSumState {
	int64_t sum;
	int64_t count;
};

void WinSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(WinSumState), err);
}

void WinInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<WinSumState *>(states[i]) = {0, 0};
	}
}

void WinUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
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
		auto &state = *static_cast<WinSumState *>(states[i]);
		state.sum += data[idx];
		state.count++;
	}
}

void WinCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	void **sources = nullptr;
	void **targets = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_combine_get_sources(info, &sources, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_targets(info, &targets, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		auto &source = *static_cast<const WinSumState *>(sources[i]);
		auto &target = *static_cast<WinSumState *>(targets[i]);
		target.sum += source.sum;
		target.count += source.count;
	}
}

void WinFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	idx_t offset = 0;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_aggregate_function_finalize_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result_offset(info, &offset, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	void *raw = nullptr;
	uint64_t *validity = nullptr;
	if (duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_flat_get_validity_mutable(result, &validity, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		const auto &state = *static_cast<const WinSumState *>(states[i]);
		const auto row = offset + i;
		if (state.count == 0) {
			validity[row / 64] &= ~(uint64_t(1) << (row % 64));
		} else {
			static_cast<int64_t *>(raw)[row] = state.sum;
		}
	}
}

// The shared state: prefix sums and counts of the valid rows that pass the FILTER, n + 1 entries each
struct WinPrefix {
	std::vector<int64_t> sums;
	std::vector<int64_t> counts;
};

void WinDestroyPrefix(void *ptr) {
	win_shared_destroyed++;
	delete static_cast<WinPrefix *>(ptr);
}

// The local state: how many rows this thread computed
struct WinLocal {
	idx_t rows = 0;
};

void WinDestroyLocal(void *ptr) {
	win_local_destroyed++;
	delete static_cast<WinLocal *>(ptr);
}

bool WinRowPasses(const duckdb_v2_window_partition_info &info, idx_t row) {
	return !info.filter || ((info.filter[row / 64] >> (row % 64)) & 1) != 0;
}

// Reads row `row` of argument 0; false when it is NULL
bool WinReadRow(duckdb_v2_window_partition_handle partition, idx_t row, int64_t &value,
                duckdb_v2_error_info_handle *err, bool &failed) {
	duckdb_v2_vector_handle vector = nullptr;
	idx_t chunk_start = 0;
	idx_t chunk_count = 0;
	if (duckdb_v2_window_partition_get_input(partition, 0, row, &vector, &chunk_start, &chunk_count, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		failed = true;
		return false;
	}
	if (row < chunk_start || row >= chunk_start + chunk_count) {
		WinFail(err, "the input vector does not cover the row");
		failed = true;
		return false;
	}
	duckdb_v2_vector_view view {};
	if (duckdb_v2_vector_get_view(vector, &view, err) != DUCKDB_V2_ERROR_NONE) {
		failed = true;
		return false;
	}
	const auto idx = SelAt(view.sel, row - chunk_start);
	if (!RowValid(view, idx)) {
		return false;
	}
	value = static_cast<const int64_t *>(view.data)[idx];
	return true;
}

void WinWindowInit(duckdb_v2_aggregate_function_window_init_info_handle info, duckdb_v2_context_handle,
                   duckdb_v2_error_info_handle *err) {
	win_init_runs++;
	duckdb_v2_window_partition_handle partition = nullptr;
	duckdb_v2_window_partition_info partition_info {};
	if (duckdb_v2_aggregate_function_window_init_get_partition(info, &partition, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_partition_get_info(partition, &partition_info, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	// The arena lives as long as the shared state
	duckdb_v2_arena_handle arena = nullptr;
	uint8_t *scratch = nullptr;
	if (duckdb_v2_aggregate_function_window_init_get_arena(info, &arena, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_arena_allocate(arena, 64, &scratch, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::memset(scratch, 0, 64);

	auto prefix = new WinPrefix();
	const auto n = partition_info.row_count;
	prefix->sums.resize(n + 1, 0);
	prefix->counts.resize(n + 1, 0);
	for (idx_t row = 0; row < n; row++) {
		int64_t value = 0;
		bool failed = false;
		const bool valid = WinRowPasses(partition_info, row) && WinReadRow(partition, row, value, err, failed);
		if (failed) {
			delete prefix;
			return;
		}
		prefix->sums[row + 1] = prefix->sums[row] + (valid ? value : 0);
		prefix->counts[row + 1] = prefix->counts[row] + (valid ? 1 : 0);
	}
	win_shared_created++;
	duckdb_v2_opaque state = {prefix, WinDestroyPrefix, nullptr};
	duckdb_v2_aggregate_function_window_init_set_shared_state(info, &state, err);
}

void WinWindow(duckdb_v2_aggregate_function_window_info_handle info, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	win_window_runs++;
	duckdb_v2_window_partition_handle partition = nullptr;
	duckdb_v2_window_partition_info partition_info {};
	const void *shared = nullptr;
	idx_t first_row = 0;
	idx_t row_count = 0;
	const duckdb_v2_window_frame *frames = nullptr;
	idx_t frames_per_row = 0;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_aggregate_function_window_get_partition(info, &partition, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_partition_get_info(partition, &partition_info, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_window_get_shared_state(info, &shared, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_window_get_rows(info, &first_row, &row_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_window_get_frames(info, &frames, &frames_per_row, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_window_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (frames_per_row < 1 || frames_per_row > 3 || first_row + row_count > partition_info.row_count) {
		WinFail(err, "unexpected frames or rows");
		return;
	}

	// The local state carries over from one call to the next
	void *local_ptr = nullptr;
	if (duckdb_v2_aggregate_function_window_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!local_ptr) {
		auto local = new WinLocal();
		win_local_created++;
		duckdb_v2_opaque opaque = {local, WinDestroyLocal, nullptr};
		if (duckdb_v2_aggregate_function_window_set_local_state(info, &opaque, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		if (duckdb_v2_aggregate_function_window_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		if (local_ptr != local) {
			WinFail(err, "the local state did not read back");
			return;
		}
	}
	static_cast<WinLocal *>(local_ptr)->rows += row_count;
	duckdb_v2_arena_handle arena = nullptr;
	if (duckdb_v2_aggregate_function_window_get_arena(info, &arena, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}

	void *raw = nullptr;
	if (duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto *out = static_cast<int64_t *>(raw);
	const auto *prefix = static_cast<const WinPrefix *>(shared);
	for (idx_t i = 0; i < row_count; i++) {
		int64_t sum = 0;
		int64_t count = 0;
		idx_t previous_end = 0;
		for (idx_t f = 0; f < frames_per_row; f++) {
			const auto &frame = frames[i * frames_per_row + f];
			if (frame.start > frame.end || frame.end > partition_info.row_count ||
			    (frame.start < frame.end && frame.start < previous_end)) {
				WinFail(err, "frames are not ascending and disjoint");
				return;
			}
			if (frame.start < frame.end) {
				previous_end = frame.end;
			}
			if (prefix) {
				sum += prefix->sums[frame.end] - prefix->sums[frame.start];
				count += prefix->counts[frame.end] - prefix->counts[frame.start];
				continue;
			}
			// Without the shared state, read the frame row by row
			for (idx_t row = frame.start; row < frame.end; row++) {
				int64_t value = 0;
				bool failed = false;
				if (!WinRowPasses(partition_info, row)) {
					continue;
				}
				if (WinReadRow(partition, row, value, err, failed)) {
					sum += value;
					count++;
				}
				if (failed) {
					return;
				}
			}
		}
		if (count == 0) {
			// The result is sized to the rows of the call, so row i can be set NULL
			if (duckdb_v2_vector_set_null(result, i, err) != DUCKDB_V2_ERROR_NONE) {
				return;
			}
		} else {
			out[i] = sum;
		}
	}
}

void WinFailingWindow(duckdb_v2_aggregate_function_window_info_handle, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	WinFail(err, "window callback failed on purpose");
}

void WinFailingInit(duckdb_v2_aggregate_function_window_init_info_handle, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	WinFail(err, "window init callback failed on purpose");
}

// Reads the partition's out-of-range rows and arguments, which must be refused
void WinProbingWindow(duckdb_v2_aggregate_function_window_info_handle info, duckdb_v2_context_handle context,
                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_window_partition_handle partition = nullptr;
	duckdb_v2_window_partition_info partition_info {};
	if (duckdb_v2_aggregate_function_window_get_partition(info, &partition, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_partition_get_info(partition, &partition_info, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_handle vector = nullptr;
	if (duckdb_v2_window_partition_get_input(partition, 1, 0, &vector, nullptr, nullptr, nullptr) !=
	        DUCKDB_V2_ERROR_INPUT_INVALID ||
	    duckdb_v2_window_partition_get_input(partition, 0, partition_info.row_count, &vector, nullptr, nullptr,
	                                         nullptr) != DUCKDB_V2_ERROR_INPUT_INVALID ||
	    vector != nullptr) {
		WinFail(err, "an out-of-range read was not refused");
		return;
	}
	WinWindow(info, context, err);
}

duckdb_v2_aggregate_function_handle WinMakeSum(EnvFixture &fx, std::string_view name) {
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, bigint, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, WinSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, WinInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, WinUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, WinCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, WinFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&bigint);
	return function;
}

void WinRegister(EnvFixture &fx, duckdb_v2_aggregate_function_handle function) {
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
}

void WinRegisterSums(EnvFixture &fx) {
	auto with_init = WinMakeSum(fx, "win_sum");
	REQUIRE(duckdb_v2_aggregate_function_set_window_init_callback(with_init, WinWindowInit, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_window_callback(with_init, WinWindow, nullptr) == DUCKDB_V2_ERROR_NONE);
	WinRegister(fx, with_init);

	auto without_init = WinMakeSum(fx, "win_sum_scan");
	REQUIRE(duckdb_v2_aggregate_function_set_window_callback(without_init, WinProbingWindow, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	WinRegister(fx, without_init);

	ExecSQL(fx.conn, "CREATE TABLE win_t AS SELECT r AS i, r % 7 AS p, r % 100 AS o, "
	                 "CASE WHEN r % 5 = 0 THEN NULL ELSE (r * 37) % 101 END::BIGINT AS v FROM range(5000) t(r)");
}

// How many rows of `window` the aggregate `name` computes differently from the built-in sum
int64_t WinMismatches(EnvFixture &fx, const std::string &name, const std::string &window, const std::string &args = "v",
                      const std::string &filter = "") {
	const std::string filter_clause = filter.empty() ? "" : " FILTER (WHERE " + filter + ")";
	const auto sql = "SELECT count(*) FROM (SELECT " + name + "(" + args + ")" + filter_clause + " OVER w AS a, sum(" +
	                 args + ")" + filter_clause + " OVER w AS b FROM win_t WINDOW w AS (" + window +
	                 ")) WHERE a IS DISTINCT FROM b";
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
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

// Runs a query that must fail, and returns its error text
std::string WinQueryError(EnvFixture &fx, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(fx.conn, sql, &result, &err);
	// Execution is lazy: the failure surfaces while stepping
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE && status != DUCKDB_V2_RESULT_STEP_STATUS_FINISHED) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	duckdb_v2_result_destroy(&result);
	std::string text;
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		const char *message = nullptr;
		idx_t length = 0;
		duckdb_v2_error_info_get_text(err, &message, &length);
		text.assign(message ? message : "", length);
	}
	duckdb_v2_error_info_destroy(&err);
	return text;
}

const char *const WIN_FRAMES[] = {
    "PARTITION BY p ORDER BY i ROWS BETWEEN 3 PRECEDING AND 2 FOLLOWING",
    "PARTITION BY p ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW",
    "ORDER BY i ROWS BETWEEN 50 PRECEDING AND 50 FOLLOWING",
    "PARTITION BY p ORDER BY o RANGE BETWEEN 2 PRECEDING AND 1 FOLLOWING",
    "PARTITION BY p ORDER BY o GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW",
    "PARTITION BY p ORDER BY o ROWS BETWEEN 4 PRECEDING AND 4 FOLLOWING EXCLUDE CURRENT ROW",
    "PARTITION BY p ORDER BY o RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING EXCLUDE GROUP",
    "PARTITION BY p ORDER BY o RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING EXCLUDE TIES",
    "PARTITION BY p ORDER BY i ROWS BETWEEN 1 FOLLOWING AND 3 FOLLOWING",
};

} // namespace

TEST_CASE("V2 aggregate window: callbacks match the built-in over frames", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	WinRegisterSums(fx);

	for (const auto *frame : WIN_FRAMES) {
		INFO(frame);
		WinResetCounters();
		REQUIRE(WinMismatches(fx, "win_sum", frame) == 0);
		// The window ran the callbacks, once init per partition, and destroyed every state it created
		REQUIRE(win_window_runs > 0);
		REQUIRE(win_init_runs > 0);
		REQUIRE(win_shared_created == win_init_runs);
		REQUIRE(win_shared_destroyed == win_shared_created);
		REQUIRE(win_local_created > 0);
		REQUIRE(win_local_destroyed == win_local_created);

		// Without init, the window callback reads each frame through the partition's cursors
		WinResetCounters();
		REQUIRE(WinMismatches(fx, "win_sum_scan", frame) == 0);
		REQUIRE(win_window_runs > 0);
		REQUIRE(win_init_runs == 0);

		// FILTER: the callbacks skip the rows the partition's filter excludes
		WinResetCounters();
		REQUIRE(WinMismatches(fx, "win_sum", frame, "v", "i % 3 <> 0") == 0);
		REQUIRE(WinMismatches(fx, "win_sum_scan", frame, "v", "i % 3 <> 0") == 0);
		REQUIRE(win_window_runs > 0);
	}
}

TEST_CASE("V2 aggregate window: update and finalize serve the other cases", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	WinRegisterSums(fx);
	const std::string frame = "PARTITION BY p ORDER BY i ROWS BETWEEN 3 PRECEDING AND 2 FOLLOWING";

	// Argument ORDER BY and DISTINCT fall back to update/finalize
	WinResetCounters();
	REQUIRE(WinMismatches(fx, "win_sum", frame, "v ORDER BY i DESC") == 0);
	REQUIRE(WinMismatches(fx, "win_sum", frame, "DISTINCT v") == 0);
	REQUIRE(win_window_runs == 0);
	// A FILTER that leaves every frame empty gives NULLs, through the callback
	REQUIRE(WinMismatches(fx, "win_sum", frame, "v", "v IS NULL") == 0);
	REQUIRE(win_window_runs > 0);

	// The window modes that combine states use update/finalize as well
	ExecSQL(fx.conn, "SET debug_window_mode = 'combine'");
	WinResetCounters();
	REQUIRE(WinMismatches(fx, "win_sum", frame) == 0);
	REQUIRE(win_window_runs == 0);
	ExecSQL(fx.conn, "RESET debug_window_mode");

	// GROUP BY, and a window over the whole partition
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn,
	              "SELECT count(*) FROM (SELECT p, win_sum(v) AS a, sum(v) AS b FROM win_t GROUP BY p) "
	              "WHERE a IS DISTINCT FROM b",
	              &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	REQUIRE(static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)] == 0);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	REQUIRE(WinMismatches(fx, "win_sum", "PARTITION BY p") == 0);
}

TEST_CASE("V2 aggregate window: errors and refusals", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "CREATE TABLE win_e AS SELECT r::BIGINT AS v FROM range(100) t(r)");
	const std::string over = " OVER (ORDER BY v ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM win_e";

	auto failing = WinMakeSum(fx, "win_fail");
	REQUIRE(duckdb_v2_aggregate_function_set_window_callback(failing, WinFailingWindow, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	WinRegister(fx, failing);
	REQUIRE(WinQueryError(fx, "SELECT win_fail(v)" + over).find("window callback failed on purpose") !=
	        std::string::npos);

	auto failing_init = WinMakeSum(fx, "win_fail_init");
	REQUIRE(duckdb_v2_aggregate_function_set_window_callback(failing_init, WinWindow, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_window_init_callback(failing_init, WinFailingInit, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	WinRegister(fx, failing_init);
	REQUIRE(WinQueryError(fx, "SELECT win_fail_init(v)" + over).find("window init callback failed on purpose") !=
	        std::string::npos);
	// GROUP BY does not run the window callbacks
	ExecSQL(fx.conn, "SELECT win_fail(v), win_fail_init(v) FROM win_e");

	// A window init callback without a window callback is refused at registration
	auto init_only = WinMakeSum(fx, "win_init_only");
	REQUIRE(duckdb_v2_aggregate_function_set_window_init_callback(init_only, WinWindowInit, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, init_only, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	// Removing the callbacks again is allowed
	REQUIRE(duckdb_v2_aggregate_function_set_window_init_callback(init_only, nullptr, nullptr) == DUCKDB_V2_ERROR_NONE);
	WinRegister(fx, init_only);

	// Null arguments are refused
	REQUIRE(duckdb_v2_aggregate_function_set_window_callback(nullptr, WinWindow, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_window_partition_get_info(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_vector_handle vector = nullptr;
	REQUIRE(duckdb_v2_window_partition_get_input(nullptr, 0, 0, &vector, nullptr, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
