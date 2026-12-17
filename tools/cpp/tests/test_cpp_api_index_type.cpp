#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <atomic>
#include <optional>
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
// An index type built in parallel: every worker collects the rows it scans,
// Combine merges them, and Finalize sorts the array.
// ---------------------------------------------------------------------------

namespace {

struct BuiltShared {
	std::atomic<idx_t> local_inits {0};
	std::atomic<idx_t> local_destroys {0};
	std::atomic<idx_t> combines {0};
	std::atomic<idx_t> finalizes {0};
	std::atomic<idx_t> appends {0};
	std::atomic<idx_t> bad_workers {0};
	std::optional<idx_t> table_rows_in_create;
	std::optional<idx_t> max_workers_in_create;
	bool fail_sink = false;
	std::vector<std::pair<int32_t, int64_t>> finalized_rows;
	bool finalize_worker_threw = false;
};

struct BuiltLocal {
	explicit BuiltLocal(BuiltShared &shared, idx_t worker) : shared(shared), worker(worker) {
	}
	~BuiltLocal() {
		shared.local_destroys++;
	}
	BuiltShared &shared;
	idx_t worker;
	std::vector<std::pair<int32_t, int64_t>> rows;
};

class SortedBuiltIndex : public IndexBuilder<BuiltLocal> {
public:
	explicit SortedBuiltIndex(IndexType::CreateInput &input) : shared(input.GetUserData<BuiltShared>()) {
		shared.table_rows_in_create = input.GetBuildTableRowCount();
		shared.max_workers_in_create = input.GetBuildMaxWorkers();
	}

	auto InitLocal(IndexBuildInput &input) -> std::unique_ptr<BuiltLocal> override {
		shared.local_inits++;
		if (input.GetWorkerIndex() >= input.GetMaxWorkers()) {
			shared.bad_workers++;
		}
		return std::make_unique<BuiltLocal>(shared, input.GetWorkerIndex());
	}
	auto Sink(BuiltLocal &local, const DataChunk &keys, const Vector &row_ids, IndexBuildInput &input)
	    -> void override {
		if (shared.fail_sink) {
			throw InvalidInputException("the sink refuses the rows");
		}
		if (input.GetWorkerIndex() != local.worker) {
			shared.bad_workers++;
		}
		auto key_view = keys.GetVector(0).GetView();
		auto row_id_view = row_ids.GetView();
		for (idx_t i = 0; i < keys.GetRowCount(); i++) {
			local.rows.emplace_back(key_view.Data<int32_t>()[key_view.SelAt(i)],
			                        row_id_view.Data<int64_t>()[row_id_view.SelAt(i)]);
		}
	}
	auto Combine(BuiltLocal &local, IndexBuildInput &) -> void override {
		shared.combines++;
		rows.insert(rows.end(), local.rows.begin(), local.rows.end());
	}
	auto Finalize(IndexBuildInput &input) -> void override {
		shared.finalizes++;
		try {
			input.GetWorkerIndex();
		} catch (InvalidInputException &) {
			shared.finalize_worker_threw = true;
		}
		std::sort(rows.begin(), rows.end());
		shared.finalized_rows = rows;
	}

	auto Append(const DataChunk &keys, const Vector &) -> void override {
		shared.appends += keys.GetRowCount();
	}
	auto Delete(const DataChunk &, const Vector &) -> void override {
	}
	auto Clear() -> void override {
		rows.clear();
	}

	BuiltShared &shared;
	std::vector<std::pair<int32_t, int64_t>> rows;
};

BuiltShared *built_shared = nullptr;

void FindBuiltShared(PragmaFunction::ExecInput &input) {
	input.GetContext().VisitIndexes("cpp_built", [&](VisitedIndex &visited) {
		built_shared = &visited.GetIndex<SortedBuiltIndex>().shared;
		visited.Stop();
	});
}

} // namespace

TEST_CASE("Stable C++API: an index built in parallel", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	{
		auto index_type = IndexType::Create<SortedBuiltIndex>(db.GetFactory(), "cpp_built");
		index_type.SetUserData<BuiltShared>();
		db.Register(index_type);
		auto function = PragmaFunction::Create(conn.GetFactory());
		function.SetName("cpp_find_built").SetExecCallback(FindBuiltShared);
		conn.Register(function);
	}
	conn.Execute("SET threads = 4").Drain();
	conn.Execute("CREATE TABLE tbl AS SELECT CASE WHEN r % 10 = 0 THEN NULL ELSE (r % 1000)::INTEGER END AS i "
	             "FROM range(1000000) t(r)")
	    .Drain();
	conn.Execute("CREATE INDEX built_idx ON tbl USING cpp_built (i)").Drain();
	conn.Execute("PRAGMA cpp_find_built").Drain();
	REQUIRE(built_shared);
	auto &shared = *built_shared;

	REQUIRE(shared.table_rows_in_create == idx_t(1000000));
	REQUIRE(shared.max_workers_in_create == idx_t(4));
	REQUIRE(shared.local_inits > 1);
	REQUIRE(shared.combines == shared.local_inits);
	REQUIRE(shared.local_destroys == shared.local_inits);
	REQUIRE(shared.bad_workers == 0);
	REQUIRE(shared.finalizes == 1);
	REQUIRE(shared.finalize_worker_threw);
	REQUIRE(shared.finalized_rows.size() == 900000);
	REQUIRE(std::is_sorted(shared.finalized_rows.begin(), shared.finalized_rows.end()));
	REQUIRE(shared.appends == 0);

	// Later rows arrive through Append.
	conn.Execute("INSERT INTO tbl VALUES (1), (NULL)").Drain();
	REQUIRE(shared.appends == 1);

	// A throwing Sink fails CREATE INDEX and destroys every local state.
	shared.fail_sink = true;
	REQUIRE_THROWS_MATCHES(conn.Execute("CREATE INDEX failed_idx ON tbl USING cpp_built (i)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	REQUIRE(shared.local_destroys == shared.local_inits);
	shared.fail_sink = false;
}
