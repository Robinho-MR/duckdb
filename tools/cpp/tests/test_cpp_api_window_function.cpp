#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: WindowFunction and WindowTaskQueue.
// cpp_dense_rank(x BIGINT, base BIGINT) OVER (...) is base - 1 plus the dense
// rank of x within its partition, and NULL for a NULL x. Finalize computes the
// ranks in two stages of a WindowTaskQueue shared by the workers of the hash
// group: one task per morsel loads the values, then one task per partition
// ranks them. Every result is compared with the built-in dense_rank.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

constexpr idx_t RANK_MORSEL = 1024;

std::atomic<int> rank_finalize_calls {0};
std::atomic<int> rank_globals {0};
std::atomic<int> rank_locals {0};
std::atomic<idx_t> rank_max_workers {0};
std::atomic<idx_t> rank_ignore_nulls {0};

struct RankBind {
	int64_t base;
	bool operator==(const RankBind &other) const {
		return base == other.base;
	}
};

struct RankGlobal {
	explicit RankGlobal(idx_t row_count) : values(row_count), valid(row_count), ranks(row_count) {
		rank_globals++;
	}
	~RankGlobal() {
		rank_globals--;
	}

	std::vector<WindowFunction::PartitionBounds> partitions;
	std::vector<int64_t> values;
	std::vector<uint8_t> valid;
	std::vector<int64_t> ranks;
	WindowTaskQueue queue;
	//! Set by the queue's stage callback, read by the tasks of the stage
	enum class Stage { INIT, LOAD, RANK, DONE } stage = Stage::INIT;
	//! The partition whose rank task throws, or none
	std::atomic<idx_t> failing_partition {static_cast<idx_t>(-1)};
};

struct RankLocal {
	RankLocal() {
		rank_locals++;
	}
	~RankLocal() {
		rank_locals--;
	}
	idx_t tasks = 0;
};

void RankBindCallback(WindowFunction::BindInput &input) {
	auto base = input.GetConstantArgument(1);
	if (base.IsNull()) {
		throw std::runtime_error("cpp_dense_rank: base must not be NULL");
	}
	input.SetBindData<RankBind>(RankBind {base.Get<int64_t>()});
}

void RankGlobalInit(WindowFunction::GlobalInitInput &input) {
	auto &global = input.EmplaceState<RankGlobal>(input.GetRowCount());
	for (idx_t i = 0; i < input.GetPartitionCount(); i++) {
		global.partitions.push_back(input.GetPartition(i));
	}
	if (input.IgnoresNulls()) {
		rank_ignore_nulls++;
	}
}

void RankLocalInit(WindowFunction::LocalInitInput &input) {
	if (!input.GetGlobalState<RankGlobal>()) {
		throw std::runtime_error("no global state in local init");
	}
	input.EmplaceState<RankLocal>();
}

void RankFinalize(WindowFunction::FinalizeInput &input) {
	rank_finalize_calls++;
	auto &global = *input.GetGlobalState<RankGlobal>();
	auto &local = *input.GetLocalState<RankLocal>();
	if (input.GetWorkerIndex() >= input.GetWorkerCount()) {
		throw std::runtime_error("worker index out of range");
	}
	auto observed = rank_max_workers.load();
	while (input.GetWorkerCount() > observed &&
	       !rank_max_workers.compare_exchange_weak(observed, input.GetWorkerCount())) {
	}
	auto &partition = input.GetPartition();
	const auto row_count = partition.RowCount();

	global.queue.Work(
	    input.GetContext(),
	    [&](idx_t &task_count) {
		    switch (global.stage) {
		    case RankGlobal::Stage::INIT:
			    global.stage = RankGlobal::Stage::LOAD;
			    task_count = (row_count + RANK_MORSEL - 1) / RANK_MORSEL;
			    return true;
		    case RankGlobal::Stage::LOAD:
			    global.stage = RankGlobal::Stage::RANK;
			    task_count = global.partitions.size();
			    return true;
		    default:
			    global.stage = RankGlobal::Stage::DONE;
			    return false;
		    }
	    },
	    [&](idx_t task) {
		    local.tasks++;
		    if (global.stage == RankGlobal::Stage::LOAD) {
			    auto cursor = partition.GetCursor<int64_t>(0);
			    const auto end = std::min(row_count, (task + 1) * RANK_MORSEL);
			    for (idx_t row = task * RANK_MORSEL; row < end; row++) {
				    global.valid[row] = cursor.RowIsValid(row);
				    global.values[row] = global.valid[row] ? cursor[row] : 0;
			    }
			    return;
		    }
		    if (task == global.failing_partition) {
			    throw std::runtime_error("cpp rank task failed on purpose");
		    }
		    const auto bounds = global.partitions[task];
		    std::vector<int64_t> sorted;
		    for (auto row = bounds.begin; row < bounds.end; row++) {
			    if (global.valid[row]) {
				    sorted.push_back(global.values[row]);
			    }
		    }
		    std::sort(sorted.begin(), sorted.end());
		    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
		    for (auto row = bounds.begin; row < bounds.end; row++) {
			    global.ranks[row] = static_cast<int64_t>(
			        std::lower_bound(sorted.begin(), sorted.end(), global.values[row]) - sorted.begin());
		    }
	    });
}

void FailingRankFinalize(WindowFunction::FinalizeInput &input) {
	auto &global = *input.GetGlobalState<RankGlobal>();
	global.failing_partition = 0;
	RankFinalize(input);
}

void RankEvaluate(WindowFunction::EvaluateInput &input) {
	const auto &global = *input.GetGlobalState<RankGlobal>();
	if (!input.GetLocalState<RankLocal>()) {
		throw std::runtime_error("no local state in evaluate");
	}
	const auto base = input.GetBindData<RankBind>().base;
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	for (idx_t i = 0; i < input.RowCount(); i++) {
		const auto row = input.FirstRow() + i;
		if (!global.valid[row]) {
			result.SetNull(i);
			continue;
		}
		out[i] = base + global.ranks[row];
	}
}

WindowFunction MakeRank(Connection &conn, const std::string &name) {
	auto &factory = conn.GetFactory();
	auto function = WindowFunction::Create(factory);
	function.SetName(name)
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("BIGINT"))
		        .AddParameter("base", factory.ParseType("BIGINT"))
		        .SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .WithDocs([](FunctionDocs &docs) { docs.SetDescription("A dense rank computed by finalize."); })
	    .SetBindCallback(RankBindCallback)
	    .SetGlobalInitCallback(RankGlobalInit)
	    .SetLocalInitCallback(RankLocalInit)
	    .SetFinalizeCallback(RankFinalize)
	    .SetEvaluateCallback(RankEvaluate);
	return function;
}

int64_t QueryInt(Connection &conn, const std::string &sql) {
	int64_t value = -1;
	auto result = conn.Execute(sql);
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		value = view.Data<int64_t>()[view.SelAt(0)];
	}
	return value;
}

int64_t RankMismatches(Connection &conn, const std::string &partition) {
	return QueryInt(conn, "SELECT count(*) FROM (SELECT cpp_dense_rank(v, 5) OVER (" + partition +
	                          " ORDER BY i) AS a, CASE WHEN v IS NULL THEN NULL ELSE 4 + dense_rank() OVER (" +
	                          partition + " ORDER BY v) END AS b FROM rank_t) WHERE a IS DISTINCT FROM b");
}

} // namespace

TEST_CASE("Stable C++API: window function computed by finalize matches dense_rank", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto rank = MakeRank(conn, "cpp_dense_rank");
	conn.Register(rank);
	conn.Execute("SET threads = 8").Drain();
	conn.Execute("CREATE TABLE rank_t AS SELECT r AS i, r % 3 AS p, r % 500 AS q, "
	             "CASE WHEN r % 11 = 0 THEN NULL ELSE (r * 7919) % 4099 END::BIGINT AS v FROM range(300000) t(r)")
	    .Drain();

	for (const auto *partition : {"", "PARTITION BY p", "PARTITION BY q"}) {
		INFO(partition);
		rank_finalize_calls = 0;
		rank_max_workers = 0;
		REQUIRE(RankMismatches(conn, partition) == 0);
		REQUIRE(rank_finalize_calls > 0);
		REQUIRE(rank_globals == 0);
		REQUIRE(rank_locals == 0);
	}
	// Without PARTITION BY, one hash group of many workers
	rank_finalize_calls = 0;
	rank_max_workers = 0;
	REQUIRE(RankMismatches(conn, "") == 0);
	REQUIRE(rank_max_workers > 1);
	REQUIRE(rank_finalize_calls == static_cast<int>(rank_max_workers.load()));

	conn.Execute("SET threads = 1").Drain();
	REQUIRE(RankMismatches(conn, "PARTITION BY p") == 0);
	// The function is documented
	REQUIRE(QueryInt(conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'cpp_dense_rank' AND "
	                       "function_type = 'window' AND description = 'A dense rank computed by finalize.'") == 1);
}

TEST_CASE("Stable C++API: window function refusals and errors", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto rank = MakeRank(conn, "cpp_dense_rank");
	conn.Register(rank);
	conn.Execute("SET threads = 4").Drain();
	conn.Execute("CREATE TABLE rank_t AS SELECT r AS i, r % 3 AS p, (r % 97)::BIGINT AS v FROM range(50000) t(r)")
	    .Drain();

	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_dense_rank(v, 1) FROM rank_t").Drain(),
	                    Catch::Contains("Window functions are not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_dense_rank(v, 1 ORDER BY i) OVER () FROM rank_t").Drain(),
	                    Catch::Contains("ORDER BY is not supported for the window function"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_dense_rank(v, 1 IGNORE NULLS) OVER () FROM rank_t").Drain(),
	                    Catch::Contains("RESPECT/IGNORE NULLS is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_dense_rank(v, NULL) OVER () FROM rank_t").Drain(),
	                    Catch::Contains("base must not be NULL"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_dense_rank(v, i) OVER () FROM rank_t").Drain(),
	                    Catch::Contains("must be a constant expression"));

	// A failing task stops the queue: the other workers return, and the query fails
	auto failing = MakeRank(conn, "cpp_dense_rank_fail");
	failing.SetFinalizeCallback(FailingRankFinalize);
	conn.Register(failing);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_dense_rank_fail(v, 1) OVER () FROM rank_t").Drain(),
	                    Catch::Contains("cpp rank task failed on purpose"));
	REQUIRE(rank_globals == 0);
	REQUIRE(rank_locals == 0);

	// The options allow IGNORE NULLS and an argument ORDER BY
	auto with_options = MakeRank(conn, "cpp_dense_rank");
	with_options.SetAllowIgnoreNulls(true).SetAllowOrderBy(true);
	conn.Register(with_options);
	rank_ignore_nulls = 0;
	REQUIRE(
	    QueryInt(conn, "SELECT count(a) FROM (SELECT cpp_dense_rank(v, 1 IGNORE NULLS) OVER () AS a FROM rank_t)") ==
	    50000);
	REQUIRE(rank_ignore_nulls == 1);
	REQUIRE(QueryInt(conn, "SELECT count(a) FROM (SELECT cpp_dense_rank(v, 1 ORDER BY i) OVER () AS a FROM rank_t)") ==
	        50000);

	// Registration needs an evaluate callback
	auto no_evaluate = MakeRank(conn, "cpp_no_evaluate");
	no_evaluate.SetEvaluateCallback(nullptr);
	REQUIRE_THROWS_WITH(conn.Register(no_evaluate), Catch::Contains("Evaluate callback must be set"));
}
