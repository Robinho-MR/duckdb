#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <optional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: a scalar function that takes a lambda, cpp_transform(l, lambda x[, i]), which applies the
// lambda to the elements of a list, with i the 1-based position of the element.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

//! The parameter types of the lambda the last resolve types callback saw
std::string lambda_parameter_types;

void TransformLambda(ScalarFunction::LambdaInput &input) {
	const auto parameter_count = input.GetParameterCount();
	if (parameter_count > 2) {
		throw InvalidInputException("cpp_transform takes a lambda with one or two parameters");
	}
	// the call binds first with the argument as passed, an ARRAY, and again with it cast to the LIST(ANY) parameter
	auto list_type = input.GetArgType(0);
	input.SetParameterType(0, list_type.GetTypeId() == LogicalTypeId::ARRAY ? list_type.GetArrayChildType()
	                                                                        : list_type.GetListChildType());
	if (parameter_count == 2) {
		input.SetParameterType(1, input.GetContext().GetFactory().CreateType(LogicalTypeId::BIGINT));
	}
}

void TransformResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	auto lambda = input.GetLambda(1);
	lambda_parameter_types.clear();
	for (idx_t i = 0; i < lambda.GetParameterCount(); i++) {
		lambda_parameter_types += (i ? "," : "") + lambda.GetParameterType(i).ToText();
	}
	auto &factory = input.GetContext().GetFactory();
	std::vector<TypeParam> params;
	params.emplace_back(Value::Create(factory, lambda.GetReturnType()));
	input.SetReturnType(factory.CreateType(LogicalTypeId::LIST, params));
}

struct TransformState {
	TransformState(const BoundExpression &lambda, Context &context)
	    : executor(lambda, context), parameter_count(lambda.GetParameterCount()), return_type(lambda.GetReturnType()) {
	}

	BoundExpressionExecutor executor;
	idx_t parameter_count;
	LogicalType return_type;
};

void TransformInit(ScalarFunction::InitInput &input) {
	input.SetInitData<TransformState>(input.GetLambda(1), input.GetContext());
}

void TransformExec(ScalarFunction::ExecInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto &state = input.GetInitData<TransformState>();
	auto lists = input.GetArg(0);
	auto children = lists.GetChild(0);
	auto captures = input.GetArg(1);
	const auto list_view = lists.GetView();
	auto result = input.GetResult();
	result.SetSize(input.GetRowCount());

	std::vector<LogicalType> scratch_types;
	scratch_types.push_back(factory.CreateType(LogicalTypeId::BIGINT));
	scratch_types.push_back(state.return_type.Copy());
	DataChunk scratch(factory, scratch_types);
	auto positions = scratch.GetVector(0);
	auto lambda_results = scratch.GetVector(1);
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		if (!list_view.IsValid(row)) {
			result.SetNull(row);
			continue;
		}
		const auto &entry = list_view.Data<list_entry_t>()[list_view.SelAt(row)];
		if (entry.length == 0) {
			result.SetValue(row, Value::CreateList(factory, state.return_type));
			continue;
		}
		positions.SetSize(entry.length);
		std::vector<idx_t> rows(state.parameter_count * entry.length);
		std::vector<idx_t> capture_rows(entry.length, row);
		for (idx_t i = 0; i < entry.length; i++) {
			rows[i] = entry.offset + i;
			if (state.parameter_count == 2) {
				positions.SetValue(i, Value::Create(factory, static_cast<int64_t>(i + 1)));
				rows[entry.length + i] = i;
			}
		}
		std::vector<const Vector *> parameters {&children, &positions};
		parameters.resize(state.parameter_count);
		state.executor.ExecuteLambda(entry.length, parameters, rows.data(), &captures, capture_rows.data(),
		                             lambda_results);
		std::vector<Value> values;
		for (idx_t i = 0; i < entry.length; i++) {
			values.push_back(lambda_results.GetValue(i));
		}
		result.SetValue(row, Value::CreateList(factory, values));
	}
}

void LambdaRegister(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto transform = ScalarFunction::Create(factory);
	transform.SetName("cpp_transform")
	    .SetLambdaCallback(TransformLambda)
	    .SetResolveTypesCallback(TransformResolveTypes);
	transform.SetInitCallback(TransformInit).SetExecCallback(TransformExec);
	transform.SetNullHandling(FunctionNullHandling::SPECIAL);
	std::vector<TypeParam> any_element;
	any_element.emplace_back(Value::Create(factory, factory.CreateType(LogicalTypeId::ANY)));
	transform.GetSignature()
	    .AddParameter("l", factory.CreateType(LogicalTypeId::LIST, any_element))
	    .AddParameter("f", factory.CreateType(LogicalTypeId::LAMBDA))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	conn.Register(transform);
}

std::string LambdaFirstText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto value = chunk.GetVector(0).GetValue(0);
	REQUIRE_FALSE(value.IsNull());
	return std::string(value.Get<varchar_t>().view());
}

} // namespace

TEST_CASE("Stable C++API: a scalar function applies its lambda to the elements of a list", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	LambdaRegister(conn);

	REQUIRE(LambdaFirstText(conn, "SELECT cpp_transform([1, 2, 3], lambda x: x * 10)::VARCHAR") == "[10, 20, 30]");
	REQUIRE(lambda_parameter_types == "INTEGER");
	REQUIRE(LambdaFirstText(conn, "SELECT cpp_transform(['a', 'b'], lambda x, i: x || i)::VARCHAR") == "[a1, b2]");
	REQUIRE(lambda_parameter_types == "VARCHAR,BIGINT");
	REQUIRE(LambdaFirstText(conn, "SELECT typeof(cpp_transform([1, 2], lambda x: x::VARCHAR))") == "VARCHAR[]");
	REQUIRE(LambdaFirstText(conn, "SELECT cpp_transform([]::INTEGER[], lambda x: x + 1)::VARCHAR") == "[]");
	REQUIRE(LambdaFirstText(conn, "SELECT (cpp_transform(NULL::INTEGER[], lambda x: x + 1) IS NULL)::VARCHAR") ==
	        "true");

	// the body reads the columns of each row
	conn.Execute("CREATE TABLE cpp_lambda_t AS SELECT i, [i, i * 2, NULL] AS l, 'r' || i AS s FROM range(3) t(i)")
	    .Drain();
	REQUIRE(LambdaFirstText(conn,
	                        "SELECT list(cpp_transform(l, lambda x, i: x + i * 100 + len(s)) ORDER BY i)::VARCHAR "
	                        "FROM cpp_lambda_t") == "[[102, 202, NULL], [103, 204, NULL], [104, 206, NULL]]");
	REQUIRE(LambdaFirstText(conn, "SELECT list(cpp_transform(l, lambda x: s) ORDER BY i)::VARCHAR FROM cpp_lambda_t") ==
	        "[[r0, r0, r0], [r1, r1, r1], [r2, r2, r2]]");
	// nested lambdas: the inner lambda reads the parameter of the outer one
	REQUIRE(LambdaFirstText(conn,
	                        "SELECT cpp_transform([[1, 2], [3]], lambda x: cpp_transform(x, lambda y: y + len(x)))"
	                        "::VARCHAR") == "[[3, 4], [4]]");

	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_transform([1], lambda a, b, c: a)").Drain(),
	                    Catch::Contains("one or two parameters"));

	// a LIST(ANY) parameter takes an array cast to a list, and refuses anything but a list when it binds the lambda
	REQUIRE(LambdaFirstText(conn, "SELECT cpp_transform([1, 2, 3]::INTEGER[3], lambda x: x * 10)::VARCHAR") ==
	        "[10, 20, 30]");
	REQUIRE(lambda_parameter_types == "INTEGER");
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_transform(1, lambda x: x)").Drain(),
	                    Catch::Contains("Invalid LIST argument during lambda function binding!"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_transform('abc', lambda x: x)").Drain(),
	                    Catch::Contains("Invalid LIST argument during lambda function binding!"));
}

TEST_CASE("Stable C++API: a function with a LAMBDA parameter needs a lambda callback", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto function = ScalarFunction::Create(factory);
	function.SetName("cpp_no_lambda_callback").SetExecCallback(TransformExec);
	function.GetSignature()
	    .AddParameter("l", factory.CreateType(LogicalTypeId::ANY))
	    .AddParameter("f", factory.CreateType(LogicalTypeId::LAMBDA))
	    .SetReturnType(factory.CreateType(LogicalTypeId::BIGINT));
	REQUIRE_THROWS_WITH(conn.Register(function), Catch::Contains("must set a lambda callback"));
}

namespace {

//! The argument type the last resolve types callback of cpp_list_any_len saw
std::string list_any_arg_type;

void ListAnyLenResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	list_any_arg_type = input.GetArgType(0).ToText();
	input.SetReturnType(input.GetContext().GetFactory().CreateType(LogicalTypeId::BIGINT));
}

void ListAnyLenBind(ScalarFunction::BindInput &input) {
}

void ListAnyLenExec(ScalarFunction::ExecInput &input) {
	auto &factory = input.GetContext().GetFactory();
	const auto list_view = input.GetArg(0).GetView();
	auto result = input.GetResult();
	result.SetSize(input.GetRowCount());
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		if (!list_view.IsValid(row)) {
			result.SetNull(row);
			continue;
		}
		const auto &entry = list_view.Data<list_entry_t>()[list_view.SelAt(row)];
		result.SetValue(row, Value::Create(factory, static_cast<int64_t>(entry.length)));
	}
}

} // namespace

TEST_CASE("Stable C++API: a LIST(ANY) parameter takes a list of any element type", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto function = ScalarFunction::Create(factory);
	function.SetName("cpp_list_any_len")
	    .SetResolveTypesCallback(ListAnyLenResolveTypes)
	    .SetBindCallback(ListAnyLenBind)
	    .SetExecCallback(ListAnyLenExec)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	std::vector<TypeParam> any_element;
	any_element.emplace_back(Value::Create(factory, factory.CreateType(LogicalTypeId::ANY)));
	function.GetSignature()
	    .AddParameter("l", factory.CreateType(LogicalTypeId::LIST, any_element))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	conn.Register(function);

	REQUIRE(LambdaFirstText(conn, "SELECT cpp_list_any_len([1, 2, 3])::VARCHAR") == "3");
	REQUIRE(list_any_arg_type == "INTEGER[]");
	REQUIRE(LambdaFirstText(conn, "SELECT cpp_list_any_len(['a', 'b'])::VARCHAR") == "2");
	REQUIRE(list_any_arg_type == "VARCHAR[]");
	// a NULL cannot be cast to LIST(ANY), so the bind callback sees it as it is
	REQUIRE(LambdaFirstText(conn, "SELECT (cpp_list_any_len(NULL) IS NULL)::VARCHAR") == "true");
	REQUIRE(list_any_arg_type.find("NULL") != std::string::npos);
}

namespace {

//! A field of a STRUCT value, if it has one of that name
std::optional<Value> StructField(const Value &value, const std::string &name) {
	if (value.IsNull()) {
		return std::nullopt;
	}
	auto type = value.GetLogicalType();
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		if (type.GetStructChildName(i) == name) {
			return value.GetChild(i);
		}
	}
	return std::nullopt;
}

//! The elements of the result have the statistics of the body for those of the elements of the list
void TransformStats(ScalarFunction::StatsInput &input) {
	auto list_stats = input.GetArgStats(0);
	auto element_stats = StructField(list_stats.GetValue(), "child_stats");
	if (!element_stats) {
		return;
	}
	std::vector<Value> parameter_stats;
	parameter_stats.push_back(std::move(*element_stats));
	auto body_stats = input.GetLambdaStats(1, parameter_stats);
	if (!body_stats) {
		return;
	}
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("child_stats", std::move(*body_stats));
	auto result = input.GetResultStats();
	result.SetValue(Value::CreateStruct(input.GetContext().GetFactory(), fields));
	result.SetCanHaveNull(list_stats.CanHaveNull());
	result.SetCanHaveValid(list_stats.CanHaveValid());
}

std::string LambdaAnalyzedPlan(Connection &conn, const std::string &sql) {
	auto result = conn.Execute("EXPLAIN ANALYZE " + sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto value = chunk.GetVector(1).GetValue(0);
	REQUIRE_FALSE(value.IsNull());
	return std::string(value.Get<varchar_t>().view());
}

} // namespace

TEST_CASE("Stable C++API: a lambda function prunes row groups by the statistics of its body", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto transform = ScalarFunction::Create(factory);
	transform.SetName("cpp_transform_stats")
	    .SetLambdaCallback(TransformLambda)
	    .SetResolveTypesCallback(TransformResolveTypes);
	transform.SetInitCallback(TransformInit).SetExecCallback(TransformExec).SetStatsCallback(TransformStats);
	transform.SetNullHandling(FunctionNullHandling::SPECIAL);
	std::vector<TypeParam> any_element;
	any_element.emplace_back(Value::Create(factory, factory.CreateType(LogicalTypeId::ANY)));
	transform.GetSignature()
	    .AddParameter("l", factory.CreateType(LogicalTypeId::LIST, any_element))
	    .AddParameter("f", factory.CreateType(LogicalTypeId::LAMBDA))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	conn.Register(transform);

	// three row groups
	conn.Execute("CREATE TABLE cpp_lambda_rg AS SELECT [i + 0.5] AS ld, i % 2 AS c FROM range(368640) t(i)").Drain();
	const std::string pruned = " FROM cpp_lambda_rg WHERE list_contains(cpp_transform_stats(ld, lambda x: floor(x)), "
	                           "300000)";
	REQUIRE(LambdaFirstText(conn, "SELECT count(*)::VARCHAR" + pruned) == "1");
	REQUIRE(LambdaAnalyzedPlan(conn, "SELECT count(*)" + pruned).find("Row Groups Scanned: 1 / 3") !=
	        std::string::npos);

	// a lambda that reads another column or the index scans every row group
	const std::string with_column =
	    " FROM cpp_lambda_rg WHERE list_contains(cpp_transform_stats(ld, lambda x: floor(x) + c), 300000)";
	REQUIRE(LambdaFirstText(conn, "SELECT count(*)::VARCHAR" + with_column) == "2");
	REQUIRE(LambdaAnalyzedPlan(conn, "SELECT count(*)" + with_column).find("Row Groups Scanned: 1 / 3") ==
	        std::string::npos);
	const std::string with_index =
	    " FROM cpp_lambda_rg WHERE list_contains(cpp_transform_stats(ld, lambda x, i: floor(x) + i), 300001)";
	REQUIRE(LambdaFirstText(conn, "SELECT count(*)::VARCHAR" + with_index) == "1");
	REQUIRE(LambdaAnalyzedPlan(conn, "SELECT count(*)" + with_index).find("Row Groups Scanned: 1 / 3") ==
	        std::string::npos);
}

TEST_CASE("Stable C++API: list_reduce sets the fields of a NULL STRUCT row to NULL", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	const std::string lists = "(VALUES (1, [{'s': 'a string too long to be inlined', 'n': 1}, {'s': 'b', 'n': 2}]), "
	                          "(2, NULL), (3, [{'s': 'c', 'n': 3}])) t(i, l)";
	const char *reductions[] = {
	    "list_reduce(l, lambda a, b: {'s': a.s || b.s, 'n': a.n + b.n})",
	    "list_reduce(l, lambda a, b: {'s': a.s || b.s, 'n': a.n + b.n}, {'s': 'init', 'n': 0})",
	};
	for (auto reduction : reductions) {
		auto result = conn.Execute("SELECT " + std::string(reduction) + " FROM " + lists + " ORDER BY i");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk);
		REQUIRE(chunk.GetRowCount() == 3);
		auto structs = chunk.GetVector(0);
		REQUIRE_FALSE(structs.GetValue(0).IsNull());
		REQUIRE(structs.GetValue(1).IsNull());
		REQUIRE_FALSE(structs.GetValue(2).IsNull());
		for (idx_t field = 0; field < 2; field++) {
			auto child = structs.GetChild(field);
			REQUIRE_FALSE(child.GetValue(0).IsNull());
			REQUIRE(child.GetValue(1).IsNull());
			REQUIRE_FALSE(child.GetValue(2).IsNull());
		}
	}
}
