#include "catch.hpp"
#include "duckdb_cpp.hpp"

#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: ExpressionExecutor and RenderStringLiteral.
// ---------------------------------------------------------------------------

using namespace duckdb::cxx;

namespace {

std::vector<LogicalType> Types(Factory &factory, const std::vector<std::string> &names) {
	std::vector<LogicalType> types;
	for (const auto &name : names) {
		types.push_back(factory.ParseType(name));
	}
	return types;
}

std::vector<std::string> Rows(const Vector &vector) {
	std::vector<std::string> rows;
	for (idx_t i = 0; i < vector.GetSize(); i++) {
		auto value = vector.GetValue(i);
		rows.push_back(value.IsNull() ? "NULL" : value.ToText());
	}
	return rows;
}

} // namespace

TEST_CASE("Stable C++API: RenderStringLiteral quotes text for SQL", "[cpp_api]") {
	REQUIRE(RenderStringLiteral("abc") == "'abc'");
	REQUIRE(RenderStringLiteral("") == "''");
	REQUIRE(RenderStringLiteral("it's") == "'it''s'");
	REQUIRE(RenderStringLiteral("''") == "''''''");
}

TEST_CASE("Stable C++API: ExpressionExecutor evaluates a scalar expression", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto inputs = Types(factory, {"INTEGER", "VARCHAR"});

	DataChunk input(factory, inputs);
	auto a = input.GetVector(0);
	auto b = input.GetVector(1);
	a.SetSize(3);
	b.SetSize(3);
	for (idx_t i = 0; i < 3; i++) {
		a.SetValue(i, Value::Create(factory, static_cast<int32_t>(i + 1)));
		b.SetValue(i, Value::Create(factory, varchar_t("v" + std::to_string(i))));
	}
	b.SetNull(2);

	// a type built from data, written into the text as a quoted string: the field name holds a quote
	const auto type_text = std::string("STRUCT(\"it's\" INTEGER)");
	auto executor = ExpressionExecutor::Create(
	    factory, "CAST({'it''s': a} AS " + type_text + ") IS NOT NULL AND b || " + RenderStringLiteral("'") + " <> ''",
	    {"a", "b"}, inputs);
	REQUIRE(executor.GetKind() == ExpressionExecutorKind::SCALAR);
	REQUIRE(executor.GetReturnType().ToText() == "BOOLEAN");
	std::vector<LogicalType> result_types;
	result_types.push_back(executor.GetReturnType());
	DataChunk result(factory, result_types);
	auto out = result.GetVector(0);
	executor.Execute(input, out);
	REQUIRE(Rows(out) == std::vector<std::string> {"true", "true", "NULL"});

	auto concat = ExpressionExecutor::Create(factory, "b || " + RenderStringLiteral("it's"), {"a", "b"}, inputs);
	DataChunk strings(factory, Types(factory, {"VARCHAR"}));
	auto string_out = strings.GetVector(0);
	concat.Execute(input, string_out);
	REQUIRE(Rows(string_out) == std::vector<std::string> {"v0it's", "v1it's", "NULL"});

	// errors surface as exceptions
	REQUIRE_THROWS_WITH(ExpressionExecutor::Create(factory, "c", {"a", "b"}, inputs), Catch::Contains("c"));
	REQUIRE_THROWS_WITH(ExpressionExecutor::Create(factory, "a", {"a"}, inputs), Catch::Contains("input names"));
	REQUIRE_THROWS_WITH(executor.Update(input), Catch::Contains("scalar"));
	REQUIRE_THROWS_WITH(executor.Execute(input, string_out), Catch::Contains("result vector"));
}

TEST_CASE("Stable C++API: ExpressionExecutor computes an aggregate", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto inputs = Types(factory, {"INTEGER"});

	DataChunk input(factory, inputs);
	auto a = input.GetVector(0);
	a.SetSize(4);
	for (idx_t i = 0; i < 4; i++) {
		a.SetValue(i, Value::Create(factory, static_cast<int32_t>(i)));
	}

	auto executor = ExpressionExecutor::Create(factory, "max(a + 1)", {"a"}, inputs);
	REQUIRE(executor.GetKind() == ExpressionExecutorKind::AGGREGATE);
	std::vector<LogicalType> result_types;
	result_types.push_back(executor.GetReturnType());
	DataChunk result(factory, result_types);
	auto out = result.GetVector(0);
	executor.Update(input);
	executor.Update(input);
	executor.Finalize(out);
	REQUIRE(Rows(out) == std::vector<std::string> {"4"});
	// a second finalize gives the aggregate over no rows
	executor.Finalize(out);
	REQUIRE(Rows(out) == std::vector<std::string> {"NULL"});
	REQUIRE_THROWS_WITH(executor.Execute(input, out), Catch::Contains("aggregate"));
}
