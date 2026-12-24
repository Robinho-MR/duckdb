#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <atomic>
#include <optional>
#include <string>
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

// ---------------------------------------------------------------------------
// Bind data written from the stats callback. cpp_stats_card(x INTEGER) -> BIGINT binds 1, and its stats callback
// replaces that with 10 * the input cardinality bound + 1, or -1 without a bound; finalize writes the bind data.
// cpp_stats_bind_data(x INTEGER) -> INTEGER has no bind callback, and its stats callback sets 42 for exec to write.
// ---------------------------------------------------------------------------

namespace {

struct DerivedData {
	int64_t value;
	bool operator==(const DerivedData &other) const {
		return value == other.value;
	}
};

void CardBind(AggregateFunction::BindInput &input) {
	input.SetBindData<DerivedData>(DerivedData {1});
}

void CardFinalize(AggregateFunction::FinalizeInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = input.GetBindData<DerivedData>().value;
	}
}

void CardStats(AggregateFunction::StatsInput &input) {
	stats_probe.calls++;
	const auto previous = input.GetBindData<DerivedData>().value;
	const auto max_cardinality = input.GetMaxCardinality();
	// The optimizer may propagate statistics more than once, so the value must not build on itself
	input.SetBindData<DerivedData>(
	    DerivedData {max_cardinality ? static_cast<int64_t>(*max_cardinality) * 10 + (previous > 0 ? 1 : 0) : -1});
	// The callback reads the bind data it set
	stats_probe.arg_count = static_cast<idx_t>(input.GetBindData<DerivedData>().value);
}

void BindDataExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		out[i] = static_cast<int32_t>(input.GetBindData<DerivedData>().value);
	}
}

void BindDataStats(ScalarFunction::StatsInput &input) {
	stats_probe.calls++;
	input.SetBindData<DerivedData>(DerivedData {42});
}

void RegisterDerivedBindData(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto aggregate = AggregateFunction::Create(factory);
	aggregate.SetName("cpp_stats_card")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetBindCallback(CardBind)
	    .SetSizeCallback(AggSize)
	    .SetInitCallback(AggInit)
	    .SetUpdateCallback(AggUpdate)
	    .SetCombineCallback(AggCombine)
	    .SetFinalizeCallback(CardFinalize)
	    .SetStatsCallback(CardStats);
	conn.Register(aggregate);

	const auto integer = factory.ParseType("INTEGER");
	auto scalar = ScalarFunction::Create(factory);
	scalar.SetName("cpp_stats_bind_data").SetExecCallback(BindDataExec).SetStatsCallback(BindDataStats);
	scalar.GetSignature().AddParameter("x", integer).SetReturnType(integer);
	conn.Register(scalar);
}

} // namespace

namespace {

// cpp_stats_identity(x INTEGER) -> INTEGER: 7 in every row, but its stats callback replaces the call with x.
bool replace_out_of_range_refused = false;

void ReplaceStats(ScalarFunction::StatsInput &input) {
	try {
		input.ReplaceWithArgument(1);
	} catch (const InvalidInputException &) {
		replace_out_of_range_refused = true;
	}
	input.ReplaceWithArgument(0);
}

} // namespace

TEST_CASE("Stable C++API: stats callbacks replace the bind data", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	CreateTables(conn);
	RegisterDerivedBindData(conn);

	// A table of three rows bounds the input, of every group too
	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT cpp_stats_card(i) FROM t") == 31);
	REQUIRE(stats_probe.calls > 0);
	REQUIRE(stats_probe.arg_count == 31);
	REQUIRE(CountOf(conn, "SELECT max(c) FROM (SELECT cpp_stats_card(i) AS c FROM t GROUP BY i % 2)") == 31);
	// A table function without a cardinality gives no bound
	RegisterPair(conn, "cpp_stats_card_source", StatsMode {});
	REQUIRE(CountOf(conn, "SELECT cpp_stats_card(a) FROM cpp_stats_card_source()") == -1);

	// The scalar has no bind callback; exec reads what the stats callback set
	stats_probe = {};
	REQUIRE(CountOf(conn, "SELECT sum(cpp_stats_bind_data(i))::BIGINT FROM t") == 126);
	REQUIRE(stats_probe.calls > 0);
}

TEST_CASE("Stable C++API: scalar stats callback replaces the call with an argument", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	const auto integer = conn.GetFactory().ParseType("INTEGER");
	auto function = ScalarFunction::Create(conn.GetFactory());
	function.SetName("cpp_stats_identity")
	    .SetExecCallback(SevenExec)
	    .SetStatsCallback(ReplaceStats)
	    .SetUserData<StatsMode>(StatsMode {});
	function.GetSignature().AddParameter("x", integer).SetReturnType(integer);
	conn.Register(function);
	conn.Execute("CREATE TABLE t AS SELECT range::INTEGER AS i FROM range(3)").Drain();

	replace_out_of_range_refused = false;
	REQUIRE(CountOf(conn, "SELECT sum(cpp_stats_identity(i))::BIGINT FROM t") == 3);
	REQUIRE(replace_out_of_range_refused);
	std::string plan;
	auto result = conn.Execute("EXPLAIN SELECT cpp_stats_identity(i) FROM t");
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(1).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			plan += std::string(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	REQUIRE(plan.find("cpp_stats_identity") == std::string::npos);
}

// ---------------------------------------------------------------------------
// cpp_prune_lt(x BIGINT, c BIGINT) -> BOOLEAN: x < c. Its stats callback proves the result from the bounds, which
// also prunes row groups: the exec callback counts the rows it evaluates.
// ---------------------------------------------------------------------------

namespace {

std::atomic<idx_t> prune_rows {0};
constexpr idx_t PRUNE_ROWS = 4 * 122880;

void PruneExec(ScalarFunction::ExecInput &input) {
	const auto count = input.GetRowCount();
	auto x = input.GetArg(0).GetView();
	auto c = input.GetArg(1).GetView();
	auto *out = input.GetResult().GetDataMutable<bool>();
	for (idx_t i = 0; i < count; i++) {
		out[i] = x.Data<int64_t>()[x.SelAt(i)] < c.Data<int64_t>()[c.SelAt(i)];
	}
	prune_rows += count;
}

//! The field `name` of statistics read as a value, if present
std::optional<int64_t> PruneBound(const Stats &stats, const std::string &name) {
	const auto value = stats.GetValue();
	const auto type = value.GetLogicalType();
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		if (type.GetStructChildName(i) == name) {
			return value.GetChild(i).Get<int64_t>();
		}
	}
	return std::nullopt;
}

void PruneStats(ScalarFunction::StatsInput &input) {
	auto x = input.GetArgStats(0);
	auto c = input.GetArgStats(1);
	if (x.CanHaveNull() || c.CanHaveNull()) {
		return;
	}
	auto x_min = PruneBound(x, "min");
	auto x_max = PruneBound(x, "max");
	auto c_min = PruneBound(c, "min");
	auto c_max = PruneBound(c, "max");
	if (!x_min || !x_max || !c_min || !c_max) {
		return;
	}
	std::optional<bool> only;
	if (*x_max < *c_min) {
		only = true;
	} else if (*x_min >= *c_max) {
		only = false;
	}
	if (!only) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, *only));
	fields.emplace_back("max", Value::Create(factory, *only));
	fields.emplace_back("has_null", Value::Create(factory, false));
	input.GetResultStats().SetValue(Value::CreateStruct(factory, fields));
}

} // namespace

TEST_CASE("Stable C++API: a BOOLEAN function's stats callback prunes row groups", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	const auto bigint = conn.GetFactory().ParseType("BIGINT");
	auto function = ScalarFunction::Create(conn.GetFactory());
	function.SetName("cpp_prune_lt")
	    .SetExecCallback(PruneExec)
	    .SetStatsCallback(PruneStats)
	    .SetFallibility(FunctionFallibility::INFALLIBLE);
	function.GetSignature()
	    .AddParameter("x", bigint)
	    .AddParameter("c", bigint)
	    .SetReturnType(conn.GetFactory().ParseType("BOOLEAN"));
	conn.Register(function);
	conn.Execute("CREATE TABLE r AS SELECT range AS i FROM range(" + std::to_string(PRUNE_ROWS) + ")").Drain();
	conn.Execute("SET disabled_optimizers = 'statistics_propagation'").Drain();

	prune_rows = 0;
	REQUIRE(CountOf(conn, "SELECT count(*) FROM r WHERE cpp_prune_lt(i, 1000)") == 1000);
	REQUIRE(prune_rows.load() > 0);
	REQUIRE(prune_rows.load() < PRUNE_ROWS);

	REQUIRE(CountOf(conn, "SELECT count(*) FROM r WHERE NOT cpp_prune_lt(i, 1000)") == int64_t(PRUNE_ROWS - 1000));
}
