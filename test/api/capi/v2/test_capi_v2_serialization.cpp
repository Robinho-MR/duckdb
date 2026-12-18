#include "test_capi_v2.hpp"

#include <string>

// ---------------------------------------------------------------------------
// V2 serialization tests: data chunks and logical types written in DuckDB's binary format and read back.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

void CollectBytes(const char *text, idx_t text_length, void *user_data, duckdb_v2_error_info_handle *) {
	static_cast<std::string *>(user_data)->append(text, text_length);
}

} // namespace

TEST_CASE("V2 serialization: a data chunk round-trips", "[capi_v2][serialization]") {
	EnvFixture fx;
	duckdb_v2_result_handle r = nullptr;
	REQUIRE(Query(fx.conn,
	              "SELECT i::INTEGER AS i, CASE WHEN i % 2 = 0 THEN 'value ' || i END AS s, [i, i + 1] AS l, "
	              "{'a': i}::STRUCT(a BIGINT) AS st FROM range(10) t(i)",
	              &r, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(r);
	REQUIRE(chunk != nullptr);

	std::string bytes;
	REQUIRE(duckdb_v2_data_chunk_serialize(chunk, nullptr, 0, CollectBytes, &bytes, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(!bytes.empty());
	std::string old_bytes;
	REQUIRE(duckdb_v2_data_chunk_serialize(chunk, "v1.0.0", 6, CollectBytes, &old_bytes, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	// two chunks back to back: each read reports where the next starts
	auto both = bytes + old_bytes;

	duckdb_v2_data_chunk_handle first = nullptr;
	idx_t read = 0;
	REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, both.data(), both.size(), &first, &read, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(read == bytes.size());
	duckdb_v2_data_chunk_handle second = nullptr;
	idx_t second_read = 0;
	REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, both.data() + read, both.size() - read, &second, &second_read,
	                                         nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(second_read == old_bytes.size());

	for (auto copy : {first, second}) {
		idx_t size = 0;
		REQUIRE(duckdb_v2_data_chunk_get_size(copy, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(size == 10);
		idx_t columns = 0;
		REQUIRE(duckdb_v2_data_chunk_get_vector_count(copy, &columns, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(columns == 4);
	}
	// serializing the copy gives the same bytes
	std::string again;
	REQUIRE(duckdb_v2_data_chunk_serialize(first, nullptr, 0, CollectBytes, &again, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(again == bytes);
	duckdb_v2_data_chunk_destroy(&first);
	duckdb_v2_data_chunk_destroy(&second);

	SECTION("truncated or foreign bytes are refused") {
		duckdb_v2_data_chunk_handle bad = nullptr;
		REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, bytes.data(), bytes.size() / 2, &bad, &read, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(bad == nullptr);
		REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, bytes.data(), 0, &bad, &read, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		std::string junk(16, '\xff');
		REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, junk.data(), junk.size(), &bad, &read, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(bad == nullptr);
	}
	SECTION("an unknown storage version is refused") {
		std::string out;
		REQUIRE(duckdb_v2_data_chunk_serialize(chunk, "no-such-version", 15, CollectBytes, &out, nullptr) !=
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(out.empty());
	}
	SECTION("null arguments are refused") {
		duckdb_v2_data_chunk_handle out = nullptr;
		REQUIRE(duckdb_v2_data_chunk_serialize(nullptr, nullptr, 0, CollectBytes, &bytes, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_data_chunk_serialize(chunk, nullptr, 0, nullptr, &bytes, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_data_chunk_deserialize(nullptr, bytes.data(), bytes.size(), &out, &read, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, nullptr, 3, &out, &read, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_data_chunk_deserialize(fx.factory, bytes.data(), bytes.size(), &out, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&r);
}

TEST_CASE("V2 serialization: a logical type round-trips", "[capi_v2][serialization]") {
	EnvFixture fx;
	std::string text = "STRUCT(a INTEGER[], b MAP(VARCHAR, DECIMAL(18, 3)), c ENUM('x', 'y'))";
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_from_text(fx.factory, text.data(), text.size(), &type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	std::string bytes;
	REQUIRE(duckdb_v2_logical_type_serialize(type, "latest", 6, CollectBytes, &bytes, nullptr) == DUCKDB_V2_ERROR_NONE);
	bytes += "trailing";

	duckdb_v2_logical_type_handle copy = nullptr;
	idx_t read = 0;
	REQUIRE(duckdb_v2_logical_type_deserialize(bytes.data(), bytes.size(), &copy, &read, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(read == bytes.size() - 8);
	DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
	REQUIRE(duckdb_v2_logical_type_get_id(copy, &id, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(id == DUCKDB_V2_LOGICAL_TYPE_ID_STRUCT);
	std::string again;
	REQUIRE(duckdb_v2_logical_type_serialize(copy, "latest", 6, CollectBytes, &again, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(again == bytes.substr(0, read));

	duckdb_v2_logical_type_handle bad = nullptr;
	REQUIRE(duckdb_v2_logical_type_deserialize(bytes.data(), 3, &bad, &read, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(bad == nullptr);
	REQUIRE(duckdb_v2_logical_type_deserialize(nullptr, 3, &bad, &read, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_logical_type_serialize(nullptr, nullptr, 0, CollectBytes, &again, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_logical_type_destroy(&copy);
	duckdb_v2_logical_type_destroy(&type);
}

} // namespace test_capi_v2
