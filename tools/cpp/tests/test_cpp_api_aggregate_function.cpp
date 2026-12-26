#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <atomic>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: AggregateFunction. The extension-registration path is
// covered by the static extension demo (test/api/capi/v2/static_extension);
// these cover the connection path.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// Collect a single INTEGER column, asserting every row valid.
std::vector<int32_t> CollectInts(QueryResult result) {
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

// Collect a single BIGINT column, asserting every row valid.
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

// ---------------------------------------------------------------------------
// cpp_sum(INTEGER) -> BIGINT: an int64 running sum kept in each state, plus a
// counter proving the destroy callback ran.
// ---------------------------------------------------------------------------

std::atomic<int> destroy_runs {0};

void SumSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int64_t));
}

void SumInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void SumUpdate(AggregateFunction::UpdateInput &input) {
	const auto a = input.GetArg(0).GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		*static_cast<int64_t *>(states[i]) += a.Data<int32_t>()[a.SelAt(i)];
	}
}

void SumCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void SumFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

void SumDestroy(AggregateFunction::DestroyInput &input) {
	destroy_runs += static_cast<int>(input.GetStateCount());
}

// ---------------------------------------------------------------------------
// The data slots, one struct per slot, plus counters proving each callback
// ran. Reset by the test that uses them. cpp_flow_sum(a) computes
// sum(a * factor) + offset, the factor from user data and the offset from
// bind data.
// ---------------------------------------------------------------------------

struct Factor {
	int value;
};
struct Offset {
	int value;
	bool operator==(const Offset &other) const {
		return value == other.value;
	}
};

std::atomic<int> bind_runs {0};
std::atomic<int> size_runs {0};
std::atomic<int> init_runs {0};
std::atomic<int> update_runs {0};
std::atomic<int> combine_runs {0};
std::atomic<int> finalize_runs {0};

void FlowBind(AggregateFunction::BindInput &input) {
	bind_runs++;
	const auto &factor = input.GetUserData<Factor>();
	input.SetBindData<Offset>(Offset {factor.value + 7});
}

void FlowSize(AggregateFunction::SizeInput &input) {
	size_runs++;
	// User data and bind data are both readable here.
	(void)input.GetUserData<Factor>();
	(void)input.GetBindData<Offset>();
	input.SetStateSize(sizeof(int64_t));
}

void FlowInit(AggregateFunction::InitInput &input) {
	init_runs++;
	(void)input.GetUserData<Factor>();
	(void)input.GetBindData<Offset>();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void FlowUpdate(AggregateFunction::UpdateInput &input) {
	update_runs++;
	const auto factor = input.GetUserData<Factor>().value;
	const auto a = input.GetArg(0).GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		*static_cast<int64_t *>(states[i]) += a.Data<int32_t>()[a.SelAt(i)] * factor;
	}
}

void FlowCombine(AggregateFunction::CombineInput &input) {
	combine_runs++;
	(void)input.GetBindData<Offset>();
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void FlowFinalize(AggregateFunction::FinalizeInput &input) {
	finalize_runs++;
	const auto offset_value = input.GetBindData<Offset>().value;
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = *static_cast<const int64_t *>(states[i]) + offset_value;
	}
}

// Resolves an ANY return type to INTEGER through the binding context. The
// aggregate keeps the last int32 it saw and finalizes to double that value.
void AnyReturnBind(AggregateFunction::BindInput &input) {
	input.SetReturnType(input.GetContext().GetFactory().ParseType("INTEGER"));
}

void LastSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int32_t));
}

void LastInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int32_t *>(states[i]) = 0;
	}
}

void LastUpdate(AggregateFunction::UpdateInput &input) {
	const auto a = input.GetArg(0).GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		*static_cast<int32_t *>(states[i]) = a.Data<int32_t>()[a.SelAt(i)];
	}
}

void LastCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto source = *static_cast<const int32_t *>(sources[i]);
		if (source != 0) {
			*static_cast<int32_t *>(targets[i]) = source;
		}
	}
}

void DoubleLastFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = *static_cast<const int32_t *>(states[i]) * 2;
	}
}

// Fails the query by throwing; the exception class survives the C boundary.
void FailingUpdate(AggregateFunction::UpdateInput &) {
	throw InvalidInputException("aggregate update failed on purpose");
}

// Reads a slot nothing planted: the guard throws rather than derefing null.
void NoUserDataUpdate(AggregateFunction::UpdateInput &input) {
	(void)input.GetUserData<int>();
}

// Bind-time argument introspection, latched for the test to assert after the
// query. The states go unused: the aggregate finalizes to the folded constant.
struct AggArgProbe {
	idx_t count = 0;
	std::string types;
	int32_t constant = 0;
	bool tried_non_constant = false;
	bool tried_out_of_range = false;
};
AggArgProbe agg_arg_probe;

void ArgProbeBind(AggregateFunction::BindInput &input) {
	agg_arg_probe.count = input.GetArgCount();
	// Bind may run more than once for a call, so latch rather than accumulate.
	agg_arg_probe.types.clear();
	for (idx_t i = 0; i < input.GetArgCount(); i++) {
		agg_arg_probe.types += (i ? "," : "") + input.GetArgType(i).ToText();
	}
	agg_arg_probe.constant = input.GetConstantArgument(1).Get<int32_t>();
	// The first argument is whatever the caller passed, so it may well not be constant.
	agg_arg_probe.tried_non_constant = input.TryGetConstantArgument(0).has_value();
	agg_arg_probe.tried_out_of_range = input.TryGetConstantArgument(input.GetArgCount()).has_value();
	input.SetReturnType(input.GetArgType(1));
}

void ArgProbeUpdate(AggregateFunction::UpdateInput &) {
}

void ArgProbeCombine(AggregateFunction::CombineInput &) {
}

void ArgProbeFinalize(AggregateFunction::FinalizeInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[offset + i] = agg_arg_probe.constant;
	}
}

} // namespace

TEST_CASE("Stable C++API: aggregate function registers and executes", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	destroy_runs = 0;

	auto function = AggregateFunction::Create(conn.GetFactory());
	function.SetName("cpp_sum")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("a", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetSizeCallback(SumSize)
	    .SetInitCallback(SumInit)
	    .SetUpdateCallback(SumUpdate)
	    .SetCombineCallback(SumCombine)
	    .SetFinalizeCallback(SumFinalize)
	    .SetDestroyCallback(SumDestroy);
	conn.Register(function);

	// Ungrouped, more rows than one chunk, so the callbacks see full vectors.
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_sum(r::INTEGER) FROM range(5000) t(r)")) ==
	        std::vector<int64_t> {5000LL * 4999 / 2});
	// A constant argument vector.
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_sum(5) FROM range(10)")) == std::vector<int64_t> {50});
	// Grouped: every row lands in its group's state; result offsets are
	// exercised by finalizing many groups.
	REQUIRE(CollectBigInts(conn.Execute("SELECT sum(s)::BIGINT FROM (SELECT cpp_sum(r::INTEGER) AS s "
	                                    "FROM range(5000) t(r) GROUP BY r % 3000)")) ==
	        std::vector<int64_t> {5000LL * 4999 / 2});
	// The destroy callback ran on the finished states.
	REQUIRE(destroy_runs >= 1);
}

namespace {

void SumPlusTenFinalize(AggregateFunction::FinalizeInput &input) {
	SumFinalize(input);
	auto *out = input.GetResult().GetDataMutable<int64_t>();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		out[input.GetResultOffset() + i] += 10;
	}
}

} // namespace

TEST_CASE("Stable C++API: registering an aggregate under an existing name adds an overload", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto integer = factory.ParseType("INTEGER");
	const auto bigint = factory.ParseType("BIGINT");

	// cpp_ovl_sum(a INTEGER [, b INTEGER]) sums a; the two-argument overload adds ten
	auto register_overload = [&](bool two_arguments, void (*finalize)(AggregateFunction::FinalizeInput &)) {
		auto function = AggregateFunction::Create(conn.GetFactory());
		function.SetName("cpp_ovl_sum")
		    .SetSizeCallback(SumSize)
		    .SetInitCallback(SumInit)
		    .SetUpdateCallback(SumUpdate)
		    .SetCombineCallback(SumCombine)
		    .SetFinalizeCallback(finalize);
		auto sig = function.GetSignature();
		sig.AddParameter("a", integer);
		if (two_arguments) {
			sig.AddParameter("b", integer);
		}
		sig.SetReturnType(bigint);
		conn.Register(function);
	};
	register_overload(false, SumFinalize);
	register_overload(true, SumPlusTenFinalize);

	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_ovl_sum(r::INTEGER) FROM range(10) t(r)")) ==
	        std::vector<int64_t> {45});
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_ovl_sum(r::INTEGER, 0) FROM range(10) t(r)")) ==
	        std::vector<int64_t> {55});

	// a signature that is already registered is refused, and the first overload stays
	REQUIRE_THROWS_WITH(register_overload(true, SumFinalize),
	                    Catch::Contains("cpp_ovl_sum") && Catch::Contains("already exists"));
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_ovl_sum(r::INTEGER, 0) FROM range(10) t(r)")) ==
	        std::vector<int64_t> {55});

	// both overloads bind again from a serialized plan
	conn.Execute("SET debug_verify_serializer = true").Drain();
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_ovl_sum(r::INTEGER) + cpp_ovl_sum(r::INTEGER, 1) "
	                                    "FROM range(10) t(r)")) == std::vector<int64_t> {100});
}

namespace {

// How many update and combine calls created a value through their factory.
idx_t factory_value_calls = 0;

// SumUpdate, after creating a value through the update callback's factory.
void SumUpdateThroughFactory(AggregateFunction::UpdateInput &input) {
	auto factory = input.GetFactory();
	factory_value_calls += Value::Create(factory, int64_t(1)).Get<int64_t>();
	SumUpdate(input);
}

// SumCombine, after creating a value through the combine callback's factory.
void SumCombineThroughFactory(AggregateFunction::CombineInput &input) {
	auto factory = input.GetFactory();
	factory_value_calls += Value::Create(factory, int64_t(1)).Get<int64_t>();
	SumCombine(input);
}

// Finalizes the sum as a VARIANT built through the finalize callback's factory.
void SumAsVariantFinalize(AggregateFunction::FinalizeInput &input) {
	auto factory = input.GetFactory();
	const auto variant = factory.ParseType("VARIANT");
	auto result = input.GetResult();
	auto **states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto sum = *static_cast<const int64_t *>(states[i]);
		result.SetValue(input.GetResultOffset() + i, Value::Create(factory, sum).Cast(factory, variant));
	}
}

} // namespace

TEST_CASE("Stable C++API: aggregate callbacks create values through the function's factory", "[cpp_api]") {
	factory_value_calls = 0;
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName("cpp_variant_sum")
	    .SetSizeCallback(SumSize)
	    .SetInitCallback(SumInit)
	    .SetUpdateCallback(SumUpdateThroughFactory)
	    .SetCombineCallback(SumCombineThroughFactory)
	    .SetFinalizeCallback(SumAsVariantFinalize);
	auto sig = function.GetSignature();
	sig.AddParameter("a", factory.ParseType("INTEGER"));
	sig.SetReturnType(factory.ParseType("VARIANT"));
	conn.Register(function);

	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_variant_sum(r::INTEGER)::BIGINT FROM range(5000) t(r)")) ==
	        std::vector<int64_t> {5000LL * 4999 / 2});
	REQUIRE(CollectBigInts(conn.Execute("SELECT count(*) FROM (SELECT cpp_variant_sum(r::INTEGER) v FROM range(5000) "
	                                    "t(r) GROUP BY r % 7) WHERE variant_typeof(v) = 'INT64'")) ==
	        std::vector<int64_t> {7});
	REQUIRE(factory_value_calls > 0);
}

TEST_CASE("Stable C++API: aggregate function data flows user->bind->callbacks", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	bind_runs = 0;
	size_runs = 0;
	init_runs = 0;
	update_runs = 0;
	combine_runs = 0;
	finalize_runs = 0;

	auto function = AggregateFunction::Create(conn.GetFactory());
	function.SetName("cpp_flow_sum").SetUserData<Factor>(Factor {3});
	function.GetSignature().AddParameter("a", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	function.SetBindCallback(FlowBind)
	    .SetSizeCallback(FlowSize)
	    .SetInitCallback(FlowInit)
	    .SetUpdateCallback(FlowUpdate)
	    .SetCombineCallback(FlowCombine)
	    .SetFinalizeCallback(FlowFinalize);
	conn.Register(function);

	// 5 * 3 + (3 + 7) = 25
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_flow_sum(5)")) == std::vector<int64_t> {25});
	// How often a query binds is not fixed: debug builds re-bind while verifying the plan.
	const auto binds_after_first = bind_runs.load();
	REQUIRE(binds_after_first >= 1);
	REQUIRE(size_runs >= 1);
	REQUIRE(init_runs >= 1);
	REQUIRE(update_runs >= 1);
	REQUIRE(finalize_runs >= 1);

	// A second query binds afresh; the user data planted at registration is still there.
	// (0 + 1 + 2) * 3 + 10 = 19
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_flow_sum(r::INTEGER) FROM range(3) t(r)")) ==
	        std::vector<int64_t> {19});
	REQUIRE(bind_runs > binds_after_first);
}

TEST_CASE("Stable C++API: aggregate function bind resolves an ANY return type", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = AggregateFunction::Create(conn.GetFactory());
	function.SetName("cpp_double_last")
	    .SetBindCallback(AnyReturnBind)
	    .SetSizeCallback(LastSize)
	    .SetInitCallback(LastInit)
	    .SetUpdateCallback(LastUpdate)
	    .SetCombineCallback(LastCombine)
	    .SetFinalizeCallback(DoubleLastFinalize);
	function.GetSignature()
	    .AddParameter("a", factory.ParseType("INTEGER"))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	conn.Register(function);

	auto result = conn.Execute("SELECT cpp_double_last(21)");
	REQUIRE(result.GetSchema().GetFieldType(0).ToText() == "INTEGER");
	REQUIRE(CollectInts(std::move(result)) == std::vector<int32_t> {42});
}

TEST_CASE("Stable C++API: aggregate function bind reads argument types and constants", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = AggregateFunction::Create(conn.GetFactory());
	function.SetName("cpp_agg_arg_probe")
	    .SetBindCallback(ArgProbeBind)
	    .SetSizeCallback(LastSize)
	    .SetInitCallback(LastInit)
	    .SetUpdateCallback(ArgProbeUpdate)
	    .SetCombineCallback(ArgProbeCombine)
	    .SetFinalizeCallback(ArgProbeFinalize);
	function.GetSignature()
	    .AddParameter("a", factory.CreateType(LogicalTypeId::ANY))
	    .AddParameter("b", factory.ParseType("INTEGER"))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	conn.Register(function);

	agg_arg_probe = {};
	REQUIRE(CollectInts(conn.Execute("SELECT cpp_agg_arg_probe('hello', 21)")) == std::vector<int32_t> {21});
	REQUIRE(agg_arg_probe.count == 2);
	// The ANY parameter reports the type the call resolved it to.
	REQUIRE(agg_arg_probe.types == "VARCHAR,INTEGER");
	REQUIRE(agg_arg_probe.constant == 21);
	REQUIRE(agg_arg_probe.tried_non_constant);
	// An index past the last argument is absence, not a failure.
	REQUIRE_FALSE(agg_arg_probe.tried_out_of_range);

	// A column reference has no constant value: TryGetConstantArgument reports absence...
	agg_arg_probe = {};
	REQUIRE(CollectInts(conn.Execute("SELECT cpp_agg_arg_probe(a, 21) FROM (VALUES ('x')) t(a)")) ==
	        std::vector<int32_t> {21});
	REQUIRE_FALSE(agg_arg_probe.tried_non_constant);

	// ...while GetConstantArgument fails the query with the binder's own error.
	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_agg_arg_probe('hello', b) FROM (VALUES (21)) t(b)").Drain(),
	                       Exception, HasErrorCode(DUCKDB_V2_ERROR_QUERY_BINDER));
}

TEST_CASE("Stable C++API: aggregate function callback errors fail the query", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto integer = factory.ParseType("INTEGER");

	auto failing = AggregateFunction::Create(conn.GetFactory());
	failing.SetName("cpp_agg_fail")
	    .SetSizeCallback(LastSize)
	    .SetInitCallback(LastInit)
	    .SetUpdateCallback(FailingUpdate)
	    .SetCombineCallback(LastCombine)
	    .SetFinalizeCallback(DoubleLastFinalize);
	failing.GetSignature().AddParameter("a", integer).SetReturnType(integer);
	conn.Register(failing);

	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_agg_fail(1)").Drain(), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));

	// GetUserData when nothing was planted reports the misuse rather than derefing null.
	auto no_data = AggregateFunction::Create(conn.GetFactory());
	no_data.SetName("cpp_agg_no_user_data")
	    .SetSizeCallback(LastSize)
	    .SetInitCallback(LastInit)
	    .SetUpdateCallback(NoUserDataUpdate)
	    .SetCombineCallback(LastCombine)
	    .SetFinalizeCallback(DoubleLastFinalize);
	no_data.GetSignature().AddParameter("a", integer).SetReturnType(integer);
	conn.Register(no_data);

	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_agg_no_user_data(1)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
}

TEST_CASE("Stable C++API: aggregate function registration validation", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto integer = factory.ParseType("INTEGER");

	// No name.
	{
		auto function = AggregateFunction::Create(conn.GetFactory());
		function.SetSizeCallback(SumSize)
		    .SetInitCallback(SumInit)
		    .SetUpdateCallback(SumUpdate)
		    .SetCombineCallback(SumCombine)
		    .SetFinalizeCallback(SumFinalize);
		function.GetSignature().AddParameter("a", integer).SetReturnType(integer);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}

	// A required callback missing.
	{
		auto function = AggregateFunction::Create(conn.GetFactory());
		function.SetName("cpp_no_update")
		    .SetSizeCallback(SumSize)
		    .SetInitCallback(SumInit)
		    .SetCombineCallback(SumCombine)
		    .SetFinalizeCallback(SumFinalize);
		function.GetSignature().AddParameter("a", integer).SetReturnType(integer);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}

	// An ANY return type without a bind callback to resolve it.
	{
		auto function = AggregateFunction::Create(conn.GetFactory());
		function.SetName("cpp_agg_unresolved_any")
		    .SetSizeCallback(SumSize)
		    .SetInitCallback(SumInit)
		    .SetUpdateCallback(SumUpdate)
		    .SetCombineCallback(SumCombine)
		    .SetFinalizeCallback(SumFinalize);
		function.GetSignature().AddParameter("a", integer).SetReturnType(factory.CreateType(LogicalTypeId::ANY));
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
}

// ---------------------------------------------------------------------------
// Function properties.
// ---------------------------------------------------------------------------

TEST_CASE("Stable C++API: aggregate function properties", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	// Setting common and aggregate-specific properties leaves the function
	// registrable and correct.
	auto function = AggregateFunction::Create(conn.GetFactory());
	function.SetName("prop_sum")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("a", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetSizeCallback(SumSize)
	    .SetInitCallback(SumInit)
	    .SetUpdateCallback(SumUpdate)
	    .SetCombineCallback(SumCombine)
	    .SetFinalizeCallback(SumFinalize)
	    .SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY)
	    .SetCollationHandling(FunctionCollationHandling::IGNORE)
	    .SetOrderDependence(AggregateFunction::OrderDependence::INDEPENDENT)
	    .SetDistinctDependence(AggregateFunction::DistinctDependence::INDEPENDENT);
	conn.Register(function);

	REQUIRE(CollectBigInts(conn.Execute("SELECT prop_sum(r::INTEGER) FROM range(1000) t(r)")) ==
	        std::vector<int64_t> {1000LL * 999 / 2});
}

namespace {

std::atomic<int> holistic_combines {0};

void CountingCombine(AggregateFunction::CombineInput &input) {
	holistic_combines++;
	SumCombine(input);
}

void RegisterHolisticSum(Connection &conn, const std::string &name, AggregateFunction::Holistic holistic) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName(name)
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("a", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetSizeCallback(SumSize)
	    .SetInitCallback(SumInit)
	    .SetUpdateCallback(SumUpdate)
	    .SetCombineCallback(CountingCombine)
	    .SetFinalizeCallback(SumFinalize)
	    .SetHolistic(holistic);
	conn.Register(function);
}

std::string ExplainPlan(Connection &conn, const std::string &sql) {
	std::string plan;
	auto result = conn.Execute("EXPLAIN " + sql);
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(1).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			plan += std::string(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	return plan;
}

} // namespace

TEST_CASE("Stable C++API: holistic aggregate function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterHolisticSum(conn, "cpp_sum_default", AggregateFunction::Holistic::NO);
	RegisterHolisticSum(conn, "cpp_sum_holistic", AggregateFunction::Holistic::YES);
	RegisterHolisticSum(conn, "cpp_sum_holistic_trees", AggregateFunction::Holistic::YES_WINDOW_TREES);

	// Frames of 11 rows over 0..999: every frame is summed, whichever aggregator the window picks.
	int64_t expected = 0;
	for (int64_t r = 0; r < 1000; r++) {
		for (int64_t p = r < 10 ? 0 : r - 10; p <= r; p++) {
			expected += p;
		}
	}
	auto framed = [&](const std::string &name) {
		holistic_combines = 0;
		REQUIRE(CollectBigInts(conn.Execute("SELECT sum(s)::BIGINT FROM (SELECT " + name +
		                                    "(r::INTEGER) OVER (ORDER BY r ROWS 10 PRECEDING) AS s "
		                                    "FROM range(1000) t(r))")) == std::vector<int64_t> {expected});
		return holistic_combines.load();
	};
	// Only a holistic aggregate without window trees skips the segment tree, which combines its nodes.
	REQUIRE(framed("cpp_sum_default") > 0);
	REQUIRE(framed("cpp_sum_holistic") == 0);
	REQUIRE(framed("cpp_sum_holistic_trees") > 0);

	// A running window streams, except for a holistic aggregate.
	const std::string running =
	    "(r::INTEGER) OVER (ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) FROM range(10) t(r)";
	REQUIRE(ExplainPlan(conn, "SELECT cpp_sum_default" + running).find("Streaming Window") != std::string::npos);
	REQUIRE(ExplainPlan(conn, "SELECT cpp_sum_holistic" + running).find("Streaming Window") == std::string::npos);
	REQUIRE(CollectBigInts(conn.Execute("SELECT max(s)::BIGINT FROM (SELECT cpp_sum_holistic" + running +
	                                    ") sub(s)")) == std::vector<int64_t> {45});
}

TEST_CASE("Stable C++API: aggregate function description and examples", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = AggregateFunction::Create(factory);
	function.SetName("cpp_documented_sum")
	    .WithDocs([](FunctionDocs &docs) {
		    docs.SetDescription("Sums a.").AddExample("Sum a column", "cpp_documented_sum(x)");
	    })
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("a", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetSizeCallback(SumSize)
	    .SetInitCallback(SumInit)
	    .SetUpdateCallback(SumUpdate)
	    .SetCombineCallback(SumCombine)
	    .SetFinalizeCallback(SumFinalize)
	    .SetDestroyCallback(SumDestroy);
	conn.Register(function);

	auto result = conn.Execute("SELECT description, array_to_string(examples, '|') FROM duckdb_functions() "
	                           "WHERE function_name = 'cpp_documented_sum'");
	auto chunk = result.FetchChunk();
	REQUIRE(chunk.GetRowCount() == 1);
	REQUIRE(chunk.GetVector(0).GetValue(0).ToText() == "Sums a.");
	REQUIRE(chunk.GetVector(1).GetValue(0).ToText() == "cpp_documented_sum(x)");
}

// ---------------------------------------------------------------------------
// cpp_arena_max(VARCHAR) -> VARCHAR: the greatest string, its bytes copied into
// the state arena, so the function needs no destroy callback.
// ---------------------------------------------------------------------------

namespace {

struct ArenaMaxState {
	varchar_t value;
	bool is_set;
};

void ArenaMaxSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(ArenaMaxState));
}

void ArenaMaxInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		new (states[i]) ArenaMaxState {varchar_t(), false};
	}
}

void ArenaMaxAssign(ArenaMaxState &state, std::string_view value, Arena &arena) {
	state.value = arena.AddStringUnsafe(value);
	state.is_set = true;
}

void ArenaMaxUpdate(AggregateFunction::UpdateInput &input) {
	const auto view = input.GetArg(0).GetView();
	auto states = input.GetStates();
	auto arena = input.GetArena();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		auto &state = *static_cast<ArenaMaxState *>(states[i]);
		const auto value = view.Data<varchar_t>()[view.SelAt(i)].view();
		if (!state.is_set || value.compare(state.value.view()) > 0) {
			ArenaMaxAssign(state, value, arena);
		}
	}
}

void ArenaMaxCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	auto arena = input.GetArena();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const ArenaMaxState *>(sources[i]);
		auto &target = *static_cast<ArenaMaxState *>(targets[i]);
		// the source's memory may be freed after the call: the target keeps a copy in its own arena
		if (source.is_set && (!target.is_set || source.value.view().compare(target.value.view()) > 0)) {
			ArenaMaxAssign(target, source.value.view(), arena);
		}
	}
}

void ArenaMaxFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		// the queries below only finalize states that saw a value
		result.AssignStringUnsafe(offset + i, static_cast<const ArenaMaxState *>(states[i])->value.view());
	}
}

} // namespace

TEST_CASE("Stable C++API: aggregate states keep their strings in the state arena", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = AggregateFunction::Create(factory);
	function.SetName("cpp_arena_max")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("VARCHAR")).SetReturnType(factory.ParseType("VARCHAR"));
	    })
	    .SetSizeCallback(ArenaMaxSize)
	    .SetInitCallback(ArenaMaxInit)
	    .SetUpdateCallback(ArenaMaxUpdate)
	    .SetCombineCallback(ArenaMaxCombine)
	    .SetFinalizeCallback(ArenaMaxFinalize);
	conn.Register(function);

	// Strings longer than the inline length, so every state owns a copy of its bytes.
	conn.Execute("CREATE TABLE strs AS SELECT r, r % 1000 AS g, "
	             "repeat('y', (r % 41)::INTEGER) || ((r * 7919) % 10007)::VARCHAR AS s FROM range(100000) t(r)")
	    .Drain();
	// Ungrouped, grouped (combined across threads), grouping sets and window frames, against the built-in max.
	REQUIRE(CollectBigInts(conn.Execute("SELECT (cpp_arena_max(s) = max(s))::BIGINT FROM strs")) ==
	        std::vector<int64_t> {1});
	REQUIRE(CollectBigInts(conn.Execute("SELECT count(*) FROM (SELECT g, cpp_arena_max(s) AS a, max(s) AS m "
	                                    "FROM strs GROUP BY GROUPING SETS ((g), (g % 7), ())) "
	                                    "WHERE a IS DISTINCT FROM m")) == std::vector<int64_t> {0});
	REQUIRE(CollectBigInts(conn.Execute("SELECT count(*) FROM (SELECT cpp_arena_max(s) OVER w AS a, max(s) OVER w AS m "
	                                    "FROM strs WINDOW w AS (PARTITION BY g ORDER BY r ROWS BETWEEN 3 PRECEDING "
	                                    "AND 2 FOLLOWING)) WHERE a IS DISTINCT FROM m")) == std::vector<int64_t> {0});
	REQUIRE(CollectBigInts(conn.Execute("SELECT count(*) FROM (SELECT cpp_arena_max(s) OVER w AS a, max(s) OVER w AS m "
	                                    "FROM strs WINDOW w AS (ORDER BY r ROWS UNBOUNDED PRECEDING)) "
	                                    "WHERE a IS DISTINCT FROM m")) == std::vector<int64_t> {0});
}

namespace {

// cpp_arena_distinct(BIGINT) -> BIGINT counts distinct values in a std::unordered_map kept in the state arena.
using ArenaDistinctSet = std::unordered_map<int64_t, bool, std::hash<int64_t>, std::equal_to<int64_t>,
                                            ArenaStlAllocator<std::pair<const int64_t, bool>>>;

struct ArenaDistinctState {
	ArenaDistinctSet *values;
};

ArenaDistinctSet *NewArenaDistinctSet(Arena &arena) {
	auto memory = arena.AllocateAligned(sizeof(ArenaDistinctSet), alignof(ArenaDistinctSet));
	return new (memory) ArenaDistinctSet(ArenaStlAllocator<std::pair<const int64_t, bool>>(arena));
}

void ArenaDistinctSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(ArenaDistinctState));
}

void ArenaDistinctInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		new (states[i]) ArenaDistinctState {nullptr};
	}
}

void ArenaDistinctUpdate(AggregateFunction::UpdateInput &input) {
	const auto view = input.GetArg(0).GetView();
	auto states = input.GetStates();
	auto arena = input.GetArena();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		auto &state = *static_cast<ArenaDistinctState *>(states[i]);
		if (!state.values) {
			state.values = NewArenaDistinctSet(arena);
		}
		state.values->emplace(view.Data<int64_t>()[view.SelAt(i)], true);
	}
}

void ArenaDistinctCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	auto arena = input.GetArena();
	const ArenaStlAllocator<std::pair<const int64_t, bool>> allocator(arena);
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const ArenaDistinctState *>(sources[i]);
		if (!source.values) {
			continue;
		}
		auto &target = *static_cast<ArenaDistinctState *>(targets[i]);
		if (!target.values) {
			target.values = NewArenaDistinctSet(arena);
		} else if (target.values->get_allocator() != allocator) {
			// another thread may allocate from the arena the target was built in: move it to this one
			auto memory = arena.AllocateAligned(sizeof(ArenaDistinctSet), alignof(ArenaDistinctSet));
			target.values = new (memory) ArenaDistinctSet(*target.values, allocator);
		}
		target.values->insert(source.values->begin(), source.values->end());
	}
}

void ArenaDistinctFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto *out = input.GetResult().GetDataMutable<int64_t>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const ArenaDistinctState *>(states[i]);
		out[offset + i] = state.values ? static_cast<int64_t>(state.values->size()) : 0;
	}
}

} // namespace

TEST_CASE("Stable C++API: aggregate states keep a standard container in the state arena", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = AggregateFunction::Create(factory);
	function.SetName("cpp_arena_distinct")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("BIGINT")).SetReturnType(factory.ParseType("BIGINT"));
	    })
	    .SetSizeCallback(ArenaDistinctSize)
	    .SetInitCallback(ArenaDistinctInit)
	    .SetUpdateCallback(ArenaDistinctUpdate)
	    .SetCombineCallback(ArenaDistinctCombine)
	    .SetFinalizeCallback(ArenaDistinctFinalize);
	conn.Register(function);

	conn.Execute("CREATE TABLE nums AS SELECT r, r % 1000 AS g, (r * 7919) % 5003 AS x FROM range(200000) t(r)")
	    .Drain();
	// Ungrouped, grouped (combined across threads), grouping sets and window frames, against count(DISTINCT).
	REQUIRE(CollectBigInts(conn.Execute("SELECT (cpp_arena_distinct(x) = count(DISTINCT x))::BIGINT FROM nums")) ==
	        std::vector<int64_t> {1});
	REQUIRE(CollectBigInts(conn.Execute("SELECT count(*) FROM (SELECT g, cpp_arena_distinct(x) AS a, "
	                                    "count(DISTINCT x) AS m FROM nums GROUP BY GROUPING SETS ((g), (g % 7), ())) "
	                                    "WHERE a <> m")) == std::vector<int64_t> {0});
	REQUIRE(CollectBigInts(
	            conn.Execute("SELECT count(*) FROM (SELECT cpp_arena_distinct(x) OVER w AS a, "
	                         "count(DISTINCT x) OVER w AS m FROM nums WINDOW w AS (PARTITION BY g ORDER BY r "
	                         "ROWS BETWEEN 3 PRECEDING AND 2 FOLLOWING)) WHERE a <> m")) == std::vector<int64_t> {0});

	auto arena_check = [](Arena &arena) {
		auto *aligned = arena.AllocateAligned(3, 64);
		REQUIRE(reinterpret_cast<uintptr_t>(aligned) % 64 == 0);
		REQUIRE_THROWS_WITH(arena.AllocateAligned(8, 3), Catch::Contains("power of two"));
	};
	std::vector<LogicalType> types;
	types.push_back(factory.ParseType("VARCHAR"));
	DataChunk chunk(factory, types);
	auto vec = chunk.GetVector(0);
	auto heap = vec.GetHeap();
	arena_check(heap);
}

namespace {

// The EXPLAIN output of a query, as one string.
std::string FrequencyPlan(Connection &conn, const std::string &sql) {
	std::string plan;
	auto result = conn.Execute("EXPLAIN " + sql);
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(1).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			plan += std::string(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	return plan;
}

// cpp_freq_sum(INTEGER) -> BIGINT sums its argument; its bind declares the sum over the value counts too.
void FrequencySumBind(AggregateFunction::BindInput &input) {
	input.SetFrequencyExpression("COALESCE(sum($value * $frequency), 0)::BIGINT");
	bind_runs++;
}

void BrokenFrequencyBind(AggregateFunction::BindInput &input) {
	input.SetFrequencyExpression("sum($weight)::BIGINT");
}

} // namespace

TEST_CASE("Stable C++API: aggregate function computed from value frequencies", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto integer = factory.ParseType("INTEGER");
	const auto bigint = factory.ParseType("BIGINT");

	auto register_sum = [&](const char *name, void (*bind)(AggregateFunction::BindInput &)) {
		auto function = AggregateFunction::Create(conn.GetFactory());
		function.SetName(name)
		    .SetBindCallback(bind)
		    .SetSizeCallback(SumSize)
		    .SetInitCallback(SumInit)
		    .SetUpdateCallback(SumUpdate)
		    .SetCombineCallback(SumCombine)
		    .SetFinalizeCallback(SumFinalize);
		function.GetSignature().AddParameter("a", integer).SetReturnType(bigint);
		conn.Register(function);
	};
	register_sum("cpp_freq_sum", FrequencySumBind);
	register_sum("cpp_broken_freq_sum", BrokenFrequencyBind);

	bind_runs = 0;
	const std::string query = "SELECT cpp_freq_sum((r % 7)::INTEGER) FROM range(5000) t(r) GROUP BY r % 3";
	auto plan = FrequencyPlan(conn, query);
	INFO(plan);
	// grouped by the value first, then the declared expression over those counts
	REQUIRE(plan.find("count_star()") != std::string::npos);
	REQUIRE(bind_runs >= 1);

	REQUIRE(CollectBigInts(conn.Execute("SELECT sum(s)::BIGINT FROM (" + query + ") t(s)")) ==
	        CollectBigInts(conn.Execute("SELECT sum(r % 7)::BIGINT FROM range(5000) t(r)")));
	// a window runs the callbacks, with the same result
	REQUIRE(CollectBigInts(conn.Execute("SELECT cpp_freq_sum((r % 7)::INTEGER) OVER () FROM range(5000) t(r) "
	                                    "LIMIT 1")) ==
	        CollectBigInts(conn.Execute("SELECT sum(r % 7)::BIGINT FROM range(5000) t(r)")));

	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_broken_freq_sum(1)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_QUERY_BINDER));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_broken_freq_sum(1)").Drain(),
	                    Catch::Contains("cpp_broken_freq_sum") && Catch::Contains("not $weight"));
}
