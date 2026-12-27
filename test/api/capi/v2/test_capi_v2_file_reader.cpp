#include "test_capi_v2.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 table functions in reader mode: the data source lists the files, and a
// registered multi-file reader (read_csv) reads them.
//
// Callbacks avoid Catch assertions: on failure they populate the error slot,
// which surfaces as a query error. Observations are latched into statics.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

//! The column a file of the tests gives through `column_values`, declared by `virtual_columns`
constexpr idx_t PART_COLUMN_INDEX = (static_cast<idx_t>(1) << 63) + (static_cast<idx_t>(1) << 32);

struct FileListProbe {
	//! The files the data source produces, and the part each holds. Owned by the test.
	std::vector<duckdb_v2_value_handle> files;
	std::vector<int32_t> parts;
	//! The reader options the bind callback sets. Owned by the test.
	std::vector<std::pair<std::string, duckdb_v2_value_handle>> options;
	bool declare_column = false;
	bool set_cardinality = false;
	//! Whether the filter pushdown callback narrows the files down to part 2, and accepts the filters
	bool accept_filters = false;
	//! Whether the filter pushdown callback narrows the files down to the part a `part = <constant>` filter names
	bool prune_by_part = false;
	//! The estimate the filter pushdown callback sets when it accepts the filters, or 0 to keep the one of the bind
	idx_t pushdown_cardinality = 0;
	//! Whether the bind callback turns late materialization on (1) or off (0), or leaves it to the reader (-1)
	int late_materialization = -1;

	idx_t init_local_calls = 0;
	idx_t pushdown_calls = 0;
	std::vector<idx_t> pushdown_columns;
	//! How many files the data source produced since its last global state was created
	idx_t files_of_last_scan = 0;
};
FileListProbe file_list_probe;

struct FileListBind {
	int32_t only_part = 0;
};
struct FileListGlobal {
	idx_t position = 0;
};

void DeleteFileListBind(void *ptr) {
	delete static_cast<FileListBind *>(ptr);
}
void DeleteFileListGlobal(void *ptr) {
	delete static_cast<FileListGlobal *>(ptr);
}

void FileListBindCb(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
                    duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	for (auto &option : file_list_probe.options) {
		if (duckdb_v2_table_function_bind_set_reader_option(result, option.first.data(), option.first.size(),
		                                                    option.second, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	if (file_list_probe.late_materialization >= 0 &&
	    duckdb_v2_table_function_bind_set_late_materialization(result, file_list_probe.late_materialization == 1,
	                                                           err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (file_list_probe.declare_column) {
		duckdb_v2_factory_handle factory = nullptr;
		duckdb_v2_context_get_factory(context, &factory, nullptr);
		duckdb_v2_logical_type_handle bigint = nullptr;
		if (duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, nullptr, nullptr, nullptr,
		                                          0, &bigint, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		std::string_view column = "v";
		auto rc = duckdb_v2_table_function_bind_add_result_column(result, column.data(), column.size(), bigint, err);
		duckdb_v2_logical_type_destroy(&bigint);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	if (file_list_probe.set_cardinality &&
	    duckdb_v2_table_function_bind_set_cardinality(result, 4242, false, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque bind_data = {new FileListBind {}, DeleteFileListBind, nullptr};
	duckdb_v2_function_bind_set_bind_data(info, &bind_data, err);
}

void FileListInitGlobalCb(duckdb_v2_data_source_init_global_info_handle info, duckdb_v2_context_handle,
                          duckdb_v2_error_info_handle *err) {
	file_list_probe.files_of_last_scan = 0;
	duckdb_v2_opaque state = {new FileListGlobal {}, DeleteFileListGlobal, nullptr};
	duckdb_v2_data_source_init_global_set_global_state(info, &state, err);
}

void FileListInitLocalCb(duckdb_v2_data_source_init_local_info_handle, duckdb_v2_context_handle,
                         duckdb_v2_error_info_handle *) {
	file_list_probe.init_local_calls++;
}

void FileListExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	void *bind_ptr = nullptr;
	void *global_ptr = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vec = nullptr;
	if (duckdb_v2_data_source_exec_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_global_state(info, &global_ptr, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &bind = *static_cast<FileListBind *>(bind_ptr);
	auto &global = *static_cast<FileListGlobal *>(global_ptr);
	// one file per chunk, so that the scan asks for the files one at a time
	while (global.position < file_list_probe.files.size()) {
		auto index = global.position++;
		if (bind.only_part != 0 && file_list_probe.parts[index] != bind.only_part) {
			continue;
		}
		if (duckdb_v2_vector_set_size(vec, 1, err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_vector_set_value(vec, 0, file_list_probe.files[index], err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		file_list_probe.files_of_last_scan++;
		return;
	}
	duckdb_v2_vector_set_size(vec, 0, err);
}

//! Whether the filter at the index is `part = <integer constant>`, and the part it names
bool FileListPartFilter(duckdb_v2_table_function_filter_pushdown_info_handle info, idx_t index, int32_t &part,
                        duckdb_v2_error_info_handle *err) {
	duckdb_v2_expression_handle filter = nullptr;
	DUCKDB_V2_EXPRESSION_TYPE type;
	idx_t child_count = 0;
	if (duckdb_v2_table_function_filter_pushdown_get_filter(info, index, &filter, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_expression_get_type(filter, &type, err) != DUCKDB_V2_ERROR_NONE ||
	    type != DUCKDB_V2_EXPRESSION_TYPE_COMPARE_EQUAL ||
	    duckdb_v2_expression_get_child_count(filter, &child_count, err) != DUCKDB_V2_ERROR_NONE || child_count != 2) {
		return false;
	}
	duckdb_v2_expression_handle column = nullptr;
	duckdb_v2_expression_handle constant = nullptr;
	DUCKDB_V2_EXPRESSION_TYPE column_type;
	DUCKDB_V2_EXPRESSION_TYPE constant_type;
	if (duckdb_v2_expression_get_child(filter, 0, &column, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_expression_get_child(filter, 1, &constant, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_expression_get_type(column, &column_type, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_expression_get_type(constant, &constant_type, err) != DUCKDB_V2_ERROR_NONE ||
	    column_type != DUCKDB_V2_EXPRESSION_TYPE_BOUND_COLUMN_REF ||
	    constant_type != DUCKDB_V2_EXPRESSION_TYPE_VALUE_CONSTANT) {
		return false;
	}
	idx_t reference = 0;
	idx_t column_index = 0;
	if (duckdb_v2_expression_column_ref_get_index(column, &reference, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_table_function_filter_pushdown_get_column_index(info, reference, &column_index, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    column_index != PART_COLUMN_INDEX) {
		return false;
	}
	duckdb_v2_value_handle value = nullptr;
	if (duckdb_v2_expression_constant_get_value(constant, &value, err) != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	auto rc = duckdb_v2_value_get_int(value, &part, nullptr);
	duckdb_v2_value_destroy(&value);
	return rc == DUCKDB_V2_ERROR_NONE;
}

void FileListPushdownCb(duckdb_v2_table_function_filter_pushdown_info_handle info, duckdb_v2_context_handle,
                        duckdb_v2_error_info_handle *err) {
	file_list_probe.pushdown_calls++;
	idx_t column_count = 0;
	idx_t filter_count = 0;
	void *bind_ptr = nullptr;
	if (duckdb_v2_table_function_filter_pushdown_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_table_function_filter_pushdown_get_filter_count(info, &filter_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_table_function_filter_pushdown_get_bind_data(info, &bind_ptr, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < column_count; i++) {
		idx_t column_index = 0;
		if (duckdb_v2_table_function_filter_pushdown_get_column_index(info, i, &column_index, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		file_list_probe.pushdown_columns.push_back(column_index);
	}
	if (file_list_probe.prune_by_part) {
		auto &bind = *static_cast<FileListBind *>(bind_ptr);
		for (idx_t i = 0; i < filter_count; i++) {
			int32_t part = 0;
			if (!FileListPartFilter(info, i, part, err)) {
				continue;
			}
			// every filter holds for the rows of the scan: a second part leaves no file
			bind.only_part = bind.only_part == 0 || bind.only_part == part ? part : -1;
		}
		return;
	}
	if (!file_list_probe.accept_filters) {
		return;
	}
	static_cast<FileListBind *>(bind_ptr)->only_part = 2;
	for (idx_t i = 0; i < filter_count; i++) {
		if (duckdb_v2_table_function_filter_pushdown_accept(info, i, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	if (file_list_probe.pushdown_cardinality != 0) {
		duckdb_v2_table_function_filter_pushdown_set_cardinality(info, file_list_probe.pushdown_cardinality, false,
		                                                         err);
	}
}

std::string FileListErrorText(duckdb_v2_error_info_handle &err) {
	std::string message;
	if (err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
		duckdb_v2_error_info_destroy(&err);
	}
	return message;
}

int64_t FileListQueryI64(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	auto message = FileListErrorText(err);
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

//! The value of the first column of the first row of a query. Owned by the caller.
duckdb_v2_value_handle FileListQueryValue(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	auto message = FileListErrorText(err);
	INFO(sql << ": " << message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_vector_get_value(vec, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return value;
}

//! The plan EXPLAIN shows for a query
std::string FileListExplain(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, "EXPLAIN " + sql, &result, &err);
	auto message = FileListErrorText(err);
	INFO(sql << ": " << message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	std::string plan;
	while (auto chunk = StepChunk(result)) {
		duckdb_v2_vector_handle vec = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, 1, &vec, nullptr);
		duckdb_v2_value_handle value = nullptr;
		REQUIRE(duckdb_v2_vector_get_value(vec, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
		const char *text = nullptr;
		idx_t text_length = 0;
		REQUIRE(duckdb_v2_value_get_varchar(value, &text, &text_length, nullptr) == DUCKDB_V2_ERROR_NONE);
		plan += std::string(text, text_length);
		duckdb_v2_value_destroy(&value);
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return plan;
}

//! The estimate EXPLAIN shows as "~<n> rows" for the lowest operator of a query
idx_t FileListScanEstimate(duckdb_v2_connection_handle conn, const std::string &sql) {
	auto plan = FileListExplain(conn, sql);
	auto pos = plan.rfind(" rows");
	auto start = pos == std::string::npos ? pos : plan.rfind('~', pos);
	INFO(plan);
	REQUIRE(start != std::string::npos);
	idx_t estimate = 0;
	for (auto i = start + 1; i < pos; i++) {
		if (plan[i] != ',') {
			REQUIRE(std::isdigit(static_cast<unsigned char>(plan[i])));
			estimate = estimate * 10 + static_cast<idx_t>(plan[i] - '0');
		}
	}
	return estimate;
}

//! The number of files of the scan EXPLAIN shows as "Scanning Files: <n>/<total>", or "" without one
std::string FileListScanningFiles(duckdb_v2_connection_handle conn, const std::string &sql) {
	auto plan = FileListExplain(conn, sql);
	auto pos = plan.find("Scanning Files:");
	if (pos == std::string::npos) {
		return std::string();
	}
	pos += 15;
	while (pos < plan.size() && !std::isdigit(static_cast<unsigned char>(plan[pos]))) {
		pos++;
	}
	auto end = pos;
	while (end < plan.size() && (std::isdigit(static_cast<unsigned char>(plan[end])) || plan[end] == '/')) {
		end++;
	}
	return plan.substr(pos, end - pos);
}

//! The error a query fails with, or an empty string if it succeeds
std::string FileListQueryError(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	duckdb_v2_result_destroy(&result);
	auto message = FileListErrorText(err);
	if (rc != DUCKDB_V2_ERROR_NONE && message.empty()) {
		message = "failed without a message";
	}
	return message;
}

//! A file struct: STRUCT(filename VARCHAR, column_values STRUCT(part INTEGER), row_count UBIGINT)
duckdb_v2_value_handle MakeFile(duckdb_v2_factory_handle factory, const std::string &path, int32_t part,
                                uint64_t row_count) {
	duckdb_v2_value_handle part_value = MakeInt32Value(factory, part);
	const char *part_name = "part";
	idx_t part_name_length = 4;
	duckdb_v2_value_handle column_values = nullptr;
	REQUIRE(duckdb_v2_value_create_struct(factory, &part_name, &part_name_length, &part_value, 1, &column_values,
	                                      nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle rows = nullptr;
	REQUIRE(duckdb_v2_value_create_ubigint(factory, row_count, &rows, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto filename = MakeVarcharValue(factory, path);
	const char *names[] = {"filename", "column_values", "row_count"};
	idx_t name_lengths[] = {8, 13, 9};
	duckdb_v2_value_handle children[] = {filename, column_values, rows};
	duckdb_v2_value_handle file = nullptr;
	REQUIRE(duckdb_v2_value_create_struct(factory, names, name_lengths, children, 3, &file, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&filename);
	duckdb_v2_value_destroy(&rows);
	duckdb_v2_value_destroy(&column_values);
	duckdb_v2_value_destroy(&part_value);
	return file;
}

//! virtual_columns := MAP {'part': 'INTEGER'}
duckdb_v2_value_handle MakeVirtualColumns(duckdb_v2_factory_handle factory) {
	auto varchar = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	auto key = MakeVarcharValue(factory, "part");
	auto type = MakeVarcharValue(factory, "INTEGER");
	duckdb_v2_value_handle map = nullptr;
	REQUIRE(duckdb_v2_value_create_map(factory, varchar, varchar, &key, &type, 1, &map, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&type);
	duckdb_v2_value_destroy(&key);
	duckdb_v2_logical_type_destroy(&varchar);
	return map;
}

struct FileListFixture {
	EnvFixture fx;
	duckdb_v2_table_function_handle function = nullptr;
	duckdb_v2_logical_type_handle file_type = nullptr;

	FileListFixture() {
		file_list_probe = FileListProbe {};
		auto first = duckdb::TestCreatePath("v2_file_reader_1.csv");
		auto second = duckdb::TestCreatePath("v2_file_reader_2.csv");
		{
			std::ofstream file(first);
			file << "i\n1\n2\n3\n";
		}
		{
			std::ofstream file(second);
			file << "i\n10\n20\n";
		}
		// the row counts are off on purpose: count(*) is answered from them without reading the files
		file_list_probe.files.push_back(MakeFile(fx.factory, first, 1, 100));
		file_list_probe.files.push_back(MakeFile(fx.factory, second, 2, 200));
		file_list_probe.parts = {1, 2};
		file_list_probe.options.emplace_back("virtual_columns", MakeVirtualColumns(fx.factory));
		file_list_probe.options.emplace_back("header", MakeBoolValue(fx.factory, true));
		REQUIRE(duckdb_v2_value_get_logical_type(file_list_probe.files[0], &file_type, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		function = CreateFunction("list_files");
	}
	~FileListFixture() {
		TestDestroyTable(&function);
		duckdb_v2_logical_type_destroy(&file_type);
		for (auto &file : file_list_probe.files) {
			duckdb_v2_value_destroy(&file);
		}
		for (auto &option : file_list_probe.options) {
			duckdb_v2_value_destroy(&option.second);
		}
		file_list_probe = FileListProbe {};
	}

	duckdb_v2_table_function_handle CreateFunction(std::string_view name) {
		duckdb_v2_table_function_handle result = nullptr;
		REQUIRE(TestCreateTable(fx.factory, &result, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_table_function_set_name(result, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_table_function_set_bind_callback(result, FileListBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_table_function_set_filter_pushdown_callback(result, FileListPushdownCb, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_source_set_init_global_callback(TestSourceOf(result), FileListInitGlobalCb, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_source_set_init_local_callback(TestSourceOf(result), FileListInitLocalCb, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(result), FileListExecCb, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		return result;
	}

	DUCKDB_V2_ERROR Register(duckdb_v2_table_function_handle target, std::string_view reader, std::string &message) {
		duckdb_v2_error_info_handle err = nullptr;
		auto rc = duckdb_v2_table_function_set_file_reader(target, reader.data(), reader.size(), file_type, &err);
		if (rc == DUCKDB_V2_ERROR_NONE) {
			rc = TestRegisterTable(fx.conn, target, &err);
		}
		message = FileListErrorText(err);
		return rc;
	}
};

} // namespace

TEST_CASE("V2 file reader: a table function lists the files a reader reads", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	std::string message;
	auto rc = fixture.Register(fixture.function, "read_csv", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	// the reader declares the columns, and the file values give the virtual column
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files()") == 36);
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i * part)::BIGINT FROM list_files()") == 66);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM (DESCRIBE SELECT * FROM list_files())") == 1);
	REQUIRE(FileListQueryI64(conn, "SELECT count(DISTINCT filename) FROM list_files()") == 2);
	// the data source runs outside of a pipeline, with a local state
	REQUIRE(file_list_probe.init_local_calls > 0);

	// count(*) is answered from the row counts of the files
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files()") == 300);

	// a filter the callback does not accept is applied by the reader, and prunes the files by their values
	file_list_probe.pushdown_columns.clear();
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE part = 2") == 30);
	REQUIRE(file_list_probe.pushdown_calls > 0);
	REQUIRE(std::find(file_list_probe.pushdown_columns.begin(), file_list_probe.pushdown_columns.end(),
	                  PART_COLUMN_INDEX) != file_list_probe.pushdown_columns.end());
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE i > 2") == 33);

	// an accepted filter narrows down the files the data source produces, which then starts over
	file_list_probe.accept_filters = true;
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE part = 2") == 30);
	REQUIRE(file_list_probe.files_of_last_scan == 1);
	// the reader still applies an accepted filter to the rows of the files that are left
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE i > 10") == 20);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE i > 10") == 1);
	// the filters of a subquery reach the scan in more than one pushdown, and the reader still applies them
	auto calls = file_list_probe.pushdown_calls;
	REQUIRE(FileListQueryI64(
	            conn, "SELECT sum(i)::BIGINT FROM (SELECT * FROM list_files() WHERE part = 2) WHERE i > 10") == 20);
	REQUIRE(file_list_probe.pushdown_calls > calls);
	REQUIRE(file_list_probe.files_of_last_scan == 1);
	REQUIRE(FileListQueryError(conn,
	                           "EXPLAIN SELECT * FROM (SELECT * FROM list_files() WHERE part = 2) WHERE i > 10") == "");
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE part = 2 AND i > 10") == 20);
	file_list_probe.accept_filters = false;
}

TEST_CASE("V2 file reader: the filter pushdown replaces the estimate of the bind", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	std::string message;
	REQUIRE(fixture.Register(fixture.function, "read_csv", message) == DUCKDB_V2_ERROR_NONE);
	file_list_probe.set_cardinality = true;
	file_list_probe.accept_filters = true;
	const std::string sql = "SELECT * FROM list_files() WHERE part = 2";

	// a pushdown that narrows the files down without setting an estimate keeps the one of the bind
	auto bind_estimate = FileListScanEstimate(conn, sql);
	REQUIRE(bind_estimate > 0);
	file_list_probe.pushdown_cardinality = 4242;
	REQUIRE(FileListScanEstimate(conn, sql) == bind_estimate);

	// the estimate of the pushdown replaces it, and the optimizer applies the filters to it as to the bind's
	file_list_probe.pushdown_cardinality = 4242000;
	auto pushdown_estimate = FileListScanEstimate(conn, sql);
	INFO(bind_estimate << " " << pushdown_estimate);
	REQUIRE(pushdown_estimate >= bind_estimate * 1000 - 1000);
	REQUIRE(pushdown_estimate <= bind_estimate * 1000 + 1000);
	// the estimate is a hint: the scan still produces the rows of the files it narrowed down to
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE part = 2") == 30);
	file_list_probe.pushdown_cardinality = 0;
	file_list_probe.accept_filters = false;
	file_list_probe.set_cardinality = false;
}

TEST_CASE("V2 file reader: the bind callback sets the options of the reader", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	std::string message;
	REQUIRE(fixture.Register(fixture.function, "read_csv", message) == DUCKDB_V2_ERROR_NONE);

	// the cardinality of the bind replaces the estimate of the reader
	file_list_probe.set_cardinality = true;
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files()") == 36);
	file_list_probe.set_cardinality = false;

	// the options are cast to the types the reader declares
	duckdb_v2_value_destroy(&file_list_probe.options[1].second);
	file_list_probe.options[1].second = MakeVarcharValue(fixture.fx.factory, "true");
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files()") == 36);

	// an option the reader does not have fails the bind
	file_list_probe.options.emplace_back("no_such_option", MakeBoolValue(fixture.fx.factory, true));
	REQUIRE_THAT(FileListQueryError(conn, "SELECT * FROM list_files()"), Catch::Contains("no option no_such_option"));
	duckdb_v2_value_destroy(&file_list_probe.options.back().second);
	file_list_probe.options.pop_back();

	// an invalid value is rejected by the reader when it binds
	file_list_probe.options.emplace_back("cast_mode", MakeVarcharValue(fixture.fx.factory, "lenient"));
	REQUIRE_THAT(FileListQueryError(conn, "SELECT * FROM list_files()"),
	             Catch::Contains("cast_mode must be 'strict' or 'try'"));
	duckdb_v2_value_destroy(&file_list_probe.options.back().second);
	file_list_probe.options.pop_back();

	// the reader declares the columns, not the bind callback
	file_list_probe.declare_column = true;
	REQUIRE_THAT(FileListQueryError(conn, "SELECT * FROM list_files()"), Catch::Contains("declared result columns"));
	file_list_probe.declare_column = false;
}

TEST_CASE("V2 file reader: the copies of a plan keep the files their own filters leave", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	std::string message;
	REQUIRE(fixture.Register(fixture.function, "read_csv", message) == DUCKDB_V2_ERROR_NONE);
	file_list_probe.prune_by_part = true;

	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE part = 1") == 6);
	REQUIRE(file_list_probe.files_of_last_scan == 1);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE part = 1 AND part = 2") == 0);
	// each scan of the function prunes with its own filters, wherever the plan copies or repeats a scan
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM (SELECT i FROM list_files() WHERE part = 1 UNION ALL "
	                               "SELECT i FROM list_files() WHERE part = 2)") == 36);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() a JOIN list_files() b ON a.part = 1 AND "
	                               "b.part = 2") == 6);
	for (auto materialized : {"MATERIALIZED", "NOT MATERIALIZED"}) {
		INFO(materialized);
		auto cte = std::string("WITH c AS ") + materialized + " (SELECT i, part FROM list_files()) ";
		REQUIRE(FileListQueryI64(conn, cte + "SELECT ((SELECT sum(i) FROM c WHERE part = 1) + (SELECT sum(i) FROM c "
		                                     "WHERE part = 2))::BIGINT") == 36);
		REQUIRE(FileListQueryI64(
		            conn, cte + "SELECT sum(i)::BIGINT FROM ((SELECT * FROM c WHERE part = 1 ORDER BY i "
		                        "LIMIT 2) UNION ALL (SELECT * FROM c WHERE part = 2 ORDER BY i LIMIT 1))") == 13);
	}
	// a prepared statement binds the scan anew for each value
	REQUIRE(RunSql(conn, "PREPARE part_sum AS SELECT sum(i)::BIGINT FROM list_files() WHERE part = $1") ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(FileListQueryI64(conn, "EXECUTE part_sum(1)") == 6);
	REQUIRE(FileListQueryI64(conn, "EXECUTE part_sum(2)") == 30);
	REQUIRE(FileListQueryI64(conn, "EXECUTE part_sum(1)") == 6);
	file_list_probe.prune_by_part = false;
}

//! Replaces the files of the fixture with three files of columns i, s and d in the format (csv or parquet), with
//! their statistics: the second file holds a NaN, which the bounds of d leave out
void UseStatisticsFiles(FileListFixture &fixture, const std::string &format) {
	auto &conn = fixture.fx.conn;
	for (auto &file : file_list_probe.files) {
		duckdb_v2_value_destroy(&file);
	}
	file_list_probe.files.clear();
	duckdb_v2_logical_type_destroy(&fixture.file_type);
	const char *rows[] = {"SELECT 1 AS i, 'a1' AS s, 1::DOUBLE AS d UNION ALL SELECT 2, 'a2', 2",
	                      "SELECT 10 AS i, 'b1' AS s, 'nan'::DOUBLE AS d UNION ALL SELECT 11, 'b2', 11",
	                      "SELECT 20 AS i, 'c1' AS s, 20::DOUBLE AS d UNION ALL SELECT 21, 'c2', 21"};
	const char *statistics[] = {
	    "MAP {'i': MAP {'min': '1', 'max': '2'}, 's': MAP {'min': 'a1', 'max': 'a2'}, 'd': MAP {'min': '1', 'max': "
	    "'2', 'has_nan': 'false'}}",
	    "MAP {'i': MAP {'min': '10', 'max': '11'}, 's': MAP {'min': 'b1', 'max': 'b2'}, 'd': MAP {'min': '11', 'max': "
	    "'11', 'has_nan': 'true'}}",
	    "MAP {'i': MAP {'min': '20', 'max': '21'}, 's': MAP {'min': 'c1', 'max': 'c2'}, 'd': MAP {'min': '20', 'max': "
	    "'21'}}"};
	for (idx_t i = 0; i < 3; i++) {
		auto path = duckdb::TestCreatePath("v2_file_reader_stats_" + std::to_string(i) + "." + format);
		auto copy = "COPY (SELECT i::BIGINT AS i, s, d FROM (" + std::string(rows[i]) + ")) TO '" + path +
		            "' (FORMAT " + format + ")";
		REQUIRE(RunSql(conn, copy) == DUCKDB_V2_ERROR_NONE);
		file_list_probe.files.push_back(FileListQueryValue(conn, "SELECT {'filename': '" + path +
		                                                             "', 'column_statistics': " + statistics[i] + "}"));
	}
	file_list_probe.parts = {1, 2, 3};
	for (auto &option : file_list_probe.options) {
		duckdb_v2_value_destroy(&option.second);
	}
	file_list_probe.options.clear();
	if (format == "csv") {
		file_list_probe.options.emplace_back("header", MakeBoolValue(fixture.fx.factory, true));
		file_list_probe.options.emplace_back(
		    "columns", FileListQueryValue(conn, "SELECT {'i': 'BIGINT', 's': 'VARCHAR', 'd': 'DOUBLE'}"));
	}
	REQUIRE(duckdb_v2_value_get_logical_type(file_list_probe.files[0], &fixture.file_type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	std::string message;
	auto rc = fixture.Register(fixture.function, "read_" + format, message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 file reader: string bounds, NaN and disjunctions prune the files", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	UseStatisticsFiles(fixture, "csv");

	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files()") == 65);
	// string bounds
	REQUIRE(FileListScanningFiles(conn, "SELECT * FROM list_files() WHERE s = 'b2'") == "1/3");
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE s = 'b2'") == 11);
	REQUIRE(FileListScanningFiles(conn, "SELECT * FROM list_files() WHERE s IN ('a1', 'c2')") == "2/3");
	// a disjunction over two columns
	REQUIRE(FileListScanningFiles(conn, "SELECT * FROM list_files() WHERE i = 2 OR s = 'c1'") == "2/3");
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM list_files() WHERE i = 2 OR s = 'c1'") == 22);
	// a file with NaN is kept for a filter NaN passes, as NaN orders above every other value
	REQUIRE(FileListScanningFiles(conn, "SELECT * FROM list_files() WHERE d > 50") == "1/3");
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE d > 50") == 1);
	REQUIRE(FileListScanningFiles(conn, "SELECT * FROM list_files() WHERE d < 5") == "1/3");
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE d < 5") == 2);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE d = 15") == 0);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE d = 'NaN'::DOUBLE") == 1);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE isnan(d)") == 1);
}

TEST_CASE("V2 file reader: a Top-N reads the files that hold its first rows first", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	if (FileListQueryI64(conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'read_parquet'") == 0) {
		// the Top-N filter reaches only a reader with filter pushdown
		return;
	}
	UseStatisticsFiles(fixture, "parquet");
	REQUIRE(RunSql(conn, "SET threads = 1") == DUCKDB_V2_ERROR_NONE);
	// files opened ahead of the scan are opened before the Top-N has rows to skip them with
	REQUIRE(RunSql(conn, "SET read_ahead_depth = 0") == DUCKDB_V2_ERROR_NONE);

	REQUIRE(FileListQueryI64(conn, "SELECT i FROM list_files() ORDER BY i DESC LIMIT 1") == 21);
	REQUIRE(FileListQueryI64(conn, "SELECT i FROM list_files() ORDER BY i LIMIT 1") == 1);
	REQUIRE(FileListQueryI64(conn, "SELECT i FROM list_files() ORDER BY s DESC LIMIT 1") == 21);
	// NaN orders above every other value
	REQUIRE(FileListQueryI64(conn, "SELECT i FROM list_files() ORDER BY d DESC LIMIT 1") == 10);
	// without an order, the files are read as they are listed
	REQUIRE(FileListQueryI64(conn, "SELECT i FROM list_files() LIMIT 1") == 1);
	for (auto order : {"i DESC", "s DESC", "d DESC"}) {
		INFO(order);
		auto plan =
		    FileListExplain(conn, std::string("ANALYZE SELECT i FROM list_files() ORDER BY ") + order + " LIMIT 1");
		REQUIRE_THAT(plan, Catch::Contains("Total Files Read: 1"));
		REQUIRE_THAT(plan, Catch::Contains("Total Files Skipped: 2"));
	}
	// the file_index of a row stays the position of its file in the list
	REQUIRE(FileListQueryI64(conn, "SELECT file_index::BIGINT FROM list_files() ORDER BY i DESC LIMIT 1") == 2);
}

TEST_CASE("V2 file reader: the bind callback turns late materialization on and off", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	if (FileListQueryI64(conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'read_parquet'") == 0) {
		return;
	}
	UseStatisticsFiles(fixture, "parquet");
	REQUIRE(RunSql(conn, "SET explain_output = 'optimized_only'") == DUCKDB_V2_ERROR_NONE);
	std::string top_n = "SELECT * FROM list_files() ORDER BY i DESC LIMIT 2";
	std::string top_n_sum = "SELECT (sum(i) + sum(d) + sum(length(s)))::BIGINT FROM (" + top_n + ")";

	// without the call, the scan does what the reader does: parquet late-materializes
	REQUIRE_THAT(FileListExplain(conn, top_n), Catch::Contains("Comparison Join"));
	REQUIRE(FileListQueryI64(conn, top_n_sum) == 86);
	file_list_probe.late_materialization = 0;
	REQUIRE_THAT(FileListExplain(conn, top_n), !Catch::Contains("Comparison Join"));
	REQUIRE(FileListQueryI64(conn, top_n_sum) == 86);
	file_list_probe.late_materialization = 1;
	REQUIRE_THAT(FileListExplain(conn, top_n), Catch::Contains("Comparison Join"));
	REQUIRE(FileListQueryI64(conn, top_n_sum) == 86);
	// the files of the second scan are those of the first, in the same order
	REQUIRE(FileListQueryI64(conn, "SELECT sum(file_index)::BIGINT FROM (SELECT file_index, s FROM list_files() "
	                               "ORDER BY i DESC LIMIT 3)") == 5);
	// a filter over a virtual column is applied to the scan of the row ids too
	std::string filtered = "SELECT * FROM list_files() WHERE file_row_number = 0 ORDER BY i DESC LIMIT 2";
	REQUIRE(FileListQueryI64(conn, "SELECT sum(i)::BIGINT FROM (" + filtered + ")") == 30);

	// only a function in reader mode can set it
	file_list_probe.late_materialization = 0;
	auto plain = fixture.CreateFunction("plain_list");
	REQUIRE(TestRegisterTable(conn, plain, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&plain);
	REQUIRE_THAT(FileListQueryError(conn, "SELECT * FROM plain_list()"), Catch::Contains("reader mode"));
	file_list_probe.late_materialization = -1;
	REQUIRE(duckdb_v2_table_function_bind_set_late_materialization(nullptr, true, nullptr) != DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 file reader: invalid configurations are rejected", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	std::string message;

	// the reader must be a registered multi-file reader
	REQUIRE(fixture.Register(fixture.function, "no_such_reader", message) != DUCKDB_V2_ERROR_NONE);
	REQUIRE_THAT(message, Catch::Contains("does not exist"));
	REQUIRE(fixture.Register(fixture.function, "range", message) != DUCKDB_V2_ERROR_NONE);
	REQUIRE_THAT(message, Catch::Contains("is not a multi-file reader"));

	// the files are paths or file structs
	auto integer = MakeType(fixture.fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_table_function_set_file_reader(fixture.function, "read_csv", 8, integer, &err) !=
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE_THAT(FileListErrorText(err), Catch::Contains("VARCHAR paths, or a STRUCT with a VARCHAR filename field"));
	duckdb_v2_logical_type_destroy(&integer);

	// the reader provides what scans the files
	auto projected = fixture.CreateFunction("list_files_projected");
	REQUIRE(duckdb_v2_table_function_set_projection_pushdown(projected, true, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(fixture.Register(projected, "read_csv", message) != DUCKDB_V2_ERROR_NONE);
	REQUIRE_THAT(message, Catch::Contains("cannot have projection pushdown"));
	TestDestroyTable(&projected);

	// a function that lists no files has no reader options
	auto plain = fixture.CreateFunction("list_files_plain");
	REQUIRE(TestRegisterTable(fixture.fx.conn, plain, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE_THAT(FileListQueryError(fixture.fx.conn, "SELECT * FROM list_files_plain()"),
	             Catch::Contains("Only a table function that lists the files of a reader has reader options"));
	TestDestroyTable(&plain);
}

namespace {

//! A file struct: STRUCT(filename VARCHAR, column_defaults STRUCT(part INTEGER)), with a NULL part when `part` is 0
duckdb_v2_value_handle MakeFileWithDefault(duckdb_v2_factory_handle factory, const std::string &path, int32_t part) {
	duckdb_v2_value_handle part_value = nullptr;
	if (part == 0) {
		auto integer = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
		REQUIRE(duckdb_v2_value_create_null(factory, integer, &part_value, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_logical_type_destroy(&integer);
	} else {
		part_value = MakeInt32Value(factory, part);
	}
	const char *part_name = "part";
	idx_t part_name_length = 4;
	duckdb_v2_value_handle defaults = nullptr;
	REQUIRE(duckdb_v2_value_create_struct(factory, &part_name, &part_name_length, &part_value, 1, &defaults, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	auto filename = MakeVarcharValue(factory, path);
	const char *names[] = {"filename", "column_defaults"};
	idx_t name_lengths[] = {8, 15};
	duckdb_v2_value_handle children[] = {filename, defaults};
	duckdb_v2_value_handle file = nullptr;
	REQUIRE(duckdb_v2_value_create_struct(factory, names, name_lengths, children, 2, &file, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&filename);
	duckdb_v2_value_destroy(&defaults);
	duckdb_v2_value_destroy(&part_value);
	return file;
}

} // namespace

TEST_CASE("V2 file reader: column defaults give the columns a file lacks", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	auto with_part = duckdb::TestCreatePath("v2_file_reader_with_part.csv");
	auto without_part = duckdb::TestCreatePath("v2_file_reader_without_part.csv");
	{
		std::ofstream file(with_part);
		file << "i,part\n1,7\n";
	}
	{
		std::ofstream file(without_part);
		file << "i\n10\n";
	}
	for (auto &file : file_list_probe.files) {
		duckdb_v2_value_destroy(&file);
	}
	for (auto &option : file_list_probe.options) {
		duckdb_v2_value_destroy(&option.second);
	}
	// both files give the default 5: the file with the column keeps its own value
	file_list_probe.files = {MakeFileWithDefault(fixture.fx.factory, with_part, 5),
	                         MakeFileWithDefault(fixture.fx.factory, without_part, 5)};
	file_list_probe.parts = {1, 2};
	file_list_probe.options.clear();
	file_list_probe.options.emplace_back("header", MakeBoolValue(fixture.fx.factory, true));
	file_list_probe.options.emplace_back("union_by_name", MakeBoolValue(fixture.fx.factory, true));
	duckdb_v2_logical_type_destroy(&fixture.file_type);
	REQUIRE(duckdb_v2_value_get_logical_type(file_list_probe.files[0], &fixture.file_type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	std::string message;
	auto rc = fixture.Register(fixture.function, "read_csv", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	REQUIRE(FileListQueryI64(conn, "SELECT part::BIGINT FROM list_files() WHERE i = 1") == 7);
	REQUIRE(FileListQueryI64(conn, "SELECT part::BIGINT FROM list_files() WHERE i = 10") == 5);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE part = 5") == 1);

	// a NULL default is a NULL column
	duckdb_v2_value_destroy(&file_list_probe.files[1]);
	file_list_probe.files[1] = MakeFileWithDefault(fixture.fx.factory, without_part, 0);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE part IS NULL") == 1);
	REQUIRE(FileListQueryI64(conn, "SELECT part::BIGINT FROM list_files() WHERE i = 1") == 7);
}

// The value of a query of one row and one column, owned by the caller
duckdb_v2_value_handle QueryValue(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vector = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_vector_get_value(vector, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return value;
}

TEST_CASE("V2 file reader: column defaults by field id", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	auto with_part = duckdb::TestCreatePath("v2_file_reader_ids_with_part.parquet");
	auto without_part = duckdb::TestCreatePath("v2_file_reader_ids_without_part.parquet");
	// the file with the column names it differently: the field id finds it
	REQUIRE(RunSql(conn, "COPY (SELECT 1::BIGINT AS i, 7 AS stored_part) TO '" + with_part +
	                         "' (FORMAT parquet, FIELD_IDS {i: 1, stored_part: 2})") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(conn, "COPY (SELECT 10::BIGINT AS i) TO '" + without_part +
	                         "' (FORMAT parquet, FIELD_IDS {i: 1})") == DUCKDB_V2_ERROR_NONE);
	for (auto &file : file_list_probe.files) {
		duckdb_v2_value_destroy(&file);
	}
	for (auto &option : file_list_probe.options) {
		duckdb_v2_value_destroy(&option.second);
	}
	file_list_probe.files = {MakeFileWithDefault(fixture.fx.factory, with_part, 5),
	                         MakeFileWithDefault(fixture.fx.factory, without_part, 5)};
	file_list_probe.parts = {1, 2};
	file_list_probe.options.clear();
	file_list_probe.options.emplace_back(
	    "schema", QueryValue(conn, "SELECT MAP {1: {name: 'i', type: 'BIGINT', default_value: NULL::VARCHAR}, "
	                               "2: {name: 'part', type: 'INTEGER', default_value: '-1'}}"));
	duckdb_v2_logical_type_destroy(&fixture.file_type);
	REQUIRE(duckdb_v2_value_get_logical_type(file_list_probe.files[0], &fixture.file_type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	std::string message;
	auto rc = fixture.Register(fixture.function, "read_parquet", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);

	REQUIRE(FileListQueryI64(conn, "SELECT part::BIGINT FROM list_files() WHERE i = 1") == 7);
	REQUIRE(FileListQueryI64(conn, "SELECT part::BIGINT FROM list_files() WHERE i = 10") == 5);
	// a NULL default is a NULL column
	duckdb_v2_value_destroy(&file_list_probe.files[1]);
	file_list_probe.files[1] = MakeFileWithDefault(fixture.fx.factory, without_part, 0);
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files() WHERE part IS NULL") == 1);
	REQUIRE(FileListQueryI64(conn, "SELECT part::BIGINT FROM list_files() WHERE i = 1") == 7);
}

TEST_CASE("V2 file reader: the cardinality of the bind applies to a scan without files", "[capi_v2][file_reader]") {
	FileListFixture fixture;
	auto &conn = fixture.fx.conn;
	auto path = duckdb::TestCreatePath("v2_file_reader_no_files.parquet");
	REQUIRE(RunSql(conn, "COPY (SELECT 1::BIGINT AS i) TO '" + path + "' (FORMAT parquet)") == DUCKDB_V2_ERROR_NONE);
	for (auto &file : file_list_probe.files) {
		duckdb_v2_value_destroy(&file);
	}
	for (auto &option : file_list_probe.options) {
		duckdb_v2_value_destroy(&option.second);
	}
	file_list_probe.files = {MakeFileWithDefault(fixture.fx.factory, path, 5)};
	file_list_probe.parts = {1};
	file_list_probe.options.clear();
	file_list_probe.options.emplace_back(
	    "schema", QueryValue(conn, "SELECT MAP {1: {name: 'i', type: 'BIGINT', default_value: NULL::VARCHAR}}"));
	file_list_probe.options.emplace_back("allow_empty", MakeBoolValue(fixture.fx.factory, true));
	duckdb_v2_logical_type_destroy(&fixture.file_type);
	REQUIRE(duckdb_v2_value_get_logical_type(file_list_probe.files[0], &fixture.file_type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	std::string message;
	auto rc = fixture.Register(fixture.function, "read_parquet", message);
	INFO(message);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	// with an estimate of its own and no filter, planning the scan does not run the data source
	file_list_probe.set_cardinality = true;
	file_list_probe.files_of_last_scan = 999;
	REQUIRE_THAT(FileListExplain(conn, "SELECT * FROM list_files()"), Catch::Contains("~4,242 rows"));
	REQUIRE(file_list_probe.files_of_last_scan == 999);
	file_list_probe.set_cardinality = false;
	for (auto &file : file_list_probe.files) {
		duckdb_v2_value_destroy(&file);
	}
	file_list_probe.files.clear();
	file_list_probe.parts.clear();

	// the data source produces no file: the estimate of the bind is not replaced by an exact zero
	file_list_probe.set_cardinality = true;
	REQUIRE_THAT(FileListExplain(conn, "SELECT * FROM list_files()"), Catch::Contains("~4,242 rows"));
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files()") == 0);
	// without one, a scan of no files is still known to be empty
	file_list_probe.set_cardinality = false;
	REQUIRE_THAT(FileListExplain(conn, "SELECT * FROM list_files()"), !Catch::Contains("~4,242 rows"));
	REQUIRE(FileListQueryI64(conn, "SELECT count(*) FROM list_files()") == 0);
}

} // namespace test_capi_v2
