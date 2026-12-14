#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <atomic>
#include <cstring>
#include <memory>
#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: the read callback of a virtual file sees the context
// of the query that reads the file.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

using Info = VirtualFileSystem::Info;

std::atomic<idx_t> reads_with_context {0};
std::atomic<idx_t> reads_without_context {0};

auto CtxOpen(VirtualFileSystem::OpenInput &input) -> std::unique_ptr<VirtualFile> {
	if (input.GetPath().find("missing") != std::string_view::npos) {
		throw HTTPException::FromResponse("HTTP GET error (HTTP 404 Not Found)", 404, "Not Found", "no such key",
		                                  {{"Content-Type", "text/plain"}, {"x-request-id", "abc"}});
	}
	return std::unique_ptr<VirtualFile>(new VirtualFile());
}

auto CtxStat(Info &, VirtualFile &) -> FileMetadata {
	auto metadata = FileMetadata::Create();
	metadata.SetSize(5);
	return metadata;
}

idx_t CtxRead(Info &info, VirtualFile &, void *buffer, idx_t count, idx_t location) {
	if (info.TryGetContext()) {
		reads_with_context++;
	} else {
		reads_without_context++;
	}
	static const char content[] = "hello";
	if (location >= sizeof(content) - 1) {
		return 0;
	}
	auto n = std::min<idx_t>(count, sizeof(content) - 1 - location);
	memcpy(buffer, content + location, n);
	return n;
}

} // namespace

TEST_CASE("Stable C++ API: file read callbacks receive the reading context", "[cpp_api][vfs]") {
	reads_with_context = 0;
	reads_without_context = 0;
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	VirtualFileSystem vfs;
	vfs.SetName("ctxfs")
	    .AddPrefix("ctxfs://")
	    .SetFileOpenCallback(CtxOpen)
	    .SetFileReadAtCallback(CtxRead)
	    .SetFileStatCallback(CtxStat);
	vfs.Register(conn);

	auto result = conn.Execute("SELECT length(content::VARCHAR) FROM read_blob('ctxfs://x')");
	while (result.FetchChunk()) {
	}
	REQUIRE(reads_with_context > 0);
	REQUIRE(reads_without_context == 0);
}

TEST_CASE("Stable C++ API: an HTTP error keeps the detail of its response", "[cpp_api][vfs]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	VirtualFileSystem vfs;
	vfs.SetName("ctxfs").AddPrefix("ctxfs://").SetFileOpenCallback(CtxOpen).SetFileReadAtCallback(CtxRead);
	vfs.Register(conn);

	try {
		conn.Execute("SELECT * FROM read_blob('ctxfs://missing')").Drain();
		FAIL("the open was meant to fail");
	} catch (HTTPException &ex) {
		REQUIRE(ex.GetStatusCode() == 404);
		REQUIRE(ex.GetReason() == "Not Found");
		REQUIRE(ex.GetResponseBody() == "no such key");
		auto headers = ex.GetResponseHeaders();
		REQUIRE(headers.size() == 2);
		REQUIRE(headers[0].first == "Content-Type");
		REQUIRE(headers[0].second == "text/plain");
	}
}
