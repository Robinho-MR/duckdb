#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: wildcard parameter types, which a call resolves to the
// type of its argument.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::vector<int32_t> CollectWildcardInts(QueryResult result) {
	std::vector<int32_t> out;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			REQUIRE(view.IsValid(i));
			out.push_back(view.Data<int32_t>()[view.SelAt(i)]);
		}
	}
	return out;
}

template <int32_t VALUE>
void ConstantExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		out[i] = VALUE;
	}
}

// The type the aggregate bind saw for its wildcard argument.
std::string bound_arg_type;

void CountBind(AggregateFunction::BindInput &input) {
	bound_arg_type = input.GetArgType(0).ToText();
}

void CountSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int64_t));
}

void CountInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void CountUpdate(AggregateFunction::UpdateInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		*static_cast<int64_t *>(states[i]) += 1;
	}
}

void CountCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void CountFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

std::string AnswerQuery(PragmaFunction::QueryInput &) {
	return "SELECT 42";
}

} // namespace

TEST_CASE("Stable C++API: wildcard type construction", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto decimal = factory.CreateWildcardType(LogicalTypeId::DECIMAL);
	REQUIRE(decimal.GetTypeId() == LogicalTypeId::DECIMAL);
	REQUIRE(factory.CreateWildcardType(LogicalTypeId::STRUCT).GetTypeId() == LogicalTypeId::STRUCT);
	REQUIRE_THROWS_MATCHES(factory.CreateWildcardType(LogicalTypeId::INTEGER), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	REQUIRE_THROWS_MATCHES(factory.CreateWildcardType(LogicalTypeId::LIST), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	REQUIRE_THROWS_MATCHES(Value::CreateNull(factory, decimal), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
}

TEST_CASE("Stable C++API: scalar overloads with a wildcard parameter", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto integer = factory.ParseType("INTEGER");

	auto as_double = ScalarFunction::Create(factory);
	as_double.SetName("cpp_wildcard_pick").SetExecCallback(ConstantExec<1>);
	as_double.GetSignature().AddParameter("a", factory.ParseType("DOUBLE")).SetReturnType(integer);
	conn.Register(as_double);

	auto as_decimal = ScalarFunction::Create(factory);
	as_decimal.SetName("cpp_wildcard_pick").SetExecCallback(ConstantExec<2>);
	as_decimal.GetSignature()
	    .AddParameter("a", factory.CreateWildcardType(LogicalTypeId::DECIMAL))
	    .SetReturnType(integer);
	conn.Register(as_decimal);

	REQUIRE(CollectWildcardInts(conn.Execute("SELECT cpp_wildcard_pick(1.5)")) == std::vector<int32_t> {2});
	REQUIRE(CollectWildcardInts(conn.Execute("SELECT cpp_wildcard_pick(12.5::DECIMAL(18,3))")) ==
	        std::vector<int32_t> {2});
	REQUIRE(CollectWildcardInts(conn.Execute("SELECT cpp_wildcard_pick(1.5::DOUBLE)")) == std::vector<int32_t> {1});
	// An integer prefers the DOUBLE overload, as core's DECIMAL overloads do.
	REQUIRE(CollectWildcardInts(conn.Execute("SELECT cpp_wildcard_pick(i) FROM (VALUES (42)) t(i)")) ==
	        std::vector<int32_t> {1});
}

TEST_CASE("Stable C++API: aggregate bind sees the resolved wildcard argument", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = AggregateFunction::Create(factory);
	function.SetName("cpp_wildcard_count")
	    .SetBindCallback(CountBind)
	    .SetSizeCallback(CountSize)
	    .SetInitCallback(CountInit)
	    .SetUpdateCallback(CountUpdate)
	    .SetCombineCallback(CountCombine)
	    .SetFinalizeCallback(CountFinalize);
	function.GetSignature()
	    .AddParameter("a", factory.CreateWildcardType(LogicalTypeId::DECIMAL))
	    .SetReturnType(factory.ParseType("BIGINT"));
	conn.Register(function);

	auto result = conn.Execute("SELECT cpp_wildcard_count(d)::INTEGER FROM (VALUES (1.25), (2.5)) t(d)");
	REQUIRE(CollectWildcardInts(std::move(result)) == std::vector<int32_t> {2});
	REQUIRE(bound_arg_type == "DECIMAL(3,2)");

	result = conn.Execute("SELECT cpp_wildcard_count(i)::INTEGER FROM (VALUES (1), (2), (3)) t(i)");
	REQUIRE(CollectWildcardInts(std::move(result)) == std::vector<int32_t> {3});
	REQUIRE(bound_arg_type == "DECIMAL(10,0)");

	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_wildcard_count('x')"), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_QUERY_BINDER));
}

TEST_CASE("Stable C++API: wildcard types are rejected outside scalar and aggregate parameters", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto wildcard = factory.CreateWildcardType(LogicalTypeId::DECIMAL);

	// A pragma parameter.
	{
		auto function = PragmaFunction::Create(factory);
		function.SetName("cpp_wildcard_pragma").SetQueryCallback(AnswerQuery);
		function.GetSignature().AddParameter("a", wildcard);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}

	// A wildcard return type without a bind callback to make it concrete.
	{
		auto function = AggregateFunction::Create(factory);
		function.SetName("cpp_wildcard_return")
		    .SetSizeCallback(CountSize)
		    .SetInitCallback(CountInit)
		    .SetUpdateCallback(CountUpdate)
		    .SetCombineCallback(CountCombine)
		    .SetFinalizeCallback(CountFinalize);
		function.GetSignature().AddParameter("a", wildcard).SetReturnType(wildcard);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}

	// A bind callback that leaves the wildcard return type in place.
	{
		auto function = AggregateFunction::Create(factory);
		function.SetName("cpp_wildcard_unresolved")
		    .SetBindCallback(CountBind)
		    .SetSizeCallback(CountSize)
		    .SetInitCallback(CountInit)
		    .SetUpdateCallback(CountUpdate)
		    .SetCombineCallback(CountCombine)
		    .SetFinalizeCallback(CountFinalize);
		function.GetSignature().AddParameter("a", wildcard).SetReturnType(wildcard);
		conn.Register(function);
		REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_wildcard_unresolved(1.5)"),
		                    Catch::Contains("must set a concrete return type"));
	}
}
