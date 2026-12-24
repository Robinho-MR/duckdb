#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: template parameter types, which a call binds to the
// common type of the arguments they occur in.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

LogicalType ListOf(Factory &factory, const LogicalType &child) {
	std::vector<TypeParam> params;
	params.emplace_back(Value::Create(factory, child));
	return factory.CreateType(LogicalTypeId::LIST, params);
}

LogicalType MapOf(Factory &factory, const LogicalType &key, const LogicalType &value) {
	std::vector<TypeParam> params;
	params.emplace_back(Value::Create(factory, key));
	params.emplace_back(Value::Create(factory, value));
	return factory.CreateType(LogicalTypeId::MAP, params);
}

// The argument types the callbacks of the last call saw
std::vector<std::string> bind_types;
std::vector<std::string> exec_types;

void RecordBind(ScalarFunction::BindInput &input) {
	bind_types.clear();
	for (idx_t i = 0; i < input.GetArgCount(); i++) {
		bind_types.push_back(input.GetArgType(i).ToText());
	}
}

// Records the argument vector types and writes NULL rows: the tests read the types, not the values
void RecordExec(ScalarFunction::ExecInput &input) {
	exec_types.clear();
	for (idx_t i = 0; i < input.GetArgCount(); i++) {
		exec_types.push_back(input.GetArg(i).GetLogicalType().ToText());
	}
	auto result = input.GetResult();
	result.SetSize(input.GetRowCount());
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		result.SetNull(row);
	}
}

template <int32_t VALUE>
void ConstantExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		out[i] = VALUE;
	}
}

std::string FirstColumnType(QueryResult result) {
	return result.GetSchema().GetFieldType(0).ToText();
}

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

ScalarFunction MakeRecorder(Factory &factory, const std::string &name) {
	auto function = ScalarFunction::Create(factory);
	function.SetName(name).SetBindCallback(RecordBind).SetExecCallback(RecordExec);
	return function;
}

// A counting aggregate whose bind records the argument types it sees
void CountBind(AggregateFunction::BindInput &input) {
	bind_types.clear();
	for (idx_t i = 0; i < input.GetArgCount(); i++) {
		bind_types.push_back(input.GetArgType(i).ToText());
	}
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
	exec_types.clear();
	for (idx_t i = 0; i < input.GetArgCount(); i++) {
		exec_types.push_back(input.GetArg(i).GetLogicalType().ToText());
	}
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

AggregateFunction MakeCount(Factory &factory, const std::string &name) {
	auto function = AggregateFunction::Create(factory);
	function.SetName(name)
	    .SetBindCallback(CountBind)
	    .SetSizeCallback(CountSize)
	    .SetInitCallback(CountInit)
	    .SetUpdateCallback(CountUpdate)
	    .SetCombineCallback(CountCombine)
	    .SetFinalizeCallback(CountFinalize);
	return function;
}

std::string AnswerQuery(PragmaFunction::QueryInput &) {
	return "SELECT 42";
}

} // namespace

TEST_CASE("Stable C++API: template type construction", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto t = factory.CreateTemplateType("T");
	REQUIRE(t.GetTypeId() == LogicalTypeId::TEMPLATE);
	REQUIRE(t.ToText() == "T");
	REQUIRE(ListOf(factory, t).ToText() == "T[]");
	REQUIRE(MapOf(factory, factory.CreateTemplateType("K"), factory.CreateTemplateType("V")).ToText() == "MAP(K, V)");
	REQUIRE_THROWS_MATCHES(factory.CreateTemplateType(""), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	// a template holds no data
	REQUIRE_THROWS_MATCHES(Value::CreateNull(factory, t), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	REQUIRE_THROWS_MATCHES(Value::CreateNull(factory, ListOf(factory, t)), InvalidInputException,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
}

TEST_CASE("Stable C++API: a scalar template is bound to the common type of its arguments", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto t = factory.CreateTemplateType("T");

	auto function = MakeRecorder(factory, "cpp_tmpl_with");
	function.GetSignature()
	    .AddParameter("x", t)
	    .AddParameter("xs", ListOf(factory, t))
	    .SetReturnType(ListOf(factory, t));
	conn.Register(function);

	// T is promoted from INTEGER and DECIMAL(3,1), and both arguments are cast to it
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_with(1::INTEGER, [2.5::DECIMAL(3,1)])")) ==
	        "DECIMAL(11,1)[]");
	REQUIRE(bind_types == std::vector<std::string> {"DECIMAL(11,1)", "DECIMAL(11,1)[]"});
	REQUIRE(exec_types == std::vector<std::string> {"DECIMAL(11,1)", "DECIMAL(11,1)[]"});

	// an ARRAY argument of a LIST(T) parameter is cast to a LIST
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_with(1::INTEGER, [1, 2, 3]::INTEGER[3])")) == "INTEGER[]");
	REQUIRE(bind_types == std::vector<std::string> {"INTEGER", "INTEGER[]"});
	REQUIRE(exec_types == std::vector<std::string> {"INTEGER", "INTEGER[]"});

	// a column, so that the call is not folded
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_with(i, [1::BIGINT]) FROM range(3) t(i)")) == "BIGINT[]");

	// the binder names the template and the chain of types it inferred
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_tmpl_with([1]::INTEGER[], [1]::INTEGER[])"),
	                    Catch::Contains("Cannot deduce template type 'T', it was inferred to be:") &&
	                        Catch::Contains("- 'INTEGER[]', from first occurrence") &&
	                        Catch::Contains("- 'INTEGER', which is incompatible with the previously inferred type"));
	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_tmpl_with([1]::INTEGER[], [1]::INTEGER[])"), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_QUERY_BINDER));

	// an untyped NULL folds the call to NULL, as for every function with the default NULL handling
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_with(NULL, [1])")) != "T[]");
	// a NULL element does not determine T
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_with(i, [NULL]) FROM range(1) t(i)")) == "BIGINT[]");

	// a prepared statement parameter is typed by the other occurrence, and the call rebinds at EXECUTE
	conn.Execute("PREPARE p AS SELECT cpp_tmpl_with(?, [1.5])").Drain();
	auto prepared_type = FirstColumnType(conn.Execute("EXECUTE p(2)"));
	REQUIRE(prepared_type.rfind("DECIMAL", 0) == 0);
	REQUIRE(bind_types.size() == 2);
	REQUIRE(bind_types[1] == bind_types[0] + "[]");
}

TEST_CASE("Stable C++API: nested templates and several templates", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto t = factory.CreateTemplateType("T");
	auto k = factory.CreateTemplateType("K");
	auto v = factory.CreateTemplateType("V");

	// LIST(LIST(T)) -> LIST(T), as flatten
	auto flatten = MakeRecorder(factory, "cpp_tmpl_flatten");
	flatten.GetSignature().AddParameter("xss", ListOf(factory, ListOf(factory, t))).SetReturnType(ListOf(factory, t));
	conn.Register(flatten);
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_flatten([[1], [2, 3]])")) == "INTEGER[]");
	REQUIRE(bind_types == std::vector<std::string> {"INTEGER[][]"});

	// MAP(K, V) -> LIST(V); the names compare case-insensitively
	auto values = MakeRecorder(factory, "cpp_tmpl_values");
	values.GetSignature()
	    .AddParameter("m", MapOf(factory, k, v))
	    .SetReturnType(ListOf(factory, factory.CreateTemplateType("v")));
	conn.Register(values);
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_values(MAP {'a': 1.5})")) == "DECIMAL(2,1)[]");
	REQUIRE(bind_types == std::vector<std::string> {"MAP(VARCHAR, DECIMAL(2,1))"});

	// MAP(K, V) and K -> V, as map_extract_value: the key argument is cast to the key type
	auto extract = MakeRecorder(factory, "cpp_tmpl_extract");
	extract.GetSignature().AddParameter("m", MapOf(factory, k, v)).AddParameter("key", k).SetReturnType(v);
	conn.Register(extract);
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_extract(MAP {1::BIGINT: 'x'}, 1::INTEGER)")) == "VARCHAR");
	REQUIRE(bind_types == std::vector<std::string> {"MAP(BIGINT, VARCHAR)", "BIGINT"});
	REQUIRE(exec_types == std::vector<std::string> {"MAP(BIGINT, VARCHAR)", "BIGINT"});
}

TEST_CASE("Stable C++API: a variadic template", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto t = factory.CreateTemplateType("T");

	// *args T -> T, as greatest
	auto pick = MakeRecorder(factory, "cpp_tmpl_pick");
	pick.GetSignature().AddArgs("args", t).SetReturnType(t);
	conn.Register(pick);
	REQUIRE(FirstColumnType(conn.Execute("SELECT cpp_tmpl_pick(1::INTEGER, 2::BIGINT, 3::SMALLINT)")) == "BIGINT");
	REQUIRE(bind_types == std::vector<std::string> {"BIGINT", "BIGINT", "BIGINT"});
	REQUIRE(exec_types == std::vector<std::string> {"BIGINT", "BIGINT", "BIGINT"});

	// each promotion step is listed
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_tmpl_pick(1::INTEGER, 2::BIGINT, DATE '2020-01-01')"),
	                    Catch::Contains("- 'INTEGER', from first occurrence") &&
	                        Catch::Contains("- 'BIGINT', by promoting 'INTEGER' + 'BIGINT'") &&
	                        Catch::Contains("- 'DATE', which is incompatible with the previously inferred type"));
	// with no arguments, nothing determines T
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_tmpl_pick()"),
	                    Catch::Contains("Cannot deduce template type 'T', it is not determined by the arguments"));
}

TEST_CASE("Stable C++API: overloads with a template parameter", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto integer = factory.ParseType("INTEGER");
	auto t = factory.CreateTemplateType("T");

	auto concrete = ScalarFunction::Create(factory);
	concrete.SetName("cpp_tmpl_over").SetExecCallback(ConstantExec<1>);
	concrete.GetSignature()
	    .AddParameter("a", factory.ParseType("VARCHAR"))
	    .AddParameter("b", factory.ParseType("VARCHAR"))
	    .SetReturnType(integer);
	conn.Register(concrete);

	auto templated = ScalarFunction::Create(factory);
	templated.SetName("cpp_tmpl_over").SetExecCallback(ConstantExec<2>);
	templated.GetSignature().AddParameter("a", t).AddParameter("b", ListOf(factory, t)).SetReturnType(integer);
	conn.Register(templated);

	// a concrete overload wins over the templated one
	REQUIRE(CollectInts(conn.Execute("SELECT cpp_tmpl_over('x', 'y')")) == std::vector<int32_t> {1});
	REQUIRE(CollectInts(conn.Execute("SELECT cpp_tmpl_over(1, [2])")) == std::vector<int32_t> {2});
	// a deduction failure leaves the other overloads, and is named when none matches
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_tmpl_over([1], [1])"),
	                    Catch::Contains("No function matches") && Catch::Contains("Cannot deduce template type 'T'"));
}

TEST_CASE("Stable C++API: an aggregate bind sees the bound template types", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto t = factory.CreateTemplateType("T");

	auto function = MakeCount(factory, "cpp_tmpl_count");
	function.GetSignature()
	    .AddParameter("x", t)
	    .AddParameter("bins", ListOf(factory, t))
	    .SetReturnType(factory.ParseType("BIGINT"));
	conn.Register(function);

	auto result = conn.Execute("SELECT cpp_tmpl_count(i, [2.5])::INTEGER FROM (VALUES (1), (2), (3)) t(i)");
	REQUIRE(CollectInts(std::move(result)) == std::vector<int32_t> {3});
	REQUIRE(bind_types == std::vector<std::string> {"DECIMAL(11,1)", "DECIMAL(11,1)[]"});
	REQUIRE(exec_types == std::vector<std::string> {"DECIMAL(11,1)", "DECIMAL(11,1)[]"});

	// an array of bins is cast to a list before the bind
	result = conn.Execute("SELECT cpp_tmpl_count(i, [1, 2]::INTEGER[2])::INTEGER FROM (VALUES (1)) t(i)");
	REQUIRE(CollectInts(std::move(result)) == std::vector<int32_t> {1});
	REQUIRE(bind_types == std::vector<std::string> {"INTEGER", "INTEGER[]"});

	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT cpp_tmpl_count(i, [DATE '2020-01-01']) FROM (VALUES (1)) t(i)"),
	                       Exception, HasErrorCode(DUCKDB_V2_ERROR_QUERY_BINDER));
}

TEST_CASE("Stable C++API: calls with templates survive a plan round trip", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto t = factory.CreateTemplateType("T");

	auto scalar = ScalarFunction::Create(factory);
	scalar.SetName("cpp_tmpl_rt").SetExecCallback(ConstantExec<7>);
	scalar.GetSignature()
	    .AddParameter("x", t)
	    .AddParameter("xs", ListOf(factory, t))
	    .SetReturnType(factory.ParseType("INTEGER"));
	conn.Register(scalar);
	auto aggregate = MakeCount(factory, "cpp_tmpl_rt_count");
	aggregate.GetSignature()
	    .AddParameter("x", t)
	    .AddParameter("bins", ListOf(factory, t))
	    .SetReturnType(factory.ParseType("BIGINT"));
	conn.Register(aggregate);

	conn.Execute("SET debug_verify_serializer = true").Drain();
	REQUIRE(CollectInts(conn.Execute("SELECT cpp_tmpl_rt(i, [2.5]) FROM range(2) t(i)")) ==
	        std::vector<int32_t> {7, 7});
	REQUIRE(CollectInts(conn.Execute("SELECT cpp_tmpl_rt_count(i, [1, 2]::INTEGER[2])::INTEGER FROM range(4) t(i)")) ==
	        std::vector<int32_t> {4});
}

TEST_CASE("Stable C++API: template signatures that a call cannot determine are rejected", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto t = factory.CreateTemplateType("T");
	const auto integer = factory.ParseType("INTEGER");

	// only the return type uses the template
	{
		auto function = ScalarFunction::Create(factory);
		function.SetName("cpp_tmpl_return_only").SetExecCallback(ConstantExec<1>);
		function.GetSignature().AddParameter("a", integer).SetReturnType(t);
		REQUIRE_THROWS_WITH(conn.Register(function),
		                    Catch::Contains("uses the template type 'T', which no parameter determines"));
	}
	// another template than the parameters use
	{
		auto function = MakeCount(factory, "cpp_tmpl_other");
		function.GetSignature().AddParameter("a", t).SetReturnType(factory.CreateTemplateType("U"));
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// a template in a named STRUCT cannot be inferred
	{
		auto function = ScalarFunction::Create(factory);
		function.SetName("cpp_tmpl_struct").SetExecCallback(ConstantExec<1>);
		std::vector<TypeParam> fields;
		fields.emplace_back("a", Value::Create(factory, t));
		auto struct_type = factory.CreateType(LogicalTypeId::STRUCT, fields);
		function.GetSignature().AddParameter("s", struct_type).SetReturnType(integer);
		REQUIRE_THROWS_WITH(conn.Register(function), Catch::Contains("nests a template in another type"));
	}
	// a templated parameter has no default value
	{
		auto function = ScalarFunction::Create(factory);
		REQUIRE_THROWS_MATCHES(function.GetSignature().AddParameter("a", t, Value::Create(factory, int32_t(1))),
		                       InvalidInputException, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// only scalar and aggregate functions take templates
	{
		auto function = PragmaFunction::Create(factory);
		function.SetName("cpp_tmpl_pragma").SetQueryCallback(AnswerQuery);
		function.GetSignature().AddParameter("a", t);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
}
