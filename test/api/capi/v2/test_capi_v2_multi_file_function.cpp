#include "test_capi_v2.hpp"

#include <fstream>
#include <string>

// ---------------------------------------------------------------------------
// V2 multi-file function tests: wrap a single-file table function in a
// multi-file function and call it through SQL.
//
// Callbacks avoid Catch assertions: on failure they populate the error slot,
// which surfaces as a query error. Observations are latched into statics.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// ---------------------------------------------------------------------------
// mf_rows_file(file, *, rows := 2): `rows` rows, each holding the value of `rows`. Queries must project `v`.
// ---------------------------------------------------------------------------

struct MultiFileRowsProbe {
	idx_t named_fixed = 0;
	bool rows_found = false;
	int64_t rows = -1;
	idx_t expected_count = 0;
	std::string expected_name;
	DUCKDB_V2_LOGICAL_TYPE_ID expected_type = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
	bool expected_out_of_bounds_fails = false;
};
MultiFileRowsProbe multi_file_rows_probe;

struct MultiFileRowsBind {
	int64_t rows = 0;
};
struct MultiFileRowsGlobal {
	int64_t position = 0;
};

void DeleteMultiFileRowsBind(void *ptr) {
	delete static_cast<MultiFileRowsBind *>(ptr);
}
void DeleteMultiFileRowsGlobal(void *ptr) {
	delete static_cast<MultiFileRowsGlobal *>(ptr);
}

void MultiFileRowsBindCb(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
                         duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	multi_file_rows_probe = MultiFileRowsProbe {};
	std::string_view rows_ident = "rows";
	idx_t rows_index = 0;
	if (duckdb_v2_function_bind_get_arg_count(info, nullptr, nullptr, &multi_file_rows_probe.named_fixed, nullptr,
	                                          err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_function_bind_get_arg_index(info, rows_ident.data(), rows_ident.size(), &rows_index,
	                                          &multi_file_rows_probe.rows_found, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (duckdb_v2_table_function_bind_get_expected_column_count(result, &multi_file_rows_probe.expected_count, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (multi_file_rows_probe.expected_count > 0) {
		const char *expected_name = nullptr;
		idx_t expected_name_length = 0;
		duckdb_v2_logical_type_handle expected_type = nullptr;
		if (duckdb_v2_table_function_bind_get_expected_column_name(result, 0, &expected_name, &expected_name_length,
		                                                           err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_table_function_bind_get_expected_column_type(result, 0, &expected_type, err) !=
		        DUCKDB_V2_ERROR_NONE) {
			return;
		}
		multi_file_rows_probe.expected_name = std::string(expected_name, expected_name_length);
		auto type_rc = duckdb_v2_logical_type_get_id(expected_type, &multi_file_rows_probe.expected_type, err);
		duckdb_v2_logical_type_destroy(&expected_type);
		if (type_rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		duckdb_v2_logical_type_handle none = nullptr;
		multi_file_rows_probe.expected_out_of_bounds_fails =
		    duckdb_v2_table_function_bind_get_expected_column_type(result, multi_file_rows_probe.expected_count, &none,
		                                                           nullptr) != DUCKDB_V2_ERROR_NONE;
	}
	int64_t rows = 0;
	if (multi_file_rows_probe.rows_found) {
		duckdb_v2_value_handle value = nullptr;
		if (duckdb_v2_function_bind_get_arg_value(info, rows_index, &value, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto rc = duckdb_v2_value_get_bigint(value, &rows, err);
		duckdb_v2_value_destroy(&value);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		multi_file_rows_probe.rows = rows;
	}

	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	duckdb_v2_logical_type_handle bigint = nullptr;
	if (duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, nullptr, nullptr, nullptr, 0,
	                                          &bigint, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::string_view column = "v";
	auto rc = duckdb_v2_table_function_bind_add_result_column(result, column.data(), column.size(), bigint, err);
	duckdb_v2_logical_type_destroy(&bigint);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque bind_data = {new MultiFileRowsBind {rows}, DeleteMultiFileRowsBind, nullptr};
	duckdb_v2_function_bind_set_bind_data(info, &bind_data, err);
}

void MultiFileRowsInitGlobalCb(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                               duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque state = {new MultiFileRowsGlobal {0}, DeleteMultiFileRowsGlobal, nullptr};
	duckdb_v2_data_source_init_global_set_global_state(info, &state, err);
}

void MultiFileRowsExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                         duckdb_v2_error_info_handle *err) {
	void *bind_ptr = nullptr;
	void *global_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	if (duckdb_v2_data_source_exec_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &bind = *static_cast<MultiFileRowsBind *>(bind_ptr);
	auto &global = *static_cast<MultiFileRowsGlobal *>(global_ptr);
	duckdb_v2_vector_handle vec = nullptr;
	void *raw = nullptr;
	idx_t capacity = 0;
	if (duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_capacity(chunk, &capacity, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto produced = bind.rows - global.position;
	if (produced < 0) {
		produced = 0;
	}
	if (produced > static_cast<int64_t>(capacity)) {
		produced = static_cast<int64_t>(capacity);
	}
	auto *out = static_cast<int64_t *>(raw);
	for (int64_t i = 0; i < produced; i++) {
		out[i] = bind.rows;
	}
	global.position += produced;
	duckdb_v2_vector_set_size(vec, static_cast<idx_t>(produced), err);
}

// Run a query producing a single BIGINT cell.
int64_t MultiFileQueryI64(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	std::string message;
	if (err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
		duckdb_v2_error_info_destroy(&err);
	}
	INFO(sql << ": " << message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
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

// Register mf_rows_file under `name`, its named-only parameter called `param_name`.
void RegisterRowsFile(EnvFixture &fx, std::string_view name, std::string_view param_name) {
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto two = MakeInt64Value(fx.factory, 2);

	duckdb_v2_table_function_handle single = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &single, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_name(single, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_table_function_get_signature(single, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view file_ident = "file";
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, file_ident.data(), file_ident.size(), any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, param_name.data(), param_name.size(), bigint, two,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, MultiFileRowsBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	// A multi-file scan asks for virtual columns, which require projection pushdown.
	REQUIRE(duckdb_v2_table_function_set_projection_pushdown(single, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(single), MultiFileRowsInitGlobalCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(single), MultiFileRowsExecCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(fx.conn, single, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&single);
	duckdb_v2_value_destroy(&two);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_logical_type_destroy(&any);
}

// Register a multi-file function `name` wrapping `single_name`; `message` receives the error text on failure.
DUCKDB_V2_ERROR RegisterMultiFile(EnvFixture &fx, std::string_view name, std::string_view single_name,
                                  std::string &message) {
	duckdb_v2_multi_file_function_handle multi = nullptr;
	REQUIRE(duckdb_v2_multi_file_function_create(fx.factory, &multi, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_multi_file_function_set_name(multi, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_multi_file_function_set_single_file_function(multi, single_name.data(), single_name.size(),
	                                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = duckdb_v2_connection_register_multi_file_function(fx.conn, multi, &err);
	duckdb_v2_multi_file_function_destroy(&multi);
	message.clear();
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
		duckdb_v2_error_info_destroy(&err);
	}
	return rc;
}

} // namespace

// ===========================================================================
// The named-only parameters of the wrapped function are named parameters of the multi-file function.
// ===========================================================================

TEST_CASE("V2 multi-file function: named-only parameters reach the wrapped function",
          "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	RegisterRowsFile(fx, "mf_rows_file", "rows");
	std::string message;
	auto rc = RegisterMultiFile(fx, "read_mf_rows", "mf_rows_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	auto path = duckdb::TestCreatePath("v2_multi_file_rows.txt");
	{
		std::ofstream file(path);
		file << "contents\n";
	}
	const std::string call = "read_mf_rows('" + path + "'";

	// Passed by name, the value reaches the bind of the wrapped function.
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM " + call + ", rows := 3)") == 9);
	REQUIRE(multi_file_rows_probe.named_fixed == 1);
	REQUIRE(multi_file_rows_probe.rows_found);
	REQUIRE(multi_file_rows_probe.rows == 3);
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM " + call + ", rows => 5)") == 25);
	REQUIRE(multi_file_rows_probe.rows == 5);
	// A call that is not a COPY FROM expects no columns.
	REQUIRE(multi_file_rows_probe.expected_count == 0);

	// Omitted, the parameter carries its default.
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM " + call + ")") == 4);
	REQUIRE(multi_file_rows_probe.named_fixed == 1);
	REQUIRE(multi_file_rows_probe.rows_found);
	REQUIRE(multi_file_rows_probe.rows == 2);

	// The named parameter keeps its type, and unknown names are still rejected.
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT * FROM " + call + ", rows := 'many')", &result) != DUCKDB_V2_ERROR_NONE);
	duckdb_v2_result_destroy(&result);
	REQUIRE(Query(fx.conn, "SELECT * FROM " + call + ", no_such_option := 1)", &result) != DUCKDB_V2_ERROR_NONE);
	duckdb_v2_result_destroy(&result);
}

// ===========================================================================
// A named-only parameter cannot share its name with an option of the multi-file reader, which would take its value.
// ===========================================================================

TEST_CASE("V2 multi-file function: named-only parameters clashing with multi-file options are rejected",
          "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	std::string message;
	// Names match case-insensitively, like the names of named parameters.
	RegisterRowsFile(fx, "mf_filename_file", "FileName");
	REQUIRE(RegisterMultiFile(fx, "read_mf_filename", "mf_filename_file", message) != DUCKDB_V2_ERROR_NONE);
	INFO(message);
	REQUIRE(message.find("Table function \"mf_filename_file\" cannot be wrapped in multi-file function "
	                     "\"read_mf_filename\": its named-only parameter \"FileName\" clashes with the multi-file "
	                     "option of that name") != std::string::npos);

	RegisterRowsFile(fx, "mf_union_file", "union_by_name");
	REQUIRE(RegisterMultiFile(fx, "read_mf_union", "mf_union_file", message) != DUCKDB_V2_ERROR_NONE);
	INFO(message);
	REQUIRE(message.find("multi-file function \"read_mf_union\": its named-only parameter \"union_by_name\"") !=
	        std::string::npos);

	// Options the multi-file reader parses without declaring them clash as well, aliases included.
	RegisterRowsFile(fx, "mf_sample_file", "maximum_sample_files");
	REQUIRE(RegisterMultiFile(fx, "read_mf_sample", "mf_sample_file", message) != DUCKDB_V2_ERROR_NONE);
	INFO(message);
	REQUIRE(message.find("multi-file function \"read_mf_sample\": its named-only parameter \"maximum_sample_files\"") !=
	        std::string::npos);

	RegisterRowsFile(fx, "mf_hive_type_file", "hive_type");
	REQUIRE(RegisterMultiFile(fx, "read_mf_hive_type", "mf_hive_type_file", message) != DUCKDB_V2_ERROR_NONE);
	INFO(message);
	REQUIRE(message.find("multi-file function \"read_mf_hive_type\": its named-only parameter \"hive_type\"") !=
	        std::string::npos);

	// A name that is not a multi-file option still registers, and reaches the bind.
	RegisterRowsFile(fx, "mf_count_file", "rows");
	auto rc = RegisterMultiFile(fx, "read_mf_count", "mf_count_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	auto path = duckdb::TestCreatePath("v2_multi_file_clash.txt");
	{
		std::ofstream file(path);
		file << "contents\n";
	}
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM read_mf_count('" + path + "', rows := 3)") == 9);
	REQUIRE(multi_file_rows_probe.rows == 3);
}

// ===========================================================================
// A copy function reads COPY FROM through a table function, which has to produce the columns of the target table.
// ===========================================================================

TEST_CASE("V2 multi-file function: COPY FROM through a multi-file function", "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	RegisterRowsFile(fx, "mf_copy_file", "rows");
	std::string message;
	auto rc = RegisterMultiFile(fx, "read_mf_copy", "mf_copy_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	auto make_copy = [&](std::string_view name, std::string_view reader) {
		duckdb_v2_copy_function_handle function = nullptr;
		REQUIRE(TestCreateCopy(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_copy_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_copy_from_set_table_function(function, reader.data(), reader.size(), nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		auto rc = TestRegisterCopy(fx.conn, function, nullptr);
		TestDestroyCopy(&function);
		return rc;
	};
	REQUIRE(make_copy("mf_copy", "read_mf_copy") == DUCKDB_V2_ERROR_NONE);

	auto path = duckdb::TestCreatePath("v2_multi_file_copy.txt");
	{
		std::ofstream file(path);
		file << "contents\n";
	}
	ExecSQL(fx.conn, "CREATE TABLE target(v BIGINT)");
	// The statement's options are the named parameters of the multi-file function.
	ExecSQL(fx.conn, "COPY target FROM '" + path + "' (FORMAT mf_copy, rows 3)");
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM target") == 9);
	ExecSQL(fx.conn, "COPY target FROM '" + path + "' (FORMAT mf_copy)");
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM target") == 13);
	// A multi-file function binds the function it wraps with the columns of the table as well.
	REQUIRE(multi_file_rows_probe.expected_count == 1);
	REQUIRE(multi_file_rows_probe.expected_name == "v");

	// A plain table function reads as well: it is called with the path, and has to produce the columns of the table.
	REQUIRE(make_copy("mf_copy_plain", "mf_copy_file") == DUCKDB_V2_ERROR_NONE);
	ExecSQL(fx.conn, "CREATE TABLE plain_target(v BIGINT)");
	ExecSQL(fx.conn, "COPY plain_target FROM '" + path + "' (FORMAT mf_copy_plain, rows 4)");
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM plain_target") == 16);
	// The bind sees the columns of the table as the ones it is expected to produce.
	REQUIRE(multi_file_rows_probe.expected_count == 1);
	REQUIRE(multi_file_rows_probe.expected_name == "v");
	REQUIRE(multi_file_rows_probe.expected_type == DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	REQUIRE(multi_file_rows_probe.expected_out_of_bounds_fails);
	REQUIRE(RunSql(fx.conn, "COPY plain_target FROM '" + path + "' (FORMAT mf_copy_plain, no_such_option 1)") ==
	        DUCKDB_V2_ERROR_QUERY_BINDER);
	// The columns it produces have to be those of the table.
	ExecSQL(fx.conn, "CREATE TABLE text_target(v VARCHAR)");
	REQUIRE(RunSql(fx.conn, "COPY text_target FROM '" + path + "' (FORMAT mf_copy_plain)") ==
	        DUCKDB_V2_ERROR_QUERY_BINDER);

	// A table function that does not exist is refused at registration.
	REQUIRE(make_copy("mf_copy_missing", "no_such_reader") != DUCKDB_V2_ERROR_NONE);
}

namespace {

// ---------------------------------------------------------------------------
// mf_sched_file(file): SCHED_BATCHES claimed batches of SCHED_ROWS rows per file, v = batch * SCHED_ROWS + row. With a
// schedule I/O callback, the batch is only "loaded" once the task the callback added has run.
// ---------------------------------------------------------------------------

constexpr int64_t SCHED_BATCHES = 4;
constexpr int64_t SCHED_ROWS = 1000;
//! What every task claims to read, for the read-ahead budget
constexpr idx_t SCHED_IO_SIZE = 1 << 20;

struct SchedMode {
	bool fail_task = false;
};

struct SchedCounters {
	std::atomic<idx_t> claims {0};
	std::atomic<idx_t> schedule_calls {0};
	std::atomic<idx_t> rescheduled {0};
	std::atomic<idx_t> tasks_run {0};
	std::atomic<idx_t> tasks_created {0};
	std::atomic<idx_t> tasks_destroyed {0};
	std::atomic<idx_t> execs_before_load {0};
	std::atomic<idx_t> locals_created {0};
	std::atomic<idx_t> locals_destroyed {0};
	std::atomic<idx_t> scheduled_unscanned {0};

	void Reset() {
		for (auto *counter : {&claims, &schedule_calls, &rescheduled, &tasks_run, &tasks_created, &tasks_destroyed,
		                      &execs_before_load, &locals_created, &locals_destroyed, &scheduled_unscanned}) {
			*counter = 0;
		}
	}
};
SchedCounters sched;

struct SchedGlobal {
	std::atomic<int64_t> next_batch {0};
};

struct SchedLocal {
	int64_t batch = -1;
	int64_t produced = 0;
	bool scheduled = false;
	bool scanned = false;
	std::atomic<bool> loaded {false};

	//! Called when the local state moves on from its batch
	void EndBatch() {
		if (batch >= 0 && scheduled && !scanned) {
			sched.scheduled_unscanned++;
		}
		batch = -1;
		produced = 0;
		scheduled = false;
		scanned = false;
		loaded = false;
	}
};

struct SchedTask {
	SchedLocal *local;
	bool fail;
};

void DeleteSchedGlobal(void *ptr) {
	delete static_cast<SchedGlobal *>(ptr);
}
void DeleteSchedLocal(void *ptr) {
	auto local = static_cast<SchedLocal *>(ptr);
	local->EndBatch();
	sched.locals_destroyed++;
	delete local;
}
void DeleteSchedTask(void *ptr) {
	sched.tasks_destroyed++;
	delete static_cast<SchedTask *>(ptr);
}

void SchedInitGlobalCb(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque state = {new SchedGlobal(), DeleteSchedGlobal, nullptr};
	duckdb_v2_data_source_init_global_set_global_state(info, &state, err);
}

void SchedInitLocalCb(duckdb_v2_data_source_init_local_info_handle info, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	sched.locals_created++;
	duckdb_v2_opaque state = {new SchedLocal(), DeleteSchedLocal, nullptr};
	duckdb_v2_data_source_init_local_set_local_state(info, &state, err);
}

void SchedClaimCb(duckdb_v2_data_source_claim_batch_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	void *local_ptr = nullptr;
	if (duckdb_v2_data_source_claim_batch_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_claim_batch_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<SchedLocal *>(local_ptr);
	local.EndBatch();
	auto batch = static_cast<SchedGlobal *>(global_ptr)->next_batch.fetch_add(1);
	if (batch >= SCHED_BATCHES) {
		return;
	}
	sched.claims++;
	local.batch = batch;
	duckdb_v2_data_source_claim_batch_set_claimed(info, true, err);
}

void SchedTaskCb(void *data, duckdb_v2_error_info_handle *err) {
	auto &task = *static_cast<SchedTask *>(data);
	if (task.fail) {
		SetErrorInfo(err, DUCKDB_V2_ERROR_IO_GENERAL, "the schedule I/O task failed on purpose");
		return;
	}
	sched.tasks_run++;
	task.local->loaded = true;
}

void SchedScheduleIOCb(duckdb_v2_data_source_schedule_io_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	void *local_ptr = nullptr;
	void *global_ptr = nullptr;
	if (duckdb_v2_data_source_schedule_io_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_schedule_io_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_schedule_io_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<SchedLocal *>(local_ptr);
	sched.schedule_calls++;
	if (local.scheduled || local.batch < 0 || !global_ptr) {
		sched.rescheduled++;
	}
	local.scheduled = true;
	sched.tasks_created++;
	duckdb_v2_opaque task = {new SchedTask {&local, static_cast<SchedMode *>(user_data)->fail_task}, DeleteSchedTask,
	                         nullptr};
	duckdb_v2_data_source_schedule_io_add_task(info, SchedTaskCb, &task, SCHED_IO_SIZE, err);
}

void SchedExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	void *local_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vec = nullptr;
	void *raw = nullptr;
	idx_t capacity = 0;
	if (duckdb_v2_data_source_exec_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_capacity(chunk, &capacity, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<SchedLocal *>(local_ptr);
	if (local.scheduled && !local.loaded) {
		sched.execs_before_load++;
	}
	local.scanned = true;
	auto produced = std::min<int64_t>(static_cast<int64_t>(capacity), SCHED_ROWS - local.produced);
	auto out = static_cast<int64_t *>(raw);
	for (int64_t i = 0; i < produced; i++) {
		out[i] = local.batch * SCHED_ROWS + local.produced + i;
	}
	local.produced += produced;
	duckdb_v2_vector_set_size(vec, static_cast<idx_t>(produced), err);
}

//! One BIGINT column v
void SchedBindCb(duckdb_v2_function_bind_info_handle, duckdb_v2_table_function_bind_info_handle result,
                 duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	duckdb_v2_logical_type_handle bigint = nullptr;
	if (duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, nullptr, nullptr, nullptr, 0,
	                                          &bigint, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::string_view column = "v";
	duckdb_v2_table_function_bind_add_result_column(result, column.data(), column.size(), bigint, err);
	duckdb_v2_logical_type_destroy(&bigint);
}

// Registers mf_sched_file under `name`; without `schedule_io` it only claims its batches.
void RegisterSchedFile(EnvFixture &fx, std::string_view name, SchedMode *mode, bool schedule_io, bool claim = true) {
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	duckdb_v2_table_function_handle single = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &single, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_name(single, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_table_function_get_signature(single, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view file_ident = "file";
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, file_ident.data(), file_ident.size(), any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data = {mode, nullptr, nullptr};
	REQUIRE(duckdb_v2_table_function_set_user_data(single, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, SchedBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_projection_pushdown(single, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto source = TestSourceOf(single);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(source, SchedInitGlobalCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_local_callback(source, SchedInitLocalCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(source, SchedExecCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (claim) {
		REQUIRE(duckdb_v2_data_source_set_claim_batch_callback(source, SchedClaimCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (schedule_io) {
		REQUIRE(duckdb_v2_data_source_set_schedule_io_callback(source, SchedScheduleIOCb, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	std::string message;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = TestRegisterTable(fx.conn, single, &err);
	if (err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
		duckdb_v2_error_info_destroy(&err);
	}
	TestDestroyTable(&single);
	duckdb_v2_logical_type_destroy(&any);
	INFO(message);
	if (claim) {
		REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	} else {
		REQUIRE(rc != DUCKDB_V2_ERROR_NONE);
		REQUIRE_THAT(message, Catch::Contains("must also have a claim batch callback"));
	}
}

// Runs a query to its end, returning the text of the error it failed with, or "" when it succeeded
std::string SchedQueryError(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc != DUCKDB_V2_ERROR_NONE || status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED ||
		    status == DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
			break;
		}
		if (status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	duckdb_v2_result_destroy(&result);
	std::string message;
	if (rc != DUCKDB_V2_ERROR_NONE) {
		message = "failed";
		if (err) {
			const char *text = nullptr;
			idx_t text_length = 0;
			duckdb_v2_error_info_get_text(err, &text, &text_length);
			message = std::string(text, text_length);
		}
	}
	if (err) {
		duckdb_v2_error_info_destroy(&err);
	}
	return message;
}

} // namespace

TEST_CASE("V2 multi-file function: a schedule I/O callback loads a batch before it is scanned",
          "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads = 4");
	static SchedMode normal;
	static SchedMode failing {true};
	RegisterSchedFile(fx, "mf_sched_file", &normal, true);
	RegisterSchedFile(fx, "mf_sched_fail_file", &failing, true);
	RegisterSchedFile(fx, "mf_sched_plain_file", &normal, false);
	// a schedule I/O callback needs a claim batch callback
	RegisterSchedFile(fx, "mf_sched_unclaimed_file", &normal, true, false);
	std::string message;
	REQUIRE(RegisterMultiFile(fx, "read_mf_sched", "mf_sched_file", message) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterMultiFile(fx, "read_mf_sched_fail", "mf_sched_fail_file", message) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterMultiFile(fx, "read_mf_sched_plain", "mf_sched_plain_file", message) == DUCKDB_V2_ERROR_NONE);

	constexpr idx_t FILES = 8;
	for (idx_t i = 0; i < FILES; i++) {
		std::ofstream file(duckdb::TestCreatePath("v2_mf_sched_" + std::to_string(i) + ".txt"));
		file << "contents\n";
	}
	const auto glob = duckdb::TestCreatePath("v2_mf_sched_*.txt");
	const int64_t file_rows = SCHED_BATCHES * SCHED_ROWS;
	const int64_t file_sum = file_rows * (file_rows - 1) / 2;
	const auto sum_sql = [&](const char *function) {
		return std::string("SELECT sum(v)::BIGINT FROM ") + function + "('" + glob + "')";
	};
	const auto count_sql = [&](const char *function) {
		return std::string("SELECT count(*) FROM ") + function + "('" + glob + "')";
	};

	// without the callback, and with read-ahead on and off, the scan produces the same rows
	REQUIRE(MultiFileQueryI64(fx.conn, sum_sql("read_mf_sched_plain")) == static_cast<int64_t>(FILES) * file_sum);
	for (auto depth : {"-1", "8", "0"}) {
		INFO("read_ahead_depth " << depth);
		ExecSQL(fx.conn, std::string("SET read_ahead_depth = ") + depth);
		for (idx_t round = 0; round < 5; round++) {
			sched.Reset();
			REQUIRE(MultiFileQueryI64(fx.conn, sum_sql("read_mf_sched")) == static_cast<int64_t>(FILES) * file_sum);
			REQUIRE(MultiFileQueryI64(fx.conn, count_sql("read_mf_sched")) == static_cast<int64_t>(FILES) * file_rows);
			// every batch is scheduled at most once, after it was claimed, and its tasks run before it is scanned
			REQUIRE(sched.claims == 2 * FILES * SCHED_BATCHES);
			REQUIRE(sched.schedule_calls <= sched.claims);
			REQUIRE(sched.rescheduled == 0);
			REQUIRE(sched.execs_before_load == 0);
			REQUIRE(sched.tasks_run == sched.schedule_calls);
			REQUIRE(sched.tasks_destroyed == sched.tasks_created);
			REQUIRE(sched.locals_destroyed == sched.locals_created);
		}
	}
	ExecSQL(fx.conn, "RESET read_ahead_depth");

	// a task that fails fails the query with its error
	REQUIRE_THAT(SchedQueryError(fx.conn, sum_sql("read_mf_sched_fail")),
	             Catch::Contains("the schedule I/O task failed on purpose"));

	// a LIMIT that stops the scan early leaves no task or local state behind, also of batches scheduled but never
	// scanned
	for (idx_t round = 0; round < 10; round++) {
		sched.Reset();
		REQUIRE(MultiFileQueryI64(fx.conn,
		                          "SELECT count(*) FROM (SELECT v FROM read_mf_sched('" + glob + "') LIMIT 1)") == 1);
		REQUIRE(sched.execs_before_load == 0);
		REQUIRE(sched.tasks_destroyed == sched.tasks_created);
		// how many batches were scheduled ahead without being scanned depends on timing, so it is only reported
		INFO("batches scheduled but never scanned: " << sched.scheduled_unscanned.load());
		REQUIRE(sched.locals_destroyed == sched.locals_created);
	}
}

} // namespace test_capi_v2
