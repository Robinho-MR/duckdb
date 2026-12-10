#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <cstdlib>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: what extensions that wrap other systems rely on. Bind replace, typed kwargs, unnamed
// parameters, debug options, SQL literals, and a context's connection, environment and extension autoloading.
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

void SetEnvironmentVariable(const char *name, const char *value) {
#ifdef _WIN32
	_putenv_s(name, value);
#else
	setenv(name, value, 1);
#endif
}

void UnsetEnvironmentVariable(const char *name) {
#ifdef _WIN32
	_putenv_s(name, "");
#else
	unsetenv(name);
#endif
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

void EnvironmentReplace(TableFunction::BindReplaceInput &input) {
	auto name = std::string(input.GetConstantArgument(0).Get<varchar_t>());
	auto value = input.GetContext().GetEnvironmentVariable(name);
	input.ReplaceWithQuery("SELECT " + (value ? Literal(input, *value) : std::string("NULL")) + " AS v");
}

void ConnectReplace(TableFunction::BindReplaceInput &input) {
	auto connection = input.GetContext().Connect();
	// the new connection sees committed state only, outside the caller's transaction
	auto rows = CollectText(connection.Execute("SELECT count(*) FROM cpp_seen"));
	input.ReplaceWithQuery("SELECT " + Literal(input, rows.at(0)) + " AS v");
}

// cpp_repository(name): the stored repository's host and path, and whether json was installed from it
void RepositoryReplace(TableFunction::BindReplaceInput &input) {
	auto name = std::string(input.GetConstantArgument(0).Get<varchar_t>());
	auto &context = input.GetContext();
	auto repository = context.GetExtensionRepository(name);
	auto installed = context.IsExtensionInstalledFrom("json", name);
	std::string text = repository ? "host=" + repository->host + " path=" + repository->path : "absent";
	text += installed ? " installed" : " not installed";
	input.ReplaceWithQuery("SELECT " + Literal(input, text) + " AS v");
}

void AutoloadReplace(TableFunction::BindReplaceInput &input) {
	auto name = std::string(input.GetConstantArgument(0).Get<varchar_t>());
	input.GetContext().AutoloadExtension(name);
	input.ReplaceWithQuery("SELECT 'loaded' AS v");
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

TEST_CASE("Stable C++API: a context's environment, connection and autoloading", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto varchar = factory.ParseType("VARCHAR");

	auto environment = MakeReplaced(factory, "cpp_env", EnvironmentReplace);
	environment.GetSignature().AddParameter("name", varchar);
	conn.Register(environment);
	auto connect = MakeReplaced(factory, "cpp_connect_count", ConnectReplace);
	conn.Register(connect);
	auto repository = MakeReplaced(factory, "cpp_repository", RepositoryReplace);
	repository.GetSignature().AddParameter("name", varchar);
	conn.Register(repository);
	auto autoload = MakeReplaced(factory, "cpp_autoload", AutoloadReplace);
	autoload.GetSignature().AddParameter("name", varchar);
	conn.Register(autoload);

	SetEnvironmentVariable("DUCKDB_CPP_API_TEST_ENV", "it's set");
	UnsetEnvironmentVariable("DUCKDB_CPP_API_TEST_UNSET");
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_env('DUCKDB_CPP_API_TEST_ENV')")) ==
	        std::vector<std::string> {"it's set"});
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_env('DUCKDB_CPP_API_TEST_UNSET')")) ==
	        std::vector<std::string> {"NULL"});

	conn.Execute("CREATE TABLE cpp_seen AS SELECT 1 AS i").Drain();
	conn.Execute("BEGIN").Drain();
	conn.Execute("INSERT INTO cpp_seen VALUES (2)").Drain();
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_connect_count()")) == std::vector<std::string> {"1"});
	conn.Execute("COMMIT").Drain();
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_connect_count()")) == std::vector<std::string> {"2"});

	// a loaded extension is not loaded again, an unknown one fails
	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_autoload('core_functions')")) ==
	        std::vector<std::string> {"loaded"});
	REQUIRE_THROWS(conn.Execute("SELECT * FROM cpp_autoload('cpp_no_such_extension')").Drain());

	REQUIRE(CollectText(conn.Execute("SELECT * FROM cpp_repository('cpp-no-such-repository.example.com')")) ==
	        std::vector<std::string> {"absent not installed"});

	conn.Execute("SET enable_external_access = false").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_repository('cpp-no-such-repository.example.com')").Drain(),
	                    Catch::Contains("Permission"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_env('DUCKDB_CPP_API_TEST_ENV')").Drain(),
	                    Catch::Contains("Permission"));
	UnsetEnvironmentVariable("DUCKDB_CPP_API_TEST_ENV");
}

TEST_CASE("Stable C++API: debug custom options", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto option = CustomOption::Create(factory);
	option.SetName("cpp_debug_setting").SetType(factory.ParseType("BOOLEAN")).SetDebug();
	conn.Register(option);

	// listed only among the debug settings, and set like any other
	REQUIRE(CollectText(conn.Execute("SELECT count(*) FROM duckdb_settings() WHERE name = 'cpp_debug_setting'")) ==
	        std::vector<std::string> {"0"});
	REQUIRE(CollectText(
	            conn.Execute("SELECT count(*) FROM duckdb_settings(debug := true) WHERE name = 'cpp_debug_setting'")) ==
	        std::vector<std::string> {"1"});
	conn.Execute("SET cpp_debug_setting = true").Drain();
	REQUIRE(CollectText(conn.Execute("SELECT current_setting('cpp_debug_setting')")) ==
	        std::vector<std::string> {"true"});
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
