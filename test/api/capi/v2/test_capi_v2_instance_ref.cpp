#include "test_capi_v2.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "httplib.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>

// ---------------------------------------------------------------------------
// V2 instance reference tests: building HTTP requests, the argument checks of the reference and response
// functions, and the per-request HTTP options against a loopback server: GET through DuckDB's built-in client, PUT
// through a test transport, as the built-in client sends GET only.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

TEST_CASE("V2 instance ref: an HTTP request is built and destroyed", "[capi_v2]") {
	duckdb_v2_http_request_handle request = nullptr;
	REQUIRE(duckdb_v2_http_request_create(DUCKDB_V2_HTTP_METHOD_PUT, nullptr, 3, &request, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(request == nullptr);
	REQUIRE(duckdb_v2_http_request_create(DUCKDB_V2_HTTP_METHOD_PUT, "http://localhost/x", 18, &request, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(request != nullptr);
	REQUIRE(duckdb_v2_http_request_set_header(request, "X-A", 3, "1", 1, nullptr) == DUCKDB_V2_ERROR_NONE);
	// an empty value is a value
	REQUIRE(duckdb_v2_http_request_set_header(request, "x-a", 3, nullptr, 0, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_request_set_header(request, "X-A", 3, nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_request_set_body(request, "abc", 3, "text/plain", 10, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_request_set_body(request, nullptr, 3, nullptr, 0, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_request_set_body(nullptr, nullptr, 0, nullptr, 0, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_http_request_destroy(&request);
	REQUIRE(request == nullptr);
	duckdb_v2_http_request_destroy(&request);
	duckdb_v2_http_request_destroy(nullptr);
}

TEST_CASE("V2 instance ref: null handles are refused", "[capi_v2]") {
	duckdb_v2_instance_ref_handle ref = nullptr;
	REQUIRE(duckdb_v2_context_get_instance_ref(nullptr, &ref, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	bool alive = true;
	REQUIRE(duckdb_v2_instance_ref_is_alive(nullptr, &alive, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_http_response_handle response = nullptr;
	REQUIRE(duckdb_v2_instance_ref_http_request(nullptr, nullptr, &response, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_context_http_request(nullptr, nullptr, &response, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	int32_t status = 0;
	REQUIRE(duckdb_v2_http_response_get_status(nullptr, &status, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_instance_ref_destroy(&ref);
	duckdb_v2_instance_ref_destroy(nullptr);
	duckdb_v2_http_response_destroy(&response);
	duckdb_v2_http_response_destroy(nullptr);
}

namespace http_options {

//! A loopback server with the paths the per-request options are tested on, for GET and PUT
struct LoopbackServer {
	duckdb_httplib::Server server;
	std::thread listener;
	int port = 0;
	std::atomic<int> flaky_hits {0};
	std::atomic<int> throttled_hits {0};
	std::atomic<int> broken_hits {0};
	//! The client ports GET /port was requested from
	std::mutex ports_lock;
	std::set<int> ports;

	LoopbackServer() {
		auto slow = [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1000));
			response.set_content("late", "text/plain");
		};
		auto flaky = [this](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			flaky_hits++;
			response.status = 500;
			response.set_content("broken", "text/plain");
		};
		auto throttled = [this](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			throttled_hits++;
			response.status = 503;
			response.set_content("busy", "text/plain");
		};
		auto redirect = [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.status = 302;
			response.set_header("Location", "/target");
		};
		auto target = [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.set_content("target", "text/plain");
		};
		auto big = [](const duckdb_httplib::Request &, duckdb_httplib::Response &response) {
			response.set_header("X-Big", "1");
			response.set_content(std::string(10000, 'x'), "application/octet-stream");
		};
		server.Get("/slow", slow);
		server.Get("/flaky", flaky);
		server.Get("/throttled", throttled);
		server.Get("/redirect", redirect);
		server.Get("/target", target);
		server.Get("/big", big);
		server.Get("/port", [this](const duckdb_httplib::Request &request, duckdb_httplib::Response &response) {
			std::lock_guard<std::mutex> guard(ports_lock);
			ports.insert(request.remote_port);
			response.set_content("port", "text/plain");
		});
		// announces 1000 bytes, sends 16 and closes the connection
		// the first transfer breaks off after the status, the next ones answer after 1 s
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
				                              if (offset > 0) {
					                              return false;
				                              }
				                              return sink.write("0123456789abcdef", 16);
			                              });
		});
		server.Put("/slow", slow);
		server.Put("/flaky", flaky);
		server.Put("/throttled", throttled);
		server.Put("/redirect", redirect);
		server.Put("/target", target);
		server.Put("/big", big);
		port = server.bind_to_any_port("127.0.0.1");
		REQUIRE(port > 0);
		listener = std::thread([this]() { server.listen_after_bind(); });
		server.wait_until_ready();
	}
	~LoopbackServer() {
		server.stop();
		listener.join();
	}
	std::string Url(const std::string &path) const {
		return "http://127.0.0.1:" + std::to_string(port) + path;
	}
};

//! A transport that sends GET and PUT with httplib, configured from the request's HTTP parameters as the built-in
//! client is, so that the options of a PUT request can be tested without httpfs
class TestClient : public duckdb::HTTPClient {
public:
	TestClient(duckdb::HTTPParams &params, const std::string &proto_host_port) : HTTPClient(proto_host_port) {
		client = duckdb::make_uniq<duckdb_httplib::Client>(proto_host_port);
		Initialize(params);
	}
	bool CanReuse(const duckdb::HTTPParams &) const override {
		// only a provider whose policy allows reuse gets a client back from the pool
		return true;
	}
	void Initialize(duckdb::HTTPParams &params) override {
		auto sec = static_cast<time_t>(params.timeout);
		auto usec = static_cast<time_t>(params.timeout_usec);
		client->set_follow_location(params.follow_location);
		client->set_keep_alive(params.keep_alive);
		client->set_write_timeout(sec, usec);
		client->set_read_timeout(sec, usec);
		client->set_connection_timeout(sec, usec);
	}
	duckdb::unique_ptr<duckdb::HTTPResponse> Get(duckdb::GetRequestInfo &info) override {
		duckdb_httplib::Headers headers(info.headers.begin(), info.headers.end());
		return Transform(client->Get(info.path, headers));
	}
	duckdb::unique_ptr<duckdb::HTTPResponse> Put(duckdb::PutRequestInfo &info) override {
		if (info.path == "/broken_then_slow" && put_broken_attempts++ > 0) {
			// a later attempt gets no response at all
			auto result = duckdb::make_uniq<duckdb::HTTPResponse>(duckdb::HTTPStatusCode::INVALID);
			result->request_error = {duckdb::HTTPRequestErrorType::TIMEOUT, "Read timeout"};
			return result;
		}
		if (info.path == "/broken" || info.path == "/broken_then_slow") {
			// as a transport that reports the status of a transfer that broke off after it, like httpfs
			auto result = duckdb::make_uniq<duckdb::HTTPResponse>(duckdb::HTTPStatusCode::OK_200);
			result->body = "0123456789abcdef";
			result->request_error = {duckdb::HTTPRequestErrorType::TRANSPORT, "Failed to read connection"};
			return result;
		}
		duckdb_httplib::Headers headers(info.headers.begin(), info.headers.end());
		return Transform(client->Put(info.path, headers, duckdb::const_char_ptr_cast(info.buffer_in),
		                             info.buffer_in_len, info.content_type));
	}
	duckdb::unique_ptr<duckdb::HTTPResponse> Head(duckdb::HeadRequestInfo &) override {
		throw duckdb::NotImplementedException("HEAD");
	}
	duckdb::unique_ptr<duckdb::HTTPResponse> Delete(duckdb::DeleteRequestInfo &) override {
		throw duckdb::NotImplementedException("DELETE");
	}
	duckdb::unique_ptr<duckdb::HTTPResponse> Post(duckdb::PostRequestInfo &) override {
		throw duckdb::NotImplementedException("POST");
	}
	duckdb::unique_ptr<duckdb::HTTPResponse> Options(duckdb::OptionsRequestInfo &) override {
		throw duckdb::NotImplementedException("OPTIONS");
	}

private:
	static duckdb::unique_ptr<duckdb::HTTPResponse> Transform(const duckdb_httplib::Result &res) {
		if (res.error() != duckdb_httplib::Error::Success) {
			auto result = duckdb::make_uniq<duckdb::HTTPResponse>(duckdb::HTTPStatusCode::INVALID);
			result->request_error = {duckdb::HTTPRequestErrorType::UNKNOWN, duckdb_httplib::to_string(res.error())};
			return result;
		}
		auto result = duckdb::make_uniq<duckdb::HTTPResponse>(duckdb::HTTPUtil::ToStatusCode(res->status));
		result->body = res->body;
		for (auto &entry : res->headers) {
			result->headers.Append(entry.first, entry.second);
		}
		return result;
	}

	duckdb::unique_ptr<duckdb_httplib::Client> client;

public:
	//! Sends of PUT /broken_then_slow, across clients
	static std::atomic<int> put_broken_attempts;
};

std::atomic<int> TestClient::put_broken_attempts {0};

class TestTransport : public duckdb::HTTPUtil {
public:
	std::string GetName() const override {
		return "capi-v2-test-transport";
	}
	duckdb::unique_ptr<duckdb::HTTPClient> InitializeClient(duckdb::HTTPParams &params,
	                                                        const std::string &proto_host_port) override {
		return duckdb::make_uniq<TestClient>(params, proto_host_port);
	}
};

//! A transport whose clients the transport manager may hand to any session of the database
class SharedTestTransport : public TestTransport {
public:
	duckdb::HTTPTransportReusePolicy GetTransportReusePolicy() const override {
		return duckdb::HTTPTransportReusePolicy::SHARED;
	}
};

//! What a request got back
struct Received {
	int32_t status = -1;
	std::string error;
	std::string body;
	bool truncated = false;
	std::string location;
};

//! The body of the pragma below
std::function<void(duckdb_v2_context_handle)> &PragmaBody() {
	static std::function<void(duckdb_v2_context_handle)> body;
	return body;
}

void RunPragmaBody(duckdb_v2_function_bind_info_handle, duckdb_v2_context_handle context,
                   duckdb_v2_error_info_handle *) {
	PragmaBody()(context);
}

//! Registers the pragma `WithContext` runs on `conn`
void RegisterContextPragma(duckdb_v2_connection_handle conn) {
	static constexpr const char *NAME = "capi_v2_http_options";
	duckdb_v2_pragma_function_handle function = nullptr;
	REQUIRE(duckdb_v2_pragma_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_pragma_function_set_name(function, NAME, strlen(NAME), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_pragma_function_set_exec_callback(function, RunPragmaBody, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto rc = duckdb_v2_connection_register_pragma_function(conn, function, nullptr);
	duckdb_v2_pragma_function_destroy(&function);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
}

//! Runs `body` with the context of a query of `conn`, which has the pragma registered
void WithContext(duckdb_v2_connection_handle conn, std::function<void(duckdb_v2_context_handle)> body) {
	PragmaBody() = std::move(body);
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, "PRAGMA capi_v2_http_options", &result, &err);
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE && status != DUCKDB_V2_RESULT_STEP_STATUS_FINISHED &&
	       status != DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	duckdb_v2_result_destroy(&result);
	PragmaBody() = nullptr;
	std::string error;
	if (err) {
		const char *text = nullptr;
		idx_t length = 0;
		duckdb_v2_error_info_get_text(err, &text, &length);
		error.assign(text ? text : "", length);
		duckdb_v2_error_info_destroy(&err);
	}
	INFO("the query failed: " << error);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED);
}

struct Options {
	uint64_t timeout_ms = 0;
	bool set_retries = false;
	uint64_t retries = 0;
	bool follow = true;
	uint64_t max_size = 0;
};

//! Sends a request with the options through the context, or through a reference taken from it
Received Send(duckdb_v2_context_handle context, bool through_ref, DUCKDB_V2_HTTP_METHOD method, const std::string &url,
              const Options &options) {
	duckdb_v2_http_request_handle request = nullptr;
	REQUIRE(duckdb_v2_http_request_create(method, url.data(), url.size(), &request, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_request_set_body(request, "in", 2, "text/plain", 10, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_request_set_timeout(request, options.timeout_ms, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (options.set_retries) {
		REQUIRE(duckdb_v2_http_request_set_retries(request, options.retries, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_http_request_set_follow_redirects(request, options.follow, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_request_set_max_response_size(request, options.max_size, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_response_handle response = nullptr;
	if (through_ref) {
		duckdb_v2_instance_ref_handle ref = nullptr;
		REQUIRE(duckdb_v2_context_get_instance_ref(context, &ref, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_ref_http_request(ref, request, &response, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_instance_ref_destroy(&ref);
	} else {
		REQUIRE(duckdb_v2_context_http_request(context, request, &response, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_http_request_destroy(&request);
	Received result;
	REQUIRE(duckdb_v2_http_response_get_status(response, &result.status, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *text = nullptr;
	idx_t length = 0;
	REQUIRE(duckdb_v2_http_response_get_error(response, &text, &length, nullptr) == DUCKDB_V2_ERROR_NONE);
	result.error.assign(text, length);
	const void *body = nullptr;
	REQUIRE(duckdb_v2_http_response_get_body(response, &body, &length, nullptr) == DUCKDB_V2_ERROR_NONE);
	result.body.assign(static_cast<const char *>(body), length);
	REQUIRE(duckdb_v2_http_response_get_body_truncated(response, &result.truncated, nullptr) == DUCKDB_V2_ERROR_NONE);
	idx_t count = 0;
	REQUIRE(duckdb_v2_http_response_get_header_count(response, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (idx_t i = 0; i < count; i++) {
		const char *name = nullptr;
		idx_t name_length = 0;
		const char *value = nullptr;
		idx_t value_length = 0;
		REQUIRE(duckdb_v2_http_response_get_header(response, i, &name, &name_length, &value, &value_length, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		if (duckdb::StringUtil::CIEquals(std::string(name, name_length), "Location")) {
			result.location.assign(value, value_length);
		}
	}
	duckdb_v2_http_response_destroy(&response);
	return result;
}

//! The per-request options for one method, through the context and through a reference
void CheckOptions(duckdb_v2_connection_handle conn, DUCKDB_V2_HTTP_METHOD method) {
	LoopbackServer server;
	for (bool through_ref : {false, true}) {
		CAPTURE(through_ref);
		WithContext(conn, [&](duckdb_v2_context_handle context) {
			// timeout: the server answers after 1 s
			Options timeout;
			timeout.timeout_ms = 200;
			timeout.set_retries = true;
			auto received = Send(context, through_ref, method, server.Url("/slow"), timeout);
			REQUIRE(received.status == 0);
			REQUIRE(!received.error.empty());
			received = Send(context, through_ref, method, server.Url("/slow"), Options());
			REQUIRE(received.status == 200);
			REQUIRE(received.body == "late");

			// retries: 0 sends once, 2 sends three times
			Options once;
			once.set_retries = true;
			server.flaky_hits = 0;
			received = Send(context, through_ref, method, server.Url("/flaky"), once);
			REQUIRE(received.status == 500);
			REQUIRE(received.error.empty());
			REQUIRE(server.flaky_hits == 1);
			Options twice;
			twice.set_retries = true;
			twice.retries = 2;
			server.flaky_hits = 0;
			received = Send(context, through_ref, method, server.Url("/flaky"), twice);
			REQUIRE(received.status == 500);
			REQUIRE(server.flaky_hits == 3);
			// a throttled attempt gets no extra retries when retries are off
			server.throttled_hits = 0;
			received = Send(context, through_ref, method, server.Url("/throttled"), once);
			REQUIRE(received.status == 503);
			REQUIRE(server.throttled_hits == 1);

			// redirects: followed by default, else the redirect is the response
			received = Send(context, through_ref, method, server.Url("/redirect"), Options());
			REQUIRE(received.status == 200);
			REQUIRE(received.body == "target");
			Options stay;
			stay.follow = false;
			received = Send(context, through_ref, method, server.Url("/redirect"), stay);
			REQUIRE(received.status == 302);
			REQUIRE(received.location == "/target");

			// the response size cap
			received = Send(context, through_ref, method, server.Url("/big"), Options());
			REQUIRE(received.status == 200);
			REQUIRE(received.body.size() == 10000);
			REQUIRE(!received.truncated);
			Options capped;
			capped.max_size = 100;
			capped.set_retries = true;
			received = Send(context, through_ref, method, server.Url("/big"), capped);
			REQUIRE(received.status == 200);
			REQUIRE(received.error.empty());
			REQUIRE(received.body == std::string(100, 'x'));
			REQUIRE(received.truncated);
			Options roomy;
			roomy.max_size = 10000;
			received = Send(context, through_ref, method, server.Url("/big"), roomy);
			REQUIRE(received.body.size() == 10000);
			REQUIRE(!received.truncated);
		});
	}
}

//! The name of the HTTP layer of `conn`'s database
std::string TransportName(duckdb_v2_connection_handle conn) {
	std::string name;
	WithContext(conn, [&](duckdb_v2_context_handle context) {
		duckdb_v2_instance_ref_handle ref = nullptr;
		REQUIRE(duckdb_v2_context_get_instance_ref(context, &ref, nullptr) == DUCKDB_V2_ERROR_NONE);
		char text[256];
		idx_t length = 0;
		REQUIRE(duckdb_v2_instance_ref_get_http_transport_name(ref, text, sizeof(text), &length, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		name.assign(text, length);
		duckdb_v2_instance_ref_destroy(&ref);
	});
	return name;
}

//! A transfer that broke off after the status keeps it, with the part of the body that arrived and the reason
void CheckBrokenTransfer(duckdb_v2_connection_handle conn, DUCKDB_V2_HTTP_METHOD method) {
	LoopbackServer server;
	WithContext(conn, [&](duckdb_v2_context_handle context) {
		for (bool through_ref : {false, true}) {
			CAPTURE(through_ref);
			Options once;
			once.set_retries = true;
			auto received = Send(context, through_ref, method, server.Url("/broken"), once);
			REQUIRE(received.status == 200);
			REQUIRE(!received.error.empty());
			REQUIRE(received.body == "0123456789abcdef");
			REQUIRE(!received.truncated);
			Options capped;
			capped.set_retries = true;
			capped.max_size = 8;
			received = Send(context, through_ref, method, server.Url("/broken"), capped);
			REQUIRE(received.status == 200);
			REQUIRE(received.body == "01234567");
			REQUIRE(received.truncated);
			// a GET stops at the cap before the break, which is no failure; other methods receive up to the break
			REQUIRE(received.error.empty() == (method == DUCKDB_V2_HTTP_METHOD_GET));
			// the response describes the last attempt: a retry that got no status leaves none of the first one's
			Options retry;
			retry.set_retries = true;
			retry.retries = 1;
			retry.timeout_ms = 300;
			server.broken_hits = 0;
			TestClient::put_broken_attempts = 0;
			received = Send(context, through_ref, method, server.Url("/broken_then_slow"), retry);
			REQUIRE(received.status == 0);
			REQUIRE(!received.error.empty());
			REQUIRE(received.body.empty());
			REQUIRE((server.broken_hits + TestClient::put_broken_attempts) == 2);
			// no response at all: status 0
			received = Send(context, through_ref, method, "http://127.0.0.1:1/", once);
			REQUIRE(received.status == 0);
			REQUIRE(!received.error.empty());
		}
	});
}

} // namespace http_options

TEST_CASE("V2 instance ref: the per-request HTTP options of a GET", "[capi_v2]") {
	EnvFixture fx;
	http_options::RegisterContextPragma(fx.conn);
	if (http_options::TransportName(fx.conn) != "Built-In") {
		// DuckDB was built without its own client, and no extension provides one
		return;
	}
	http_options::CheckOptions(fx.conn, DUCKDB_V2_HTTP_METHOD_GET);
}

TEST_CASE("V2 instance ref: the per-request HTTP options of a PUT", "[capi_v2]") {
	EnvFixture fx;
	http_options::RegisterContextPragma(fx.conn);
	auto &con = *reinterpret_cast<duckdb::Connection *>(fx.conn);
	con.context->db->config.SetHTTPUtil(duckdb::make_shared_ptr<http_options::TestTransport>());
	REQUIRE(http_options::TransportName(fx.conn) == "capi-v2-test-transport");
	http_options::CheckOptions(fx.conn, DUCKDB_V2_HTTP_METHOD_PUT);
}

TEST_CASE("V2 instance ref: a GET whose transfer broke off keeps its status", "[capi_v2]") {
	EnvFixture fx;
	http_options::RegisterContextPragma(fx.conn);
	if (http_options::TransportName(fx.conn) != "Built-In") {
		return;
	}
	http_options::CheckBrokenTransfer(fx.conn, DUCKDB_V2_HTTP_METHOD_GET);
}

TEST_CASE("V2 instance ref: a PUT whose transfer broke off keeps its status", "[capi_v2]") {
	EnvFixture fx;
	http_options::RegisterContextPragma(fx.conn);
	auto &con = *reinterpret_cast<duckdb::Connection *>(fx.conn);
	con.context->db->config.SetHTTPUtil(duckdb::make_shared_ptr<http_options::TestTransport>());
	http_options::CheckBrokenTransfer(fx.conn, DUCKDB_V2_HTTP_METHOD_PUT);
}

TEST_CASE("V2 instance ref: HTTP requests share the pooled connections of the database", "[capi_v2]") {
	EnvFixture fx;
	http_options::RegisterContextPragma(fx.conn);
	auto &con = *reinterpret_cast<duckdb::Connection *>(fx.conn);
	con.context->db->config.SetHTTPUtil(duckdb::make_shared_ptr<http_options::SharedTestTransport>());
	http_options::LoopbackServer server;
	http_options::WithContext(fx.conn, [&](duckdb_v2_context_handle context) {
		for (bool through_ref : {false, true, false}) {
			auto received = http_options::Send(context, through_ref, DUCKDB_V2_HTTP_METHOD_GET, server.Url("/port"),
			                                   http_options::Options());
			REQUIRE(received.status == 200);
		}
	});
	// a pooled client is leased again, not one connection per request
	{
		std::lock_guard<std::mutex> guard(server.ports_lock);
		REQUIRE(server.ports.size() == 1);
	}
	// a transfer that broke off leaves no broken client in the pool: the next request still succeeds
	http_options::WithContext(fx.conn, [&](duckdb_v2_context_handle context) {
		http_options::Options once;
		once.set_retries = true;
		auto received = http_options::Send(context, false, DUCKDB_V2_HTTP_METHOD_GET, server.Url("/broken"), once);
		REQUIRE(!received.error.empty());
		for (bool through_ref : {false, true}) {
			received = http_options::Send(context, through_ref, DUCKDB_V2_HTTP_METHOD_GET, server.Url("/port"), once);
			REQUIRE(received.status == 200);
			REQUIRE(received.error.empty());
			REQUIRE(received.body == "port");
		}
	});
}

TEST_CASE("V2 instance ref: the per-request HTTP options refuse null handles", "[capi_v2]") {
	REQUIRE(duckdb_v2_http_request_set_timeout(nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_request_set_retries(nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_request_set_follow_redirects(nullptr, false, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_request_set_max_response_size(nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	bool truncated = true;
	REQUIRE(duckdb_v2_http_response_get_body_truncated(nullptr, &truncated, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
