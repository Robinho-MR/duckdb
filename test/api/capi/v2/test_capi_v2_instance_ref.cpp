#include "test_capi_v2.hpp"

#include <string>

// ---------------------------------------------------------------------------
// V2 instance reference tests: building HTTP requests, and the argument checks of the reference and response
// functions. Sending requests through a reference taken from a context is covered by the [cpp_api] tests.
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
	duckdb_v2_connection_handle conn = nullptr;
	REQUIRE(duckdb_v2_connection_create_from_instance_ref(nullptr, &conn, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(conn == nullptr);
	duckdb_v2_instance_ref_destroy(&ref);
	duckdb_v2_instance_ref_destroy(nullptr);
	duckdb_v2_http_response_destroy(&response);
	duckdb_v2_http_response_destroy(nullptr);
}

} // namespace test_capi_v2
