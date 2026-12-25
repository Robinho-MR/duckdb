#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include "httplib.hpp"

#include <atomic>
#include <chrono>
#include <functional>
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

namespace {

//! A loopback server for the per-request HTTP options
struct OptionsServer {
	duckdb_httplib::Server server;
	std::thread listener;
	int port = 0;
	std::atomic<int> flaky_hits {0};
	std::atomic<int> broken_hits {0};

	OptionsServer() {
		server.Get("/slow", [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1000));
			response.set_content("late", "text/plain");
		});
		server.Get("/flaky", [this](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			flaky_hits++;
			response.status = 500;
		});
		server.Get("/redirect", [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.status = 302;
			response.set_header("Location", "/target");
		});
		server.Get("/target", [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.set_content("target", "text/plain");
		});
		server.Get("/big", [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.set_content(std::string(10000, 'x'), "application/octet-stream");
		});
		server.Get("/broken_then_slow", [this](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			if (broken_hits++ > 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1000));
				response.set_content("late", "text/plain");
				return;
			}
			response.set_content_provider(1000, "application/octet-stream",
			                              [](size_t offset, size_t, duckdb_httplib::DataSink &sink) {
				                              return offset == 0 && sink.write("0123456789abcdef", 16);
			                              });
		});
		server.Get("/broken", [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.set_content_provider(1000, "application/octet-stream",
			                              [](size_t offset, size_t, duckdb_httplib::DataSink &sink) {
				                              return offset == 0 && sink.write("0123456789abcdef", 16);
			                              });
		});
		port = server.bind_to_any_port("127.0.0.1");
		REQUIRE(port > 0);
		listener = std::thread([this]() { server.listen_after_bind(); });
		server.wait_until_ready();
	}
	~OptionsServer() {
		server.stop();
		listener.join();
	}
	HttpRequest Request(const std::string &path) const {
		HttpRequest request;
		request.url = "http://127.0.0.1:" + std::to_string(port) + path;
		return request;
	}
};

std::function<void(Context &)> options_body;

void RunOptionsBody(PragmaFunction::ExecInput &input) {
	options_body(input.GetContext());
}

std::string LocationOf(const HttpResponse &response) {
	for (auto &header : response.headers) {
		if (header.first == "Location" || header.first == "location") {
			return header.second;
		}
	}
	return std::string();
}

} // namespace

TEST_CASE("Stable C++API: HTTP requests set their own timeout, retries, redirects and size cap", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto function = PragmaFunction::Create(conn.GetFactory());
	function.SetName("cpp_http_options").SetExecCallback(RunOptionsBody);
	conn.Register(function);
	OptionsServer server;
	bool built_in = true;
	options_body = [&](Context &context) {
		built_in = context.GetInstanceRef().GetHttpTransportName() == "Built-In";
		if (!built_in) {
			// DuckDB was built without its own client, and no extension provides one
			return;
		}
		auto ref = context.GetInstanceRef();
		for (bool through_ref : {false, true}) {
			CAPTURE(through_ref);
			auto send = [&](const HttpRequest &request) {
				return through_ref ? ref.SendHttpRequest(request) : context.SendHttpRequest(request);
			};
			auto request = server.Request("/slow");
			request.timeout_ms = 200;
			request.retries = 0;
			auto response = send(request);
			REQUIRE(response.status == 0);
			REQUIRE(!response.error.empty());

			request = server.Request("/flaky");
			request.retries = 0;
			server.flaky_hits = 0;
			response = send(request);
			REQUIRE(response.status == 500);
			REQUIRE(server.flaky_hits == 1);
			request.retries = 1;
			server.flaky_hits = 0;
			send(request);
			REQUIRE(server.flaky_hits == 2);

			request = server.Request("/redirect");
			REQUIRE(send(request).body == "target");
			request.follow_redirects = false;
			response = send(request);
			REQUIRE(response.status == 302);
			REQUIRE(LocationOf(response) == "/target");

			request = server.Request("/big");
			response = send(request);
			REQUIRE(response.body.size() == 10000);
			REQUIRE(!response.body_truncated);
			request.max_response_size = 64;
			request.retries = 0;
			response = send(request);
			REQUIRE(response.status == 200);
			REQUIRE(response.error.empty());
			REQUIRE(response.body == std::string(64, 'x'));
			REQUIRE(response.body_truncated);

			// a transfer that broke off after the status keeps it, with the reason in `error`
			request = server.Request("/broken");
			request.retries = 0;
			response = send(request);
			REQUIRE(response.status == 200);
			REQUIRE(!response.error.empty());
			REQUIRE(response.body == "0123456789abcdef");

			// the response describes the last attempt, which got no status here
			request = server.Request("/broken_then_slow");
			request.retries = 1;
			request.timeout_ms = 300;
			server.broken_hits = 0;
			response = send(request);
			REQUIRE(response.status == 0);
			REQUIRE(!response.error.empty());
			REQUIRE(response.body.empty());
			REQUIRE(server.broken_hits == 2);
		}
	};
	conn.Execute("PRAGMA cpp_http_options").Drain();
	options_body = nullptr;
}
