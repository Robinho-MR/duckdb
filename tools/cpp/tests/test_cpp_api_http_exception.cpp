#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <memory>
#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: an HTTPException thrown by a virtual file system keeps
// the detail of its response on its way through the engine.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

auto FailingOpen(VirtualFileSystem::OpenInput &) -> std::unique_ptr<VirtualFile> {
	throw HTTPException::FromResponse("HTTP GET error (HTTP 404 Not Found)", 404, "Not Found", "no such key",
	                                  {{"Content-Type", "text/plain"}, {"x-request-id", "abc"}});
}

idx_t NoRead(VirtualFileSystem::Info &, VirtualFile &, void *, idx_t, idx_t) {
	return 0;
}

} // namespace

TEST_CASE("Stable C++ API: an HTTP error keeps the detail of its response", "[cpp_api][vfs]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	VirtualFileSystem vfs;
	vfs.SetName("httperrfs").AddPrefix("httperrfs://").SetFileOpenCallback(FailingOpen).SetFileReadAtCallback(NoRead);
	vfs.Register(conn);

	try {
		conn.Execute("SELECT * FROM read_blob('httperrfs://missing')").Drain();
		FAIL("the open was meant to fail");
	} catch (HTTPException &ex) {
		REQUIRE(ex.GetCode() == DUCKDB_V2_ERROR_IO_HTTP);
		REQUIRE(ex.GetStatusCode() == 404);
		REQUIRE(ex.GetReason() == "Not Found");
		REQUIRE(ex.GetResponseBody() == "no such key");
		auto headers = ex.GetResponseHeaders();
		REQUIRE(headers.size() == 2);
		REQUIRE(headers[0].first == "Content-Type");
		REQUIRE(headers[0].second == "text/plain");
		REQUIRE(headers[1].first == "x-request-id");
		REQUIRE(headers[1].second == "abc");
	}

	// An HTTP error without a response has no status code
	HTTPException bare("connection reset");
	REQUIRE_FALSE(bare.GetStatusCode().has_value());
	REQUIRE(bare.GetResponseHeaders().empty());
}
