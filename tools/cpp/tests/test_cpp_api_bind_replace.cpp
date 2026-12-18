#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: a table function replacing its call by a query, typed **kwargs, unnamed parameters, and
// values rendered as SQL literals to build such queries with.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::vector<std::string> CollectText(QueryResult result) {
	std::vector<std::string> out;
	while (auto chunk = result.FetchChunk()) {
		auto vector = chunk.GetVector(0);
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			auto value = vector.GetValue(i);
			out.push_back(value.IsNull() ? "NULL" : value.ToText());
		}
	}
	return out;
}

// The bind and exec callbacks a call that is not replaced runs: one VARCHAR column, no rows.
void EmptyBind(TableFunction::BindInput &input) {
	input.AddResultColumn("v", input.GetContext().GetFactory().ParseType("VARCHAR"));
}

void EmptyExec(TableFunction::ExecInput &input) {
	input.GetOutputChunk().GetVector(0).SetSize(0);
}

TableFunction MakeReplaced(Factory &factory, const std::string &name, TableFunction::BindReplaceCallback callback) {
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.SetBindCallback(EmptyBind).SetExecCallback(EmptyExec).SetBindReplaceCallback(callback);
	return function;
}

std::string Literal(FunctionBindInput &input, const std::string &text) {
	return Value::Create(input.GetContext().GetFactory(), varchar_t(text)).ToSQLString();
}

// cpp_repeat(text, n): `text` n times as rows of a range, or the plain bind when n is negative
void RepeatReplace(TableFunction::BindReplaceInput &input) {
	auto text = std::string(input.GetConstantArgument(0).Get<varchar_t>());
	auto count = input.GetConstantArgument(1).Get<int64_t>();
	if (count < 0) {
		return;
	}
	std::string query = "SELECT " + Literal(input, text) + " AS v FROM range(" + std::to_string(count) + ")";
	auto suffix = input.FindArg("suffix");
	if (suffix) {
		// an explicit NULL is passed through, an omitted option not at all
		auto value = input.GetConstantArgument(*suffix);
		query = "SELECT v || " + (value.IsNull() ? std::string("'<null>'") : value.ToSQLString()) + " AS v FROM (" +
		        query + ")";
	}
	input.ReplaceWithQuery("SELECT 'replaced first' AS v");
	input.ReplaceWithQuery(query);
}

void BadReplace(TableFunction::BindReplaceInput &input) {
	input.ReplaceWithQuery("CREATE TABLE cpp_never (i INTEGER)");
}

} // namespace

TEST_CASE("Stable C++API: table function bind replace with typed kwargs", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto repeat = MakeReplaced(factory, "cpp_repeat", RepeatReplace);
	repeat.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter(factory.ParseType("VARCHAR"));
		sig.AddParameter(factory.ParseType("BIGINT"));
		sig.AddTypedKwarg("opts", "suffix", factory.ParseType("VARCHAR"));
	});
	conn.Register(repeat);

	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_repeat('it''s', 2)")) ==
	        std::vector<std::string> {"it's", "it's"});
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_repeat('a', 1, suffix := 42)")) ==
	        std::vector<std::string> {"a42"});
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_repeat('a', 1, suffix := NULL)")) ==
	        std::vector<std::string> {"a<null>"});
	// not replaced: the plain bind runs
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_repeat('a', -1)")).empty());
	// typed kwargs accept only the options they declare
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_repeat('a', 1, other := 1)").Drain(), Catch::Contains("other"));
	// the parameters have no names to pass them by
	REQUIRE_THROWS(conn.Execute("SELECT * FROM cpp_repeat('a', 1, n := 1)").Drain());

	auto bad = MakeReplaced(factory, "cpp_bad_replace", BadReplace);
	conn.Register(bad);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_bad_replace()").Drain(), Catch::Contains("SELECT"));

	// a typed kwargs parameter of another name, or after an untyped one, is refused
	auto sig_errors = TableFunction::Create(factory);
	sig_errors.WithSignature([&](FunctionSignature &sig) {
		sig.AddTypedKwarg("opts", "a", factory.ParseType("BIGINT"));
		REQUIRE_THROWS_MATCHES(sig.AddTypedKwarg("other", "b", factory.ParseType("BIGINT")), Exception,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	});
	auto untyped = TableFunction::Create(factory);
	untyped.WithSignature([&](FunctionSignature &sig) {
		sig.AddKwargs("opts", factory.ParseType("BIGINT"));
		REQUIRE_THROWS_MATCHES(sig.AddTypedKwarg("opts", "b", factory.ParseType("BIGINT")), Exception,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	});
}

TEST_CASE("Stable C++API: values as SQL literals", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const std::vector<Value> values = [&]() {
		std::vector<Value> result;
		result.push_back(Value::Create(factory, varchar_t("it's")));
		result.push_back(Value::Create(factory, int64_t {-5}));
		result.push_back(Value::Create(factory, true));
		result.push_back(Value::CreateNull(factory, factory.ParseType("INTEGER")));
		std::vector<Value> items;
		items.push_back(Value::Create(factory, varchar_t("a")));
		items.push_back(Value::Create(factory, varchar_t("b'")));
		result.push_back(Value::CreateList(factory, items));
		return result;
	}();
	for (auto &value : values) {
		auto literal = value.ToSQLString();
		INFO(literal);
		// the literal evaluates back to an equal value
		auto type = value.GetLogicalType().ToText();
		auto rows = CollectText(conn.Execute("SELECT ((" + literal + ")::" + type + ")::VARCHAR"));
		REQUIRE(rows == std::vector<std::string> {value.IsNull() ? "NULL" : value.ToText()});
	}
	REQUIRE(values[0].ToSQLString() == "'it''s'");
	REQUIRE(values[1].ToSQLString() == "-5");
	REQUIRE(values[3].ToSQLString() == "NULL::INTEGER");
}
