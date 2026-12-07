#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: modifying a VirtualCatalog. A small row store whose
// tables have a row id: INSERT, UPDATE, DELETE, CREATE TABLE AS, ALTER TABLE,
// column defaults, primary keys, indexes, and reaching a database and its
// transaction from a table function.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct StoreObserved {
	int live_modifications = 0;
	int finalizes = 0;
	int transaction_uses = 0;
	std::vector<std::string> sunk_types;
	std::vector<std::string> index_expressions;
	bool index_unique = false;
	std::string added_default;
	//! What the last scan saw of its transaction when it began
	bool scan_auto_commit = false;
	bool scan_transaction_modifies = false;
};
StoreObserved store_observed;

int64_t StoreQueryBigint(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.IsValid(0));
	return view.Data<int64_t>()[view.SelAt(0)];
}

// The values of the single BIGINT column of a result, sorted, e.g. "[1, 2]"
std::string StoreQuerySorted(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	std::vector<int64_t> values;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			values.push_back(view.Data<int64_t>()[view.SelAt(i)]);
		}
	}
	std::sort(values.begin(), values.end());
	std::string text;
	for (auto value : values) {
		text += (text.empty() ? "" : ", ") + std::to_string(value);
	}
	return "[" + text + "]";
}

std::string StoreQueryText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	return chunk.GetVector(0).GetValue(0).ToText();
}

// --- The data of a table: BIGINT columns, rows keyed by their row id ---

struct StoreRow {
	int64_t rowid;
	std::vector<std::optional<int64_t>> values;
};

struct StoreData {
	std::vector<std::string> columns;
	std::vector<std::optional<std::string>> defaults;
	bool primary_key = false;
	bool row_id = true;
	std::vector<StoreRow> rows;
	int64_t next_rowid = 0;
};

// --- The scan function: the declared columns and the row id, through projection pushdown ---

struct StoreScanData {
	const StoreData *data = nullptr;

	bool operator==(const StoreScanData &other) const {
		return data == other.data;
	}
};
struct StoreScanGlobal {
	idx_t position = 0;
	std::vector<idx_t> columns;
	//! The rows as the scan began: a statement writing to the table it reads must not see its own rows
	std::vector<StoreRow> rows;
};

constexpr idx_t STORE_BATCH_ROWS = 2;

void StoreScanInitGlobal(TableFunction::InitGlobalInput &input) {
	StoreScanGlobal global;
	global.rows = input.GetBindData<StoreScanData>().data->rows;
	auto &context = input.GetContext();
	store_observed.scan_auto_commit = context.IsAutoCommit();
	auto database = VirtualCatalog::FindDatabase(context, "vstore", "store");
	store_observed.scan_transaction_modifies = database && database->TransactionModifies(context);
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		global.columns.push_back(input.GetColumnIndex(i));
	}
	input.SetGlobalState<StoreScanGlobal>(std::move(global));
}

void StoreScanExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<StoreScanGlobal>();
	auto chunk = input.GetOutputChunk();

	auto produced = std::min(STORE_BATCH_ROWS, global.rows.size() - global.position);
	for (idx_t c = 0; c < global.columns.size(); c++) {
		auto vec = chunk.GetVector(c);
		vec.SetSize(produced);
		auto *out = vec.GetDataMutable<int64_t>();
		auto column = global.columns[c];
		for (idx_t r = 0; r < produced; r++) {
			auto &row = global.rows[global.position + r];
			if (TableFunction::IsVirtualColumn(column)) {
				out[r] = row.rowid;
				continue;
			}
			if (!row.values[column]) {
				vec.SetNull(r);
				continue;
			}
			out[r] = *row.values[column];
		}
	}
	global.position += produced;
	if (global.columns.empty()) {
		chunk.GetVector(0).SetSize(produced);
	}
}

// --- The implementation ---

class StoreTransaction final : public VirtualCatalogTransaction {
public:
	void Commit() override {
	}
	void Rollback() override {
	}

	int uses = 0;
};

class StoreSchema;

class StoreModification final : public VirtualTableModification {
public:
	StoreModification(StoreData &data, VirtualTableEntry::Modification kind, std::vector<idx_t> columns, bool returning)
	    : data(data), kind(kind), columns(std::move(columns)), returning(returning) {
		store_observed.live_modifications++;
	}
	~StoreModification() override {
		store_observed.live_modifications--;
	}

	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		std::vector<VectorView> views;
		for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
			views.push_back(chunk.GetVector(i).GetView());
		}
		auto read = [&](idx_t position, idx_t row) -> std::optional<int64_t> {
			auto &view = views[position];
			if (!view.IsValid(row)) {
				return std::nullopt;
			}
			return view.Data<int64_t>()[view.SelAt(row)];
		};
		// With RETURNING, every changed row is reported: its columns, then the row id of a deleted row
		std::vector<Vector> returned;
		idx_t returned_count = 0;
		if (returning) {
			auto returning_chunk = input.GetReturningChunk();
			for (idx_t i = 0; i < returning_chunk.GetVectorCount(); i++) {
				returned.push_back(returning_chunk.GetVector(i));
				returned.back().SetSize(returning_chunk.GetCapacity());
			}
		}
		auto report = [&](const StoreRow &row) {
			if (!returning) {
				return;
			}
			for (idx_t c = 0; c < returned.size(); c++) {
				auto value = c < row.values.size() ? row.values[c] : std::optional<int64_t>(row.rowid);
				if (value) {
					returned[c].GetDataMutable<int64_t>()[returned_count] = *value;
				} else {
					returned[c].SetNull(returned_count);
				}
			}
			returned_count++;
		};
		for (idx_t r = 0; r < chunk.GetRowCount(); r++) {
			switch (kind) {
			case VirtualTableEntry::Modification::INSERT_ROWS: {
				StoreRow row {data.next_rowid++, std::vector<std::optional<int64_t>>(data.columns.size())};
				for (idx_t p = 0; p < columns.size(); p++) {
					row.values[columns[p]] = read(p, r);
				}
				// The store refuses negative keys silently; Finalize reports what it kept.
				if (row.values[0] && *row.values[0] < 0) {
					continue;
				}
				report(row);
				data.rows.push_back(std::move(row));
				affected++;
				break;
			}
			case VirtualTableEntry::Modification::DELETE_ROWS: {
				auto rowid = *read(0, r);
				for (auto &row : data.rows) {
					if (row.rowid == rowid) {
						report(row);
					}
				}
				auto erased = std::remove_if(data.rows.begin(), data.rows.end(),
				                             [&](const StoreRow &row) { return row.rowid == rowid; });
				affected += static_cast<idx_t>(data.rows.end() - erased);
				data.rows.erase(erased, data.rows.end());
				break;
			}
			default: {
				auto rowid = *read(columns.size(), r);
				for (auto &row : data.rows) {
					if (row.rowid == rowid) {
						for (idx_t p = 0; p < columns.size(); p++) {
							row.values[columns[p]] = read(p, r);
						}
						report(row);
						affected++;
					}
				}
				break;
			}
			}
		}
		for (auto &vec : returned) {
			vec.SetSize(returned_count);
		}
	}

	void Finalize(FinalizeInput &input) override {
		store_observed.finalizes++;
		input.SetRowCount(affected);
	}

	StoreData &data;
	VirtualTableEntry::Modification kind;
	std::vector<idx_t> columns;
	bool returning;
	idx_t affected = 0;
};

class StoreTable final : public VirtualTableEntry {
public:
	StoreTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info, StoreData &data, StoreSchema &store)
	    : VirtualTableEntry(schema, info), data(data), store(store) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<StoreScanData>(StoreScanData {&data});
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override {
		auto &factory = input.GetContext().GetFactory();
		std::vector<idx_t> columns;
		store_observed.sunk_types.clear();
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			columns.push_back(input.GetColumnIndex(i));
			// The values arrive in the type asked for.
			input.SetColumnType(i, factory.ParseType("BIGINT"));
			store_observed.sunk_types.push_back(std::string(GetColumnName(columns.back())));
		}
		return std::make_unique<StoreModification>(data, input.GetKind(), std::move(columns), input.IsReturning());
	}

	void Alter(AlterInput &input) override;

	StoreData &data;
	StoreSchema &store;
};

class StoreDatabase;

class StoreSchema final : public VirtualSchemaEntry {
public:
	StoreSchema(StoreDatabase &database, std::string_view name);

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		auto table = tables.find(std::string(input.GetName()));
		return table == tables.end() ? nullptr : table->second.get();
	}

	void ListTables(TableListInput &input) override {
		for (auto &table : tables) {
			input.Add(*table.second);
		}
	}

	VirtualTableEntry &CreateTable(TableCreateInput &input) override {
		auto name = std::string(input.GetName());
		auto stored = std::make_unique<StoreData>();
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			stored->columns.emplace_back(input.GetColumnName(i));
			auto column_default = input.GetColumnDefault(i);
			stored->defaults.push_back(column_default ? std::optional<std::string>(*column_default) : std::nullopt);
		}
		stored->primary_key = input.GetConstraintCount() > 0;
		stored->row_id = name.rfind("no_rowid", 0) != 0;
		data[name] = std::move(stored);
		return Rebuild(name, input.GetContext().GetFactory());
	}

	void DropTable(VirtualTableEntry &table, TableDropInput &) override {
		auto name = std::string(table.GetName());
		Retire(name);
		data.erase(name);
	}

	VirtualIndexEntry *FindIndex(IndexFindInput &input) override {
		auto index = indexes.find(std::string(input.GetName()));
		return index == indexes.end() ? nullptr : index->second.get();
	}

	void ListIndexes(IndexListInput &input) override {
		for (auto &index : indexes) {
			input.Add(*index.second);
		}
	}

	VirtualIndexEntry *CreateIndex(IndexCreateInput &input) override {
		auto name = std::string(input.GetName());
		store_observed.index_unique = input.IsUnique();
		store_observed.index_expressions.clear();
		std::string sql = std::string("CREATE ") + (input.IsUnique() ? "UNIQUE " : "") + "INDEX " + name + " ON " +
		                  std::string(input.GetTable().GetName()) + "(";
		for (idx_t i = 0; i < input.GetExpressionCount(); i++) {
			store_observed.index_expressions.emplace_back(input.GetExpression(i));
			sql += (i ? ", " : "") + std::string(input.GetExpression(i));
		}
		sql += ")";
		if (name == "bad_column") {
			sql = "CREATE INDEX bad_column ON items (missing)";
		} else if (name == "bad_statement") {
			sql = "SELECT 42";
		}
		auto index = std::make_unique<VirtualIndexEntry>(input.GetTable(), sql);
		auto &slot = indexes[name];
		slot = std::move(index);
		return slot.get();
	}

	void DropIndex(VirtualIndexEntry &index, IndexDropInput &) override {
		auto entry = indexes.find(std::string(index.GetName()));
		retired.push_back(std::move(entry->second));
		indexes.erase(entry);
	}

	//! Builds the entry of a table anew from its data, keeping the old one alive for the transactions using it.
	StoreTable &Rebuild(const std::string &name, Factory &factory);
	void Retire(const std::string &name) {
		auto entry = tables.find(name);
		if (entry != tables.end()) {
			retired.push_back(std::move(entry->second));
			tables.erase(entry);
		}
	}

	StoreDatabase &store;
	std::map<std::string, std::unique_ptr<StoreData>> data;
	std::map<std::string, std::unique_ptr<StoreTable>> tables;
	std::map<std::string, std::unique_ptr<VirtualIndexEntry>> indexes;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> retired;
};

class StoreDatabase final : public VirtualDatabase {
public:
	explicit StoreDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(MakeScan(input.GetContext().GetFactory())), main(*this, "main") {
		auto items = std::make_unique<StoreData>();
		items->columns = {"id", "qty"};
		items->defaults = {std::nullopt, std::string("5")};
		items->primary_key = true;
		for (int64_t i = 1; i <= 3; i++) {
			items->rows.push_back(StoreRow {items->next_rowid++, {i, i * 10}});
		}
		main.data["items"] = std::move(items);
		main.Rebuild("items", input.GetContext().GetFactory());
	}

	static VirtualScanFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetProjectionPushdown(true);
		function.SetInitGlobalCallback(StoreScanInitGlobal).SetExecCallback(StoreScanExec);
		return VirtualScanFunction(std::move(function));
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<StoreTransaction>();
	}

	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}

	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	StoreSchema main;
};

StoreSchema::StoreSchema(StoreDatabase &database, std::string_view name)
    : VirtualSchemaEntry(database, name), store(database) {
}

StoreTable &StoreSchema::Rebuild(const std::string &name, Factory &factory) {
	auto &stored = *data.at(name);
	VirtualTableInfo info(name);
	for (idx_t i = 0; i < stored.columns.size(); i++) {
		info.AddColumn(stored.columns[i], factory.ParseType("BIGINT"));
		if (stored.defaults[i]) {
			info.SetColumnDefault(i, *stored.defaults[i]);
		}
	}
	if (stored.primary_key) {
		info.AddPrimaryKeyColumn(0);
	}
	if (stored.row_id) {
		info.SetRowId();
	}
	info.SetScanFunction(store.scan);
	Retire(name);
	auto &slot = tables[name];
	slot = std::make_unique<StoreTable>(*this, info, stored, *this);
	return *slot;
}

void StoreTable::Alter(AlterInput &input) {
	auto name = std::string(GetName());
	auto position = [&](std::string_view column) {
		auto entry = std::find(data.columns.begin(), data.columns.end(), std::string(column));
		return static_cast<idx_t>(entry - data.columns.begin());
	};
	switch (input.GetKind()) {
	case Alteration::RENAME_TABLE: {
		auto new_name = std::string(input.GetNewName());
		store.data[new_name] = std::move(store.data[name]);
		store.data.erase(name);
		store.Retire(name);
		store.Rebuild(new_name, input.GetContext().GetFactory());
		return;
	}
	case Alteration::RENAME_COLUMN:
		data.columns[position(input.GetColumnName())] = std::string(input.GetNewName());
		break;
	case Alteration::ADD_COLUMN: {
		auto column_default = input.GetColumnDefault();
		store_observed.added_default = column_default ? std::string(*column_default) : "";
		data.columns.emplace_back(input.GetNewName());
		data.defaults.emplace_back(std::nullopt);
		std::optional<int64_t> fill;
		if (column_default) {
			fill = std::stoll(std::string(*column_default));
		}
		for (auto &row : data.rows) {
			row.values.push_back(fill);
		}
		break;
	}
	case Alteration::DROP_COLUMN: {
		auto index = position(input.GetColumnName());
		data.columns.erase(data.columns.begin() + static_cast<std::ptrdiff_t>(index));
		data.defaults.erase(data.defaults.begin() + static_cast<std::ptrdiff_t>(index));
		for (auto &row : data.rows) {
			row.values.erase(row.values.begin() + static_cast<std::ptrdiff_t>(index));
		}
		break;
	}
	}
	// Destroys this entry's ownership slot: the old entry lives on among the retired ones.
	store.Rebuild(name, input.GetContext().GetFactory());
}

// --- store_count(database, table): reaches a database and the transaction of the calling statement ---

struct StoreCountData {
	int64_t count = 0;
	bool operator==(const StoreCountData &other) const {
		return count == other.count;
	}
};
struct StoreCountGlobal {
	bool done = false;
};

void StoreCountBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto database = VirtualCatalog::FindDatabase(context, "vstore", input.GetConstantArgument(0).ToText());
	if (!database) {
		throw InvalidInputException("not a vstore database");
	}
	auto &transaction = database->GetTransaction(context, false).Cast<StoreTransaction>();
	store_observed.transaction_uses = ++transaction.uses;
	auto &schema = database->Cast<StoreDatabase>().main;
	auto table = schema.data.find(input.GetConstantArgument(1).ToText());
	if (table == schema.data.end()) {
		throw InvalidInputException("no such table");
	}
	input.AddResultColumn("count", context.GetFactory().ParseType("BIGINT"));
	input.SetBindData<StoreCountData>(StoreCountData {static_cast<int64_t>(table->second->rows.size())});
}

void StoreCountInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<StoreCountGlobal>();
}

void StoreCountExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<StoreCountGlobal>();
	auto chunk = input.GetOutputChunk();
	auto vec = chunk.GetVector(0);
	if (global.done) {
		vec.SetSize(0);
		return;
	}
	vec.GetDataMutable<int64_t>()[0] = input.GetBindData<StoreCountData>().count;
	vec.SetSize(1);
	global.done = true;
}

void RegisterStore(Connection &conn) {
	store_observed = StoreObserved();
	auto catalog = VirtualCatalog::Create<StoreDatabase>(conn.GetFactory(), "vstore");
	conn.Register(catalog);

	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName("store_count");
	function.GetSignature().AddParameter("database", factory.ParseType("VARCHAR"));
	function.GetSignature().AddParameter("table", factory.ParseType("VARCHAR"));
	function.SetBindCallback(StoreCountBind)
	    .SetInitGlobalCallback(StoreCountInitGlobal)
	    .SetExecCallback(StoreCountExec);
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: virtual catalog modifies rows", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	SECTION("the row id is a column of the table") {
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(rowid)::BIGINT FROM store.items") == 3);
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE rowid = 1") == 20);
	}

	SECTION("insert") {
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (4, 40), (5, 50)") == 2);
		REQUIRE(store_observed.sunk_types == std::vector<std::string> {"id", "qty"});
		REQUIRE(store_observed.finalizes == 1);
		REQUIRE(store_observed.live_modifications == 0);
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(qty)::BIGINT FROM store.items") == 150);
		// A column left out gets its default.
		conn.Execute("INSERT INTO store.items (id) VALUES (6)").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 6") == 5);
		// The row count is what Finalize reports.
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (-1, 0), (7, 70)") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 7);
		// Inserting from a query.
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items SELECT id + 100, qty FROM store.items") == 7);
	}

	SECTION("update and delete find their rows by row id") {
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = qty + 1 WHERE id >= 2") == 2);
		REQUIRE(store_observed.sunk_types == std::vector<std::string> {"qty"});
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(qty)::BIGINT FROM store.items") == 62);
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = NULL, id = id * 2 WHERE id = 3") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items WHERE qty IS NULL AND id = 6") == 1);

		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items WHERE id = 1") == 1);
		REQUIRE(store_observed.sunk_types.empty());
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 2);
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items") == 2);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 0);
	}

	SECTION("returning reports the rows the store changed") {
		// The store drops the negative key: only the row it kept is returned
		REQUIRE(StoreQuerySorted(
		            conn, "INSERT INTO store.items VALUES (4, 40), (-1, 0) RETURNING (id * 100 + qty)::BIGINT") ==
		        "[440]");
		REQUIRE(StoreQuerySorted(conn, "UPDATE store.items SET qty = qty + 1 WHERE id >= 3 RETURNING qty::BIGINT") ==
		        "[31, 41]");
		REQUIRE(StoreQuerySorted(conn, "DELETE FROM store.items WHERE id <= 2 RETURNING (id * 10 + rowid)::BIGINT") ==
		        "[10, 21]");
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 2);
		// Without RETURNING the modification does not ask for the rows
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items") == 2);
	}

	SECTION("a table without a row id is only inserted into") {
		conn.Execute("CREATE TABLE store.no_rowid (id INTEGER, qty INTEGER)").Drain();
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.no_rowid VALUES (1, 10)") == 1);
		REQUIRE_THROWS_WITH(conn.Execute("UPDATE store.no_rowid SET qty = 1").Drain(),
		                    Catch::Matchers::Contains("which has no row id"));
		REQUIRE_THROWS_WITH(conn.Execute("DELETE FROM store.no_rowid").Drain(),
		                    Catch::Matchers::Contains("which has no row id"));
	}

	SECTION("on conflict uses the primary key") {
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (1, 1), (9, 90) ON CONFLICT DO NOTHING") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 4);
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 1") == 10);
		conn.Execute("INSERT OR IGNORE INTO store.items VALUES (2, 2)").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 2") == 20);
	}

	SECTION("scans of tables with the same columns are not shared") {
		conn.Execute("CREATE TABLE store.other AS SELECT id, qty FROM store.items WHERE id < 2").Drain();
		auto result = conn.Execute("SELECT (SELECT count(*) FROM store.items WHERE qty > 0)::BIGINT * 10 + "
		                           "(SELECT count(*) FROM store.other WHERE qty > 0)::BIGINT");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetVector(0).GetValue(0).ToText() == "31");
	}

	SECTION("a scan referenced twice through a CTE stays materialized, as it cannot be copied") {
		REQUIRE(StoreQueryBigint(conn, "WITH p AS (SELECT id FROM store.items) SELECT count(*) FROM (SELECT * FROM p "
		                               "UNION ALL SELECT * FROM p LIMIT 5)") == 5);
	}

	SECTION("an update assigns a default like any other value") {
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = DEFAULT WHERE id = 1") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 1") == 5);
	}

	SECTION("create table as") {
		REQUIRE(StoreQueryBigint(conn, "CREATE TABLE store.copy AS SELECT id::INTEGER AS id, qty FROM store.items") ==
		        3);
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(qty)::BIGINT FROM store.copy") == 60);
		conn.Execute("CREATE TABLE IF NOT EXISTS store.copy AS SELECT 1 AS id, 2 AS qty").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.copy") == 3);
		conn.Execute("CREATE OR REPLACE TABLE store.copy AS SELECT 1 AS id, 2 AS qty").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.copy") == 1);
	}

	SECTION("a transaction rolled back runs every callback in it") {
		conn.Execute("BEGIN").Drain();
		conn.Execute("INSERT INTO store.items VALUES (4, 40)").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 4);
		conn.Execute("ROLLBACK").Drain();
		REQUIRE(store_observed.live_modifications == 0);
	}
}

TEST_CASE("Stable C++API: virtual catalog tables report defaults and keys", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	REQUIRE(StoreQueryText(conn, "SELECT column_default FROM duckdb_columns() WHERE database_name = 'store' AND "
	                             "column_name = 'qty'") == "5");
	REQUIRE(StoreQueryText(conn, "SELECT constraint_type FROM duckdb_constraints() WHERE database_name = 'store'") ==
	        "PRIMARY KEY");
	// The store does not enforce the key, and DuckDB does not either.
	conn.Execute("INSERT INTO store.items VALUES (1, 1)").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items WHERE id = 1") == 2);
}

TEST_CASE("Stable C++API: virtual catalog alters tables", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	conn.Execute("ALTER TABLE store.items RENAME COLUMN qty TO amount").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT sum(amount)::BIGINT FROM store.items") == 60);
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE store.items RENAME COLUMN missing TO other").Drain(),
	                    Catch::Matchers::Contains("missing"));

	conn.Execute("ALTER TABLE store.items ADD COLUMN extra BIGINT DEFAULT 7").Drain();
	REQUIRE(store_observed.added_default == "7");
	REQUIRE(StoreQueryBigint(conn, "SELECT sum(extra)::BIGINT FROM store.items") == 21);
	conn.Execute("ALTER TABLE store.items ADD COLUMN IF NOT EXISTS extra BIGINT").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE store.items ADD COLUMN extra BIGINT").Drain(),
	                    Catch::Matchers::Contains("already exists"));

	conn.Execute("ALTER TABLE store.items DROP COLUMN extra").Drain();
	conn.Execute("ALTER TABLE store.items DROP COLUMN IF EXISTS extra").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'store'") == 2);

	conn.Execute("ALTER TABLE store.items RENAME TO goods").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT sum(amount)::BIGINT FROM store.goods") == 60);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM store.items").Drain(), Catch::Matchers::Contains("does not exist"));
	conn.Execute("ALTER TABLE IF EXISTS store.items RENAME TO other").Drain();

	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE store.goods ALTER amount TYPE VARCHAR").Drain(),
	                    Catch::Matchers::Contains("not supported"));
}

TEST_CASE("Stable C++API: virtual catalog indexes", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	conn.Execute("CREATE UNIQUE INDEX items_qty ON store.items (qty, id)").Drain();
	REQUIRE(store_observed.index_unique);
	REQUIRE(store_observed.index_expressions == std::vector<std::string> {"qty", "id"});
	REQUIRE(StoreQueryText(conn, "SELECT index_name FROM duckdb_indexes() WHERE database_name = 'store'") ==
	        "items_qty");
	REQUIRE(StoreQueryText(conn, "SELECT table_name FROM duckdb_indexes() WHERE database_name = 'store'") == "items");
	REQUIRE(StoreQueryBigint(conn, "SELECT is_unique::BIGINT FROM duckdb_indexes() WHERE database_name = 'store'") ==
	        1);

	conn.Execute("CREATE INDEX IF NOT EXISTS items_qty ON store.items (qty)").Drain();
	REQUIRE(store_observed.index_expressions.size() == 2);
	REQUIRE_THROWS_WITH(conn.Execute("CREATE INDEX items_qty ON store.items (qty)").Drain(),
	                    Catch::Matchers::Contains("already exists"));

	conn.Execute("DROP INDEX store.items_qty").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM duckdb_indexes() WHERE database_name = 'store'") == 0);
	conn.Execute("DROP INDEX IF EXISTS store.items_qty").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("DROP INDEX store.items_qty").Drain(), Catch::Matchers::Contains("not exist"));

	// An index is built from a CREATE INDEX on columns of its table.
	REQUIRE_THROWS_WITH(conn.Execute("CREATE INDEX bad_column ON store.items (qty)").Drain(),
	                    Catch::Matchers::Contains("no column named \"missing\""));
	REQUIRE_THROWS_WITH(conn.Execute("CREATE INDEX bad_statement ON store.items (qty)").Drain(),
	                    Catch::Matchers::Contains("single CREATE INDEX"));
}

TEST_CASE("Stable C++API: virtual catalog databases are reachable from functions", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	REQUIRE(StoreQueryBigint(conn, "SELECT count FROM store_count('store', 'items')") == 3);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM store_count('memory', 'items')").Drain(),
	                    Catch::Matchers::Contains("not a vstore database"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM store_count('nothing', 'items')").Drain(),
	                    Catch::Matchers::Contains("not a vstore database"));

	// The function shares the transaction of the statement, and of the explicit transaction around it.
	conn.Execute("BEGIN").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 3);
	REQUIRE(StoreQueryBigint(conn, "SELECT count FROM store_count('store', 'items')") == 3);
	REQUIRE(StoreQueryBigint(conn, "SELECT count FROM store_count('store', 'items')") == 3);
	REQUIRE(store_observed.transaction_uses == 2);
	conn.Execute("COMMIT").Drain();
}

TEST_CASE("Stable C++API: virtual catalog scans see whether their transaction writes", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 3);
	REQUIRE(store_observed.scan_auto_commit);
	REQUIRE_FALSE(store_observed.scan_transaction_modifies);
	// The statement writes to the database it reads: registered before its scans begin
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items SELECT id + 10, qty FROM store.items") == 3);
	REQUIRE(store_observed.scan_auto_commit);
	REQUIRE(store_observed.scan_transaction_modifies);
	// Writing to another database does not count
	conn.Execute("CREATE TABLE local_items (id BIGINT, qty BIGINT)").Drain();
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO local_items SELECT id, qty FROM store.items") == 6);
	REQUIRE_FALSE(store_observed.scan_transaction_modifies);

	conn.Execute("BEGIN").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 6);
	REQUIRE_FALSE(store_observed.scan_auto_commit);
	REQUIRE_FALSE(store_observed.scan_transaction_modifies);
	REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items WHERE id > 10") == 3);
	// A later statement of a transaction that wrote
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 3);
	REQUIRE(store_observed.scan_transaction_modifies);
	conn.Execute("COMMIT").Drain();
}
