#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: modifying the rows of a VirtualCatalog. A small row
// store with tables identified by a row id, by a two-column primary key, and by
// a virtual column together with a table column: INSERT, UPDATE, DELETE,
// MERGE INTO, ON CONFLICT, CREATE TABLE AS, column defaults, and transactions
// that commit or roll the rows back.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct StoreObserved {
	int live_modifications = 0;
	int finalizes = 0;
	int commits = 0;
	int rollbacks = 0;
	//! The columns of the table the last modification began with, then the identity columns, by name
	std::vector<std::string> sunk_columns;
	//! The identity values the sink callback received, one entry per row
	std::vector<std::string> sunk_identities;
	//! Whether the last modification returned its rows
	bool returning = false;
	//! The generated columns of the last table created, as "name: expression"
	std::vector<std::string> generated;
	//! The columns the last scan was asked for
	std::vector<idx_t> scanned_columns;
	//! The statement type and the kind of every modification begun, e.g. "MERGE_INTO UPDATE_ROWS"
	std::vector<std::string> statements;
	//! The compression methods of the last table created, as "name: method"
	std::vector<std::string> compressions;
	//! Whether the source of each modification begun scans the table modified
	std::vector<bool> source_scans_target;
};
StoreObserved store_observed;

std::string RenderStatement(StatementType statement_type, VirtualTableEntry::Modification kind) {
	std::string result = statement_type == StatementType::INSERT       ? "INSERT"
	                     : statement_type == StatementType::UPDATE     ? "UPDATE"
	                     : statement_type == StatementType::DELETE     ? "DELETE"
	                     : statement_type == StatementType::CREATE     ? "CREATE"
	                     : statement_type == StatementType::MERGE_INTO ? "MERGE_INTO"
	                                                                   : "OTHER";
	return result + (kind == VirtualTableEntry::Modification::INSERT_ROWS   ? " INSERT_ROWS"
	                 : kind == VirtualTableEntry::Modification::UPDATE_ROWS ? " UPDATE_ROWS"
	                                                                        : " DELETE_ROWS");
}

std::vector<std::string> SortedStatements() {
	auto result = store_observed.statements;
	std::sort(result.begin(), result.end());
	store_observed.statements.clear();
	return result;
}

constexpr idx_t STORE_EMPTY_COLUMN =
    TableFunction::VIRTUAL_COLUMN_START + static_cast<idx_t>(TableFunction::VirtualColumn::EMPTY);

int64_t StoreQueryBigint(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.IsValid(0));
	return view.Data<int64_t>()[view.SelAt(0)];
}

std::string StoreQueryText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	return chunk.GetVector(0).GetValue(0).ToText();
}

// --- The data of a table: BIGINT columns, a row id and a shard per row ---

constexpr idx_t SHARD_COLUMN = VirtualTableInfo::FIRST_VIRTUAL_COLUMN;

struct StoreRow {
	int64_t rowid;
	int64_t shard;
	std::vector<std::optional<int64_t>> values;
};

enum class StoreIdentity { ROW_ID, KEY_COLUMNS, SHARD_AND_KEY, NONE };

struct StoreData {
	std::vector<std::string> columns;
	std::vector<std::optional<std::string>> defaults;
	std::vector<std::string> constraints;
	StoreIdentity identity = StoreIdentity::ROW_ID;
	//! Who fills in each column; empty when DuckDB fills in all of them
	std::vector<VirtualTableInfo::ColumnValue> value_kinds;
	std::vector<StoreRow> rows;
	int64_t next_rowid = 0;
	//! The next value of a column the store fills in
	int64_t next_serial = 1000;

	VirtualTableInfo::ColumnValue Kind(idx_t column) const {
		return column < value_kinds.size() ? value_kinds[column] : VirtualTableInfo::ColumnValue::DUCKDB_DEFAULT;
	}

	//! Fills in what the store computes: a generated column is twice the column before it
	void Fill(StoreRow &row, const std::vector<bool> &written) {
		for (idx_t i = 0; i < columns.size(); i++) {
			if (Kind(i) == VirtualTableInfo::ColumnValue::REMOTE_DEFAULT && !written[i]) {
				row.values[i] = next_serial++;
			}
			if (Kind(i) == VirtualTableInfo::ColumnValue::REMOTE_GENERATED) {
				auto &before = row.values[i - 1];
				row.values[i] = before ? std::optional<int64_t>(*before * 2) : std::nullopt;
			}
		}
	}

	//! The value a row holds in a column of the table, its row id or its shard
	std::optional<int64_t> Get(const StoreRow &row, idx_t column) const {
		if (column == VirtualTableInfo::ROW_ID_COLUMN) {
			return row.rowid;
		}
		if (column == SHARD_COLUMN) {
			return row.shard;
		}
		if (TableFunction::IsVirtualColumn(column)) {
			return 0;
		}
		return row.values[column];
	}
};

// --- The scan function: the declared columns, the row id and the shard, through projection pushdown ---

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
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		global.columns.push_back(input.GetColumnIndex(i));
	}
	store_observed.scanned_columns = global.columns;
	input.SetGlobalState<StoreScanGlobal>(std::move(global));
}

void StoreScanExec(TableFunction::ExecInput &input) {
	auto &data = *input.GetBindData<StoreScanData>().data;
	auto &global = input.GetGlobalState<StoreScanGlobal>();
	auto chunk = input.GetOutputChunk();

	auto produced = std::min(STORE_BATCH_ROWS, global.rows.size() - global.position);
	for (idx_t c = 0; c < global.columns.size(); c++) {
		auto vec = chunk.GetVector(c);
		vec.SetSize(produced);
		if (global.columns[c] == STORE_EMPTY_COLUMN) {
			// Only the number of rows
			continue;
		}
		auto *out = vec.GetDataMutable<int64_t>();
		for (idx_t r = 0; r < produced; r++) {
			auto value = data.Get(global.rows[global.position + r], global.columns[c]);
			if (!value) {
				vec.SetNull(r);
				continue;
			}
			out[r] = *value;
		}
	}
	global.position += produced;
}

// --- The implementation ---

//! Keeps the rows of every table it writes as they were before, to restore them on rollback
class StoreTransaction final : public VirtualCatalogTransaction {
public:
	void Commit(Context &) override {
		store_observed.commits++;
		saved.clear();
	}
	void Rollback(Context &) override {
		store_observed.rollbacks++;
		for (auto &entry : saved) {
			entry.first->rows = std::move(entry.second.first);
			entry.first->next_rowid = entry.second.second;
		}
		saved.clear();
	}

	void Save(StoreData &data) {
		if (saved.find(&data) == saved.end()) {
			saved.emplace(&data, std::make_pair(data.rows, data.next_rowid));
		}
	}

	std::map<StoreData *, std::pair<std::vector<StoreRow>, int64_t>> saved;
};

std::string RenderIdentity(const std::vector<std::optional<int64_t>> &values) {
	std::string result;
	for (auto &value : values) {
		result += (result.empty() ? "" : ",") + (value ? std::to_string(*value) : std::string("NULL"));
	}
	return result;
}

class StoreModification final : public VirtualTableModification {
public:
	StoreModification(StoreData &data, VirtualTableEntry::Modification kind, std::vector<idx_t> columns,
	                  std::vector<idx_t> identity, bool returning)
	    : data(data), kind(kind), columns(std::move(columns)), identity(std::move(identity)), returning(returning) {
		store_observed.live_modifications++;
	}
	~StoreModification() override {
		store_observed.live_modifications--;
	}

	void Sink(SinkInput &input) override {
		input.GetTransaction().Cast<StoreTransaction>().Save(data);
		auto chunk = input.GetChunk();
		std::vector<VectorView> views;
		for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
			// A batch may hold constant or sequence vectors: views are of flat ones
			auto vec = chunk.GetVector(i);
			vec.Flatten();
			views.push_back(vec.GetView());
		}
		auto read = [&](idx_t position, idx_t row) -> std::optional<int64_t> {
			auto &view = views[position];
			if (!view.IsValid(row)) {
				return std::nullopt;
			}
			return view.Data<int64_t>()[view.SelAt(row)];
		};
		std::vector<StoreRow> changed;
		for (idx_t r = 0; r < chunk.GetRowCount(); r++) {
			if (kind == VirtualTableEntry::Modification::INSERT_ROWS) {
				StoreRow row {data.next_rowid++, 0, std::vector<std::optional<int64_t>>(data.columns.size())};
				std::vector<bool> written(data.columns.size(), false);
				for (idx_t p = 0; p < columns.size(); p++) {
					row.values[columns[p]] = read(p, r);
					written[columns[p]] = true;
				}
				data.Fill(row, written);
				// The store refuses negative keys silently; Finalize reports what it kept.
				if (row.values[0] && *row.values[0] < 0) {
					continue;
				}
				row.shard = row.values[0] ? *row.values[0] % 2 : 0;
				changed.push_back(row);
				data.rows.push_back(std::move(row));
				affected++;
				continue;
			}
			std::vector<std::optional<int64_t>> key;
			for (idx_t p = 0; p < identity.size(); p++) {
				key.push_back(read(columns.size() + p, r));
			}
			store_observed.sunk_identities.push_back(RenderIdentity(key));
			auto matches = [&](const StoreRow &row) {
				for (idx_t p = 0; p < identity.size(); p++) {
					if (data.Get(row, identity[p]) != key[p]) {
						return false;
					}
				}
				return true;
			};
			if (kind == VirtualTableEntry::Modification::DELETE_ROWS) {
				auto erased = std::stable_partition(data.rows.begin(), data.rows.end(),
				                                    [&](const StoreRow &row) { return !matches(row); });
				changed.insert(changed.end(), erased, data.rows.end());
				affected += static_cast<idx_t>(data.rows.end() - erased);
				data.rows.erase(erased, data.rows.end());
				continue;
			}
			for (auto &row : data.rows) {
				if (matches(row)) {
					for (idx_t p = 0; p < columns.size(); p++) {
						row.values[columns[p]] = read(p, r);
					}
					data.Fill(row, std::vector<bool>(data.columns.size(), true));
					changed.push_back(row);
					affected++;
				}
			}
		}
		if (returning) {
			Return(input, changed);
		}
	}

	//! Reports the changed rows as stored: the columns, then for a delete the virtual column of the table
	void Return(SinkInput &input, const std::vector<StoreRow> &changed) {
		auto returned = input.GetReturningChunk();
		std::vector<idx_t> returned_columns;
		for (idx_t i = 0; i < data.columns.size(); i++) {
			returned_columns.push_back(i);
		}
		if (kind == VirtualTableEntry::Modification::DELETE_ROWS && data.identity == StoreIdentity::ROW_ID) {
			returned_columns.push_back(VirtualTableInfo::ROW_ID_COLUMN);
		}
		if (kind == VirtualTableEntry::Modification::DELETE_ROWS && data.identity == StoreIdentity::SHARD_AND_KEY) {
			returned_columns.push_back(SHARD_COLUMN);
		}
		if (returned.GetVectorCount() != returned_columns.size()) {
			throw std::runtime_error("the returning chunk has an unexpected layout");
		}
		for (idx_t c = 0; c < returned_columns.size(); c++) {
			auto vec = returned.GetVector(c);
			auto *out = vec.GetDataMutable<int64_t>();
			for (idx_t r = 0; r < changed.size(); r++) {
				auto value = data.Get(changed[r], returned_columns[c]);
				if (!value) {
					vec.SetNull(r);
					continue;
				}
				out[r] = *value;
			}
			if (c == 0) {
				vec.SetSize(changed.size());
			}
		}
	}

	void Finalize(FinalizeInput &input) override {
		store_observed.finalizes++;
		input.SetRowCount(affected);
	}

	StoreData &data;
	VirtualTableEntry::Modification kind;
	std::vector<idx_t> columns;
	std::vector<idx_t> identity;
	bool returning;
	idx_t affected = 0;
};

class StoreTable final : public VirtualTableEntry {
public:
	StoreTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info, StoreData &data)
	    : VirtualTableEntry(schema, info), data(data) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<StoreScanData>(StoreScanData {&data});
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override {
		auto &factory = input.GetContext().GetFactory();
		std::vector<idx_t> columns;
		std::vector<idx_t> identity;
		store_observed.sunk_columns.clear();
		store_observed.statements.push_back(RenderStatement(input.GetStatementType(), input.GetKind()));
		store_observed.source_scans_target.push_back(input.SourceScansTarget());
		for (idx_t i = 0; i < input.GetColumnCount() + input.GetIdentityCount(); i++) {
			auto column = input.GetColumnIndex(i);
			// The values arrive in the type asked for.
			input.SetColumnType(i, factory.ParseType("BIGINT"));
			if (i < input.GetColumnCount()) {
				columns.push_back(column);
				store_observed.sunk_columns.emplace_back(GetColumnName(column));
			} else {
				identity.push_back(column);
				if (column == VirtualTableInfo::ROW_ID_COLUMN) {
					store_observed.sunk_columns.emplace_back("rowid");
				} else if (column == SHARD_COLUMN) {
					store_observed.sunk_columns.emplace_back("shard");
				} else {
					store_observed.sunk_columns.emplace_back(GetColumnName(column));
				}
			}
		}
		store_observed.returning = input.IsReturning();
		return std::make_unique<StoreModification>(data, input.GetKind(), std::move(columns), std::move(identity),
		                                           input.IsReturning());
	}

	StoreData &data;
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
		store_observed.generated.clear();
		store_observed.compressions.clear();
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			stored->columns.emplace_back(input.GetColumnName(i));
			auto column_default = input.GetColumnDefault(i);
			stored->defaults.push_back(column_default ? std::optional<std::string>(*column_default) : std::nullopt);
			auto generated = input.GetColumnGenerated(i);
			stored->value_kinds.push_back(generated ? VirtualTableInfo::ColumnValue::REMOTE_GENERATED
			                                        : VirtualTableInfo::ColumnValue::DUCKDB_DEFAULT);
			if (generated) {
				store_observed.generated.push_back(stored->columns.back() + ": " + std::string(*generated));
			}
			if (auto compression = input.GetColumnCompression(i)) {
				store_observed.compressions.push_back(stored->columns.back() + ": " + std::string(*compression));
			}
		}
		for (idx_t i = 0; i < input.GetConstraintCount(); i++) {
			stored->constraints.emplace_back(input.GetConstraint(i));
		}
		stored->identity = name.rfind("no_rowid", 0) == 0 ? StoreIdentity::NONE : StoreIdentity::ROW_ID;
		auto &slot = data[name];
		if (slot) {
			// CREATE OR REPLACE: the replaced table stays alive for the transactions using it.
			retired_data.push_back(std::move(slot));
		}
		slot = std::move(stored);
		return Rebuild(name, input.GetContext().GetFactory());
	}

	void DropTable(VirtualTableEntry &table, TableDropInput &) override {
		auto name = std::string(table.GetName());
		Retire(name);
		retired_data.push_back(std::move(data[name]));
		data.erase(name);
	}

	//! Builds the entry of a table from its data, keeping the old one alive for the transactions using it.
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
	std::vector<std::unique_ptr<VirtualCatalogEntry>> retired;
	std::vector<std::unique_ptr<StoreData>> retired_data;
};

class StoreDatabase final : public VirtualDatabase {
public:
	explicit StoreDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())), main(*this, "main") {
		auto &factory = input.GetContext().GetFactory();

		auto items = std::make_unique<StoreData>();
		items->columns = {"id", "qty"};
		items->defaults = {std::nullopt, std::string("5")};
		items->constraints = {"PRIMARY KEY (id)"};
		for (int64_t i = 1; i <= 3; i++) {
			items->rows.push_back(StoreRow {items->next_rowid++, 0, {i, i * 10}});
		}
		main.data["items"] = std::move(items);
		main.Rebuild("items", factory);

		auto pairs = std::make_unique<StoreData>();
		pairs->columns = {"a", "b", "v"};
		pairs->defaults = {std::nullopt, std::nullopt, std::nullopt};
		pairs->constraints = {"PRIMARY KEY (a, b)"};
		pairs->identity = StoreIdentity::KEY_COLUMNS;
		pairs->rows = {{0, 0, {1, 1, 11}}, {1, 0, {1, 2, 12}}, {2, 0, {2, 1, 21}}};
		pairs->next_rowid = 3;
		main.data["pairs"] = std::move(pairs);
		main.Rebuild("pairs", factory);

		auto shards = std::make_unique<StoreData>();
		shards->columns = {"k", "v"};
		shards->defaults = {std::nullopt, std::nullopt};
		shards->identity = StoreIdentity::SHARD_AND_KEY;
		for (int64_t k = 1; k <= 4; k++) {
			shards->rows.push_back(StoreRow {shards->next_rowid++, k % 2, {k, k * 10}});
		}
		main.data["shards"] = std::move(shards);
		main.Rebuild("shards", factory);

		// The store assigns the id, and computes doubled as twice qty
		auto serials = std::make_unique<StoreData>();
		serials->columns = {"id", "qty", "doubled"};
		serials->defaults = {std::string("nextval('serials_id_seq'::regclass)"), std::string("5"), std::nullopt};
		serials->value_kinds = {VirtualTableInfo::ColumnValue::REMOTE_DEFAULT,
		                        VirtualTableInfo::ColumnValue::DUCKDB_DEFAULT,
		                        VirtualTableInfo::ColumnValue::REMOTE_GENERATED};
		serials->rows.push_back(StoreRow {serials->next_rowid++, 0, {1, 10, 20}});
		main.data["serials"] = std::move(serials);
		main.Rebuild("serials", factory);
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetProjectionPushdown(true).AddVirtualColumn(TableFunction::VirtualColumn::EMPTY);
		function.SetInitGlobalCallback(StoreScanInitGlobal).SetExecCallback(StoreScanExec);
		return function;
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
		if (stored.Kind(i) != VirtualTableInfo::ColumnValue::DUCKDB_DEFAULT) {
			info.SetColumnValue(i, stored.Kind(i));
		}
		if (stored.defaults[i]) {
			info.SetColumnDefault(i, *stored.defaults[i]);
		}
	}
	for (auto &constraint : stored.constraints) {
		info.AddConstraint(constraint);
	}
	switch (stored.identity) {
	case StoreIdentity::ROW_ID:
		info.SetRowId();
		break;
	case StoreIdentity::KEY_COLUMNS:
		info.SetRowIdentity({0, 1});
		break;
	case StoreIdentity::SHARD_AND_KEY: {
		auto shard = info.AddVirtualColumn("shard", factory.ParseType("BIGINT"));
		info.SetRowIdentity({shard, 0});
		break;
	}
	case StoreIdentity::NONE:
		break;
	}
	info.SetScanFunction(store.scan);
	Retire(name);
	auto &slot = tables[name];
	slot = std::make_unique<StoreTable>(*this, info, stored);
	return *slot;
}

void RegisterStore(Connection &conn) {
	store_observed = StoreObserved();
	auto catalog = VirtualCatalog::Create<StoreDatabase>(conn.GetFactory(), "vstore");
	conn.Register(catalog);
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
		// It is not one of the columns of the table.
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM (SELECT * FROM store.items) WHERE qty > 0") == 3);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'store' AND "
		                               "table_name = 'items'") == 2);
	}

	SECTION("a scan reading no column reads the empty column of the function, not the row id") {
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 3);
		REQUIRE(store_observed.scanned_columns == std::vector<idx_t> {STORE_EMPTY_COLUMN});
		REQUIRE(StoreQueryBigint(conn, "SELECT max(rowid) FROM store.items") == 2);
		REQUIRE(store_observed.scanned_columns == std::vector<idx_t> {VirtualTableInfo::ROW_ID_COLUMN});
	}

	SECTION("insert") {
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (4, 40), (5, 50)") == 2);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"id", "qty"});
		REQUIRE(store_observed.finalizes == 1);
		REQUIRE(store_observed.live_modifications == 0);
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(qty)::BIGINT FROM store.items") == 150);
		// A column left out gets its default.
		conn.Execute("INSERT INTO store.items (id) VALUES (6)").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 6") == 5);
		// The row count is what Finalize reports.
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (-1, 0), (7, 70)") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 7);
		// Inserting from a query, also of the table inserted into.
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items SELECT id + 100, qty FROM store.items") == 7);
		// Many batches.
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items SELECT range + 1000, range FROM range(5000)") == 5000);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 5014);
	}

	SECTION("update and delete find their rows by row id") {
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = qty + 1 WHERE id >= 2") == 2);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"qty", "rowid"});
		REQUIRE(store_observed.sunk_identities == std::vector<std::string> {"1", "2"});
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(qty)::BIGINT FROM store.items") == 62);
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = NULL, id = id * 2 WHERE id = 3") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items WHERE qty IS NULL AND id = 6") == 1);

		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items WHERE id = 1") == 1);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"rowid"});
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 2);
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items") == 2);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 0);
	}

	SECTION("update and delete find their rows by a two-column key") {
		// The sink receives the key as it was, also when the update assigns a column of it.
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.pairs SET a = a + 10, v = v + 1 WHERE b = 1") == 2);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"a", "v", "a", "b"});
		auto identities = store_observed.sunk_identities;
		std::sort(identities.begin(), identities.end());
		REQUIRE(identities == std::vector<std::string> {"1,1", "2,1"});
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(a * 100 + v)::BIGINT FROM store.pairs") == 1112 + 112 + 1222);
		// Rows are told apart by the whole key.
		store_observed.sunk_identities.clear();
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.pairs WHERE a = 1 AND b = 2") == 1);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"a", "b"});
		REQUIRE(store_observed.sunk_identities == std::vector<std::string> {"1,2"});
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.pairs") == 2);
		// The key is no virtual column.
		REQUIRE_THROWS_WITH(conn.Execute("SELECT rowid FROM store.pairs").Drain(), Catch::Matchers::Contains("rowid"));
	}

	SECTION("update and delete find their rows by a virtual column and a table column") {
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(shard)::BIGINT FROM store.shards") == 2);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM (SELECT * FROM store.shards)") == 4);
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.shards SET v = 0 WHERE k > 2") == 2);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"v", "shard", "k"});
		auto identities = store_observed.sunk_identities;
		std::sort(identities.begin(), identities.end());
		REQUIRE(identities == std::vector<std::string> {"0,4", "1,3"});
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(v)::BIGINT FROM store.shards") == 30);
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.shards WHERE shard = 1") == 2);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"shard", "k"});
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(k)::BIGINT FROM store.shards") == 6);
		// A virtual column is not written.
		REQUIRE_THROWS(conn.Execute("UPDATE store.shards SET shard = 1").Drain());
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.shards VALUES (7, 70)") == 1);
		REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"k", "v"});
	}

	SECTION("merge into updates, deletes and inserts") {
		REQUIRE(StoreQueryBigint(conn, "MERGE INTO store.pairs USING (VALUES (1, 1, 100), (2, 1, -1), (3, 3, 33)) "
		                               "s(sa, sb, sv) ON a = sa AND b = sb WHEN MATCHED AND sv < 0 THEN DELETE "
		                               "WHEN MATCHED THEN UPDATE SET v = sv WHEN NOT MATCHED THEN INSERT "
		                               "VALUES (sa, sb, sv)") == 3);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.pairs") == 3);
		REQUIRE(StoreQueryBigint(conn, "SELECT v FROM store.pairs WHERE a = 1 AND b = 1") == 100);
		REQUIRE(StoreQueryBigint(conn, "SELECT v FROM store.pairs WHERE a = 3 AND b = 3") == 33);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.pairs WHERE a = 2") == 0);
		REQUIRE(store_observed.live_modifications == 0);
	}

	SECTION("on conflict uses the primary key") {
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (1, 1), (9, 90) ON CONFLICT DO NOTHING") == 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 4);
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 1") == 10);
		conn.Execute("INSERT OR IGNORE INTO store.items VALUES (2, 2)").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 2") == 20);
		conn.Execute("INSERT INTO store.items VALUES (2, 2), (10, 100) ON CONFLICT DO UPDATE SET qty = excluded.qty")
		    .Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT qty FROM store.items WHERE id = 2") == 2);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 5);
		// A two-column key.
		conn.Execute("INSERT OR REPLACE INTO store.pairs VALUES (1, 2, 99), (5, 5, 55)").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT v FROM store.pairs WHERE a = 1 AND b = 2") == 99);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.pairs") == 4);
	}

	SECTION("returning gives the rows the store reports") {
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.items VALUES (9, 90) RETURNING qty + id") == 99);
		REQUIRE(store_observed.returning);
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = 1 WHERE id = 2 RETURNING qty * 100 + id") == 102);
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.items WHERE id = 3 RETURNING rowid * 1000 + qty") == 2030);
		auto result = conn.Execute("DELETE FROM store.items RETURNING *");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetVectorCount() == 2);
		REQUIRE(chunk.GetRowCount() == 3);
		result.Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 0);
		// A virtual column that is part of the identity comes back from a delete, a key column from an update
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.shards WHERE k = 3 RETURNING shard * 10 + k") == 13);
		REQUIRE(StoreQueryBigint(conn, "UPDATE store.pairs SET a = 7 WHERE b = 2 RETURNING a * 10 + b") == 72);
		// Without RETURNING the store is not asked for rows
		REQUIRE(StoreQueryBigint(conn, "DELETE FROM store.pairs WHERE a = 7") == 1);
		REQUIRE_FALSE(store_observed.returning);
	}

	SECTION("a table without a row identity is only inserted into") {
		conn.Execute("CREATE TABLE store.no_rowid (id INTEGER, qty INTEGER)").Drain();
		REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.no_rowid VALUES (1, 10)") == 1);
		REQUIRE_THROWS_WITH(conn.Execute("UPDATE store.no_rowid SET qty = 1").Drain(),
		                    Catch::Matchers::Contains("UPDATE is not supported for the table \"no_rowid\", which has "
		                                              "no row identity"));
		REQUIRE_THROWS_WITH(conn.Execute("DELETE FROM store.no_rowid").Drain(),
		                    Catch::Matchers::Contains("which has no row identity"));
		REQUIRE_THROWS_WITH(conn.Execute("MERGE INTO store.no_rowid USING (SELECT 1 AS i) ON id = i WHEN MATCHED "
		                                 "THEN DELETE")
		                        .Drain(),
		                    Catch::Matchers::Contains("which has no row identity"));
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.no_rowid") == 1);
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

	SECTION("a modification tells the statement it belongs to") {
		conn.Execute("INSERT INTO store.items VALUES (9, 90)").Drain();
		conn.Execute("UPDATE store.items SET qty = 1 WHERE id = 9").Drain();
		conn.Execute("DELETE FROM store.items WHERE id = 9").Drain();
		conn.Execute("CREATE TABLE store.copy AS SELECT id::INTEGER AS id, qty FROM store.items").Drain();
		REQUIRE(store_observed.statements == std::vector<std::string> {"INSERT INSERT_ROWS", "UPDATE UPDATE_ROWS",
		                                                               "DELETE DELETE_ROWS", "CREATE INSERT_ROWS"});
		store_observed.statements.clear();
		// Every action of a MERGE INTO is a modification of the kind of the action
		conn.Execute(
		        "MERGE INTO store.pairs USING (VALUES (1, 1, 100), (2, 1, -1), (3, 3, 33)) s(sa, sb, sv) ON a = sa "
		        "AND b = sb WHEN MATCHED AND sv < 0 THEN DELETE WHEN MATCHED THEN UPDATE SET v = sv "
		        "WHEN NOT MATCHED THEN INSERT VALUES (sa, sb, sv)")
		    .Drain();
		REQUIRE(SortedStatements() == std::vector<std::string> {"MERGE_INTO DELETE_ROWS", "MERGE_INTO INSERT_ROWS",
		                                                        "MERGE_INTO UPDATE_ROWS"});
		// An INSERT with ON CONFLICT runs as a MERGE INTO
		conn.Execute("INSERT INTO store.items VALUES (2, 2), (10, 100) ON CONFLICT DO UPDATE SET qty = excluded.qty")
		    .Drain();
		REQUIRE(SortedStatements() == std::vector<std::string> {"MERGE_INTO INSERT_ROWS", "MERGE_INTO UPDATE_ROWS"});
		conn.Execute("INSERT OR IGNORE INTO store.items VALUES (11, 1)").Drain();
		REQUIRE(SortedStatements() == std::vector<std::string> {"MERGE_INTO INSERT_ROWS"});
	}

	SECTION("a transaction rolled back takes its modifications with it") {
		auto rollbacks = store_observed.rollbacks;
		conn.Execute("BEGIN").Drain();
		conn.Execute("INSERT INTO store.items VALUES (4, 40)").Drain();
		conn.Execute("UPDATE store.pairs SET v = 0").Drain();
		conn.Execute("DELETE FROM store.shards").Drain();
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 4);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.shards") == 0);
		conn.Execute("ROLLBACK").Drain();
		REQUIRE(store_observed.rollbacks == rollbacks + 1);
		REQUIRE(store_observed.live_modifications == 0);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 3);
		REQUIRE(StoreQueryBigint(conn, "SELECT sum(v)::BIGINT FROM store.pairs") == 44);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.shards") == 4);
	}

	SECTION("a transaction committed keeps its modifications") {
		auto commits = store_observed.commits;
		conn.Execute("BEGIN").Drain();
		conn.Execute("INSERT INTO store.items VALUES (4, 40)").Drain();
		conn.Execute("DELETE FROM store.pairs WHERE a = 2").Drain();
		conn.Execute("COMMIT").Drain();
		REQUIRE(store_observed.commits == commits + 1);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 4);
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.pairs") == 2);
	}

	SECTION("a modification tells whether its source scans the table") {
		conn.Execute("CREATE TABLE other AS SELECT * FROM (VALUES (1), (9)) t(id)").Drain();
		auto scans = [&](const std::string &sql) {
			store_observed.source_scans_target.clear();
			conn.Execute(sql).Drain();
			return store_observed.source_scans_target;
		};
		using Answers = std::vector<bool>;
		REQUIRE(scans("DELETE FROM store.items WHERE id = NULL") == Answers {false});
		REQUIRE(scans("UPDATE store.items SET qty = 0 WHERE false") == Answers {false});
		REQUIRE(scans("UPDATE store.items SET qty = other.id FROM other WHERE items.id = other.id") == Answers {true});
		REQUIRE(scans("DELETE FROM store.items USING other WHERE items.id = other.id") == Answers {true});
		REQUIRE(scans("INSERT INTO store.items SELECT id + 10, 1 FROM other") == Answers {false});
		REQUIRE(scans("INSERT INTO store.items SELECT id + 20, 2 FROM other WHERE id IN (SELECT id - 2 FROM "
		              "store.items)") == Answers {true});
		auto merge =
		    scans("MERGE INTO store.items USING (SELECT id FROM store.items WHERE id = 2) s ON items.id = s.id "
		          "WHEN MATCHED THEN DELETE");
		REQUIRE(!merge.empty());
		REQUIRE(std::all_of(merge.begin(), merge.end(), [](bool answer) { return answer; }));
		REQUIRE(scans("DELETE FROM store.items") == Answers {true});
	}

	SECTION("a failed statement rolls back with its transaction") {
		REQUIRE_THROWS(conn.Execute("INSERT INTO store.items SELECT 100 + range, CASE WHEN range = 4000 THEN "
		                            "error('boom') ELSE range END FROM range(5000)")
		                   .Drain());
		REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items") == 3);
		REQUIRE(store_observed.live_modifications == 0);
	}
}

TEST_CASE("Stable C++API: virtual catalog tables report defaults and keys", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	REQUIRE(StoreQueryText(conn, "SELECT column_default FROM duckdb_columns() WHERE database_name = 'store' AND "
	                             "table_name = 'items' AND column_name = 'qty'") == "5");
	REQUIRE(StoreQueryText(conn, "SELECT constraint_type FROM duckdb_constraints() WHERE database_name = 'store' AND "
	                             "table_name = 'items' AND constraint_type <> 'NOT NULL'") == "PRIMARY KEY");
	// The store does not enforce the key, and DuckDB does not either.
	conn.Execute("INSERT INTO store.items VALUES (3, 1)").Drain();
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items WHERE id = 3") == 2);
}

TEST_CASE("Stable C++API: virtual catalog columns the store fills in", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	// The id is not sent, and doubled never is; RETURNING shows what the store filled in
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.serials (qty) VALUES (7) RETURNING id") == 1000);
	REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"qty"});
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.serials VALUES (DEFAULT, 8) RETURNING doubled") == 16);
	REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"qty"});
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.serials VALUES (5, 9)") == 1);
	REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"id", "qty"});
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.serials DEFAULT VALUES RETURNING id * 100 + qty") == 100205);
	REQUIRE(StoreQueryBigint(conn, "SELECT sum(doubled)::BIGINT FROM store.serials") == 20 + 14 + 16 + 18 + 10);
	REQUIRE(StoreQueryBigint(conn, "UPDATE store.serials SET qty = 50 WHERE id = 1 RETURNING doubled") == 100);
	REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO store.serials (doubled) VALUES (1)").Drain(),
	                    Catch::Matchers::Contains("generated column"));
	REQUIRE_THROWS_WITH(conn.Execute("UPDATE store.serials SET doubled = 1").Drain(),
	                    Catch::Matchers::Contains("generated column"));
	REQUIRE_THROWS_WITH(conn.Execute("UPDATE store.serials SET id = DEFAULT").Drain(),
	                    Catch::Matchers::Contains("to DEFAULT is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO store.serials VALUES (DEFAULT, 1), (3, 1)").Drain(),
	                    Catch::Matchers::Contains("Mixing DEFAULT and values"));
	REQUIRE(StoreQueryText(conn, "SELECT column_default FROM duckdb_columns() WHERE database_name = 'store' AND "
	                             "table_name = 'serials' AND column_name = 'id'")
	            .find("nextval") != std::string::npos);

	// A generated column of CREATE TABLE is handed out, and the store computes it
	conn.Execute("CREATE TABLE store.gen (a BIGINT, b BIGINT GENERATED ALWAYS AS (a * 2))").Drain();
	REQUIRE(store_observed.generated == std::vector<std::string> {"b: (a * 2)"});
	REQUIRE(StoreQueryBigint(conn, "INSERT INTO store.gen VALUES (4)") == 1);
	REQUIRE(store_observed.sunk_columns == std::vector<std::string> {"a"});
	REQUIRE(StoreQueryBigint(conn, "SELECT b FROM store.gen") == 8);
	REQUIRE(store_observed.compressions.empty());

	// The compression method a column declares is handed out
	conn.Execute("CREATE TABLE store.packed (a BIGINT USING COMPRESSION bitpacking, b VARCHAR, c VARCHAR USING "
	             "COMPRESSION uncompressed)")
	    .Drain();
	REQUIRE(store_observed.compressions == std::vector<std::string> {"a: bitpacking", "c: uncompressed"});
}

TEST_CASE("Stable C++API: virtual catalog enforces NOT NULL columns", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterStore(conn);
	conn.Execute("ATTACH 'x' AS store (TYPE vstore)").Drain();

	// The columns of a primary key are NOT NULL
	const char *statements[] = {
	    "INSERT INTO store.items VALUES (NULL, 1)",
	    "UPDATE store.items SET id = NULL WHERE id = 1",
	    "MERGE INTO store.items USING (SELECT 1 AS i) s ON id = i WHEN MATCHED THEN UPDATE SET id = NULL",
	    "INSERT INTO store.pairs VALUES (5, NULL, 1)",
	};
	for (auto statement : statements) {
		INFO(statement);
		REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(), Catch::Matchers::Contains("NOT NULL constraint failed"));
	}
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.items WHERE id IS NULL") == 0);
	REQUIRE(StoreQueryBigint(conn, "SELECT count(*) FROM store.pairs") == 3);
	// A column without NOT NULL takes a NULL
	REQUIRE(StoreQueryBigint(conn, "UPDATE store.items SET qty = NULL WHERE id = 1") == 1);
}
