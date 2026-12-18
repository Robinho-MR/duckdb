#include "test_capi_v2.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 index type tests: the vacuum callback and visiting the indexes of an
// index type through a context. The index type is a sorted array of
// (key, row id) pairs over an INTEGER key, which the vacuum callback sorts
// and compacts. A pragma visits the indexes, as an extension's info function
// would.
//
// Callbacks avoid Catch assertions: they record what they see, and the test
// checks the record afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace index_maintenance {

using SortedRow = std::pair<int32_t, int64_t>;

// What the callbacks of the sorted index type saw. It is the user data of the index type.
struct SortedRecord {
	idx_t creates = 0;
	idx_t destroys = 0;
	idx_t vacuums = 0;
	bool fail_vacuum = false;
	bool read_only_in_create = true;
	DUCKDB_V2_ERROR table_name_in_append = DUCKDB_V2_ERROR_NONE;
};

// The state of one index: rows are appended unsorted, and the vacuum callback sorts them.
struct SortedIndex {
	SortedRecord *record;
	std::vector<SortedRow> rows;
	bool sorted = true;
	idx_t vacuums = 0;
};

SortedRecord &RecordOf(duckdb_v2_index_info_handle info) {
	void *data = nullptr;
	duckdb_v2_index_info_get_user_data(info, &data, nullptr);
	return *static_cast<SortedRecord *>(data);
}

SortedIndex &IndexOf(duckdb_v2_index_info_handle info) {
	void *state = nullptr;
	duckdb_v2_index_info_get_state(info, &state, nullptr);
	return *static_cast<SortedIndex *>(state);
}

void Fail(duckdb_v2_error_info_handle *err, const char *text) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, text, strlen(text));
}

void SortedCreate(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	auto &record = RecordOf(info);
	record.creates++;
	duckdb_v2_index_info_is_read_only(info, &record.read_only_in_create, nullptr);
	auto index = new SortedIndex();
	index->record = &record;
	duckdb_v2_index_info_set_state(info, index, nullptr);
}

void SortedDestroy(duckdb_v2_index_info_handle info) {
	RecordOf(info).destroys++;
	void *state = nullptr;
	duckdb_v2_index_info_get_state(info, &state, nullptr);
	delete static_cast<SortedIndex *>(state);
}

std::vector<SortedRow> ReadRows(duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids) {
	idx_t count = 0;
	duckdb_v2_data_chunk_get_size(keys, &count, nullptr);
	duckdb_v2_vector_handle key = nullptr;
	duckdb_v2_data_chunk_get_vector(keys, 0, &key, nullptr);
	duckdb_v2_vector_view key_view {};
	duckdb_v2_vector_get_view(key, &key_view, nullptr);
	duckdb_v2_vector_view row_id_view {};
	duckdb_v2_vector_get_view(row_ids, &row_id_view, nullptr);
	std::vector<SortedRow> rows;
	for (idx_t i = 0; i < count; i++) {
		rows.emplace_back(static_cast<const int32_t *>(key_view.data)[SelAt(key_view.sel, i)],
		                  static_cast<const int64_t *>(row_id_view.data)[SelAt(row_id_view.sel, i)]);
	}
	return rows;
}

void SortedAppend(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                  duckdb_v2_error_info_handle *) {
	auto &index = IndexOf(info);
	// The table of an index is only known while it is visited.
	const char *name = nullptr;
	idx_t name_length = 0;
	duckdb_v2_error_info_handle name_err = nullptr;
	index.record->table_name_in_append = duckdb_v2_index_info_get_table_name(info, &name, &name_length, &name_err);
	duckdb_v2_error_info_destroy(&name_err);
	for (auto &row : ReadRows(keys, row_ids)) {
		index.rows.push_back(row);
		index.sorted = false;
	}
}

void SortedDelete(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                  duckdb_v2_error_info_handle *) {
	auto &index = IndexOf(info);
	for (auto &row : ReadRows(keys, row_ids)) {
		auto entry = std::find(index.rows.begin(), index.rows.end(), row);
		if (entry != index.rows.end()) {
			index.rows.erase(entry);
		}
	}
}

void SortedClear(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	IndexOf(info).rows.clear();
}

void SortedVacuum(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	if (record.fail_vacuum) {
		Fail(err, "the index cannot be vacuumed");
		return;
	}
	record.vacuums++;
	auto &index = IndexOf(info);
	std::sort(index.rows.begin(), index.rows.end());
	index.rows.shrink_to_fit();
	index.sorted = true;
	index.vacuums++;
}

void RegisterSortedIndexType(EnvFixture &fx, const char *name, SortedRecord &record, bool with_vacuum = true) {
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data {&record, nullptr, nullptr};
	REQUIRE(duckdb_v2_index_type_set_user_data(type, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_create_callback(type, SortedCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_destroy_callback(type, SortedDestroy, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_append_callback(type, SortedAppend, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_delete_callback(type, SortedDelete, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_clear_callback(type, SortedClear, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_vacuum) {
		REQUIRE(duckdb_v2_index_type_set_vacuum_callback(type, SortedVacuum, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_index_type_destroy(&type);
}

// What `PRAGMA visit_probe` visits, and what it saw. It is the user data of the pragma.
struct VisitProbe {
	std::string type_name = "sorted";
	std::string catalog;
	std::string schema;
	std::string index_name;
	//! Stop the visit after this many indexes, 0 for never
	idx_t stop_after = 0;
	//! Report an error at this visit, 0 for never
	idx_t fail_at = 0;
	//! One line per visited index: "catalog.schema.table.index rows=N sorted=B"
	std::vector<std::string> visits;
};

std::string BorrowedText(DUCKDB_V2_ERROR (*getter)(duckdb_v2_index_info_handle, const char **, idx_t *,
                                                   duckdb_v2_error_info_handle *),
                         duckdb_v2_index_info_handle info) {
	const char *text = nullptr;
	idx_t length = 0;
	if (getter(info, &text, &length, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	return std::string(text, length);
}

void VisitOne(duckdb_v2_index_info_handle info, void *user_data, bool *stop, duckdb_v2_error_info_handle *err) {
	auto &probe = *static_cast<VisitProbe *>(user_data);
	if (probe.fail_at != 0 && probe.visits.size() + 1 == probe.fail_at) {
		Fail(err, "the visit gives up");
		return;
	}
	auto &index = IndexOf(info);
	bool read_only = true;
	duckdb_v2_index_info_is_read_only(info, &read_only, nullptr);
	probe.visits.push_back(BorrowedText(duckdb_v2_index_info_get_catalog_name, info) + "." +
	                       BorrowedText(duckdb_v2_index_info_get_schema_name, info) + "." +
	                       BorrowedText(duckdb_v2_index_info_get_table_name, info) + "." +
	                       BorrowedText(duckdb_v2_index_info_get_index_name, info) +
	                       " rows=" + std::to_string(index.rows.size()) + " sorted=" + (index.sorted ? "1" : "0") +
	                       (read_only ? " read_only" : ""));
	if (probe.stop_after != 0 && probe.visits.size() == probe.stop_after) {
		*stop = true;
	}
}

void VisitProbeExec(duckdb_v2_function_bind_info_handle info, duckdb_v2_context_handle context,
                    duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_function_bind_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &probe = *static_cast<VisitProbe *>(user_data);
	probe.visits.clear();
	// A failing visit reports its error through the pragma's own error slot.
	duckdb_v2_context_visit_indexes(context, probe.type_name.data(), probe.type_name.size(), probe.catalog.data(),
	                                probe.catalog.size(), probe.schema.data(), probe.schema.size(),
	                                probe.index_name.data(), probe.index_name.size(), VisitOne, &probe, err);
}

void RegisterVisitProbe(EnvFixture &fx, VisitProbe &probe) {
	duckdb_v2_pragma_function_handle function = nullptr;
	REQUIRE(duckdb_v2_pragma_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "visit_probe";
	REQUIRE(duckdb_v2_pragma_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_pragma_function_set_exec_callback(function, VisitProbeExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data {&probe, nullptr, nullptr};
	REQUIRE(duckdb_v2_pragma_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_pragma_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_pragma_function_destroy(&function);
}

// Runs `PRAGMA visit_probe` and returns the visits, sorted.
std::vector<std::string> Visit(EnvFixture &fx, VisitProbe &probe) {
	REQUIRE(RunSql(fx.conn, "PRAGMA visit_probe") == DUCKDB_V2_ERROR_NONE);
	auto visits = probe.visits;
	std::sort(visits.begin(), visits.end());
	return visits;
}

// Runs a statement that must fail, returning its code and the text of its error.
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

TEST_CASE("V2 index type: the vacuum callback runs after CREATE INDEX and for VACUUM", "[capi_v2][index_type]") {
	SortedRecord record;
	VisitProbe probe;
	{
		EnvFixture fx;
		RegisterSortedIndexType(fx, "sorted", record);
		RegisterVisitProbe(fx, probe);
		ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (3), (1), (2), (NULL)");

		ExecSQL(fx.conn, "CREATE INDEX sorted_idx ON tbl USING sorted (i)");
		REQUIRE(record.creates == 1);
		REQUIRE(record.vacuums == 1);
		REQUIRE(record.read_only_in_create == false);
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=3 sorted=1"});

		// Appends leave the array unsorted until the next vacuum.
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (0)");
		ExecSQL(fx.conn, "DELETE FROM tbl WHERE i = 2");
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=3 sorted=0"});
		ExecSQL(fx.conn, "VACUUM tbl");
		REQUIRE(record.vacuums == 2);
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=3 sorted=1"});

		// VACUUM of another table leaves the index alone.
		ExecSQL(fx.conn, "CREATE TABLE other (i INTEGER)");
		ExecSQL(fx.conn, "VACUUM other");
		REQUIRE(record.vacuums == 2);

		// A failing vacuum fails the statement, and the index stays usable.
		record.fail_vacuum = true;
		std::string message;
		REQUIRE(FailingSql(fx.conn, "VACUUM tbl", message) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("cannot be vacuumed") != std::string::npos);
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (7)");
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=4 sorted=0"});
		// It fails CREATE INDEX too, which then creates nothing.
		REQUIRE(FailingSql(fx.conn, "CREATE INDEX failed_idx ON tbl USING sorted (i)", message) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(record.creates == 2);
		REQUIRE(record.destroys == 1);
		REQUIRE(Visit(fx, probe).size() == 1);
		record.fail_vacuum = false;

		// The table of an index is only known while it is visited.
		REQUIRE(record.table_name_in_append == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	REQUIRE(record.destroys == 2);
}

TEST_CASE("V2 index type: an index type without a vacuum callback", "[capi_v2][index_type]") {
	SortedRecord record;
	VisitProbe probe;
	EnvFixture fx;
	RegisterSortedIndexType(fx, "sorted", record, false);
	RegisterVisitProbe(fx, probe);
	ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
	ExecSQL(fx.conn, "INSERT INTO tbl VALUES (2), (1)");
	ExecSQL(fx.conn, "CREATE INDEX sorted_idx ON tbl USING sorted (i)");
	ExecSQL(fx.conn, "VACUUM tbl");
	REQUIRE(record.vacuums == 0);
	REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=2 sorted=0"});
}

TEST_CASE("V2 index type: visiting the indexes of an index type", "[capi_v2][index_type]") {
	SortedRecord record;
	SortedRecord other_record;
	VisitProbe probe;
	EnvFixture fx;
	RegisterSortedIndexType(fx, "sorted", record);
	RegisterSortedIndexType(fx, "other_sorted", other_record);
	RegisterVisitProbe(fx, probe);

	ExecSQL(fx.conn, "CREATE TABLE t1 (i INTEGER)");
	ExecSQL(fx.conn, "INSERT INTO t1 VALUES (1), (2)");
	ExecSQL(fx.conn, "CREATE INDEX a_idx ON t1 USING sorted (i)");
	ExecSQL(fx.conn, "CREATE INDEX b_idx ON t1 USING sorted ((i + 1))");
	ExecSQL(fx.conn, "CREATE INDEX art_idx ON t1 (i)");
	ExecSQL(fx.conn, "CREATE INDEX o_idx ON t1 USING other_sorted (i)");
	ExecSQL(fx.conn, "CREATE SCHEMA s2");
	ExecSQL(fx.conn, "CREATE TABLE s2.t2 (i INTEGER)");
	ExecSQL(fx.conn, "INSERT INTO s2.t2 VALUES (5)");
	ExecSQL(fx.conn, "CREATE INDEX c_idx ON s2.t2 USING sorted (i)");
	ExecSQL(fx.conn, "CREATE TEMPORARY TABLE tmp (i INTEGER)");
	ExecSQL(fx.conn, "CREATE INDEX tmp_idx ON tmp USING sorted (i)");
	ExecSQL(fx.conn, "ATTACH ':memory:' AS second");
	ExecSQL(fx.conn, "CREATE TABLE second.t3 (i INTEGER)");
	ExecSQL(fx.conn, "CREATE INDEX d_idx ON second.t3 USING sorted (i)");

	const std::vector<std::string> all {"memory.main.t1.a_idx rows=2 sorted=1", "memory.main.t1.b_idx rows=2 sorted=1",
	                                    "memory.s2.t2.c_idx rows=1 sorted=1", "second.main.t3.d_idx rows=0 sorted=1",
	                                    "temp.main.tmp.tmp_idx rows=0 sorted=1"};

	SECTION("all indexes of the type, in every database") {
		REQUIRE(Visit(fx, probe) == all);
		// The type name matches case-insensitively.
		probe.type_name = "SORTED";
		REQUIRE(Visit(fx, probe) == all);
		probe.type_name = "other_sorted";
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.t1.o_idx rows=2 sorted=1"});
	}
	SECTION("by name, schema and catalog") {
		probe.index_name = "B_IDX";
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.t1.b_idx rows=2 sorted=1"});
		probe.index_name.clear();
		probe.schema = "s2";
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.s2.t2.c_idx rows=1 sorted=1"});
		probe.schema = "main";
		probe.catalog = "second";
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"second.main.t3.d_idx rows=0 sorted=1"});
		probe.catalog = "memory";
		REQUIRE(Visit(fx, probe).size() == 2);
	}
	SECTION("a filter that matches nothing visits nothing") {
		probe.index_name = "no_such_idx";
		REQUIRE(Visit(fx, probe).empty());
		probe.index_name = "art_idx";
		REQUIRE(Visit(fx, probe).empty());
		probe.index_name.clear();
		probe.catalog = "no_such_db";
		REQUIRE(Visit(fx, probe).empty());
		probe.catalog.clear();
		probe.type_name = "no_such_type";
		REQUIRE(Visit(fx, probe).empty());
	}
	SECTION("the callback stops the visit") {
		probe.stop_after = 2;
		REQUIRE(Visit(fx, probe).size() == 2);
		probe.stop_after = 1;
		REQUIRE(Visit(fx, probe).size() == 1);
	}
	SECTION("an error of the callback fails the visit") {
		probe.fail_at = 2;
		std::string message;
		REQUIRE(FailingSql(fx.conn, "PRAGMA visit_probe", message) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("the visit gives up") != std::string::npos);
		REQUIRE(probe.visits.size() == 1);
	}
	SECTION("an index type of another API cannot be visited") {
		probe.type_name = "ART";
		std::string message;
		REQUIRE(FailingSql(fx.conn, "PRAGMA visit_probe", message) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(message.find("not registered through the C API") != std::string::npos);
	}
	SECTION("the visit follows the transaction") {
		ExecSQL(fx.conn, "BEGIN");
		ExecSQL(fx.conn, "DROP INDEX a_idx");
		ExecSQL(fx.conn, "CREATE INDEX e_idx ON t1 USING sorted (i)");
		probe.catalog = "memory";
		probe.schema = "main";
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.t1.b_idx rows=2 sorted=1",
		                                                      "memory.main.t1.e_idx rows=2 sorted=1"});
		ExecSQL(fx.conn, "ROLLBACK");
		REQUIRE(Visit(fx, probe) == std::vector<std::string> {"memory.main.t1.a_idx rows=2 sorted=1",
		                                                      "memory.main.t1.b_idx rows=2 sorted=1"});
	}
	SECTION("a dropped table's indexes are gone") {
		ExecSQL(fx.conn, "DROP TABLE s2.t2");
		probe.schema = "s2";
		REQUIRE(Visit(fx, probe).empty());
	}
}

TEST_CASE("V2 index type: visit and vacuum argument checks", "[capi_v2][index_type]") {
	EnvFixture fx;
	REQUIRE(duckdb_v2_index_type_set_vacuum_callback(nullptr, SortedVacuum, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	// A vacuum callback needs a create callback, like the other callbacks.
	const char *name = "vacuum_only";
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_vacuum_callback(type, SortedVacuum, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_type_destroy(&type);

	REQUIRE(duckdb_v2_context_visit_indexes(nullptr, "sorted", 6, nullptr, 0, nullptr, 0, nullptr, 0, VisitOne, nullptr,
	                                        nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_info_get_table_name(nullptr, nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_info_get_schema_name(nullptr, nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_info_get_catalog_name(nullptr, nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_info_is_read_only(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// An empty type name and a missing callback are refused by the visit.
	VisitProbe probe;
	RegisterVisitProbe(fx, probe);
	std::string message;
	probe.type_name.clear();
	REQUIRE(FailingSql(fx.conn, "PRAGMA visit_probe", message) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(message.find("cannot be empty") != std::string::npos);
}

} // namespace index_maintenance

} // namespace test_capi_v2
