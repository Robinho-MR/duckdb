#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "test_cpp_api.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: CoordinateSystemProvider. A provider of our own resolves names such as `CPP:1`, which
// GEOMETRY types, st_crs and duckdb_coordinate_systems() then see.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// What the registered provider saw, latched for the test to assert after the query.
struct ProviderProbe {
	std::vector<std::string> lookups;
	int lists = 0;
	bool destroyed = false;
};

class TestProvider final : public CoordinateSystemProvider {
public:
	explicit TestProvider(ProviderProbe &probe) : probe(probe) {
	}
	~TestProvider() override {
		probe.destroyed = true;
	}

	std::optional<CoordinateSystemDefinition> Lookup(std::string_view name) override {
		probe.lookups.emplace_back(name);
		if (name == "CPP:9") {
			throw InvalidInputException("the provider cannot resolve CPP:9");
		}
		if (name != "CPP:1" && name != "CPP:2" && name != "CPP:3") {
			return std::nullopt;
		}
		const std::string text(name);
		CoordinateSystemDefinition definition;
		definition.auth_name = "CPP";
		definition.code = text.substr(4);
		definition.projjson = R"({"type":"GeographicCRS","name":")" + text + R"("})";
		definition.wkt2 = R"(GEOGCRS[")" + text + R"("])";
		return definition;
	}

	std::vector<std::string> List() override {
		probe.lists++;
		return {"CPP:1", "CPP:2"};
	}

private:
	ProviderProbe &probe;
};

std::string TextOf(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	return chunk.GetVector(0).GetValue(0).ToText();
}

int Count(const std::vector<std::string> &names, const std::string &name) {
	int count = 0;
	for (auto &entry : names) {
		count += entry == name;
	}
	return count;
}

} // namespace

TEST_CASE("Stable C++API: coordinate system provider resolves and lists names", "[cpp_api]") {
	ProviderProbe probe;
	{
		auto db = Instance(":memory:");
		db.Register(std::unique_ptr<CoordinateSystemProvider>(new TestProvider(probe)));
		auto conn = db.Connect();

		REQUIRE(TextOf(conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('CPP:1'))") == "CPP:1");
		REQUIRE(TextOf(conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('CPP:1'))") == "CPP:1");
		REQUIRE(Count(probe.lookups, "CPP:1") == 1);

		REQUIRE(TextOf(conn, "SELECT string_agg(crs_name || '=' || auth_name || '/' || auth_code, ',' ORDER BY "
		                     "crs_name) FROM duckdb_coordinate_systems() WHERE crs_name LIKE 'CPP:%'") ==
		        "CPP:1=CPP/1,CPP:2=CPP/2");
		REQUIRE(probe.lists >= 1);
		// Unlisted names still resolve
		REQUIRE(TextOf(conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('CPP:3'))") == "CPP:3");

		REQUIRE_THROWS_WITH(conn.Execute("SELECT 'POINT(1 2)'::GEOMETRY('NOPE:1')").Drain(),
		                    Catch::Contains("unrecognized coordinate system 'NOPE:1'"));
		REQUIRE_THROWS_WITH(conn.Execute("SELECT 'POINT(1 2)'::GEOMETRY('CPP:9')").Drain(),
		                    Catch::Contains("the provider cannot resolve CPP:9"));
		REQUIRE(!probe.destroyed);
	}
	// The provider is destroyed with the database
	REQUIRE(probe.destroyed);
}

TEST_CASE("Stable C++API: a null coordinate system provider is refused", "[cpp_api]") {
	auto db = Instance(":memory:");
	REQUIRE_THROWS_WITH(db.Register(std::unique_ptr<CoordinateSystemProvider>()), Catch::Contains("null"));
}
