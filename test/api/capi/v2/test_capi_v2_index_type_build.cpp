#include "test_capi_v2.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 index type tests: the build callbacks. The index type is a sorted array
// of (key, row id) pairs over an INTEGER key: every worker collects the rows it
// scans in its local state, combine appends them to the index, and finalize
// sorts the array.
//
// Callbacks avoid Catch assertions, and sink callbacks run on several threads:
// they record what they see in atomics or under a lock, and the test checks
// the record afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace index_build {

using BuildRow = std::pair<int32_t, int64_t>;

// What the callbacks of the built index type saw. It is the user data of the index type.
struct BuildRecord {
	std::atomic<idx_t> creates {0};
	std::atomic<idx_t> destroys {0};
	std::atomic<idx_t> local_inits {0};
	std::atomic<idx_t> local_destroys {0};
	std::atomic<idx_t> sinks {0};
	std::atomic<idx_t> combines {0};
	std::atomic<idx_t> finalizes {0};
	std::atomic<idx_t> appends {0};
	std::atomic<idx_t> concurrent_combines {0};
	std::atomic<idx_t> max_concurrent_combines {0};
	std::mutex lock;
	std::set<idx_t> sink_workers;
	//! Worker indexes at or above max workers
	std::atomic<idx_t> bad_workers {0};
	//! A sink that ran with another local state than its worker's
	std::atomic<idx_t> mismatched_locals {0};
	idx_t max_workers_in_create = 0;
	idx_t table_rows_in_create = 0;
	bool build_in_create = false;
	bool build_in_append = true;
	DUCKDB_V2_ERROR set_local_in_sink = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR worker_in_finalize = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR worker_in_create = DUCKDB_V2_ERROR_NONE;
	bool local_in_finalize = true;
	//! The rows of the last finalized index, and whether they were sorted after finalize
	std::vector<BuildRow> finalized_rows;
	//! Fail the n-th sink (1-based), 0 for never
	idx_t fail_sink_at = 0;
	bool fail_local_init_after_state = false;
	bool fail_combine = false;
	bool fail_finalize = false;
};

struct BuildIndex {
	BuildRecord *record;
	std::vector<BuildRow> rows;
};

struct BuildLocal {
	BuildRecord *record;
	idx_t worker_index;
	std::vector<BuildRow> rows;
};

void DestroyBuildLocal(void *ptr) {
	auto local = static_cast<BuildLocal *>(ptr);
	local->record->local_destroys++;
	delete local;
}

BuildRecord &RecordOf(duckdb_v2_index_info_handle info) {
	void *data = nullptr;
	duckdb_v2_index_info_get_user_data(info, &data, nullptr);
	return *static_cast<BuildRecord *>(data);
}

BuildIndex &IndexOf(duckdb_v2_index_info_handle info) {
	void *state = nullptr;
	duckdb_v2_index_info_get_state(info, &state, nullptr);
	return *static_cast<BuildIndex *>(state);
}

BuildLocal *LocalOf(duckdb_v2_index_build_info_handle build) {
	void *state = nullptr;
	duckdb_v2_index_build_info_get_local_state(build, &state, nullptr);
	return static_cast<BuildLocal *>(state);
}

void Fail(duckdb_v2_error_info_handle *err, const char *text) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, text, strlen(text));
}

std::vector<BuildRow> ReadRows(duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids) {
	idx_t count = 0;
	duckdb_v2_data_chunk_get_size(keys, &count, nullptr);
	duckdb_v2_vector_handle key = nullptr;
	duckdb_v2_data_chunk_get_vector(keys, 0, &key, nullptr);
	duckdb_v2_vector_view key_view {};
	duckdb_v2_vector_get_view(key, &key_view, nullptr);
	duckdb_v2_vector_view row_id_view {};
	duckdb_v2_vector_get_view(row_ids, &row_id_view, nullptr);
	std::vector<BuildRow> rows;
	for (idx_t i = 0; i < count; i++) {
		rows.emplace_back(static_cast<const int32_t *>(key_view.data)[SelAt(key_view.sel, i)],
		                  static_cast<const int64_t *>(row_id_view.data)[SelAt(row_id_view.sel, i)]);
	}
	return rows;
}

void BuildCreate(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	auto &record = RecordOf(info);
	record.creates++;
	duckdb_v2_index_build_info_handle build = nullptr;
	duckdb_v2_index_info_get_build_info(info, &build, nullptr);
	record.build_in_create = build != nullptr;
	if (build) {
		duckdb_v2_index_build_info_get_max_workers(build, &record.max_workers_in_create, nullptr);
		duckdb_v2_index_build_info_get_table_row_count(build, &record.table_rows_in_create, nullptr);
		idx_t worker = 0;
		duckdb_v2_error_info_handle worker_err = nullptr;
		record.worker_in_create = duckdb_v2_index_build_info_get_worker_index(build, &worker, &worker_err);
		duckdb_v2_error_info_destroy(&worker_err);
	}
	auto index = new BuildIndex();
	index->record = &record;
	// Reserve for the rows of the table, as an index that is written by concurrent sinks would
	index->rows.reserve(record.table_rows_in_create);
	duckdb_v2_index_info_set_state(info, index, nullptr);
}

void BuildDestroy(duckdb_v2_index_info_handle info) {
	RecordOf(info).destroys++;
	delete &IndexOf(info);
}

void BuildAppend(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                 duckdb_v2_error_info_handle *) {
	auto &index = IndexOf(info);
	index.record->appends++;
	duckdb_v2_index_build_info_handle build = nullptr;
	duckdb_v2_index_info_get_build_info(info, &build, nullptr);
	index.record->build_in_append = build != nullptr;
	for (auto &row : ReadRows(keys, row_ids)) {
		index.rows.push_back(row);
	}
}

void BuildDelete(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                 duckdb_v2_error_info_handle *) {
	auto &index = IndexOf(info);
	for (auto &row : ReadRows(keys, row_ids)) {
		auto entry = std::find(index.rows.begin(), index.rows.end(), row);
		if (entry != index.rows.end()) {
			index.rows.erase(entry);
		}
	}
}

void BuildClear(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	IndexOf(info).rows.clear();
}

void BuildLocalInit(duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
                    duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	record.local_inits++;
	auto local = new BuildLocal();
	local->record = &record;
	duckdb_v2_index_build_info_get_worker_index(build, &local->worker_index, nullptr);
	idx_t max_workers = 0;
	duckdb_v2_index_build_info_get_max_workers(build, &max_workers, nullptr);
	if (local->worker_index >= max_workers) {
		record.bad_workers++;
	}
	duckdb_v2_opaque opaque {local, DestroyBuildLocal, nullptr};
	duckdb_v2_index_build_info_set_local_state(build, &opaque, nullptr);
	if (record.fail_local_init_after_state) {
		Fail(err, "the worker gives up after setting its local state");
	}
}

void BuildSink(duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
               duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids, duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	auto sink = ++record.sinks;
	if (record.fail_sink_at != 0 && sink == record.fail_sink_at) {
		Fail(err, "the sink refuses the rows");
		return;
	}
	auto local = LocalOf(build);
	idx_t worker = 0;
	duckdb_v2_index_build_info_get_worker_index(build, &worker, nullptr);
	if (!local || local->worker_index != worker) {
		record.mismatched_locals++;
		return;
	}
	// Only the local init callback sets the local state.
	duckdb_v2_opaque opaque {nullptr, nullptr, nullptr};
	duckdb_v2_error_info_handle set_err = nullptr;
	auto rc = duckdb_v2_index_build_info_set_local_state(build, &opaque, &set_err);
	duckdb_v2_error_info_destroy(&set_err);
	{
		std::lock_guard<std::mutex> guard(record.lock);
		record.sink_workers.insert(worker);
		if (record.set_local_in_sink == DUCKDB_V2_ERROR_NONE || rc != DUCKDB_V2_ERROR_INPUT_INVALID) {
			record.set_local_in_sink = rc;
		}
	}
	for (auto &row : ReadRows(keys, row_ids)) {
		local->rows.push_back(row);
	}
}

void BuildCombine(duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
                  duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	auto concurrent = ++record.concurrent_combines;
	auto seen = record.max_concurrent_combines.load();
	while (concurrent > seen && !record.max_concurrent_combines.compare_exchange_weak(seen, concurrent)) {
	}
	record.combines++;
	if (record.fail_combine) {
		record.concurrent_combines--;
		Fail(err, "the combine fails");
		return;
	}
	auto local = LocalOf(build);
	auto &index = IndexOf(info);
	if (local) {
		index.rows.insert(index.rows.end(), local->rows.begin(), local->rows.end());
	}
	record.concurrent_combines--;
}

void BuildFinalize(duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
                   duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	record.finalizes++;
	idx_t worker = 0;
	duckdb_v2_error_info_handle worker_err = nullptr;
	record.worker_in_finalize = duckdb_v2_index_build_info_get_worker_index(build, &worker, &worker_err);
	duckdb_v2_error_info_destroy(&worker_err);
	record.local_in_finalize = LocalOf(build) != nullptr;
	if (record.fail_finalize) {
		Fail(err, "the finalize fails");
		return;
	}
	auto &index = IndexOf(info);
	std::sort(index.rows.begin(), index.rows.end());
	record.finalized_rows = index.rows;
}

duckdb_v2_index_type_handle MakeBuildIndexType(EnvFixture &fx, const char *name, BuildRecord &record) {
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data {&record, nullptr, nullptr};
	REQUIRE(duckdb_v2_index_type_set_user_data(type, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_create_callback(type, BuildCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_destroy_callback(type, BuildDestroy, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_append_callback(type, BuildAppend, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_delete_callback(type, BuildDelete, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_clear_callback(type, BuildClear, nullptr) == DUCKDB_V2_ERROR_NONE);
	return type;
}

void SetBuildCallbacks(duckdb_v2_index_type_handle type) {
	REQUIRE(duckdb_v2_index_type_set_build_local_init_callback(type, BuildLocalInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_build_sink_callback(type, BuildSink, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_build_combine_callback(type, BuildCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_build_finalize_callback(type, BuildFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
}

void RegisterBuildIndexType(EnvFixture &fx, const char *name, BuildRecord &record, bool with_build = true) {
	auto type = MakeBuildIndexType(fx, name, record);
	if (with_build) {
		SetBuildCallbacks(type);
	}
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_index_type_destroy(&type);
}

// The rows `SELECT i, rowid FROM tbl WHERE i IS NOT NULL` returns, sorted.
std::vector<BuildRow> ExpectedRows(idx_t count) {
	std::vector<BuildRow> rows;
	for (idx_t r = 0; r < count; r++) {
		if (r % 10 == 0) {
			continue;
		}
		rows.emplace_back(static_cast<int32_t>(r % 1000), static_cast<int64_t>(r));
	}
	std::sort(rows.begin(), rows.end());
	return rows;
}

DUCKDB_V2_ERROR FailingSql(duckdb_v2_connection_handle conn, std::string_view sql, std::string &message) {
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	// Execution is lazy: the error may only show up while stepping
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		duckdb_v2_data_chunk_destroy(&chunk);
		if (rc != DUCKDB_V2_ERROR_NONE || status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED ||
		    status == DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
			break;
		}
		if (status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
	}
	duckdb_v2_result_destroy(&result);
	duckdb_v2_error_info_destroy(&err);
	return rc;
}

const idx_t BUILD_ROWS = 1000000;

void CreateBuildTable(EnvFixture &fx) {
	ExecSQL(fx.conn, "SET threads = 4");
	ExecSQL(fx.conn, "CREATE TABLE tbl AS SELECT CASE WHEN r % 10 = 0 THEN NULL ELSE (r % 1000)::INTEGER END AS i "
	                 "FROM range(" +
	                     std::to_string(BUILD_ROWS) + ") t(r)");
}

TEST_CASE("V2 index type: CREATE INDEX builds through the build callbacks in parallel", "[capi_v2][index_type]") {
	BuildRecord record;
	{
		EnvFixture fx;
		RegisterBuildIndexType(fx, "built", record);
		CreateBuildTable(fx);

		ExecSQL(fx.conn, "CREATE INDEX built_idx ON tbl USING built (i)");
		REQUIRE(record.creates == 1);
		// The create callback sees the build and its size.
		REQUIRE(record.build_in_create);
		REQUIRE(record.max_workers_in_create == 4);
		REQUIRE(record.table_rows_in_create == BUILD_ROWS);
		REQUIRE(record.worker_in_create == DUCKDB_V2_ERROR_INPUT_INVALID);
		// Several workers each got a local state, combined once and destroyed once.
		REQUIRE(record.local_inits > 1);
		REQUIRE(record.local_inits <= 4);
		REQUIRE(record.bad_workers == 0);
		REQUIRE(record.mismatched_locals == 0);
		REQUIRE(record.combines == record.local_inits);
		REQUIRE(record.local_destroys == record.local_inits);
		REQUIRE(record.max_concurrent_combines == 1);
		REQUIRE(!record.sink_workers.empty());
		REQUIRE(*record.sink_workers.rbegin() < 4);
		REQUIRE(record.set_local_in_sink == DUCKDB_V2_ERROR_INPUT_INVALID);
		// Finalize ran once, for no worker, and saw every row without a NULL key.
		REQUIRE(record.finalizes == 1);
		REQUIRE(record.worker_in_finalize == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(!record.local_in_finalize);
		REQUIRE(record.finalized_rows == ExpectedRows(BUILD_ROWS));
		// The build did not append.
		REQUIRE(record.appends == 0);

		// From then on the index is maintained by the append callback, outside any build.
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (5)");
		REQUIRE(record.appends == 1);
		REQUIRE(!record.build_in_append);
		REQUIRE(record.destroys == 0);

		// One thread: one worker.
		ExecSQL(fx.conn, "SET threads = 1");
		auto local_inits = record.local_inits.load();
		ExecSQL(fx.conn, "CREATE INDEX built_one_idx ON tbl USING built (i)");
		REQUIRE(record.local_inits == local_inits + 1);
		REQUIRE(record.max_workers_in_create == 1);
		REQUIRE(record.finalized_rows.size() == ExpectedRows(BUILD_ROWS).size() + 1);

		// An empty table is built too.
		ExecSQL(fx.conn, "CREATE TABLE empty_tbl (i INTEGER)");
		ExecSQL(fx.conn, "CREATE INDEX built_empty_idx ON empty_tbl USING built (i)");
		REQUIRE(record.finalized_rows.empty());
		REQUIRE(record.table_rows_in_create == 0);
	}
	REQUIRE(record.destroys == 3);
	REQUIRE(record.local_destroys == record.local_inits);
}

TEST_CASE("V2 index type: a failing build callback fails CREATE INDEX", "[capi_v2][index_type]") {
	BuildRecord record;
	EnvFixture fx;
	RegisterBuildIndexType(fx, "built", record);
	CreateBuildTable(fx);
	std::string message;

	SECTION("a sink") {
		record.fail_sink_at = 3;
		REQUIRE(FailingSql(fx.conn, "CREATE INDEX built_idx ON tbl USING built (i)", message) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("the sink refuses the rows") != std::string::npos);
		REQUIRE(record.finalizes == 0);
	}
	SECTION("a local init that set its local state") {
		record.fail_local_init_after_state = true;
		REQUIRE(FailingSql(fx.conn, "CREATE INDEX built_idx ON tbl USING built (i)", message) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("the worker gives up") != std::string::npos);
	}
	SECTION("a combine") {
		record.fail_combine = true;
		REQUIRE(FailingSql(fx.conn, "CREATE INDEX built_idx ON tbl USING built (i)", message) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("the combine fails") != std::string::npos);
	}
	SECTION("the finalize") {
		record.fail_finalize = true;
		REQUIRE(FailingSql(fx.conn, "CREATE INDEX built_idx ON tbl USING built (i)", message) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("the finalize fails") != std::string::npos);
		REQUIRE(record.finalizes == 1);
	}
	// Every local state and the index state were destroyed exactly once, and no index was created.
	REQUIRE(record.creates == 1);
	REQUIRE(record.destroys == 1);
	REQUIRE(record.local_destroys == record.local_inits);
	REQUIRE(RunSql(fx.conn, "DROP INDEX built_idx") != DUCKDB_V2_ERROR_NONE);
	// The table and the index type are still usable.
	record.fail_sink_at = 0;
	record.fail_local_init_after_state = false;
	record.fail_combine = false;
	record.fail_finalize = false;
	ExecSQL(fx.conn, "CREATE INDEX built_idx ON tbl USING built (i)");
	REQUIRE(record.finalized_rows == ExpectedRows(BUILD_ROWS));
}

TEST_CASE("V2 index type: without build callbacks CREATE INDEX appends", "[capi_v2][index_type]") {
	BuildRecord record;
	EnvFixture fx;
	RegisterBuildIndexType(fx, "appended", record, false);
	CreateBuildTable(fx);
	ExecSQL(fx.conn, "CREATE INDEX appended_idx ON tbl USING appended (i)");
	REQUIRE(record.creates == 1);
	REQUIRE(!record.build_in_create);
	REQUIRE(record.local_inits == 0);
	REQUIRE(record.appends > 0);
	REQUIRE(!record.build_in_append);
}

TEST_CASE("V2 index type: the build callbacks come as four", "[capi_v2][index_type]") {
	BuildRecord record;
	EnvFixture fx;

	// Some but not all of them.
	auto type = MakeBuildIndexType(fx, "partial", record);
	REQUIRE(duckdb_v2_index_type_set_build_local_init_callback(type, BuildLocalInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_build_sink_callback(type, BuildSink, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, &err) == DUCKDB_V2_ERROR_INPUT_INVALID);
	const char *text = nullptr;
	idx_t text_length = 0;
	duckdb_v2_error_info_get_text(err, &text, &text_length);
	REQUIRE(std::string(text, text_length).find("all or not at all") != std::string::npos);
	duckdb_v2_error_info_destroy(&err);
	// Completing them makes the same handle register.
	REQUIRE(duckdb_v2_index_type_set_build_combine_callback(type, BuildCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_build_finalize_callback(type, BuildFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_index_type_destroy(&type);

	// All four without a create callback.
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *name = "no_create";
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	SetBuildCallbacks(type);
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_type_destroy(&type);

	// Null arguments.
	REQUIRE(duckdb_v2_index_type_set_build_local_init_callback(nullptr, BuildLocalInit, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_type_set_build_sink_callback(nullptr, BuildSink, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_type_set_build_combine_callback(nullptr, BuildCombine, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_type_set_build_finalize_callback(nullptr, BuildFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	idx_t count = 0;
	void *state = nullptr;
	REQUIRE(duckdb_v2_index_build_info_get_worker_index(nullptr, &count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_build_info_get_max_workers(nullptr, &count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_build_info_get_table_row_count(nullptr, &count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_build_info_get_local_state(nullptr, &state, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_build_info_set_local_state(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_build_info_handle build = nullptr;
	REQUIRE(duckdb_v2_index_info_get_build_info(nullptr, &build, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace index_build

} // namespace test_capi_v2
