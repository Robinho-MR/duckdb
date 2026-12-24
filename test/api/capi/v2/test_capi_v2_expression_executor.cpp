#include "test_capi_v2.hpp"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// V2 expression executor tests: scalar expressions and single aggregate calls over the columns of a chunk.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

duckdb_v2_logical_type_handle ParseType(duckdb_v2_factory_handle factory, std::string_view text) {
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_from_text(factory, text.data(), text.size(), &type, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	return type;
}

//! The inputs of the tests: a INTEGER, b VARCHAR
struct Inputs {
	std::vector<const char *> names {"a", "b"};
	std::vector<idx_t> lengths {1, 1};
	std::vector<duckdb_v2_logical_type_handle> types;

	explicit Inputs(duckdb_v2_factory_handle factory) {
		types.push_back(MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER));
		types.push_back(MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR));
	}
	~Inputs() {
		for (auto &type : types) {
			duckdb_v2_logical_type_destroy(&type);
		}
	}
};

DUCKDB_V2_ERROR Create(duckdb_v2_factory_handle factory, const Inputs &inputs, std::string_view expression,
                       duckdb_v2_expression_executor_handle *executor, duckdb_v2_error_info_handle *err = nullptr) {
	return duckdb_v2_expression_executor_create(factory, expression.data(), expression.size(), inputs.names.data(),
	                                            inputs.lengths.data(), inputs.types.data(), inputs.types.size(),
	                                            executor, err);
}

std::string ExecutorErrorText(duckdb_v2_error_info_handle err) {
	const char *text = nullptr;
	idx_t length = 0;
	REQUIRE(duckdb_v2_error_info_get_text(err, &text, &length) == DUCKDB_V2_ERROR_NONE);
	return std::string(text, length);
}

//! Creation fails, with an error that names the problem
void RequireCreateFails(duckdb_v2_factory_handle factory, const Inputs &inputs, std::string_view expression,
                        std::string_view message) {
	duckdb_v2_expression_executor_handle executor = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	INFO(expression);
	REQUIRE(Create(factory, inputs, expression, &executor, &err) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(executor == nullptr);
	REQUIRE_THAT(ExecutorErrorText(err), Catch::Matchers::Contains(std::string(message)));
	duckdb_v2_error_info_destroy(&err);
}

//! A chunk of the inputs: rows of (a, b), nullptr standing in for NULL
struct InputChunk {
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle a = nullptr;
	duckdb_v2_vector_handle b = nullptr;

	InputChunk(duckdb_v2_factory_handle factory, const Inputs &inputs, const std::vector<const char *> &a_rows,
	           const std::vector<const char *> &b_rows) {
		REQUIRE(duckdb_v2_data_chunk_create(factory, inputs.types.data(), 2, &chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &a, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 1, &b, nullptr) == DUCKDB_V2_ERROR_NONE);
		Fill(factory, a, inputs.types[0], a_rows);
		Fill(factory, b, inputs.types[1], b_rows);
	}
	~InputChunk() {
		duckdb_v2_data_chunk_destroy(&chunk);
	}

	static void Fill(duckdb_v2_factory_handle factory, duckdb_v2_vector_handle vector,
	                 duckdb_v2_logical_type_handle type, const std::vector<const char *> &rows) {
		REQUIRE(duckdb_v2_vector_set_size(vector, rows.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
		for (idx_t i = 0; i < rows.size(); i++) {
			if (!rows[i]) {
				REQUIRE(duckdb_v2_vector_set_null(vector, i, nullptr) == DUCKDB_V2_ERROR_NONE);
				continue;
			}
			auto value = MakeValueFromText(factory, type, rows[i]);
			REQUIRE(duckdb_v2_vector_set_value(vector, i, value, nullptr) == DUCKDB_V2_ERROR_NONE);
			duckdb_v2_value_destroy(&value);
		}
	}
};

//! A one-column chunk of the given type, for result vectors
struct ResultChunk {
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vector = nullptr;

	ResultChunk(duckdb_v2_factory_handle factory, duckdb_v2_logical_type_handle type) {
		REQUIRE(duckdb_v2_data_chunk_create(factory, &type, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	ResultChunk(duckdb_v2_factory_handle factory, duckdb_v2_expression_executor_handle executor) {
		duckdb_v2_logical_type_handle type = nullptr;
		REQUIRE(duckdb_v2_expression_executor_get_return_type(executor, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_data_chunk_create(factory, &type, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_logical_type_destroy(&type);
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	~ResultChunk() {
		duckdb_v2_data_chunk_destroy(&chunk);
	}

	//! The rows rendered as text, "NULL" for NULL
	std::vector<std::string> Rows() const {
		idx_t size = 0;
		REQUIRE(duckdb_v2_vector_get_size(vector, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
		std::vector<std::string> result;
		for (idx_t i = 0; i < size; i++) {
			duckdb_v2_value_handle value = nullptr;
			REQUIRE(duckdb_v2_vector_get_value(vector, i, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
			bool is_null = false;
			REQUIRE(duckdb_v2_value_is_null(value, &is_null, nullptr) == DUCKDB_V2_ERROR_NONE);
			result.push_back(is_null ? "NULL" : Render(value));
			duckdb_v2_value_destroy(&value);
		}
		return result;
	}
};

std::vector<std::string> Execute(duckdb_v2_factory_handle factory, duckdb_v2_expression_executor_handle executor,
                                 const InputChunk &input) {
	ResultChunk result(factory, executor);
	REQUIRE(duckdb_v2_expression_executor_execute(executor, input.chunk, result.vector, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	return result.Rows();
}

std::vector<std::string> Finalize(duckdb_v2_factory_handle factory, duckdb_v2_expression_executor_handle executor) {
	ResultChunk result(factory, executor);
	REQUIRE(duckdb_v2_expression_executor_finalize(executor, result.vector, nullptr) == DUCKDB_V2_ERROR_NONE);
	return result.Rows();
}

} // namespace

TEST_CASE("V2 expression executor: a scalar expression over the input columns", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"1", nullptr, "3"}, {"x", "y", nullptr});

	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "A + 1", &executor) == DUCKDB_V2_ERROR_NONE);
	DUCKDB_V2_EXPRESSION_EXECUTOR_KIND kind = DUCKDB_V2_EXPRESSION_EXECUTOR_KIND_AGGREGATE;
	REQUIRE(duckdb_v2_expression_executor_get_kind(executor, &kind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(kind == DUCKDB_V2_EXPRESSION_EXECUTOR_KIND_SCALAR);
	duckdb_v2_logical_type_handle type = nullptr;
	REQUIRE(duckdb_v2_expression_executor_get_return_type(executor, &type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Render(type) == "INTEGER");
	duckdb_v2_logical_type_destroy(&type);
	// names match case-insensitively, NULLs stay NULL, and a second chunk reuses the executor
	REQUIRE(Execute(fx.factory, executor, input) == std::vector<std::string> {"2", "NULL", "4"});
	InputChunk second(fx.factory, inputs, {"10"}, {"z"});
	REQUIRE(Execute(fx.factory, executor, second) == std::vector<std::string> {"11"});
	duckdb_v2_expression_executor_destroy(&executor);
	REQUIRE(executor == nullptr);
	duckdb_v2_expression_executor_destroy(&executor);

	// a string literal with a quote in it, and a lambda that captures an input column
	REQUIRE(Create(fx.factory, inputs, "b || 'it''s'", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, executor, input) == std::vector<std::string> {"xit's", "yit's", "NULL"});
	duckdb_v2_expression_executor_destroy(&executor);
	REQUIRE(Create(fx.factory, inputs, "list_transform([1, 2], lambda x: x * a)", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, executor, input) == std::vector<std::string> {"[1, 2]", "[NULL, NULL]", "[3, 6]"});
	duckdb_v2_expression_executor_destroy(&executor);

	// a field name with a quote in it, as a data-dependent shredding type would carry
	REQUIRE(Create(fx.factory, inputs, "{'it''s': a}", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, executor, input) ==
	        std::vector<std::string> {"{'it\\'s': 1}", "{'it\\'s': NULL}", "{'it\\'s': 3}"});
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: created on several threads of one client", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	// the binds of one client take turns; Catch's assertions are not thread-safe, so the threads only count
	std::atomic<idx_t> created {0};
	std::atomic<idx_t> failed {0};
	std::vector<std::thread> threads;
	for (idx_t t = 0; t < 4; t++) {
		threads.emplace_back([&]() {
			for (idx_t i = 0; i < 25; i++) {
				duckdb_v2_expression_executor_handle executor = nullptr;
				if (Create(fx.factory, inputs, "list_transform([a, 2], lambda x: x * a) || [length(b)]", &executor) ==
				    DUCKDB_V2_ERROR_NONE) {
					created++;
				} else {
					failed++;
				}
				duckdb_v2_expression_executor_destroy(&executor);
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	REQUIRE(failed == 0);
	REQUIRE(created == 100);
}

TEST_CASE("V2 expression executor: constant and sequence inputs", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"1", "2", "3"}, {"x", "y", "z"});
	REQUIRE(duckdb_v2_vector_make_sequence(input.a, 10, 5, 3, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto p = MakeVarcharValue(fx.factory, "p");
	REQUIRE(duckdb_v2_vector_make_constant(input.b, p, 3, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&p);

	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "b || a", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, executor, input) == std::vector<std::string> {"p10", "p15", "p20"});
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: constant and dictionary inputs", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"1", "2", "3"}, {"x", "y", "z"});
	auto five = MakeInt32Value(fx.factory, 5);
	REQUIRE(duckdb_v2_vector_make_constant(input.a, five, 3, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&five);

	duckdb_v2_vector_dictionary_handle dictionary = nullptr;
	REQUIRE(duckdb_v2_vector_dictionary_create(fx.factory, inputs.types[1], 2, &dictionary, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vector_handle values = nullptr;
	REQUIRE(duckdb_v2_vector_dictionary_get_vector(dictionary, &values, nullptr) == DUCKDB_V2_ERROR_NONE);
	InputChunk::Fill(fx.factory, values, inputs.types[1], {"p", nullptr});
	const duckdb_v2_sel_t indices[] = {1, 0, 0};
	REQUIRE(duckdb_v2_vector_set_dictionary(input.b, dictionary, indices, 3, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vector_dictionary_destroy(&dictionary);

	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "b || a", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, executor, input) == std::vector<std::string> {"NULL", "p5", "p5"});
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: what an expression may not contain", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	RequireCreateFails(fx.factory, inputs, "c + 1", "c");
	RequireCreateFails(fx.factory, inputs, "(SELECT 1)", "subqueries");
	RequireCreateFails(fx.factory, inputs, "a IN (SELECT 1)", "subqueries");
	RequireCreateFails(fx.factory, inputs, "row_number() OVER ()", "window");
	RequireCreateFails(fx.factory, inputs, "a + $1", "parameters");
	RequireCreateFails(fx.factory, inputs, "sum(a) + 1", "single call at its top");
	RequireCreateFails(fx.factory, inputs, "sum(sum(a))", "single call at its top");
	RequireCreateFails(fx.factory, inputs, "count(DISTINCT a)", "DISTINCT");
	RequireCreateFails(fx.factory, inputs, "sum(a) FILTER (WHERE a > 1)", "FILTER");
	RequireCreateFails(fx.factory, inputs, "a, b", "single expression");
	RequireCreateFails(fx.factory, inputs, "a FROM range(3) t(a)", "single expression");
	RequireCreateFails(fx.factory, inputs, "a WHERE a > 1", "single expression");
	RequireCreateFails(fx.factory, inputs, "1; DROP TABLE x", "single expression");
	RequireCreateFails(fx.factory, inputs, "a +", "syntax error");

	// an input name used twice fails
	Inputs twice(fx.factory);
	twice.names = {"a", "A"};
	RequireCreateFails(fx.factory, twice, "a", "duplicate column name");

	// an instance factory has no client to bind with
	duckdb_v2_factory_handle instance_factory = nullptr;
	REQUIRE(duckdb_v2_instance_get_factory(fx.instance, &instance_factory, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(instance_factory, inputs, "a", &executor) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(executor == nullptr);
	REQUIRE(Create(fx.factory, inputs, "a", nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_expression_executor_create(fx.factory, "a", 1, nullptr, nullptr, nullptr, 2, &executor,
	                                             nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 expression executor: chunks and results must match", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"1", "2"}, {"7", "8"});
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "CAST(b AS INTEGER)", &executor) == DUCKDB_V2_ERROR_NONE);

	// a result vector of another type
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	ResultChunk wrong(fx.factory, varchar);
	duckdb_v2_logical_type_destroy(&varchar);
	REQUIRE(duckdb_v2_expression_executor_execute(executor, input.chunk, wrong.vector, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	// a chunk of other columns
	ResultChunk result(fx.factory, executor);
	REQUIRE(duckdb_v2_expression_executor_execute(executor, result.chunk, result.vector, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	// an error the expression raises fails the call
	InputChunk bad(fx.factory, inputs, {"1"}, {"not a number"});
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_expression_executor_execute(executor, bad.chunk, result.vector, &err) ==
	        DUCKDB_V2_ERROR_TYPE_CONVERSION);
	REQUIRE_THAT(ExecutorErrorText(err), Catch::Matchers::Contains("not a number"));
	duckdb_v2_error_info_destroy(&err);

	// a scalar executor neither updates nor finalizes
	REQUIRE(duckdb_v2_expression_executor_update(executor, input.chunk, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_expression_executor_finalize(executor, result.vector, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_expression_executor_execute(nullptr, input.chunk, result.vector, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: a single aggregate call", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk first(fx.factory, inputs, {"1", nullptr, "3"}, {"x", "y", nullptr});
	InputChunk second(fx.factory, inputs, {"10"}, {"z"});

	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "sum(a * 2)", &executor) == DUCKDB_V2_ERROR_NONE);
	DUCKDB_V2_EXPRESSION_EXECUTOR_KIND kind = DUCKDB_V2_EXPRESSION_EXECUTOR_KIND_SCALAR;
	REQUIRE(duckdb_v2_expression_executor_get_kind(executor, &kind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(kind == DUCKDB_V2_EXPRESSION_EXECUTOR_KIND_AGGREGATE);
	REQUIRE(duckdb_v2_expression_executor_update(executor, first.chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_update(executor, second.chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Finalize(fx.factory, executor) == std::vector<std::string> {"28"});
	// finalizing resets: the next result is the sum over no rows
	REQUIRE(Finalize(fx.factory, executor) == std::vector<std::string> {"NULL"});
	REQUIRE(duckdb_v2_expression_executor_update(executor, second.chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Finalize(fx.factory, executor) == std::vector<std::string> {"20"});

	// an aggregate executor does not execute
	ResultChunk result(fx.factory, executor);
	REQUIRE(duckdb_v2_expression_executor_execute(executor, first.chunk, result.vector, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_expression_executor_update(executor, result.chunk, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_expression_executor_destroy(&executor);

	// count over no rows is 0, an aggregate without arguments works, and a state left unfinalized is destroyed
	REQUIRE(Create(fx.factory, inputs, "count(b)", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_update(executor, first.chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Finalize(fx.factory, executor) == std::vector<std::string> {"2"});
	REQUIRE(Finalize(fx.factory, executor) == std::vector<std::string> {"0"});
	duckdb_v2_expression_executor_destroy(&executor);
	REQUIRE(Create(fx.factory, inputs, "count(*)", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_update(executor, first.chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Finalize(fx.factory, executor) == std::vector<std::string> {"3"});
	duckdb_v2_expression_executor_destroy(&executor);
	REQUIRE(Create(fx.factory, inputs, "string_agg(b, ',')", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_update(executor, first.chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: an aggregate state counts against the memory limit",
          "[capi_v2][expression_executor]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET memory_limit = '64MB'");
	Inputs inputs(fx.factory);
	std::string big(1 << 20, 'x');
	InputChunk input(fx.factory, inputs, {"1"}, {big.c_str()});
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "string_agg(b, '')", &executor) == DUCKDB_V2_ERROR_NONE);
	auto rc = DUCKDB_V2_ERROR_NONE;
	duckdb_v2_error_info_handle err = nullptr;
	for (idx_t i = 0; i < 256 && rc == DUCKDB_V2_ERROR_NONE; i++) {
		rc = duckdb_v2_expression_executor_update(executor, input.chunk, &err);
	}
	REQUIRE(rc == DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY);
	REQUIRE_THAT(ExecutorErrorText(err), Catch::Matchers::Contains("memory"));
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: created outside and inside a transaction", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"4"}, {"x"});
	ExecSQL(fx.conn, "CREATE MACRO times_ten(x) AS x * 10");

	// no transaction is active: binding runs in one of its own, and sees the catalog
	duckdb_v2_expression_executor_handle outside = nullptr;
	REQUIRE(Create(fx.factory, inputs, "times_ten(a)", &outside) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, outside, input) == std::vector<std::string> {"40"});

	// inside an explicit transaction, binding sees what the transaction created
	ExecSQL(fx.conn, "BEGIN");
	ExecSQL(fx.conn, "CREATE MACRO plus_two(x) AS x + 2");
	duckdb_v2_expression_executor_handle inside = nullptr;
	REQUIRE(Create(fx.factory, inputs, "plus_two(a)", &inside) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Execute(fx.factory, inside, input) == std::vector<std::string> {"6"});
	ExecSQL(fx.conn, "ROLLBACK");
	// the executors keep working after the transaction ends
	REQUIRE(Execute(fx.factory, inside, input) == std::vector<std::string> {"6"});
	REQUIRE(Execute(fx.factory, outside, input) == std::vector<std::string> {"40"});
	duckdb_v2_expression_executor_destroy(&inside);
	duckdb_v2_expression_executor_destroy(&outside);
	RequireCreateFails(fx.factory, inputs, "plus_two(a)", "plus_two");
}

namespace {

//! Selects with the executor: the rows of `sel_in`, or the first `count_in` rows when it is empty
std::vector<duckdb_v2_sel_t> Select(duckdb_v2_expression_executor_handle executor, const InputChunk &input,
                                    std::vector<duckdb_v2_sel_t> sel_in, idx_t count_in) {
	std::vector<duckdb_v2_sel_t> sel_out(count_in + 1, 999);
	idx_t count_out = 999;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, sel_in.empty() ? nullptr : sel_in.data(),
	                                             count_in, sel_out.data(), &count_out,
	                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(count_out <= count_in);
	sel_out.resize(count_out);
	return sel_out;
}

using Sel = std::vector<duckdb_v2_sel_t>;

} // namespace

TEST_CASE("V2 expression executor: selecting the rows a predicate is true for", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"5", "2", nullptr, "3", "1", "0"}, {"x", "y", "z", nullptr, "w", "q"});
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "a > 1", &executor) == DUCKDB_V2_ERROR_NONE);

	// every row, the first rows, or the rows of a selection; NULL is not true
	REQUIRE(Select(executor, input, {}, 6) == Sel {0, 1, 3});
	REQUIRE(Select(executor, input, {}, 2) == Sel {0, 1});
	REQUIRE(Select(executor, input, {0, 2, 3, 5}, 4) == Sel {0, 3});
	REQUIRE(Select(executor, input, {4, 5}, 2).empty());
	// selecting on some of the rows leaves the chunk as it was
	idx_t size = 0;
	REQUIRE(duckdb_v2_vector_get_size(input.a, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(size == 6);
	REQUIRE(Select(executor, input, {}, 6) == Sel {0, 1, 3});

	// a constant column is not resized either
	InputChunk constant(fx.factory, inputs, {"5", "5", "5", "5"}, {"x", "y", "z", "w"});
	auto five = MakeValueFromText(fx.factory, inputs.types[0], "5");
	REQUIRE(duckdb_v2_vector_make_constant(constant.a, five, 4, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&five);
	REQUIRE(Select(executor, constant, {1, 3}, 2) == Sel {1, 3});
	REQUIRE(Select(executor, constant, {}, 3) == Sel {0, 1, 2});
	REQUIRE(duckdb_v2_vector_get_size(constant.a, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(size == 4);
	REQUIRE(Select(executor, constant, {}, 4) == Sel {0, 1, 2, 3});

	// a selection must be increasing
	Sel unordered {5, 3, 2, 0};
	Sel unordered_out(4);
	idx_t unordered_count = 0;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, unordered.data(), 4, unordered_out.data(),
	                                             &unordered_count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	Sel repeated {1, 1};
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, repeated.data(), 2, unordered_out.data(),
	                                             &unordered_count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// the selection can be refined in place
	Sel in_place {0, 1, 2, 3, 4, 5};
	idx_t count = 0;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, in_place.data(), 6, in_place.data(), &count,
	                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(count == 3);
	in_place.resize(count);
	REQUIRE(in_place == Sel {0, 1, 3});
	duckdb_v2_expression_executor_handle second = nullptr;
	REQUIRE(Create(fx.factory, inputs, "b <> 'y'", &second) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_select(second, input.chunk, in_place.data(), count, in_place.data(), &count,
	                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	in_place.resize(count);
	REQUIRE(in_place == Sel {0});
	duckdb_v2_expression_executor_destroy(&second);

	// a conjunction refines a selection in place, and writes no entry past the rows it evaluates
	duckdb_v2_expression_executor_handle conjunction = nullptr;
	REQUIRE(Create(fx.factory, inputs, "a > 1 AND b <> 'y'", &conjunction) == DUCKDB_V2_ERROR_NONE);
	Sel guarded {0, 1, 3, 4, 5, 77};
	REQUIRE(duckdb_v2_expression_executor_select(conjunction, input.chunk, guarded.data(), 5, guarded.data(), &count,
	                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(count == 1);
	REQUIRE(guarded[0] == 0);
	REQUIRE(guarded[5] == 77);
	Sel exact(3);
	REQUIRE(duckdb_v2_expression_executor_select(conjunction, input.chunk, nullptr, 3, exact.data(), &count, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(count == 1);
	REQUIRE(exact[0] == 0);
	duckdb_v2_expression_executor_destroy(&conjunction);

	// a column the expression does not read need not be filled in yet: the rows are those of the columns it reads
	InputChunk only_a(fx.factory, inputs, {"5", "2", nullptr, "3", "1", "0"}, {});
	REQUIRE(Select(executor, only_a, {}, 6) == Sel {0, 1, 3});
	duckdb_v2_expression_executor_handle reads_b = nullptr;
	REQUIRE(Create(fx.factory, inputs, "b <> 'y'", &reads_b) == DUCKDB_V2_ERROR_NONE);
	Sel unread(6);
	REQUIRE(duckdb_v2_expression_executor_select(reads_b, only_a.chunk, nullptr, 6, unread.data(), &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_expression_executor_destroy(&reads_b);

	// no rows to evaluate: nothing is written, and the output array may be null
	count = 999;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 0, nullptr, &count, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(count == 0);

	// more rows than the chunk has, or a selected row past its end
	Sel out(8);
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 7, out.data(), &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	Sel past_end {1, 6};
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, past_end.data(), 2, out.data(), &count, &err) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE_THAT(ExecutorErrorText(err), Catch::Matchers::Contains("selection"));
	duckdb_v2_error_info_destroy(&err);
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 6, nullptr, &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 6, out.data(), nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_expression_executor_select(nullptr, input.chunk, nullptr, 6, out.data(), &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	// a chunk of other columns
	ResultChunk other(fx.factory, executor);
	REQUIRE(duckdb_v2_expression_executor_select(executor, other.chunk, nullptr, 0, out.data(), &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_expression_executor_destroy(&executor);

	// only a BOOLEAN scalar expression selects
	REQUIRE(Create(fx.factory, inputs, "a + 1", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 6, out.data(), &count, &err) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE_THAT(ExecutorErrorText(err), Catch::Matchers::Contains("BOOLEAN"));
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_expression_executor_destroy(&executor);
	REQUIRE(Create(fx.factory, inputs, "bool_and(a > 1)", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 6, out.data(), &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_expression_executor_destroy(&executor);

	// an error the expression raises fails the call
	REQUIRE(Create(fx.factory, inputs, "CAST(b AS INTEGER) > 0", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, nullptr, 6, out.data(), &count, &err) ==
	        DUCKDB_V2_ERROR_TYPE_CONVERSION);
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_expression_executor_destroy(&executor);
}

namespace {

//! Makes the vector a dictionary vector of the values, nullptr standing in for NULL
void SetDictionary(duckdb_v2_factory_handle factory, duckdb_v2_vector_handle vector, duckdb_v2_logical_type_handle type,
                   const std::vector<const char *> &values, const std::vector<duckdb_v2_sel_t> &indices) {
	duckdb_v2_vector_dictionary_handle dictionary = nullptr;
	REQUIRE(duckdb_v2_vector_dictionary_create(factory, type, values.size(), &dictionary, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vector_handle dictionary_values = nullptr;
	REQUIRE(duckdb_v2_vector_dictionary_get_vector(dictionary, &dictionary_values, nullptr) == DUCKDB_V2_ERROR_NONE);
	InputChunk::Fill(factory, dictionary_values, type, values);
	REQUIRE(duckdb_v2_vector_set_dictionary(vector, dictionary, indices.data(), indices.size(), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_vector_dictionary_destroy(&dictionary);
}

//! The rows whose index points at a value the predicate keeps
Sel Expected(const std::vector<duckdb_v2_sel_t> &indices, const std::vector<bool> &keeps, const Sel &rows) {
	Sel result;
	for (auto row : rows) {
		if (keeps[indices[row]]) {
			result.push_back(row);
		}
	}
	return result;
}

Sel AllRows(idx_t count) {
	Sel result;
	for (idx_t i = 0; i < count; i++) {
		result.push_back(static_cast<duckdb_v2_sel_t>(i));
	}
	return result;
}

} // namespace

TEST_CASE("V2 expression executor: selecting on a dictionary input", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	InputChunk input(fx.factory, inputs, {"5", "2", nullptr, "3", "1", "0"}, {});
	const std::vector<duckdb_v2_sel_t> indices {0, 1, 2, 1, 0, 2};
	SetDictionary(fx.factory, input.b, inputs.types[1], {"x", "y", nullptr}, indices);
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "b <> 'y'", &executor) == DUCKDB_V2_ERROR_NONE);
	// every row, the first rows, the rows of a selection, and in place; NULL is not true
	REQUIRE(Select(executor, input, {}, 6) == Sel {0, 4});
	REQUIRE(Select(executor, input, {}, 6) == Sel {0, 4});
	REQUIRE(Select(executor, input, {}, 3) == Sel {0});
	REQUIRE(Select(executor, input, {1, 2, 4, 5}, 4) == Sel {4});
	Sel in_place {0, 1, 3, 4};
	idx_t count = 0;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, in_place.data(), 4, in_place.data(), &count,
	                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	in_place.resize(count);
	REQUIRE(in_place == Sel {0, 4});

	// another dictionary of the same size with other values: nothing of the previous one is reused
	SetDictionary(fx.factory, input.b, inputs.types[1], {"y", "x", nullptr}, indices);
	REQUIRE(Select(executor, input, {}, 6) == Sel {1, 3});
	REQUIRE(Select(executor, input, {0, 3, 4}, 3) == Sel {3});
	duckdb_v2_expression_executor_destroy(&executor);

	// an expression of two columns, or of none
	REQUIRE(Create(fx.factory, inputs, "a > 1 AND b <> 'y'", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Select(executor, input, {}, 6) == Sel {1, 3});
	REQUIRE(Select(executor, input, {0, 3, 4}, 3) == Sel {3});
	duckdb_v2_expression_executor_destroy(&executor);
	REQUIRE(Create(fx.factory, inputs, "1 < 2", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Select(executor, input, {}, 6) == AllRows(6));
	REQUIRE(Select(executor, input, {2, 5}, 2) == Sel {2, 5});
	duckdb_v2_expression_executor_destroy(&executor);

	// a cast that fails on a value no row refers to raises no error
	SetDictionary(fx.factory, input.b, inputs.types[1], {"5", "oops", "2"}, {0, 2, 0, 2, 2, 0});
	REQUIRE(Create(fx.factory, inputs, "CAST(b AS INTEGER) > 3", &executor) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Select(executor, input, {}, 6) == Sel {0, 2, 5});
	duckdb_v2_expression_executor_destroy(&executor);
}

namespace {

//! Selects with the executor and returns the error text, failing the test if the call succeeds
std::string SelectError(duckdb_v2_expression_executor_handle executor, const InputChunk &input, Sel sel_in) {
	Sel sel_out(sel_in.size());
	idx_t count = 0;
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, sel_in.data(), sel_in.size(), sel_out.data(),
	                                             &count, &err) == DUCKDB_V2_ERROR_INPUT_INVALID);
	auto text = ExecutorErrorText(err);
	duckdb_v2_error_info_destroy(&err);
	return text;
}

} // namespace

TEST_CASE("V2 expression executor: the selection is checked on a full vector", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	static constexpr idx_t ROWS = 2048;
	std::vector<std::string> texts;
	for (idx_t i = 0; i < ROWS; i++) {
		texts.push_back(std::to_string(i % 7));
	}
	std::vector<const char *> a_rows;
	for (auto &text : texts) {
		a_rows.push_back(text.c_str());
	}
	InputChunk input(fx.factory, inputs, a_rows, {});
	std::vector<duckdb_v2_sel_t> indices;
	for (idx_t i = 0; i < ROWS; i++) {
		indices.push_back(static_cast<duckdb_v2_sel_t>(i % 3));
	}
	SetDictionary(fx.factory, input.b, inputs.types[1], {"x", "y", nullptr}, indices);

	for (auto expression : {"a > 3", "b <> 'y'"}) {
		INFO(expression);
		duckdb_v2_expression_executor_handle executor = nullptr;
		REQUIRE(Create(fx.factory, inputs, expression, &executor) == DUCKDB_V2_ERROR_NONE);
		const std::string name = "duckdb_v2_expression_executor_select: ";

		// a row past the end, at the last row or before a row out of order: the first problem is reported
		auto past_end = AllRows(ROWS);
		past_end[ROWS - 1] = ROWS;
		REQUIRE_THAT(
		    SelectError(executor, input, past_end),
		    Catch::Matchers::Contains(name + "row 2047 of the selection is 2048, but the chunk has 2048 rows"));
		auto jump = AllRows(ROWS);
		jump[1500] = 5000;
		REQUIRE_THAT(
		    SelectError(executor, input, jump),
		    Catch::Matchers::Contains(name + "row 1500 of the selection is 5000, but the chunk has 2048 rows"));
		// a row out of order comes before a row past the end
		auto unordered = AllRows(ROWS);
		unordered[100] = 50;
		unordered[ROWS - 1] = ROWS + 10;
		REQUIRE_THAT(SelectError(executor, input, unordered),
		             Catch::Matchers::Contains(name + "the selection is not increasing at row 100"));
		// a repeated row is not increasing
		auto repeated = AllRows(ROWS);
		repeated[ROWS - 1] = repeated[ROWS - 2];
		REQUIRE_THAT(SelectError(executor, input, repeated),
		             Catch::Matchers::Contains(name + "the selection is not increasing at row 2047"));

		// the rows that pass, written to another array and in place
		Sel expected;
		for (idx_t i = 0; i < ROWS; i += 2) {
			const bool keep = expression[0] == 'a' ? i % 7 > 3 : indices[i] == 0;
			if (keep) {
				expected.push_back(static_cast<duckdb_v2_sel_t>(i));
			}
		}
		Sel even;
		for (idx_t i = 0; i < ROWS; i += 2) {
			even.push_back(static_cast<duckdb_v2_sel_t>(i));
		}
		REQUIRE(Select(executor, input, even, even.size()) == expected);
		for (idx_t round = 0; round < 2; round++) {
			auto in_place = even;
			in_place.push_back(77);
			idx_t count = 0;
			REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, in_place.data(), even.size(),
			                                             in_place.data(), &count, nullptr) == DUCKDB_V2_ERROR_NONE);
			REQUIRE(in_place[even.size()] == 77);
			in_place.resize(count);
			REQUIRE(in_place == expected);
		}
		// every row of the selection passes, in place
		auto kept = expected;
		idx_t count = 0;
		REQUIRE(duckdb_v2_expression_executor_select(executor, input.chunk, kept.data(), kept.size(), kept.data(),
		                                             &count, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(count == expected.size());
		REQUIRE(kept == expected);
		duckdb_v2_expression_executor_destroy(&executor);
	}
}

TEST_CASE("V2 expression executor: a volatile predicate on a dictionary input", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	constexpr idx_t ROWS = 2048;
	InputChunk input(fx.factory, inputs, {}, {});
	REQUIRE(duckdb_v2_vector_set_size(input.a, ROWS, nullptr) == DUCKDB_V2_ERROR_NONE);
	SetDictionary(fx.factory, input.b, inputs.types[1], {"x"}, std::vector<duckdb_v2_sel_t>(ROWS, 0));
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(Create(fx.factory, inputs, "b = 'x' AND random() < 0.5", &executor) == DUCKDB_V2_ERROR_NONE);
	// evaluated per row rather than once for the one dictionary value
	auto selected = Select(executor, input, {}, ROWS);
	REQUIRE(!selected.empty());
	REQUIRE(selected.size() < ROWS);
	duckdb_v2_expression_executor_destroy(&executor);
}

TEST_CASE("V2 expression executor: selecting on large dictionaries", "[capi_v2][expression_executor]") {
	EnvFixture fx;
	Inputs inputs(fx.factory);
	constexpr idx_t ROWS = 2048;
	for (idx_t size : {idx_t(3000), idx_t(20000)}) {
		INFO(size);
		std::vector<std::string> texts;
		for (idx_t i = 0; i < size; i++) {
			texts.push_back("v" + std::to_string(i));
		}
		std::vector<const char *> values;
		std::vector<bool> keeps;
		for (auto &text : texts) {
			values.push_back(text.c_str());
			keeps.push_back(text.size() == 3);
		}
		std::vector<duckdb_v2_sel_t> indices;
		for (idx_t row = 0; row < ROWS; row++) {
			indices.push_back(static_cast<duckdb_v2_sel_t>((row * 7) % size));
		}
		InputChunk input(fx.factory, inputs, {}, {});
		REQUIRE(duckdb_v2_vector_set_size(input.a, ROWS, nullptr) == DUCKDB_V2_ERROR_NONE);
		SetDictionary(fx.factory, input.b, inputs.types[1], values, indices);
		duckdb_v2_expression_executor_handle executor = nullptr;
		REQUIRE(Create(fx.factory, inputs, "length(b) = 3", &executor) == DUCKDB_V2_ERROR_NONE);
		// a few rows of a large dictionary first, then all of them
		Sel few;
		for (idx_t row = 0; row < ROWS; row += 3) {
			few.push_back(static_cast<duckdb_v2_sel_t>(row));
		}
		REQUIRE(few.size() <= ROWS / 2);
		REQUIRE(Select(executor, input, few, few.size()) == Expected(indices, keeps, few));
		REQUIRE(Select(executor, input, {}, ROWS) == Expected(indices, keeps, AllRows(ROWS)));
		REQUIRE(Select(executor, input, few, few.size()) == Expected(indices, keeps, few));
		duckdb_v2_expression_executor_destroy(&executor);
	}
}

namespace {

// ---------------------------------------------------------------------------
// expr_exec_probe(): columns a INTEGER, b VARCHAR and no rows. Its filter pushdown callback creates an executor from
// every predicate it is offered, which the test evaluates after the query, when the predicates are gone.
// ---------------------------------------------------------------------------

struct FromFilterProbe {
	std::vector<duckdb_v2_expression_executor_handle> executors;
	//! The column of the function each input of the executors holds
	std::vector<idx_t> columns;
	idx_t too_few_inputs_rejected = 0;
	idx_t wrong_types_rejected = 0;
	std::string failure;

	void Reset() {
		for (auto &executor : executors) {
			duckdb_v2_expression_executor_destroy(&executor);
		}
		executors.clear();
		columns.clear();
		too_few_inputs_rejected = 0;
		wrong_types_rejected = 0;
	}
};

FromFilterProbe from_filter_probe;

void FromFilterBindCb(duckdb_v2_function_bind_info_handle, duckdb_v2_table_function_bind_info_handle result,
                      duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	Inputs inputs(factory);
	for (idx_t i = 0; i < inputs.types.size(); i++) {
		if (duckdb_v2_table_function_bind_add_result_column(result, inputs.names[i], inputs.lengths[i], inputs.types[i],
		                                                    err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

void FromFilterExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_vector_handle vector = nullptr;
	if (duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) == DUCKDB_V2_ERROR_NONE &&
	    duckdb_v2_data_chunk_get_vector(chunk, 0, &vector, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vector_set_size(vector, 0, err);
	}
}

void FromFilterPushdownCb(duckdb_v2_table_function_filter_pushdown_info_handle info, duckdb_v2_context_handle context,
                          duckdb_v2_error_info_handle *err) {
	// the predicates may be offered more than once per query: keep the last round
	auto &probe = from_filter_probe;
	probe.Reset();
	duckdb_v2_factory_handle factory = nullptr;
	idx_t column_count = 0;
	idx_t filter_count = 0;
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_table_function_filter_pushdown_get_column_count(info, &column_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_table_function_filter_pushdown_get_filter_count(info, &filter_count, err) != DUCKDB_V2_ERROR_NONE) {
		probe.failure = "counts";
		return;
	}
	Inputs function_columns(factory);
	std::vector<duckdb_v2_logical_type_handle> types;
	std::vector<duckdb_v2_logical_type_handle> swapped;
	for (idx_t i = 0; i < column_count; i++) {
		idx_t column = 0;
		if (duckdb_v2_table_function_filter_pushdown_get_column_index(info, i, &column, err) != DUCKDB_V2_ERROR_NONE ||
		    column >= function_columns.types.size()) {
			probe.failure = "column index";
			return;
		}
		probe.columns.push_back(column);
		types.push_back(function_columns.types[column]);
		swapped.push_back(function_columns.types[1 - column]);
	}
	for (idx_t i = 0; i < filter_count; i++) {
		duckdb_v2_expression_handle filter = nullptr;
		if (duckdb_v2_table_function_filter_pushdown_get_filter(info, i, &filter, err) != DUCKDB_V2_ERROR_NONE) {
			probe.failure = "get_filter";
			return;
		}
		duckdb_v2_expression_executor_handle executor = nullptr;
		if (duckdb_v2_expression_executor_create_from_expression(factory, filter, nullptr, 0, &executor, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID &&
		    !executor) {
			probe.too_few_inputs_rejected++;
		}
		duckdb_v2_error_info_handle create_err = nullptr;
		if (duckdb_v2_expression_executor_create_from_expression(factory, filter, swapped.data(), swapped.size(),
		                                                         &executor,
		                                                         &create_err) == DUCKDB_V2_ERROR_INPUT_INVALID) {
			const char *text = nullptr;
			idx_t length = 0;
			duckdb_v2_error_info_get_text(create_err, &text, &length);
			if (std::string(text, length).find("as INTEGER, but the input is VARCHAR") != std::string::npos ||
			    std::string(text, length).find("as VARCHAR, but the input is INTEGER") != std::string::npos) {
				probe.wrong_types_rejected++;
			}
		}
		duckdb_v2_error_info_destroy(&create_err);
		if (duckdb_v2_expression_executor_create_from_expression(factory, filter, types.data(), types.size(), &executor,
		                                                         err) != DUCKDB_V2_ERROR_NONE) {
			probe.failure = "create_from_expression";
			return;
		}
		probe.executors.push_back(executor);
	}
}

void RegisterFromFilterProbe(duckdb_v2_connection_handle conn) {
	duckdb_v2_table_function_handle function = nullptr;
	REQUIRE(TestCreateTable(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "expr_exec_probe";
	REQUIRE(duckdb_v2_table_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(function, FromFilterBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(TestSourceOf(function), FromFilterExecCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_filter_pushdown_callback(function, FromFilterPushdownCb, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(TestRegisterTable(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	TestDestroyTable(&function);
}

//! The rows of (a, b) every executor of the probe selects, evaluated one after the other on the columns laid out as
//! the inputs of the executors
//! Selects with the probe's executors; with `dictionary`, column b is a dictionary vector of its rows in reverse
Sel SelectWithProbe(duckdb_v2_factory_handle factory, const std::vector<const char *> &a_rows,
                    const std::vector<const char *> &b_rows, bool dictionary = false) {
	auto &probe = from_filter_probe;
	Inputs function_columns(factory);
	std::vector<duckdb_v2_logical_type_handle> types;
	for (auto column : probe.columns) {
		types.push_back(function_columns.types[column]);
	}
	duckdb_v2_data_chunk_handle chunk = nullptr;
	REQUIRE(duckdb_v2_data_chunk_create(factory, types.data(), types.size(), &chunk, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (idx_t i = 0; i < probe.columns.size(); i++) {
		duckdb_v2_vector_handle vector = nullptr;
		REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, i, &vector, nullptr) == DUCKDB_V2_ERROR_NONE);
		if (dictionary && probe.columns[i] == 1) {
			std::vector<const char *> values(b_rows.rbegin(), b_rows.rend());
			std::vector<duckdb_v2_sel_t> indices;
			for (idx_t row = 0; row < b_rows.size(); row++) {
				indices.push_back(static_cast<duckdb_v2_sel_t>(b_rows.size() - 1 - row));
			}
			SetDictionary(factory, vector, types[i], values, indices);
			continue;
		}
		InputChunk::Fill(factory, vector, types[i], probe.columns[i] == 0 ? a_rows : b_rows);
	}
	Sel selected;
	for (idx_t i = 0; i < a_rows.size(); i++) {
		selected.push_back(static_cast<duckdb_v2_sel_t>(i));
	}
	auto count = static_cast<idx_t>(selected.size());
	for (auto executor : probe.executors) {
		REQUIRE(duckdb_v2_expression_executor_select(executor, chunk, selected.data(), count, selected.data(), &count,
		                                             nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	selected.resize(count);
	duckdb_v2_data_chunk_destroy(&chunk);
	return selected;
}

} // namespace

TEST_CASE("V2 expression executor: created from the predicates offered to a table function",
          "[capi_v2][expression_executor]") {
	EnvFixture fx;
	RegisterFromFilterProbe(fx.conn);
	const std::vector<const char *> a_rows {"5", "2", nullptr, "3", "1", "0", "7"};
	const std::vector<const char *> b_rows {"x", "y", "z", nullptr, "w", "q", "yy"};
	struct Case {
		const char *where;
		Sel expected;
	};
	const Case cases[] = {
	    {"a > 1", {0, 1, 3, 6}},        {"b <> 'y'", {0, 2, 4, 5, 6}},    {"a > 1 AND b <> 'y'", {0, 6}},
	    {"b > 'w' AND a < 6", {0, 1}},  {"a IN (0, 2, 7)", {1, 5, 6}},    {"lower(b) = 'yy'", {6}},
	    {"a = 1 OR b IS NULL", {3, 4}}, {"a BETWEEN 1 AND 3", {1, 3, 4}}, {"a IS NULL", {2}},
	};
	for (auto &test_case : cases) {
		INFO(test_case.where);
		from_filter_probe.failure.clear();
		ExecSQL(fx.conn, std::string("SELECT count(*) FROM expr_exec_probe() WHERE ") + test_case.where);
		REQUIRE(from_filter_probe.failure.empty());
		REQUIRE(!from_filter_probe.executors.empty());
		// a predicate reads at least one input, so no inputs, or inputs of the other types, are refused
		REQUIRE(from_filter_probe.too_few_inputs_rejected == from_filter_probe.executors.size());
		REQUIRE(from_filter_probe.wrong_types_rejected == from_filter_probe.executors.size());
		// the executors outlive the predicates they were created from
		REQUIRE(SelectWithProbe(fx.factory, a_rows, b_rows) == test_case.expected);
		// and select on a dictionary input, which a predicate on one column evaluates on the dictionary
		REQUIRE(SelectWithProbe(fx.factory, a_rows, b_rows, true) == test_case.expected);
		REQUIRE(SelectWithProbe(fx.factory, a_rows, b_rows, true) == test_case.expected);
		from_filter_probe.Reset();
	}

	// null arguments
	duckdb_v2_expression_executor_handle executor = nullptr;
	REQUIRE(duckdb_v2_expression_executor_create_from_expression(fx.factory, nullptr, nullptr, 0, &executor, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(executor == nullptr);
}

} // namespace test_capi_v2
