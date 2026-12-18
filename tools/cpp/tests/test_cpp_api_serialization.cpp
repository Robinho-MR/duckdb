#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "test_cpp_api.hpp"

#include <string>

// ---------------------------------------------------------------------------
// Stable C++ API tests: data chunks and logical types in DuckDB's binary format.
// ---------------------------------------------------------------------------

using namespace duckdb::cxx;

TEST_CASE("Stable C++API: a data chunk and its types round-trip through DuckDB's binary format", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto result = conn.Execute("SELECT i AS i, 'row ' || i AS s, [i] AS l FROM range(5) t(i)");
	auto chunk = result.FetchChunk();
	auto bytes = chunk.Serialize();
	auto stream = bytes + chunk.Serialize("v1.2.0");

	idx_t read = 0;
	auto copy = DataChunk::Deserialize(conn.GetFactory(), stream, read);
	REQUIRE(read == bytes.size());
	REQUIRE(copy.GetRowCount() == 5);
	REQUIRE(copy.GetVectorCount() == 3);
	REQUIRE(copy.GetVector(1).GetValue(3).ToText() == "row 3");
	idx_t second_read = 0;
	auto second = DataChunk::Deserialize(conn.GetFactory(), std::string_view(stream).substr(read), second_read);
	REQUIRE(read + second_read == stream.size());
	REQUIRE(second.GetVector(2).GetValue(4).ToText() == "[4]");
	REQUIRE_THROWS(DataChunk::Deserialize(conn.GetFactory(), std::string_view(bytes).substr(0, 5), read));

	auto type = conn.GetFactory().ParseType("MAP(VARCHAR, STRUCT(x DOUBLE, y UUID[]))");
	auto type_bytes = type.Serialize();
	auto type_copy = LogicalType::Deserialize(type_bytes, read);
	REQUIRE(read == type_bytes.size());
	REQUIRE(type_copy.ToText() == type.ToText());
	REQUIRE_THROWS(LogicalType::Deserialize(std::string_view(type_bytes).substr(0, 2), read));
}
