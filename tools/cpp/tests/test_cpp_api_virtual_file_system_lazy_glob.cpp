#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: a virtual file system that globs lazily, one batch of
// matches per call.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

using Info = VirtualFileSystem::Info;

constexpr idx_t BATCH_COUNT = 5;
constexpr idx_t BATCH_SIZE = 3;

struct LazyStats {
	std::atomic<idx_t> batches {0};
	std::atomic<idx_t> destroyed {0};
};

LazyStats *stats = nullptr;

class Pages final : public VirtualFileSystem::GlobListing {
public:
	~Pages() override {
		stats->destroyed++;
	}

	auto Next(Info &, FileListing &batch) -> bool override {
		stats->batches++;
		for (idx_t i = 0; i < BATCH_SIZE; i++) {
			batch.AddEntry("lazy://data/f" + std::to_string(page * BATCH_SIZE + i) + ".csv", FileType::REGULAR);
		}
		return ++page < BATCH_COUNT;
	}

private:
	idx_t page = 0;
};

class NoPages final : public VirtualFileSystem::GlobListing {
public:
	~NoPages() override {
		stats->destroyed++;
	}

	auto Next(Info &, FileListing &) -> bool override {
		return false;
	}
};

auto LazyGlob(Info &, std::string_view pattern) -> std::unique_ptr<VirtualFileSystem::GlobListing> {
	if (pattern.find("empty") != std::string_view::npos) {
		return std::unique_ptr<VirtualFileSystem::GlobListing>(new NoPages());
	}
	return std::unique_ptr<VirtualFileSystem::GlobListing>(new Pages());
}

auto LazyOpen(VirtualFileSystem::OpenInput &) -> std::unique_ptr<VirtualFile> {
	return std::unique_ptr<VirtualFile>(new VirtualFile());
}

idx_t LazyRead(Info &, VirtualFile &, void *, idx_t, idx_t) {
	return 0;
}

void RegisterLazy(const Connection &conn) {
	VirtualFileSystem vfs;
	vfs.SetName("lazy")
	    .AddPrefix("lazy://")
	    .SetFileOpenCallback(LazyOpen)
	    .SetFileReadAtCallback(LazyRead)
	    .SetLazyGlobCallback(LazyGlob);
	vfs.Register(conn);
}

auto CollectCount(QueryResult result) -> int64_t {
	int64_t value = -1;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		value = view.Data<int64_t>()[view.SelAt(0)];
	}
	return value;
}

} // namespace

TEST_CASE("Stable C++ API: a lazy glob lists as far as the query reads", "[cpp_api][vfs]") {
	LazyStats local;
	stats = &local;
	{
		auto db = Instance(":memory:");
		auto conn = db.Connect();
		RegisterLazy(conn);

		// Every batch is needed to count the files
		REQUIRE(CollectCount(conn.Execute("SELECT count(*) FROM glob('lazy://data/*.csv')")) ==
		        static_cast<int64_t>(BATCH_COUNT * BATCH_SIZE));
		REQUIRE(local.batches == BATCH_COUNT);
		REQUIRE(local.destroyed == 1);

		// A LIMIT stops the listing early, and the listing is still freed
		local.batches = 0;
		REQUIRE(CollectCount(conn.Execute("SELECT count(*) FROM (SELECT * FROM glob('lazy://data/*.csv') LIMIT 2)")) ==
		        2);
		REQUIRE(local.batches < BATCH_COUNT);
		REQUIRE(local.destroyed == 2);

		// A pattern the file system matches nothing for is an empty glob
		REQUIRE(CollectCount(conn.Execute("SELECT count(*) FROM glob('lazy://empty/*.csv')")) == 0);
		REQUIRE(local.destroyed == 3);
	}
	stats = nullptr;
}
