#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: the statistics callback of an aggregate replaces the call site with a call of another
// aggregate on the same arguments.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

idx_t cpp_repl_fast_updates = 0;
std::string cpp_repl_twice_error;

bool CppReplPlanContains(Connection &conn, const std::string &sql, const std::string &needle) {
	auto result = conn.Execute("EXPLAIN " + sql);
	std::string plan;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(1).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			plan += std::string(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	return plan.find(needle) != std::string::npos;
}

int64_t CppReplFirstBigint(QueryResult result) {
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto view = chunk.GetVector(0).GetView();
	return view.Data<int64_t>()[view.SelAt(0)];
}

void CppReplStats(AggregateFunction::StatsInput &input) {
	const auto &target = input.GetUserData<std::string>();
	input.ReplaceCall(target);
	// a call site is replaced at most once
	try {
		input.ReplaceCall(target);
	} catch (std::exception &ex) {
		cpp_repl_twice_error = ex.what();
	}
}

void CppReplSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int64_t));
}

void CppReplInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void CppReplUpdate(AggregateFunction::UpdateInput &input) {
	const auto a = input.GetArg(0).GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		*static_cast<int64_t *>(states[i]) += a.Data<int32_t>()[a.SelAt(i)];
	}
}

void CppReplFastUpdate(AggregateFunction::UpdateInput &input) {
	cpp_repl_fast_updates++;
	CppReplUpdate(input);
}

void CppReplCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

template <class RESULT>
void CppReplFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<RESULT>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = static_cast<RESULT>(*static_cast<const int64_t *>(states[i]));
	}
}

template <class RESULT>
AggregateFunction MakeCppReplSum(Connection &conn, const std::string &name, const std::string &result_type,
                                 void (*update)(AggregateFunction::UpdateInput &)) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName(name)
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType(result_type));
	    })
	    .SetSizeCallback(CppReplSize)
	    .SetInitCallback(CppReplInit)
	    .SetUpdateCallback(update)
	    .SetCombineCallback(CppReplCombine)
	    .SetFinalizeCallback(CppReplFinalize<RESULT>);
	return function;
}

void RegisterCppReplacing(Connection &conn, const std::string &name, const std::string &target) {
	auto function = MakeCppReplSum<int64_t>(conn, name, "BIGINT", CppReplUpdate);
	function.SetStatsCallback(CppReplStats).SetUserData<std::string>(target);
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: the statistics callback replaces an aggregate call site", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("CREATE TABLE cpp_repl_t AS SELECT (i % 10)::INTEGER AS k, i::INTEGER AS v FROM range(5000) r(i)")
	    .Drain();
	auto fast = MakeCppReplSum<int64_t>(conn, "cpp_repl_fast", "BIGINT", CppReplFastUpdate);
	conn.Register(fast);
	auto as_double = MakeCppReplSum<double>(conn, "cpp_repl_double", "DOUBLE", CppReplUpdate);
	conn.Register(as_double);
	RegisterCppReplacing(conn, "cpp_repl_sum", "cpp_repl_fast");
	RegisterCppReplacing(conn, "cpp_repl_wrong_type", "cpp_repl_double");
	RegisterCppReplacing(conn, "cpp_repl_unknown", "cpp_repl_missing");

	REQUIRE(CppReplPlanContains(conn, "SELECT cpp_repl_sum(v) FROM cpp_repl_t", "cpp_repl_fast"));
	cpp_repl_fast_updates = 0;
	REQUIRE(CppReplFirstBigint(conn.Execute("SELECT cpp_repl_sum(v) FROM cpp_repl_t")) == 12497500);
	REQUIRE(cpp_repl_fast_updates > 0);
	REQUIRE(cpp_repl_twice_error.find("already replaced") != std::string::npos);
	REQUIRE(CppReplFirstBigint(conn.Execute("SELECT cpp_repl_sum(DISTINCT k) FROM cpp_repl_t")) == 45);

	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_repl_wrong_type(v) FROM cpp_repl_t").Drain(),
	                    Catch::Contains("returns DOUBLE"));
	REQUIRE_THROWS(conn.Execute("SELECT cpp_repl_unknown(v) FROM cpp_repl_t").Drain());
}
