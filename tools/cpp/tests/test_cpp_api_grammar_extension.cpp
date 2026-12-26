#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: GrammarExtension. A statement rule rewrites its match
// into SQL, matches are searched by rule name, and callbacks report failures
// by throwing.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::vector<int64_t> CollectGrammarBigints(QueryResult result) {
	std::vector<int64_t> out;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			REQUIRE(view.IsValid(i));
			out.push_back(view.Data<int64_t>()[view.SelAt(i)]);
		}
	}
	return out;
}

// What the callbacks saw, latched for the test to assert on afterwards.
struct GrammarObserved {
	std::string root_name;
	std::vector<std::string> terms;
	std::string first_term;
	bool has_missing = true;
	std::string offset;
	std::string shift_first_child;
};
GrammarObserved grammar_observed;

// CPPLIST <expr>, ... [SHIFT <expr>] stands for SELECT unnest([<expr> + <shift>, ...]).
void ListStatement(GrammarExtension::StatementInput &input) {
	auto match = input.GetMatch();
	grammar_observed.root_name = std::string(match.GetRuleName());
	grammar_observed.terms.clear();
	for (auto &term : match.FindAll("CppTerm")) {
		grammar_observed.terms.emplace_back(term.GetText());
	}
	grammar_observed.first_term = std::string(match.Find("CppTerm")->GetText());
	grammar_observed.has_missing = match.Find("NoSuchRule").has_value();
	auto shift = match.Find("CppShift");
	auto offset = shift && shift->GetChildCount() > 0 ? std::string(shift->Find("CppTerm")->GetText()) : "0";
	grammar_observed.offset = offset;
	if (shift && shift->GetChildCount() > 0) {
		grammar_observed.shift_first_child = std::string(shift->GetChild(0).GetText());
	}

	// The SHIFT term is found too: the list terms are the ones before it.
	auto list_count = grammar_observed.terms.size() - (shift ? 1 : 0);
	std::string sql = "SELECT unnest([";
	for (size_t i = 0; i < list_count; i++) {
		sql += (i > 0 ? ", (" : "(") + grammar_observed.terms[i] + ")::BIGINT";
	}
	sql += "]) + (" + offset + ")::BIGINT";
	input.SetSql(sql);
}

void ThrowingStatement(GrammarExtension::StatementInput &) {
	throw InvalidInputException("the grammar extension refused");
}

void UserDataStatement(GrammarExtension::StatementInput &input) {
	input.SetSql("SELECT " + input.GetUserData<std::string>());
}

} // namespace

TEST_CASE("Stable C++API: grammar extension rewrites a statement", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	auto grammar = GrammarExtension::Create(conn.GetFactory());
	grammar.SetName("cpp_list")
	    .SetDescription("CPPLIST statements")
	    .AddRule("CppTerm <- Expression")
	    .AddRule("CppShift <- 'SHIFT' CppTerm")
	    .AddStatement("CppListStatement <- 'CPPLIST' List(CppTerm) CppShift?", ListStatement);
	db.Register(grammar);

	REQUIRE_THROWS(conn.Execute("CPPLIST 1").Drain());
	conn.Execute("SET active_grammar_extensions = ['cpp_list']").Drain();

	grammar_observed = GrammarObserved();
	REQUIRE(CollectGrammarBigints(conn.Execute("CPPLIST 1, 2 * 3")) == std::vector<int64_t> {1, 6});
	REQUIRE(grammar_observed.root_name == "CppListStatement");
	REQUIRE(grammar_observed.terms == std::vector<std::string> {"1", "2 * 3"});
	REQUIRE(grammar_observed.first_term == "1");
	REQUIRE(!grammar_observed.has_missing);
	REQUIRE(grammar_observed.offset == "0");

	// FindAll finds the term of the optional SHIFT clause as well.
	grammar_observed = GrammarObserved();
	REQUIRE(CollectGrammarBigints(conn.Execute("CPPLIST 1, 2 SHIFT 10")) == std::vector<int64_t> {11, 12});
	REQUIRE(grammar_observed.terms == std::vector<std::string> {"1", "2", "10"});
	REQUIRE(grammar_observed.offset == "10");
	// The optional around CppShift carries its name: Find hands out the rule, whose first child is its keyword
	REQUIRE(grammar_observed.shift_first_child == "SHIFT");
}

TEST_CASE("Stable C++API: grammar extension statements parse under EXPLAIN", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	auto grammar = GrammarExtension::Create(conn.GetFactory());
	grammar.SetName("cpp_list")
	    .AddRule("CppTerm <- Expression")
	    .AddRule("CppShift <- 'SHIFT' CppTerm")
	    .AddStatement("CppListStatement <- 'CPPLIST' List(CppTerm) CppShift?", ListStatement);
	db.Register(grammar);
	conn.Execute("SET active_grammar_extensions = ['cpp_list']").Drain();

	// EXPLAIN plans the SQL the statement stands for, and EXPLAIN ANALYZE runs it
	grammar_observed = GrammarObserved();
	conn.Execute("EXPLAIN CPPLIST 1, 2").Drain();
	REQUIRE(grammar_observed.terms == std::vector<std::string> {"1", "2"});
	conn.Execute("EXPLAIN ANALYZE CPPLIST 3 SHIFT 1").Drain();
	REQUIRE(grammar_observed.offset == "1");
	// Inactive again, the statement does not parse under EXPLAIN either
	conn.Execute("SET active_grammar_extensions = []").Drain();
	REQUIRE_THROWS(conn.Execute("EXPLAIN CPPLIST 1").Drain());
}

TEST_CASE("Stable C++API: grammar extension callbacks throw and carry user data", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	auto grammar = GrammarExtension::Create(conn.GetFactory());
	grammar.SetName("cpp_misc")
	    .AddStatement("CppThrow <- 'CPPTHROW'", ThrowingStatement)
	    .AddStatement("CppData <- 'CPPDATA'", UserDataStatement)
	    .SetUserData<std::string>("40 + 2");
	db.Register(grammar);
	conn.Execute("SET active_grammar_extensions = ['cpp_misc']").Drain();

	REQUIRE_THROWS_WITH(conn.Execute("CPPTHROW").Drain(), Catch::Contains("the grammar extension refused"));
	auto result = conn.Execute("CPPDATA");
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	REQUIRE(chunk.GetVector(0).GetView().Data<int32_t>()[0] == 42);

	// Registration refusals.
	auto unnamed = GrammarExtension::Create(conn.GetFactory());
	unnamed.AddStatement("CppUnnamed <- 'CPPUNNAMED'", ThrowingStatement);
	REQUIRE_THROWS(db.Register(unnamed));
	auto bad = GrammarExtension::Create(conn.GetFactory());
	REQUIRE_THROWS(bad.AddRule("no arrow here"));
	REQUIRE_THROWS(bad.AddStatement("CppNoCallback <- 'X'", nullptr));
}
