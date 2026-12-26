#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: INSERT ... OVERWRITE into a VirtualCatalog. The plan
// and the begin callbacks read the PARTITION clause: static and dynamic
// entries, BY NAME, a prepared parameter, and names that are no column.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct OverwriteObserved {
	//! The entries the plan and the begin callbacks read, rendered, or "-" when the insert is no overwrite
	std::vector<std::string> plans;
	std::vector<std::string> begins;
	//! The rows the sink received, as "id|p|v"
	std::vector<std::string> rows;
};
OverwriteObserved overwrite_observed;

template <class INPUT>
std::string RenderOverwrite(const INPUT &input) {
	if (!input.IsOverwrite()) {
		REQUIRE(input.GetOverwriteEntries().empty());
		return "-";
	}
	std::string result = "OVERWRITE";
	for (auto &entry : input.GetOverwriteEntries()) {
		result += " " + entry.name + ":" + (entry.column ? std::to_string(*entry.column) : std::string("none"));
		if (entry.value) {
			result += "=" + entry.value->ToText() + "::" + std::string(entry.value->GetLogicalType().GetName());
		}
	}
	return result;
}

void OverwriteScanExec(TableFunction::ExecInput &) {
}

class OverwriteModification final : public VirtualTableModification {
public:
	explicit OverwriteModification(std::vector<idx_t> columns_p) : columns(std::move(columns_p)) {
	}

	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			std::map<idx_t, std::string> values;
			for (idx_t c = 0; c < columns.size(); c++) {
				values[columns[c]] = chunk.GetVector(c).GetValue(row).ToText();
			}
			overwrite_observed.rows.push_back(values[0] + "|" + values[1] + "|" + values[2]);
		}
	}

	std::vector<idx_t> columns;
};

//! `t` refuses the PARTITION names that are no column itself, `unchecked` leaves them to DuckDB
class OverwriteTable final : public VirtualTableEntry {
public:
	OverwriteTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info) : VirtualTableEntry(schema, info) {
	}

	void PlanModification(ModifyPlanInput &input) override {
		overwrite_observed.plans.push_back(RenderOverwrite(input));
		if (GetName() != "t") {
			return;
		}
		for (auto &entry : input.GetOverwriteEntries()) {
			if (!entry.column) {
				throw std::runtime_error("t has no partition column " + entry.name);
			}
		}
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override {
		overwrite_observed.begins.push_back(RenderOverwrite(input));
		std::vector<idx_t> columns;
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			columns.push_back(input.GetColumnIndex(i));
		}
		return std::make_unique<OverwriteModification>(std::move(columns));
	}
};

class OverwriteSchema final : public VirtualSchemaEntry {
public:
	OverwriteSchema(VirtualDatabase &database, Factory &factory, const VirtualScanFunction &scan)
	    : VirtualSchemaEntry(database, "main") {
		for (auto name : {"t", "unchecked"}) {
			VirtualTableInfo info(name);
			info.AddColumn("id", factory.ParseType("BIGINT"));
			info.AddColumn("p", factory.ParseType("INTEGER"));
			info.AddColumn("v", factory.ParseType("VARCHAR"));
			info.SetScanFunction(scan);
			tables[name] = std::make_unique<OverwriteTable>(*this, info);
		}
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		auto table = tables.find(std::string(input.GetName()));
		return table == tables.end() ? nullptr : table->second.get();
	}

	void ListTables(TableListInput &input) override {
		for (auto &table : tables) {
			input.Add(*table.second);
		}
	}

	std::map<std::string, std::unique_ptr<OverwriteTable>> tables;
};

class OverwriteTransaction final : public VirtualCatalogTransaction {
public:
	void Commit(Context &) override {
	}
	void Rollback(Context &) override {
	}
};

class OverwriteDatabase final : public VirtualDatabase {
public:
	explicit OverwriteDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())),
	      main(*this, input.GetContext().GetFactory(), scan) {
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetProjectionPushdown(true);
		function.SetExecCallback(OverwriteScanExec);
		return function;
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<OverwriteTransaction>();
	}

	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}

	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	OverwriteSchema main;
};

//! Runs an insert, and returns what the plan and the begin callbacks read, which must agree, and the rows
std::string RunOverwrite(Connection &conn, const std::string &sql, std::vector<std::string> &rows) {
	overwrite_observed = OverwriteObserved();
	conn.Execute(sql).Drain();
	REQUIRE(overwrite_observed.plans.size() == 1);
	REQUIRE(overwrite_observed.begins == overwrite_observed.plans);
	rows = overwrite_observed.rows;
	return overwrite_observed.plans[0];
}

} // namespace

TEST_CASE("Stable C++API: virtual catalog INSERT OVERWRITE", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<OverwriteDatabase>(conn.GetFactory(), "voverwrite");
	catalog.SetInsertOverwrite(true);
	conn.Register(catalog);
	auto plain = VirtualCatalog::Create<OverwriteDatabase>(conn.GetFactory(), "vplain");
	conn.Register(plain);
	conn.Execute("ATTACH 'x' AS ow (TYPE voverwrite)").Drain();
	conn.Execute("ATTACH 'y' AS pl (TYPE vplain)").Drain();
	std::vector<std::string> rows;

	SECTION("static entries give the rows their value") {
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (p = 7) VALUES (1, 'a'), (2, 'b')", rows) ==
		        "OVERWRITE p:1=7::INTEGER");
		REQUIRE(rows == std::vector<std::string> {"1|7|a", "2|7|b"});
		// the value keeps the type it was bound in; the rows get it cast to the column
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (P = '8') SELECT 3, 'c'", rows) ==
		        "OVERWRITE P:1=8::VARCHAR");
		REQUIRE(rows == std::vector<std::string> {"3|8|c"});
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (p = 1 + 1) (v, id) VALUES ('x', 5)", rows) ==
		        "OVERWRITE p:1=2::INTEGER");
		REQUIRE(rows == std::vector<std::string> {"5|2|x"});
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (p = NULL) VALUES (6, 'n')", rows) ==
		        "OVERWRITE p:1=NULL::NULL");
		REQUIRE(rows == std::vector<std::string> {"6|NULL|n"});
	}

	SECTION("dynamic entries and no PARTITION clause") {
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (p) VALUES (1, 2, 'a')", rows) ==
		        "OVERWRITE p:1");
		REQUIRE(rows == std::vector<std::string> {"1|2|a"});
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE VALUES (1, 2, 'a')", rows) == "OVERWRITE");
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (v, p = 3) VALUES (4, 'd')", rows) ==
		        "OVERWRITE v:2 p:1=3::INTEGER");
		REQUIRE(rows == std::vector<std::string> {"4|3|d"});
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t VALUES (1, 2, 'a')", rows) == "-");
	}

	SECTION("BY NAME") {
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (p = 4) BY NAME SELECT 'z' AS v, 9 AS id",
		                     rows) == "OVERWRITE p:1=4::INTEGER");
		REQUIRE(rows == std::vector<std::string> {"9|4|z"});
		REQUIRE(RunOverwrite(conn, "INSERT INTO ow.t OVERWRITE PARTITION (p) BY NAME SELECT 5 AS p, 8 AS id", rows) ==
		        "OVERWRITE p:1");
		REQUIRE(rows == std::vector<std::string> {"8|5|NULL"});
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE PARTITION (p = 4) BY NAME SELECT 1 AS id, 2 AS p"),
		                    Catch::Contains("Duplicate column name \"p\" in INSERT"));
	}

	SECTION("a prepared parameter plans each execution with its value") {
		conn.Execute("PREPARE s AS INSERT INTO ow.t OVERWRITE PARTITION (p = $1) VALUES ($2, 'q')").Drain();
		REQUIRE(RunOverwrite(conn, "EXECUTE s(5, 1)", rows) == "OVERWRITE p:1=5::INTEGER");
		REQUIRE(rows == std::vector<std::string> {"1|5|q"});
		REQUIRE(RunOverwrite(conn, "EXECUTE s('6', 2)", rows) == "OVERWRITE p:1=6::VARCHAR");
		REQUIRE(rows == std::vector<std::string> {"2|6|q"});
		conn.Execute("PREPARE c AS INSERT INTO ow.t OVERWRITE PARTITION (p = 3) VALUES ($1, 'k')").Drain();
		REQUIRE(RunOverwrite(conn, "EXECUTE c(7)", rows) == "OVERWRITE p:1=3::INTEGER");
		REQUIRE(rows == std::vector<std::string> {"7|3|k"});
	}

	SECTION("names that are no column") {
		overwrite_observed = OverwriteObserved();
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE PARTITION (zzz = 1) VALUES (1, 2, 'a')"),
		                    Catch::Contains("t has no partition column zzz"));
		REQUIRE(overwrite_observed.plans == std::vector<std::string> {"OVERWRITE zzz:none=1::INTEGER"});
		REQUIRE(overwrite_observed.begins.empty());
		// plain EXPLAIN plans the insert
		REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN INSERT INTO ow.t OVERWRITE PARTITION (zzz) VALUES (1, 2, 'a')"),
		                    Catch::Contains("t has no partition column zzz"));
		// the statement fails when the catalog does not refuse the name
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.unchecked OVERWRITE PARTITION (zzz) VALUES (1, 2, 'a')"),
		                    Catch::Contains("PARTITION clause names \"zzz\", which is not a column of table "
		                                    "\"unchecked\""));
	}

	SECTION("EXPLAIN names the operator") {
		auto result = conn.Execute("EXPLAIN INSERT INTO ow.t OVERWRITE VALUES (1, 2, 'a')");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetVector(1).GetValue(0).ToText().find("Insert Overwrite") != std::string::npos);
	}

	SECTION("refused forms") {
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO pl.t OVERWRITE VALUES (1, 2, 'a')"),
		                    Catch::Contains("INSERT OVERWRITE is not supported for tables in a vplain catalog"));
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE PARTITION (p = 1) (id, p) VALUES (1, 2)"),
		                    Catch::Contains("Static partition column \"p\" is also specified in the column list"));
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE PARTITION (p = 1, P) VALUES (1, 'a')"),
		                    Catch::Contains("PARTITION clause names column \"P\" more than once"));
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE PARTITION (p = id) VALUES (1, 'a')"),
		                    Catch::Contains("PARTITION values cannot contain column names"));
		REQUIRE_THROWS_WITH(
		    conn.Execute("INSERT INTO ow.t OVERWRITE PARTITION (p = random()::INTEGER) VALUES (1, 'a')"),
		    Catch::Contains("is not a constant"));
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE VALUES (1, 2, 'a') RETURNING id"),
		                    Catch::Contains("INSERT OVERWRITE cannot be combined with RETURNING"));
		REQUIRE_THROWS_WITH(conn.Execute("INSERT OR REPLACE INTO ow.t OVERWRITE VALUES (1, 2, 'a')"),
		                    Catch::Contains("INSERT OVERWRITE cannot be combined with ON CONFLICT"));
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO ow.t OVERWRITE DEFAULT VALUES"),
		                    Catch::Contains("INSERT OVERWRITE needs a query, DEFAULT VALUES is not supported"));
		REQUIRE_THROWS_WITH(
		    conn.Execute("WITH w AS (INSERT INTO ow.unchecked VALUES (1, 2, 'a') RETURNING id) INSERT INTO ow.t "
		                 "OVERWRITE SELECT id, 1, 'x' FROM w"),
		    Catch::Contains("INSERT OVERWRITE cannot be combined with a data-modifying statement in its WITH clause"));
		REQUIRE_THROWS_WITH(conn.Execute("WITH w AS (INSERT INTO ow.t OVERWRITE VALUES (1, 2, 'a')) SELECT 1"),
		                    Catch::Contains("INSERT OVERWRITE cannot be used in a WITH clause"));
	}
}
