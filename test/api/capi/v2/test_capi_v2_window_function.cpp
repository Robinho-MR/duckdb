#include "test_capi_v2.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// V2 window functions. part_sum(x BIGINT, k BIGINT) OVER (...) returns the sum
// of the non-NULL x over the row's partition plus k times the row's position in
// its partition. The sums are computed in
// finalize by all the workers of the hash group together: they take morsels
// of rows from a counter in the global state, and wait only for the morsels
// other workers are still summing. The results are compared with the
// built-in sum and row_number over the same windows.
//
// Callbacks avoid Catch assertions: they report failures through the error
// slot, and the query error is asserted on.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

constexpr idx_t WF_MORSEL = 1000;

std::atomic<int> wf_global_created {0};
std::atomic<int> wf_global_destroyed {0};
std::atomic<int> wf_local_created {0};
std::atomic<int> wf_local_destroyed {0};
std::atomic<int> wf_finalize_calls {0};
std::atomic<int> wf_evaluate_calls {0};
std::atomic<idx_t> wf_partitions {0};
std::atomic<idx_t> wf_rows {0};
std::atomic<idx_t> wf_max_workers {0};

void WfResetCounters() {
	wf_global_created = 0;
	wf_global_destroyed = 0;
	wf_local_created = 0;
	wf_local_destroyed = 0;
	wf_finalize_calls = 0;
	wf_evaluate_calls = 0;
	wf_partitions = 0;
	wf_rows = 0;
	wf_max_workers = 0;
}

void WfFail(duckdb_v2_error_info_handle *err, std::string_view message) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, message.data(), message.size());
}

struct WfBindData {
	int64_t k;
};

void WfDestroyBindData(void *ptr) {
	delete static_cast<WfBindData *>(ptr);
}

bool WfBindDataEquals(void *a, void *b) {
	return static_cast<WfBindData *>(a)->k == static_cast<WfBindData *>(b)->k;
}

struct WfGlobal {
	explicit WfGlobal(idx_t row_count) : sums(row_count) {
	}

	//! The partitions of the hash group
	std::vector<std::pair<idx_t, idx_t>> partitions;
	//! The sum of each partition, at the partition's first row
	std::vector<std::atomic<int64_t>> sums;
	std::atomic<idx_t> next_morsel {0};
	std::atomic<idx_t> done_morsels {0};
	idx_t morsel_count = 0;
	//! The worker indexes finalize saw, which must be distinct
	std::mutex lock;
	std::set<idx_t> workers;
	idx_t worker_count = 0;
	bool failed = false;
};

void WfDestroyGlobal(void *ptr) {
	wf_global_destroyed++;
	delete static_cast<WfGlobal *>(ptr);
}

struct WfLocal {
	idx_t morsels = 0;
};

void WfDestroyLocal(void *ptr) {
	wf_local_destroyed++;
	delete static_cast<WfLocal *>(ptr);
}

void WfBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_value_handle value = nullptr;
	if (duckdb_v2_function_bind_get_arg_value(info, 1, &value, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	bool is_null = false;
	int64_t k = 0;
	if (duckdb_v2_value_is_null(value, &is_null, err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_value_destroy(&value);
		return;
	}
	if (is_null) {
		duckdb_v2_value_destroy(&value);
		WfFail(err, "part_sum: k must not be NULL");
		return;
	}
	auto rc = duckdb_v2_value_get_bigint(value, &k, err);
	duckdb_v2_value_destroy(&value);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (k < 0) {
		WfFail(err, "part_sum: k must not be negative");
		return;
	}
	duckdb_v2_opaque data = {new WfBindData {k}, WfDestroyBindData, WfBindDataEquals};
	duckdb_v2_function_bind_set_bind_data(info, &data, err);
}

void WfGlobalInit(duckdb_v2_window_function_global_init_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	idx_t row_count = 0;
	idx_t partition_count = 0;
	void *bind_data = nullptr;
	if (duckdb_v2_window_function_global_init_get_row_count(info, &row_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_global_init_get_partition_count(info, &partition_count, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_global_init_get_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!bind_data) {
		WfFail(err, "the bind data did not reach global init");
		return;
	}
	auto global = new WfGlobal(row_count);
	idx_t expected_begin = 0;
	for (idx_t i = 0; i < partition_count; i++) {
		idx_t begin = 0;
		idx_t end = 0;
		if (duckdb_v2_window_function_global_init_get_partition(info, i, &begin, &end, err) != DUCKDB_V2_ERROR_NONE) {
			delete global;
			return;
		}
		if (begin != expected_begin || end <= begin || end > row_count) {
			delete global;
			WfFail(err, "the partitions are not ascending, contiguous and non-empty");
			return;
		}
		global->partitions.emplace_back(begin, end);
		expected_begin = end;
	}
	idx_t begin = 0;
	idx_t end = 0;
	if (expected_begin != row_count ||
	    duckdb_v2_window_function_global_init_get_partition(info, partition_count, &begin, &end, nullptr) !=
	        DUCKDB_V2_ERROR_INPUT_INVALID) {
		delete global;
		WfFail(err, "the partitions do not cover the hash group");
		return;
	}
	wf_partitions += partition_count;
	wf_rows += row_count;
	global->morsel_count = (row_count + WF_MORSEL - 1) / WF_MORSEL;
	wf_global_created++;
	duckdb_v2_opaque state = {global, WfDestroyGlobal, nullptr};
	duckdb_v2_window_function_global_init_set_state(info, &state, err);
}

void WfLocalInit(duckdb_v2_window_function_local_init_info_handle info, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	void *global = nullptr;
	if (duckdb_v2_window_function_local_init_get_global_state(info, &global, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!global) {
		WfFail(err, "the global state did not reach local init");
		return;
	}
	wf_local_created++;
	duckdb_v2_opaque state = {new WfLocal(), WfDestroyLocal, nullptr};
	duckdb_v2_window_function_local_init_set_state(info, &state, err);
}

// Index of the partition holding `row`
idx_t WfFindPartition(const WfGlobal &global, idx_t row) {
	idx_t lo = 0;
	idx_t hi = global.partitions.size();
	while (lo + 1 < hi) {
		const auto mid = (lo + hi) / 2;
		if (global.partitions[mid].first <= row) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return lo;
}

// Sums the rows [begin, end) into the sums of their partitions
bool WfSumMorsel(duckdb_v2_window_partition_handle partition, WfGlobal &global, idx_t begin, idx_t end,
                 duckdb_v2_error_info_handle *err) {
	for (idx_t row = begin; row < end;) {
		duckdb_v2_vector_handle vector = nullptr;
		idx_t chunk_start = 0;
		idx_t chunk_count = 0;
		if (duckdb_v2_window_partition_get_input(partition, 0, row, &vector, &chunk_start, &chunk_count, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return false;
		}
		duckdb_v2_vector_view view {};
		if (duckdb_v2_vector_get_view(vector, &view, err) != DUCKDB_V2_ERROR_NONE) {
			return false;
		}
		const auto chunk_end = std::min(end, chunk_start + chunk_count);
		for (; row < chunk_end; row++) {
			const auto idx = SelAt(view.sel, row - chunk_start);
			if (!RowValid(view, idx)) {
				continue;
			}
			const auto start = global.partitions[WfFindPartition(global, row)].first;
			global.sums[start] += static_cast<const int64_t *>(view.data)[idx];
		}
	}
	return true;
}

void WfFinalize(duckdb_v2_window_function_finalize_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	wf_finalize_calls++;
	void *global_ptr = nullptr;
	void *local_ptr = nullptr;
	idx_t worker_index = 0;
	idx_t worker_count = 0;
	duckdb_v2_window_partition_handle partition = nullptr;
	duckdb_v2_window_partition_info partition_info {};
	if (duckdb_v2_window_function_finalize_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_finalize_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_finalize_get_worker_index(info, &worker_index, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_finalize_get_worker_count(info, &worker_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_finalize_get_partition(info, &partition, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_partition_get_info(partition, &partition_info, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &global = *static_cast<WfGlobal *>(global_ptr);
	auto &local = *static_cast<WfLocal *>(local_ptr);
	{
		std::lock_guard<std::mutex> guard(global.lock);
		if (worker_index >= worker_count || !global.workers.insert(worker_index).second ||
		    (global.worker_count != 0 && global.worker_count != worker_count)) {
			global.failed = true;
		}
		global.worker_count = worker_count;
	}
	idx_t observed = wf_max_workers.load();
	while (worker_count > observed && !wf_max_workers.compare_exchange_weak(observed, worker_count)) {
	}
	if (partition_info.row_count != global.sums.size() || partition_info.filter != nullptr ||
	    partition_info.frame_begin_min != 0 || partition_info.frame_end_max != 0) {
		WfFail(err, "the partition does not describe the hash group");
		return;
	}

	// Take morsels until none are left, then wait for those other workers are still summing
	while (true) {
		if (duckdb_v2_context_interrupt_check(context, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		const auto morsel = global.next_morsel++;
		if (morsel >= global.morsel_count) {
			break;
		}
		const auto begin = morsel * WF_MORSEL;
		const auto end = std::min(begin + WF_MORSEL, partition_info.row_count);
		const auto ok = WfSumMorsel(partition, global, begin, end, err);
		global.done_morsels++;
		if (!ok) {
			return;
		}
		local.morsels++;
	}
	while (global.done_morsels.load() < global.morsel_count) {
		std::this_thread::yield();
	}
}

void WfEvaluate(duckdb_v2_window_function_evaluate_info_handle info, duckdb_v2_context_handle,
                duckdb_v2_error_info_handle *err) {
	wf_evaluate_calls++;
	void *global_ptr = nullptr;
	void *local_ptr = nullptr;
	void *bind_ptr = nullptr;
	idx_t first_row = 0;
	idx_t row_count = 0;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_window_function_evaluate_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_rows(info, &first_row, &row_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &global = *static_cast<WfGlobal *>(global_ptr);
	if (global.failed) {
		WfFail(err, "finalize saw a worker index twice or out of range");
		return;
	}
	if (!local_ptr || first_row + row_count > global.sums.size()) {
		WfFail(err, "unexpected local state or rows");
		return;
	}
	const auto k = static_cast<const WfBindData *>(bind_ptr)->k;
	void *raw = nullptr;
	if (duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto *out = static_cast<int64_t *>(raw);
	for (idx_t i = 0; i < row_count; i++) {
		const auto row = first_row + i;
		const auto start = global.partitions[WfFindPartition(global, row)].first;
		out[i] = global.sums[start].load() + k * static_cast<int64_t>(row - start);
	}
}

void WfFailingFinalize(duckdb_v2_window_function_finalize_info_handle info, duckdb_v2_context_handle context,
                       duckdb_v2_error_info_handle *err) {
	idx_t worker_index = 0;
	if (duckdb_v2_window_function_finalize_get_worker_index(info, &worker_index, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (worker_index == 0) {
		WfFail(err, "finalize failed on purpose");
		return;
	}
	WfFinalize(info, context, err);
}

// Without any state: the row's position in the hash group
void WfRowIndexEvaluate(duckdb_v2_window_function_evaluate_info_handle info, duckdb_v2_context_handle,
                        duckdb_v2_error_info_handle *err) {
	idx_t first_row = 0;
	idx_t row_count = 0;
	void *global = nullptr;
	void *local = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_window_function_evaluate_get_rows(info, &first_row, &row_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_global_state(info, &global, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_local_state(info, &local, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (global || local) {
		WfFail(err, "states without init callbacks");
		return;
	}
	void *raw = nullptr;
	if (duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < row_count; i++) {
		static_cast<int64_t *>(raw)[i] = static_cast<int64_t>(first_row + i);
	}
	// The result is sized to the batch, so a row of it can be set NULL
	if (first_row <= 2 && 2 < first_row + row_count) {
		duckdb_v2_vector_set_null(result, 2 - first_row, err);
	}
}

// The options: the call's IGNORE NULLS and argument ORDER BY, and the value of the order key of each row
struct WfOptions {
	bool ignore_nulls = false;
	idx_t order_count = 0;
	bool descending = false;
	bool nulls_first = false;
	std::vector<int64_t> keys;
};

void WfDestroyOptions(void *ptr) {
	delete static_cast<WfOptions *>(ptr);
}

void WfOptionsGlobalInit(duckdb_v2_window_function_global_init_info_handle info, duckdb_v2_context_handle,
                         duckdb_v2_error_info_handle *err) {
	auto options = new WfOptions();
	idx_t row_count = 0;
	duckdb_v2_opaque state = {options, WfDestroyOptions, nullptr};
	if (duckdb_v2_window_function_global_init_set_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		delete options;
		return;
	}
	if (duckdb_v2_window_function_global_init_get_ignore_nulls(info, &options->ignore_nulls, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_global_init_get_argument_order_count(info, &options->order_count, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_global_init_get_row_count(info, &row_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	options->keys.resize(row_count, -1);
	if (options->order_count > 0 &&
	    duckdb_v2_window_function_global_init_get_argument_order(info, 0, &options->descending, &options->nulls_first,
	                                                             err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (duckdb_v2_window_function_global_init_get_argument_order(info, options->order_count, nullptr, nullptr,
	                                                             nullptr) != DUCKDB_V2_ERROR_INPUT_INVALID) {
		WfFail(err, "an out-of-range order was not refused");
	}
}

void WfOptionsFinalize(duckdb_v2_window_function_finalize_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	idx_t worker_index = 0;
	duckdb_v2_window_partition_handle partition = nullptr;
	if (duckdb_v2_window_function_finalize_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_finalize_get_worker_index(info, &worker_index, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_finalize_get_partition(info, &partition, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &options = *static_cast<WfOptions *>(global_ptr);
	// The first worker reads every order key, which follows the single argument
	if (worker_index != 0 || options.order_count == 0) {
		return;
	}
	for (idx_t row = 0; row < options.keys.size(); row++) {
		duckdb_v2_vector_handle vector = nullptr;
		idx_t chunk_start = 0;
		if (duckdb_v2_window_partition_get_input(partition, 1, row, &vector, &chunk_start, nullptr, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		duckdb_v2_vector_view view {};
		if (duckdb_v2_vector_get_view(vector, &view, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		const auto idx = SelAt(view.sel, row - chunk_start);
		options.keys[row] = RowValid(view, idx) ? static_cast<const int64_t *>(view.data)[idx] : -1;
	}
}

void WfOptionsEvaluate(duckdb_v2_window_function_evaluate_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	idx_t first_row = 0;
	idx_t row_count = 0;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_window_function_evaluate_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_rows(info, &first_row, &row_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_window_function_evaluate_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto &options = *static_cast<const WfOptions *>(global_ptr);
	void *raw = nullptr;
	if (duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const int64_t flags = (options.ignore_nulls ? 1 : 0) + (options.nulls_first ? 10 : 0) +
	                      (options.descending ? 100 : 0) + 1000 * static_cast<int64_t>(options.order_count);
	for (idx_t i = 0; i < row_count; i++) {
		static_cast<int64_t *>(raw)[i] = options.keys[first_row + i] * 10000 + flags;
	}
}

duckdb_v2_window_function_handle WfMake(EnvFixture &fx, std::string_view name, idx_t parameter_count) {
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	duckdb_v2_window_function_handle function = nullptr;
	REQUIRE(duckdb_v2_window_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_window_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *const names[] = {"x", "k"};
	for (idx_t i = 0; i < parameter_count; i++) {
		REQUIRE(duckdb_v2_function_signature_add_parameter(sig, names[i], 1, bigint, nullptr,
		                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&bigint);
	return function;
}

void WfRegister(EnvFixture &fx, duckdb_v2_window_function_handle function) {
	REQUIRE(duckdb_v2_connection_register_window_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(function == nullptr);
}

duckdb_v2_window_function_handle WfMakePartSum(EnvFixture &fx, std::string_view name,
                                               duckdb_v2_window_function_finalize_callback_fn finalize) {
	auto function = WfMake(fx, name, 2);
	REQUIRE(duckdb_v2_window_function_set_bind_callback(function, WfBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_global_init_callback(function, WfGlobalInit, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_local_init_callback(function, WfLocalInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_finalize_callback(function, finalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_evaluate_callback(function, WfEvaluate, nullptr) == DUCKDB_V2_ERROR_NONE);
	return function;
}

// Runs a query that must fail, and returns its error text
std::string WfQueryError(EnvFixture &fx, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(fx.conn, sql, &result, &err);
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

int64_t WfScalar(EnvFixture &fx, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	if (Query(fx.conn, sql, &result) != DUCKDB_V2_ERROR_NONE) {
		FAIL(sql << ": " << WfQueryError(fx, sql));
	}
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

// How many rows part_sum computes differently from the built-ins over `partition`
int64_t WfMismatches(EnvFixture &fx, const std::string &table, const std::string &partition, int64_t k) {
	const auto ks = std::to_string(k);
	const auto over = "(" + partition + " ORDER BY i)";
	return WfScalar(fx, "SELECT count(*) FROM (SELECT part_sum(v, " + ks + ") OVER " + over +
	                        " AS a, coalesce(sum(v) OVER (" + partition + "), 0) + " + ks + " * (row_number() OVER " +
	                        over + " - 1) AS b FROM " + table + ") WHERE a IS DISTINCT FROM b");
}

bool WfContains(const std::string &text, const std::string &part) {
	INFO(text);
	return text.find(part) != std::string::npos;
}

} // namespace

TEST_CASE("V2 window function: results over partitions match the built-ins", "[capi_v2][window_function]") {
	EnvFixture fx;
	WfRegister(fx, WfMakePartSum(fx, "part_sum", WfFinalize));
	ExecSQL(fx.conn, "SET threads = 4");
	ExecSQL(fx.conn, "CREATE TABLE wf_t AS SELECT r AS i, r % 7 AS p, r % 1000 AS q, "
	                 "CASE WHEN r % 5 = 0 THEN NULL ELSE (r * 37) % 101 END::BIGINT AS v FROM range(20000) t(r)");

	const char *const partitions[] = {"", "PARTITION BY p", "PARTITION BY q", "PARTITION BY i"};
	for (const auto *partition : partitions) {
		INFO(partition);
		WfResetCounters();
		REQUIRE(WfMismatches(fx, "wf_t", partition, 3) == 0);
		// Every row and partition went through global init, and every state was destroyed
		REQUIRE(wf_rows == 20000);
		REQUIRE(wf_global_created > 0);
		REQUIRE(wf_global_destroyed == wf_global_created);
		REQUIRE(wf_local_created == wf_finalize_calls);
		REQUIRE(wf_local_destroyed == wf_local_created);
		REQUIRE(wf_evaluate_calls > 0);
	}
	WfResetCounters();
	REQUIRE(WfMismatches(fx, "wf_t", "PARTITION BY q", 0) == 0);
	REQUIRE(wf_partitions == 1000);

	// No rows: no hash group
	ExecSQL(fx.conn, "CREATE TABLE wf_empty AS SELECT * FROM wf_t LIMIT 0");
	WfResetCounters();
	REQUIRE(WfMismatches(fx, "wf_empty", "PARTITION BY p", 1) == 0);
	REQUIRE(wf_global_destroyed == wf_global_created);
}

TEST_CASE("V2 window function: finalize runs on every worker of a large partition", "[capi_v2][window_function]") {
	EnvFixture fx;
	WfRegister(fx, WfMakePartSum(fx, "part_sum", WfFinalize));
	ExecSQL(fx.conn, "SET threads = 8");
	ExecSQL(fx.conn,
	        "CREATE TABLE wf_big AS SELECT r AS i, r % 2 AS p, (r % 1013)::BIGINT AS v FROM range(400000) t(r)");

	WfResetCounters();
	REQUIRE(WfMismatches(fx, "wf_big", "", 2) == 0);
	// One hash group, whose workers each called finalize once with a distinct index
	REQUIRE(wf_global_created == 1);
	REQUIRE(wf_max_workers > 1);
	REQUIRE(wf_finalize_calls == static_cast<int>(wf_max_workers.load()));
	REQUIRE(wf_local_destroyed == wf_local_created);

	// The same with one thread: the workers' finalize calls run one after another
	ExecSQL(fx.conn, "SET threads = 1");
	WfResetCounters();
	REQUIRE(WfMismatches(fx, "wf_big", "", 2) == 0);
	REQUIRE(WfMismatches(fx, "wf_big", "PARTITION BY p", 2) == 0);
	REQUIRE(wf_global_destroyed == wf_global_created);
}

TEST_CASE("V2 window function: refusals and errors", "[capi_v2][window_function]") {
	EnvFixture fx;
	WfRegister(fx, WfMakePartSum(fx, "part_sum", WfFinalize));
	ExecSQL(fx.conn, "CREATE TABLE wf_e AS SELECT r AS i, r::BIGINT AS v FROM range(5000) t(r)");

	// A window function needs an OVER clause
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, 1) FROM wf_e"), "Window functions are not supported"));
	// The clauses the function does not allow
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, 1 ORDER BY i) OVER () FROM wf_e"),
	                   "ORDER BY is not supported for the window function"));
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, 1 IGNORE NULLS) OVER () FROM wf_e"),
	                   "RESPECT/IGNORE NULLS is not supported"));
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(DISTINCT v, 1) OVER () FROM wf_e"), "DISTINCT"));
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, 1) FILTER (WHERE i > 2) OVER () FROM wf_e"), "FILTER"));
	// The ORDER BY of the OVER clause is allowed
	REQUIRE(WfMismatches(fx, "wf_e", "", 1) == 0);

	// Errors of the bind callback, and a parameter that is not constant
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, -1) OVER () FROM wf_e"), "k must not be negative"));
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, NULL) OVER () FROM wf_e"), "k must not be NULL"));
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum(v, i) OVER () FROM wf_e"), "must be a constant expression"));

	// A failing finalize fails the query, and the other workers return
	ExecSQL(fx.conn, "SET threads = 4");
	WfRegister(fx, WfMakePartSum(fx, "part_sum_fail", WfFailingFinalize));
	WfResetCounters();
	REQUIRE(WfContains(WfQueryError(fx, "SELECT part_sum_fail(v, 1) OVER () FROM wf_e"), "finalize failed on purpose"));
	REQUIRE(wf_global_destroyed == wf_global_created);

	// Registration needs a name, an evaluate callback and a complete return type
	auto no_evaluate = WfMake(fx, "wf_no_evaluate", 1);
	REQUIRE(duckdb_v2_connection_register_window_function(fx.conn, no_evaluate, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_window_function_destroy(&no_evaluate);
	duckdb_v2_window_function_handle unnamed = nullptr;
	REQUIRE(duckdb_v2_window_function_create(fx.factory, &unnamed, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_evaluate_callback(unnamed, WfRowIndexEvaluate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_window_function(fx.conn, unnamed, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_window_function_set_name(unnamed, "wf_no_type", 10, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_window_function(fx.conn, unnamed, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_window_function_destroy(&unnamed);

	// Null arguments are refused, and destroy is null-safe
	REQUIRE(duckdb_v2_window_function_set_name(nullptr, "x", 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_window_function_set_option(nullptr, DUCKDB_V2_WINDOW_FUNCTION_OPTION_ALLOW_ORDER_BY, true,
	                                             nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_window_function_finalize_get_partition(nullptr, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_window_function_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_window_function_handle null_function = nullptr;
	REQUIRE(duckdb_v2_window_function_destroy(&null_function) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 window function: evaluate alone, options and replacement", "[capi_v2][window_function]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "CREATE TABLE wf_o AS SELECT r AS i, (r * 7) % 11 AS y, r::BIGINT AS v FROM range(3000) t(r)");

	// Only an evaluate callback: the rows of the hash group, numbered in the order of the OVER clause
	auto row_index = WfMake(fx, "wf_row_index", 1);
	REQUIRE(duckdb_v2_window_function_set_evaluate_callback(row_index, WfRowIndexEvaluate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	WfRegister(fx, row_index);
	REQUIRE(WfScalar(fx, "SELECT count(*) FROM (SELECT wf_row_index(v) OVER (ORDER BY i DESC) AS a, "
	                     "row_number() OVER (ORDER BY i DESC) - 1 AS b FROM wf_o) WHERE a IS DISTINCT FROM b") == 1);
	REQUIRE(WfScalar(fx, "SELECT count(*) FROM (SELECT wf_row_index(v) OVER (ORDER BY i) AS a FROM wf_o) "
	                     "WHERE a IS NULL") == 1);

	// The options give the function the IGNORE NULLS and the argument ORDER BY of the call
	auto with_options = WfMake(fx, "wf_options", 1);
	REQUIRE(duckdb_v2_window_function_set_option(with_options, DUCKDB_V2_WINDOW_FUNCTION_OPTION_ALLOW_ORDER_BY, true,
	                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_option(with_options, DUCKDB_V2_WINDOW_FUNCTION_OPTION_ALLOW_IGNORE_NULLS,
	                                             true, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_global_init_callback(with_options, WfOptionsGlobalInit, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_finalize_callback(with_options, WfOptionsFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_evaluate_callback(with_options, WfOptionsEvaluate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_window_function_set_option(with_options, static_cast<DUCKDB_V2_WINDOW_FUNCTION_OPTION>(7), true,
	                                             nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	WfRegister(fx, with_options);
	REQUIRE(WfScalar(fx, "SELECT count(*) FROM (SELECT wf_options(v ORDER BY y DESC NULLS FIRST) OVER (ORDER BY i) "
	                     "AS a, y FROM wf_o) WHERE a <> y * 10000 + 1110") == 0);
	REQUIRE(WfScalar(fx, "SELECT count(*) FROM (SELECT wf_options(v IGNORE NULLS) OVER (ORDER BY i) AS a FROM wf_o) "
	                     "WHERE a <> -10000 + 1") == 0);
	REQUIRE(WfScalar(fx, "SELECT count(*) FROM (SELECT wf_options(v ORDER BY y) OVER () AS a, y "
	                     "FROM wf_o) WHERE a IS DISTINCT FROM y * 10000 + 1000") == 0);

	// Registering the name again replaces the function
	auto replacement = WfMake(fx, "wf_options", 1);
	REQUIRE(duckdb_v2_window_function_set_evaluate_callback(replacement, WfRowIndexEvaluate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	WfRegister(fx, replacement);
	REQUIRE(WfContains(WfQueryError(fx, "SELECT wf_options(v ORDER BY y) OVER () FROM wf_o"),
	                   "ORDER BY is not supported for the window function"));
	REQUIRE(WfScalar(fx, "SELECT max(a) FROM (SELECT wf_options(v) OVER (ORDER BY i) AS a FROM wf_o)") == 2999);
}

} // namespace test_capi_v2
