#include "test_capi_v2.hpp"

#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 index type tests: storing indexes in a database file. The index type is
// an array of (key, row id) pairs over an INTEGER key; its serialize callback
// writes the pairs, and its create callback restores them from the stored
// stream. A pragma visits the indexes to show what they hold.
//
// Callbacks avoid Catch assertions: they record what they see, and the test
// checks the record afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace index_persistence {

using StoredRow = std::pair<int32_t, int64_t>;

// What the callbacks of the stored index type saw. It is the user data of the index type.
struct StoredRecord {
	idx_t creates = 0;
	idx_t restores = 0;
	idx_t destroys = 0;
	idx_t serializes = 0;
	bool fail_restore = false;
	bool fail_serialize = false;
	bool read_only_in_create = false;
	//! What duckdb_v2_index_info_is_stored reported in the last create callback
	bool stored_in_create = false;
	//! The code of duckdb_v2_index_info_get_reader outside of the create callback
	DUCKDB_V2_ERROR reader_in_append = DUCKDB_V2_ERROR_NONE;
	//! The codes of duckdb_v2_index_info_get_context in and outside of the create callback
	DUCKDB_V2_ERROR context_in_create = DUCKDB_V2_ERROR_INPUT_INVALID;
	DUCKDB_V2_ERROR context_in_append = DUCKDB_V2_ERROR_NONE;
	//! Whether the create callback leaves the storage of an index a C++ index type stored unread
	bool ignore_legacy = false;
	//! What the create callback saw of the storage of an index a C++ index type stored
	idx_t legacy_restores = 0;
	idx_t legacy_allocator_count = 0;
	uint64_t legacy_root = 0;
	idx_t legacy_root_segment_size = 0;
	bool legacy_reader_is_null = false;
	DUCKDB_V2_ERROR legacy_out_of_range = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR legacy_bad_pointer = DUCKDB_V2_ERROR_NONE;
	//! The code of duckdb_v2_index_info_get_legacy_storage outside of the create callback
	DUCKDB_V2_ERROR legacy_in_append = DUCKDB_V2_ERROR_NONE;
};

struct StoredIndex {
	std::vector<StoredRow> rows;
	bool restored = false;
};

StoredRecord &RecordOf(duckdb_v2_index_info_handle info) {
	void *data = nullptr;
	duckdb_v2_index_info_get_user_data(info, &data, nullptr);
	return *static_cast<StoredRecord *>(data);
}

StoredIndex &IndexOf(duckdb_v2_index_info_handle info) {
	void *state = nullptr;
	duckdb_v2_index_info_get_state(info, &state, nullptr);
	return *static_cast<StoredIndex *>(state);
}

void Fail(duckdb_v2_error_info_handle *err, const char *text) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, text, strlen(text));
}

// The allocator of an ART that holds nodes of a type, the highest byte of a pointer to them.
idx_t ArtAllocatorOf(uint64_t pointer) {
	switch ((pointer >> 56) & 0x7F) {
	case 1: // prefix
		return 0;
	case 2: // leaf
		return 1;
	case 3: // node 4
		return 2;
	case 4: // node 16
		return 3;
	case 5: // node 48
		return 4;
	case 6: // node 256
		return 5;
	case 8: // node 7 leaf
		return 6;
	case 9: // node 15 leaf
		return 7;
	case 10: // node 256 leaf
		return 8;
	default:
		return idx_t(-1);
	}
}

// Records what the storage of an index a C++ index type stored holds. The stored index here is an ART, which this
// index type cannot read: it checks the access to the storage and restores the index empty.
void ReadLegacyStorage(StoredRecord &record, duckdb_v2_index_legacy_storage_handle storage) {
	record.legacy_restores++;
	duckdb_v2_index_legacy_storage_get_allocator_count(storage, &record.legacy_allocator_count, nullptr);
	duckdb_v2_index_legacy_storage_get_root(storage, &record.legacy_root, nullptr);
	const void *data = nullptr;
	idx_t size = 0;
	if (duckdb_v2_index_legacy_storage_get_segment(storage, ArtAllocatorOf(record.legacy_root), record.legacy_root,
	                                               &data, &size, nullptr) == DUCKDB_V2_ERROR_NONE &&
	    data) {
		record.legacy_root_segment_size = size;
	}
	duckdb_v2_error_info_handle err = nullptr;
	record.legacy_out_of_range = duckdb_v2_index_legacy_storage_get_segment(storage, record.legacy_allocator_count,
	                                                                        record.legacy_root, &data, &size, &err);
	duckdb_v2_error_info_destroy(&err);
	// A buffer the allocator does not have
	record.legacy_bad_pointer =
	    duckdb_v2_index_legacy_storage_get_segment(storage, 0, 0x00000000FFFFFFF0ULL, &data, &size, &err);
	duckdb_v2_error_info_destroy(&err);
}

// Reads exactly `size` bytes, returning false when the stream ends before.
bool ReadExact(duckdb_v2_index_reader_handle reader, void *buffer, idx_t size) {
	idx_t bytes_read = 0;
	if (duckdb_v2_index_reader_read(reader, buffer, size, &bytes_read, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return false;
	}
	return bytes_read == size;
}

void StoredCreate(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	record.creates++;
	duckdb_v2_index_info_is_read_only(info, &record.read_only_in_create, nullptr);
	duckdb_v2_index_info_is_stored(info, &record.stored_in_create, nullptr);
	duckdb_v2_context_handle context = nullptr;
	record.context_in_create = duckdb_v2_index_info_get_context(info, &context, nullptr);
	if (record.context_in_create == DUCKDB_V2_ERROR_NONE && !context) {
		record.context_in_create = DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	duckdb_v2_index_legacy_storage_handle legacy = nullptr;
	if (!record.ignore_legacy && duckdb_v2_index_info_get_legacy_storage(info, &legacy, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_index_reader_handle reader = nullptr;
	if (duckdb_v2_index_info_get_reader(info, &reader, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto index = new StoredIndex();
	duckdb_v2_index_info_set_state(info, index, nullptr);
	if (legacy) {
		record.legacy_reader_is_null = reader == nullptr;
		index->restored = true;
		ReadLegacyStorage(record, legacy);
		return;
	}
	if (!reader) {
		return;
	}
	record.restores++;
	index->restored = true;
	if (record.fail_restore) {
		Fail(err, "the stored index cannot be restored");
		return;
	}
	uint64_t count = 0;
	if (!ReadExact(reader, &count, sizeof(count))) {
		Fail(err, "the stored index has no row count");
		return;
	}
	index->rows.resize(count);
	for (auto &row : index->rows) {
		if (!ReadExact(reader, &row.first, sizeof(row.first)) || !ReadExact(reader, &row.second, sizeof(row.second))) {
			Fail(err, "the stored index ends early");
			return;
		}
	}
	// The stream ends after the rows: a read past it reads nothing.
	char extra = 0;
	idx_t bytes_read = 1;
	if (duckdb_v2_index_reader_read(reader, &extra, 1, &bytes_read, nullptr) != DUCKDB_V2_ERROR_NONE ||
	    bytes_read != 0) {
		Fail(err, "the stored index has bytes after its rows");
	}
}

void StoredDestroy(duckdb_v2_index_info_handle info) {
	RecordOf(info).destroys++;
	void *state = nullptr;
	duckdb_v2_index_info_get_state(info, &state, nullptr);
	delete static_cast<StoredIndex *>(state);
}

std::vector<StoredRow> ReadRows(duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids) {
	idx_t count = 0;
	duckdb_v2_data_chunk_get_size(keys, &count, nullptr);
	duckdb_v2_vector_handle key = nullptr;
	duckdb_v2_data_chunk_get_vector(keys, 0, &key, nullptr);
	duckdb_v2_vector_view key_view {};
	duckdb_v2_vector_get_view(key, &key_view, nullptr);
	duckdb_v2_vector_view row_id_view {};
	duckdb_v2_vector_get_view(row_ids, &row_id_view, nullptr);
	std::vector<StoredRow> rows;
	for (idx_t i = 0; i < count; i++) {
		rows.emplace_back(static_cast<const int32_t *>(key_view.data)[SelAt(key_view.sel, i)],
		                  static_cast<const int64_t *>(row_id_view.data)[SelAt(row_id_view.sel, i)]);
	}
	return rows;
}

void StoredAppend(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                  duckdb_v2_error_info_handle *) {
	// The stream of a stored index is only readable in the create callback.
	duckdb_v2_index_reader_handle reader = nullptr;
	duckdb_v2_error_info_handle reader_err = nullptr;
	RecordOf(info).reader_in_append = duckdb_v2_index_info_get_reader(info, &reader, &reader_err);
	duckdb_v2_error_info_destroy(&reader_err);
	duckdb_v2_context_handle context = nullptr;
	duckdb_v2_error_info_handle context_err = nullptr;
	RecordOf(info).context_in_append = duckdb_v2_index_info_get_context(info, &context, &context_err);
	duckdb_v2_error_info_destroy(&context_err);
	duckdb_v2_index_legacy_storage_handle legacy = nullptr;
	duckdb_v2_error_info_handle legacy_err = nullptr;
	RecordOf(info).legacy_in_append = duckdb_v2_index_info_get_legacy_storage(info, &legacy, &legacy_err);
	duckdb_v2_error_info_destroy(&legacy_err);
	auto &index = IndexOf(info);
	for (auto &row : ReadRows(keys, row_ids)) {
		index.rows.push_back(row);
	}
}

void StoredDelete(duckdb_v2_index_info_handle info, duckdb_v2_data_chunk_handle keys, duckdb_v2_vector_handle row_ids,
                  duckdb_v2_error_info_handle *) {
	auto &index = IndexOf(info);
	for (auto &row : ReadRows(keys, row_ids)) {
		auto entry = std::find(index.rows.begin(), index.rows.end(), row);
		if (entry != index.rows.end()) {
			index.rows.erase(entry);
		}
	}
}

void StoredClear(duckdb_v2_index_info_handle info, duckdb_v2_error_info_handle *) {
	IndexOf(info).rows.clear();
}

void StoredSerialize(duckdb_v2_index_info_handle info, duckdb_v2_index_writer_handle writer,
                     duckdb_v2_error_info_handle *err) {
	auto &record = RecordOf(info);
	if (record.fail_serialize) {
		Fail(err, "the index cannot be written");
		return;
	}
	record.serializes++;
	auto &index = IndexOf(info);
	uint64_t count = index.rows.size();
	if (duckdb_v2_index_writer_write(writer, &count, sizeof(count), err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	// One row at a time, so that a large index crosses many segments of the stream piece by piece.
	for (auto &row : index.rows) {
		if (duckdb_v2_index_writer_write(writer, &row.first, sizeof(row.first), err) != DUCKDB_V2_ERROR_NONE ||
		    duckdb_v2_index_writer_write(writer, &row.second, sizeof(row.second), err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	// An empty write is fine.
	duckdb_v2_index_writer_write(writer, nullptr, 0, err);
}

void RegisterStoredIndexType(duckdb_v2_factory_handle factory, duckdb_v2_instance_handle instance, StoredRecord &record,
                             bool with_serialize = true) {
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *name = "stored";
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data {&record, nullptr, nullptr};
	REQUIRE(duckdb_v2_index_type_set_user_data(type, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_create_callback(type, StoredCreate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_destroy_callback(type, StoredDestroy, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_append_callback(type, StoredAppend, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_delete_callback(type, StoredDelete, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_clear_callback(type, StoredClear, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_serialize) {
		REQUIRE(duckdb_v2_index_type_set_serialize_callback(type, StoredSerialize, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_instance_register_index_type(instance, type, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_index_type_destroy(&type);
}

// What `PRAGMA stored_probe` saw: one line per index, "catalog.index rows=N sum=S restored=B [read_only]".
struct StoredProbe {
	std::vector<std::string> visits;
};

void ProbeOne(duckdb_v2_index_info_handle info, void *user_data, bool *, duckdb_v2_error_info_handle *) {
	auto &probe = *static_cast<StoredProbe *>(user_data);
	auto &index = IndexOf(info);
	int64_t sum = 0;
	for (auto &row : index.rows) {
		sum += row.first;
	}
	const char *catalog = nullptr;
	idx_t catalog_length = 0;
	duckdb_v2_index_info_get_catalog_name(info, &catalog, &catalog_length, nullptr);
	const char *name = nullptr;
	idx_t name_length = 0;
	duckdb_v2_index_info_get_index_name(info, &name, &name_length, nullptr);
	bool read_only = false;
	duckdb_v2_index_info_is_read_only(info, &read_only, nullptr);
	probe.visits.push_back(std::string(catalog, catalog_length) + "." + std::string(name, name_length) +
	                       " rows=" + std::to_string(index.rows.size()) + " sum=" + std::to_string(sum) +
	                       " restored=" + (index.restored ? "1" : "0") + (read_only ? " read_only" : ""));
}

void ProbeExec(duckdb_v2_function_bind_info_handle info, duckdb_v2_context_handle context,
               duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_function_bind_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &probe = *static_cast<StoredProbe *>(user_data);
	probe.visits.clear();
	duckdb_v2_context_visit_indexes(context, "stored", 6, nullptr, 0, nullptr, 0, nullptr, 0, ProbeOne, &probe, err);
}

// Runs a statement that must fail, returning its code and the text of its error.
DUCKDB_V2_ERROR FailingSql(duckdb_v2_connection_handle conn, std::string_view sql, std::string &message) {
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql, &result, &err);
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

// A database file opened as the default database, optionally with the index type registered.
struct FileFixture {
	duckdb_v2_environment_handle env = nullptr;
	duckdb_v2_instance_handle instance = nullptr;
	duckdb_v2_connection_handle conn = nullptr;
	duckdb_v2_factory_handle factory = nullptr;
	StoredProbe probe;

	FileFixture(const std::string &path, StoredRecord *record, bool with_serialize = true) {
		duckdb_v2_environment_create(&env, nullptr);
		REQUIRE(OpenInstance(env, path, &instance, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_connection_create(instance, &conn, nullptr);
		duckdb_v2_connection_get_factory(conn, &factory, nullptr);
		if (record) {
			RegisterStoredIndexType(factory, instance, *record, with_serialize);
		}
		duckdb_v2_pragma_function_handle function = nullptr;
		REQUIRE(duckdb_v2_pragma_function_create(factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
		std::string_view name = "stored_probe";
		REQUIRE(duckdb_v2_pragma_function_set_name(function, name.data(), name.size(), nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_pragma_function_set_exec_callback(function, ProbeExec, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_opaque user_data {&probe, nullptr, nullptr};
		REQUIRE(duckdb_v2_pragma_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_connection_register_pragma_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_pragma_function_destroy(&function);
	}
	~FileFixture() {
		duckdb_v2_connection_destroy(&conn);
		duckdb_v2_instance_destroy(&instance);
		duckdb_v2_environment_destroy(&env);
	}

	std::vector<std::string> Probe() {
		REQUIRE(RunSql(conn, "PRAGMA stored_probe") == DUCKDB_V2_ERROR_NONE);
		auto visits = probe.visits;
		std::sort(visits.begin(), visits.end());
		return visits;
	}

	// Leaves the changes in the write-ahead log when the database closes.
	void KeepWal() {
		ExecSQL(conn, "SET checkpoint_threshold = '10GB'");
		ExecSQL(conn, "PRAGMA disable_checkpoint_on_shutdown");
	}
};

std::string FreshPath(const char *name) {
	auto path = duckdb::TestCreatePath(name);
	duckdb::DeleteDatabase(path);
	return path;
}

TEST_CASE("V2 index type: an index type without a serialize callback cannot be stored", "[capi_v2][index_type]") {
	StoredRecord record;
	auto path = FreshPath("v2_index_unstored.db");
	FileFixture fx(path, &record, false);
	ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
	std::string message;
	REQUIRE(FailingSql(fx.conn, "CREATE INDEX idx ON tbl USING stored (i)", message) ==
	        DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED);
	REQUIRE(message.find("cannot be stored") != std::string::npos);
	REQUIRE(record.creates == 0);
	// A temporary table of a file-backed database is not stored.
	ExecSQL(fx.conn, "CREATE TEMPORARY TABLE tmp (i INTEGER)");
	ExecSQL(fx.conn, "CREATE INDEX tmp_idx ON tmp USING stored (i)");
	REQUIRE(record.creates == 1);
	REQUIRE(record.stored_in_create == false);
}

TEST_CASE("V2 index type: an index is stored at a checkpoint and restored after a restart", "[capi_v2][index_type]") {
	auto path = FreshPath("v2_index_checkpoint.db");
	StoredRecord record;
	{
		FileFixture fx(path, &record);
		ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
		// Enough rows for the stream to span several blocks.
		ExecSQL(fx.conn, "INSERT INTO tbl SELECT i::INTEGER FROM range(100000) t(i)");
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (NULL)");
		ExecSQL(fx.conn, "CREATE INDEX idx ON tbl USING stored (i)");
		ExecSQL(fx.conn, "CREATE INDEX expr_idx ON tbl USING stored ((i + 1000000))");
		ExecSQL(fx.conn, "CREATE TABLE empty_tbl (i INTEGER)");
		ExecSQL(fx.conn, "CREATE INDEX empty_idx ON empty_tbl USING stored (i)");
		REQUIRE(record.restores == 0);
		// The CREATE INDEX statements wrote the indexes to the write-ahead log.
		REQUIRE(record.serializes == 3);
		ExecSQL(fx.conn, "CHECKPOINT");
		// They did not change since: the checkpoint stores what was written.
		REQUIRE(record.serializes == 3);
		ExecSQL(fx.conn, "DELETE FROM tbl WHERE i >= 50000");
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(record.serializes == 5);
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(record.serializes == 5);
		REQUIRE(fx.Probe() ==
		        std::vector<std::string> {"v2_index_checkpoint.empty_idx rows=0 sum=0 restored=0",
		                                  "v2_index_checkpoint.expr_idx rows=50000 sum=51249975000 restored=0",
		                                  "v2_index_checkpoint.idx rows=50000 sum=1249975000 restored=0"});
		REQUIRE(record.reader_in_append == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(record.context_in_create == DUCKDB_V2_ERROR_NONE);
		REQUIRE(record.stored_in_create == true);
		REQUIRE(record.context_in_append == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	REQUIRE(record.destroys == 3);

	StoredRecord reopened;
	{
		FileFixture fx(path, &reopened);
		// The indexes are restored when they are first needed.
		REQUIRE(reopened.creates == 0);
		REQUIRE(fx.Probe() ==
		        std::vector<std::string> {"v2_index_checkpoint.empty_idx rows=0 sum=0 restored=1",
		                                  "v2_index_checkpoint.expr_idx rows=50000 sum=51249975000 restored=1",
		                                  "v2_index_checkpoint.idx rows=50000 sum=1249975000 restored=1"});
		REQUIRE(reopened.restores == 3);
		REQUIRE(reopened.context_in_create == DUCKDB_V2_ERROR_NONE);
		REQUIRE(reopened.read_only_in_create == false);
		// A restored index is maintained, and written again only after it changed.
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(reopened.serializes == 0);
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (7)");
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(reopened.serializes == 2);
	}
	StoredRecord again;
	{
		FileFixture fx(path, &again);
		REQUIRE(fx.Probe() ==
		        std::vector<std::string> {"v2_index_checkpoint.empty_idx rows=0 sum=0 restored=1",
		                                  "v2_index_checkpoint.expr_idx rows=50001 sum=51250975007 restored=1",
		                                  "v2_index_checkpoint.idx rows=50001 sum=1249975007 restored=1"});
		ExecSQL(fx.conn, "DROP INDEX idx");
		ExecSQL(fx.conn, "CHECKPOINT");
	}
	StoredRecord dropped;
	{
		FileFixture fx(path, &dropped);
		REQUIRE(fx.Probe().size() == 2);
		REQUIRE(dropped.restores == 2);
	}
}

TEST_CASE("V2 index type: changes after a CREATE INDEX are replayed from the write-ahead log",
          "[capi_v2][index_type]") {
	auto path = FreshPath("v2_index_wal.db");
	StoredRecord record;
	{
		FileFixture fx(path, &record);
		fx.KeepWal();
		ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (1), (2), (3)");
		ExecSQL(fx.conn, "CREATE INDEX idx ON tbl USING stored (i)");
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (10), (20)");
		ExecSQL(fx.conn, "DELETE FROM tbl WHERE i = 2");
		ExecSQL(fx.conn, "UPDATE tbl SET i = 30 WHERE i = 3");
		REQUIRE(record.serializes == 1);
	}
	SECTION("replayed into a writable database") {
		StoredRecord reopened;
		{
			FileFixture fx(path, &reopened);
			fx.KeepWal();
			REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_wal.idx rows=4 sum=61 restored=1"});
			// The replayed changes arrived as appends and deletes, after the restore.
			REQUIRE(reopened.restores == 1);
			ExecSQL(fx.conn, "INSERT INTO tbl VALUES (100)");
		}
		StoredRecord again;
		FileFixture fx(path, &again);
		REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_wal.idx rows=5 sum=161 restored=1"});
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(again.serializes == 1);
	}
	SECTION("replayed into a read-only database") {
		// The write-ahead log is replayed into memory: the stream of the index lives in temporary blocks.
		StoredRecord visited;
		FileFixture fx(std::string(), &visited);
		ExecSQL(fx.conn, "ATTACH '" + path + "' AS ro (READ_ONLY)");
		REQUIRE(fx.Probe() == std::vector<std::string> {"ro.idx rows=4 sum=61 restored=1 read_only"});
		REQUIRE(visited.read_only_in_create == true);
		std::string message;
		REQUIRE(FailingSql(fx.conn, "INSERT INTO ro.tbl VALUES (5)", message) != DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 index type: a stored index without its index type", "[capi_v2][index_type]") {
	auto path = FreshPath("v2_index_unregistered.db");
	StoredRecord record;
	{
		FileFixture fx(path, &record);
		ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (1), (2)");
		ExecSQL(fx.conn, "CREATE INDEX idx ON tbl USING stored (i)");
	}
	{
		FileFixture fx(path, nullptr);
		// The table can be read, but not changed.
		ExecSQL(fx.conn, "SELECT * FROM tbl");
		std::string message;
		REQUIRE(FailingSql(fx.conn, "INSERT INTO tbl VALUES (3)", message) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(message.find("unknown index type") != std::string::npos);
		// Registering the type later binds the index when it is needed.
		StoredRecord late;
		RegisterStoredIndexType(fx.factory, fx.instance, late);
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (3)");
		REQUIRE(late.restores == 1);
		REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_unregistered.idx rows=3 sum=6 restored=1"});
	}
	{
		FileFixture fx(path, nullptr);
		ExecSQL(fx.conn, "DROP INDEX idx");
	}
	StoredRecord dropped;
	{
		FileFixture fx(path, &dropped);
		REQUIRE(fx.Probe().empty());
		REQUIRE(dropped.creates == 0);
	}
}

TEST_CASE("V2 index type: a failing restore or serialize callback", "[capi_v2][index_type]") {
	auto path = FreshPath("v2_index_failing.db");
	{
		StoredRecord record;
		FileFixture fx(path, &record);
		ExecSQL(fx.conn, "CREATE TABLE tbl (i INTEGER)");
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (1), (2)");
		ExecSQL(fx.conn, "CREATE INDEX idx ON tbl USING stored (i)");
		ExecSQL(fx.conn, "CHECKPOINT");

		// A failing serialize callback fails the checkpoint.
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (3)");
		record.fail_serialize = true;
		std::string message;
		REQUIRE(FailingSql(fx.conn, "CHECKPOINT", message) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(message.find("the index cannot be written") != std::string::npos);
		record.fail_serialize = false;
	}
	{
		StoredRecord record;
		record.fail_restore = true;
		FileFixture fx(path, &record);
		// The statement that needs the index fails with the error of the restore.
		std::string message;
		REQUIRE(FailingSql(fx.conn, "PRAGMA stored_probe", message) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(message.find("cannot be restored") != std::string::npos);
		// The state it set before failing was destroyed.
		REQUIRE(record.destroys == 1);
		// The index stays stored: a later attempt restores it.
		record.fail_restore = false;
		auto visits = fx.Probe();
		REQUIRE(visits.size() == 1);
		REQUIRE(visits[0].find("v2_index_failing.idx rows=") == 0);
	}
}

// Stores an index as an index type of DuckDB's C++ API does, in several allocators: an ART registered under the name
// of the index type. With `keep_wal`, the index is only in the write-ahead log.
void WriteLegacyIndex(const std::string &path, bool keep_wal) {
	auto config = duckdb::GetTestConfig();
	if (keep_wal) {
		config->options.checkpoint_wal_size = idx_t(-1);
		config->SetOption(duckdb::CheckpointOnShutdownSetting::SettingIndex, duckdb::Value::BOOLEAN(false));
	}
	duckdb::DuckDB db(path, config.get());
	auto index_type = duckdb::ART::GetARTIndexType();
	index_type.name = "stored";
	duckdb::DBConfig::GetConfig(*db.instance).GetIndexTypes().RegisterIndexType(index_type);
	duckdb::Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl AS SELECT i::INTEGER AS i FROM range(300000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx ON tbl USING stored (i)"));
	if (!keep_wal) {
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));
	}
}

void RequireLegacyRead(const StoredRecord &record) {
	REQUIRE(record.legacy_restores == 1);
	REQUIRE(record.restores == 0);
	REQUIRE(record.legacy_reader_is_null);
	REQUIRE(record.legacy_allocator_count > 1);
	REQUIRE(record.legacy_root != 0);
	REQUIRE(record.legacy_root_segment_size > 0);
	REQUIRE(record.legacy_out_of_range == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(record.legacy_bad_pointer == DUCKDB_V2_ERROR_IO_GENERAL);
}

// The number of blocks of the default database in use, as a scalar subquery.
constexpr const char *USED_BLOCKS =
    "(SELECT total_blocks - free_blocks FROM pragma_database_size() WHERE database_name = current_database())";

// The number of rows a query returns.
idx_t CountRows(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto rows = DrainRowCount(result);
	duckdb_v2_result_destroy(&result);
	return rows;
}

TEST_CASE("V2 index type: an index a C++ index type stored is restored from its storage", "[capi_v2][index_type]") {
	auto path = FreshPath("v2_index_legacy.db");
	WriteLegacyIndex(path, false);
	{
		// A read-only database keeps the index in its old layout.
		StoredRecord record;
		FileFixture fx(std::string(), &record);
		ExecSQL(fx.conn, "ATTACH '" + path + "' AS ro (READ_ONLY)");
		REQUIRE(fx.Probe() == std::vector<std::string> {"ro.idx rows=0 sum=0 restored=1 read_only"});
		RequireLegacyRead(record);
		REQUIRE(CountRows(fx.conn, "SELECT * FROM ro.tbl WHERE i = 7") == 1);
		ExecSQL(fx.conn, "DETACH ro");
		REQUIRE(record.destroys == 1);
	}
	{
		StoredRecord record;
		FileFixture fx(path, &record);
		REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_legacy.idx rows=0 sum=0 restored=1"});
		RequireLegacyRead(record);
		REQUIRE(record.legacy_in_append == DUCKDB_V2_ERROR_NONE);
		ExecSQL(fx.conn, "INSERT INTO tbl VALUES (-5)");
		REQUIRE(record.legacy_in_append == DUCKDB_V2_ERROR_INPUT_INVALID);
		ExecSQL(fx.conn, std::string("CREATE TEMPORARY TABLE before_checkpoint AS SELECT ") + USED_BLOCKS + " AS used");
		// The restored index is written anew, and the blocks of its old layout are freed.
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(record.serializes == 1);
		REQUIRE(CountRows(fx.conn, std::string("SELECT * FROM before_checkpoint WHERE used > ") + USED_BLOCKS) == 1);
	}
	{
		StoredRecord record;
		FileFixture fx(path, &record);
		REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_legacy.idx rows=1 sum=-5 restored=1"});
		REQUIRE(record.restores == 1);
		REQUIRE(record.legacy_restores == 0);
	}
}

TEST_CASE("V2 index type: an index a C++ index type stored is replayed from the write-ahead log",
          "[capi_v2][index_type]") {
	SECTION("the index was created in the write-ahead log") {
		auto path = FreshPath("v2_index_legacy_wal.db");
		WriteLegacyIndex(path, true);
		StoredRecord record;
		FileFixture fx(path, &record);
		REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_legacy_wal.idx rows=0 sum=0 restored=1"});
		RequireLegacyRead(record);
	}
	SECTION("changes to a stored index are in the write-ahead log") {
		auto path = FreshPath("v2_index_legacy_changes.db");
		WriteLegacyIndex(path, false);
		{
			StoredRecord record;
			FileFixture fx(path, &record);
			fx.KeepWal();
			ExecSQL(fx.conn, "INSERT INTO tbl VALUES (-1), (-2)");
			RequireLegacyRead(record);
		}
		StoredRecord record;
		FileFixture fx(path, &record);
		// The old layout is restored again, and the changes of the write-ahead log reach it as appends.
		REQUIRE(fx.Probe() == std::vector<std::string> {"v2_index_legacy_changes.idx rows=2 sum=-3 restored=1"});
		RequireLegacyRead(record);
		ExecSQL(fx.conn, "CHECKPOINT");
		REQUIRE(record.serializes == 1);
	}
}

TEST_CASE("V2 index type: an index type that does not read what a C++ index type stored", "[capi_v2][index_type]") {
	auto path = FreshPath("v2_index_legacy_ignored.db");
	WriteLegacyIndex(path, false);
	StoredRecord record;
	record.ignore_legacy = true;
	FileFixture fx(path, &record);
	std::string message;
	REQUIRE(FailingSql(fx.conn, "PRAGMA stored_probe", message) == DUCKDB_V2_ERROR_IO_GENERAL);
	REQUIRE(message.find("Drop the index and create it again") != std::string::npos);
	// The state the create callback set was destroyed, and the index stays stored: it can be dropped.
	REQUIRE(record.creates == 1);
	REQUIRE(record.destroys == 1);
	ExecSQL(fx.conn, "DROP INDEX idx");
	REQUIRE(fx.Probe().empty());
	ExecSQL(fx.conn, "INSERT INTO tbl VALUES (1)");
}

TEST_CASE("V2 index type: persistence argument checks", "[capi_v2][index_type]") {
	EnvFixture fx;
	REQUIRE(duckdb_v2_index_type_set_serialize_callback(nullptr, StoredSerialize, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_reader_handle reader = nullptr;
	REQUIRE(duckdb_v2_index_info_get_reader(nullptr, &reader, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_index_writer_write(nullptr, "x", 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_context_handle context = nullptr;
	REQUIRE(duckdb_v2_index_info_get_context(nullptr, &context, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	bool stored = false;
	REQUIRE(duckdb_v2_index_info_is_stored(nullptr, &stored, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	idx_t bytes_read = 0;
	char buffer[4];
	REQUIRE(duckdb_v2_index_reader_read(nullptr, buffer, sizeof(buffer), &bytes_read, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_legacy_storage_handle legacy = nullptr;
	REQUIRE(duckdb_v2_index_info_get_legacy_storage(nullptr, &legacy, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	uint64_t root = 0;
	REQUIRE(duckdb_v2_index_legacy_storage_get_root(nullptr, &root, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	idx_t allocator_count = 0;
	REQUIRE(duckdb_v2_index_legacy_storage_get_allocator_count(nullptr, &allocator_count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	const void *segment = nullptr;
	idx_t segment_size = 0;
	REQUIRE(duckdb_v2_index_legacy_storage_get_segment(nullptr, 0, 0, &segment, &segment_size, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	// A serialize callback needs a create callback, like the other callbacks.
	duckdb_v2_index_type_handle type = nullptr;
	REQUIRE(duckdb_v2_index_type_create(fx.factory, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *name = "serialize_only";
	REQUIRE(duckdb_v2_index_type_set_name(type, name, strlen(name), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_index_type_set_serialize_callback(type, StoredSerialize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_index_type(fx.instance, type, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_index_type_destroy(&type);
}

} // namespace index_persistence

} // namespace test_capi_v2
