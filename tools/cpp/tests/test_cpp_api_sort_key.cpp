#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: SortKeyEncoder / SortKeyDecoder / VectorHash, checked byte for byte against SQL
// create_sort_key and hash().
// ---------------------------------------------------------------------------

using namespace duckdb::cxx;

namespace {

struct NamedOrder {
	const char *sql;
	SortKeyOrder order;
};

const NamedOrder ORDERS[] = {
    {"ASC NULLS LAST", {false, true}},
    {"ASC NULLS FIRST", {false, false}},
    {"DESC NULLS LAST", {true, true}},
    {"DESC NULLS FIRST", {true, false}},
};

// Values that stress the encodings: NULLs inside nested values, escaped blob bytes, long strings, -0 and NaN,
// intervals that are equal but differently spelled, constant and dictionary vectors.
const char *EDGE_TABLE = R"(CREATE TABLE edge AS SELECT * FROM (VALUES
	(1, 'a', '\x00\x01\x02\xFF'::BLOB, [1, NULL, 3], {'x': NULL, 'y': [NULL, 'q']}, [[1], [2, NULL], []],
	 [1, 2]::INTEGER[2], -0.0::DOUBLE, -0.0::FLOAT, INTERVAL 40 DAYS, MAP {'k': [1]}, 'x'::UNION(a INT, b VARCHAR)),
	(NULL, '', ''::BLOB, [], NULL, NULL, NULL, 'NaN'::DOUBLE, 'NaN'::FLOAT, INTERVAL '1 month 10 days', MAP {}, NULL),
	(-7, 'a somewhat longer string, beyond the inline size', '\x01\x01'::BLOB, NULL, {'x': 3, 'y': []},
	 [NULL], [NULL, 4]::INTEGER[2], 'inf'::DOUBLE, '-inf'::FLOAT, INTERVAL '-1 day -3 hours', NULL, 42::UNION(a INT, b VARCHAR)),
	(2147483647, 'zz', NULL, [NULL], {'x': NULL, 'y': NULL}, [[NULL]], [0, 0]::INTEGER[2], -1e300, 1.5::FLOAT,
	 NULL, MAP {'a': NULL, 'b': []}, 'y'::UNION(a INT, b VARCHAR))
) t(i, s, b, l, st, ll, arr, d, f, iv, m, u))";

const char *EDGE_COLUMNS[] = {"i", "s", "b", "l", "st", "ll", "arr", "d", "f", "iv", "m", "u"};

std::vector<std::string> AllTypesColumns(Connection &conn) {
	std::vector<std::string> columns;
	auto result = conn.Execute("SELECT column_name FROM (DESCRIBE SELECT * FROM test_all_types())");
	while (auto chunk = result.FetchChunk()) {
		auto names = chunk.GetVector(0);
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			columns.push_back(names.GetValue(row).ToText());
		}
	}
	return columns;
}

// The key create_sort_key returned: a BLOB, or for fixed-size keys of up to 8 bytes a BIGINT holding them big-endian.
std::string SqlKey(const Vector &keys, idx_t row, idx_t key_size) {
	auto view = keys.GetView();
	const auto idx = view.SelAt(row);
	if (keys.GetLogicalType().GetTypeId() == LogicalTypeId::BLOB) {
		return std::string(view.Data<blob_t>()[idx].view());
	}
	auto value = static_cast<uint64_t>(view.Data<int64_t>()[idx]);
	std::string bytes;
	for (idx_t i = 0; i < key_size; i++) {
		bytes.push_back(static_cast<char>(static_cast<uint8_t>(value >> (8 * (7 - i)))));
	}
	return bytes;
}

std::string Quote(const std::string &name) {
	return RenderQuotedIdentifier(name);
}

// Checks one column's keys against create_sort_key, and that they decode back to the input.
void CheckSortKeys(Connection &conn, const std::string &source, const std::string &column) {
	auto &factory = conn.GetFactory();
	for (auto &named : ORDERS) {
		INFO("column " << column << " " << named.sql);
		auto result = conn.Execute("SELECT " + Quote(column) + ", create_sort_key(" + Quote(column) + ", '" +
		                           named.sql + "') FROM " + source);
		while (auto chunk = result.FetchChunk()) {
			auto input = chunk.GetVector(0);
			auto keys = chunk.GetVector(1);
			const auto count = chunk.GetRowCount();
			auto type = input.GetLogicalType();

			SortKeyEncoder encoder(input, named.order);
			SortKeyDecoder decoder(type, named.order);
			std::vector<LogicalType> types;
			types.push_back(type.Copy());
			DataChunk decoded(factory, types);
			auto output = decoded.GetVector(0);
			output.SetSize(count);
			for (idx_t row = 0; row < count; row++) {
				std::string key;
				encoder.Encode(row, key);
				REQUIRE(key == SqlKey(keys, row, key.size()));
				REQUIRE(encoder.IsNull(row) == input.GetValue(row).IsNull());
				REQUIRE(decoder.IsNull(key) == input.GetValue(row).IsNull());
				REQUIRE(decoder.Decode(key, output, row) == key.size());
			}
			for (idx_t row = 0; row < count; row++) {
				auto expected = input.GetValue(row).ToText();
				// Like the engine's decoder, -0 comes back as 0
				REQUIRE(output.GetValue(row).ToText() == (expected == "-0.0" ? "0.0" : expected));
			}
		}
	}
}

// Checks one column's hashes against hash(), and against hash(other, column) through Combine. A STRUCT of one field
// hashes as that field.
void CheckHashes(Connection &conn, const std::string &source, const std::string &column, const std::string &other) {
	INFO("column " << column);
	auto wrapped = "{'f': " + Quote(column) + "}";
	auto wrapped_other = "{'f': " + Quote(other) + "}";
	auto result = conn.Execute("SELECT " + Quote(column) + ", " + Quote(other) + ", hash(" + wrapped + "), hash(" +
	                           wrapped_other + ", " + wrapped + ") FROM " + source);
	while (auto chunk = result.FetchChunk()) {
		const auto count = chunk.GetRowCount();
		std::vector<uint64_t> hashes(count);
		VectorHash::Hash(chunk.GetVector(0), count, hashes.data());
		std::vector<uint64_t> combined(count);
		VectorHash::Hash(chunk.GetVector(1), count, combined.data());
		VectorHash::Combine(chunk.GetVector(0), count, combined.data());
		auto single = chunk.GetVector(2).GetView();
		auto pair = chunk.GetVector(3).GetView();
		for (idx_t row = 0; row < count; row++) {
			REQUIRE(hashes[row] == single.Data<uint64_t>()[single.SelAt(row)]);
			REQUIRE(combined[row] == pair.Data<uint64_t>()[pair.SelAt(row)]);
		}
	}
}

} // namespace

TEST_CASE("Stable C++ API: sort keys match create_sort_key for every type", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	for (auto &column : AllTypesColumns(conn)) {
		CheckSortKeys(conn, "test_all_types()", column);
	}
}

TEST_CASE("Stable C++ API: sort keys of nested NULLs, escapes and special floats", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute(EDGE_TABLE).Drain();
	for (auto column : EDGE_COLUMNS) {
		CheckSortKeys(conn, "edge", column);
	}
	// Constant and dictionary vectors
	CheckSortKeys(conn, "(SELECT [1, NULL]::INTEGER[] AS c FROM range(3))", "c");
	CheckSortKeys(conn, "(SELECT {'a': 'x', 'b': NULL::INT} AS c FROM range(3))", "c");
	CheckSortKeys(conn, "(SELECT (['p', NULL, 'qq'])[1 + (r % 3)::INT] AS c FROM range(5) t(r))", "c");
	CheckSortKeys(conn, "(SELECT 'v' || (r % 3) AS c FROM range(3000) t(r))", "c");
}

TEST_CASE("Stable C++ API: the key of several columns is the concatenation of theirs", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	conn.Execute(EDGE_TABLE).Drain();
	auto result = conn.Execute(
	    "SELECT s, l, i, create_sort_key(s, 'DESC NULLS FIRST', l, 'ASC NULLS LAST', i, 'ASC NULLS FIRST') FROM edge");
	while (auto chunk = result.FetchChunk()) {
		const auto count = chunk.GetRowCount();
		SortKeyEncoder first(chunk.GetVector(0), ORDERS[3].order);
		SortKeyEncoder second(chunk.GetVector(1), ORDERS[0].order);
		SortKeyEncoder third(chunk.GetVector(2), ORDERS[1].order);
		std::vector<LogicalType> types;
		for (idx_t c = 0; c < 3; c++) {
			types.push_back(chunk.GetVector(c).GetLogicalType());
		}
		DataChunk decoded(factory, types);
		for (idx_t c = 0; c < 3; c++) {
			decoded.GetVector(c).SetSize(count);
		}
		SortKeyDecoder first_decoder(types[0], ORDERS[3].order);
		SortKeyDecoder second_decoder(types[1], ORDERS[0].order);
		SortKeyDecoder third_decoder(types[2], ORDERS[1].order);
		for (idx_t row = 0; row < count; row++) {
			std::string key;
			first.Encode(row, key);
			second.Encode(row, key);
			third.Encode(row, key);
			REQUIRE(key == SqlKey(chunk.GetVector(3), row, key.size()));

			std::string_view rest(key);
			auto output = decoded.GetVector(0);
			rest.remove_prefix(first_decoder.Decode(rest, output, row));
			output = decoded.GetVector(1);
			rest.remove_prefix(second_decoder.Decode(rest, output, row));
			output = decoded.GetVector(2);
			rest.remove_prefix(third_decoder.Decode(rest, output, row));
			REQUIRE(rest.empty());
			for (idx_t c = 0; c < 3; c++) {
				REQUIRE(decoded.GetVector(c).GetValue(row).ToText() == chunk.GetVector(c).GetValue(row).ToText());
			}
		}
	}
}

TEST_CASE("Stable C++ API: SortKey::Create and SortKey::Decode", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	conn.Execute(EDGE_TABLE).Drain();
	auto chunk = conn.Execute("SELECT st FROM edge").FetchChunk().Copy(factory);
	const auto count = chunk.GetRowCount();
	std::vector<LogicalType> types;
	types.push_back(factory.ParseType("BLOB"));
	DataChunk keys(factory, types);
	auto key_vector = keys.GetVector(0);
	SortKey::Create(chunk.GetVector(0), count, ORDERS[2].order, key_vector);
	REQUIRE(key_vector.GetSize() == count);

	// The keys equal create_sort_key's
	conn.Execute("CREATE TABLE keys (k BLOB)").Drain();
	{
		Appender appender(conn, "keys");
		appender.AppendChunk(keys);
		appender.Flush();
	}
	auto compared = conn.Execute("SELECT create_sort_key(e.st, 'DESC NULLS LAST') IS NOT DISTINCT FROM k "
	                             "FROM keys POSITIONAL JOIN edge e");
	idx_t matched = 0;
	while (auto rows = compared.FetchChunk()) {
		for (idx_t row = 0; row < rows.GetRowCount(); row++) {
			REQUIRE(rows.GetVector(0).GetValue(row).ToText() == "true");
			matched++;
		}
	}
	REQUIRE(matched == count);

	// And back through SortKey::Decode
	std::vector<LogicalType> restored_types;
	restored_types.push_back(chunk.GetVector(0).GetLogicalType());
	DataChunk restored(factory, restored_types);
	auto output = restored.GetVector(0);
	output.SetSize(count);
	auto key_view = key_vector.GetView();
	for (idx_t row = 0; row < count; row++) {
		auto key = key_view.Data<blob_t>()[key_view.SelAt(row)].view();
		REQUIRE(SortKey::Decode(key, ORDERS[2].order, output, row) == key.size());
		REQUIRE(output.GetValue(row).ToText() == chunk.GetVector(0).GetValue(row).ToText());
	}
}

TEST_CASE("Stable C++ API: malformed and unsupported sort keys", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto type = factory.ParseType("INTEGER[2]");
	std::vector<LogicalType> types;
	types.push_back(type.Copy());
	DataChunk chunk(factory, types);
	auto output = chunk.GetVector(0);
	output.SetSize(1);
	SortKeyDecoder decoder(type, SortKeyOrder {});
	// A truncated key
	REQUIRE_THROWS_WITH(decoder.Decode(std::string("\x01\x02\x80", 3), output, 0), Catch::Contains("ends before"));
	// An array key with too many elements: valid, then three valid INTEGERs and the delimiter
	std::string key("\x01", 1);
	for (int i = 0; i < 3; i++) {
		key += std::string("\x01\x80\x00\x00\x01", 5);
	}
	key.push_back('\0');
	REQUIRE_THROWS_WITH(decoder.Decode(key, output, 0), Catch::Contains("Failed to decode array"));

	auto result = conn.Execute("SELECT 1::VARIANT");
	auto variant = result.FetchChunk();
	REQUIRE_THROWS_WITH(SortKeyEncoder(variant.GetVector(0), SortKeyOrder {}), Catch::Contains("do not support"));
	uint64_t hash = 0;
	REQUIRE_THROWS_WITH(VectorHash::Hash(variant.GetVector(0), 1, &hash), Catch::Contains("do not support"));
}

TEST_CASE("Stable C++ API: hashes match hash() for every type", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	// A STRUCT of one field hashes as that field
	CheckHashes(conn, "(SELECT 'x' AS c, 7 AS k)", "c", "k");
	{
		auto result = conn.Execute("SELECT hash('x'), hash({'f': 'x'}), hash(7, 'x'), hash({'f': 7}, {'f': 'x'})");
		auto row = result.FetchChunk();
		REQUIRE(row.GetVector(0).GetValue(0).ToText() == row.GetVector(1).GetValue(0).ToText());
		REQUIRE(row.GetVector(2).GetValue(0).ToText() == row.GetVector(3).GetValue(0).ToText());
	}
	for (auto &column : AllTypesColumns(conn)) {
		if (column == "time_tz" || column == "bit") {
			// hash() collates TIME WITH TIME ZONE and BIT values first, also inside a STRUCT
			continue;
		}
		CheckHashes(conn, "test_all_types()", column, "varchar");
	}
	conn.Execute(EDGE_TABLE).Drain();
	for (auto column : EDGE_COLUMNS) {
		CheckHashes(conn, "edge", column, "l");
		CheckHashes(conn, "edge", column, "st");
	}
	CheckHashes(conn, "(SELECT [1, NULL]::INTEGER[] AS c, 7 AS k FROM range(3))", "c", "k");
	CheckHashes(conn, "(SELECT (['p', NULL, 'qq'])[1 + (r % 3)::INT] AS c, r AS k FROM range(5) t(r))", "c", "k");
	CheckHashes(conn,
	            "(SELECT (r % 256)::UTINYINT::VARCHAR || 'x' AS c, (r % 4)::TINYINT - 2 AS k FROM range(3000) t(r))",
	            "c", "k");
}
