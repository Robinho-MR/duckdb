#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: the insert cast of a VirtualCatalog table. A STRUCT
// column keeps the type of the value written, and BindInsertCast fills in the
// field a statement leaves out. The table has no rows; the modification
// records what it receives.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct CastObserved {
	//! Every BindInsertCast: the column, the source type and the default
	std::vector<std::string> casts;
	//! Every row written, its values joined by '|'
	std::vector<std::string> rows;
	//! Whether SetExpression refused SQL that is not a single expression
	bool parse_checked = true;
};
CastObserved cast_observed;

class CastModification final : public VirtualTableModification {
public:
	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		for (idx_t r = 0; r < chunk.GetRowCount(); r++) {
			std::string row;
			for (idx_t c = 0; c < chunk.GetVectorCount(); c++) {
				row += (c ? "|" : "") + chunk.GetVector(c).GetValue(r).ToText();
			}
			cast_observed.rows.push_back(row);
		}
	}
};

class CastTable final : public VirtualTableEntry {
public:
	CastTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info) : VirtualTableEntry(schema, info) {
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &) override {
		return std::make_unique<CastModification>();
	}

	void BindInsertCast(InsertCastInput &input) override {
		auto type = input.GetSourceType().ToText();
		cast_observed.casts.push_back(std::to_string(input.GetColumnIndex()) + " " + type + " " +
		                              (input.GetDefault() ? "default" : "<none>"));
		try {
			input.SetExpression("1, 2");
			cast_observed.parse_checked = false;
		} catch (std::exception &) {
		}
		if (type == "STRUCT(a INTEGER)") {
			auto value = std::string(InsertCastInput::INPUT);
			input.SetExpression("CASE WHEN " + value + " IS NULL THEN NULL ELSE {'a': " + value + ".a, 'b': 7} END");
		}
	}
};

//! Declares an insert cast but does not bind it
class UnboundCastTable final : public VirtualTableEntry {
public:
	UnboundCastTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info) : VirtualTableEntry(schema, info) {
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &) override {
		return std::make_unique<CastModification>();
	}
};

class CastTransaction final : public VirtualCatalogTransaction {
public:
	void Commit(Context &) override {
	}
	void Rollback(Context &) override {
	}
};

class CastDatabase;

class CastSchema final : public VirtualSchemaEntry {
public:
	CastSchema(CastDatabase &database, std::string_view name);

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		if (input.GetName() == "unbound") {
			return unbound.get();
		}
		return input.GetName() == "t" ? table.get() : nullptr;
	}

	void ListTables(TableListInput &input) override {
		input.Add(*table);
		input.Add(*unbound);
	}

	std::unique_ptr<CastTable> table;
	std::unique_ptr<UnboundCastTable> unbound;
};

void CastScanExec(TableFunction::ExecInput &) {
}

class CastDatabase final : public VirtualDatabase {
public:
	explicit CastDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())), main(*this, "main") {
		auto &factory = input.GetContext().GetFactory();
		VirtualTableInfo info("t");
		info.AddColumn("id", factory.ParseType("BIGINT"));
		info.AddColumn("s", factory.ParseType("STRUCT(a INTEGER, b INTEGER)"));
		info.SetColumnDefault(1, "{'a': 0, 'b': 7}");
		info.SetColumnInsertCast(1);
		info.SetRowId();
		info.SetScanFunction(scan);
		main.table = std::make_unique<CastTable>(main, info);
		VirtualTableInfo unbound_info("unbound");
		unbound_info.AddColumn("s", factory.ParseType("STRUCT(a INTEGER, b INTEGER)"));
		unbound_info.SetColumnInsertCast(0);
		unbound_info.SetScanFunction(scan);
		main.unbound = std::make_unique<UnboundCastTable>(main, unbound_info);
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetProjectionPushdown(true);
		function.SetExecCallback(CastScanExec);
		return function;
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<CastTransaction>();
	}

	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}

	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	CastSchema main;
};

CastSchema::CastSchema(CastDatabase &database, std::string_view name) : VirtualSchemaEntry(database, name) {
}

} // namespace

TEST_CASE("Stable C++API: virtual catalog insert casts", "[cpp_api][cpp_api_vcatalog]") {
	cast_observed = CastObserved();
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<CastDatabase>(conn.GetFactory(), "vcast");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS db (TYPE vcast)").Drain();

	conn.Execute("INSERT INTO db.t VALUES (1, {'a': 2}), (2, NULL)").Drain();
	REQUIRE(cast_observed.rows == std::vector<std::string> {"1|{'a': 2, 'b': 7}", "2|NULL"});
	REQUIRE(cast_observed.casts == std::vector<std::string> {"1 STRUCT(a INTEGER) default"});
	// Without an expression the value is cast to the type of the column
	cast_observed = CastObserved();
	conn.Execute("INSERT INTO db.t VALUES (3, {'a': 4, 'b': 5})").Drain();
	REQUIRE(cast_observed.rows == std::vector<std::string> {"3|{'a': 4, 'b': 5}"});
	REQUIRE(cast_observed.casts == std::vector<std::string> {"1 STRUCT(a INTEGER, b INTEGER) default"});
	// A column left out gets its default without BindInsertCast
	cast_observed = CastObserved();
	conn.Execute("INSERT INTO db.t (id) VALUES (4)").Drain();
	REQUIRE(cast_observed.casts.empty());
	REQUIRE(cast_observed.rows == std::vector<std::string> {"4|{'a': 0, 'b': 7}"});
	REQUIRE(cast_observed.parse_checked);
	// A table that declares an insert cast without implementing BindInsertCast fails the statement
	REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO db.unbound VALUES ({'a': 1, 'b': 2})").Drain(),
	                    Catch::Contains("The column s of the table unbound has an insert cast, but the table does not "
	                                    "implement BindInsertCast"));
}
