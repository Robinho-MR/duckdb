#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <atomic>
#include <memory>
#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: an HttpClient registered on a database sends the requests of its HTTP layer, every method
// included, with DuckDB's retries around it.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct Seen {
	std::atomic<int> attempts {0};
	HttpMethod method = HttpMethod::HTTP_GET;
	std::string url;
	std::string body;
	std::string content_type;
	std::string custom_header;
	bool had_context = false;
	std::string params_url;
	bool params_had_context = false;
	std::optional<bool> verify;
	bool keep_alive = true;
};

Seen seen;

class FakeClient final : public HttpClient {
public:
	void InitializeParams(Context *context, std::string_view url, Params &params) override {
		seen.params_had_context = context != nullptr;
		seen.params_url = std::string(url);
		params.SetRetries(1, 0, 1);
		params.SetVerifyCertificate(true);
		params.SetKeepAlive(false);
	}

	void Send(Context *context, const Request &request, Response &response) override {
		seen.attempts++;
		seen.had_context = context != nullptr;
		seen.method = request.GetMethod();
		seen.url = std::string(request.GetUrl());
		seen.body = std::string(request.GetBody());
		seen.content_type = std::string(request.GetContentType());
		seen.verify = request.GetVerifyCertificate();
		seen.keep_alive = request.GetKeepAlive();
		seen.custom_header.clear();
		for (auto &header : request.GetHeaders()) {
			if (header.first == "X-Custom") {
				seen.custom_header = std::string(header.second);
			}
		}
		auto url = request.GetUrl();
		if (url.size() >= 7 && url.substr(url.size() - 7) == "/broken") {
			throw IOException("the fake client broke");
		}
		if (url.size() >= 8 && url.substr(url.size() - 8) == "/refused") {
			response.SetError(HttpRequestError::CONNECT, "refused");
			return;
		}
		response.SetStatus(200, "OK");
		response.AddHeader("Content-Type", "text/plain");
		REQUIRE(response.WriteBody("got:"));
		REQUIRE(response.WriteBody(request.GetBody()));
	}
};

HttpRequest pending;
HttpResponse received;
std::string received_error;

void SendPragma(PragmaFunction::ExecInput &input) {
	received = HttpResponse();
	received_error.clear();
	try {
		received = input.GetContext().SendHttpRequest(pending);
	} catch (std::exception &ex) {
		received_error = ex.what();
	}
}

void RegisterSender(Connection &conn) {
	auto function = PragmaFunction::Create(conn.GetFactory());
	function.SetName("cpp_send_http").SetExecCallback(SendPragma);
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: an HttpClient sends the requests of DuckDB's HTTP layer", "[cpp_api]") {
	seen.attempts = 0;
	auto db = Instance(":memory:");
	db.RegisterHttpClient("cpp-fake", std::make_unique<FakeClient>());
	auto conn = db.Connect();
	RegisterSender(conn);

	pending = HttpRequest();
	pending.method = HttpMethod::HTTP_POST;
	pending.url = "http://fake.invalid/items";
	pending.body = "{\"id\":7}";
	pending.headers = {{"X-Custom", "on"}};
	conn.Execute("PRAGMA cpp_send_http").Drain();
	REQUIRE(received_error.empty());
	REQUIRE(received.status == 200);
	REQUIRE(received.body == "got:{\"id\":7}");
	REQUIRE(received.headers.size() == 1);
	REQUIRE(seen.method == HttpMethod::HTTP_POST);
	REQUIRE(seen.url == pending.url);
	REQUIRE(seen.custom_header == "on");
	REQUIRE(seen.had_context);
	REQUIRE(seen.params_had_context);
	REQUIRE(seen.params_url == pending.url);
	REQUIRE(seen.verify == std::optional<bool>(true));
	REQUIRE(!seen.keep_alive);

	pending.method = HttpMethod::HTTP_PATCH;
	pending.content_type = "application/merge-patch+json";
	conn.Execute("PRAGMA cpp_send_http").Drain();
	REQUIRE(received.status == 200);
	REQUIRE(seen.method == HttpMethod::HTTP_PATCH);
	REQUIRE(seen.content_type == "application/merge-patch+json");

	// no response: retried once, as InitializeParams said
	seen.attempts = 0;
	pending = HttpRequest();
	pending.url = "http://fake.invalid/refused";
	conn.Execute("PRAGMA cpp_send_http").Drain();
	REQUIRE(received.status == 0);
	REQUIRE(received.error.find("refused") != std::string::npos);
	REQUIRE(seen.attempts == 2);

	// an exception fails the request without a retry
	seen.attempts = 0;
	pending.url = "http://fake.invalid/broken";
	conn.Execute("PRAGMA cpp_send_http").Drain();
	REQUIRE(received_error.find("the fake client broke") != std::string::npos);
	REQUIRE(seen.attempts == 1);

	// the name is what the transport reports
	auto function = PragmaFunction::Create(conn.GetFactory());
	static std::string transport;
	function.SetName("cpp_transport_name").SetExecCallback([](PragmaFunction::ExecInput &input) {
		transport = input.GetContext().GetInstanceRef().GetHttpTransportName();
	});
	conn.Register(function);
	conn.Execute("PRAGMA cpp_transport_name").Drain();
	REQUIRE(transport == "cpp-fake");
}

TEST_CASE("Stable C++API: an HttpClient needs a client and a name", "[cpp_api]") {
	auto db = Instance(":memory:");
	REQUIRE_THROWS_MATCHES(db.RegisterHttpClient("x", nullptr), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	REQUIRE_THROWS_MATCHES(db.RegisterHttpClient("", std::make_unique<FakeClient>()), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
}
