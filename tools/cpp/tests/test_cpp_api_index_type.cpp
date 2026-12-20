#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/config.hpp"

#include <algorithm>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: IndexType. An index type registered under a name is
// listed by duckdb_index_types(); it has no behaviour yet.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// The number of rows a query returns.
idx_t CountIndexTypeRows(Connection &conn, const std::string &sql) {
	idx_t count = 0;
	auto result = conn.Execute(sql);
	while (auto chunk = result.FetchChunk()) {
		count += chunk.GetRowCount();
	}
	return count;
}

} // namespace

TEST_CASE("Stable C++API: index type is registered and listed", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	{
		auto index_type = IndexType::Create(db.GetFactory());
		index_type.SetName("cpp_index");
		db.Register(index_type);
	}
	// The registered index type outlives the object it was built with.
	REQUIRE(CountIndexTypeRows(conn, "SELECT 1 FROM duckdb_index_types() "
	                                 "WHERE name = 'cpp_index' AND NOT internal AND extension_name IS NULL") == 1);

	// It has no behaviour yet.
	conn.Execute("CREATE TABLE tbl (i INTEGER)").Drain();
	REQUIRE_THROWS_MATCHES(conn.Execute("CREATE INDEX idx ON tbl USING cpp_index (i)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED));
}

TEST_CASE("Stable C++API: index type errors", "[cpp_api]") {
	auto db = Instance(":memory:");

	// No name.
	{
		auto index_type = IndexType::Create(db.GetFactory());
		REQUIRE_THROWS_MATCHES(db.Register(index_type), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// A built-in name.
	{
		auto index_type = IndexType::Create(db.GetFactory());
		index_type.SetName("ART");
		REQUIRE_THROWS_MATCHES(db.Register(index_type), Exception, HasErrorCode(DUCKDB_V2_ERROR_DATABASE_CATALOG));
	}
	// A name registered before.
	{
		auto index_type = IndexType::Create(db.GetFactory());
		index_type.SetName("cpp_taken");
		db.Register(index_type);
		REQUIRE_THROWS_MATCHES(db.Register(index_type), Exception, HasErrorCode(DUCKDB_V2_ERROR_DATABASE_CATALOG));
	}
	// Another database than the factory's.
	{
		auto other = Instance(":memory:");
		auto index_type = IndexType::Create(db.GetFactory());
		index_type.SetName("cpp_foreign");
		REQUIRE_THROWS_MATCHES(other.Register(index_type), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
}

// ---------------------------------------------------------------------------
// An index type with a class: a sorted array of (key, row id) pairs over an
// INTEGER key, which Vacuum sorts. A pragma visits its indexes, as an
// extension's info function would.
// ---------------------------------------------------------------------------

namespace {

// What the indexes of the sorted index type share. It is the user data of the index type.
struct SortedShared {
	idx_t creates = 0;
	idx_t destroys = 0;
	idx_t vacuums = 0;
	bool fail_vacuum = false;
	bool fail_create = false;
	std::string seen_options;
};

class SortedArrayIndex : public Index {
public:
	explicit SortedArrayIndex(IndexType::CreateInput &input) : shared(input.GetUserData<SortedShared>()) {
		if (shared.fail_create) {
			throw InvalidInputException("the sorted index refuses to be created");
		}
		if (input.GetKeyCount() != 1 || input.GetKeyType(0).GetTypeId() != LogicalTypeId::INTEGER) {
			throw InvalidInputException("the sorted index takes one INTEGER key");
		}
		for (auto name : input.GetOptionNames()) {
			shared.seen_options += std::string(name) + "=" + input.GetOption(name)->ToText() + ";";
		}
		if (input.GetOption("NO_SUCH_OPTION")) {
			throw InvalidInputException("an option that was not given was found");
		}
		read_only = input.IsReadOnly();
		shared.creates++;
	}
	~SortedArrayIndex() override {
		shared.destroys++;
	}

	auto Append(const DataChunk &keys, const Vector &row_ids) -> void override {
		auto key_view = keys.GetVector(0).GetView();
		auto row_id_view = row_ids.GetView();
		for (idx_t i = 0; i < keys.GetRowCount(); i++) {
			rows.emplace_back(key_view.Data<int32_t>()[key_view.SelAt(i)],
			                  row_id_view.Data<int64_t>()[row_id_view.SelAt(i)]);
		}
		sorted = false;
	}
	auto Delete(const DataChunk &keys, const Vector &row_ids) -> void override {
		auto key_view = keys.GetVector(0).GetView();
		auto row_id_view = row_ids.GetView();
		for (idx_t i = 0; i < keys.GetRowCount(); i++) {
			auto row = std::make_pair(key_view.Data<int32_t>()[key_view.SelAt(i)],
			                          row_id_view.Data<int64_t>()[row_id_view.SelAt(i)]);
			auto entry = std::find(rows.begin(), rows.end(), row);
			if (entry != rows.end()) {
				rows.erase(entry);
			}
		}
	}
	auto Clear() -> void override {
		rows.clear();
	}
	auto GetInMemorySize() const -> idx_t override {
		return rows.size() * sizeof(std::pair<int32_t, int64_t>);
	}
	auto Vacuum() -> void override {
		if (shared.fail_vacuum) {
			throw InvalidInputException("the sorted index cannot be vacuumed");
		}
		std::sort(rows.begin(), rows.end());
		sorted = true;
		shared.vacuums++;
	}

	SortedShared &shared;
	std::vector<std::pair<int32_t, int64_t>> rows;
	bool sorted = true;
	bool read_only = true;
};

// What `PRAGMA cpp_visit` visits and saw.
struct SortedVisitProbe {
	std::string type_name = "cpp_sorted";
	IndexVisitFilter filter;
	idx_t stop_after = 0;
	bool throw_in_visit = false;
	std::vector<std::string> visits;
	//! The shared state of the visited indexes
	SortedShared *shared = nullptr;
};

SortedVisitProbe *visit_probe = nullptr;

void VisitSortedExec(PragmaFunction::ExecInput &input) {
	auto &probe = *visit_probe;
	probe.visits.clear();
	input.GetContext().VisitIndexes(
	    probe.type_name,
	    [&](VisitedIndex &visited) {
		    if (probe.throw_in_visit) {
			    throw InvalidInputException("the visit gives up");
		    }
		    auto &index = visited.GetIndex<SortedArrayIndex>();
		    probe.shared = &index.shared;
		    probe.visits.push_back(std::string(visited.GetCatalogName()) + "." + std::string(visited.GetSchemaName()) +
		                           "." + std::string(visited.GetTableName()) + "." +
		                           std::string(visited.GetIndexName()) + " rows=" + std::to_string(index.rows.size()) +
		                           " sorted=" + (index.sorted ? "1" : "0") + (visited.IsReadOnly() ? " ro" : ""));
		    if (probe.stop_after != 0 && probe.visits.size() == probe.stop_after) {
			    visited.Stop();
		    }
	    },
	    probe.filter);
}

std::vector<std::string> VisitSorted(Connection &conn, SortedVisitProbe &probe) {
	conn.Execute("PRAGMA cpp_visit").Drain();
	auto visits = probe.visits;
	std::sort(visits.begin(), visits.end());
	return visits;
}

} // namespace

TEST_CASE("Stable C++API: an index type with a class", "[cpp_api]") {
	SortedVisitProbe probe;
	visit_probe = &probe;
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	{
		auto index_type = IndexType::Create<SortedArrayIndex>(db.GetFactory(), "cpp_sorted");
		index_type.SetUserData<SortedShared>();
		db.Register(index_type);
	}
	{
		auto function = PragmaFunction::Create(conn.GetFactory());
		function.SetName("cpp_visit").SetExecCallback(VisitSortedExec);
		conn.Register(function);
	}

	conn.Execute("CREATE TABLE tbl (i INTEGER)").Drain();
	conn.Execute("INSERT INTO tbl VALUES (3), (1), (NULL), (2)").Drain();
	conn.Execute("CREATE INDEX sorted_idx ON tbl USING cpp_sorted (i) WITH (fanout = 8)").Drain();
	// The rows of the table were appended without the NULL key, and the index vacuumed once.
	REQUIRE(VisitSorted(conn, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=3 sorted=1"});
	REQUIRE(probe.shared);
	auto &shared = *probe.shared;
	REQUIRE(shared.creates == 1);
	REQUIRE(shared.vacuums == 1);
	REQUIRE(shared.seen_options == "fanout=8;");
	conn.Execute("CREATE INDEX sorted_expr_idx ON tbl USING cpp_sorted ((i * 10))").Drain();
	REQUIRE(shared.creates == 2);

	// Appends and deletes reach the index; VACUUM sorts it again.
	conn.Execute("INSERT INTO tbl VALUES (0)").Drain();
	conn.Execute("DELETE FROM tbl WHERE i = 3").Drain();
	REQUIRE(VisitSorted(conn, probe) == std::vector<std::string> {"memory.main.tbl.sorted_expr_idx rows=3 sorted=0",
	                                                              "memory.main.tbl.sorted_idx rows=3 sorted=0"});
	conn.Execute("VACUUM tbl").Drain();
	REQUIRE(shared.vacuums == 4);
	REQUIRE(VisitSorted(conn, probe) == std::vector<std::string> {"memory.main.tbl.sorted_expr_idx rows=3 sorted=1",
	                                                              "memory.main.tbl.sorted_idx rows=3 sorted=1"});
	shared.fail_vacuum = true;
	REQUIRE_THROWS_MATCHES(conn.Execute("VACUUM tbl").Drain(), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	shared.fail_vacuum = false;

	// Filters, stop and errors.
	probe.filter.index_name = "SORTED_EXPR_IDX";
	REQUIRE(VisitSorted(conn, probe).size() == 1);
	probe.filter.index_name = {};
	probe.filter.schema = "no_such_schema";
	REQUIRE(VisitSorted(conn, probe).empty());
	probe.filter.schema = {};
	probe.stop_after = 1;
	REQUIRE(VisitSorted(conn, probe).size() == 1);
	probe.stop_after = 0;
	probe.throw_in_visit = true;
	REQUIRE_THROWS_MATCHES(conn.Execute("PRAGMA cpp_visit").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	probe.throw_in_visit = false;
	probe.type_name = "ART";
	REQUIRE_THROWS_MATCHES(conn.Execute("PRAGMA cpp_visit").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	probe.type_name = "cpp_sorted";

	// A throwing constructor fails CREATE INDEX.
	REQUIRE_THROWS_MATCHES(conn.Execute("CREATE INDEX bad_idx ON tbl USING cpp_sorted (i, i)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	REQUIRE(shared.creates == 2);
	REQUIRE(VisitSorted(conn, probe).size() == 2);
	conn.Execute("DROP INDEX sorted_expr_idx").Drain();
	REQUIRE(shared.destroys == 1);
	REQUIRE(VisitSorted(conn, probe) == std::vector<std::string> {"memory.main.tbl.sorted_idx rows=3 sorted=1"});
}

// ---------------------------------------------------------------------------
// A stored index type: its class overrides Serialize, and its constructor
// restores the index from the reader of a stored index.
// ---------------------------------------------------------------------------

namespace {

struct StoredShared {
	idx_t creates = 0;
	idx_t restores = 0;
	idx_t serializes = 0;
	uint32_t write_version = 1;
	std::string last_error;
};

StoredShared *stored_shared = nullptr;

class StoredArrayIndex : public Index {
public:
	explicit StoredArrayIndex(IndexType::CreateInput &input) : shared(*stored_shared) {
		shared.creates++;
		// The context of the statement is there, e.g. to read a setting.
		REQUIRE_NOTHROW(input.GetContext().GetConfig());
		REQUIRE(input.IsStored());
		// Asking twice gives the same stream.
		auto reader = input.GetReader();
		REQUIRE(input.GetReader() == reader);
		if (!reader) {
			return;
		}
		shared.restores++;
		if (reader->ReadHeader() != 1) {
			throw InvalidInputException("the stored index has an unknown version");
		}
		auto count = reader->Read<uint64_t>();
		for (uint64_t i = 0; i < count; i++) {
			keys.push_back(reader->Read<int32_t>());
		}
		// Reading past the end is an error for exact reads only.
		char byte;
		REQUIRE(reader->Read(&byte, 1) == 0);
		try {
			reader->Read<int32_t>();
		} catch (std::exception &ex) {
			shared.last_error = ex.what();
		}
	}

	auto Append(const DataChunk &keys_chunk, const Vector &) -> void override {
		auto view = keys_chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < keys_chunk.GetRowCount(); i++) {
			keys.push_back(view.Data<int32_t>()[view.SelAt(i)]);
		}
	}
	auto Delete(const DataChunk &keys_chunk, const Vector &) -> void override {
		auto view = keys_chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < keys_chunk.GetRowCount(); i++) {
			auto entry = std::find(keys.begin(), keys.end(), view.Data<int32_t>()[view.SelAt(i)]);
			if (entry != keys.end()) {
				keys.erase(entry);
			}
		}
	}
	auto Clear() -> void override {
		keys.clear();
	}
	auto Serialize(IndexWriter &writer) const -> void override {
		shared.serializes++;
		writer.WriteHeader(shared.write_version);
		writer.Write(static_cast<uint64_t>(keys.size()));
		writer.Write(keys.data(), keys.size() * sizeof(int32_t));
	}

	StoredShared &shared;
	std::vector<int32_t> keys;
};

std::vector<int32_t> *stored_keys = nullptr;

void StoredKeysExec(PragmaFunction::ExecInput &input) {
	input.GetContext().VisitIndexes("cpp_stored", [&](VisitedIndex &visited) {
		auto &index = visited.GetIndex<StoredArrayIndex>();
		stored_keys->insert(stored_keys->end(), index.keys.begin(), index.keys.end());
	});
}

// Opens a database file with the stored index type and a pragma that reports the keys of its indexes.
struct StoredDatabase {
	explicit StoredDatabase(const std::string &path, bool register_type = true) : db(path), conn(db.Connect()) {
		if (register_type) {
			auto index_type = IndexType::Create<StoredArrayIndex>(db.GetFactory(), "cpp_stored");
			db.Register(index_type);
		}
		auto function = PragmaFunction::Create(conn.GetFactory());
		function.SetName("cpp_stored_keys").SetExecCallback(StoredKeysExec);
		conn.Register(function);
	}

	auto Keys() -> std::vector<int32_t> {
		std::vector<int32_t> result;
		stored_keys = &result;
		conn.Execute("PRAGMA cpp_stored_keys").Drain();
		stored_keys = nullptr;
		std::sort(result.begin(), result.end());
		return result;
	}

	Instance db;
	Connection conn;
};

} // namespace

TEST_CASE("Stable C++API: a stored index type", "[cpp_api]") {
	StoredShared shared;
	stored_shared = &shared;
	auto path = duckdb::TestCreatePath("cpp_api_stored_index.db");
	duckdb::DeleteDatabase(path);

	{
		// An index type whose class does not override Serialize cannot be stored.
		StoredDatabase database(path, false);
		auto index_type = IndexType::Create<SortedArrayIndex>(database.db.GetFactory(), "cpp_sorted");
		index_type.SetUserData<SortedShared>();
		database.db.Register(index_type);
		database.conn.Execute("CREATE TABLE tbl (i INTEGER)").Drain();
		REQUIRE_THROWS_MATCHES(database.conn.Execute("CREATE INDEX idx ON tbl USING cpp_sorted (i)").Drain(), Exception,
		                       HasErrorCode(DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED));
	}
	{
		StoredDatabase database(path);
		database.conn.Execute("INSERT INTO tbl VALUES (3), (1), (NULL), (2)").Drain();
		database.conn.Execute("CREATE INDEX idx ON tbl USING cpp_stored (i)").Drain();
		REQUIRE(shared.creates == 1);
		REQUIRE(shared.restores == 0);
		REQUIRE(shared.serializes == 1);
		database.conn.Execute("CHECKPOINT").Drain();
		REQUIRE(shared.serializes == 1);
	}
	{
		StoredDatabase database(path);
		REQUIRE(database.Keys() == std::vector<int32_t> {1, 2, 3});
		REQUIRE(shared.restores == 1);
		REQUIRE(shared.last_error.find("ended early") != std::string::npos);
		database.conn.Execute("DELETE FROM tbl WHERE i = 2").Drain();
		// The next write uses a version the constructor does not know.
		shared.write_version = 2;
	}
	{
		StoredDatabase database(path);
		REQUIRE_THROWS_MATCHES(database.Keys(), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
		shared.write_version = 1;
		database.conn.Execute("DROP INDEX idx").Drain();
	}
}

namespace {

struct LegacyShared {
	idx_t legacy_restores = 0;
	idx_t restores = 0;
	idx_t serializes = 0;
	uint64_t root = 0;
	idx_t allocator_count = 0;
	idx_t root_segment_size = 0;
};

LegacyShared *legacy_shared = nullptr;

// The allocator of an ART that holds the nodes a pointer of the given highest byte points to.
idx_t ArtAllocator(uint64_t pointer) {
	static constexpr idx_t ALLOCATORS[] = {idx_t(-1), 0, 1, 2, 3, 4, 5, idx_t(-1), 6, 7, 8};
	auto type = (pointer >> 56) & 0x7F;
	return type < sizeof(ALLOCATORS) / sizeof(ALLOCATORS[0]) ? ALLOCATORS[type] : idx_t(-1);
}

// Restores an index an ART stored under its name, as an index type of the C++ engine API would have: it only checks
// the access to the storage and starts empty, as it cannot read an ART.
class LegacyIndex : public Index {
public:
	explicit LegacyIndex(IndexType::CreateInput &input) : shared(*legacy_shared) {
		auto legacy = input.GetLegacyStorage();
		REQUIRE(input.GetLegacyStorage() == legacy);
		if (legacy) {
			REQUIRE(input.GetReader() == nullptr);
			shared.legacy_restores++;
			shared.root = legacy->GetRoot();
			shared.allocator_count = legacy->GetAllocatorCount();
			shared.root_segment_size = legacy->GetSegment(ArtAllocator(shared.root), shared.root).size();
			REQUIRE_THROWS_MATCHES(legacy->GetSegment(shared.allocator_count, shared.root), Exception,
			                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
			REQUIRE_THROWS_MATCHES(legacy->GetSegment(0, 0x00000000FFFFFFF0ULL), Exception,
			                       HasErrorCode(DUCKDB_V2_ERROR_IO_GENERAL));
			return;
		}
		if (auto reader = input.GetReader()) {
			shared.restores++;
			REQUIRE(reader->ReadHeader() == 1);
			count = reader->Read<uint64_t>();
		}
	}

	auto Append(const DataChunk &keys, const Vector &) -> void override {
		count += keys.GetRowCount();
	}
	auto Delete(const DataChunk &keys, const Vector &) -> void override {
		count -= keys.GetRowCount();
	}
	auto Clear() -> void override {
		count = 0;
	}
	auto Serialize(IndexWriter &writer) const -> void override {
		shared.serializes++;
		writer.WriteHeader(1);
		writer.Write(count);
	}

	LegacyShared &shared;
	uint64_t count = 0;
};

} // namespace

TEST_CASE("Stable C++API: an index an index type of the engine API stored", "[cpp_api]") {
	LegacyShared shared;
	legacy_shared = &shared;
	auto path = duckdb::TestCreatePath("cpp_api_legacy_index.db");
	duckdb::DeleteDatabase(path);
	{
		// An ART under the name of the index type stores the index as an index type of the engine API does
		duckdb::DuckDB db(path);
		auto index_type = duckdb::ART::GetARTIndexType();
		index_type.name = "cpp_legacy";
		duckdb::DBConfig::GetConfig(*db.instance).GetIndexTypes().RegisterIndexType(index_type);
		duckdb::Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl AS SELECT i::INTEGER AS i FROM range(1000) t(i)"));
		REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx ON tbl USING cpp_legacy (i)"));
	}
	{
		Instance db(path);
		auto index_type = IndexType::Create<LegacyIndex>(db.GetFactory(), "cpp_legacy");
		db.Register(index_type);
		auto conn = db.Connect();
		conn.Execute("INSERT INTO tbl VALUES (-1)").Drain();
		REQUIRE(shared.legacy_restores == 1);
		REQUIRE(shared.root != 0);
		REQUIRE(shared.allocator_count > 1);
		REQUIRE(shared.root_segment_size > 0);
		conn.Execute("CHECKPOINT").Drain();
		REQUIRE(shared.serializes == 1);
	}
	{
		Instance db(path);
		auto index_type = IndexType::Create<LegacyIndex>(db.GetFactory(), "cpp_legacy");
		db.Register(index_type);
		auto conn = db.Connect();
		conn.Execute("INSERT INTO tbl VALUES (-2)").Drain();
		REQUIRE(shared.legacy_restores == 1);
		REQUIRE(shared.restores == 1);
	}
	legacy_shared = nullptr;
}
