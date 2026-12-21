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

TEST_CASE("Stable C++API: ExpressionExecutor selects the rows a predicate is true for", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto inputs = Types(factory, {"INTEGER"});
	DataChunk input(factory, inputs);
	auto a = input.GetVector(0);
	a.SetSize(5);
	for (idx_t i = 0; i < 5; i++) {
		a.SetValue(i, Value::Create(factory, static_cast<int32_t>(i)));
	}
	a.SetNull(3);

	auto executor = ExpressionExecutor::Create(factory, "a % 2 = 1 OR a = 4", {"a"}, inputs);
	std::vector<uint32_t> selected(5);
	REQUIRE(executor.Select(input, nullptr, 5, selected.data()) == 2);
	REQUIRE(std::vector<uint32_t>(selected.begin(), selected.begin() + 2) == std::vector<uint32_t> {1, 4});
	// a selection is refined in place
	std::vector<uint32_t> rows {0, 1, 2, 4};
	REQUIRE(executor.Select(input, rows.data(), 4, rows.data()) == 2);
	REQUIRE(std::vector<uint32_t>(rows.begin(), rows.begin() + 2) == std::vector<uint32_t> {1, 4});
	// the first rows only, leaving the chunk as it was
	REQUIRE(executor.Select(input, nullptr, 2, selected.data()) == 1);
	REQUIRE(a.GetSize() == 5);
	std::vector<uint32_t> unordered {4, 1};
	REQUIRE_THROWS_WITH(executor.Select(input, unordered.data(), 2, selected.data()), Catch::Contains("increasing"));
	REQUIRE(executor.Select(input, nullptr, 0, nullptr) == 0);
	REQUIRE_THROWS_WITH(executor.Select(input, nullptr, 6, selected.data()), Catch::Contains("the chunk has 5"));
	auto not_boolean = ExpressionExecutor::Create(factory, "a + 1", {"a"}, inputs);
	REQUIRE_THROWS_WITH(not_boolean.Select(input, nullptr, 5, selected.data()), Catch::Contains("BOOLEAN"));
}

namespace {

//! Executors created from the predicates offered to cpp_exec_probe, and the column of the function each input holds
std::vector<ExpressionExecutor> probe_executors;
std::vector<idx_t> probe_columns;

void ProbeBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	input.AddResultColumn("a", factory.ParseType("INTEGER"));
	input.AddResultColumn("b", factory.ParseType("VARCHAR"));
}

void ProbeExec(TableFunction::ExecInput &input) {
	input.GetOutputChunk().GetVector(0).SetSize(0);
}

// Called while the query is optimized and again as the scan starts; the last call is the one that matters
void ProbePushdown(TableFunction::FilterPushdownInput &input) {
	probe_executors.clear();
	probe_columns.clear();
	auto &factory = input.GetContext().GetFactory();
	std::vector<LogicalType> types;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		probe_columns.push_back(input.GetColumnIndex(i));
		types.push_back(factory.ParseType(probe_columns.back() == 0 ? "INTEGER" : "VARCHAR"));
	}
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto filter = input.GetFilter(i);
		// a predicate reads at least one input
		REQUIRE_THROWS_WITH(ExpressionExecutor::Create(factory, filter, {}), Catch::Contains("inputs"));
		probe_executors.push_back(ExpressionExecutor::Create(factory, filter, types));
	}
}

} // namespace

TEST_CASE("Stable C++API: ExpressionExecutor created from the predicates offered to a table function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName("cpp_exec_probe");
	function.SetBindCallback(ProbeBind).SetExecCallback(ProbeExec).SetFilterPushdownCallback(ProbePushdown);
	conn.Register(function);

	const std::vector<int32_t> a_rows {5, 2, 3, 1, 7};
	const std::vector<std::string> b_rows {"x", "y", "z", "w", "yy"};
	conn.Execute("SELECT count(*) FROM cpp_exec_probe() WHERE a > 1 AND b <> 'y'").Drain();
	REQUIRE(!probe_executors.empty());

	// the predicates are gone: the executors evaluate their copies on chunks laid out as the columns offered
	std::vector<LogicalType> types;
	for (auto column : probe_columns) {
		types.push_back(factory.ParseType(column == 0 ? "INTEGER" : "VARCHAR"));
	}
	DataChunk input(factory, types);
	for (idx_t i = 0; i < probe_columns.size(); i++) {
		auto vector = input.GetVector(i);
		vector.SetSize(a_rows.size());
		for (idx_t row = 0; row < a_rows.size(); row++) {
			vector.SetValue(row, probe_columns[i] == 0 ? Value::Create(factory, a_rows[row])
			                                           : Value::Create(factory, varchar_t(b_rows[row])));
		}
	}
	std::vector<uint32_t> rows {0, 1, 2, 3, 4};
	idx_t count = rows.size();
	for (auto &executor : probe_executors) {
		count = executor.Select(input, rows.data(), count, rows.data());
	}
	rows.resize(count);
	REQUIRE(rows == std::vector<uint32_t> {0, 2, 4});
	probe_executors.clear();
}
