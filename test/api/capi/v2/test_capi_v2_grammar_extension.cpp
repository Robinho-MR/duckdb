#include "test_capi_v2.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 grammar extension tests: statement rules whose callback rewrites the
// match into SQL text that DuckDB parses.
//
// Callbacks avoid Catch assertions: they latch what they observe into
// file-scope statics, which the test asserts on afterwards.
//
// All file-scope names carry a Gram prefix: this directory is a unity build.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

struct GramObserved {
	int calls = 0;
	std::string root_name;
	std::string root_text;
	std::vector<std::string> terms;
	DUCKDB_V2_ERROR out_of_range_rc = DUCKDB_V2_ERROR_NONE;
	std::string user_data;
};
GramObserved gram_observed;
int gram_destroy_calls = 0;

std::string GramName(duckdb_v2_grammar_match_handle match) {
	const char *name = nullptr;
	idx_t length = 0;
	if (duckdb_v2_grammar_match_get_rule_name(match, &name, &length, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	return std::string(name, length);
}

std::string GramText(duckdb_v2_grammar_match_handle match) {
	const char *text = nullptr;
	idx_t length = 0;
	if (duckdb_v2_grammar_match_get_text(match, &text, &length, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return "<error>";
	}
	return std::string(text, length);
}

// Collects the text of every node named GramTerm, without looking inside one.
void GramCollectTerms(duckdb_v2_grammar_match_handle match, std::vector<std::string> &terms) {
	idx_t count = 0;
	duckdb_v2_grammar_match_get_child_count(match, &count, nullptr);
	for (idx_t i = 0; i < count; i++) {
		duckdb_v2_grammar_match_handle child = nullptr;
		if (duckdb_v2_grammar_match_get_child(match, i, &child, nullptr) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		if (GramName(child) == "GramTerm") {
			terms.push_back(GramText(child));
		} else {
			GramCollectTerms(child, terms);
		}
	}
}

// GRAMLIST <expr>, <expr>, ... stands for SELECT unnest([<expr>::BIGINT, ...]).
void GramListStatement(duckdb_v2_grammar_statement_info_handle info, duckdb_v2_error_info_handle *err) {
	gram_observed.calls++;
	duckdb_v2_grammar_match_handle root = nullptr;
	if (duckdb_v2_grammar_statement_get_match(info, &root, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	gram_observed.root_name = GramName(root);
	gram_observed.root_text = GramText(root);
	idx_t count = 0;
	duckdb_v2_grammar_match_get_child_count(root, &count, nullptr);
	duckdb_v2_grammar_match_handle child = nullptr;
	gram_observed.out_of_range_rc = duckdb_v2_grammar_match_get_child(root, count, &child, nullptr);

	gram_observed.terms.clear();
	GramCollectTerms(root, gram_observed.terms);
	std::string sql = "SELECT unnest([";
	for (size_t i = 0; i < gram_observed.terms.size(); i++) {
		sql += (i > 0 ? ", (" : "(") + gram_observed.terms[i] + ")::BIGINT";
	}
	sql += "])";
	duckdb_v2_grammar_statement_set_sql(info, sql.data(), sql.size(), err);
}

void GramFailStatement(duckdb_v2_grammar_statement_info_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	std::string_view text = "gram callback refused";
	duckdb_v2_error_info_set_text(*err, text.data(), text.size());
}

void GramNoSqlStatement(duckdb_v2_grammar_statement_info_handle, duckdb_v2_error_info_handle *) {
}

void GramTwoStatements(duckdb_v2_grammar_statement_info_handle info, duckdb_v2_error_info_handle *err) {
	std::string_view sql = "SELECT 1; SELECT 2";
	duckdb_v2_grammar_statement_set_sql(info, sql.data(), sql.size(), err);
}

void GramUserDataStatement(duckdb_v2_grammar_statement_info_handle info, duckdb_v2_error_info_handle *err) {
	void *data = nullptr;
	if (duckdb_v2_grammar_statement_get_user_data(info, &data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	gram_observed.user_data = data ? *static_cast<std::string *>(data) : "<none>";
	std::string_view sql = "SELECT 7::BIGINT";
	duckdb_v2_grammar_statement_set_sql(info, sql.data(), sql.size(), err);
}

void GramDestroyUserData(void *data) {
	gram_destroy_calls++;
	delete static_cast<std::string *>(data);
}

duckdb_v2_grammar_extension_handle GramCreate(duckdb_v2_factory_handle factory, std::string_view name) {
	duckdb_v2_grammar_extension_handle grammar = nullptr;
	REQUIRE(duckdb_v2_grammar_extension_create(factory, &grammar, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_grammar_extension_set_name(grammar, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	return grammar;
}

DUCKDB_V2_ERROR GramAddStatement(duckdb_v2_grammar_extension_handle grammar, std::string_view definition,
                                 duckdb_v2_grammar_statement_callback_fn callback) {
	return duckdb_v2_grammar_extension_add_statement(grammar, definition.data(), definition.size(), callback, nullptr);
}

DUCKDB_V2_ERROR GramAddRule(duckdb_v2_grammar_extension_handle grammar, std::string_view definition) {
	return duckdb_v2_grammar_extension_add_rule(grammar, definition.data(), definition.size(), nullptr);
}

std::vector<int64_t> GramQueryI64(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	std::vector<int64_t> out;
	while (auto chunk = StepChunk(result)) {
		idx_t size = 0;
		duckdb_v2_data_chunk_get_size(chunk, &size, nullptr);
		duckdb_v2_vector_handle vec = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
		duckdb_v2_vector_view view {};
		duckdb_v2_vector_get_view(vec, &view, nullptr);
		for (idx_t i = 0; i < size; i++) {
			out.push_back(static_cast<const int64_t *>(view.data)[SelAt(view.sel, i)]);
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return out;
}

// The text of the error a statement fails with, or empty when it succeeds.
std::string GramErrorText(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_result_handle result = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	duckdb_v2_result_destroy(&result);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		return std::string();
	}
	const char *text = nullptr;
	idx_t length = 0;
	duckdb_v2_error_info_get_text(err, &text, &length);
	std::string message(text ? text : "", text ? length : 0);
	duckdb_v2_error_info_destroy(&err);
	return message.empty() ? "<empty error>" : message;
}

} // namespace

TEST_CASE("V2 grammar extension: a statement rule rewrites its match into SQL", "[capi_v2][grammar_extension]") {
	EnvFixture fx;
	gram_observed = GramObserved();
	auto grammar = GramCreate(fx.factory, "gram_list");
	std::string_view description = "GRAMLIST statements";
	REQUIRE(duckdb_v2_grammar_extension_set_description(grammar, description.data(), description.size(), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(GramAddRule(grammar, "GramTerm <- Expression") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(GramAddStatement(grammar, "GramListStatement <- 'GRAMLIST' List(GramTerm)", GramListStatement) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_grammar_extension_destroy(&grammar) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(grammar == nullptr);

	// Inactive until named in active_grammar_extensions.
	REQUIRE(!GramErrorText(fx.conn, "GRAMLIST 1").empty());
	REQUIRE(gram_observed.calls == 0);

	ExecSQL(fx.conn, "SET active_grammar_extensions = ['gram_list']");
	REQUIRE(GramQueryI64(fx.conn, "GRAMLIST 1 + 1, 40 /* two */ + 2") == std::vector<int64_t> {2, 42});
	REQUIRE(gram_observed.calls >= 1);
	REQUIRE(gram_observed.root_name == "GramListStatement");
	// Source text exactly as written, comments included.
	REQUIRE(gram_observed.root_text == "GRAMLIST 1 + 1, 40 /* two */ + 2");
	REQUIRE(gram_observed.terms == std::vector<std::string> {"1 + 1", "40 /* two */ + 2"});
	REQUIRE(gram_observed.out_of_range_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// DuckDB's own statements are unaffected.
	REQUIRE(GramQueryI64(fx.conn, "SELECT 5::BIGINT") == std::vector<int64_t> {5});
	// A statement that only starts like the rule falls through to a syntax error.
	REQUIRE(!GramErrorText(fx.conn, "GRAMLIST").empty());
}

TEST_CASE("V2 grammar extension: callback failures fail the parse", "[capi_v2][grammar_extension]") {
	EnvFixture fx;
	auto grammar = GramCreate(fx.factory, "gram_failures");
	REQUIRE(GramAddStatement(grammar, "GramFail <- 'GRAMFAIL'", GramFailStatement) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(GramAddStatement(grammar, "GramNoSql <- 'GRAMNOSQL'", GramNoSqlStatement) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(GramAddStatement(grammar, "GramTwo <- 'GRAMTWO'", GramTwoStatements) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_grammar_extension_destroy(&grammar);
	ExecSQL(fx.conn, "SET active_grammar_extensions = ['gram_failures']");

	REQUIRE(GramErrorText(fx.conn, "GRAMFAIL").find("gram callback refused") != std::string::npos);
	REQUIRE(GramErrorText(fx.conn, "GRAMNOSQL").find("did not set the SQL text") != std::string::npos);
	REQUIRE(GramErrorText(fx.conn, "GRAMTWO").find("exactly one statement") != std::string::npos);
}

TEST_CASE("V2 grammar extension: user data flows and is destroyed with the instance", "[capi_v2][grammar_extension]") {
	gram_destroy_calls = 0;
	gram_observed = GramObserved();
	{
		EnvFixture fx;
		auto grammar = GramCreate(fx.factory, "gram_user_data");
		REQUIRE(GramAddStatement(grammar, "GramUserData <- 'GRAMDATA'", GramUserDataStatement) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_opaque user_data = {new std::string("planted"), GramDestroyUserData, nullptr};
		REQUIRE(duckdb_v2_grammar_extension_set_user_data(grammar, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_grammar_extension_destroy(&grammar);
		ExecSQL(fx.conn, "SET active_grammar_extensions = ['gram_user_data']");

		REQUIRE(GramQueryI64(fx.conn, "GRAMDATA") == std::vector<int64_t> {7});
		REQUIRE(gram_observed.user_data == "planted");
		REQUIRE(gram_destroy_calls == 0);
	}
	REQUIRE(gram_destroy_calls == 1);
}

TEST_CASE("V2 grammar extension: registration refusals", "[capi_v2][grammar_extension]") {
	EnvFixture fx;

	// A rule definition needs a name and an arrow.
	{
		duckdb_v2_grammar_extension_handle grammar = nullptr;
		REQUIRE(duckdb_v2_grammar_extension_create(fx.factory, &grammar, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(GramAddRule(grammar, "'NO' 'ARROW'") == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(GramAddRule(grammar, " <- 'NO' 'NAME'") == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(GramAddStatement(grammar, "Bad Name <- 'X'", GramNoSqlStatement) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(GramAddStatement(grammar, "GramNoCallback <- 'X'", nullptr) != DUCKDB_V2_ERROR_NONE);
		// No name.
		REQUIRE(GramAddStatement(grammar, "GramUnnamed <- 'GRAMUNNAMED'", GramNoSqlStatement) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_grammar_extension_destroy(&grammar);
	}
	// No statement rule.
	{
		auto grammar = GramCreate(fx.factory, "gram_no_statement");
		REQUIRE(GramAddRule(grammar, "GramOnlyRule <- 'X'") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_grammar_extension_destroy(&grammar);
	}
	// Registering twice from one handle, and a taken name.
	{
		auto grammar = GramCreate(fx.factory, "gram_twice");
		REQUIRE(GramAddStatement(grammar, "GramTwice <- 'GRAMTWICE'", GramNoSqlStatement) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, grammar, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_grammar_extension_destroy(&grammar);

		auto other = GramCreate(fx.factory, "GRAM_TWICE");
		REQUIRE(GramAddStatement(other, "GramTwiceOther <- 'GRAMTWICE'", GramNoSqlStatement) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_grammar_extension(fx.instance, other, nullptr) != DUCKDB_V2_ERROR_NONE);
		duckdb_v2_grammar_extension_destroy(&other);
	}
	// Null-safe destroy.
	REQUIRE(duckdb_v2_grammar_extension_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
}

} // namespace test_capi_v2
