#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <optional>
#include <string>
#include <thread>

// ---------------------------------------------------------------------------
// Stable C++ API tests: InstanceRef, a weak reference to a database taken from a context, and HTTP requests sent
// through DuckDB's HTTP layer, with the settings of a context or of the database.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::optional<InstanceRef> captured_instance;
HttpResponse context_response;

// An address nothing listens on: the request gets no response
HttpRequest UnreachableRequest() {
	HttpRequest request;
	request.url = "http://127.0.0.1:1/";
	return request;
}

void CapturePragma(PragmaFunction::ExecInput &input) {
	auto &context = input.GetContext();
	captured_instance = context.GetInstanceRef();
	context_response = context.SendHttpRequest(UnreachableRequest());
}

} // namespace

TEST_CASE("Stable C++API: a weak reference to the database outlives the callback, not the database", "[cpp_api]") {
	{
		auto db = Instance(":memory:");
		auto conn = db.Connect();
		auto &factory = conn.GetFactory();
		auto function = PragmaFunction::Create(factory);
		function.SetName("cpp_capture_instance").SetExecCallback(CapturePragma);
		conn.Register(function);
		conn.Execute("SET GLOBAL threads = 3").Drain();
		conn.Execute("PRAGMA cpp_capture_instance").Drain();

		REQUIRE(context_response.status == 0);
		REQUIRE(!context_response.error.empty());

		REQUIRE(captured_instance.has_value());
		auto ref = *captured_instance;
		REQUIRE(ref.IsAlive());
		REQUIRE(ref.IsSame(*captured_instance));
		auto threads = ref.GetSetting("threads");
		REQUIRE(threads.has_value());
		REQUIRE(threads->ToText() == "3");
		REQUIRE(!ref.GetSetting("cpp_no_such_setting").has_value());
		REQUIRE(!ref.TryAutoloadExtension("cpp_no_such_extension"));
		REQUIRE(!ref.GetHttpTransportName().empty());
		auto response = ref.SendHttpRequest(UnreachableRequest());
		REQUIRE(response.status == 0);
		REQUIRE(!response.error.empty());
	}
	// the reference did not keep the database open
	REQUIRE(!captured_instance->IsAlive());
	auto copy = *captured_instance;
	REQUIRE(copy.IsSame(*captured_instance));
	REQUIRE_THROWS_MATCHES(captured_instance->GetSetting("threads"), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_CONFIGURATION_INVALID));
	captured_instance.reset();
}

TEST_CASE("Stable C++API: a weak reference opens connections from another thread", "[cpp_api]") {
	{
		auto db = Instance(":memory:");
		auto conn = db.Connect();
		auto function = PragmaFunction::Create(conn.GetFactory());
		function.SetName("cpp_capture_instance_connect").SetExecCallback(CapturePragma);
		conn.Register(function);
		conn.Execute("CREATE TABLE t AS SELECT 42 AS x").Drain();
		conn.Execute("PRAGMA cpp_capture_instance_connect").Drain();
		REQUIRE(captured_instance.has_value());
		auto ref = *captured_instance;
		std::string seen;
		std::thread worker([&]() {
			auto other = ref.Connect();
			auto result = other.Execute("SELECT x FROM t");
			auto chunk = result.FetchChunk();
			seen = chunk.GetVector(0).GetValue(0).ToText();
		});
		worker.join();
		REQUIRE(seen == "42");
	}
	REQUIRE_THROWS_MATCHES(captured_instance->Connect(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_CONFIGURATION_INVALID));
	captured_instance.reset();
}

TEST_CASE("Stable C++API: a weak reference logs with the current log configuration", "[cpp_api]") {
	{
		auto db = Instance(":memory:");
		auto conn = db.Connect();
		auto function = PragmaFunction::Create(conn.GetFactory());
		function.SetName("cpp_capture_instance_log").SetExecCallback(CapturePragma);
		conn.Register(function);
		conn.Execute("PRAGMA cpp_capture_instance_log").Drain();
		REQUIRE(captured_instance.has_value());
		auto ref = *captured_instance;
		ref.Log(LogLevel::LOG_INFO, "cpp ref log while off");
		// enabled after the reference was taken, and on another connection
		conn.Execute("SET enable_logging = true").Drain();
		std::thread worker([&]() { ref.Log(LogLevel::LOG_INFO, "cpp ref log"); });
		worker.join();
		auto result = conn.Execute("SELECT count(*) FILTER (message = 'cpp ref log' AND scope = 'DATABASE'), "
		                           "count(*) FILTER (message = 'cpp ref log while off') FROM duckdb_logs");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetVector(0).GetValue(0).ToText() == "1");
		REQUIRE(chunk.GetVector(1).GetValue(0).ToText() == "0");
	}
	REQUIRE_THROWS_MATCHES(captured_instance->Log(LogLevel::LOG_INFO, "closed"), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_CONFIGURATION_INVALID));
	captured_instance.reset();
}
