#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <cstdlib>
#include <optional>
#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: what a context offers an extension that wraps another system: a connection of its own, the
// process environment, autoloading, extension repositories and the database types registered so far.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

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

std::string ArgumentText(PragmaFunction::ExecInput &input) {
	return std::string(input.GetConstantArgument(0).Get<varchar_t>().view());
}

// What the last pragma found
std::string found;

void EnvironmentPragma(PragmaFunction::ExecInput &input) {
	auto value = input.GetContext().GetEnvironmentVariable(ArgumentText(input));
	found = value ? "set:" + *value : "unset";
}

void ConnectPragma(PragmaFunction::ExecInput &input) {
	auto connection = input.GetContext().Connect();
	// the new connection sees committed state only, outside the caller's transaction
	auto result = connection.Execute("SELECT count(*)::VARCHAR FROM cpp_seen");
	auto chunk = result.FetchChunk();
	found = chunk.GetVector(0).GetValue(0).ToText();
}

void AutoloadPragma(PragmaFunction::ExecInput &input) {
	input.GetContext().AutoloadExtension(ArgumentText(input));
	found = "loaded";
}

void RepositoryPragma(PragmaFunction::ExecInput &input) {
	auto name = ArgumentText(input);
	auto &context = input.GetContext();
	auto repository = context.GetExtensionRepository(name);
	found = repository ? "host=" + repository->host + " path=" + repository->path : "absent";
	found += context.IsExtensionInstalledFrom("json", name) ? " installed" : " not installed";
}

void DatabaseTypePragma(PragmaFunction::ExecInput &input) {
	auto type = input.GetContext().FindDatabaseType(ArgumentText(input));
	found = type ? "registered by '" + *type + "'" : "none";
}

void RegisterPragma(Connection &conn, const std::string &name, PragmaFunction::ExecCallback callback,
                    bool with_argument = true) {
	auto &factory = conn.GetFactory();
	auto function = PragmaFunction::Create(factory);
	function.SetName(name).SetExecCallback(callback);
	if (with_argument) {
		function.GetSignature().AddArgs("name", factory.ParseType("VARCHAR"));
	}
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: a context reads the environment, opens connections and loads extensions", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterPragma(conn, "cpp_env", EnvironmentPragma);
	RegisterPragma(conn, "cpp_connect_count", ConnectPragma, false);
	RegisterPragma(conn, "cpp_autoload", AutoloadPragma);
	RegisterPragma(conn, "cpp_repository", RepositoryPragma);

	SetEnvironmentVariable("DUCKDB_CPP_API_TEST_ENV", "it's set");
	UnsetEnvironmentVariable("DUCKDB_CPP_API_TEST_UNSET");
	conn.Execute("PRAGMA cpp_env('DUCKDB_CPP_API_TEST_ENV')").Drain();
	REQUIRE(found == "set:it's set");
	conn.Execute("PRAGMA cpp_env('DUCKDB_CPP_API_TEST_UNSET')").Drain();
	REQUIRE(found == "unset");

	conn.Execute("CREATE TABLE cpp_seen AS SELECT 1 AS i").Drain();
	conn.Execute("BEGIN").Drain();
	conn.Execute("INSERT INTO cpp_seen VALUES (2)").Drain();
	conn.Execute("PRAGMA cpp_connect_count").Drain();
	REQUIRE(found == "1");
	conn.Execute("COMMIT").Drain();
	conn.Execute("PRAGMA cpp_connect_count").Drain();
	REQUIRE(found == "2");

	// a loaded extension is not loaded again, an unknown one fails
	conn.Execute("PRAGMA cpp_autoload('core_functions')").Drain();
	REQUIRE(found == "loaded");
	REQUIRE_THROWS(conn.Execute("PRAGMA cpp_autoload('cpp_no_such_extension')").Drain());

	conn.Execute("PRAGMA cpp_repository('cpp-no-such-repository.example.com')").Drain();
	REQUIRE(found == "absent not installed");

	// reading the environment and the extension directory is external access
	conn.Execute("SET enable_external_access = false").Drain();
	REQUIRE_THROWS_MATCHES(conn.Execute("PRAGMA cpp_repository('cpp-no-such-repository.example.com')").Drain(),
	                       Exception, HasErrorCode(DUCKDB_V2_ERROR_CONFIGURATION_PERMISSION));
	REQUIRE_THROWS_MATCHES(conn.Execute("PRAGMA cpp_env('DUCKDB_CPP_API_TEST_ENV')").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_CONFIGURATION_PERMISSION));
	UnsetEnvironmentVariable("DUCKDB_CPP_API_TEST_ENV");
}

TEST_CASE("Stable C++API: a context finds the database types registered so far", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterPragma(conn, "cpp_database_type", DatabaseTypePragma);

	// DuckDB registers this one itself, through no extension
	conn.Execute("PRAGMA cpp_database_type('__open_file__')").Drain();
	REQUIRE(found == "registered by ''");
	conn.Execute("PRAGMA cpp_database_type('__OPEN_FILE__')").Drain();
	REQUIRE(found == "registered by ''");
	conn.Execute("PRAGMA cpp_database_type('cpp_no''such_type')").Drain();
	REQUIRE(found == "none");
}
