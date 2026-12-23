#include "test_capi_v2.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 vector_copy tests: copy rows of query result vectors of several types,
// through a selection, into a chunk's vectors and into a LIST's elements.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// The first chunk of a query: one row per value of each column.
struct SourceChunk {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;

	SourceChunk(duckdb_v2_connection_handle conn, std::string_view sql) {
		REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
		chunk = StepChunk(result);
		REQUIRE(chunk != nullptr);
	}
	~SourceChunk() {
		duckdb_v2_data_chunk_destroy(&chunk);
		duckdb_v2_result_destroy(&result);
	}

	duckdb_v2_vector_handle Column(idx_t index) const {
		duckdb_v2_vector_handle vector = nullptr;
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, index, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
		return vector;
	}
};

// A one-column chunk of the given vector's type.
struct TargetChunk {
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vector = nullptr;

	TargetChunk(duckdb_v2_factory_handle factory, duckdb_v2_logical_type_handle type) {
		REQUIRE(duckdb_v2_data_chunk_create(factory, &type, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	TargetChunk(duckdb_v2_factory_handle factory, duckdb_v2_vector_handle like) {
		duckdb_v2_logical_type_handle type = nullptr;
		REQUIRE(duckdb_v2_vector_get_logical_type(like, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_create(factory, &type, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_logical_type_destroy(&type);
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	~TargetChunk() {
		duckdb_v2_data_chunk_destroy(&chunk);
	}
};

// The rows of a vector, rendered as text.
std::vector<std::string> Rows(duckdb_v2_vector_handle vector) {
	idx_t size = 0;
	REQUIRE(duckdb_v2_vector_get_size(vector, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::vector<std::string> rows;
	for (idx_t i = 0; i < size; i++) {
		duckdb_v2_value_handle value = nullptr;
		REQUIRE(duckdb_v2_vector_get_value(vector, i, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
		bool is_null = false;
		REQUIRE(duckdb_v2_value_is_null(value, &is_null, nullptr) == DUCKDB_V2_ERROR_NONE);
		rows.push_back(is_null ? "NULL" : Render(value));
		duckdb_v2_value_destroy(&value);
	}
	return rows;
}

DUCKDB_V2_ERROR CopyCode(duckdb_v2_vector_handle source, const idx_t *rows, idx_t count, duckdb_v2_vector_handle target,
                         idx_t target_offset) {
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = duckdb_v2_vector_copy(source, rows, count, target, target_offset, &err);
	duckdb_v2_error_info_destroy(&err);
	return rc;
}

constexpr const char *NESTED_SQL =
    "SELECT * FROM (VALUES (1, 'a_string_longer_than_the_inline_length', [1, 2], {'k': 'x', 'v': [true]}), "
    "(NULL, NULL, NULL, NULL), (3, 'c', [], {'k': NULL, 'v': [NULL, false]}))";

} // namespace

TEST_CASE("V2 vector_copy: gathers rows of any type through a selection", "[capi_v2][vector_copy]") {
	EnvFixture fx;
	SourceChunk source(fx.conn, NESTED_SQL);
	const idx_t rows[] = {2, 0, 0, 1};
	const std::vector<std::vector<std::string>> expected = {
	    {"3", "1", "1", "NULL"},
	    {"c", "a_string_longer_than_the_inline_length", "a_string_longer_than_the_inline_length", "NULL"},
	    {"[]", "[1, 2]", "[1, 2]", "NULL"},
	    {"{'k': NULL, 'v': [NULL, false]}", "{'k': x, 'v': [true]}", "{'k': x, 'v': [true]}", "NULL"}};
	for (idx_t col = 0; col < expected.size(); col++) {
		auto column = source.Column(col);
		TargetChunk target(fx.factory, column);
		REQUIRE(duckdb_v2_vector_copy(column, rows, 4, target.vector, 0, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Rows(target.vector) == expected[col]);
	}
}

TEST_CASE("V2 vector_copy: copies the leading rows into a window and grows the target", "[capi_v2][vector_copy]") {
	EnvFixture fx;
	SourceChunk source(fx.conn, NESTED_SQL);
	auto column = source.Column(2);
	TargetChunk target(fx.factory, column);
	// Without rows, the first rows are copied; a copy ending past the size grows the target.
	REQUIRE(duckdb_v2_vector_copy(column, nullptr, 2, target.vector, 0, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(target.vector) == std::vector<std::string> {"[1, 2]", "NULL"});
	REQUIRE(duckdb_v2_vector_copy(column, nullptr, 3, target.vector, 2, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(target.vector) == std::vector<std::string> {"[1, 2]", "NULL", "[1, 2]", "NULL", "[]"});
	// A window inside the target overwrites only its rows, including their NULL state.
	const idx_t last = 2;
	REQUIRE(duckdb_v2_vector_copy(column, &last, 1, target.vector, 1, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(target.vector) == std::vector<std::string> {"[1, 2]", "[]", "[1, 2]", "NULL", "[]"});
	// A count of 0 does nothing.
	REQUIRE(duckdb_v2_vector_copy(column, nullptr, 0, target.vector, 5, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Rows(target.vector).size() == 5);
}

TEST_CASE("V2 vector_copy: appends to the elements of a LIST", "[capi_v2][vector_copy]") {
	EnvFixture fx;
	// A constant and a dictionary source, as a query can produce them.
	SourceChunk source(fx.conn, "SELECT 'a_string_longer_than_the_inline_length' AS c, "
	                            "(['x', 'yy', NULL])[1 + (i % 3)::INT] AS d FROM range(4) t(i)");
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	auto list = MakeType(fx.factory, "list", nullptr, {MakeTypeValue(fx.factory, varchar)});
	duckdb_v2_logical_type_destroy(&varchar);
	TargetChunk target(fx.factory, list);
	duckdb_v2_logical_type_destroy(&list);
	duckdb_v2_vector_handle elements = nullptr;
	REQUIRE(duckdb_v2_vector_get_child(target.vector, 0, &elements, nullptr) == DUCKDB_V2_ERROR_NONE);

	// row 0: the constant twice; row 1: the dictionary rows 3, 2 and 1; row 2: empty
	const idx_t constant_rows[] = {0, 3};
	REQUIRE(duckdb_v2_vector_copy(source.Column(0), constant_rows, 2, elements, 0, nullptr) == DUCKDB_V2_ERROR_NONE);
	const idx_t dictionary_rows[] = {3, 2, 1};
	REQUIRE(duckdb_v2_vector_copy(source.Column(1), dictionary_rows, 3, elements, 2, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vector_set_size(target.vector, 3, nullptr) == DUCKDB_V2_ERROR_NONE);
	void *data = nullptr;
	REQUIRE(duckdb_v2_vector_get_data_mutable(target.vector, &data, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto entries = static_cast<duckdb_v2_list_entry *>(data);
	entries[0] = {0, 2};
	entries[1] = {2, 3};
	entries[2] = {5, 0};
	REQUIRE(
	    Rows(target.vector) ==
	    std::vector<std::string> {"[a_string_longer_than_the_inline_length, a_string_longer_than_the_inline_length]",
	                              "[x, NULL, yy]", "[]"});
}

TEST_CASE("V2 vector_copy: refusals leave the target unchanged", "[capi_v2][vector_copy]") {
	EnvFixture fx;
	SourceChunk source(fx.conn, "SELECT i::INTEGER AS i, i::BIGINT AS b FROM range(3) t(i)");
	auto column = source.Column(0);
	TargetChunk target(fx.factory, column);
	REQUIRE(duckdb_v2_vector_copy(column, nullptr, 3, target.vector, 0, nullptr) == DUCKDB_V2_ERROR_NONE);

	// another type
	REQUIRE(CopyCode(source.Column(1), nullptr, 1, target.vector, 0) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// the same vector
	REQUIRE(CopyCode(target.vector, nullptr, 1, target.vector, 0) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// a gap after the target
	REQUIRE(CopyCode(column, nullptr, 1, target.vector, 4) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// rows out of range
	const idx_t out_of_range[] = {0, 3};
	REQUIRE(CopyCode(column, out_of_range, 2, target.vector, 0) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(CopyCode(column, nullptr, 4, target.vector, 0) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// a target that is not FLAT
	TargetChunk constant(fx.factory, column);
	duckdb_v2_value_handle seven = nullptr;
	REQUIRE(duckdb_v2_value_create_int(fx.factory, 7, &seven, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vector_make_constant(constant.vector, seven, 2, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&seven);
	REQUIRE(CopyCode(column, nullptr, 1, constant.vector, 0) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// null handles
	REQUIRE(duckdb_v2_vector_copy(nullptr, nullptr, 1, target.vector, 0, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_vector_copy(column, nullptr, 1, nullptr, 0, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	REQUIRE(Rows(target.vector) == std::vector<std::string> {"0", "1", "2"});
}

} // namespace test_capi_v2
