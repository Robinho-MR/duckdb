#include "test_capi_v2.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <thread>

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

// Register mf_rows_file under `name`, its named-only parameter called `param_name`. With `virtual_columns`, it
// declares file_row_number and the custom virtual column row_tag (BIGINT).
void RegisterRowsFile(EnvFixture &fx, std::string_view name, std::string_view param_name,
                      bool virtual_columns = false) {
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
	if (virtual_columns) {
		std::string_view tag = "row_tag";
		REQUIRE(duckdb_v2_table_function_add_virtual_column(single, DUCKDB_V2_TABLE_VIRTUAL_COLUMN_FILE_ROW_NUMBER,
		                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_table_function_add_custom_virtual_column(
		            single, DUCKDB_V2_TABLE_VIRTUAL_COLUMN_CUSTOM_START + 3, tag.data(), tag.size(), bigint, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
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

// ---------------------------------------------------------------------------
// mf_cap_file(file): CAP_ROWS rows 0..CAP_ROWS-1 per file, scanned by at most `max_threads` threads (0 = the default).
// Each thread that scans a file gets a local state of its own, and the most local states a file had is recorded.
// ---------------------------------------------------------------------------

constexpr int64_t CAP_ROWS = 5000;

struct CapMode {
	idx_t max_threads = 0;
	//! Whether a thread waits a while for a second one to join the file, so that a cap above 1 is reached
	bool wait_for_company = false;
};

struct CapGlobal {
	std::atomic<int64_t> position {0};
	std::atomic<idx_t> local_states {0};
	bool wait_for_company = false;
};

std::atomic<idx_t> cap_max_local_states {0};

void DeleteCapGlobal(void *ptr) {
	delete static_cast<CapGlobal *>(ptr);
}

void CapBindCb(duckdb_v2_function_bind_info_handle, duckdb_v2_table_function_bind_info_handle result,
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

void CapInitGlobalCb(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_data_source_init_global_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &mode = *static_cast<CapMode *>(user_data);
	auto global = new CapGlobal();
	global->wait_for_company = mode.wait_for_company;
	duckdb_v2_opaque state = {global, DeleteCapGlobal, nullptr};
	if (duckdb_v2_data_source_init_global_set_global_state(info, &state, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (mode.max_threads > 0) {
		duckdb_v2_data_source_init_global_set_max_threads(info, mode.max_threads, err);
	}
}

void CapInitLocalCb(duckdb_v2_data_source_init_local_info_handle info, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	if (duckdb_v2_data_source_init_local_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto count = static_cast<CapGlobal *>(global_ptr)->local_states.fetch_add(1) + 1;
	auto seen = cap_max_local_states.load();
	while (count > seen && !cap_max_local_states.compare_exchange_weak(seen, count)) {
	}
}

void CapExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vec = nullptr;
	void *raw = nullptr;
	idx_t capacity = 0;
	if (duckdb_v2_data_source_exec_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_capacity(chunk, &capacity, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &global = *static_cast<CapGlobal *>(global_ptr);
	if (global.wait_for_company) {
		// bounded: a scan that only ever gets one thread still finishes
		for (idx_t i = 0; i < 2000 && global.local_states.load() < 2; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	auto start = global.position.fetch_add(static_cast<int64_t>(capacity));
	int64_t produced = 0;
	if (start < CAP_ROWS) {
		produced = std::min<int64_t>(static_cast<int64_t>(capacity), CAP_ROWS - start);
	}
	auto out = static_cast<int64_t *>(raw);
	for (int64_t i = 0; i < produced; i++) {
		out[i] = start + i;
	}
	duckdb_v2_vector_set_size(vec, static_cast<idx_t>(produced), err);
}

void RegisterCapFile(EnvFixture &fx, std::string_view name, CapMode *mode) {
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
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, CapBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_projection_pushdown(single, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(single), CapInitGlobalCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_local_callback(TestSourceOf(single), CapInitLocalCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(single), CapExecCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(fx.conn, single, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&single);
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

// ---------------------------------------------------------------------------
// mf_nested_file(file): one row with c STRUCT(names VARCHAR[]). A file whose path contains "with_ids" holds
// {'names': [c]} and reports field ids for c, its list and the elements of the list; any other holds {'names': [a, b]}.
// ---------------------------------------------------------------------------

constexpr const char *NESTED_FILE_TYPE = "STRUCT(names VARCHAR[])";

struct MultiFileNestedBind {
	bool with_ids = false;
};

void DeleteMultiFileNestedBind(void *ptr) {
	delete static_cast<MultiFileNestedBind *>(ptr);
}

void MultiFileNestedBindCb(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
                           duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	duckdb_v2_value_handle file = nullptr;
	if (duckdb_v2_function_bind_get_arg_value(info, 0, &file, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	// the file is a path or a file struct: either way its text holds the path
	duckdb_v2_logical_type_handle varchar = nullptr;
	duckdb_v2_value_handle text = nullptr;
	auto rc = duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, nullptr, nullptr,
	                                                nullptr, 0, &varchar, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_value_cast(factory, file, varchar, &text, err);
	}
	duckdb_v2_logical_type_destroy(&varchar);
	duckdb_v2_value_destroy(&file);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const char *chars = nullptr;
	idx_t length = 0;
	rc = duckdb_v2_value_get_varchar(text, &chars, &length, err);
	auto bind = new MultiFileNestedBind {};
	if (rc == DUCKDB_V2_ERROR_NONE) {
		bind->with_ids = std::string(chars, length).find("with_ids") != std::string::npos;
	}
	duckdb_v2_value_destroy(&text);
	duckdb_v2_opaque bind_data = {bind, DeleteMultiFileNestedBind, nullptr};
	if (rc != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_function_bind_set_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_logical_type_handle type = nullptr;
	std::string_view type_text = NESTED_FILE_TYPE;
	if (duckdb_v2_factory_create_type_from_text(factory, type_text.data(), type_text.size(), &type, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::string_view column = "c";
	duckdb_v2_table_function_bind_add_result_column(result, column.data(), column.size(), type, err);
	duckdb_v2_logical_type_destroy(&type);
}

void MultiFileNestedBindInfoCb(duckdb_v2_table_function_get_bind_info_info_handle info,
                               duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	void *bind_ptr = nullptr;
	if (duckdb_v2_table_function_get_bind_info_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    !static_cast<MultiFileNestedBind *>(bind_ptr)->with_ids) {
		return;
	}
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	const idx_t path[] = {0, 0};
	for (idx_t depth = 0; depth <= 2; depth++) {
		duckdb_v2_value_handle field_id = nullptr;
		if (duckdb_v2_value_create_int(factory, static_cast<int32_t>(depth + 1), &field_id, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto rc = duckdb_v2_table_function_get_bind_info_set_column_identifier(info, 0, path, depth, field_id, err);
		duckdb_v2_value_destroy(&field_id);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

void MultiFileNestedExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle context,
                           duckdb_v2_error_info_handle *err) {
	void *bind_ptr = nullptr;
	void *global_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	if (duckdb_v2_data_source_exec_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &global = *static_cast<MultiFileRowsGlobal *>(global_ptr);
	if (global.position > 0) {
		return;
	}
	global.position = 1;
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	duckdb_v2_logical_type_handle type = nullptr;
	std::string_view type_text = NESTED_FILE_TYPE;
	if (duckdb_v2_factory_create_type_from_text(factory, type_text.data(), type_text.size(), &type, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::string_view text =
	    static_cast<MultiFileNestedBind *>(bind_ptr)->with_ids ? "{'names': [c]}" : "{'names': [a, b]}";
	duckdb_v2_value_handle varchar = nullptr;
	duckdb_v2_value_handle value = nullptr;
	auto rc = duckdb_v2_value_create_varchar(factory, text.data(), text.size(), &varchar, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_value_cast(factory, varchar, type, &value, err);
	}
	duckdb_v2_value_destroy(&varchar);
	duckdb_v2_logical_type_destroy(&type);
	duckdb_v2_vector_handle vec = nullptr;
	if (rc == DUCKDB_V2_ERROR_NONE && duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_vector_set_size(vec, 1, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vector_set_value(vec, 0, value, err);
	}
	duckdb_v2_value_destroy(&value);
}

// ---------------------------------------------------------------------------
// mf_row_stats_file(file): mf_rows_file with a file_row_number virtual column, its statistics [0, 9] and no NULL.
// ---------------------------------------------------------------------------

struct RowNumberStatsProbe {
	idx_t virtual_calls = 0;
	idx_t declared_calls = 0;
	idx_t exec_calls = 0;
	DUCKDB_V2_ERROR set_rc = DUCKDB_V2_ERROR_NONE;
};
RowNumberStatsProbe row_number_stats_probe;

void RowNumberStatsCb(duckdb_v2_table_function_stats_info_handle info, duckdb_v2_context_handle context,
                      duckdb_v2_error_info_handle *err) {
	idx_t column = 0;
	duckdb_v2_stats_handle result = nullptr;
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_table_function_stats_get_column_index(info, &column, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_table_function_stats_get_result_stats(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const idx_t virtual_start = static_cast<idx_t>(1) << 63;
	if (column != virtual_start + DUCKDB_V2_TABLE_VIRTUAL_COLUMN_FILE_ROW_NUMBER) {
		row_number_stats_probe.declared_calls++;
		return;
	}
	row_number_stats_probe.virtual_calls++;
	duckdb_v2_value_handle children[3] = {MakeInt64Value(factory, 0), MakeInt64Value(factory, 9), nullptr};
	if (duckdb_v2_value_create_bool(factory, false, &children[2], err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_value_destroy(&children[0]);
		duckdb_v2_value_destroy(&children[1]);
		return;
	}
	const char *names[3] = {"min", "max", "has_null"};
	const idx_t names_lengths[3] = {3, 3, 8};
	duckdb_v2_value_handle bounds = nullptr;
	auto rc = duckdb_v2_value_create_struct(factory, names, names_lengths, children, 3, &bounds, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		row_number_stats_probe.set_rc = duckdb_v2_stats_set_value(result, bounds, err);
	}
	duckdb_v2_value_destroy(&bounds);
	for (auto &child : children) {
		duckdb_v2_value_destroy(&child);
	}
}

void RowNumberStatsExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                          duckdb_v2_error_info_handle *err) {
	row_number_stats_probe.exec_calls++;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vec = nullptr;
	if (duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	// The scan produces no rows
	duckdb_v2_vector_set_size(vec, 0, err);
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

// ===========================================================================
// Registration refuses a single-file function it cannot wrap, and a combine schema callback it cannot invoke.
// ===========================================================================

namespace {

void UnusedCombineCb(duckdb_v2_multi_file_function_combine_schema_info_handle, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *) {
}

// Registers a multi-file function configured by `configure`; `message` receives the error text on failure.
template <class F>
DUCKDB_V2_ERROR RegisterConfiguredMultiFile(EnvFixture &fx, std::string_view name, F &&configure,
                                            std::string &message) {
	duckdb_v2_multi_file_function_handle multi = nullptr;
	REQUIRE(duckdb_v2_multi_file_function_create(fx.factory, &multi, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_multi_file_function_set_name(multi, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	configure(multi);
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

TEST_CASE("V2 multi-file function: unsupported single-file functions and callbacks are refused",
          "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	std::string message;

	// A handed-over function whose only parameter is an INTEGER is reported by its name.
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_table_function_handle single = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &single, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view single_name = "mf_int_single";
	REQUIRE(duckdb_v2_table_function_set_name(single, single_name.data(), single_name.size(), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_table_function_get_signature(single, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "n", 1, integer, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, MultiFileRowsBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(single), MultiFileRowsInitGlobalCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(single), MultiFileRowsExecCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	TestAttachSource(single);
	auto rc = RegisterConfiguredMultiFile(
	    fx, "read_mf_int",
	    [&](duckdb_v2_multi_file_function_handle multi) {
		    REQUIRE(duckdb_v2_multi_file_function_set_single_file_table_function(multi, single, nullptr) ==
		            DUCKDB_V2_ERROR_NONE);
	    },
	    message);
	INFO(message);
	REQUIRE(rc != DUCKDB_V2_ERROR_NONE);
	REQUIRE(message.find("Table function \"mf_int_single\" cannot read single files") != std::string::npos);
	TestDestroyTable(&single);
	duckdb_v2_logical_type_destroy(&integer);

	// A combine schema callback needs a single-file function created with the C API.
	rc = RegisterConfiguredMultiFile(
	    fx, "read_mf_csv",
	    [&](duckdb_v2_multi_file_function_handle multi) {
		    std::string_view csv = "read_single_csv_file";
		    REQUIRE(duckdb_v2_multi_file_function_set_single_file_function(multi, csv.data(), csv.size(), nullptr) ==
		            DUCKDB_V2_ERROR_NONE);
		    REQUIRE(duckdb_v2_multi_file_function_set_combine_schema_callback(multi, UnusedCombineCb, nullptr) ==
		            DUCKDB_V2_ERROR_NONE);
	    },
	    message);
	INFO(message);
	REQUIRE(rc != DUCKDB_V2_ERROR_NONE);
	REQUIRE(message.find("The combine schema callback of multi-file function \"read_mf_csv\" requires") !=
	        std::string::npos);
	// Without the callback, the same function registers.
	rc = RegisterConfiguredMultiFile(
	    fx, "read_mf_csv",
	    [&](duckdb_v2_multi_file_function_handle multi) {
		    std::string_view csv = "read_single_csv_file";
		    REQUIRE(duckdb_v2_multi_file_function_set_single_file_function(multi, csv.data(), csv.size(), nullptr) ==
		            DUCKDB_V2_ERROR_NONE);
	    },
	    message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
}

// ===========================================================================
// A schema maps the elements of a LIST whatever it calls them, in files with and without field ids.
// ===========================================================================

TEST_CASE("V2 multi-file function: a schema maps the elements of a nested LIST", "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	duckdb_v2_table_function_handle single = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &single, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "mf_nested_file";
	REQUIRE(duckdb_v2_table_function_set_name(single, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_table_function_get_signature(single, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	std::string_view file_ident = "file";
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, file_ident.data(), file_ident.size(), any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&any);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, MultiFileNestedBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_get_bind_info_callback(single, MultiFileNestedBindInfoCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(single), MultiFileRowsInitGlobalCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(single), MultiFileNestedExecCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(fx.conn, single, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&single);
	std::string message;
	auto rc = RegisterMultiFile(fx, "read_mf_nested", "mf_nested_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	auto plain = duckdb::TestCreatePath("v2_multi_file_nested_plain.txt");
	auto with_ids = duckdb::TestCreatePath("v2_multi_file_nested_with_ids.txt");
	for (auto &path : {plain, with_ids}) {
		std::ofstream file(path);
		file << "contents\n";
	}
	const std::string files = "['" + plain + "', '" + with_ids + "']";
	// [a, b] counts 10 and [c] counts 1: a list element that is not mapped would read as NULL
	const std::string count = "SELECT (count(*) FILTER (c.names = ['a', 'b']) * 10 + count(*) FILTER (c.names = "
	                          "['c']))::BIGINT FROM read_mf_nested(" +
	                          files;
	REQUIRE(MultiFileQueryI64(fx.conn, count + ")") == 11);
	for (auto element : {"list", "array", "element"}) {
		INFO(element);
		const std::string schema =
		    ", schema = MAP {'c': {name: 'c', type: 'STRUCT(names VARCHAR[])', default_value: NULL, children: MAP {"
		    "'names': {name: 'names', type: 'VARCHAR[]', default_value: NULL, children: MAP {'" +
		    std::string(element) + "': {name: 'element', type: 'VARCHAR', default_value: NULL, children: NULL}}}}}})";
		REQUIRE(MultiFileQueryI64(fx.conn, count + schema) == 11);
	}
	// by field id, only the file with field ids has the column: the other gets the default
	const std::string id_schema =
	    ", schema = MAP {1: {name: 'c', type: 'STRUCT(names VARCHAR[])', default_value: {'names': ['a', 'b']}, "
	    "children: MAP {2: {name: 'names', type: 'VARCHAR[]', default_value: NULL, children: MAP {"
	    "3: {name: 'element', type: 'VARCHAR', default_value: NULL, children: NULL}}}}}})";
	REQUIRE(MultiFileQueryI64(fx.conn, count + id_schema) == 11);
}

// ===========================================================================
// The stats callback of the wrapped function describes the file_row_number virtual column.
// ===========================================================================

TEST_CASE("V2 multi-file function: statistics of the file_row_number virtual column",
          "[capi_v2][multi_file_function][statistics]") {
	EnvFixture fx;
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	duckdb_v2_table_function_handle single = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &single, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "mf_row_stats_file";
	REQUIRE(duckdb_v2_table_function_set_name(single, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_table_function_get_signature(single, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view file_ident = "file";
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, file_ident.data(), file_ident.size(), any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, MultiFileRowsBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_projection_pushdown(single, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_add_virtual_column(single, DUCKDB_V2_TABLE_VIRTUAL_COLUMN_FILE_ROW_NUMBER,
	                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_stats_callback(single, RowNumberStatsCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(single), MultiFileRowsInitGlobalCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(single), RowNumberStatsExecCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(fx.conn, single, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&single);
	duckdb_v2_logical_type_destroy(&any);
	std::string message;
	auto rc = RegisterMultiFile(fx, "read_mf_row_stats", "mf_row_stats_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	auto path = duckdb::TestCreatePath("v2_multi_file_row_stats.txt");
	{
		std::ofstream file(path);
		file << "contents\n";
	}
	auto count = [&](const std::string &predicate) {
		row_number_stats_probe = RowNumberStatsProbe {};
		return MultiFileQueryI64(fx.conn, "SELECT count(*)::BIGINT FROM read_mf_row_stats('" + path +
		                                      "', file_row_number = true) WHERE file_row_number " + predicate);
	};
	// The bounds rule these predicates out: the file is never scanned
	REQUIRE(count("> 9") == 0);
	REQUIRE(row_number_stats_probe.virtual_calls > 0);
	REQUIRE(row_number_stats_probe.set_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(row_number_stats_probe.exec_calls == 0);
	REQUIRE(count("< 0") == 0);
	REQUIRE(row_number_stats_probe.exec_calls == 0);
	REQUIRE(count("IS NULL") == 0);
	REQUIRE(row_number_stats_probe.exec_calls == 0);
	// A predicate the bounds allow is left to the scan
	REQUIRE(count("> 3") == 0);
	REQUIRE(row_number_stats_probe.exec_calls > 0);
}

// ===========================================================================
// A file is scanned by no more threads than the function allows, and every file is scanned.
// ===========================================================================

TEST_CASE("V2 multi-file function: a file is scanned by at most max_threads threads",
          "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads = 8");
	static CapMode default_mode;
	static CapMode four {4, true};
	RegisterCapFile(fx, "mf_cap_default_file", &default_mode);
	RegisterCapFile(fx, "mf_cap_four_file", &four);
	std::string message;
	REQUIRE(RegisterMultiFile(fx, "read_mf_cap_default", "mf_cap_default_file", message) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterMultiFile(fx, "read_mf_cap_four", "mf_cap_four_file", message) == DUCKDB_V2_ERROR_NONE);

	constexpr idx_t FILES = 8;
	for (idx_t i = 0; i < FILES; i++) {
		std::ofstream file(duckdb::TestCreatePath("v2_mf_cap_" + std::to_string(i) + ".txt"));
		file << "contents\n";
	}
	const auto glob = duckdb::TestCreatePath("v2_mf_cap_*.txt");
	const auto single = duckdb::TestCreatePath("v2_mf_cap_0.txt");
	const int64_t file_sum = CAP_ROWS * (CAP_ROWS - 1) / 2;

	for (idx_t round = 0; round < 10; round++) {
		// with the default of one thread, every file is scanned exactly once, by a single thread, and the threads
		// that find a file taken move on to the others
		cap_max_local_states = 0;
		REQUIRE(MultiFileQueryI64(fx.conn, "SELECT count(*) FROM read_mf_cap_default('" + glob + "')") ==
		        static_cast<int64_t>(FILES) * CAP_ROWS);
		REQUIRE(cap_max_local_states == 1);
		REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM read_mf_cap_default('" + glob + "')") ==
		        static_cast<int64_t>(FILES) * file_sum);
		REQUIRE(cap_max_local_states == 1);
		// a single file whose one slot is taken is still scanned to the end
		REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM read_mf_cap_default('" + single + "')") ==
		        file_sum);
		REQUIRE(cap_max_local_states == 1);
	}

	// with four threads allowed, a file gets more than one of them, but never more than four
	cap_max_local_states = 0;
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM read_mf_cap_four('" + single + "')") == file_sum);
	REQUIRE(cap_max_local_states >= 2);
	REQUIRE(cap_max_local_states <= 4);
	cap_max_local_states = 0;
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM read_mf_cap_four('" + glob + "')") ==
	        static_cast<int64_t>(FILES) * file_sum);
	REQUIRE(cap_max_local_states <= 4);
}

// ===========================================================================
// The options the multi-file reader implements for any reader are options of every multi-file function.
// ===========================================================================

TEST_CASE("V2 multi-file function: bound_schema and maximum_files_for_stats", "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	RegisterRowsFile(fx, "mf_options_file", "rows");
	std::string message;
	auto rc = RegisterMultiFile(fx, "read_mf_options", "mf_options_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	auto first = duckdb::TestCreatePath("v2_multi_file_options_1.txt");
	auto second = duckdb::TestCreatePath("v2_multi_file_options_2.txt");
	for (auto &path : {first, second}) {
		std::ofstream file(path);
		file << "contents\n";
	}
	const std::string files = "read_mf_options(['" + first + "', '" + second + "']";

	// The declared schema is the type the scan produces, whatever the files produce
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT (typeof(v) = 'DOUBLE')::BIGINT FROM " + files +
	                                       ", bound_schema = {'v': 'DOUBLE'}, hive_partitioning = false) LIMIT 1") ==
	        1);
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM " + files +
	                                       ", bound_schema = {'v': 'DOUBLE'}, hive_partitioning = false, rows := 3)") ==
	        18);
	// It is validated by the multi-file reader
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT * FROM " + files + ", bound_schema = 42, hive_partitioning = false)", &result) ==
	        DUCKDB_V2_ERROR_QUERY_BINDER);
	duckdb_v2_result_destroy(&result);
	REQUIRE(Query(fx.conn, "SELECT * FROM " + files + ", bound_schema = {'v': 'DOUBLE'})", &result) ==
	        DUCKDB_V2_ERROR_QUERY_BINDER);
	duckdb_v2_result_destroy(&result);

	// A function without statistics has none to read from the files: the option leaves the scan as it is
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT count(*) FROM " + files + ", maximum_files_for_stats = 2)") == 4);
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM " + files + ", maximum_files_for_stats = 1)") == 8);

	// A single-file function cannot declare a parameter of either name
	for (std::string_view name : {"bound_schema", "maximum_files_for_stats"}) {
		const auto single = "mf_clash_" + std::string(name);
		RegisterRowsFile(fx, single, name);
		REQUIRE(RegisterMultiFile(fx, "read_" + single, single, message) != DUCKDB_V2_ERROR_NONE);
		INFO(message);
		REQUIRE(message.find("its named-only parameter \"" + std::string(name) +
		                     "\" clashes with the multi-file option") != std::string::npos);
	}
}

// ===========================================================================
// A scan with an explicit schema binds no file, and still offers the virtual columns of the wrapped function.
// ===========================================================================

TEST_CASE("V2 multi-file function: virtual columns with an explicit schema", "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	RegisterRowsFile(fx, "mf_virtual_file", "rows", true);
	std::string message;
	auto rc = RegisterMultiFile(fx, "read_mf_virtual", "mf_virtual_file", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	RegisterRowsFile(fx, "mf_plain_file", "rows");
	REQUIRE(RegisterMultiFile(fx, "read_mf_plain", "mf_plain_file", message) == DUCKDB_V2_ERROR_NONE);

	auto path = duckdb::TestCreatePath("v2_multi_file_virtual.txt");
	{
		std::ofstream file(path);
		file << "contents\n";
	}
	const std::string schema = ", schema = map {'v': {name: 'v', type: 'BIGINT', default_value: NULL}}";
	const std::string call = "read_mf_virtual('" + path + "'";
	const std::string columns = "SELECT count(*) FROM (DESCRIBE SELECT v, file_row_number, row_tag, filename FROM ";

	// Without and with a schema, the scan has the virtual columns of the function
	REQUIRE(MultiFileQueryI64(fx.conn, columns + call + "))") == 4);
	REQUIRE(MultiFileQueryI64(fx.conn, columns + call + schema + "))") == 4);
	// The schema still decides the columns of the scan
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT sum(v)::BIGINT FROM " + call + schema + ", rows := 3)") == 9);
	REQUIRE(MultiFileQueryI64(fx.conn, "SELECT count(*) FROM (DESCRIBE SELECT * FROM " + call + schema +
	                                       ", file_row_number = true))") == 2);

	// A function that does not declare them does not get them, with or without a schema
	const std::string plain = "read_mf_plain('" + path + "'";
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT row_tag FROM " + plain + schema + ")", &result) == DUCKDB_V2_ERROR_QUERY_BINDER);
	duckdb_v2_result_destroy(&result);
	REQUIRE(Query(fx.conn, "SELECT file_row_number FROM " + plain + schema + ")", &result) ==
	        DUCKDB_V2_ERROR_QUERY_BINDER);
	duckdb_v2_result_destroy(&result);
	REQUIRE(MultiFileQueryI64(fx.conn,
	                          "SELECT count(*) FROM (DESCRIBE SELECT v, filename FROM " + plain + schema + "))") == 2);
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

namespace {

// mf_carry_file(file): CARRY_BATCHES claimed batches of one row per file, v = the number of files its local state's
// slot has read, carried over through the previous local state
constexpr int64_t CARRY_BATCHES = 4;

struct CarryCounters {
	std::atomic<idx_t> fresh {0};
	std::atomic<idx_t> carried {0};
	std::atomic<idx_t> busy_borrows {0};
	std::atomic<idx_t> not_monotonic {0};
	std::atomic<idx_t> locals_created {0};
	std::atomic<idx_t> locals_destroyed {0};

	void Reset() {
		for (auto *counter : {&fresh, &carried, &busy_borrows, &not_monotonic, &locals_created, &locals_destroyed}) {
			*counter = 0;
		}
	}
};
CarryCounters carry;

struct CarryGlobal {
	std::atomic<int64_t> next_batch {0};
};

struct CarryLocal {
	int64_t files_read = 1;
	int64_t batch = -1;
	bool emitted = false;
	std::atomic<bool> in_exec {false};
};

void DeleteCarryGlobal(void *ptr) {
	delete static_cast<CarryGlobal *>(ptr);
}
void DeleteCarryLocal(void *ptr) {
	carry.locals_destroyed++;
	delete static_cast<CarryLocal *>(ptr);
}

void CarryInitGlobalCb(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque state = {new CarryGlobal(), DeleteCarryGlobal, nullptr};
	duckdb_v2_data_source_init_global_set_global_state(info, &state, err);
}

void CarryInitLocalCb(duckdb_v2_data_source_init_local_info_handle info, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	void *previous_ptr = nullptr;
	if (duckdb_v2_data_source_init_local_get_previous_local_state(info, &previous_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto local = new CarryLocal();
	carry.locals_created++;
	if (previous_ptr) {
		auto &previous = *static_cast<CarryLocal *>(previous_ptr);
		carry.carried++;
		if (previous.in_exec) {
			carry.busy_borrows++;
		}
		if (previous.files_read < 1) {
			carry.not_monotonic++;
		}
		local->files_read = previous.files_read + 1;
	} else {
		carry.fresh++;
	}
	duckdb_v2_opaque state = {local, DeleteCarryLocal, nullptr};
	duckdb_v2_data_source_init_local_set_local_state(info, &state, err);
}

void CarryClaimCb(duckdb_v2_data_source_claim_batch_info_handle info, duckdb_v2_context_handle,
                  duckdb_v2_error_info_handle *err) {
	void *global_ptr = nullptr;
	void *local_ptr = nullptr;
	if (duckdb_v2_data_source_claim_batch_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_claim_batch_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<CarryLocal *>(local_ptr);
	auto batch = static_cast<CarryGlobal *>(global_ptr)->next_batch.fetch_add(1);
	if (batch >= CARRY_BATCHES) {
		return;
	}
	local.batch = batch;
	local.emitted = false;
	duckdb_v2_data_source_claim_batch_set_claimed(info, true, err);
}

// Lets the scan read ahead; the batches need no I/O
void CarryScheduleIOCb(duckdb_v2_data_source_schedule_io_info_handle, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *) {
}

void CarryExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	void *local_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vec = nullptr;
	void *raw = nullptr;
	if (duckdb_v2_data_source_exec_get_local_state(info, &local_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(vec, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &local = *static_cast<CarryLocal *>(local_ptr);
	local.in_exec = true;
	idx_t produced = 0;
	if (!local.emitted) {
		static_cast<int64_t *>(raw)[0] = local.files_read;
		local.emitted = true;
		produced = 1;
	}
	local.in_exec = false;
	duckdb_v2_vector_set_size(vec, produced, err);
}

void RegisterCarryFile(EnvFixture &fx) {
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	duckdb_v2_table_function_handle single = nullptr;
	REQUIRE(TestCreateTable(fx.factory, &single, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "mf_carry_file";
	REQUIRE(duckdb_v2_table_function_set_name(single, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_table_function_get_signature(single, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view file_ident = "file";
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, file_ident.data(), file_ident.size(), any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(single, SchedBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto source = TestSourceOf(single);
	REQUIRE(duckdb_v2_data_source_set_init_global_callback(source, CarryInitGlobalCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_init_local_callback(source, CarryInitLocalCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(source, CarryExecCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_claim_batch_callback(source, CarryClaimCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_schedule_io_callback(source, CarryScheduleIOCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(fx.conn, single, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&single);
	duckdb_v2_logical_type_destroy(&any);
}

} // namespace

TEST_CASE("V2 multi-file function: a local state takes over what the previous one learned",
          "[capi_v2][multi_file_function]") {
	EnvFixture fx;
	RegisterCarryFile(fx);
	std::string message;
	REQUIRE(RegisterMultiFile(fx, "read_mf_carry", "mf_carry_file", message) == DUCKDB_V2_ERROR_NONE);
	constexpr int64_t FILES = 6;
	for (int64_t i = 0; i < FILES; i++) {
		std::ofstream file(duckdb::TestCreatePath("v2_mf_carry_" + std::to_string(i) + ".txt"));
		file << "contents\n";
	}
	const auto glob = duckdb::TestCreatePath("v2_mf_carry_*.txt");
	const auto files_sql = [&](const char *aggregate) {
		return std::string("SELECT ") + aggregate + "(v)::BIGINT FROM read_mf_carry('" + glob + "')";
	};

	// one thread without read-ahead: the thread's state of each file takes over that of the file before
	ExecSQL(fx.conn, "SET threads = 1");
	ExecSQL(fx.conn, "SET read_ahead_depth = 0");
	carry.Reset();
	REQUIRE(MultiFileQueryI64(fx.conn, files_sql("max")) == FILES);
	REQUIRE(carry.fresh == 1);
	REQUIRE(carry.carried == FILES - 1);
	REQUIRE(MultiFileQueryI64(fx.conn, files_sql("count")) == FILES * CARRY_BATCHES);
	REQUIRE(MultiFileQueryI64(fx.conn, files_sql("sum")) == CARRY_BATCHES * FILES * (FILES + 1) / 2);

	// outside a multi-file scan there is no previous state
	carry.Reset();
	const auto single_sql =
	    "SELECT max(v)::BIGINT FROM mf_carry_file('" + duckdb::TestCreatePath("v2_mf_carry_0.txt") + "')";
	REQUIRE(MultiFileQueryI64(fx.conn, single_sql) == 1);
	REQUIRE(carry.carried == 0);
	REQUIRE(carry.fresh >= 1);
	REQUIRE(carry.locals_destroyed == carry.locals_created);

	// with read-ahead a recycled state hands over, which reads files in order and is idle while borrowed
	ExecSQL(fx.conn, "SET threads = 4");
	for (auto depth : {"2", "8"}) {
		INFO("read_ahead_depth " << depth);
		ExecSQL(fx.conn, std::string("SET read_ahead_depth = ") + depth);
		for (idx_t round = 0; round < 5; round++) {
			carry.Reset();
			REQUIRE(MultiFileQueryI64(fx.conn, files_sql("count")) == FILES * CARRY_BATCHES);
			REQUIRE(MultiFileQueryI64(fx.conn, files_sql("min")) >= 1);
			REQUIRE(MultiFileQueryI64(fx.conn, files_sql("max")) <= FILES);
			REQUIRE(carry.fresh >= 1);
			REQUIRE(carry.busy_borrows == 0);
			REQUIRE(carry.not_monotonic == 0);
			REQUIRE(carry.locals_destroyed == carry.locals_created);
		}
	}
	ExecSQL(fx.conn, "RESET read_ahead_depth");
	ExecSQL(fx.conn, "RESET threads");
}

} // namespace test_capi_v2
