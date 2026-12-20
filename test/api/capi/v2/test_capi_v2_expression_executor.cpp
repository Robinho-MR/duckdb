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

} // namespace test_capi_v2
