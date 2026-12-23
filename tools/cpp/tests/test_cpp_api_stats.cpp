#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <atomic>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: stats callbacks and Stats. The functions here produce data their stats callback denies: a
// query filtering on the denied kind of value returns a wrong count exactly when the optimizer acted on the
// guarantee, which makes the callback's effect observable. A callback that leaves the result untouched gets the
// correct count.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// What a stats callback does to the result statistics, planted as user data.
struct StatsMode {
	bool set_null = false;
	bool can_have_null = true;
	bool set_valid = false;
	bool can_have_valid = true;
	// Scalar exec only: write NULL instead of 7 into every row
	bool write_nulls = false;
};

// What the last stats callback saw, latched for the test to assert after the query.
struct StatsProbe {
	int calls = 0;
	idx_t arg_count = 0;
	bool arg_can_have_null = false;
	bool arg_can_have_valid = false;
	bool arg_write_refused = false;
	bool result_can_have_null = false;
	bool result_can_have_valid = false;
	idx_t column_index = 0;
};
StatsProbe stats_probe;

int64_t CountOf(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto view = chunk.GetVector(0).GetView();
	return view.Data<int64_t>()[view.SelAt(0)];
}

void ApplyMode(Stats result, const StatsMode &mode) {
	if (mode.set_null) {
		result.SetCanHaveNull(mode.can_have_null);
	}
	if (mode.set_valid) {
		result.SetCanHaveValid(mode.can_have_valid);
	}
	stats_probe.result_can_have_null = result.CanHaveNull();
	stats_probe.result_can_have_valid = result.CanHaveValid();
}

void ProbeArg(Stats arg) {
	stats_probe.arg_can_have_null = arg.CanHaveNull();
	stats_probe.arg_can_have_valid = arg.CanHaveValid();
	try {
		arg.SetCanHaveNull(false);
	} catch (const InvalidInputException &) {
		stats_probe.arg_write_refused = true;
	}
}

// ---------------------------------------------------------------------------
// cpp_stats_scalar(x INTEGER) -> INTEGER: 7 (or NULL) in every row.
// ---------------------------------------------------------------------------

void SevenExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	const auto count = input.GetRowCount();
	for (idx_t i = 0; i < count; i++) {
		out[i] = 7;
	}
	if (input.GetUserData<StatsMode>().write_nulls) {
		result.GetValidityMutable().SetAllInvalid(count);
	}
}

void ScalarStats(ScalarFunction::StatsInput &input) {
	stats_probe.calls++;
	stats_probe.arg_count = input.GetArgCount();
	ProbeArg(input.GetArgStats(0));
	ApplyMode(input.GetResultStats(), input.GetUserData<StatsMode>());
}

void RegisterScalar(Connection &conn, const std::string &name, const StatsMode &mode) {
	const auto integer = conn.GetFactory().ParseType("INTEGER");
	auto function = ScalarFunction::Create(conn.GetFactory());
	function.SetName(name).SetExecCallback(SevenExec).SetStatsCallback(ScalarStats).SetUserData<StatsMode>(mode);
	function.GetSignature().AddParameter("x", integer).SetReturnType(integer);
	conn.Register(function);
}

// ---------------------------------------------------------------------------
// cpp_stats_agg(x INTEGER) -> BIGINT: finalizes every group to 7.
// ---------------------------------------------------------------------------

void AggSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int64_t));
}
void AggInit(AggregateFunction::InitInput &) {
}
void AggUpdate(AggregateFunction::UpdateInput &) {
}
void AggCombine(AggregateFunction::CombineInput &) {
}
void AggFinalize(AggregateFunction::FinalizeInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = 7;
	}
}

void AggStats(AggregateFunction::StatsInput &input) {
	stats_probe.calls++;
	stats_probe.arg_count = input.GetArgCount();
	ProbeArg(input.GetArgStats(0));
	ApplyMode(input.GetResultStats(), input.GetUserData<StatsMode>());
}

void RegisterAggregate(Connection &conn, const std::string &name, const StatsMode &mode) {
	auto function = AggregateFunction::Create(conn.GetFactory());
	function.SetName(name)
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", conn.GetFactory().ParseType("INTEGER"))
		        .SetReturnType(conn.GetFactory().ParseType("BIGINT"));
	    })
	    .SetSizeCallback(AggSize)
	    .SetInitCallback(AggInit)
	    .SetUpdateCallback(AggUpdate)
	    .SetCombineCallback(AggCombine)
	    .SetFinalizeCallback(AggFinalize)
	    .SetStatsCallback(AggStats)
	    .SetUserData<StatsMode>(mode);
	conn.Register(function);
}

// ---------------------------------------------------------------------------
// cpp_stats_pair(): INTEGER columns "a" and "b", three rows of 7, one per batch so any vector size fits. The stats
// callback applies the mode to "b" only.
// ---------------------------------------------------------------------------

struct PairGlobal {
	idx_t produced = 0;
};

void PairBind(TableFunction::BindInput &input) {
	const auto integer = input.GetContext().GetFactory().ParseType("INTEGER");
	input.AddResultColumn("a", integer);
	input.AddResultColumn("b", integer);
}

void PairInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<PairGlobal>();
}

void PairExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<PairGlobal>();
	const idx_t produced = global.produced < 3 ? 1 : 0;
	global.produced += produced;
	auto chunk = input.GetOutputChunk();
	for (idx_t col = 0; col < 2; col++) {
		auto *out = chunk.GetVector(col).GetDataMutable<int32_t>();
		for (idx_t i = 0; i < produced; i++) {
			out[i] = 7;
		}
	}
	// The first vector's size is the batch's row count; 0 ends the scan.
	chunk.GetVector(0).SetSize(produced);
}

void PairStats(TableFunction::StatsInput &input) {
	stats_probe.calls++;
	const auto column = input.GetColumnIndex();
	if (column == 1) {
		stats_probe.column_index = column;
		ApplyMode(input.GetResultStats(), input.GetUserData<StatsMode>());
	}
}

void RegisterPair(Connection &conn, const std::string &name, const StatsMode &mode) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName(name)
	    .SetBindCallback(PairBind)
	    .SetInitGlobalCallback(PairInitGlobal)
	    .SetExecCallback(PairExec)
	    .SetStatsCallback(PairStats)
	    .SetUserData<StatsMode>(mode);
	conn.Register(function);
}

void PairValueStats(TableFunction::StatsInput &input) {
	if (input.GetColumnIndex() != 1) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	auto stats = input.GetResultStats();
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, int32_t(20)));
	fields.emplace_back("max", Value::Create(factory, int32_t(30)));
	fields.emplace_back("has_null", Value::Create(factory, false));
	stats.SetValue(Value::CreateStruct(factory, fields));
	// What was set can be read back
	const auto value = stats.GetValue();
	REQUIRE(value.GetChildCount() >= 3);
	REQUIRE(!stats.CanHaveNull());
}

void RegisterPairValue(Connection &conn, const std::string &name) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName(name)
	    .SetBindCallback(PairBind)
	    .SetInitGlobalCallback(PairInitGlobal)
	    .SetExecCallback(PairExec)
	    .SetStatsCallback(PairValueStats);
	conn.Register(function);
}

// The statistics of an INTEGER column in [min, max] without NULLs, owned by the caller
Stats IntegerStats(Factory &factory, int32_t min, int32_t max) {
	auto stats = Stats::Create(factory, factory.ParseType("INTEGER"));
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, min));
	fields.emplace_back("max", Value::Create(factory, max));
	fields.emplace_back("has_null", Value::Create(factory, false));
	stats.SetValue(Value::CreateStruct(factory, fields));
	return stats;
}

// Combines [20, 25] and [22, 30] into [20, 30] for "b", built by the function and copied into the result
void PairOwnedStats(TableFunction::StatsInput &input) {
	if (input.GetColumnIndex() != 1) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	auto fresh = Stats::Create(factory, factory.ParseType("INTEGER"));
	REQUIRE(fresh.CanHaveNull());
	REQUIRE(fresh.CanHaveValid());
	auto combined = IntegerStats(factory, 20, 25);
	combined.Merge(IntegerStats(factory, 22, 30));
	// Moved statistics stay owned by the target
	auto moved = std::move(combined);
	REQUIRE_THROWS_WITH(moved.Merge(Stats::Create(factory, factory.ParseType("VARCHAR"))),
	                    Catch::Contains("cannot merge statistics of type VARCHAR"));
	input.GetResultStats().Assign(moved);
	REQUIRE(!input.GetResultStats().CanHaveNull());
}

void RegisterPairOwned(Connection &conn, const std::string &name) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName(name)
	    .SetBindCallback(PairBind)
	    .SetInitGlobalCallback(PairInitGlobal)
	    .SetExecCallback(PairExec)
	    .SetStatsCallback(PairOwnedStats);
	conn.Register(function);
}

// What checking the offered predicates against [20, 30] decided
std::vector<FilterPropagateResult> check_results;
bool check_type_mismatch_refused = false;

void PairCheckPushdown(TableFunction::FilterPushdownInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto stats = IntegerStats(factory, 20, 30);
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto filter = input.GetFilter(i);
		check_results.push_back(filter.CheckStatistics(input.GetContext(), stats));
		auto text = Stats::Create(factory, factory.ParseType("VARCHAR"));
		REQUIRE_THROWS_WITH(filter.CheckStatistics(input.GetContext(), text),
		                    Catch::Contains("the statistics are of type VARCHAR"));
		check_type_mismatch_refused = true;
	}
}

void RegisterPairCheck(Connection &conn, const std::string &name) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName(name)
	    .SetBindCallback(PairBind)
	    .SetInitGlobalCallback(PairInitGlobal)
	    .SetExecCallback(PairExec)
	    .SetFilterPushdownCallback(PairCheckPushdown);
	conn.Register(function);
}

// Tables whose column statistics the engine knows from storage: "t" has no NULLs, "tn" has one.
void CreateTables(Connection &conn) {
	conn.Execute("CREATE TABLE t AS SELECT range::INTEGER AS i FROM range(3)").Drain();
	conn.Execute("CREATE TABLE tn(i INTEGER)").Drain();
	conn.Execute("INSERT INTO tn VALUES (1), (NULL), (3)").Drain();
}

} // namespace

TEST_CASE("Stable C++API: scalar stats callback narrows the result", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	CreateTables(conn);

	StatsMode no_null;
	no_null.set_null = true;
	no_null.can_have_null = false;
	no_null.write_nulls = true;
	RegisterScalar(conn, "cpp_stats_no_null", no_null);

	StatsMode all_null;
	all_null.set_valid = true;
	all_null.can_have_valid = false;
	RegisterScalar(conn, "cpp_stats_all_null", all_null);

	StatsMode untouched;
	untouched.write_nulls = true;
	RegisterScalar(conn, "cpp_stats_untouched", untouched);

	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM t WHERE cpp_stats_no_null(i) IS NULL") == 0);
	REQUIRE(stats_probe.calls > 0);
	REQUIRE(stats_probe.arg_count == 1);
	REQUIRE(!stats_probe.arg_can_have_null);
	REQUIRE(stats_probe.arg_can_have_valid);
	REQUIRE(stats_probe.arg_write_refused);
	REQUIRE(!stats_probe.result_can_have_null);

	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM t WHERE cpp_stats_all_null(i) IS NOT NULL") == 0);
	REQUIRE(!stats_probe.result_can_have_valid);

	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM tn WHERE cpp_stats_untouched(i) IS NULL") == 3);
	REQUIRE(stats_probe.calls > 0);
	REQUIRE(stats_probe.arg_can_have_null);
	REQUIRE(stats_probe.result_can_have_null);
	REQUIRE(stats_probe.result_can_have_valid);
}

namespace {

// cpp_stats_abc(x INTEGER) -> VARCHAR: 'abc' in every row, while the stats callback bounds the result by 'ab'
struct AbcMode {
	AbcMode(bool exact_p, Factory &factory_p) : exact(exact_p), factory(factory_p) {
	}
	bool exact;
	// the connection's, which outlives the queries
	Factory &factory;
};

void AbcExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		result.AssignString(i, "abc");
	}
}

void AbcStats(ScalarFunction::StatsInput &input) {
	auto &mode = input.GetUserData<AbcMode>();
	auto &factory = mode.factory;
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, varchar_t("a")));
	fields.emplace_back("max", Value::Create(factory, varchar_t("ab")));
	if (mode.exact) {
		fields.emplace_back("max_exact", Value::Create(factory, true));
	}
	auto stats = input.GetResultStats();
	stats.SetValue(Value::CreateStruct(factory, fields));
	stats_probe.calls++;
}

void RegisterAbc(Connection &conn, const std::string &name, bool exact) {
	auto &factory = conn.GetFactory();
	auto function = ScalarFunction::Create(factory);
	function.SetName(name).SetExecCallback(AbcExec).SetStatsCallback(AbcStats).SetUserData<AbcMode>(exact, factory);
	function.GetSignature().AddParameter("x", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: an exact string bound rules out its extensions", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	CreateTables(conn);
	RegisterAbc(conn, "cpp_stats_abc_exact", true);
	RegisterAbc(conn, "cpp_stats_abc_truncated", false);

	// The exact maximum 'ab' lies below 'abc': the optimizer drops every row
	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM t WHERE cpp_stats_abc_exact(i) = 'abc'") == 0);
	REQUIRE(stats_probe.calls > 0);
	// A truncated maximum 'ab' bounds 'abc' too: the rows stay
	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM t WHERE cpp_stats_abc_truncated(i) = 'abc'") == 3);
	REQUIRE(stats_probe.calls > 0);
}

TEST_CASE("Stable C++API: aggregate stats callback narrows the result", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	CreateTables(conn);

	StatsMode all_null;
	all_null.set_valid = true;
	all_null.can_have_valid = false;
	RegisterAggregate(conn, "cpp_stats_agg_all_null", all_null);
	RegisterAggregate(conn, "cpp_stats_agg_untouched", StatsMode {});

	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM (SELECT cpp_stats_agg_all_null(i) AS a FROM t) WHERE a IS NOT NULL") ==
	        0);
	REQUIRE(stats_probe.calls > 0);
	REQUIRE(!stats_probe.result_can_have_valid);

	stats_probe = {};
	REQUIRE(CountOf(conn,
	                "SELECT count(*) FROM (SELECT cpp_stats_agg_untouched(i) AS a FROM tn) WHERE a IS NOT NULL") == 1);
	REQUIRE(stats_probe.arg_count == 1);
	REQUIRE(stats_probe.arg_can_have_null);
	REQUIRE(stats_probe.arg_write_refused);
}

TEST_CASE("Stable C++API: table stats callback narrows a column", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	StatsMode all_null;
	all_null.set_valid = true;
	all_null.can_have_valid = false;
	RegisterPair(conn, "cpp_stats_pair", all_null);
	RegisterPair(conn, "cpp_stats_pair_untouched", StatsMode {});

	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair() WHERE b IS NOT NULL") == 0);
	REQUIRE(stats_probe.calls > 0);
	REQUIRE(stats_probe.column_index == 1);
	REQUIRE(!stats_probe.result_can_have_valid);

	// Column "a" is described as unknown, so its filter is evaluated
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair() WHERE a IS NOT NULL") == 3);
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_untouched() WHERE b IS NOT NULL") == 3);
}

TEST_CASE("Stable C++API: table stats callback sets min and max from a value", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterPairValue(conn, "cpp_stats_pair_value");

	// "b" is declared to lie in [20, 30], so a filter outside the range is pruned although the rows hold 7
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_value() WHERE b < 10") == 0);
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_value() WHERE b > 100") == 0);
	// "a" is unknown, so its filter is evaluated
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_value() WHERE a < 10") == 3);
}

TEST_CASE("Stable C++API: statistics built by a table function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterPairOwned(conn, "cpp_stats_pair_owned");

	// "b" is declared to lie in [20, 30], merged from two parts, so filters outside the range are pruned
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_owned() WHERE b < 20") == 0);
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_owned() WHERE b > 30") == 0);
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_owned() WHERE b IS NULL") == 0);
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_owned() WHERE a < 10") == 3);
}

TEST_CASE("Stable C++API: a pushed-down predicate checked against statistics", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterPairCheck(conn, "cpp_stats_pair_check");

	auto check = [&](const std::string &predicate) {
		check_results.clear();
		check_type_mismatch_refused = false;
		// The function applies no filter: the engine applies them all to the rows of 7
		CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_check() WHERE " + predicate);
		REQUIRE(!check_results.empty());
		REQUIRE(check_type_mismatch_refused);
		return check_results.back();
	};
	REQUIRE(check("b < 10") == FilterPropagateResult::ALWAYS_FALSE);
	REQUIRE(check("b > 40") == FilterPropagateResult::ALWAYS_FALSE);
	REQUIRE(check("b = 25") == FilterPropagateResult::NO_PRUNING_POSSIBLE);
	REQUIRE(check("b >= 0") == FilterPropagateResult::ALWAYS_TRUE);
	// The engine still applies the predicates, whatever the statistics of the function said
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_check() WHERE b < 10") == 3);
	REQUIRE(CountOf(conn, "SELECT count(*) FROM cpp_stats_pair_check() WHERE b > 40") == 0);
}

// ---------------------------------------------------------------------------
// cpp_scan_filter(): "payload" VARCHAR and "k" BIGINT, 10 batches of 100 rows with k = 0..999. The global init keeps
// the predicates of the scan, and exec skips a batch whose bounds of "k" they rule out.
// ---------------------------------------------------------------------------

namespace {

constexpr idx_t SF_BATCHES = 10;
constexpr idx_t SF_BATCH_ROWS = 100;

struct SfPredicate {
	Expression expression;
	idx_t column;
};

struct SfScan {
	SfScan(std::vector<SfPredicate> predicates_p, std::vector<idx_t> columns_p)
	    : predicates(std::move(predicates_p)), columns(std::move(columns_p)) {
	}
	std::atomic<idx_t> next_batch {0};
	std::vector<SfPredicate> predicates;
	std::vector<idx_t> columns;
};

std::atomic<idx_t> sf_batches_read {0};
std::atomic<idx_t> sf_filters_seen {0};

void SfBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	input.AddResultColumn("payload", factory.ParseType("VARCHAR"));
	input.AddResultColumn("k", factory.ParseType("BIGINT"));
}

void SfInitGlobal(TableFunction::InitGlobalInput &input) {
	std::vector<idx_t> columns;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		columns.push_back(input.GetColumnIndex(i));
	}
	std::vector<SfPredicate> predicates;
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		idx_t column = 0;
		auto expression = input.GetFilter(i, column);
		predicates.push_back({std::move(expression), column});
		sf_filters_seen++;
	}
	REQUIRE_THROWS_WITH(
	    [&]() {
		    idx_t column = 0;
		    input.GetFilter(input.GetFilterCount(), column);
	    }(),
	    Catch::Contains("out of bounds"));
	input.SetGlobalState<SfScan>(std::move(predicates), std::move(columns));
	input.SetMaxThreads(4);
}

Stats BigintStats(Factory &factory, int64_t min, int64_t max) {
	auto stats = Stats::Create(factory, factory.ParseType("BIGINT"));
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, min));
	fields.emplace_back("max", Value::Create(factory, max));
	fields.emplace_back("has_null", Value::Create(factory, false));
	stats.SetValue(Value::CreateStruct(factory, fields));
	return stats;
}

bool SfRuledOut(Context &context, const SfScan &scan, idx_t batch) {
	const auto first = static_cast<int64_t>(batch * SF_BATCH_ROWS);
	for (auto &predicate : scan.predicates) {
		if (scan.columns[predicate.column] != 1) {
			continue;
		}
		auto stats = BigintStats(context.GetFactory(), first, first + static_cast<int64_t>(SF_BATCH_ROWS) - 1);
		auto result = predicate.expression.CheckStatistics(context, stats);
		if (result == FilterPropagateResult::ALWAYS_FALSE || result == FilterPropagateResult::FALSE_OR_NULL) {
			return true;
		}
	}
	return false;
}

void SfExec(TableFunction::ExecInput &input) {
	auto &scan = input.GetGlobalState<SfScan>();
	auto chunk = input.GetOutputChunk();
	while (true) {
		auto batch = scan.next_batch++;
		if (batch >= SF_BATCHES) {
			chunk.GetVector(0).SetSize(0);
			return;
		}
		if (SfRuledOut(input.GetContext(), scan, batch)) {
			continue;
		}
		sf_batches_read++;
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			auto vec = chunk.GetVector(i);
			const auto column = input.GetColumnIndex(i);
			for (idx_t row = 0; row < SF_BATCH_ROWS; row++) {
				const auto k = static_cast<int64_t>(batch * SF_BATCH_ROWS + row);
				if (column == 0) {
					vec.AssignString(row, "p" + std::to_string(k));
				} else {
					vec.GetDataMutable<int64_t>()[row] = k;
				}
			}
			vec.SetSize(SF_BATCH_ROWS);
		}
		return;
	}
}

void SfPushdown(TableFunction::FilterPushdownInput &) {
}

void RegisterScanFilter(Connection &conn, const std::string &name, bool projection_pushdown) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName(name)
	    .SetBindCallback(SfBind)
	    .SetInitGlobalCallback(SfInitGlobal)
	    .SetExecCallback(SfExec)
	    .SetFilterPushdownCallback(SfPushdown)
	    .SetProjectionPushdown(projection_pushdown);
	conn.Register(function);
}

void ResetScanFilter() {
	sf_batches_read = 0;
	sf_filters_seen = 0;
}

} // namespace

TEST_CASE("Stable C++API: the global init keeps the predicates of the scan", "[cpp_api][scan_filters]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 4").Drain();
	RegisterScanFilter(conn, "cpp_scan_filter", true);
	RegisterScanFilter(conn, "cpp_scan_filter_no_projection", false);

	// The predicate on "k" rules out every batch but the last, which the function skips
	ResetScanFilter();
	REQUIRE(CountOf(conn, "SELECT count(payload) FROM cpp_scan_filter() WHERE k >= 950") == 50);
	REQUIRE(sf_filters_seen >= 1);
	REQUIRE(sf_batches_read == 1);

	// The column of a predicate is its position in the scan's column list
	ResetScanFilter();
	REQUIRE(CountOf(conn, "SELECT count(k) FROM cpp_scan_filter() WHERE k < 100 AND payload IS NOT NULL") == 100);
	REQUIRE(sf_batches_read == 1);

	// Without predicates every batch is read
	ResetScanFilter();
	REQUIRE(CountOf(conn, "SELECT count(k) FROM cpp_scan_filter()") == 1000);
	REQUIRE(sf_filters_seen == 0);
	REQUIRE(sf_batches_read == SF_BATCHES);

	// The engine applies every predicate to what the function produces, whatever it skipped
	ResetScanFilter();
	REQUIRE(CountOf(conn, "SELECT count(k) FROM cpp_scan_filter() WHERE k % 2 = 0 AND k >= 900") == 50);

	// Without projection pushdown the function gets no predicates, and the engine applies them all
	ResetScanFilter();
	REQUIRE(CountOf(conn, "SELECT count(k) FROM cpp_scan_filter_no_projection() WHERE k >= 950") == 50);
	REQUIRE(sf_filters_seen == 0);
	REQUIRE(sf_batches_read == SF_BATCHES);
}
