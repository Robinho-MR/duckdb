#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! The query nodes pushed into the remote catalog
vector<string> binding_pushed_nodes;

//! A local catalog that accepts query node pushdown, rejects MAP values, and answers every pushed node with
//! a single "pushed" row
class BindingTestCatalog : public DuckCatalog {
public:
	explicit BindingTestCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;
	using DuckCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE ||
		       capability == RemoteCapability::EXECUTE_STATEMENT;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		return !StringUtil::Contains(StringUtil::Lower(expression.ToString()), "map");
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) override {
		binding_pushed_nodes.push_back("STATEMENT: " + statement->ToString());
		return PushedResult();
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		binding_pushed_nodes.push_back(node->ToString());
		return PushedResult();
	}

	static unique_ptr<TableRef> PushedResult() {
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::String("pushed"));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

struct BindingTestStorageExtension : StorageExtension {
	BindingTestStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, BindingTestCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

struct QueryOutcome {
	string result;
	vector<string> pushed;
};

QueryOutcome RunQuery(Connection &con, const string &sql) {
	binding_pushed_nodes.clear();
	auto result = con.Query(sql);
	QueryOutcome outcome;
	outcome.result = result->HasError() ? "ERROR: " + result->GetError() : result->ToString();
	outcome.pushed = binding_pushed_nodes;
	return outcome;
}

} // namespace

TEST_CASE("Remote binding pushes down exactly what the RemotePushdownOptimizer pushes down", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_binding", make_shared_ptr<BindingTestStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_tbl AS SELECT range AS i FROM range(3)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_binding)"));
	// the setup statements must run on the attached database instead of being pushed down
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl2 AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW local_view AS SELECT * FROM local_tbl"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW s.remote_view AS SELECT * FROM s.tbl"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO m(x) AS x + 1"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO m2(x) AS (SELECT max(i) FROM s.tbl2) + x"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO mt(n) AS TABLE SELECT range AS x FROM range(n)"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));

	vector<string> queries = {
	    // fully remote statements
	    "SELECT * FROM s.tbl",
	    "SELECT i + 1 FROM s.tbl WHERE i > 1 ORDER BY i LIMIT 2",
	    "SELECT a.i FROM s.tbl a JOIN s.tbl2 b ON a.i = b.i",
	    "SELECT a.i FROM s.tbl a, s.tbl2 b WHERE a.i = b.i",
	    "SELECT * FROM (SELECT i FROM s.tbl) t WHERE i > 1",
	    "SELECT i, count(*) FROM s.tbl GROUP BY i HAVING count(*) > 0",
	    "SELECT DISTINCT i FROM s.tbl",
	    "SELECT * FROM s.tbl WHERE i = 1 + 1",
	    "SELECT i, 1 + 1, now() IS NOT NULL FROM s.tbl",
	    "SELECT 1, (SELECT 2) FROM s.tbl",
	    // remote mixed with local tables
	    "SELECT * FROM s.tbl, local_tbl",
	    "SELECT * FROM s.tbl a JOIN local_tbl b ON a.i = b.i",
	    "SELECT * FROM (SELECT i FROM s.tbl) t, local_tbl",
	    // vetoed by the remote catalog
	    "SELECT MAP {1: 2} FROM s.tbl",
	    "SELECT * FROM s.tbl WHERE i IN (SELECT i FROM s.tbl2)",
	    // no remote references
	    "SELECT 1",
	    "SELECT * FROM local_tbl WHERE i > 0",
	    // constructs the binder delegates to the optimizer
	    "WITH c AS (SELECT * FROM s.tbl) SELECT * FROM c",
	    "WITH c AS (SELECT * FROM s.tbl) SELECT * FROM c, local_tbl",
	    "WITH c AS (SELECT * FROM local_tbl) SELECT * FROM c, s.tbl",
	    "WITH c AS MATERIALIZED (SELECT * FROM s.tbl) SELECT * FROM c a JOIN c b USING (i)",
	    "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 3) SELECT * FROM r, s.tbl",
	    "SELECT * FROM s.tbl UNION ALL SELECT * FROM s.tbl2",
	    "SELECT * FROM s.tbl UNION ALL SELECT * FROM local_tbl",
	    "SELECT * FROM local_tbl UNION SELECT * FROM s.tbl ORDER BY 1",
	    "SELECT i + 1 FROM s.tbl UNION ALL SELECT i FROM local_tbl ORDER BY 1",
	    "SELECT * FROM (SELECT * FROM s.tbl UNION ALL SELECT * FROM s.tbl2) t",
	    "SELECT * FROM (SELECT * FROM s.tbl EXCEPT SELECT * FROM s.tbl2) t, local_tbl",
	    "SELECT i, row_number() OVER (ORDER BY i) FROM s.tbl",
	    "SELECT i, sum(i) OVER (PARTITION BY i % 2 ORDER BY i) FROM s.tbl QUALIFY i > 1",
	    "SELECT * FROM s.tbl, range(3)",
	    "SELECT * FROM s.tbl a, LATERAL (SELECT a.i + 1) t(x)",
	    "SELECT * FROM (VALUES (1), (2)) t(x), s.tbl",
	    "SELECT * FROM s.tbl WHERE i IN (SELECT i FROM local_tbl)",
	    "SELECT * FROM local_tbl WHERE i IN (SELECT i FROM s.tbl)",
	    "SELECT * FROM s.tbl a WHERE EXISTS (SELECT 1 FROM s.tbl2 b WHERE b.i = a.i)",
	    "SELECT * FROM s.tbl a WHERE EXISTS (SELECT 1 FROM local_tbl b WHERE b.i = a.i)",
	    "SELECT * FROM local_tbl a WHERE EXISTS (SELECT 1 FROM s.tbl b WHERE b.i = a.i)",
	    "SELECT (SELECT max(i) FROM s.tbl2 b WHERE b.i <= a.i) FROM s.tbl a",
	    "SELECT (SELECT max(i) FROM s.tbl2 b WHERE b.i <= a.i) FROM local_tbl a",
	    "SELECT * FROM s.tbl TABLESAMPLE (50 PERCENT)",
	    "SELECT * FROM s.tbl a ASOF JOIN s.tbl2 b ON a.i >= b.i",
	    "SELECT * FROM s.tbl a POSITIONAL JOIN s.tbl2 b",
	    "SELECT * FROM s.tbl a LEFT JOIN s.tbl2 b ON a.i = b.i AND b.i > 1",
	    "SELECT * FROM s.tbl a SEMI JOIN s.tbl2 b ON a.i = b.i",
	    "SELECT * FROM s.tbl a NATURAL JOIN s.tbl2 b",
	    "SELECT * EXCLUDE (i) , 1 AS one FROM s.tbl",
	    "SELECT t.* FROM s.tbl AS t(j)",
	    "PIVOT s.tbl ON i USING count(*)",
	    "SELECT unnest([1, 2, 3]) FROM s.tbl",
	    "SELECT i FROM s.tbl ORDER BY i DESC NULLS LAST LIMIT 2 OFFSET 1",
	    "SELECT DISTINCT ON (i % 2) i FROM s.tbl ORDER BY i % 2, i",
	    "SELECT i, count(*) FROM s.tbl GROUP BY ALL ORDER BY ALL",
	    "SELECT i, count(*) FROM s.tbl GROUP BY GROUPING SETS ((i), ())",
	    "SELECT now() - now(), current_setting('threads') > 0, random() < 2 FROM s.tbl",
	    "SELECT list_transform([1, 2], x -> x + i) FROM s.tbl",
	    "SELECT i::VARCHAR, CAST(i AS BIGINT), TRY_CAST(i AS TINYINT) FROM s.tbl",
	    "SELECT CASE WHEN i > 1 THEN 'a' ELSE 'b' END, i BETWEEN 1 AND 2, i IS NULL, i IN (1, 2) FROM s.tbl",
	    "SELECT * FROM s.tbl WHERE i > 1 AND i < 4 OR i = 0",
	    "SELECT s.tbl.i FROM s.tbl",
	    "SELECT tbl.i FROM s.tbl",
	    "SELECT s.tbl.* FROM s.tbl",
	    "SELECT memory.main.local_tbl.i FROM memory.main.local_tbl, s.tbl",
	    "SELECT * FROM s.main.tbl",
	    "SELECT * FROM memory.main.local_tbl",
	    "SELECT * FROM local_view",
	    "SELECT * FROM s.remote_view",
	    "SELECT m(i), m2(i), mt.x FROM s.tbl, mt(3)",
	    "SELECT * FROM mt(3), s.tbl",
	    "SELECT * FROM s.tbl WHERE i > $1",
	    "SELECT * FROM s.tbl AT (VERSION => 1)",
	    "SELECT * FROM 'does_not_exist.csv', s.tbl",
	    "SELECT * FROM s.tbl a, s.tbl2 b, local_tbl c WHERE a.i = b.i AND b.i = c.i",
	    "SELECT * FROM (SELECT * FROM s.tbl) a JOIN (SELECT * FROM local_tbl) b USING (i)",
	    "SELECT * FROM (SELECT * FROM s.tbl) a JOIN (SELECT * FROM s.tbl2) b USING (i)",
	    "SELECT summary FROM (SUMMARIZE s.tbl)",
	    "SELECT * FROM s.tbl; ",
	    // errors
	    "SELECT * FROM s.does_not_exist",
	    "SELECT nope FROM s.tbl",
	};
	vector<string> unqualified_queries = {
	    "SELECT * FROM tbl",
	    "SELECT * FROM tbl a JOIN tbl2 b USING (i)",
	    "SELECT * FROM tbl, local_tbl",
	};

	auto run = [&](const string &sql, bool remote_binding) {
		// every statement runs in a transaction that is rolled back, so both runs see the same data
		REQUIRE_NO_FAIL(con.Query(string("SET debug_remote_binding = ") + (remote_binding ? "true" : "false")));
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		auto outcome = RunQuery(con, sql);
		con.Query("ROLLBACK");
		return outcome;
	};
	auto compare = [&](const string &sql) {
		INFO(sql);
		auto expected = run(sql, false);
		auto actual = run(sql, true);
		REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = false"));
		REQUIRE(actual.pushed == expected.pushed);
		REQUIRE(actual.result == expected.result);
	};
	for (auto &sql : queries) {
		compare(sql);
	}
	// sanity check: the fully remote statements are actually pushed down
	REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = true"));
	REQUIRE(RunQuery(con, "SELECT a.i FROM s.tbl a JOIN s.tbl2 b ON a.i = b.i").pushed.size() == 1);
	REQUIRE(RunQuery(con, "SELECT * FROM s.tbl, local_tbl").pushed.empty());
	for (auto &sql : {"INSERT INTO s.tbl VALUES (10)", "DELETE FROM s.tbl WHERE i > 2", "UPDATE s.tbl SET i = i + 1",
	                  "CREATE TABLE s.t3 (a INTEGER)", "DROP TABLE s.tbl2"}) {
		INFO(sql);
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE(RunQuery(con, sql).pushed.size() == 1);
		con.Query("ROLLBACK");
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = false"));

	// unqualified names resolve through the search path
	REQUIRE_NO_FAIL(con.Query("USE s"));
	for (auto &sql : unqualified_queries) {
		compare(sql);
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = true"));
	REQUIRE(RunQuery(con, "SELECT * FROM tbl").pushed.size() == 1);
	REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = false"));

	// prepared statements
	REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = true"));
	binding_pushed_nodes.clear();
	auto prepared = con.Prepare("SELECT * FROM s.tbl WHERE i > ?");
	REQUIRE(!prepared->HasError());
	auto result = prepared->Execute(1);
	REQUIRE_NO_FAIL(*result);
}
