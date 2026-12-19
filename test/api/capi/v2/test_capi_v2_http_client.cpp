#include "test_capi_v2.hpp"

#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// V2 HTTP client tests: a fake client registered on an instance receives the requests DuckDB sends through its HTTP
// layer, every method included, and DuckDB keeps the retries and the HTTP log around it.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// What the fake client saw of the last attempt, and how often it ran.
struct HttpClientStats {
	std::atomic<int> attempts {0};
	std::atomic<int> params_calls {0};
	DUCKDB_V2_HTTP_METHOD method = DUCKDB_V2_HTTP_METHOD_GET;
	std::string url;
	std::vector<std::pair<std::string, std::string>> headers;
	std::string body;
	std::string content_type;
	bool follow_location = false;
	bool keep_alive = false;
	bool verify_decided = false;
	bool had_context = false;
	bool params_had_context = false;
	std::string params_url;
	//! Pieces of the body the caller declined
	int declined_writes = 0;
	bool destroyed = false;
};

HttpClientStats *HttpStatsOf(void *user_data) {
	return static_cast<HttpClientStats *>(user_data);
}

void MarkHttpClientDestroyed(void *user_data) {
	HttpStatsOf(user_data)->destroyed = true;
}

void FailHttpCallback(duckdb_v2_error_info_handle *err, const char *message) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, message, strlen(message));
}

bool HttpEndsWith(const std::string &text, const std::string &suffix) {
	return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void SetHttpRetriesParams(void *user_data, duckdb_v2_context_handle context, const char *url, idx_t url_length,
                          duckdb_v2_http_client_params_handle params, duckdb_v2_error_info_handle *err) {
	auto &stats = *HttpStatsOf(user_data);
	stats.params_calls++;
	stats.params_had_context = context != nullptr;
	stats.params_url = std::string(url, url_length);
	if (duckdb_v2_http_client_params_set_retries(params, 2, 0, 1, nullptr) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_http_client_params_set_keep_alive(params, false, nullptr) != DUCKDB_V2_ERROR_NONE) {
		FailHttpCallback(err, "could not set the parameters");
	}
}

// Answers by the last part of the path: /ok echoes the request, /refused gets no response, /busy is 502, /stream
// sends its body in pieces, /broken fails the callback, /nothing reports neither a response nor an error.
void FakeHttpRequest(void *user_data, duckdb_v2_context_handle context, duckdb_v2_http_client_request_handle request,
                     duckdb_v2_http_client_response_handle response, duckdb_v2_error_info_handle *err) {
	auto &stats = *HttpStatsOf(user_data);
	stats.attempts++;
	stats.had_context = context != nullptr;
	duckdb_v2_http_client_request_get_method(request, &stats.method, nullptr);
	const char *url = nullptr;
	idx_t url_length = 0;
	duckdb_v2_http_client_request_get_url(request, &url, &url_length, nullptr);
	stats.url = std::string(url, url_length);
	idx_t count = 0;
	duckdb_v2_http_client_request_get_header_count(request, &count, nullptr);
	stats.headers.clear();
	for (idx_t i = 0; i < count; i++) {
		const char *name = nullptr;
		const char *value = nullptr;
		idx_t name_length = 0;
		idx_t value_length = 0;
		duckdb_v2_http_client_request_get_header(request, i, &name, &name_length, &value, &value_length, nullptr);
		stats.headers.emplace_back(std::string(name, name_length), std::string(value, value_length));
	}
	const void *body = nullptr;
	idx_t body_length = 0;
	const char *content_type = nullptr;
	idx_t content_type_length = 0;
	duckdb_v2_http_client_request_get_body(request, &body, &body_length, &content_type, &content_type_length, nullptr);
	stats.body = std::string(static_cast<const char *>(body), body_length);
	stats.content_type = std::string(content_type, content_type_length);
	duckdb_v2_http_client_request_get_follow_location(request, &stats.follow_location, nullptr);
	duckdb_v2_http_client_request_get_keep_alive(request, &stats.keep_alive, nullptr);
	bool verify = false;
	duckdb_v2_http_client_request_get_verify_certificate(request, &stats.verify_decided, &verify, nullptr);

	bool accepted = false;
	if (HttpEndsWith(stats.url, "/ok")) {
		duckdb_v2_http_client_response_set_status(response, 201, "Created", 7, nullptr);
		duckdb_v2_http_client_response_add_header(response, "X-Seen", 6, "1", 1, nullptr);
		duckdb_v2_http_client_response_add_header(response, "X-Seen", 6, "2", 1, nullptr);
		auto echo = "echo:" + stats.body;
		duckdb_v2_http_client_response_write_body(response, echo.data(), echo.size(), &accepted, nullptr);
	} else if (HttpEndsWith(stats.url, "/refused")) {
		duckdb_v2_http_client_response_set_status(response, 200, nullptr, 0, nullptr);
		duckdb_v2_http_client_response_set_error(response, DUCKDB_V2_HTTP_REQUEST_ERROR_CONNECT, "refused", 7, nullptr);
	} else if (HttpEndsWith(stats.url, "/busy")) {
		duckdb_v2_http_client_response_set_status(response, 502, "Bad Gateway", 11, nullptr);
	} else if (HttpEndsWith(stats.url, "/stream")) {
		duckdb_v2_http_client_response_set_status(response, 200, "OK", 2, nullptr);
		for (auto piece : {"a", "bc", "def"}) {
			duckdb_v2_http_client_response_write_body(response, piece, strlen(piece), &accepted, nullptr);
			if (!accepted) {
				stats.declined_writes++;
				break;
			}
		}
	} else if (HttpEndsWith(stats.url, "/broken")) {
		FailHttpCallback(err, "the fake client broke");
	}
}

duckdb_v2_http_client_handle MakeHttpClient(duckdb_v2_factory_handle factory, HttpClientStats *stats,
                                            bool with_params) {
	duckdb_v2_http_client_handle client = nullptr;
	REQUIRE(duckdb_v2_http_client_create(factory, "fake", 4, &client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque data = {stats, MarkHttpClientDestroyed, nullptr};
	REQUIRE(duckdb_v2_http_client_set_user_data(client, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_client_set_request_callback(client, FakeHttpRequest, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_params) {
		REQUIRE(duckdb_v2_http_client_set_params_callback(client, SetHttpRetriesParams, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	return client;
}

// The request a pragma sends through its context, and what came back.
struct PendingHttpRequest {
	DUCKDB_V2_HTTP_METHOD method = DUCKDB_V2_HTTP_METHOD_GET;
	std::string url;
	std::string body;
	std::string content_type;
	std::vector<std::pair<std::string, std::string>> headers;
	//! Send through an instance reference instead of the context
	bool through_instance = false;
};

struct ReceivedHttpResponse {
	DUCKDB_V2_ERROR rc = DUCKDB_V2_ERROR_NONE;
	std::string error_message;
	int32_t status = -1;
	std::string error;
	std::vector<std::pair<std::string, std::string>> headers;
	std::string body;
	std::string transport_name;
};

PendingHttpRequest pending;
ReceivedHttpResponse received;

void SendPendingHttp(duckdb_v2_function_bind_info_handle, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *) {
	received = ReceivedHttpResponse();
	duckdb_v2_http_request_handle request = nullptr;
	REQUIRE(duckdb_v2_http_request_create(pending.method, pending.url.data(), pending.url.size(), &request, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	for (auto &header : pending.headers) {
		REQUIRE(duckdb_v2_http_request_set_header(request, header.first.data(), header.first.size(),
		                                          header.second.data(), header.second.size(),
		                                          nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_http_request_set_body(request, pending.body.data(), pending.body.size(),
	                                        pending.content_type.data(), pending.content_type.size(),
	                                        nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_response_handle response = nullptr;
	duckdb_v2_error_info_handle error = nullptr;
	duckdb_v2_instance_ref_handle ref = nullptr;
	REQUIRE(duckdb_v2_context_get_instance_ref(context, &ref, nullptr) == DUCKDB_V2_ERROR_NONE);
	char name[64];
	idx_t name_length = 0;
	REQUIRE(duckdb_v2_instance_ref_get_http_transport_name(ref, name, sizeof(name), &name_length, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	received.transport_name = std::string(name, name_length);
	if (pending.through_instance) {
		received.rc = duckdb_v2_instance_ref_http_request(ref, request, &response, &error);
	} else {
		received.rc = duckdb_v2_context_http_request(context, request, &response, &error);
	}
	duckdb_v2_instance_ref_destroy(&ref);
	duckdb_v2_http_request_destroy(&request);
	if (received.rc != DUCKDB_V2_ERROR_NONE) {
		const char *message = nullptr;
		idx_t message_length = 0;
		duckdb_v2_error_info_get_text(error, &message, &message_length);
		received.error_message = std::string(message, message_length);
		duckdb_v2_error_info_destroy(&error);
		return;
	}
	duckdb_v2_http_response_get_status(response, &received.status, nullptr);
	const char *text = nullptr;
	idx_t text_length = 0;
	duckdb_v2_http_response_get_error(response, &text, &text_length, nullptr);
	received.error = std::string(text, text_length);
	idx_t count = 0;
	duckdb_v2_http_response_get_header_count(response, &count, nullptr);
	for (idx_t i = 0; i < count; i++) {
		const char *name_ptr = nullptr;
		const char *value = nullptr;
		idx_t name_len = 0;
		idx_t value_length = 0;
		duckdb_v2_http_response_get_header(response, i, &name_ptr, &name_len, &value, &value_length, nullptr);
		received.headers.emplace_back(std::string(name_ptr, name_len), std::string(value, value_length));
	}
	const void *body = nullptr;
	idx_t body_length = 0;
	duckdb_v2_http_response_get_body(response, &body, &body_length, nullptr);
	received.body = std::string(static_cast<const char *>(body), body_length);
	duckdb_v2_http_response_destroy(&response);
}

// Installs the pragma that sends `pending`.
void RegisterHttpSender(EnvFixture &fx) {
	duckdb_v2_pragma_function_handle function = nullptr;
	REQUIRE(duckdb_v2_pragma_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_pragma_function_set_name(function, "send_http", 9, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_pragma_function_set_exec_callback(function, SendPendingHttp, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_pragma_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_pragma_function_destroy(&function);
}

void SendHttp(EnvFixture &fx, DUCKDB_V2_HTTP_METHOD method, const std::string &url, const std::string &body = "",
              const std::string &content_type = "", bool through_instance = false) {
	pending = PendingHttpRequest();
	pending.method = method;
	pending.url = url;
	pending.body = body;
	pending.content_type = content_type;
	pending.through_instance = through_instance;
	ExecSQL(fx.conn, "PRAGMA send_http");
}

std::string HttpQueryText(duckdb_v2_connection_handle conn, std::string_view sql) {
	QueryResult result;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	auto out = std::string(Convert(static_cast<const duckdb_v2_bytes *>(view.data)[SelAt(view.sel, 0)]));
	duckdb_v2_data_chunk_destroy(&chunk);
	return out;
}

std::string HttpHeaderValue(const std::vector<std::pair<std::string, std::string>> &headers, const std::string &name) {
	for (auto &header : headers) {
		if (header.first == name) {
			return header.second;
		}
	}
	return "<missing>";
}

} // namespace

TEST_CASE("V2 HTTP client: every method goes through a registered client", "[capi_v2][http_client]") {
	EnvFixture fx;
	auto stats = new HttpClientStats();
	auto client = MakeHttpClient(fx.factory, stats, false);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);
	REQUIRE(client == nullptr);
	REQUIRE(!stats->destroyed);
	RegisterHttpSender(fx);

	const std::string base = "http://fake.invalid";
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_POST, base + "/ok", "{\"a\":1}");
	REQUIRE(received.rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(received.transport_name == "fake");
	REQUIRE(received.status == 201);
	REQUIRE(received.error.empty());
	REQUIRE(received.body == "echo:{\"a\":1}");
	REQUIRE(HttpHeaderValue(received.headers, "X-Seen") == "1");
	REQUIRE(received.headers.size() == 2);
	REQUIRE(stats->method == DUCKDB_V2_HTTP_METHOD_POST);
	REQUIRE(stats->url == base + "/ok");
	REQUIRE(stats->body == "{\"a\":1}");
	REQUIRE(stats->had_context);
	// DuckDB's default headers come along, and its defaults apply without a params callback
	REQUIRE(HttpHeaderValue(stats->headers, "User-Agent") != "<missing>");
	REQUIRE(stats->follow_location);
	REQUIRE(stats->keep_alive);
	REQUIRE(!stats->verify_decided);

	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_PUT, base + "/ok", "data", "text/plain");
	REQUIRE(received.status == 201);
	REQUIRE(stats->method == DUCKDB_V2_HTTP_METHOD_PUT);
	REQUIRE(stats->content_type == "text/plain");
	REQUIRE(stats->body == "data");

	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_PATCH, base + "/ok", "patch", "application/json");
	REQUIRE(received.status == 201);
	REQUIRE(stats->method == DUCKDB_V2_HTTP_METHOD_PATCH);
	REQUIRE(stats->content_type == "application/json");
	REQUIRE(stats->body == "patch");

	for (auto method : {DUCKDB_V2_HTTP_METHOD_HEAD, DUCKDB_V2_HTTP_METHOD_DELETE, DUCKDB_V2_HTTP_METHOD_OPTIONS,
	                    DUCKDB_V2_HTTP_METHOD_GET}) {
		SendHttp(fx, method, base + "/ok", "ignored");
		REQUIRE(received.status == 201);
		REQUIRE(stats->method == method);
		// only POST, PUT and PATCH carry a body
		REQUIRE(stats->body.empty());
		REQUIRE(received.body == "echo:");
	}

	// a caller's header replaces DuckDB's default of the same name
	pending = PendingHttpRequest();
	pending.url = base + "/ok";
	pending.headers = {{"User-Agent", "mine"}, {"X-Custom", "yes"}};
	ExecSQL(fx.conn, "PRAGMA send_http");
	REQUIRE(HttpHeaderValue(stats->headers, "User-Agent") == "mine");
	REQUIRE(HttpHeaderValue(stats->headers, "X-Custom") == "yes");

	// a request sent for the instance reaches the client without a context
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_DELETE, base + "/ok", "", "", true);
	REQUIRE(received.status == 201);
	REQUIRE(!stats->had_context);
	REQUIRE(!stats->destroyed);
	duckdb_v2_connection_destroy(&fx.conn);
	duckdb_v2_instance_destroy(&fx.instance);
	REQUIRE(stats->destroyed);
	delete stats;
}

TEST_CASE("V2 HTTP client: DuckDB retries as the params callback says", "[capi_v2][http_client]") {
	EnvFixture fx;
	HttpClientStats stats;
	auto client = MakeHttpClient(fx.factory, &stats, true);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);
	RegisterHttpSender(fx);
	const std::string base = "http://fake.invalid";

	// no response: retried twice, then reported as status 0 with the reason
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, base + "/refused");
	REQUIRE(received.rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(received.status == 0);
	REQUIRE(received.error.find("refused") != std::string::npos);
	REQUIRE(stats.attempts == 3);
	REQUIRE(stats.params_calls == 1);
	REQUIRE(stats.params_had_context);
	REQUIRE(stats.params_url == base + "/refused");
	REQUIRE(!stats.keep_alive);

	// a retryable status is retried for a GET, not for a POST
	stats.attempts = 0;
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, base + "/busy");
	REQUIRE(received.status == 502);
	REQUIRE(stats.attempts == 3);
	stats.attempts = 0;
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_POST, base + "/busy", "x");
	REQUIRE(received.status == 502);
	REQUIRE(stats.attempts == 1);

	// an error the callback reports fails the request without a retry
	stats.attempts = 0;
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, base + "/broken");
	REQUIRE(received.rc != DUCKDB_V2_ERROR_NONE);
	REQUIRE(received.error_message.find("the fake client broke") != std::string::npos);
	REQUIRE(stats.attempts == 1);

	// so does a callback that reports neither a response nor an error
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, base + "/nothing");
	REQUIRE(received.rc != DUCKDB_V2_ERROR_NONE);
	REQUIRE(received.error_message.find("neither a response nor an error") != std::string::npos);

	// the body written in pieces arrives whole
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, base + "/stream");
	REQUIRE(received.status == 200);
	REQUIRE(received.body == "abcdef");
	REQUIRE(stats.declined_writes == 0);
	duckdb_v2_connection_destroy(&fx.conn);
	duckdb_v2_instance_destroy(&fx.instance);
}

TEST_CASE("V2 HTTP client: the HTTP log records every attempt", "[capi_v2][http_client]") {
	EnvFixture fx;
	HttpClientStats stats;
	auto client = MakeHttpClient(fx.factory, &stats, true);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);
	RegisterHttpSender(fx);
	ExecSQL(fx.conn, "CALL enable_logging('HTTP')");
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_POST, "http://fake.invalid/ok", "x");
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, "http://fake.invalid/refused");
	REQUIRE(HttpQueryText(fx.conn, "SELECT count(*)::VARCHAR FROM duckdb_logs WHERE type = 'HTTP'") == "4");
	REQUIRE(HttpQueryText(fx.conn, "SELECT count(*)::VARCHAR FROM duckdb_logs WHERE type = 'HTTP' AND message LIKE "
	                               "'%POST%' AND message LIKE '%fake.invalid/ok%'") == "1");
}

TEST_CASE("V2 HTTP client: the file access settings apply before the client is called", "[capi_v2][http_client]") {
	EnvFixture fx;
	HttpClientStats stats;
	auto client = MakeHttpClient(fx.factory, &stats, false);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);
	RegisterHttpSender(fx);
	ExecSQL(fx.conn, "SET enable_external_access = false");
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_POST, "http://fake.invalid/ok", "x");
	REQUIRE(received.rc != DUCKDB_V2_ERROR_NONE);
	REQUIRE(received.error_message.find("Cannot access") != std::string::npos);
	REQUIRE(stats.attempts == 0);
}

TEST_CASE("V2 HTTP client: registration replaces the client, and checks its arguments", "[capi_v2][http_client]") {
	EnvFixture fx;
	HttpClientStats first;
	HttpClientStats second;
	auto client = MakeHttpClient(fx.factory, &first, false);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);
	client = MakeHttpClient(fx.factory, &second, false);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);
	RegisterHttpSender(fx);
	SendHttp(fx, DUCKDB_V2_HTTP_METHOD_GET, "http://fake.invalid/ok");
	REQUIRE(first.attempts == 0);
	REQUIRE(second.attempts == 1);

	// a client needs a name and a request callback
	REQUIRE(duckdb_v2_http_client_create(fx.factory, "", 0, &client, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(client == nullptr);
	REQUIRE(duckdb_v2_http_client_create(fx.factory, nullptr, 3, &client, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_client_create(fx.factory, "x", 1, &client, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_http_client_set_request_callback(client, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_client_set_params_callback(nullptr, SetHttpRetriesParams, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_http_client_destroy(&client);
	duckdb_v2_http_client_destroy(&client);
	duckdb_v2_http_client_destroy(nullptr);

	// a client built for another instance cannot be registered
	EnvFixture other;
	client = MakeHttpClient(other.factory, &first, false);
	REQUIRE(duckdb_v2_instance_register_http_client(fx.instance, client, nullptr) != DUCKDB_V2_ERROR_NONE);
	duckdb_v2_http_client_destroy(&client);

	REQUIRE(duckdb_v2_http_client_params_set_retries(nullptr, 1, 1, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_client_request_get_method(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_http_client_response_set_status(nullptr, 200, nullptr, 0, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

} // namespace test_capi_v2
