#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: parallel modifications of the rows of a VirtualCatalog.
// A table of numbered rows with a parallel scan: DELETE and INSERT on several
// threads with a local state each, the batch indexes of an ordered INSERT, and
// a sink that blocks its thread on a task before it takes a batch.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

constexpr idx_t ROW_COUNT = 100000;
constexpr idx_t SCAN_BATCH = 2048;

// What the modifications saw, and what the tests set up.
struct Observed {
	idx_t max_threads = 1;
	bool block_once = false;
	bool fail_task = false;
	//! Whether the insert takes a batch only once every batch before it is complete
	bool strictly_in_order = false;
	std::atomic<idx_t> order_waits {0};
	std::atomic<idx_t> inits {0};
	std::atomic<idx_t> combines {0};
	std::atomic<idx_t> live_locals {0};
	std::atomic<idx_t> tasks_run {0};
	std::atomic<idx_t> sinks_without_local {0};
	std::atomic<bool> bad_batch_index {false};
	bool preserves_order = false;
	bool refused_zero_threads = false;
	idx_t batches_with_index = 0;
	idx_t batches_without_index = 0;
	//! The range of keys of every batch an insert received, by batch index
	std::vector<std::pair<idx_t, std::pair<int64_t, int64_t>>> inserted_batches;
};
Observed *observed = nullptr;

int64_t QueryBigint(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	return chunk.GetVector(0).GetValue(0).Get<int64_t>();
}

// --- The data: the rows 0..ROW_COUNT-1, k = rowid, minus those deleted, plus those inserted ---

struct Rows {
	std::mutex lock;
	std::vector<bool> deleted = std::vector<bool>(ROW_COUNT, false);
	idx_t inserted = 0;
};

struct ScanData {
	Rows *rows = nullptr;
	bool operator==(const ScanData &other) const {
		return rows == other.rows;
	}
};

struct ScanGlobal {
	ScanGlobal(std::vector<bool> deleted_p, std::vector<idx_t> columns_p)
	    : deleted(std::move(deleted_p)), columns(std::move(columns_p)) {
	}
	std::vector<bool> deleted;
	std::vector<idx_t> columns;
	std::atomic<idx_t> next {0};
};

void ScanInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &rows = *input.GetBindData<ScanData>().rows;
	std::vector<bool> deleted;
	{
		std::lock_guard<std::mutex> guard(rows.lock);
		deleted = rows.deleted;
	}
	std::vector<idx_t> columns;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		columns.push_back(input.GetColumnIndex(i));
	}
	input.SetGlobalState<ScanGlobal>(std::move(deleted), std::move(columns));
	input.SetMaxThreads(8);
}

// Claims the next SCAN_BATCH row ids and produces the rows among them that are not deleted.
void ScanExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<ScanGlobal>();
	auto chunk = input.GetOutputChunk();
	while (true) {
		auto start = global.next.fetch_add(SCAN_BATCH);
		if (start >= ROW_COUNT) {
			chunk.GetVector(0).SetSize(0);
			return;
		}
		auto end = std::min(start + SCAN_BATCH, ROW_COUNT);
		idx_t produced = 0;
		for (idx_t c = 0; c < global.columns.size(); c++) {
			auto *out = chunk.GetVector(c).GetDataMutable<int64_t>();
			produced = 0;
			for (idx_t row = start; row < end; row++) {
				if (!global.deleted[row]) {
					out[produced++] = static_cast<int64_t>(row);
				}
			}
		}
		if (produced > 0) {
			chunk.GetVector(0).SetSize(produced);
			return;
		}
	}
}

// --- The modification ---

struct Local final : public VirtualTableModification::LocalState {
	Local() {
		observed->live_locals++;
	}
	~Local() override {
		observed->live_locals--;
	}
	idx_t rows = 0;
	bool blocked = false;
	std::vector<int64_t> deleted;
	idx_t batches_with_index = 0;
	idx_t batches_without_index = 0;
	std::vector<std::pair<idx_t, std::pair<int64_t, int64_t>>> inserted_batches;
};

class ParallelModification final : public VirtualTableModification {
public:
	ParallelModification(Rows &rows, VirtualTableEntry::Modification kind) : rows(rows), kind(kind) {
	}

	std::unique_ptr<LocalState> InitLocal(InitLocalInput &) override {
		observed->inits++;
		return std::make_unique<Local>();
	}

	void Sink(SinkInput &input) override {
		auto *local = input.GetLocalState<Local>();
		if (!local) {
			observed->sinks_without_local++;
			return;
		}
		if (observed->block_once && !local->blocked) {
			// The batch is not taken: Sink is called again with it once the task has run.
			local->blocked = true;
			auto fail = observed->fail_task;
			input.AddTask([fail]() {
				if (fail) {
					throw std::runtime_error("the store is unreachable");
				}
				observed->tasks_run++;
			});
			return;
		}
		if (observed->strictly_in_order) {
			auto batch = input.GetBatchIndex();
			if (batch && batch->first > batch->second) {
				// The batches before it are not complete: wait for them, and fail rather than wait forever
				if (++observed->order_waits > 200000) {
					throw std::runtime_error("the minimum batch index did not advance");
				}
				input.AddTask([]() { std::this_thread::sleep_for(std::chrono::microseconds(100)); });
				return;
			}
		}
		auto chunk = input.GetChunk();
		auto vec = chunk.GetVector(0);
		vec.Flatten();
		auto view = vec.GetView();
		auto count = chunk.GetRowCount();
		local->rows += count;
		auto batch = input.GetBatchIndex();
		if (!batch) {
			local->batches_without_index++;
		} else {
			local->batches_with_index++;
			if (batch->first < batch->second) {
				observed->bad_batch_index = true;
			}
		}
		if (kind == VirtualTableEntry::Modification::DELETE_ROWS) {
			for (idx_t r = 0; r < count; r++) {
				local->deleted.push_back(view.Data<int64_t>()[view.SelAt(r)]);
			}
		} else if (batch && count > 0) {
			auto first = view.Data<int64_t>()[view.SelAt(0)];
			auto last = view.Data<int64_t>()[view.SelAt(count - 1)];
			local->inserted_batches.emplace_back(batch->first, std::make_pair(first, last));
		}
	}

	void Combine(CombineInput &input) override {
		auto *local = input.GetLocalState<Local>();
		std::lock_guard<std::mutex> guard(rows.lock);
		observed->combines++;
		for (auto row : local->deleted) {
			rows.deleted[static_cast<idx_t>(row)] = true;
		}
		if (kind == VirtualTableEntry::Modification::INSERT_ROWS) {
			rows.inserted += local->rows;
		}
		observed->batches_with_index += local->batches_with_index;
		observed->batches_without_index += local->batches_without_index;
		for (auto &entry : local->inserted_batches) {
			observed->inserted_batches.push_back(entry);
		}
	}

	Rows &rows;
	VirtualTableEntry::Modification kind;
};

class Table final : public VirtualTableEntry {
public:
	Table(VirtualSchemaEntry &schema, const VirtualTableInfo &info, Rows &rows)
	    : VirtualTableEntry(schema, info), rows(rows) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<ScanData>(ScanData {&rows});
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override {
		observed->preserves_order = input.PreservesOrder();
		try {
			input.SetMaxThreads(0);
		} catch (std::exception &) {
			observed->refused_zero_threads = true;
		}
		if (observed->max_threads != 1) {
			input.SetMaxThreads(observed->max_threads);
		}
		return std::make_unique<ParallelModification>(rows, input.GetKind());
	}

	Rows &rows;
};

class Schema final : public VirtualSchemaEntry {
public:
	Schema(VirtualDatabase &database, VirtualScanFunction &scan, Factory &factory)
	    : VirtualSchemaEntry(database, "main") {
		VirtualTableInfo info("numbers");
		info.AddColumn("k", factory.ParseType("BIGINT"));
		info.SetRowId();
		info.SetScanFunction(scan);
		table = std::make_unique<Table>(*this, info, rows);
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		return input.GetName() == "numbers" ? table.get() : nullptr;
	}

	void ListTables(TableListInput &input) override {
		input.Add(*table);
	}

	Rows rows;
	std::unique_ptr<Table> table;
};

//! Restores the rows as they were when the transaction began on rollback
class Transaction final : public VirtualCatalogTransaction {
public:
	explicit Transaction(Rows &rows) : rows(rows) {
		std::lock_guard<std::mutex> guard(rows.lock);
		deleted = rows.deleted;
		inserted = rows.inserted;
	}
	void Commit(Context &) override {
	}
	void Rollback(Context &) override {
		std::lock_guard<std::mutex> guard(rows.lock);
		rows.deleted = deleted;
		rows.inserted = inserted;
	}

	Rows &rows;
	std::vector<bool> deleted;
	idx_t inserted;
};

class Database final : public VirtualDatabase {
public:
	explicit Database(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())),
	      main(*this, scan, input.GetContext().GetFactory()) {
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetProjectionPushdown(true);
		function.SetInitGlobalCallback(ScanInitGlobal).SetExecCallback(ScanExec);
		return function;
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<Transaction>(main.rows);
	}

	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}

	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	Schema main;
};

struct Fixture {
	Fixture() : db(":memory:"), conn(db.Connect()) {
		observed = &state;
		auto catalog = VirtualCatalog::Create<Database>(conn.GetFactory(), "vparallel");
		conn.Register(catalog);
		conn.Execute("ATTACH 'x' AS par (TYPE vparallel)").Drain();
		conn.Execute("SET threads = 4").Drain();
	}
	~Fixture() {
		observed = nullptr;
	}

	Observed state;
	Instance db;
	Connection conn;
};

} // namespace

TEST_CASE("Stable C++API: a parallel delete from a virtual table", "[cpp_api][cpp_api_vcatalog]") {
	Fixture f;
	f.state.max_threads = 4;
	REQUIRE(QueryBigint(f.conn, "DELETE FROM par.numbers WHERE k % 3 = 0") == 33334);
	// Every thread had a local state of its own, combined and destroyed once it was done.
	REQUIRE(f.state.inits > 1);
	REQUIRE(f.state.inits <= 4);
	REQUIRE(f.state.combines == f.state.inits);
	REQUIRE(f.state.live_locals == 0);
	REQUIRE(f.state.sinks_without_local == 0);
	REQUIRE(f.state.refused_zero_threads);
	// A delete does not preserve the order of its rows, and has no batch indexes.
	REQUIRE_FALSE(f.state.preserves_order);
	REQUIRE(f.state.batches_with_index == 0);
	REQUIRE(f.state.batches_without_index > 0);
	REQUIRE(QueryBigint(f.conn, "SELECT count(*) FROM par.numbers") == 66666);
	REQUIRE(QueryBigint(f.conn, "SELECT count(*) FROM par.numbers WHERE k % 3 = 0") == 0);
}

TEST_CASE("Stable C++API: a parallel insert into a virtual table", "[cpp_api][cpp_api_vcatalog]") {
	Fixture f;
	f.state.max_threads = 4;
	f.conn.Execute("CREATE TABLE src AS SELECT range AS k FROM range(500000)").Drain();

	SECTION("in order: every batch has a batch index") {
		REQUIRE(QueryBigint(f.conn, "INSERT INTO par.numbers SELECT k FROM src") == 500000);
		REQUIRE(f.state.preserves_order);
		REQUIRE(f.state.inits > 1);
		REQUIRE(f.state.combines == f.state.inits);
		REQUIRE(f.state.batches_without_index == 0);
		REQUIRE_FALSE(f.state.bad_batch_index);
		// The batch indexes put the rows back in the order of the query.
		auto batches = f.state.inserted_batches;
		std::stable_sort(batches.begin(), batches.end(),
		                 [](const auto &a, const auto &b) { return a.first < b.first; });
		for (idx_t i = 1; i < batches.size(); i++) {
			if (batches[i].first != batches[i - 1].first) {
				REQUIRE(batches[i - 1].second.second < batches[i].second.first);
			}
		}
	}
	SECTION("in order, taking each batch once the batches before it are complete") {
		// The minimum batch index advances while the sinks wait, also when the last batches have no rows
		f.state.strictly_in_order = true;
		f.conn.Execute("CREATE TABLE big AS SELECT range AS k FROM range(2000000)").Drain();
		REQUIRE(QueryBigint(f.conn, "INSERT INTO par.numbers SELECT k FROM big") == 2000000);
		REQUIRE(QueryBigint(f.conn, "INSERT INTO par.numbers SELECT k FROM big WHERE k < 250000") == 250000);
		REQUIRE(f.state.batches_without_index == 0);
		REQUIRE_FALSE(f.state.bad_batch_index);
	}
	SECTION("without insertion order: no batch indexes") {
		f.conn.Execute("SET preserve_insertion_order = false").Drain();
		REQUIRE(QueryBigint(f.conn, "INSERT INTO par.numbers SELECT k FROM src") == 500000);
		REQUIRE_FALSE(f.state.preserves_order);
		REQUIRE(f.state.inits > 1);
		REQUIRE(f.state.batches_with_index == 0);
	}
	SECTION("in order, from rows without batch indexes: one thread") {
		REQUIRE(QueryBigint(f.conn, "INSERT INTO par.numbers SELECT k FROM par.numbers") == ROW_COUNT);
		REQUIRE(f.state.preserves_order);
		REQUIRE(f.state.inits == 1);
		REQUIRE(f.state.batches_with_index == 0);
	}
	REQUIRE(f.state.live_locals == 0);
}

TEST_CASE("Stable C++API: a virtual table modification stays on one thread by default", "[cpp_api][cpp_api_vcatalog]") {
	Fixture f;
	f.conn.Execute("SET preserve_insertion_order = false").Drain();
	REQUIRE(QueryBigint(f.conn, "DELETE FROM par.numbers WHERE k < 50000") == 50000);
	REQUIRE(f.state.inits == 1);
	REQUIRE(f.state.combines == 1);
}

TEST_CASE("Stable C++API: a virtual table sink blocks its thread on a task", "[cpp_api][cpp_api_vcatalog]") {
	Fixture f;
	f.state.max_threads = 4;
	f.state.block_once = true;

	SECTION("the batch is sunk again once the task ran") {
		// The row count is that of the rows taken: a batch handed back is not counted twice.
		REQUIRE(QueryBigint(f.conn, "DELETE FROM par.numbers WHERE k % 2 = 0") == 50000);
		REQUIRE(f.state.tasks_run > 0);
		REQUIRE(f.state.tasks_run <= f.state.inits);
		REQUIRE(QueryBigint(f.conn, "SELECT count(*) FROM par.numbers") == 50000);
	}
	SECTION("a task that fails fails the statement") {
		f.state.fail_task = true;
		REQUIRE_THROWS_WITH(f.conn.Execute("DELETE FROM par.numbers").Drain(),
		                    Catch::Contains("the store is unreachable"));
		f.state.fail_task = false;
		f.state.block_once = false;
		REQUIRE(QueryBigint(f.conn, "SELECT count(*) FROM par.numbers") == ROW_COUNT);
	}
	REQUIRE(f.state.live_locals == 0);
}
