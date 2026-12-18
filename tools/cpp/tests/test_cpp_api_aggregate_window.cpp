#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: the window callbacks of AggregateFunction.
// cpp_median(BIGINT) -> DOUBLE is a median. GROUP BY and the windows the
// callbacks cannot serve run update/finalize; framed windows run the window
// callback, which reads the frames either from a shared index of the
// partition, built by the window init callback, or through a cursor. Every
// result is compared with the built-in median over the same window.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::vector<int64_t> CollectBigInts(QueryResult result) {
	std::vector<int64_t> out;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			REQUIRE(view.IsValid(i));
			out.push_back(view.Data<int64_t>()[view.SelAt(i)]);
		}
	}
	return out;
}

std::atomic<int> median_window_runs {0};
std::atomic<int> median_init_runs {0};
std::atomic<int> median_locals {0};

// Interpolates the median of `values`, which it reorders; false when empty
bool ComputeMedian(std::vector<int64_t> &values, double &result) {
	if (values.empty()) {
		return false;
	}
	const auto n = values.size();
	const auto lo_index = (n - 1) / 2;
	const auto hi_index = n / 2;
	std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(lo_index), values.end());
	const auto lo = static_cast<double>(values[lo_index]);
	std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(hi_index), values.end());
	const auto hi = static_cast<double>(values[hi_index]);
	result = lo + (hi - lo) / 2;
	return true;
}

// Update / finalize: each state owns the values of its group
using MedianState = std::vector<int64_t> *;

void MedianSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(MedianState));
}

void MedianInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<MedianState *>(states[i]) = new std::vector<int64_t>();
	}
}

void MedianUpdate(AggregateFunction::UpdateInput &input) {
	const auto view = input.GetArg(0).GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (view.IsValid(i)) {
			(*static_cast<MedianState *>(states[i]))->push_back(view.Data<int64_t>()[view.SelAt(i)]);
		}
	}
}

void MedianCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		auto &source = **static_cast<MedianState *>(sources[i]);
		auto &target = **static_cast<MedianState *>(targets[i]);
		target.insert(target.end(), source.begin(), source.end());
	}
}

void MedianFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		auto values = **static_cast<MedianState *>(states[i]);
		double median = 0;
		if (ComputeMedian(values, median)) {
			result.GetDataMutable<double>()[offset + i] = median;
		} else {
			result.SetNull(offset + i);
		}
	}
}

void MedianDestroy(AggregateFunction::DestroyInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		delete *static_cast<MedianState *>(states[i]);
	}
}

// The shared index: the rows that pass the FILTER and are not NULL, with their values
struct MedianIndex {
	std::vector<idx_t> rows;
	std::vector<int64_t> values;
};

// The local state: a reused buffer for the values of a frame
struct MedianScratch {
	MedianScratch() {
		median_locals++;
	}
	std::vector<int64_t> values;
};

void MedianWindowInit(AggregateFunction::WindowInitInput &input) {
	median_init_runs++;
	auto &partition = input.GetPartition();
	const auto stats = partition.GetFrameStats();
	if (stats.begin_min > stats.begin_max || stats.end_min > stats.end_max) {
		throw std::runtime_error("frame stats are not ordered");
	}
	// Small enough frames read the partition directly, as an index would not pay off
	if (stats.end_max - stats.begin_min <= 3) {
		return;
	}
	auto &index = input.EmplaceSharedState<MedianIndex>();
	auto cursor = partition.GetCursor<int64_t>(0);
	for (idx_t row = 0; row < partition.RowCount(); row++) {
		if (partition.RowPassesFilter(row) && cursor.RowIsValid(row)) {
			index.rows.push_back(row);
			index.values.push_back(cursor[row]);
		}
	}
}

void MedianWindow(AggregateFunction::WindowInput &input) {
	median_window_runs++;
	auto &partition = input.GetPartition();
	auto &scratch = input.GetOrCreateLocalState<MedianScratch>();
	const auto *index = input.GetSharedState<MedianIndex>();
	auto cursor = partition.GetCursor<int64_t>(0);
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<double>();
	for (idx_t i = 0; i < input.RowCount(); i++) {
		scratch.values.clear();
		for (const auto &frame : input.Frames(i)) {
			if (frame.end > partition.RowCount()) {
				throw std::runtime_error("frame past the partition");
			}
			if (index) {
				auto begin = std::lower_bound(index->rows.begin(), index->rows.end(), frame.start);
				auto end = std::lower_bound(index->rows.begin(), index->rows.end(), frame.end);
				const auto first = static_cast<idx_t>(begin - index->rows.begin());
				const auto last = static_cast<idx_t>(end - index->rows.begin());
				scratch.values.insert(scratch.values.end(), index->values.begin() + static_cast<std::ptrdiff_t>(first),
				                      index->values.begin() + static_cast<std::ptrdiff_t>(last));
				continue;
			}
			for (auto row = frame.start; row < frame.end; row++) {
				if (partition.RowPassesFilter(row) && cursor.RowIsValid(row)) {
					scratch.values.push_back(cursor[row]);
				}
			}
		}
		double median = 0;
		if (ComputeMedian(scratch.values, median)) {
			out[i] = median;
		} else {
			result.SetNull(i);
		}
	}
}

void FailingMedianWindow(AggregateFunction::WindowInput &) {
	throw std::runtime_error("cpp window callback failed on purpose");
}

AggregateFunction MakeMedian(Connection &conn, const std::string &name) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName(name)
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("BIGINT")).SetReturnType(factory.ParseType("DOUBLE"));
	    })
	    .SetSizeCallback(MedianSize)
	    .SetInitCallback(MedianInit)
	    .SetUpdateCallback(MedianUpdate)
	    .SetCombineCallback(MedianCombine)
	    .SetFinalizeCallback(MedianFinalize)
	    .SetDestroyCallback(MedianDestroy);
	return function;
}

void RegisterMedians(Connection &conn) {
	auto with_index = MakeMedian(conn, "cpp_median");
	with_index.SetWindowCallback(MedianWindow).SetWindowInitCallback(MedianWindowInit);
	conn.Register(with_index);

	auto without_index = MakeMedian(conn, "cpp_median_scan");
	without_index.SetWindowCallback(MedianWindow);
	conn.Register(without_index);

	auto failing = MakeMedian(conn, "cpp_median_fail");
	failing.SetWindowCallback(FailingMedianWindow);
	conn.Register(failing);

	conn.Execute("CREATE TABLE median_t AS SELECT r AS i, r % 5 AS p, r % 50 AS o, "
	             "CASE WHEN r % 7 = 0 THEN NULL ELSE (r * 31) % 97 END::BIGINT AS v FROM range(4000) t(r)")
	    .Drain();
}

int64_t MedianMismatches(Connection &conn, const std::string &name, const std::string &window,
                         const std::string &filter = "") {
	const std::string filter_clause = filter.empty() ? "" : " FILTER (WHERE " + filter + ")";
	const auto sql = "SELECT count(*) FROM (SELECT " + name + "(v)" + filter_clause + " OVER w AS a, median(v)" +
	                 filter_clause + " OVER w AS b FROM median_t WINDOW w AS (" + window +
	                 ")) WHERE a IS DISTINCT FROM b";
	int64_t mismatches = -1;
	auto result = conn.Execute(sql);
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		mismatches = view.Data<int64_t>()[view.SelAt(0)];
	}
	return mismatches;
}

const char *const MEDIAN_FRAMES[] = {
    "PARTITION BY p ORDER BY i ROWS BETWEEN 5 PRECEDING AND 5 FOLLOWING",
    "PARTITION BY p ORDER BY i ROWS BETWEEN 1 PRECEDING AND CURRENT ROW",
    "ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW",
    "PARTITION BY p ORDER BY o RANGE BETWEEN 3 PRECEDING AND 2 FOLLOWING",
    "PARTITION BY p ORDER BY o GROUPS BETWEEN 2 PRECEDING AND 1 FOLLOWING",
    "PARTITION BY p ORDER BY o ROWS BETWEEN 6 PRECEDING AND 6 FOLLOWING EXCLUDE CURRENT ROW",
    "PARTITION BY p ORDER BY o RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING EXCLUDE GROUP",
    "PARTITION BY p ORDER BY o RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING EXCLUDE TIES",
};

} // namespace

TEST_CASE("Stable C++API: aggregate window callbacks match the built-in median", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMedians(conn);

	for (const auto *frame : MEDIAN_FRAMES) {
		INFO(frame);
		median_window_runs = 0;
		median_init_runs = 0;
		median_locals = 0;
		REQUIRE(MedianMismatches(conn, "cpp_median", frame) == 0);
		REQUIRE(median_window_runs > 0);
		REQUIRE(median_init_runs > 0);
		// One local state per thread and partition, reused across the calls
		REQUIRE(median_locals > 0);
		REQUIRE(median_locals <= median_window_runs);

		median_init_runs = 0;
		REQUIRE(MedianMismatches(conn, "cpp_median_scan", frame) == 0);
		REQUIRE(median_init_runs == 0);

		REQUIRE(MedianMismatches(conn, "cpp_median", frame, "i % 4 <> 1") == 0);
		REQUIRE(MedianMismatches(conn, "cpp_median_scan", frame, "i % 4 <> 1") == 0);
	}
}

TEST_CASE("Stable C++API: aggregate window callbacks fall back and fail cleanly", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMedians(conn);

	// GROUP BY runs update/finalize
	REQUIRE(CollectBigInts(conn.Execute("SELECT count(*) FROM (SELECT p, cpp_median(v) AS a, median(v) AS b "
	                                    "FROM median_t GROUP BY p) WHERE a IS DISTINCT FROM b")) ==
	        std::vector<int64_t> {0});
	// So does a window with an argument ORDER BY (one that differs from the window's, which the planner drops).
	median_window_runs = 0;
	REQUIRE(CollectBigInts(conn.Execute(
	            "SELECT count(*) FROM (SELECT cpp_median(v ORDER BY i DESC) OVER w AS a, median(v) OVER w AS b FROM "
	            "(FROM median_t WHERE v IS NOT NULL) WINDOW w AS (PARTITION BY p ORDER BY i ROWS 3 PRECEDING)) "
	            "WHERE a IS DISTINCT FROM b")) == std::vector<int64_t> {0});
	REQUIRE(median_window_runs == 0);

	// An exception thrown by the window callback fails the query; GROUP BY does not run it
	REQUIRE_THROWS_WITH(
	    conn.Execute("SELECT cpp_median_fail(v) OVER (ORDER BY i ROWS 2 PRECEDING) FROM median_t").Drain(),
	    Catch::Contains("cpp window callback failed on purpose"));
	conn.Execute("SELECT cpp_median_fail(v) FROM median_t").Drain();

	// A window init callback needs a window callback
	auto init_only = MakeMedian(conn, "cpp_median_init_only");
	init_only.SetWindowInitCallback(MedianWindowInit);
	REQUIRE_THROWS_WITH(conn.Register(init_only), Catch::Contains("requires a window callback"));
}
