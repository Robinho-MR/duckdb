#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <memory>
#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: ObjectCache. Objects shared by every connection of a database.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct CachedThing {
	explicit CachedThing(int value_p) : value(value_p) {
	}
	int value;
};

idx_t creations = 0;
std::shared_ptr<CachedThing> seen;
std::string action_error;

void CachePragma(PragmaFunction::ExecInput &input) {
	auto action = std::string(input.GetConstantArgument(0).Get<varchar_t>().view());
	auto cache = input.GetContext().GetObjectCache();
	if (action == "create") {
		seen = cache.GetOrCreate<CachedThing>("cpp_test", "key", [](idx_t &) {
			creations++;
			return std::make_shared<CachedThing>(42);
		});
	} else if (action == "create_sized") {
		seen = cache.GetOrCreate<CachedThing>("cpp_test", "sized", [](idx_t &size) {
			creations++;
			size = 1024;
			return std::make_shared<CachedThing>(7);
		});
	} else if (action == "get") {
		seen = cache.Get<CachedThing>("cpp_test", "key");
	} else if (action == "put") {
		cache.Put<CachedThing>("cpp_test", "key", std::make_shared<CachedThing>(99));
	} else if (action == "delete") {
		cache.Delete("cpp_test", "key");
	} else if (action == "throw") {
		try {
			cache.GetOrCreate<CachedThing>("cpp_test", "throwing", [](idx_t &) -> std::shared_ptr<CachedThing> {
				throw IOException("creation failed");
			});
		} catch (std::exception &ex) {
			action_error = ex.what();
		}
	}
}

void RegisterCachePragma(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto function = PragmaFunction::Create(factory);
	function.SetName("cpp_cache").SetExecCallback(CachePragma);
	function.GetSignature().AddArgs("action", factory.ParseType("VARCHAR"));
	conn.Register(function);
}

void Run(Connection &conn, const char *action) {
	conn.Execute(std::string("PRAGMA cpp_cache('") + action + "')").Drain();
}

} // namespace

TEST_CASE("Stable C++API: the object cache is shared by the connections of a database", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto other = db.Connect();
	RegisterCachePragma(conn);

	creations = 0;
	seen = nullptr;
	Run(conn, "get");
	REQUIRE(seen == nullptr);

	Run(conn, "create");
	REQUIRE(creations == 1);
	REQUIRE(seen->value == 42);
	auto first = seen;

	Run(other, "create");
	REQUIRE(creations == 1);
	REQUIRE(seen == first);

	Run(conn, "create_sized");
	REQUIRE(creations == 2);
	REQUIRE(seen->value == 7);

	Run(conn, "put");
	Run(conn, "get");
	REQUIRE(seen->value == 99);
	REQUIRE(first->value == 42);

	Run(conn, "delete");
	Run(conn, "get");
	REQUIRE(seen == nullptr);
	Run(conn, "delete");

	// Another database has a cache of its own
	auto db2 = Instance(":memory:");
	auto conn2 = db2.Connect();
	RegisterCachePragma(conn2);
	Run(conn2, "get");
	REQUIRE(seen == nullptr);
}

TEST_CASE("Stable C++API: an object cache creation that throws creates nothing", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterCachePragma(conn);
	action_error.clear();
	Run(conn, "throw");
	REQUIRE(action_error.find("creation failed") != std::string::npos);
}
