#include "duckdb_v2.h"
#include "test_capi_v2.hpp"
#include "duckdb/storage/storage_info.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

// ---------------------------------------------------------------------------
// V2 copy function tests: build a function on a connection, register it, and
// drive it through COPY ... TO and COPY ... FROM.
//
// Callbacks avoid Catch assertions: a REQUIRE would throw through the C
// callback boundary into the engine. On failure they populate the provided
// error slot and return; the failure then surfaces as a query error that the
// test asserts on. Cross-callback observations are latched into file-scope
// statics and asserted after the query. The batch and exec callbacks may run
// on several threads at once, so the latches they write are atomic.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// Create a copy function on the connection with the given name.
duckdb_v2_copy_function_handle MakeCopy(duckdb_v2_connection_handle conn, std::string_view name) {
	duckdb_v2_copy_function_handle function = nullptr;
	REQUIRE(TestCreateCopy(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	return function;
}

// COPY the rows of `source` to `path` with the given format and extra options. The target never exists beforehand,
// so the engine writes it in place; USE_TMP_FILE is pinned anyway so a leftover file from an earlier run cannot
// change that.
std::string CopyToStatement(const std::string &source, const std::string &path, std::string_view format,
                            const std::string &options = "") {
	return "COPY (" + source + ") TO '" + path + "' (FORMAT " + std::string(format) + ", USE_TMP_FILE FALSE" + options +
	       ")";
}

std::string CopyFromStatement(const std::string &table, const std::string &path, std::string_view format,
                              const std::string &options = "") {
	return "COPY " + table + " FROM '" + path + "' (FORMAT " + std::string(format) + options + ")";
}

// Runs a COPY statement and returns the row count it reports.
int64_t RunCopy(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql.c_str(), &result) == DUCKDB_V2_ERROR_NONE);
	auto rows = DrainChangedRows(result);
	duckdb_v2_result_destroy(&result);
	return rows;
}

// Runs a statement expected to fail, returning the code it fails with: either straight from the execute call, or
// while stepping the result when the failure only surfaces during execution.
DUCKDB_V2_ERROR RunFailingCopy(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql.c_str(), &result);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_result_destroy(&result);
		return rc;
	}
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	for (int i = 0; i < 100000 && rc == DUCKDB_V2_ERROR_NONE && status != DUCKDB_V2_RESULT_STEP_STATUS_FINISHED; i++) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, nullptr);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, nullptr);
		}
	}
	duckdb_v2_result_destroy(&result);
	return rc;
}

// The physical plan of sql, as JSON.
std::string ExplainPlan(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, ("EXPLAIN (FORMAT json) " + sql).c_str(), &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 1, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	auto out = std::string(Convert(static_cast<const duckdb_v2_bytes *>(view.data)[SelAt(view.sel, 0)]));
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

std::string Lower(std::string s) {
	for (auto &c : s) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return s;
}

// ---------------------------------------------------------------------------
// The COPY TO probe: every callback latches what it saw. The user, bind, init
// and batch data are file-scope markers with counting destructors.
// ---------------------------------------------------------------------------

int copy_user_marker = 0;
int copy_bind_marker = 0;
int copy_init_marker = 0;
int copy_batch_marker = 0;

enum ToPhase { TO_BIND = 0, TO_BATCH_SIZE, TO_INIT, TO_BATCH, TO_FLUSH, TO_FINALIZE, TO_PHASE_COUNT };

struct CopyToProbe {
	// What each phase's data accessors returned.
	std::atomic<void *> user_data[TO_PHASE_COUNT];
	std::atomic<void *> bind_data[TO_PHASE_COUNT];
	std::atomic<void *> init_data[TO_PHASE_COUNT];
	std::atomic<void *> batch_data_in_flush;
	std::atomic<idx_t> calls[TO_PHASE_COUNT];
	// Taking the batch a second time is refused.
	std::atomic<DUCKDB_V2_ERROR> second_take_rc;
	// Rows seen by the batch callback, summed over every batch, and the largest batch.
	std::atomic<idx_t> rows;
	std::atomic<idx_t> max_batch_rows;
	// Callbacks running right now, and the most that ran at once.
	std::atomic<idx_t> batches_in_flight;
	std::atomic<idx_t> max_batches_in_flight;
	std::atomic<idx_t> flushes_in_flight;
	std::atomic<idx_t> max_flushes_in_flight;
	// While set, a batch callback waits a little for a second one to start, so concurrent batches overlap.
	std::atomic<bool> await_concurrent_batch;
	std::atomic<int> user_data_destroys;
	std::atomic<int> bind_data_destroys;
	std::atomic<int> init_data_destroys;
	std::atomic<int> batch_data_destroys;

	// Written by the bind and init callbacks only, which run once per statement.
	std::string bind_file_path;
	idx_t column_count = 0;
	std::string column_names[2];
	DUCKDB_V2_LOGICAL_TYPE_ID column_types[2] = {DUCKDB_V2_LOGICAL_TYPE_ID_INVALID, DUCKDB_V2_LOGICAL_TYPE_ID_INVALID};
	// Out-of-range probes, latched with their own (null) error slot.
	DUCKDB_V2_ERROR oob_type_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR oob_name_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR oob_option_rc = DUCKDB_V2_ERROR_NONE;
	// The statement's options as "name=rendered value" lines, in order.
	std::string options;
	std::string file_path;

	void Reset() {
		for (int phase = 0; phase < TO_PHASE_COUNT; phase++) {
			user_data[phase] = nullptr;
			bind_data[phase] = nullptr;
			init_data[phase] = nullptr;
			calls[phase] = 0;
		}
		batch_data_in_flush = nullptr;
		second_take_rc = DUCKDB_V2_ERROR_NONE;
		rows = 0;
		max_batch_rows = 0;
		batches_in_flight = 0;
		max_batches_in_flight = 0;
		flushes_in_flight = 0;
		max_flushes_in_flight = 0;
		await_concurrent_batch = false;
		user_data_destroys = 0;
		bind_data_destroys = 0;
		init_data_destroys = 0;
		batch_data_destroys = 0;
		bind_file_path.clear();
		column_count = 0;
		column_names[0].clear();
		column_names[1].clear();
		column_types[0] = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
		column_types[1] = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
		oob_type_rc = DUCKDB_V2_ERROR_NONE;
		oob_name_rc = DUCKDB_V2_ERROR_NONE;
		oob_option_rc = DUCKDB_V2_ERROR_NONE;
		options.clear();
		file_path.clear();
	}
} copy_to_probe;

void RaiseToAtLeast(std::atomic<idx_t> &maximum, idx_t value) {
	auto current = maximum.load();
	while (current < value && !maximum.compare_exchange_weak(current, value)) {
	}
}

// Counts a callback as running for as long as it lives.
class InFlightGuard {
public:
	InFlightGuard(std::atomic<idx_t> &in_flight_p, std::atomic<idx_t> &max_in_flight) : in_flight(in_flight_p) {
		RaiseToAtLeast(max_in_flight, ++in_flight);
	}
	~InFlightGuard() {
		--in_flight;
	}
	InFlightGuard(const InFlightGuard &) = delete;
	InFlightGuard &operator=(const InFlightGuard &) = delete;

private:
	std::atomic<idx_t> &in_flight;
};

void AwaitConcurrentBatch() {
	if (!copy_to_probe.await_concurrent_batch.load()) {
		return;
	}
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (copy_to_probe.max_batches_in_flight.load() < 2) {
		if (std::chrono::steady_clock::now() > deadline) {
			// no peer came: stop waiting, and let the assertion after the statement fail
			copy_to_probe.await_concurrent_batch = false;
			return;
		}
		std::this_thread::yield();
	}
}

void DestroyUserData(void *) {
	copy_to_probe.user_data_destroys++;
}
void DestroyBindData(void *) {
	copy_to_probe.bind_data_destroys++;
}
void DestroyInitData(void *) {
	copy_to_probe.init_data_destroys++;
}
void DestroyBatchData(void *) {
	copy_to_probe.batch_data_destroys++;
}

// Renders an option value without Catch assertions; the caller owns the value.
std::string RenderOption(duckdb_v2_value_handle value) {
	idx_t len = 0;
	if (duckdb_v2_value_to_string(value, nullptr, 0, &len, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	std::string out(len + 1, '\0');
	if (duckdb_v2_value_to_string(value, &out[0], out.size(), &len, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	out.resize(len);
	return out;
}

void ProbeToBind(duckdb_v2_copy_to_bind_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_BIND]++;
	void *user_data = nullptr;
	const char *path = nullptr;
	idx_t path_length = 0;
	if (duckdb_v2_copy_to_bind_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_bind_get_file_path(info, &path, &path_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.user_data[TO_BIND] = user_data;
	copy_to_probe.bind_file_path = std::string(path, path_length);

	if (duckdb_v2_copy_to_bind_get_column_count(info, &copy_to_probe.column_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < copy_to_probe.column_count && i < 2; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		if (duckdb_v2_copy_to_bind_get_column_name(info, i, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		copy_to_probe.column_names[i] = std::string(name, name_length);
		duckdb_v2_logical_type_handle type = nullptr;
		if (duckdb_v2_copy_to_bind_get_column_type(info, i, &type, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto rc = duckdb_v2_logical_type_get_id(type, &copy_to_probe.column_types[i], err);
		duckdb_v2_logical_type_destroy(&type);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}

	idx_t option_count = 0;
	if (duckdb_v2_copy_to_bind_get_option_count(info, &option_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < option_count; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_value_handle value = nullptr;
		if (duckdb_v2_copy_to_bind_get_option_name(info, i, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_copy_to_bind_get_option_value(info, i, &value, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		copy_to_probe.options += Lower(std::string(name, name_length)) + "=" + RenderOption(value) + "\n";
		duckdb_v2_value_destroy(&value);
	}

	// An index past the last column or option is an input error.
	duckdb_v2_logical_type_handle oob_type = nullptr;
	const char *oob_name = nullptr;
	idx_t oob_name_length = 0;
	duckdb_v2_value_handle oob_value = nullptr;
	copy_to_probe.oob_type_rc =
	    duckdb_v2_copy_to_bind_get_column_type(info, copy_to_probe.column_count, &oob_type, nullptr);
	copy_to_probe.oob_name_rc =
	    duckdb_v2_copy_to_bind_get_column_name(info, copy_to_probe.column_count, &oob_name, &oob_name_length, nullptr);
	copy_to_probe.oob_option_rc = duckdb_v2_copy_to_bind_get_option_value(info, option_count, &oob_value, nullptr);

	duckdb_v2_opaque bind_data = {&copy_bind_marker, DestroyBindData, nullptr};
	duckdb_v2_copy_to_bind_set_bind_data(info, &bind_data, err);
}

// Asks for batches of 100000 rows: the inputs below 100000 rows arrive as one batch per thread.
void ProbeToBatchSize(duckdb_v2_copy_to_batch_size_info_handle info, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_BATCH_SIZE]++;
	void *user_data = nullptr;
	void *bind_data = nullptr;
	if (duckdb_v2_copy_to_batch_size_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_batch_size_get_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.user_data[TO_BATCH_SIZE] = user_data;
	copy_to_probe.bind_data[TO_BATCH_SIZE] = bind_data;
	duckdb_v2_copy_to_batch_size_set_target(info, 100000, err);
}

// Asks for batches of eight vectors, so a copy of a few row groups is cut into many batches.
constexpr idx_t SMALL_BATCH_SIZE = 8 * STANDARD_VECTOR_SIZE;
void ProbeToSmallBatchSize(duckdb_v2_copy_to_batch_size_info_handle info, duckdb_v2_context_handle,
                           duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_BATCH_SIZE]++;
	duckdb_v2_copy_to_batch_size_set_target(info, SMALL_BATCH_SIZE, err);
}

// Sets no target, which leaves the batch size to the engine.
void ProbeToDefaultBatchSize(duckdb_v2_copy_to_batch_size_info_handle, duckdb_v2_context_handle,
                             duckdb_v2_error_info_handle *) {
	copy_to_probe.calls[TO_BATCH_SIZE]++;
}

void ProbeToInit(duckdb_v2_copy_to_init_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_INIT]++;
	void *user_data = nullptr;
	void *bind_data = nullptr;
	const char *path = nullptr;
	idx_t path_length = 0;
	if (duckdb_v2_copy_to_init_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_init_get_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_init_get_file_path(info, &path, &path_length, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.user_data[TO_INIT] = user_data;
	copy_to_probe.bind_data[TO_INIT] = bind_data;
	copy_to_probe.file_path = std::string(path, path_length);

	duckdb_v2_opaque init_data = {&copy_init_marker, DestroyInitData, nullptr};
	duckdb_v2_copy_to_init_set_init_data(info, &init_data, err);
}

void ProbeToBatch(duckdb_v2_copy_to_batch_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_BATCH]++;
	InFlightGuard in_flight(copy_to_probe.batches_in_flight, copy_to_probe.max_batches_in_flight);
	AwaitConcurrentBatch();
	void *user_data = nullptr;
	void *bind_data = nullptr;
	void *init_data = nullptr;
	duckdb_v2_column_data_collection_handle input = nullptr;
	if (duckdb_v2_copy_to_batch_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_batch_get_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_batch_get_init_data(info, &init_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_batch_take_input(info, &input, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.user_data[TO_BATCH] = user_data;
	copy_to_probe.bind_data[TO_BATCH] = bind_data;
	copy_to_probe.init_data[TO_BATCH] = init_data;

	// The batch is ours now: count its rows and release it. A second take has nothing left to hand out.
	idx_t count = 0;
	auto rc = duckdb_v2_column_data_collection_row_count(input, &count, err);
	duckdb_v2_column_data_collection_destroy(&input);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.rows += count;
	RaiseToAtLeast(copy_to_probe.max_batch_rows, count);
	duckdb_v2_column_data_collection_handle again = nullptr;
	copy_to_probe.second_take_rc = duckdb_v2_copy_to_batch_take_input(info, &again, nullptr);

	duckdb_v2_opaque batch_data = {&copy_batch_marker, DestroyBatchData, nullptr};
	duckdb_v2_copy_to_batch_set_batch_data(info, &batch_data, err);
}

void ProbeToFlush(duckdb_v2_copy_to_flush_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_FLUSH]++;
	InFlightGuard in_flight(copy_to_probe.flushes_in_flight, copy_to_probe.max_flushes_in_flight);
	// give an overlapping flush of the same file a chance to show
	std::this_thread::yield();
	void *user_data = nullptr;
	void *bind_data = nullptr;
	void *init_data = nullptr;
	void *batch_data = nullptr;
	if (duckdb_v2_copy_to_flush_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_flush_get_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_flush_get_init_data(info, &init_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_flush_get_batch_data(info, &batch_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.user_data[TO_FLUSH] = user_data;
	copy_to_probe.bind_data[TO_FLUSH] = bind_data;
	copy_to_probe.init_data[TO_FLUSH] = init_data;
	copy_to_probe.batch_data_in_flush = batch_data;
}

void ProbeToFinalize(duckdb_v2_copy_to_finalize_info_handle info, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	copy_to_probe.calls[TO_FINALIZE]++;
	void *user_data = nullptr;
	void *bind_data = nullptr;
	void *init_data = nullptr;
	if (duckdb_v2_copy_to_finalize_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_finalize_get_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_finalize_get_init_data(info, &init_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	copy_to_probe.user_data[TO_FINALIZE] = user_data;
	copy_to_probe.bind_data[TO_FINALIZE] = bind_data;
	copy_to_probe.init_data[TO_FINALIZE] = init_data;
}

// Registers the COPY TO probe under the given name, with every callback and user data set, and destroys the
// handle. Without a batch size callback, the batch size is left to the statement.
void RegisterProbeCopyTo(duckdb_v2_connection_handle conn, std::string_view name = "probe_copy",
                         duckdb_v2_copy_to_batch_size_callback_fn batch_size = ProbeToBatchSize) {
	auto function = MakeCopy(conn, name);
	if (batch_size) {
		REQUIRE(duckdb_v2_copy_to_set_batch_size_callback(function, batch_size, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_opaque user_data = {&copy_user_marker, DestroyUserData, nullptr};
	REQUIRE(duckdb_v2_copy_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_bind_callback(function, ProbeToBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_init_callback(function, ProbeToInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ProbeToBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ProbeToFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_finalize_callback(function, ProbeToFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);

	REQUIRE(TestRegisterCopy(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestDestroyCopy(&function) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(function == nullptr);
}

// Noop callbacks for registration-refusal tests.
void ToNoopBatch(duckdb_v2_copy_to_batch_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}
void ToNoopFlush(duckdb_v2_copy_to_flush_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *) {
}

// Fail the query through a callback's error slot.
void FailingToBind(duckdb_v2_copy_to_bind_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_IO_GENERAL);
	std::string_view text_str = "copy to bind failed on purpose";
	duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
}
void FailingToBatch(duckdb_v2_copy_to_batch_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_IO_GENERAL);
	std::string_view text_str = "copy to batch failed on purpose";
	duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
}
void FailingToBatchSize(duckdb_v2_copy_to_batch_size_info_handle, duckdb_v2_context_handle,
                        duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_IO_GENERAL);
	std::string_view text_str = "copy to batch size failed on purpose";
	duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
}
// Leaves the target unset, which leaves the batch size to the engine.
void EmptyToBatchSize(duckdb_v2_copy_to_batch_size_info_handle, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *) {
}

// Sets the target to an invalid (0) value.
void ZeroToBatchSize(duckdb_v2_copy_to_batch_size_info_handle info, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *) {
	duckdb_v2_copy_to_batch_size_set_target(info, 0, NULL);
}

} // namespace

// ===========================================================================
// COPY TO: register on a connection and drive through COPY ... TO.
// ===========================================================================

TEST_CASE("V2 copy: COPY TO on a connection", "[capi_v2][copy_function]") {
	EnvFixture fx;
	RegisterProbeCopyTo(fx.conn);

	// More rows than one chunk, so the batch callback sees real batches. Two options of the function's own; the
	// engine's USE_TMP_FILE is consumed before bind and not reported.
	const auto path = duckdb::TestCreatePath("v2_copy_probe.out");
	copy_to_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r AS a, r::VARCHAR AS b FROM range(5000) t(r)", path, "probe_copy",
	                                         ", TAG 'x', FLAG")) == 5000);

	// Bind saw the columns of the SELECT and the target path; an index past the columns is refused.
	REQUIRE(copy_to_probe.calls[TO_BIND].load() == 1);
	REQUIRE(copy_to_probe.bind_file_path == path);
	REQUIRE(copy_to_probe.column_count == 2);
	REQUIRE(copy_to_probe.column_names[0] == "a");
	REQUIRE(copy_to_probe.column_names[1] == "b");
	REQUIRE(copy_to_probe.column_types[0] == DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	REQUIRE(copy_to_probe.column_types[1] == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	REQUIRE(copy_to_probe.oob_type_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(copy_to_probe.oob_name_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(copy_to_probe.oob_option_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	// Options arrive by name: a bare option reads as true.
	REQUIRE(copy_to_probe.options == "flag=true\ntag=x\n");

	// The batch size callback ran once, after bind.
	REQUIRE(copy_to_probe.calls[TO_BATCH_SIZE].load() == 1);

	// One file: init and finalize ran once, with the COPY target as the path.
	REQUIRE(copy_to_probe.calls[TO_INIT].load() == 1);
	REQUIRE(copy_to_probe.file_path == path);
	REQUIRE(copy_to_probe.calls[TO_FINALIZE].load() == 1);

	// Every row went through a batch, and every batch was flushed.
	REQUIRE(copy_to_probe.calls[TO_BATCH].load() >= 1);
	REQUIRE(copy_to_probe.calls[TO_FLUSH].load() == copy_to_probe.calls[TO_BATCH].load());
	REQUIRE(copy_to_probe.rows.load() == 5000);
	REQUIRE(copy_to_probe.second_take_rc.load() == DUCKDB_V2_ERROR_INPUT_INVALID);

	// The data slots reached every phase they are defined for.
	for (int phase = 0; phase < TO_PHASE_COUNT; phase++) {
		REQUIRE(copy_to_probe.user_data[phase].load() == &copy_user_marker);
	}
	for (int phase = TO_BATCH_SIZE; phase < TO_PHASE_COUNT; phase++) {
		REQUIRE(copy_to_probe.bind_data[phase].load() == &copy_bind_marker);
	}
	for (int phase = TO_BATCH; phase < TO_PHASE_COUNT; phase++) {
		REQUIRE(copy_to_probe.init_data[phase].load() == &copy_init_marker);
	}
	REQUIRE(copy_to_probe.batch_data_in_flush.load() == &copy_batch_marker);

	// Each batch's data was released after its flush, and the file's init data and the statement's bind data with
	// the statement.
	REQUIRE(copy_to_probe.batch_data_destroys.load() == copy_to_probe.calls[TO_BATCH].load());
	REQUIRE(copy_to_probe.init_data_destroys.load() == 1);
	REQUIRE(copy_to_probe.bind_data_destroys.load() == 1);
	// The user data lives with the registered function.
	REQUIRE(copy_to_probe.user_data_destroys.load() == 0);
}

// ===========================================================================
// COPY TO runs on several threads: batch copy when the insertion order is kept, parallel copy otherwise.
// ===========================================================================

namespace {

// Whether the plan as JSON has an operator of exactly this name.
bool PlanHasOperator(const std::string &plan, const std::string &name) {
	const std::string key = "\"name\"";
	for (auto pos = plan.find(key); pos != std::string::npos; pos = plan.find(key, pos + key.size())) {
		auto open = plan.find('"', plan.find(':', pos + key.size()));
		auto close = plan.find('"', open + 1);
		if (open != std::string::npos && close != std::string::npos &&
		    plan.compare(open + 1, close - open - 1, name) == 0) {
			return true;
		}
	}
	return false;
}

// Checks the copy runs through the named operator alone.
void RequireCopyOperator(duckdb_v2_connection_handle conn, const std::string &statement, const std::string &name) {
	auto plan = ExplainPlan(conn, statement);
	REQUIRE(PlanHasOperator(plan, name));
	REQUIRE(PlanHasOperator(plan, name == "COPY_TO_FILE" ? "BATCH_COPY_TO_FILE" : "COPY_TO_FILE") == false);
}

// Runs the copy, checking every row arrives, every batch is flushed, and flushes of the file never overlap.
void RunModeCopy(duckdb_v2_connection_handle conn, const std::string &statement, idx_t row_count, bool concurrent) {
	copy_to_probe.Reset();
	copy_to_probe.await_concurrent_batch = concurrent;
	REQUIRE(RunCopy(conn, statement) == static_cast<int64_t>(row_count));
	REQUIRE(copy_to_probe.rows.load() == row_count);
	REQUIRE(copy_to_probe.calls[TO_FLUSH].load() == copy_to_probe.calls[TO_BATCH].load());
	REQUIRE(copy_to_probe.calls[TO_INIT].load() == 1);
	REQUIRE(copy_to_probe.calls[TO_FINALIZE].load() == 1);
	REQUIRE(copy_to_probe.max_flushes_in_flight.load() == 1);
}

} // namespace

TEST_CASE("V2 copy: COPY TO execution mode", "[capi_v2][copy_function]") {
	EnvFixture fx;
	// Written on one thread, so the table holds full row groups only and every scan hands out whole vectors.
	const idx_t row_count = 4 * DEFAULT_ROW_GROUP_SIZE;
	ExecSQL(fx.conn, "SET threads = 1");
	ExecSQL(fx.conn, "CREATE TABLE mode_source AS SELECT r AS a, r::VARCHAR AS b FROM range(" +
	                     std::to_string(row_count) + ") t(r)");
	ExecSQL(fx.conn, "SET threads = 4");
	// Overlapping callbacks are only asserted where threads can run side by side.
	const bool concurrent = std::thread::hardware_concurrency() > 1;
	const idx_t vector_batches = row_count / STANDARD_VECTOR_SIZE;
	RegisterProbeCopyTo(fx.conn, "sized_copy", ProbeToSmallBatchSize);
	RegisterProbeCopyTo(fx.conn, "default_size_copy", ProbeToDefaultBatchSize);
	RegisterProbeCopyTo(fx.conn, "unsized_copy", nullptr);
	const auto path = duckdb::TestCreatePath("v2_copy_mode.out");
	auto statement = [&](std::string_view format) {
		return CopyToStatement("SELECT * FROM mode_source", path, format);
	};

	SECTION("insertion order kept") {
		// With a batch size callback, batches are prepared on several threads and flushed in order.
		RequireCopyOperator(fx.conn, statement("sized_copy"), "BATCH_COPY_TO_FILE");
		RunModeCopy(fx.conn, statement("sized_copy"), row_count, concurrent);
		REQUIRE(copy_to_probe.max_batch_rows.load() < SMALL_BATCH_SIZE + STANDARD_VECTOR_SIZE);
		if (concurrent) {
			REQUIRE(copy_to_probe.max_batches_in_flight.load() > 1);
		}

		// A callback that sets no target still gets the batch copy, cutting a batch per vector.
		RequireCopyOperator(fx.conn, statement("default_size_copy"), "BATCH_COPY_TO_FILE");
		RunModeCopy(fx.conn, statement("default_size_copy"), row_count, false);
		REQUIRE(copy_to_probe.calls[TO_BATCH].load() == vector_batches);
		REQUIRE(copy_to_probe.max_batch_rows.load() == STANDARD_VECTOR_SIZE);

		// Without a batch size callback, each chunk is a batch, sunk on one thread.
		RequireCopyOperator(fx.conn, statement("unsized_copy"), "COPY_TO_FILE");
		RunModeCopy(fx.conn, statement("unsized_copy"), row_count, false);
		REQUIRE(copy_to_probe.calls[TO_BATCH_SIZE].load() == 0);
		REQUIRE(copy_to_probe.calls[TO_BATCH].load() == vector_batches);
		REQUIRE(copy_to_probe.max_batch_rows.load() == STANDARD_VECTOR_SIZE);
		REQUIRE(copy_to_probe.max_batches_in_flight.load() == 1);
	}
	SECTION("insertion order not kept") {
		// Every function gets the parallel copy, which prepares batches on several threads as they come.
		ExecSQL(fx.conn, "SET preserve_insertion_order = false");
		RequireCopyOperator(fx.conn, statement("sized_copy"), "COPY_TO_FILE");
		RunModeCopy(fx.conn, statement("sized_copy"), row_count, concurrent);
		REQUIRE(copy_to_probe.max_batch_rows.load() < SMALL_BATCH_SIZE + STANDARD_VECTOR_SIZE);
		if (concurrent) {
			REQUIRE(copy_to_probe.max_batches_in_flight.load() > 1);
		}

		RequireCopyOperator(fx.conn, statement("unsized_copy"), "COPY_TO_FILE");
		RunModeCopy(fx.conn, statement("unsized_copy"), row_count, concurrent);
		REQUIRE(copy_to_probe.calls[TO_BATCH].load() == vector_batches);
		REQUIRE(copy_to_probe.max_batch_rows.load() == STANDARD_VECTOR_SIZE);
		if (concurrent) {
			REQUIRE(copy_to_probe.max_batches_in_flight.load() > 1);
		}
	}
}

// ===========================================================================
// The batch size callback decides where batches are cut when the statement sets no BATCH_SIZE.
// ===========================================================================

// The batch counts below follow from the default chunk size, so the test only holds for the default vector size.
#if (STANDARD_VECTOR_SIZE == DEFAULT_STANDARD_VECTOR_SIZE)
TEST_CASE("V2 copy: COPY TO batch size callback", "[capi_v2][copy_function]") {
	EnvFixture fx;
	// One sink thread, so the batch count follows from the chunk sizes alone.
	ExecSQL(fx.conn, "SET threads = 1");
	RegisterProbeCopyTo(fx.conn, "chunked_copy", nullptr);
	RegisterProbeCopyTo(fx.conn, "whole_copy");

	// Without a batch size every sunk chunk is a batch: 2048, 2048 and 904 rows.
	const auto path = duckdb::TestCreatePath("v2_copy_batch_size.out");
	copy_to_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r FROM range(5000) t(r)", path, "chunked_copy")) == 5000);
	REQUIRE(copy_to_probe.calls[TO_BATCH_SIZE].load() == 0);
	REQUIRE(copy_to_probe.calls[TO_BATCH].load() == 3);
	REQUIRE(copy_to_probe.rows.load() == 5000);

	// The callback asks for batches larger than the input: everything arrives as one batch.
	copy_to_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r FROM range(5000) t(r)", path, "whole_copy")) == 5000);
	REQUIRE(copy_to_probe.calls[TO_BATCH_SIZE].load() == 1);
	REQUIRE(copy_to_probe.calls[TO_BATCH].load() == 1);
	REQUIRE(copy_to_probe.rows.load() == 5000);

	// The statement's own BATCH_SIZE wins, and the callback is not consulted.
	copy_to_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r FROM range(5000) t(r)", path, "whole_copy",
	                                         ", BATCH_SIZE 4096")) == 5000);
	REQUIRE(copy_to_probe.calls[TO_BATCH_SIZE].load() == 0);
	REQUIRE(copy_to_probe.calls[TO_BATCH].load() == 2);
	REQUIRE(copy_to_probe.rows.load() == 5000);
}
#endif

// ===========================================================================
// Only the batch and flush callbacks are required on the COPY TO side; the others leave their slots empty.
// ===========================================================================

TEST_CASE("V2 copy: COPY TO optional callbacks and empty data slots", "[capi_v2][copy_function]") {
	EnvFixture fx;

	auto function = MakeCopy(fx.conn, "bare_copy");
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ProbeToBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ProbeToFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyCopy(&function);

	const auto path = duckdb::TestCreatePath("v2_copy_bare.out");
	copy_to_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r FROM range(10) t(r)", path, "bare_copy")) == 10);

	REQUIRE(copy_to_probe.calls[TO_BIND].load() == 0);
	REQUIRE(copy_to_probe.calls[TO_INIT].load() == 0);
	REQUIRE(copy_to_probe.calls[TO_FINALIZE].load() == 0);
	REQUIRE(copy_to_probe.calls[TO_BATCH].load() >= 1);
	REQUIRE(copy_to_probe.calls[TO_FLUSH].load() == copy_to_probe.calls[TO_BATCH].load());
	REQUIRE(copy_to_probe.rows.load() == 10);

	// Nothing was set, so every slot reads as null.
	REQUIRE(copy_to_probe.user_data[TO_BATCH].load() == nullptr);
	REQUIRE(copy_to_probe.bind_data[TO_BATCH].load() == nullptr);
	REQUIRE(copy_to_probe.init_data[TO_BATCH].load() == nullptr);
	REQUIRE(copy_to_probe.user_data[TO_FLUSH].load() == nullptr);
	REQUIRE(copy_to_probe.bind_data[TO_FLUSH].load() == nullptr);
	REQUIRE(copy_to_probe.init_data[TO_FLUSH].load() == nullptr);
	// The batch data was set by the batch callback, so it did reach the flush.
	REQUIRE(copy_to_probe.batch_data_in_flush.load() == &copy_batch_marker);
	REQUIRE(copy_to_probe.batch_data_destroys.load() == copy_to_probe.calls[TO_BATCH].load());

	// A batch callback that never takes its input leaves the engine to release it.
	auto untaken = MakeCopy(fx.conn, "untaken_copy");
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(untaken, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(untaken, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterCopy(fx.conn, untaken, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyCopy(&untaken);
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r FROM range(10) t(r)", path, "untaken_copy")) == 10);

	// A COPY TO only function cannot be read from.
	ExecSQL(fx.conn, "CREATE TABLE t(a BIGINT)");
	REQUIRE(RunFailingCopy(fx.conn, CopyFromStatement("t", "nowhere", "untaken_copy")) ==
	        DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED);
}

// ===========================================================================
// Errors
// ===========================================================================

// An error set in a callback's slot fails the statement with its code.
TEST_CASE("V2 copy: callback errors propagate to the result", "[capi_v2][copy_function]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "CREATE TABLE target(a BIGINT)");

	// Registers a COPY TO function with the given bind, batch size and batch callbacks.
	auto register_to = [&](const char *name, duckdb_v2_copy_to_bind_callback_fn bind,
	                       duckdb_v2_copy_to_batch_size_callback_fn batch_size,
	                       duckdb_v2_copy_to_batch_callback_fn batch) {
		auto function = MakeCopy(fx.conn, name);
		if (bind) {
			REQUIRE(duckdb_v2_copy_to_set_bind_callback(function, bind, nullptr) == DUCKDB_V2_ERROR_NONE);
		}
		if (batch_size) {
			REQUIRE(duckdb_v2_copy_to_set_batch_size_callback(function, batch_size, nullptr) == DUCKDB_V2_ERROR_NONE);
		}
		REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, batch, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
		TestDestroyCopy(&function);
	};
	register_to("to_batch_fails", nullptr, nullptr, FailingToBatch);
	register_to("to_bind_fails", FailingToBind, nullptr, ToNoopBatch);
	register_to("to_batch_size_fails", nullptr, FailingToBatchSize, ToNoopBatch);
	register_to("to_batch_size_zero", nullptr, ZeroToBatchSize, ToNoopBatch);
	register_to("to_batch_size_empty", nullptr, EmptyToBatchSize, ToNoopBatch);

	// The callback's code round-trips through the engine's exception machinery.
	const auto path = duckdb::TestCreatePath("v2_copy_fails.out");
	const std::string source = "SELECT r FROM range(10) t(r)";
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "to_batch_fails")) == DUCKDB_V2_ERROR_IO_GENERAL);
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "to_bind_fails")) == DUCKDB_V2_ERROR_IO_GENERAL);
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "to_batch_size_fails")) ==
	        DUCKDB_V2_ERROR_IO_GENERAL);
	// A batch size of 0 should fail.
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "to_batch_size_zero")) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	// A batch size callback that sets no target does not fail.
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "to_batch_size_empty")) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 copy: registration refusals", "[capi_v2][copy_function]") {
	EnvFixture fx;

	// No name.
	{
		duckdb_v2_copy_function_handle function = nullptr;
		REQUIRE(TestCreateCopy(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		TestDestroyCopy(&function);
	}

	// Neither side set.
	{
		auto function = MakeCopy(fx.conn, "copy_no_side");
		REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		TestDestroyCopy(&function);
	}

	// A COPY TO side without its batch, then without its flush callback.
	{
		auto function = MakeCopy(fx.conn, "copy_to_no_batch");
		REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		TestDestroyCopy(&function);
	}
	{
		auto function = MakeCopy(fx.conn, "copy_to_no_flush");
		REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		TestDestroyCopy(&function);
	}

	// A COPY FROM side reading through a table function that does not exist.
	{
		auto function = MakeCopy(fx.conn, "copy_from_missing");
		REQUIRE(duckdb_v2_copy_from_set_table_function(function, "no_such_reader", 14, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(TestRegisterCopy(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		TestDestroyCopy(&function);
	}
}

TEST_CASE("V2 copy: null arguments and destroy null-safety", "[capi_v2][copy_function]") {
	EnvFixture fx;

	duckdb_v2_copy_function_handle function = nullptr;
	REQUIRE(TestCreateCopy(nullptr, &function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(function == nullptr);
	REQUIRE(TestCreateCopy(fx.factory, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	REQUIRE(TestCreateCopy(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_function_set_name(function, nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_set_user_data(function, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(nullptr, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_from_set_table_function(nullptr, "reader", 6, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_from_set_table_function(function, nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(TestRegisterCopy(fx.conn, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	idx_t count = 0;
	duckdb_v2_logical_type_handle type = nullptr;
	const char *name = nullptr;
	idx_t name_length = 0;
	const char *path = nullptr;
	idx_t path_length = 0;
	duckdb_v2_value_handle value = nullptr;
	duckdb_v2_column_data_collection_handle input = nullptr;
	void *data = nullptr;
	REQUIRE(duckdb_v2_copy_to_bind_get_column_count(nullptr, &count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_get_column_type(nullptr, 0, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_get_column_name(nullptr, 0, &name, &name_length, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_get_option_value(nullptr, 0, &value, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_batch_size_set_target(nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_init_get_file_path(nullptr, &path, &path_length, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_batch_take_input(nullptr, &input, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_flush_get_batch_data(nullptr, &data, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_finalize_get_init_data(nullptr, &data, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	TestDestroyCopy(&function);

	REQUIRE(TestDestroyCopy(nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_copy_function_handle null_function = nullptr;
	REQUIRE(TestDestroyCopy(&null_function) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 copy: set_file_extension", "[capi_v2][copy_function]") {
	EnvFixture fx;
	auto function = MakeCopy(fx.conn, "v2_copy_ext");
	std::string_view extension = "summary";
	REQUIRE(duckdb_v2_copy_function_set_file_extension(function, extension.data(), extension.size(), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	std::string_view dotted = ".summary";
	REQUIRE(duckdb_v2_copy_function_set_file_extension(function, dotted.data(), dotted.size(), nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_set_file_extension(function, nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_set_file_extension(nullptr, extension.data(), extension.size(), nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	TestDestroyCopy(&function);
}

// ===========================================================================
// Declared options: the engine validates the names, directions and types of the statement's options.
// ===========================================================================

TEST_CASE("V2 copy: declared options", "[capi_v2][copy_function]") {
	EnvFixture fx;
	auto function = MakeCopy(fx.conn, "declared_copy");
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);

	duckdb_v2_logical_type_handle varchar = nullptr;
	duckdb_v2_logical_type_handle integer = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_from_id(FactoryOf(fx.conn), DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, nullptr,
	                                              nullptr, nullptr, 0, &varchar, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_factory_create_type_from_id(FactoryOf(fx.conn), DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, nullptr,
	                                              nullptr, nullptr, 0, &integer, nullptr) == DUCKDB_V2_ERROR_NONE);

	std::string_view tag = "tag";
	std::string_view level = "level";
	std::string_view skip = "skip_rows";
	REQUIRE(duckdb_v2_copy_function_add_option(function, tag.data(), tag.size(), varchar,
	                                           DUCKDB_V2_COPY_OPTION_MODE_WRITE, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_function_add_option(function, level.data(), level.size(), integer,
	                                           DUCKDB_V2_COPY_OPTION_MODE_READ_WRITE, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_function_add_option(function, skip.data(), skip.size(), integer,
	                                           DUCKDB_V2_COPY_OPTION_MODE_READ, nullptr) == DUCKDB_V2_ERROR_NONE);
	// declaring a name again replaces the declaration, here moving LEVEL to a VARCHAR
	REQUIRE(duckdb_v2_copy_function_add_option(function, level.data(), level.size(), varchar,
	                                           DUCKDB_V2_COPY_OPTION_MODE_READ_WRITE, nullptr) == DUCKDB_V2_ERROR_NONE);

	// invalid arguments
	REQUIRE(duckdb_v2_copy_function_add_option(nullptr, tag.data(), tag.size(), varchar,
	                                           DUCKDB_V2_COPY_OPTION_MODE_WRITE,
	                                           nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_add_option(function, tag.data(), tag.size(), nullptr,
	                                           DUCKDB_V2_COPY_OPTION_MODE_WRITE,
	                                           nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_add_option(function, nullptr, 1, varchar, DUCKDB_V2_COPY_OPTION_MODE_WRITE,
	                                           nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_add_option(function, "", 0, varchar, DUCKDB_V2_COPY_OPTION_MODE_WRITE, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_function_add_option(function, tag.data(), tag.size(), varchar,
	                                           static_cast<DUCKDB_V2_COPY_OPTION_MODE>(99),
	                                           nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	REQUIRE(duckdb_v2_connection_register_copy_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_copy_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&varchar);
	duckdb_v2_logical_type_destroy(&integer);

	const auto path = duckdb::TestCreatePath("v2_copy_declared.out");
	const std::string source = "SELECT r FROM range(10) t(r)";
	// declared options are accepted, in any casing
	REQUIRE(RunCopy(fx.conn, CopyToStatement(source, path, "declared_copy", ", TAG 'x', LEVEL 'high'")) == 10);
	REQUIRE(RunCopy(fx.conn, CopyToStatement(source, path, "declared_copy", ", Tag 'x'")) == 10);
	// an undeclared option is rejected
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "declared_copy", ", UNDECLARED 1")) !=
	        DUCKDB_V2_ERROR_NONE);
	// an option declared for the other direction is rejected
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "declared_copy", ", SKIP_ROWS 1")) !=
	        DUCKDB_V2_ERROR_NONE);
	// the value is validated against the declared type
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement(source, path, "declared_copy", ", TAG")) != DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 copy: options stay unvalidated until one is declared", "[capi_v2][copy_function]") {
	EnvFixture fx;
	RegisterProbeCopyTo(fx.conn);
	const auto path = duckdb::TestCreatePath("v2_copy_undeclared.out");
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT r FROM range(10) t(r)", path, "probe_copy",
	                                         ", WHATEVER 1, OTHER 'x'")) == 10);
}

// ===========================================================================
// Bind stats: the callback reads the statistics of the columns being written.
// ===========================================================================

struct BindStatsProbe {
	std::atomic<idx_t> calls {0};
	std::atomic<void *> user_data {nullptr};
	std::atomic<void *> bind_data {nullptr};
	idx_t column_count = 0;
	bool can_have_null[2] = {true, false};
	std::string values[2];
	DUCKDB_V2_ERROR oob_rc = DUCKDB_V2_ERROR_NONE;

	void Reset() {
		calls = 0;
		user_data = nullptr;
		bind_data = nullptr;
		column_count = 0;
		can_have_null[0] = true;
		can_have_null[1] = false;
		values[0].clear();
		values[1].clear();
		oob_rc = DUCKDB_V2_ERROR_NONE;
	}
} bind_stats_probe;

int bind_stats_user_marker = 0;
int bind_stats_bind_marker = 0;

void BindStatsToBind(duckdb_v2_copy_to_bind_info_handle info, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque bind_data = {&bind_stats_bind_marker, nullptr, nullptr};
	duckdb_v2_copy_to_bind_set_bind_data(info, &bind_data, err);
}

void BindStatsCallback(duckdb_v2_copy_to_bind_stats_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	bind_stats_probe.calls++;
	void *data = nullptr;
	if (duckdb_v2_copy_to_bind_stats_get_user_data(info, &data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	bind_stats_probe.user_data = data;
	if (duckdb_v2_copy_to_bind_stats_get_bind_data(info, &data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	bind_stats_probe.bind_data = data;
	idx_t count = 0;
	if (duckdb_v2_copy_to_bind_stats_get_column_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	bind_stats_probe.column_count = count;
	for (idx_t i = 0; i < count && i < 2; i++) {
		duckdb_v2_stats_handle stats = nullptr;
		if (duckdb_v2_copy_to_bind_stats_get_column_stats(info, i, &stats, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		bool can_have_null = false;
		duckdb_v2_value_handle value = nullptr;
		if (duckdb_v2_stats_can_have_null(stats, &can_have_null, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_stats_get_value(stats, &value, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		bind_stats_probe.can_have_null[i] = can_have_null;
		bind_stats_probe.values[i] = RenderOption(value);
		duckdb_v2_value_destroy(&value);
	}
	duckdb_v2_stats_handle oob = nullptr;
	bind_stats_probe.oob_rc = duckdb_v2_copy_to_bind_stats_get_column_stats(info, count, &oob, nullptr);
}

void FailingBindStats(duckdb_v2_copy_to_bind_stats_info_handle, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_IO_GENERAL);
	std::string_view text_str = "copy to bind stats failed on purpose";
	duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
}

void RegisterBindStatsCopy(duckdb_v2_connection_handle conn, std::string_view name,
                           duckdb_v2_copy_to_bind_stats_callback_fn callback) {
	auto function = MakeCopy(conn, name);
	duckdb_v2_opaque user_data = {&bind_stats_user_marker, nullptr, nullptr};
	REQUIRE(duckdb_v2_copy_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_bind_callback(function, BindStatsToBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_bind_stats_callback(function, callback, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_copy_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_copy_function_destroy(&function);
}

TEST_CASE("V2 copy: COPY TO bind stats", "[capi_v2][copy_function]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "CREATE TABLE stats_src(a INTEGER NOT NULL, b INTEGER)");
	ExecSQL(fx.conn, "INSERT INTO stats_src VALUES (3, 10), (5, NULL), (9, 40)");
	RegisterBindStatsCopy(fx.conn, "stats_copy", BindStatsCallback);

	const auto path = duckdb::TestCreatePath("v2_copy_bind_stats.out");
	bind_stats_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT a, b FROM stats_src", path, "stats_copy")) == 3);
	REQUIRE(bind_stats_probe.calls.load() >= 1);
	REQUIRE(bind_stats_probe.user_data.load() == &bind_stats_user_marker);
	REQUIRE(bind_stats_probe.bind_data.load() == &bind_stats_bind_marker);
	REQUIRE(bind_stats_probe.column_count == 2);
	// the table's own statistics: a is never NULL, b may be
	REQUIRE(bind_stats_probe.can_have_null[0] == false);
	REQUIRE(bind_stats_probe.can_have_null[1] == true);
	REQUIRE(bind_stats_probe.values[0].find("3") != std::string::npos);
	REQUIRE(bind_stats_probe.values[0].find("9") != std::string::npos);
	REQUIRE(bind_stats_probe.values[1].find("10") != std::string::npos);
	REQUIRE(bind_stats_probe.values[1].find("40") != std::string::npos);
	REQUIRE(bind_stats_probe.oob_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// a column the optimizer knows nothing about still gets statistics
	bind_stats_probe.Reset();
	REQUIRE(RunCopy(fx.conn, CopyToStatement("SELECT random()::INTEGER AS a, 1 AS b", path, "stats_copy")) == 1);
	REQUIRE(bind_stats_probe.column_count == 2);
	REQUIRE(bind_stats_probe.can_have_null[1] == false);
}

TEST_CASE("V2 copy: COPY TO bind stats errors propagate", "[capi_v2][copy_function]") {
	EnvFixture fx;
	RegisterBindStatsCopy(fx.conn, "failing_stats_copy", FailingBindStats);
	const auto path = duckdb::TestCreatePath("v2_copy_bind_stats_fail.out");
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement("SELECT 1 AS a", path, "failing_stats_copy")) ==
	        DUCKDB_V2_ERROR_IO_GENERAL);
}

TEST_CASE("V2 copy: bind stats null arguments", "[capi_v2][copy_function]") {
	REQUIRE(duckdb_v2_copy_to_set_bind_stats_callback(nullptr, BindStatsCallback, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_stats_get_user_data(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_stats_get_bind_data(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_stats_get_column_count(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_bind_stats_get_column_stats(nullptr, 0, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

// ===========================================================================
// COPY TO select: the function has the engine cast columns before they are written.
// ===========================================================================

namespace {

struct SelectProbe {
	std::atomic<idx_t> calls {0};
	void *user_data = nullptr;
	DUCKDB_V2_COPY_TO_KIND kind = DUCKDB_V2_COPY_TO_KIND_FILE;
	idx_t column_count = 0;
	std::string names[2];
	DUCKDB_V2_LOGICAL_TYPE_ID types[2] = {DUCKDB_V2_LOGICAL_TYPE_ID_INVALID, DUCKDB_V2_LOGICAL_TYPE_ID_INVALID};
	DUCKDB_V2_ERROR oob_name_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR oob_type_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR oob_set_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_type_rc = DUCKDB_V2_ERROR_NONE;
	// What to cast: the column, and the type (owned by the test), or none
	idx_t cast_column = 0;
	duckdb_v2_logical_type_handle cast_type = nullptr;
	// Also set the column's own type on the other column, which casts nothing
	bool set_own_type = false;

	void Reset() {
		calls = 0;
		user_data = nullptr;
		kind = DUCKDB_V2_COPY_TO_KIND_FILE;
		column_count = 0;
		names[0].clear();
		names[1].clear();
		types[0] = types[1] = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
		oob_name_rc = oob_type_rc = oob_set_rc = null_type_rc = DUCKDB_V2_ERROR_NONE;
		cast_column = 0;
		cast_type = nullptr;
		set_own_type = false;
	}
} select_probe;

void SelectCallback(duckdb_v2_copy_to_select_info_handle info, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	select_probe.calls++;
	if (duckdb_v2_copy_to_select_get_user_data(info, &select_probe.user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_select_get_kind(info, &select_probe.kind, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_select_get_column_count(info, &select_probe.column_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < select_probe.column_count && i < 2; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_logical_type_handle type = nullptr;
		if (duckdb_v2_copy_to_select_get_column_name(info, i, &name, &name_length, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_copy_to_select_get_column_type(info, i, &type, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		select_probe.names[i] = std::string(name, name_length);
		auto rc = duckdb_v2_logical_type_get_id(type, &select_probe.types[i], err);
		if (select_probe.set_own_type && i != select_probe.cast_column && rc == DUCKDB_V2_ERROR_NONE) {
			rc = duckdb_v2_copy_to_select_set_column_type(info, i, type, err);
		}
		duckdb_v2_logical_type_destroy(&type);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	const char *oob_name = nullptr;
	idx_t oob_name_length = 0;
	duckdb_v2_logical_type_handle oob_type = nullptr;
	const auto count = select_probe.column_count;
	select_probe.oob_name_rc =
	    duckdb_v2_copy_to_select_get_column_name(info, count, &oob_name, &oob_name_length, nullptr);
	select_probe.oob_type_rc = duckdb_v2_copy_to_select_get_column_type(info, count, &oob_type, nullptr);
	select_probe.null_type_rc = duckdb_v2_copy_to_select_set_column_type(info, 0, nullptr, nullptr);
	if (select_probe.cast_type) {
		select_probe.oob_set_rc =
		    duckdb_v2_copy_to_select_set_column_type(info, count, select_probe.cast_type, nullptr);
		duckdb_v2_copy_to_select_set_column_type(info, select_probe.cast_column, select_probe.cast_type, err);
	}
}

void FailingSelect(duckdb_v2_copy_to_select_info_handle, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_IO_GENERAL);
	std::string_view text_str = "copy to select failed on purpose";
	duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
}

void RegisterSelectCopy(duckdb_v2_connection_handle conn, std::string_view name,
                        duckdb_v2_copy_to_select_callback_fn callback) {
	auto function = MakeCopy(conn, name);
	duckdb_v2_opaque user_data = {&copy_user_marker, nullptr, nullptr};
	REQUIRE(duckdb_v2_copy_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_select_callback(function, callback, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_bind_callback(function, ProbeToBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ProbeToBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_copy_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_copy_function_destroy(&function);
}

} // namespace

TEST_CASE("V2 copy: COPY TO select casts columns", "[capi_v2][copy_function]") {
	EnvFixture fx;
	RegisterSelectCopy(fx.conn, "select_copy", SelectCallback);
	ExecSQL(fx.conn, "CREATE TABLE select_src AS SELECT r::HUGEINT AS h, r::VARCHAR AS v FROM range(3000) t(r)");
	const auto path = duckdb::TestCreatePath("v2_copy_select.out");
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	// The callback sees the query's columns, with their aliases, and casts the first to VARCHAR: the bind callback
	// sees the cast type under the same name.
	select_probe.Reset();
	select_probe.cast_type = varchar;
	copy_to_probe.Reset();
	const auto statement = CopyToStatement("SELECT h AS renamed, v FROM select_src", path, "select_copy");
	REQUIRE(RunCopy(fx.conn, statement) == 3000);
	REQUIRE(select_probe.calls.load() == 1);
	REQUIRE(select_probe.user_data == &copy_user_marker);
	REQUIRE(select_probe.kind == DUCKDB_V2_COPY_TO_KIND_FILE);
	REQUIRE(select_probe.column_count == 2);
	REQUIRE(select_probe.names[0] == "renamed");
	REQUIRE(select_probe.names[1] == "v");
	REQUIRE(select_probe.types[0] == DUCKDB_V2_LOGICAL_TYPE_ID_HUGEINT);
	REQUIRE(select_probe.types[1] == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	REQUIRE(select_probe.oob_name_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(select_probe.oob_type_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(select_probe.oob_set_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(select_probe.null_type_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(copy_to_probe.column_names[0] == "renamed");
	REQUIRE(copy_to_probe.column_names[1] == "v");
	REQUIRE(copy_to_probe.column_types[0] == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	REQUIRE(copy_to_probe.column_types[1] == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	REQUIRE(copy_to_probe.rows.load() == 3000);
	// the cast is planned as a projection on top of the query
	const auto plain = CopyToStatement("SELECT * FROM select_src", path, "select_copy");
	REQUIRE(ExplainPlan(fx.conn, plain).find("PROJECTION") != std::string::npos);

	// Without a cast, or setting a column's own type, the columns are written as they are, with no projection.
	select_probe.Reset();
	select_probe.set_own_type = true;
	select_probe.cast_column = 99;
	copy_to_probe.Reset();
	REQUIRE(RunCopy(fx.conn, plain) == 3000);
	REQUIRE(copy_to_probe.column_types[0] == DUCKDB_V2_LOGICAL_TYPE_ID_HUGEINT);
	REQUIRE(copy_to_probe.column_types[1] == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	REQUIRE(ExplainPlan(fx.conn, plain).find("PROJECTION") == std::string::npos);

	// The cast is strict, as in SQL: a value it cannot convert fails the statement rather than becoming NULL.
	select_probe.Reset();
	select_probe.cast_column = 1;
	select_probe.cast_type = integer;
	ExecSQL(fx.conn, "INSERT INTO select_src VALUES (1, 'not a number')");
	REQUIRE(RunFailingCopy(fx.conn, plain) == DUCKDB_V2_ERROR_TYPE_CONVERSION);

	// An error of the callback fails the statement with its code.
	RegisterSelectCopy(fx.conn, "failing_select_copy", FailingSelect);
	REQUIRE(RunFailingCopy(fx.conn, CopyToStatement("SELECT 1 AS a", path, "failing_select_copy")) ==
	        DUCKDB_V2_ERROR_IO_GENERAL);

	duckdb_v2_logical_type_destroy(&varchar);
	duckdb_v2_logical_type_destroy(&integer);
}

TEST_CASE("V2 copy: COPY TO select knows an export", "[capi_v2][copy_function]") {
	EnvFixture fx;
	RegisterSelectCopy(fx.conn, "export_copy", SelectCallback);
	ExecSQL(fx.conn, "CREATE TABLE exported AS SELECT 1::HUGEINT AS h");
	select_probe.Reset();
	const auto dir = duckdb::TestCreatePath("v2_copy_select_export");
	ExecSQL(fx.conn, "EXPORT DATABASE '" + dir + "' (FORMAT export_copy)");
	REQUIRE(select_probe.calls.load() == 1);
	REQUIRE(select_probe.kind == DUCKDB_V2_COPY_TO_KIND_EXPORT_DATABASE);
	REQUIRE(select_probe.names[0] == "h");
}

TEST_CASE("V2 copy: select null arguments", "[capi_v2][copy_function]") {
	REQUIRE(duckdb_v2_copy_to_set_select_callback(nullptr, SelectCallback, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	void *data = nullptr;
	REQUIRE(duckdb_v2_copy_to_select_get_user_data(nullptr, &data, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	DUCKDB_V2_COPY_TO_KIND kind = DUCKDB_V2_COPY_TO_KIND_FILE;
	REQUIRE(duckdb_v2_copy_to_select_get_kind(nullptr, &kind, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	idx_t count = 0;
	REQUIRE(duckdb_v2_copy_to_select_get_column_count(nullptr, &count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	const char *name = nullptr;
	idx_t name_length = 0;
	REQUIRE(duckdb_v2_copy_to_select_get_column_name(nullptr, 0, &name, &name_length, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_copy_to_select_get_column_type(nullptr, 0, &type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_copy_to_select_set_column_type(nullptr, 0, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

// ===========================================================================
// COPY TO statistics: per-column statistics in RETURN_STATS.
// ===========================================================================

namespace {

std::atomic<DUCKDB_V2_ERROR> column_statistic_null_rc {DUCKDB_V2_ERROR_NONE};

// Reports statistics of two columns, from values it destroys right after: the engine keeps copies.
void ColumnStatistics(duckdb_v2_copy_to_statistics_info_handle info, duckdb_v2_context_handle context,
                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_copy_to_statistics_set_row_count(info, 3, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto set = [&](std::string_view column, std::string_view name, duckdb_v2_value_handle value) {
		auto rc = duckdb_v2_copy_to_statistics_set_column_statistic(info, column.data(), column.size(), name.data(),
		                                                            name.size(), value, err);
		duckdb_v2_value_destroy(&value);
		return rc == DUCKDB_V2_ERROR_NONE;
	};
	// the second report of a statistic replaces the first
	if (!set("a", "min", MakeVarcharValue(factory, "zero")) || !set("a", "min", MakeInt64Value(factory, 1)) ||
	    !set("a", "null_count", MakeInt64Value(factory, 0)) || !set("s.b", "max", MakeBoolValue(factory, true))) {
		return;
	}
	column_statistic_null_rc =
	    duckdb_v2_copy_to_statistics_set_column_statistic(info, "a", 1, "min", 3, nullptr, nullptr);
}

} // namespace

TEST_CASE("V2 copy: COPY TO reports column statistics", "[capi_v2][copy_function]") {
	EnvFixture fx;
	auto function = MakeCopy(fx.conn, "column_stats_copy");
	REQUIRE(duckdb_v2_copy_to_set_batch_callback(function, ToNoopBatch, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_flush_callback(function, ToNoopFlush, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_copy_to_set_statistics_callback(function, ColumnStatistics, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_copy_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_copy_function_destroy(&function);

	const auto path = duckdb::TestCreatePath("v2_copy_column_stats.out");
	const auto copy = CopyToStatement("SELECT r AS a FROM range(3) t(r)", path, "column_stats_copy", ", RETURN_STATS");
	auto matches = [&](const std::string &condition) {
		duckdb_v2_result_handle result = nullptr;
		REQUIRE(Query(fx.conn, "WITH s AS (" + copy + ") SELECT 1 FROM s WHERE " + condition, &result) ==
		        DUCKDB_V2_ERROR_NONE);
		auto rows = DrainRowCount(result);
		duckdb_v2_result_destroy(&result);
		return rows == 1;
	};
	// the values arrive rendered as text, keyed by the column keys as reported, in order
	REQUIRE(matches("count = 3"));
	REQUIRE(matches("column_statistics['a']['min'] = '1'"));
	REQUIRE(matches("column_statistics['a']['null_count'] = '0'"));
	REQUIRE(matches("column_statistics['s.b']['max'] = 'true'"));
	REQUIRE(matches("map_keys(column_statistics) = ['a', 's.b']"));
	REQUIRE(matches("map_keys(column_statistics['a']) = ['min', 'null_count']"));
	REQUIRE(column_statistic_null_rc.load() == DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 copy: column statistic null arguments", "[capi_v2][copy_function]") {
	REQUIRE(duckdb_v2_copy_to_statistics_set_column_statistic(nullptr, "a", 1, "b", 1, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
