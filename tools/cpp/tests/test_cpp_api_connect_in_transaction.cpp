#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: Context::ConnectInTransaction, running SQL from a
// bind callback in the transaction of the statement being bound.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::vector<int64_t> CollectBigints(QueryResult result) {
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

// sql_in_bind(sql): runs `sql` (which produces BIGINTs) in the bind callback and returns the first value.
struct SQLInBindData {
	int64_t value = 0;
};
struct SQLInBindGlobal {
	bool done = false;
};

void SQLInBindBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto sql = std::string(input.GetConstantArgument(0).Get<varchar_t>().view());
	auto conn = context.ConnectInTransaction();
	auto values = CollectBigints(conn.Execute(sql));
	input.AddResultColumn("value", context.GetFactory().ParseType("BIGINT"));
	input.SetBindData<SQLInBindData>(SQLInBindData {values.empty() ? -1 : values[0]});
}

void SQLInBindInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<SQLInBindGlobal>(SQLInBindGlobal {});
}

void SQLInBindExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<SQLInBindGlobal>();
	auto chunk = input.GetOutputChunk();
	auto vec = chunk.GetVector(0);
	if (global.done) {
		vec.SetSize(0);
		return;
	}
	global.done = true;
	vec.GetDataMutable<int64_t>()[0] = input.GetBindData<SQLInBindData>().value;
	vec.SetSize(1);
}

// tx_in_bind(sql): runs a transaction statement in the bind callback, returns the error code it failed with.
void TxInBindBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto sql = std::string(input.GetConstantArgument(0).Get<varchar_t>().view());
	auto conn = context.ConnectInTransaction();
	int64_t code = 0;
	try {
		conn.Execute(sql).Drain();
	} catch (Exception &ex) {
		code = ex.GetCode();
	}
	input.AddResultColumn("value", context.GetFactory().ParseType("BIGINT"));
	input.SetBindData<SQLInBindData>(SQLInBindData {code});
}

void Register(Connection &conn, const std::string &name, TableFunction::BindCallback bind) {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("sql", factory.ParseType("VARCHAR"));
	function.SetBindCallback(bind).SetInitGlobalCallback(SQLInBindInitGlobal).SetExecCallback(SQLInBindExec);
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: a connection in the transaction of a bind callback", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto other = db.Connect();
	Register(conn, "sql_in_bind", SQLInBindBind);
	Register(conn, "tx_in_bind", TxInBindBind);
	conn.Execute("CREATE TABLE tbl AS SELECT 1::BIGINT AS i UNION ALL SELECT 2").Drain();

	SECTION("auto-commit") {
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tbl')")) ==
		        std::vector<int64_t> {3});
		// a write of the bind callback commits with the statement
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM sql_in_bind('INSERT INTO tbl VALUES (3)')")) ==
		        std::vector<int64_t> {1});
		REQUIRE(CollectBigints(other.Execute("SELECT SUM(i) FROM tbl")) == std::vector<int64_t> {6});
		// a failing query fails the statement being bound
		REQUIRE_THROWS_AS(conn.Execute("SELECT * FROM sql_in_bind('SELECT * FROM nonexistent')").Drain(), Exception);
		REQUIRE(CollectBigints(conn.Execute("SELECT 42::BIGINT")) == std::vector<int64_t> {42});
	}
	SECTION("explicit transaction: uncommitted changes and temporary tables are visible") {
		conn.Execute("BEGIN TRANSACTION").Drain();
		conn.Execute("INSERT INTO tbl VALUES (10)").Drain();
		conn.Execute("CREATE TEMPORARY TABLE tmp AS SELECT 5::BIGINT AS i").Drain();
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tbl')")) ==
		        std::vector<int64_t> {13});
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tmp')")) ==
		        std::vector<int64_t> {5});
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM sql_in_bind('INSERT INTO tbl VALUES (20)')")) ==
		        std::vector<int64_t> {1});
		REQUIRE(CollectBigints(conn.Execute("SELECT SUM(i) FROM tbl")) == std::vector<int64_t> {33});
		REQUIRE(CollectBigints(other.Execute("SELECT SUM(i) FROM tbl")) == std::vector<int64_t> {3});
		conn.Execute("ROLLBACK").Drain();
		REQUIRE(CollectBigints(conn.Execute("SELECT SUM(i) FROM tbl")) == std::vector<int64_t> {3});
	}
}

TEST_CASE("Stable C++API: transaction statements in a connection in the transaction of a callback", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	Register(conn, "tx_in_bind", TxInBindBind);
	for (auto &statement : {"COMMIT", "ROLLBACK", "BEGIN TRANSACTION"}) {
		// the refused statement fails, which invalidates the transaction of the statement being bound
		REQUIRE_THROWS_MATCHES(conn.Execute(std::string("SELECT * FROM tx_in_bind('") + statement + "')").Drain(),
		                       Exception, HasErrorCode(DUCKDB_V2_ERROR_DATABASE_TRANSACTION));
	}
}

namespace {

// copy_in_finalize((table)): collects the BIGINT rows of its input, and its finalize writes them to a file with a COPY
// over a bound collection, run in the transaction of the statement. Returns the row count the COPY reports.
std::string copy_in_finalize_sql;

struct CopyInFinalizeLocal {
	explicit CopyInFinalizeLocal(Factory &factory) : rows(factory, BigintTypes(factory)) {
	}
	static std::vector<LogicalType> BigintTypes(Factory &factory) {
		std::vector<LogicalType> types;
		types.push_back(factory.ParseType("BIGINT"));
		return types;
	}
	ColumnDataCollection rows;
};

void CopyInFinalizeBind(TableFunction::BindInput &input) {
	input.AddResultColumn("written", input.GetContext().GetFactory().ParseType("BIGINT"));
}

void CopyInFinalizeInitGlobal(Operator::InitGlobalInput &input) {
	input.SetMaxThreads(1);
}

void CopyInFinalizeInitLocal(Operator::InitLocalInput &input) {
	input.SetLocalState<CopyInFinalizeLocal>(input.GetContext().GetFactory());
}

void CopyInFinalizeExec(Operator::ExecInput &input) {
	input.GetLocalState<CopyInFinalizeLocal>().rows.Append(input.GetInputChunk());
}

void CopyInFinalizeFinalize(Operator::FinalizeInput &input) {
	auto &local = input.GetLocalState<CopyInFinalizeLocal>();
	auto &context = input.GetContext();
	auto conn = context.ConnectInTransaction();
	auto statements = conn.ParseSQL(copy_in_finalize_sql);
	auto copy = statements.Next();
	copy.AddCollection("__rows", local.rows, {"v"});
	// the values, also those of the options, are parameters, so they do not appear in the text of the query
	std::vector<Value> parameters;
	parameters.push_back(Value::Create(context.GetFactory(), varchar_t("secret")));
	parameters.push_back(Value::Create(context.GetFactory(), varchar_t("|")));
	auto rows = CollectBigints(conn.Execute(copy, parameters));
	REQUIRE(rows.size() == 1);
	auto out = input.GetOutputChunk();
	auto written = out.GetVector(0);
	written.GetDataMutable<int64_t>()[0] = rows[0];
	written.SetSize(1);
}

} // namespace

TEST_CASE("Stable C++API: a COPY over a bound collection in the transaction of a finalize callback", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto op = Operator::Create(factory);
	op.SetInitGlobalCallback(CopyInFinalizeInitGlobal)
	    .SetInitLocalCallback(CopyInFinalizeInitLocal)
	    .SetExecCallback(CopyInFinalizeExec)
	    .SetFinalizeCallback(CopyInFinalizeFinalize);
	auto function = TableFunction::Create(factory);
	function.SetName("copy_in_finalize");
	function.SetBindCallback(CopyInFinalizeBind);
	function.SetOperator(op, TableFunction::OperatorInput::TABLE);
	conn.Register(function);

	const auto path = duckdb::TestCreatePath("cpp_copy_in_finalize.csv");
	copy_in_finalize_sql =
	    "COPY (SELECT v, $1 AS tag FROM __rows ORDER BY v) TO '" + path + "' (FORMAT csv, HEADER, DELIMITER $2)";
	REQUIRE(CollectBigints(conn.Execute("SELECT * FROM copy_in_finalize((SELECT i::BIGINT FROM range(3000) t(i)))")) ==
	        std::vector<int64_t> {3000});
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*)::BIGINT FROM read_csv('" + path +
	                                    "', delim = '|') WHERE tag = 'secret'")) == std::vector<int64_t> {3000});
	REQUIRE(CollectBigints(conn.Execute("SELECT sum(v)::BIGINT FROM read_csv('" + path + "', delim = '|')")) ==
	        std::vector<int64_t> {2999 * 3000 / 2});

	// in an explicit transaction, the COPY sees the uncommitted rows the statement reads
	conn.Execute("CREATE TABLE src AS SELECT 1::BIGINT AS i").Drain();
	conn.Execute("BEGIN TRANSACTION").Drain();
	conn.Execute("INSERT INTO src VALUES (2), (3)").Drain();
	REQUIRE(CollectBigints(conn.Execute("SELECT * FROM copy_in_finalize((SELECT i FROM src))")) ==
	        std::vector<int64_t> {3});
	conn.Execute("ROLLBACK").Drain();
	REQUIRE(CollectBigints(conn.Execute("SELECT sum(v)::BIGINT FROM read_csv('" + path + "', delim = '|')")) ==
	        std::vector<int64_t> {6});
}

TEST_CASE("Stable C++API: a connection in an aborted transaction", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	Register(conn, "sql_in_bind", SQLInBindBind);
	conn.Execute("CREATE TABLE pk(i BIGINT PRIMARY KEY)").Drain();
	conn.Execute("INSERT INTO pk VALUES (1)").Drain();
	conn.Execute("BEGIN TRANSACTION").Drain();
	// a constraint violation aborts the transaction
	REQUIRE_THROWS(conn.Execute("INSERT INTO pk VALUES (1)").Drain());
	// the bind callback connects before the statement checks its transaction: it reports the same error
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM sql_in_bind('SELECT 1::BIGINT')").Drain(),
	                    Catch::Contains("Current transaction is aborted (please ROLLBACK)"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT 1").Drain(),
	                    Catch::Contains("Current transaction is aborted (please ROLLBACK)"));
	conn.Execute("ROLLBACK").Drain();
	REQUIRE(CollectBigints(conn.Execute("SELECT * FROM sql_in_bind('SELECT count(*) FROM pk')")) ==
	        std::vector<int64_t> {1});
}
