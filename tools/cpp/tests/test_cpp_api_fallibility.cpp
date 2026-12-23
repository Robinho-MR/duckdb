#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: the fallibility of a call site, set at bind time (scalar and aggregate) and from statistics
// (aggregate). GROUP BY k ORDER BY k LIMIT n only becomes a top-key filter below the aggregate when no aggregate
// function and no expression above it can throw, so the plan shows the fallibility of a call.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

bool FallCppPlanHasTopKeyFilter(Connection &conn, const std::string &select) {
	auto result = conn.Execute("EXPLAIN SELECT k, " + select + " FROM fall_cpp_t GROUP BY k ORDER BY k LIMIT 3");
	std::string plan;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(1).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			plan += std::string(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	return plan.find("Top Key Filter") != std::string::npos;
}

int64_t FallCppFirstBigint(QueryResult result) {
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto view = chunk.GetVector(0).GetView();
	return view.Data<int64_t>()[view.SelAt(0)];
}

Connection FallCppConnect(Instance &db) {
	auto conn = db.Connect();
	conn.Execute("CREATE TABLE fall_cpp_t AS SELECT ((i * 37) % 1000)::INTEGER AS k, i::INTEGER AS v FROM range(5000) "
	             "r(i)")
	    .Drain();
	return conn;
}

// cpp_fall_scalar(x, mode): x. A constant mode 'safe' makes the call infallible, 'unsafe' fallible.
void FallCppScalarBind(ScalarFunction::BindInput &input) {
	auto mode = input.TryGetConstantArgument(1);
	if (!mode || mode->IsNull()) {
		return;
	}
	auto text = std::string(mode->Get<varchar_t>().view());
	if (text == "safe") {
		input.SetFallibility(FunctionFallibility::INFALLIBLE);
	} else if (text == "unsafe") {
		input.SetFallibility(FunctionFallibility::FALLIBLE);
	}
}

void FallCppScalarExec(ScalarFunction::ExecInput &input) {
	ScalarExecutor::Execute<int32_t, int32_t, std::string_view>(input, [](int32_t x, std::string_view) { return x; });
}

// cpp_fall_sum_<mode>(x) -> BIGINT, registered fallible
enum class FallCppMode { REGISTERED, BIND_INFALLIBLE, STATS_INFALLIBLE, STATS_OVERRIDES_BIND };

void FallCppSumBind(AggregateFunction::BindInput &input) {
	auto mode = input.GetUserData<FallCppMode>();
	if (mode == FallCppMode::BIND_INFALLIBLE || mode == FallCppMode::STATS_OVERRIDES_BIND) {
		input.SetFallibility(FunctionFallibility::INFALLIBLE);
	}
}

void FallCppSumStats(AggregateFunction::StatsInput &input) {
	auto mode = input.GetUserData<FallCppMode>();
	if (mode == FallCppMode::STATS_INFALLIBLE) {
		input.SetFallibility(FunctionFallibility::INFALLIBLE);
	} else if (mode == FallCppMode::STATS_OVERRIDES_BIND) {
		input.SetFallibility(FunctionFallibility::FALLIBLE);
	}
}

void FallCppSumSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int64_t));
}

void FallCppSumInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void FallCppSumUpdate(AggregateFunction::UpdateInput &input) {
	const auto a = input.GetArg(0).GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		*static_cast<int64_t *>(states[i]) += a.Data<int32_t>()[a.SelAt(i)];
	}
}

void FallCppSumCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void FallCppSumFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

void RegisterFallCppSum(Connection &conn, const std::string &name, FallCppMode mode) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName(name)
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetBindCallback(FallCppSumBind)
	    .SetStatsCallback(FallCppSumStats)
	    .SetSizeCallback(FallCppSumSize)
	    .SetInitCallback(FallCppSumInit)
	    .SetUpdateCallback(FallCppSumUpdate)
	    .SetCombineCallback(FallCppSumCombine)
	    .SetFinalizeCallback(FallCppSumFinalize)
	    .SetUserData<FallCppMode>(mode);
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: a constant argument sets the fallibility of a scalar call", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = FallCppConnect(db);
	auto &factory = conn.GetFactory();
	auto function = ScalarFunction::Create(factory);
	function.SetName("cpp_fall_scalar")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("INTEGER"))
		        .AddParameter("mode", factory.ParseType("VARCHAR"))
		        .SetReturnType(factory.ParseType("INTEGER"));
	    })
	    .SetBindCallback(FallCppScalarBind)
	    .SetExecCallback(FallCppScalarExec);
	conn.Register(function);

	REQUIRE(FallCppPlanHasTopKeyFilter(conn, "count(*)"));
	REQUIRE(FallCppPlanHasTopKeyFilter(conn, "count(*), cpp_fall_scalar(k, 'safe')"));
	REQUIRE_FALSE(FallCppPlanHasTopKeyFilter(conn, "count(*), cpp_fall_scalar(k, 'unsafe')"));
	REQUIRE_FALSE(FallCppPlanHasTopKeyFilter(conn, "count(*), cpp_fall_scalar(k, 'other')"));
	REQUIRE(FallCppFirstBigint(conn.Execute("SELECT cpp_fall_scalar(41, 'safe')::BIGINT")) == 41);
}

TEST_CASE("Stable C++API: the fallibility of an aggregate call site from its bind and its statistics", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = FallCppConnect(db);
	RegisterFallCppSum(conn, "cpp_fall_sum_registered", FallCppMode::REGISTERED);
	RegisterFallCppSum(conn, "cpp_fall_sum_bind", FallCppMode::BIND_INFALLIBLE);
	RegisterFallCppSum(conn, "cpp_fall_sum_stats", FallCppMode::STATS_INFALLIBLE);
	RegisterFallCppSum(conn, "cpp_fall_sum_override", FallCppMode::STATS_OVERRIDES_BIND);

	REQUIRE(FallCppPlanHasTopKeyFilter(conn, "sum(v)"));
	REQUIRE_FALSE(FallCppPlanHasTopKeyFilter(conn, "cpp_fall_sum_registered(v)"));
	REQUIRE(FallCppPlanHasTopKeyFilter(conn, "cpp_fall_sum_bind(v)"));
	REQUIRE(FallCppPlanHasTopKeyFilter(conn, "cpp_fall_sum_stats(v)"));
	REQUIRE_FALSE(FallCppPlanHasTopKeyFilter(conn, "cpp_fall_sum_override(v)"));
	REQUIRE(FallCppFirstBigint(conn.Execute("SELECT cpp_fall_sum_stats(v) FROM fall_cpp_t")) == 12497500);
}
