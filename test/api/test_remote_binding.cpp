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
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		return !StringUtil::Contains(StringUtil::Lower(expression.ToString()), "map");
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		binding_pushed_nodes.push_back(node->ToString());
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
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl2 AS SELECT range AS i FROM range(5)"));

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
	    // constructs the binder does not handle yet fall back to the optimizer
	    "WITH c AS (SELECT * FROM s.tbl) SELECT * FROM c",
	    "SELECT * FROM s.tbl UNION ALL SELECT * FROM s.tbl2",
	    "SELECT i, row_number() OVER (ORDER BY i) FROM s.tbl",
	    "SELECT * FROM s.tbl, range(3)",
	    // errors
	    "SELECT * FROM s.does_not_exist",
	    "SELECT nope FROM s.tbl",
	};
	vector<string> unqualified_queries = {
	    "SELECT * FROM tbl",
	    "SELECT * FROM tbl a JOIN tbl2 b USING (i)",
	    "SELECT * FROM tbl, local_tbl",
	};

	auto compare = [&](const string &sql) {
		INFO(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = false"));
		auto expected = RunQuery(con, sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_remote_binding = true"));
		auto actual = RunQuery(con, sql);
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
