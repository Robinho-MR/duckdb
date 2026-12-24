#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: VirtualCatalog. A database type implemented by deriving
// from VirtualDatabase, VirtualCatalogTransaction and the entry classes:
// attach, transactions, lookups and listings, scans, views, DDL, and what a
// database that overrides nothing optional answers.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// The objects of a virtual catalog keep their address: DuckDB refers to them by it.
static_assert(!std::is_copy_constructible<VirtualTableEntry>::value, "entries are not copyable");
static_assert(!std::is_move_constructible<VirtualTableEntry>::value, "entries are not movable");
static_assert(!std::is_move_constructible<VirtualViewEntry>::value, "entries are not movable");
static_assert(!std::is_copy_assignable<VirtualCatalogTransaction>::value, "transactions are not copyable");

// What the virtual catalog saw, latched for the test to assert on afterwards. A function DuckDB calls must not use
// REQUIRE: it would throw through the callback boundary into the engine.
struct MemObserved {
	std::string attached_name;
	std::string attached_path;
	bool attached_read_only = false;
	int64_t option_rows = -1;
	std::string user_data_tag;

	int live_databases = 0;
	int live_transactions = 0;
	int begins = 0;
	int commits = 0;
	int rollbacks = 0;
	int read_only_begins = 0;
	int lookups_in_transaction = 0;
	int auto_commit_begins = 0;
	int table_lists = 0;
	int view_lists = 0;
	int cardinality_calls = 0;

	std::vector<std::string> created_columns;
	std::vector<std::string> built_columns;
	std::vector<std::string> created_constraints;
	std::string created_view_query;
	std::vector<std::string> created_view_aliases;
	int cascade_drops = 0;

	//! Begins that received the context of a connection, and what they read through it
	int begins_with_context = 0;
	std::string begin_setting;
	int64_t begin_start_time = 0;
	std::string commit_setting;
	std::string rollback_setting;
	int detaches = 0;
	bool fail_detach = false;
	int checkpoints = 0;
	int forced_checkpoints = 0;
	bool fail_checkpoint = false;
	int size_requests = 0;
	//! Size requests that ran in a transaction the database began
	int sizes_in_transaction = 0;
	std::vector<std::string> alterations;
	std::vector<std::string> comments;
	std::vector<std::string> option_names;
	std::string created_sql;
	int pushdowns = 0;
	bool claim_pushdown = false;
	std::string pushdown_function = "range";
	bool pushdown_in_transaction = false;
	std::string pushdown_query;
	std::vector<std::string> pushdown_columns;
	VirtualDatabase::QueryPushdownInput::Kind pushdown_kind = VirtualDatabase::QueryPushdownInput::Kind::QUERY;
	std::string pushdown_sql;
	std::vector<std::string> created_indexes;
	std::vector<std::string> dropped_indexes;
	//! Whether the connection was connected to the database "mem" when its last query ended
	bool connected_at_query_end = false;
	//! Whether the statement of the last table or view drop named a view
	bool last_drop_requested_view = false;
};
MemObserved observed;

//! Records at the end of each query of its connection whether the connection is CONNECT-ed to "mem"
class ConnectedRecorder final : public ContextState {
public:
	void OnQueryEnd(Context &context, std::optional<std::string_view>) override {
		observed.connected_at_query_end = VirtualCatalog::FindConnectedDatabase(context, "vmem") != nullptr;
	}
};

struct MemUserData {
	std::string tag;
};

int64_t QueryBigint(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.IsValid(0));
	return view.Data<int64_t>()[view.SelAt(0)];
}

std::string QueryString(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	return chunk.GetVector(0).GetValue(0).ToText();
}

// --- The scan function: every column is BIGINT, and column c of row r carries base + r + c. ---

struct MemScanData {
	int64_t base = 0;
	int64_t count = 0;

	bool operator==(const MemScanData &other) const {
		return base == other.base && count == other.count;
	}
};
struct MemScanGlobal {
	int64_t position = 0;
};

constexpr int64_t MEM_BATCH_ROWS = 2;

void MemScanInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<MemScanGlobal>();
}

void MemScanExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<MemScanData>();
	auto &global = input.GetGlobalState<MemScanGlobal>();

	auto chunk = input.GetOutputChunk();
	auto produced = bind.count - global.position;
	if (produced > MEM_BATCH_ROWS) {
		produced = MEM_BATCH_ROWS;
	}
	if (produced > 0) {
		for (idx_t c = 0; c < chunk.GetVectorCount(); c++) {
			auto *out = chunk.GetVector(c).GetDataMutable<int64_t>();
			for (int64_t i = 0; i < produced; i++) {
				out[i] = bind.base + global.position + i + static_cast<int64_t>(c);
			}
		}
	}
	global.position += produced;
	chunk.GetVector(0).SetSize(static_cast<idx_t>(produced));
}

// --- The implementation ---

class MemDatabase;

class MemTransaction final : public VirtualCatalogTransaction {
public:
	MemTransaction() {
		observed.live_transactions++;
	}
	~MemTransaction() override {
		observed.live_transactions--;
	}

	void Commit(Context &context) override {
		observed.commits++;
		observed.commit_setting = context.GetConfig().GetOption("max_execution_time").value.ToText();
	}
	void Rollback(Context &context) override {
		observed.rollbacks++;
		observed.rollback_setting = context.GetConfig().GetOption("max_execution_time").value.ToText();
	}

	int lookups = 0;
};

class MemTable final : public VirtualTableEntry {
public:
	MemTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info, int64_t base, int64_t rows)
	    : VirtualTableEntry(schema, info), base(base), rows(rows) {
	}

	void BindScan(ScanBindInput &input) override {
		// The transaction arrives as the class of the implementation.
		input.GetTransaction().Cast<MemTransaction>().lookups++;
		input.SetBindData<MemScanData>(MemScanData {base, rows});
		input.SetCardinality(static_cast<idx_t>(rows), true);
	}

	//! The tables without rows report none
	std::optional<idx_t> GetCardinality(CardinalityInput &input) override {
		// The transaction arrives as the class of the implementation.
		auto &transaction = input.GetTransaction().Cast<MemTransaction>();
		(void)transaction;
		observed.cardinality_calls++;
		if (rows == 0) {
			return std::nullopt;
		}
		return static_cast<idx_t>(rows);
	}

	int64_t base;
	int64_t rows;
};

//! DuckDB may list the tables of a schema on several threads at once
void CountList(int &count) {
	static std::mutex lock;
	std::lock_guard<std::mutex> guard(lock);
	count++;
}

class MemSchema final : public VirtualSchemaEntry {
public:
	MemSchema(MemDatabase &database, std::string_view name);

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		observed.lookups_in_transaction = ++input.GetTransaction().Cast<MemTransaction>().lookups;
		auto name = std::string(input.GetName());
		if (name == "broken") {
			throw InvalidInputException("the mem schema refused to look");
		}
		auto table = tables.find(name);
		if (table != tables.end()) {
			return table->second.get();
		}
		auto view = views.find(name);
		if (view != views.end()) {
			return view->second.get();
		}
		return nullptr;
	}

	void ListTables(TableListInput &input) override {
		// A listing of tables also lists the views; a listing of views needs no tables.
		if (input.GetKind() == TableListInput::Kind::TABLE) {
			CountList(observed.table_lists);
			for (auto &table : tables) {
				input.Add(*table.second);
			}
		} else {
			CountList(observed.view_lists);
		}
		for (auto &view : views) {
			input.Add(*view.second);
		}
	}

	VirtualTableEntry &CreateTable(TableCreateInput &input) override;
	VirtualViewEntry &CreateView(ViewCreateInput &input) override;
	void DropTable(VirtualTableEntry &table, TableDropInput &input) override;
	void DropView(VirtualViewEntry &view, ViewDropInput &input) override;
	void AlterTable(VirtualTableEntry &table, TableAlterInput &input) override;
	void SetComment(VirtualCatalogEntry &entry, CommentInput &input) override;

	VirtualIndexEntry *FindIndex(IndexFindInput &input) override {
		auto index = indexes.find(std::string(input.GetName()));
		return index == indexes.end() ? nullptr : index->second.get();
	}
	void ListIndexes(IndexListInput &input) override {
		for (auto &index : indexes) {
			input.Add(*index.second);
		}
	}
	VirtualIndexEntry *CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) override;
	void DropIndex(VirtualIndexEntry &index, IndexDropInput &input) override;

	MemDatabase &mem;
	std::map<std::string, std::unique_ptr<MemTable>> tables;
	std::map<std::string, std::unique_ptr<VirtualViewEntry>> views;
	std::map<std::string, std::unique_ptr<VirtualIndexEntry>> indexes;
};

class MemDatabase final : public VirtualDatabase {
public:
	explicit MemDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())) {
		observed.attached_name = std::string(input.GetName());
		observed.attached_path = std::string(input.GetPath());
		observed.attached_read_only = input.IsReadOnly();
		observed.user_data_tag = input.GetUserData<MemUserData>().tag;
		observed.option_names.clear();
		for (auto option_name : input.GetOptionNames()) {
			observed.option_names.emplace_back(option_name);
		}

		auto &factory = input.GetContext().GetFactory();
		int64_t rows = 3;
		auto option = input.GetOption("rows");
		if (option) {
			rows = option->Cast(factory, factory.ParseType("BIGINT")).Get<int64_t>();
			observed.option_rows = rows;
		}
		if (rows > 1000) {
			throw InvalidInputException("the mem database holds at most 1000 rows");
		}
		auto default_schema = input.GetOption("default_schema");
		if (default_schema) {
			input.SetDefaultSchema(default_schema->ToText());
		}
		// A database attached at a snapshot cannot be written to
		auto snapshot = input.GetOption("snapshot");
		if (snapshot) {
			input.SetReadOnly();
		}
		auto reported_path = input.GetOption("reported_path");
		if (reported_path) {
			input.SetPath(reported_path->ToText());
		}
		auto pushdown = input.GetOption("pushdown");
		if (pushdown && pushdown->ToText() == "true") {
			input.EnableQueryPushdown();
		}
		if (pushdown && pushdown->ToText() == "statements") {
			input.EnableStatementPushdown();
		}
		if (pushdown && pushdown->ToText() == "connect") {
			input.EnableConnect();
		}

		auto main = std::make_unique<MemSchema>(*this, "main");

		VirtualTableInfo numbers("numbers");
		numbers.AddColumn("value", factory.ParseType("BIGINT")).SetScanFunction(scan);
		numbers.SetColumnDefault(0, "5").AddConstraint("PRIMARY KEY (value)");
		numbers.SetComment("some numbers").SetColumnComment(0, "the value");
		main->tables["numbers"] = std::make_unique<MemTable>(*main, numbers, 10, rows);

		VirtualTableInfo pairs("pairs");
		pairs.AddColumn("a", factory.ParseType("BIGINT")).AddColumn("b", factory.ParseType("BIGINT"));
		pairs.SetScanFunction(scan);
		main->tables["pairs"] = std::make_unique<MemTable>(*main, pairs, 100, rows);

		// A table without a scan function, as a plain VirtualTableEntry would be.
		VirtualTableInfo opaque("opaque");
		opaque.AddColumn("value", factory.ParseType("BIGINT"));
		main->tables["opaque"] = std::make_unique<MemTable>(*main, opaque, 0, 0);

		auto check = input.GetOption("check");
		if (check) {
			VirtualTableInfo checked("checked");
			checked.AddColumn("value", factory.ParseType("BIGINT")).SetScanFunction(scan);
			checked.AddConstraint(check->ToText());
			main->tables["checked"] = std::make_unique<MemTable>(*main, checked, 10, rows);
		}

		VirtualViewInfo doubled("doubled", "SELECT value * 2 AS twice FROM numbers");
		doubled.SetComment("twice the numbers");
		main->views["doubled"] = std::make_unique<VirtualViewEntry>(*main, doubled);

		auto renamed = VirtualViewInfo::FromSQL("CREATE VIEW renamed (first) AS SELECT a FROM pairs");
		main->views["renamed"] = std::make_unique<VirtualViewEntry>(*main, renamed);

		schemas["main"] = std::move(main);
		// Counted once constructed: a constructor that throws has no destructor to count it down again.
		observed.live_databases++;
	}

	~MemDatabase() override {
		observed.live_databases--;
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetInitGlobalCallback(MemScanInitGlobal).SetExecCallback(MemScanExec);
		return function;
	}

	void PushdownQuery(QueryPushdownInput &input) override {
		observed.pushdowns++;
		observed.pushdown_kind = input.GetKind();
		observed.pushdown_in_transaction = observed.pushdown_kind != QueryPushdownInput::Kind::CONNECT &&
		                                   dynamic_cast<MemTransaction *>(&input.GetTransaction()) != nullptr;
		observed.pushdown_sql = std::string(input.GetSQL());
		if (observed.pushdown_kind == QueryPushdownInput::Kind::CONNECT) {
			REQUIRE(VirtualCatalog::FindConnectedDatabase(input.GetContext(), "vmem") == this);
			input.GetContext().GetOrCreateState<ConnectedRecorder>("connected_recorder",
			                                                       [](Context &) { return new ConnectedRecorder(); });
		}
		observed.pushdown_query.clear();
		if (observed.pushdown_kind == QueryPushdownInput::Kind::QUERY) {
			observed.pushdown_query = std::string(input.GetQuery());
		} else {
			REQUIRE_THROWS_WITH(input.GetQuery(), Catch::Matchers::Contains("get_sql"));
		}
		observed.pushdown_columns.clear();
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			observed.pushdown_columns.push_back(std::string(input.GetColumnName(i)) + " " +
			                                    input.GetColumnType(i).ToText());
		}
		if (observed.claim_pushdown) {
			input.SetFunctionName(observed.pushdown_function);
			auto argument = observed.pushdown_function == "range" ? int64_t {7} : int64_t(input.GetColumnCount());
			input.AddArgument(Value::Create(input.GetContext().GetFactory(), argument));
		}
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &input) override {
		observed.begins++;
		if (input.IsReadOnly()) {
			observed.read_only_begins++;
		}
		if (input.IsAutoCommit()) {
			observed.auto_commit_begins++;
		}
		auto context = input.GetContext();
		if (context) {
			observed.begins_with_context++;
			observed.begin_setting = context->GetConfig().GetOption("max_execution_time").value.ToText();
		}
		observed.begin_start_time = input.GetStartTime().micros;
		return std::make_unique<MemTransaction>();
	}

	void OnDetach(Context &) override {
		observed.detaches++;
		if (observed.fail_detach) {
			throw InvalidInputException("the mem database refused to detach");
		}
	}

	void Checkpoint(Context &, bool force) override {
		observed.checkpoints++;
		if (force) {
			observed.forced_checkpoints++;
		}
		if (observed.fail_checkpoint) {
			throw InvalidInputException("the mem database refused to checkpoint");
		}
	}

	uint64_t GetDatabaseSize(DatabaseSizeInput &input) override {
		observed.size_requests++;
		// The transaction arrives as the class of the implementation.
		if (input.GetTransaction().Cast<MemTransaction>().lookups >= 0) {
			observed.sizes_in_transaction++;
		}
		return 1536;
	}

	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		auto schema = schemas.find(std::string(input.GetName()));
		return schema == schemas.end() ? nullptr : schema->second.get();
	}

	void ListSchemas(SchemaListInput &input) override {
		for (auto &schema : schemas) {
			input.Add(*schema.second);
		}
	}

	VirtualSchemaEntry &CreateSchema(SchemaCreateInput &input) override {
		auto name = std::string(input.GetName());
		auto &slot = schemas[name];
		slot = std::make_unique<MemSchema>(*this, name);
		return *slot;
	}

	void DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) override {
		if (input.IsCascade()) {
			observed.cascade_drops++;
		}
		auto entry = schemas.find(std::string(schema.GetName()));
		dropped_schemas.push_back(std::move(entry->second));
		schemas.erase(entry);
	}

	VirtualScanFunction scan;
	std::map<std::string, std::unique_ptr<MemSchema>> schemas;
	// Dropped entries outlive the transactions that may still use them: kept until the database is detached.
	std::vector<std::unique_ptr<MemSchema>> dropped_schemas;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> dropped_entries;
};

MemSchema::MemSchema(MemDatabase &database, std::string_view name) : VirtualSchemaEntry(database, name), mem(database) {
}

VirtualTableEntry &MemSchema::CreateTable(TableCreateInput &input) {
	auto name = std::string(input.GetName());
	VirtualTableInfo info(name);
	observed.created_columns.clear();
	observed.created_constraints.clear();
	observed.created_sql = std::string(input.GetSQL());
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto column = std::string(input.GetColumnName(i)) + " " + input.GetColumnType(i).ToText();
		if (input.IsColumnNotNull(i)) {
			column += " NOT NULL";
		}
		auto column_default = input.GetColumnDefault(i);
		if (column_default) {
			column += " DEFAULT " + std::string(*column_default);
		}
		observed.created_columns.push_back(column);
		info.AddColumn(std::string(input.GetColumnName(i)), input.GetColumnType(i));
		if (input.IsColumnNotNull(i)) {
			info.SetColumnNotNull(i);
		}
	}
	for (idx_t i = 0; i < input.GetConstraintCount(); i++) {
		observed.created_constraints.emplace_back(input.GetConstraint(i));
	}
	info.SetScanFunction(mem.scan);
	// Created tables are empty: the scan function only writes BIGINT.
	auto &slot = tables[name];
	slot = std::make_unique<MemTable>(*this, info, 0, 0);
	// What the table that was built reports about itself.
	observed.built_columns.clear();
	for (idx_t i = 0; i < slot->GetColumnCount(); i++) {
		auto column = std::string(slot->GetColumnName(i)) + " " + slot->GetColumnType(i).ToText();
		if (slot->IsColumnNotNull(i)) {
			column += " NOT NULL";
		}
		observed.built_columns.push_back(column);
	}
	return *slot;
}

VirtualViewEntry &MemSchema::CreateView(ViewCreateInput &input) {
	auto name = std::string(input.GetName());
	observed.created_view_query = std::string(input.GetQuery());
	observed.created_view_aliases.clear();
	VirtualViewInfo info(name, std::string(input.GetQuery()));
	for (idx_t i = 0; i < input.GetColumnAliasCount(); i++) {
		observed.created_view_aliases.emplace_back(input.GetColumnAlias(i));
		info.AddColumnAlias(std::string(input.GetColumnAlias(i)));
	}
	auto &slot = views[name];
	slot = std::make_unique<VirtualViewEntry>(*this, info);
	return *slot;
}

void MemSchema::DropTable(VirtualTableEntry &table, TableDropInput &input) {
	observed.last_drop_requested_view = input.GetRequestedKind() == TableDropInput::Kind::VIEW;
	if (observed.last_drop_requested_view) {
		throw InvalidInputException("mem: " + std::string(table.GetName()) + " is not a view");
	}
	if (input.IsCascade()) {
		observed.cascade_drops++;
	}
	auto entry = tables.find(std::string(table.GetName()));
	mem.dropped_entries.push_back(std::move(entry->second));
	tables.erase(entry);
}

void MemSchema::DropView(VirtualViewEntry &view, ViewDropInput &input) {
	observed.last_drop_requested_view = input.GetRequestedKind() == ViewDropInput::Kind::VIEW;
	if (!observed.last_drop_requested_view) {
		throw InvalidInputException("mem: " + std::string(view.GetName()) + " is not a table");
	}
	auto entry = views.find(std::string(view.GetName()));
	mem.dropped_entries.push_back(std::move(entry->second));
	views.erase(entry);
}

//! Builds the table anew as it is after the alteration; the old entry lives on for the transactions using it
void MemSchema::AlterTable(VirtualTableEntry &table, TableAlterInput &input) {
	auto &old_table = static_cast<MemTable &>(table);
	auto table_name = std::string(table.GetName());
	std::string column_name;
	std::string new_name;
	auto kind = input.GetKind();
	if (kind == Alteration::RENAME_COLUMN || kind == Alteration::DROP_COLUMN) {
		column_name = std::string(input.GetColumnName());
	}
	if (kind == Alteration::RENAME_TABLE || kind == Alteration::RENAME_COLUMN || kind == Alteration::ADD_COLUMN ||
	    kind == Alteration::ADD_FIELD || kind == Alteration::RENAME_FIELD) {
		new_name = std::string(input.GetNewName());
	}
	std::string record;
	if ((kind == Alteration::ADD_COLUMN || kind == Alteration::DROP_COLUMN || kind == Alteration::ADD_FIELD ||
	     kind == Alteration::DROP_FIELD) &&
	    input.GetIfExists()) {
		// only a catalog that validates alterations is asked for one its clause makes a no-op
		record = "if exists: ";
	}
	switch (kind) {
	case Alteration::RENAME_TABLE:
		record = "rename " + table_name + " to " + new_name;
		break;
	case Alteration::RENAME_COLUMN:
		record = "rename column " + column_name + " to " + new_name;
		break;
	case Alteration::ADD_COLUMN: {
		record += "add " + new_name + " " + input.GetColumnType().ToText();
		auto column_default = input.GetColumnDefault();
		if (column_default) {
			record += " default " + std::string(*column_default);
		}
		break;
	}
	case Alteration::DROP_COLUMN:
		record += "drop " + column_name;
		break;
	default: {
		// Recorded only: the table stays as it is
		std::string path;
		if (kind != Alteration::SET_PARTITIONED_BY && kind != Alteration::SET_SORTED_BY) {
			for (auto name : input.GetColumnPath()) {
				path += (path.empty() ? "" : ".") + std::string(name);
			}
		}
		switch (kind) {
		case Alteration::SET_COLUMN_TYPE: {
			record = "set type " + path + " " + input.GetColumnType().ToText();
			auto using_expression = input.GetUsingExpression();
			if (using_expression) {
				record += " using " + std::string(*using_expression);
			}
			break;
		}
		case Alteration::SET_COLUMN_DEFAULT: {
			auto column_default = input.GetColumnDefault();
			record = "set default " + path + " " + (column_default ? std::string(*column_default) : "none");
			break;
		}
		case Alteration::SET_COLUMN_NOT_NULL:
			record = "set not null " + path;
			break;
		case Alteration::DROP_COLUMN_NOT_NULL:
			record = "drop not null " + path;
			break;
		case Alteration::ADD_FIELD:
			record += "add field " + path + " " + new_name + " " + input.GetColumnType().ToText();
			break;
		case Alteration::DROP_FIELD:
			record += "drop field " + path;
			break;
		case Alteration::RENAME_FIELD:
			record = "rename field " + path + " to " + new_name;
			break;
		default: {
			record = kind == Alteration::SET_PARTITIONED_BY ? "partition by" : "sort by";
			for (auto key : input.GetKeys()) {
				record += " " + std::string(key);
			}
			break;
		}
		}
		observed.alterations.push_back(record);
		return;
	}
	}
	observed.alterations.push_back(record);

	VirtualTableInfo info(kind == Alteration::RENAME_TABLE ? new_name : table_name);
	for (idx_t i = 0; i < table.GetColumnCount(); i++) {
		auto name = std::string(table.GetColumnName(i));
		if (kind == Alteration::DROP_COLUMN && name == column_name) {
			continue;
		}
		info.AddColumn(kind == Alteration::RENAME_COLUMN && name == column_name ? new_name : name,
		               table.GetColumnType(i));
	}
	if (kind == Alteration::ADD_COLUMN) {
		info.AddColumn(new_name, input.GetColumnType());
	}
	info.SetScanFunction(mem.scan);
	auto altered = std::make_unique<MemTable>(*this, info, old_table.base, old_table.rows);
	auto entry = tables.find(table_name);
	mem.dropped_entries.push_back(std::move(entry->second));
	tables.erase(entry);
	tables[std::string(altered->GetName())] = std::move(altered);
}

//! Records the comment with the one the entry had; the view `renamed` is rebuilt with it
void MemSchema::SetComment(VirtualCatalogEntry &entry, CommentInput &input) {
	auto column = input.GetColumnName();
	auto comment = input.GetComment();
	std::optional<std::string_view> old;
	auto table = tables.find(std::string(entry.GetName()));
	if (table != tables.end() && table->second.get() == &entry) {
		if (column) {
			for (idx_t i = 0; i < table->second->GetColumnCount(); i++) {
				if (table->second->GetColumnName(i) == *column) {
					old = table->second->GetColumnComment(i);
				}
			}
		} else {
			old = table->second->GetComment();
		}
	} else if (!column) {
		old = static_cast<VirtualViewEntry &>(entry).GetComment();
	}
	observed.comments.push_back(std::string(entry.GetName()) + "." + (column ? std::string(*column) : "") + ": " +
	                            (old ? std::string(*old) : "none") + " -> " +
	                            (comment ? std::string(*comment) : "none"));
	if (entry.GetName() != "renamed") {
		return;
	}
	auto info = VirtualViewInfo::FromSQL("CREATE VIEW renamed (first) AS SELECT a FROM pairs");
	if (column && comment) {
		info.SetColumnComment(std::string(*column), std::string(*comment));
	} else if (comment) {
		info.SetComment(std::string(*comment));
	}
	auto &slot = views["renamed"];
	mem.dropped_entries.push_back(std::move(slot));
	slot = std::make_unique<VirtualViewEntry>(*this, info);
}

//! Records the index and builds its entry from the CREATE INDEX statement the store would run
VirtualIndexEntry *MemSchema::CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) {
	auto name = std::string(input.GetName());
	std::string expressions;
	for (idx_t i = 0; i < input.GetExpressionCount(); i++) {
		expressions += (i ? ", " : "") + std::string(input.GetExpression(i));
	}
	auto sql = std::string("CREATE ") + (input.IsUnique() ? "UNIQUE " : "") + "INDEX " + name + " ON " +
	           std::string(table.GetName()) + "(" + expressions + ")";
	observed.created_indexes.push_back(sql);
	auto &slot = indexes[name];
	slot = std::make_unique<VirtualIndexEntry>(table, sql);
	return slot.get();
}

void MemSchema::DropIndex(VirtualIndexEntry &index, IndexDropInput &) {
	observed.dropped_indexes.emplace_back(index.GetName());
	auto entry = indexes.find(std::string(index.GetName()));
	mem.dropped_entries.push_back(std::move(entry->second));
	indexes.erase(entry);
}

void RegisterMem(Connection &conn, bool validates_alterations = false, bool validates_drop_kinds = false) {
	observed = MemObserved();
	auto catalog = VirtualCatalog::Create<MemDatabase>(conn.GetFactory(), "vmem");
	catalog.SetUserData<MemUserData>(MemUserData {"shared"});
	if (validates_alterations) {
		catalog.SetValidatesAlterations(true);
	}
	if (validates_drop_kinds) {
		catalog.SetValidatesDropKinds(true);
	}
	conn.Register(catalog);
}

// --- A database that implements only what it must ---

class BareSchema final : public VirtualSchemaEntry {
public:
	BareSchema(VirtualDatabase &database, Factory &factory) : VirtualSchemaEntry(database, "main") {
		VirtualTableInfo info("plain");
		info.AddColumn("value", factory.ParseType("BIGINT"));
		plain = std::make_unique<VirtualTableEntry>(*this, info);
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		return input.GetName() == "plain" ? plain.get() : nullptr;
	}
	void ListTables(TableListInput &input) override {
		input.Add(*plain);
	}

	std::unique_ptr<VirtualTableEntry> plain;
};

class BareTransaction final : public VirtualCatalogTransaction {
public:
	void Commit(Context &) override {
	}
	void Rollback(Context &) override {
	}
};

class BareDatabase final : public VirtualDatabase {
public:
	explicit BareDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), main(*this, input.GetContext().GetFactory()) {
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<BareTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
		// A schema added twice is listed once.
		input.Add(main);
	}

	BareSchema main;
};

// --- A database whose readable table carries the constraint the ATTACH options give ---

// Reads the rows 1 and 2, whatever the transaction.
class ConstrainedTable final : public VirtualTableEntry {
public:
	ConstrainedTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info) : VirtualTableEntry(schema, info) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<MemScanData>(MemScanData {1, 2});
		input.SetCardinality(2, true);
	}
};

class ConstrainedSchema final : public VirtualSchemaEntry {
public:
	ConstrainedSchema(VirtualDatabase &database, std::string_view name) : VirtualSchemaEntry(database, name) {
	}

	// Adds the table (column BIGINT) with the constraints, which are separated by semicolons
	void AddTable(Factory &factory, VirtualScanFunction &scan, const std::string &table_name, const std::string &column,
	              const std::string &constraints) {
		VirtualTableInfo info(table_name);
		info.AddColumn(column, factory.ParseType("BIGINT")).SetScanFunction(scan);
		std::string::size_type start = 0;
		while (start < constraints.size()) {
			auto end = constraints.find(';', start);
			end = end == std::string::npos ? constraints.size() : end;
			info.AddConstraint(constraints.substr(start, end - start));
			start = end + 1;
		}
		tables.push_back(std::make_unique<ConstrainedTable>(*this, info));
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		for (auto &table : tables) {
			if (table->GetName() == input.GetName()) {
				return table.get();
			}
		}
		return nullptr;
	}
	void ListTables(TableListInput &input) override {
		for (auto &table : tables) {
			input.Add(*table);
		}
	}

	std::vector<std::unique_ptr<VirtualTableEntry>> tables;
};

// Schema main holds t (value BIGINT) with the constraints of the option constraint, and other (id BIGINT) with those
// of the option other if it is given; schema s2 holds other (id BIGINT) with those of the option s2_other.
class ConstrainedDatabase final : public VirtualDatabase {
public:
	explicit ConstrainedDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MemDatabase::MakeScan(input.GetContext().GetFactory())),
	      main(*this, "main"), s2(*this, "s2") {
		auto &factory = input.GetContext().GetFactory();
		main.AddTable(factory, scan, "t", "value", input.GetOption("constraint")->ToText());
		auto other = input.GetOption("other");
		if (other) {
			main.AddTable(factory, scan, "other", "id", other->ToText());
		}
		auto s2_other = input.GetOption("s2_other");
		s2.AddTable(factory, scan, "other", "id", s2_other ? s2_other->ToText() : std::string());
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<BareTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		if (input.GetName() == "main") {
			return &main;
		}
		return input.GetName() == "s2" ? &s2 : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
		input.Add(s2);
	}

	VirtualScanFunction scan;
	ConstrainedSchema main;
	ConstrainedSchema s2;
};

// --- A database whose table events exists at the versions 1 to 3: version n has n rows, starting at 100 * n ---

struct VersionedObserved {
	std::string schema_unit;
	std::string table_unit;
	std::string table_value;
	int finds_without_at_clause = 0;
};
VersionedObserved versioned_observed;

class VersionedSchema final : public VirtualSchemaEntry {
public:
	VersionedSchema(VirtualDatabase &database, Factory &factory, VirtualScanFunction &scan)
	    : VirtualSchemaEntry(database, "main") {
		for (int64_t version = 1; version <= 3; version++) {
			VirtualTableInfo info("events");
			info.AddColumn("value", factory.ParseType("BIGINT")).SetScanFunction(scan);
			versions[version] = std::make_unique<MemTable>(*this, info, 100 * version, version);
		}
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		if (input.GetName() != "events") {
			return nullptr;
		}
		auto at_clause = input.GetAtClause();
		if (!at_clause) {
			versioned_observed.finds_without_at_clause++;
			return versions[3].get();
		}
		auto unit = std::string(at_clause->GetUnit());
		versioned_observed.table_unit = unit;
		versioned_observed.table_value = at_clause->GetValue().ToText();
		// Each version is an object of its own
		if (unit == "VERSION") {
			auto version = std::stoll(versioned_observed.table_value);
			auto entry = versions.find(version);
			if (entry == versions.end()) {
				throw InvalidInputException("events has no version " + versioned_observed.table_value);
			}
			return entry->second.get();
		}
		if (unit == "TIMESTAMP") {
			return versions[2].get();
		}
		throw InvalidInputException("unsupported unit " + unit);
	}
	void ListTables(TableListInput &input) override {
		input.Add(*versions[3]);
	}

	std::map<int64_t, std::unique_ptr<MemTable>> versions;
};

class VersionedDatabase final : public VirtualDatabase {
public:
	explicit VersionedDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MemDatabase::MakeScan(input.GetContext().GetFactory())),
	      main(*this, input.GetContext().GetFactory(), scan) {
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<MemTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		auto at_clause = input.GetAtClause();
		if (at_clause) {
			versioned_observed.schema_unit = std::string(at_clause->GetUnit());
		}
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	VersionedSchema main;
};

// --- A database whose schemas nest: main holds a, which holds b; each schema has a table t with one row per level ---

class TreeSchema final : public VirtualSchemaEntry {
public:
	TreeSchema(VirtualDatabase &database, VirtualScanFunction &scan, Factory &factory, std::string_view name)
	    : VirtualSchemaEntry(database, name), level(1) {
		AddTable(scan, factory);
	}
	TreeSchema(TreeSchema &parent, VirtualScanFunction &scan, Factory &factory, std::string_view name)
	    : VirtualSchemaEntry(parent, name), level(parent.level + 1) {
		AddTable(scan, factory);
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		return input.GetName() == "t" ? table.get() : nullptr;
	}
	void ListTables(TableListInput &input) override {
		input.Add(*table);
	}
	//! Adds this schema and every schema nested in it
	void AddTree(VirtualDatabase::SchemaListInput &input) {
		input.Add(*this);
		for (auto &child : children) {
			child.second->AddTree(input);
		}
	}

	int64_t level;
	std::map<std::string, std::unique_ptr<TreeSchema>> children;
	std::unique_ptr<MemTable> table;

private:
	void AddTable(VirtualScanFunction &scan, Factory &factory) {
		VirtualTableInfo info("t");
		info.AddColumn("value", factory.ParseType("BIGINT")).SetScanFunction(scan);
		table = std::make_unique<MemTable>(*this, info, 0, level);
	}
};

struct TreeObserved {
	std::vector<std::string> finds;
	std::string created_parent;
};
TreeObserved tree_observed;

class TreeDatabase final : public VirtualDatabase {
public:
	explicit TreeDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MemDatabase::MakeScan(input.GetContext().GetFactory())) {
		auto &factory = input.GetContext().GetFactory();
		main = std::make_unique<TreeSchema>(*this, scan, factory, "main");
		auto a = std::make_unique<TreeSchema>(*main, scan, factory, "a");
		a->children["b"] = std::make_unique<TreeSchema>(*a, scan, factory, "b");
		main->children["a"] = std::move(a);
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<MemTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		auto parent = static_cast<TreeSchema *>(input.GetParent());
		auto name = std::string(input.GetName());
		tree_observed.finds.push_back((parent ? std::string(parent->GetName()) + "." : std::string()) + name);
		if (!parent) {
			return name == "main" ? main.get() : nullptr;
		}
		auto entry = parent->children.find(name);
		return entry == parent->children.end() ? nullptr : entry->second.get();
	}
	void ListSchemas(SchemaListInput &input) override {
		main->AddTree(input);
	}
	VirtualSchemaEntry &CreateSchema(SchemaCreateInput &input) override {
		auto parent = static_cast<TreeSchema *>(input.GetParent());
		if (!parent) {
			throw InvalidInputException("the tree has a single root");
		}
		tree_observed.created_parent = std::string(parent->GetName());
		auto name = std::string(input.GetName());
		auto &factory = input.GetContext().GetFactory();
		auto &schema = parent->children[name];
		schema = std::make_unique<TreeSchema>(*parent, scan, factory, name);
		return *schema;
	}
	void DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &) override {
		auto parent = static_cast<TreeSchema *>(schema.GetParent());
		auto entry = parent->children.find(std::string(schema.GetName()));
		// Kept alive: the transaction dropping it may still use it
		dropped.push_back(std::move(entry->second));
		parent->children.erase(entry);
	}

	VirtualScanFunction scan;
	std::unique_ptr<TreeSchema> main;
	std::vector<std::unique_ptr<TreeSchema>> dropped;
};

} // namespace

TEST_CASE("Stable C++API: virtual catalog attaches and scans", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);

	conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5)").Drain();
	REQUIRE(observed.live_databases == 1);
	REQUIRE(observed.attached_name == "mem");
	REQUIRE(observed.attached_path == "somewhere");
	REQUIRE_FALSE(observed.attached_read_only);
	REQUIRE(observed.option_rows == 5);
	REQUIRE(observed.user_data_tag == "shared");

	SECTION("tables are read through the scan function") {
		// 10 + 11 + 12 + 13 + 14
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM mem.main.numbers") == 60);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 5);
		// column c of row r carries base + r + c
		REQUIRE(QueryBigint(conn, "SELECT sum(b - a)::BIGINT FROM mem.main.pairs") == 5);
		REQUIRE(QueryBigint(conn, "SELECT min(a) FROM mem.main.pairs") == 100);
	}

	SECTION("views bind against the tables of their schema") {
		REQUIRE(QueryBigint(conn, "SELECT sum(twice)::BIGINT FROM mem.main.doubled") == 120);
		REQUIRE(QueryBigint(conn, "SELECT sum(first)::BIGINT FROM mem.main.renamed") == 510);
	}

	SECTION("schemas, tables and views are listed") {
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'mem'") == 1);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem'") == 3);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_views() WHERE database_name = 'mem'") == 2);
	}

	SECTION("a table without a scan function cannot be read") {
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM mem.main.opaque").Drain(),
		                    Catch::Matchers::Contains("has no scan"));
	}

	SECTION("what a function throws is the error of the statement") {
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM mem.main.broken").Drain(),
		                    Catch::Matchers::Contains("the mem schema refused to look"));
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM mem.main.missing").Drain(),
		                    Catch::Matchers::Contains("does not exist"));
	}

	SECTION("detaching destroys the database") {
		conn.Execute("DETACH mem").Drain();
		REQUIRE(observed.live_databases == 0);
		REQUIRE(observed.live_transactions == 0);
	}
}

TEST_CASE("Stable C++API: virtual catalog attach failures", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);

	// The constructor throws: nothing is attached, and the half-built database is gone.
	REQUIRE_THROWS_WITH(conn.Execute("ATTACH 'x' AS bad (TYPE vmem, rows 5000)").Drain(),
	                    Catch::Matchers::Contains("holds at most 1000 rows"));
	REQUIRE(observed.live_databases == 0);

	// An option the constructor never asked for.
	REQUIRE_THROWS_WITH(conn.Execute("ATTACH 'x' AS bad (TYPE vmem, colour 'red')").Drain(),
	                    Catch::Matchers::Contains("colour"));
	REQUIRE(observed.live_databases == 0);

	// An option that was not given has no value.
	observed.option_rows = -1;
	conn.Execute("ATTACH 'x' AS ro (TYPE vmem, READ_ONLY)").Drain();
	REQUIRE(observed.attached_read_only);
	REQUIRE(observed.option_rows == -1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM ro.numbers") == 3);

	// A database names its default schema: the one a name without a schema refers to.
	conn.Execute("ATTACH 'x' AS other (TYPE vmem, default_schema 'extra')").Drain();
	conn.Execute("CREATE SCHEMA other.extra").Drain();
	conn.Execute("CREATE TABLE other.extra.only_here (i BIGINT)").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM other.only_here") == 0);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM other.numbers").Drain(),
	                    Catch::Matchers::Contains("does not exist"));
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM other.main.numbers") == 3);

	// The name is taken once registered.
	auto again = VirtualCatalog::Create<MemDatabase>(conn.GetFactory(), "vmem");
	REQUIRE_THROWS_AS(conn.Register(again), Exception);
}

TEST_CASE("Stable C++API: virtual catalog transactions", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	auto begins = observed.begins;
	auto commits = observed.commits;
	auto rollbacks = observed.rollbacks;

	conn.Execute("BEGIN").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.pairs") == 3);
	// Both statements ran in the one transaction: its object counted their lookups and binds.
	REQUIRE(observed.begins == begins + 1);
	REQUIRE(observed.lookups_in_transaction >= 3);
	REQUIRE(observed.live_transactions == 1);
	conn.Execute("COMMIT").Drain();
	REQUIRE(observed.commits == commits + 1);
	REQUIRE(observed.live_transactions == 0);

	conn.Execute("BEGIN").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	conn.Execute("ROLLBACK").Drain();
	REQUIRE(observed.rollbacks == rollbacks + 1);
	REQUIRE(observed.live_transactions == 0);

	auto read_only = observed.read_only_begins;
	conn.Execute("BEGIN TRANSACTION READ ONLY").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	conn.Execute("COMMIT").Drain();
	REQUIRE(observed.read_only_begins == read_only + 1);

	// A statement outside BEGIN commits automatically, an explicit transaction does not.
	auto auto_commit = observed.auto_commit_begins;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	REQUIRE(observed.auto_commit_begins == auto_commit + 1);
	conn.Execute("BEGIN").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	conn.Execute("COMMIT").Drain();
	REQUIRE(observed.auto_commit_begins == auto_commit + 1);
}

TEST_CASE("Stable C++API: virtual catalog DDL", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	SECTION("schemas") {
		conn.Execute("CREATE SCHEMA mem.extra").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'mem'") == 2);
		conn.Execute("CREATE SCHEMA IF NOT EXISTS mem.extra").Drain();
		REQUIRE_THROWS_AS(conn.Execute("CREATE SCHEMA mem.extra").Drain(), Exception);

		conn.Execute("DROP SCHEMA mem.extra CASCADE").Drain();
		REQUIRE(observed.cascade_drops == 1);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'mem'") == 1);
		conn.Execute("DROP SCHEMA IF EXISTS mem.extra").Drain();
	}

	SECTION("tables") {
		conn.Execute("CREATE TABLE mem.main.made (id BIGINT NOT NULL DEFAULT 7, name VARCHAR, PRIMARY KEY (id))")
		    .Drain();
		REQUIRE(observed.created_columns.size() == 2);
		REQUIRE(observed.created_columns[0] == "id BIGINT NOT NULL DEFAULT 7");
		REQUIRE(observed.created_columns[1] == "name VARCHAR");
		REQUIRE(observed.created_constraints.size() == 1);
		REQUIRE(observed.created_constraints[0] == "PRIMARY KEY(id)");
		// the statement as DuckDB's SQL, without the name of the database
		REQUIRE(observed.created_sql.find("CREATE TABLE ") == 0);
		REQUIRE(observed.created_sql.find("made") != std::string::npos);
		REQUIRE(observed.created_sql.find("PRIMARY KEY") != std::string::npos);
		REQUIRE(observed.created_sql.find("mem.") == std::string::npos);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.made") == 0);
		// The table that was built reports its columns, and carries the NOT NULL it was given.
		REQUIRE(observed.built_columns.size() == 2);
		REQUIRE(observed.built_columns[0] == "id BIGINT NOT NULL");
		REQUIRE(observed.built_columns[1] == "name VARCHAR");
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM pragma_table_info('mem.main.made') WHERE \"notnull\"") == 1);

		conn.Execute("CREATE TABLE IF NOT EXISTS mem.main.made (other INTEGER)").Drain();
		REQUIRE(observed.created_columns.size() == 2);
		conn.Execute("CREATE OR REPLACE TABLE mem.main.made (other INTEGER)").Drain();
		REQUIRE(observed.created_columns.size() == 1);
		REQUIRE(observed.created_columns[0] == "other INTEGER");

		conn.Execute("DROP TABLE mem.main.made").Drain();
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM mem.main.made").Drain(),
		                    Catch::Matchers::Contains("does not exist"));
		// A table is not a view.
		REQUIRE_THROWS_AS(conn.Execute("DROP VIEW mem.main.numbers").Drain(), Exception);
	}

	SECTION("views") {
		conn.Execute("CREATE VIEW mem.main.tripled (thrice) AS SELECT value * 3 FROM numbers").Drain();
		REQUIRE(observed.created_view_aliases.size() == 1);
		REQUIRE(observed.created_view_aliases[0] == "thrice");
		// The query arrives as DuckDB renders it.
		REQUIRE(observed.created_view_query == "SELECT (\"value\" * 3) FROM numbers");
		// 30 + 33 + 36
		REQUIRE(QueryBigint(conn, "SELECT sum(thrice)::BIGINT FROM mem.main.tripled") == 99);

		conn.Execute("DROP VIEW mem.main.tripled").Drain();
		REQUIRE(observed.last_drop_requested_view);
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM mem.main.tripled").Drain(),
		                    Catch::Matchers::Contains("does not exist"));
	}
}

TEST_CASE("Stable C++API: virtual catalog drop functions that validate drop kinds", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn, false, true);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("CREATE TABLE mem.main.made (i INTEGER)").Drain();
	conn.Execute("CREATE VIEW mem.main.answer AS SELECT 42 AS i").Drain();

	// A drop of the other kind reaches the function of the entry's kind, which refuses it
	REQUIRE_THROWS_WITH(conn.Execute("DROP VIEW mem.main.made").Drain(),
	                    Catch::Matchers::Contains("made is not a view"));
	REQUIRE(observed.last_drop_requested_view);
	REQUIRE_THROWS_WITH(conn.Execute("DROP TABLE mem.main.answer").Drain(),
	                    Catch::Matchers::Contains("answer is not a table"));
	REQUIRE_FALSE(observed.last_drop_requested_view);
	REQUIRE_THROWS_WITH(conn.Execute("CREATE OR REPLACE VIEW mem.main.made AS SELECT 1").Drain(),
	                    Catch::Matchers::Contains("made is not a view"));
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.made") == 0);

	// A missing entry is still resolved by DuckDB
	REQUIRE_THROWS_WITH(conn.Execute("DROP VIEW mem.main.missing").Drain(),
	                    Catch::Matchers::Contains("does not exist"));
	conn.Execute("DROP TABLE IF EXISTS mem.main.missing").Drain();

	// A drop of the entry's own kind is unchanged
	conn.Execute("DROP TABLE mem.main.made").Drain();
	REQUIRE_FALSE(observed.last_drop_requested_view);
	conn.Execute("DROP VIEW mem.main.answer").Drain();
	REQUIRE(observed.last_drop_requested_view);
}

TEST_CASE("Stable C++API: virtual catalog alters tables", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	conn.Execute("CREATE TABLE mem.main.made (id BIGINT, other BIGINT)").Drain();
	conn.Execute("ALTER TABLE mem.main.made RENAME COLUMN other TO second").Drain();
	conn.Execute("ALTER TABLE mem.main.made ADD COLUMN third BIGINT DEFAULT 4").Drain();
	conn.Execute("ALTER TABLE mem.main.made ADD COLUMN fourth BIGINT").Drain();
	conn.Execute("ALTER TABLE mem.main.made DROP COLUMN id").Drain();
	conn.Execute("ALTER TABLE mem.main.made RENAME TO moved").Drain();
	REQUIRE(observed.alterations == std::vector<std::string> {"rename column other to second",
	                                                          "add third BIGINT default 4", "add fourth BIGINT",
	                                                          "drop id", "rename made to moved"});
	// The find function hands out the table as it is after the alterations
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.moved") == 0);
	{
		auto result = conn.Execute("SELECT string_agg(column_name, ',' ORDER BY column_index) FROM duckdb_columns() "
		                           "WHERE database_name = 'mem' AND table_name = 'moved'");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetVector(0).GetValue(0).ToText() == "second,third,fourth");
	}
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM mem.main.made").Drain(),
	                    Catch::Matchers::Contains("does not exist"));

	// DuckDB resolves IF EXISTS and IF NOT EXISTS, and checks the columns, before the schema is asked
	observed.alterations.clear();
	conn.Execute("ALTER TABLE mem.main.moved ADD COLUMN IF NOT EXISTS third BIGINT").Drain();
	conn.Execute("ALTER TABLE mem.main.moved DROP COLUMN IF EXISTS gone").Drain();
	conn.Execute("ALTER TABLE IF EXISTS mem.main.gone RENAME TO other").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE mem.main.moved ADD COLUMN third BIGINT").Drain(),
	                    Catch::Matchers::Contains("already exists"));
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE mem.main.moved RENAME COLUMN gone TO other").Drain(),
	                    Catch::Matchers::Contains("does not have a column"));
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE mem.main.moved RENAME TO numbers").Drain(),
	                    Catch::Matchers::Contains("already exists"));
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE mem.main.numbers DROP COLUMN value").Drain(),
	                    Catch::Matchers::Contains("only has one column"));
	REQUIRE_THROWS_WITH(conn.Execute("ALTER VIEW mem.main.renamed RENAME TO other").Drain(),
	                    Catch::Matchers::Contains("not supported"));
	REQUIRE_THROWS_AS(conn.Execute("ALTER TABLE mem.main.renamed RENAME TO other").Drain(), Exception);
	REQUIRE(observed.alterations.empty());

	// What a table alteration cannot express is not supported
	const char *statements[] = {"ALTER TABLE mem.main.moved ADD CONSTRAINT u UNIQUE (third)",
	                            "ALTER TABLE mem.main.moved ADD COLUMN doubled BIGINT AS (third * 2)"};
	for (auto statement : statements) {
		INFO(statement);
		REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(), Catch::Matchers::Contains("not supported"));
	}
	REQUIRE(observed.alterations.empty());
}

TEST_CASE("Stable C++API: virtual catalog sets comments", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("CREATE TABLE mem.main.made (id BIGINT)").Drain();
	conn.Execute("COMMENT ON TABLE mem.main.made IS 'a table'").Drain();
	conn.Execute("COMMENT ON COLUMN mem.main.made.ID IS 'an id'").Drain();
	conn.Execute("COMMENT ON VIEW mem.main.renamed IS 'a view'").Drain();
	{
		auto result = conn.Execute("SELECT comment FROM duckdb_views() WHERE database_name = 'mem' AND "
		                           "view_name = 'renamed'");
		REQUIRE(result.FetchChunk().GetVector(0).GetValue(0).ToText() == "a view");
	}
	// A column of a view is named as its query names it, not by its alias
	conn.Execute("COMMENT ON COLUMN mem.main.renamed.first IS 'first column'").Drain();
	{
		auto result = conn.Execute("SELECT comment FROM duckdb_columns() WHERE database_name = 'mem' AND "
		                           "table_name = 'renamed'");
		REQUIRE(result.FetchChunk().GetVector(0).GetValue(0).ToText() == "first column");
	}
	conn.Execute("COMMENT ON VIEW mem.main.renamed IS NULL").Drain();
	REQUIRE(observed.comments ==
	        std::vector<std::string> {"made.: none -> a table", "made.id: none -> an id", "renamed.: none -> a view",
	                                  "renamed.a: none -> first column", "renamed.: none -> none"});
	REQUIRE_THROWS_WITH(conn.Execute("COMMENT ON TABLE mem.main.renamed IS 'x'").Drain(),
	                    Catch::Matchers::Contains("is of type"));
	REQUIRE_THROWS_WITH(conn.Execute("COMMENT ON COLUMN mem.main.made.missing IS 'x'").Drain(),
	                    Catch::Matchers::Contains("missing"));
	REQUIRE(observed.comments.size() == 5);
}

TEST_CASE("Stable C++API: virtual catalog alters columns, fields, partitioning and sort order",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("CREATE TABLE mem.main.made (id BIGINT, s STRUCT(x BIGINT, y BIGINT))").Drain();
	const char *statements[] = {"ALTER TABLE mem.main.made ALTER COLUMN id TYPE INTEGER",
	                            "ALTER TABLE mem.main.made ALTER COLUMN id TYPE VARCHAR USING id || '!'",
	                            "ALTER TABLE mem.main.made ALTER COLUMN id SET DEFAULT 5",
	                            "ALTER TABLE mem.main.made ALTER COLUMN id DROP DEFAULT",
	                            "ALTER TABLE mem.main.made ALTER COLUMN id SET NOT NULL",
	                            "ALTER TABLE mem.main.made ALTER COLUMN id DROP NOT NULL",
	                            "ALTER TABLE mem.main.made ADD COLUMN s.z VARCHAR",
	                            "ALTER TABLE mem.main.made DROP COLUMN s.y",
	                            "ALTER TABLE mem.main.made RENAME COLUMN s.x TO w",
	                            "ALTER TABLE mem.main.made SET PARTITIONED BY (id)",
	                            "ALTER TABLE mem.main.made SET SORTED BY (id DESC)",
	                            "ALTER TABLE mem.main.made RESET SORTED BY"};
	for (auto statement : statements) {
		INFO(statement);
		conn.Execute(statement).Drain();
	}
	REQUIRE(observed.alterations ==
	        std::vector<std::string> {"set type id INTEGER", "set type id VARCHAR using (id || '!')",
	                                  "set default id 5", "set default id none", "set not null id", "drop not null id",
	                                  "add field s z VARCHAR", "drop field s.y", "rename field s.x to w",
	                                  "partition by id", "sort by id DESC", "sort by"});
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE mem.main.made DROP COLUMN s.q").Drain(),
	                    Catch::Matchers::Contains("does not have a field"));
}

TEST_CASE("Stable C++API: a virtual catalog that validates alterations receives them unchecked",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn, true);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("CREATE TABLE mem.main.made (id BIGINT, s STRUCT(x BIGINT))").Drain();
	// the catalog resolves IF EXISTS and IF NOT EXISTS itself, and sees the clause
	conn.Execute("ALTER TABLE mem.main.made DROP COLUMN IF EXISTS gone").Drain();
	conn.Execute("ALTER TABLE mem.main.made ADD COLUMN IF NOT EXISTS s.x BIGINT").Drain();
	REQUIRE(observed.alterations ==
	        std::vector<std::string> {"if exists: drop gone", "if exists: add field s x BIGINT"});
	observed.alterations.clear();

	conn.Execute("ALTER TABLE mem.main.made ALTER COLUMN gone TYPE INTEGER").Drain();
	conn.Execute("ALTER TABLE mem.main.made DROP COLUMN s.q").Drain();
	conn.Execute("ALTER TABLE mem.main.made ADD COLUMN id.y BIGINT").Drain();
	conn.Execute("ALTER TABLE mem.main.made RENAME COLUMN gone TO other").Drain();
	conn.Execute("COMMENT ON COLUMN mem.main.made.missing IS 'x'").Drain();
	REQUIRE(observed.alterations == std::vector<std::string> {"set type gone INTEGER", "drop field s.q",
	                                                          "add field id y BIGINT", "rename column gone to other"});
	REQUIRE(observed.comments == std::vector<std::string> {"made.missing: none -> x"});
}

TEST_CASE("Stable C++API: virtual catalog tables are not altered unless the schema does",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<BareDatabase>(conn.GetFactory(), "vbare_alter");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS bare (TYPE vbare_alter)").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("ALTER TABLE bare.main.plain RENAME TO other").Drain(),
	                    Catch::Matchers::Contains("Altering tables is not supported"));
}

TEST_CASE("Stable C++API: virtual catalog main schema is not dropped or replaced", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	const char *statements[] = {"DROP SCHEMA mem.main", "DROP SCHEMA mem.main CASCADE",
	                            "DROP SCHEMA IF EXISTS mem.main CASCADE", "CREATE OR REPLACE SCHEMA mem.main"};
	for (auto statement : statements) {
		INFO(statement);
		REQUIRE_THROWS_WITH(
		    conn.Execute(statement).Drain(),
		    Catch::Matchers::Contains("Cannot drop entry \"main\" because it is an internal system entry"));
		// No callback ran, and the database is still usable.
		REQUIRE(observed.cascade_drops == 0);
		REQUIRE(QueryBigint(conn, "SELECT 42::BIGINT") == 42);
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM mem.main.numbers") == 33);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem'") == 3);
	}
	conn.Execute("CREATE SCHEMA IF NOT EXISTS mem.main").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'mem'") == 1);

	// Other schemas are still replaced and dropped through the callbacks
	conn.Execute("CREATE SCHEMA mem.extra").Drain();
	conn.Execute("CREATE OR REPLACE SCHEMA mem.extra").Drain();
	conn.Execute("DROP SCHEMA mem.extra CASCADE").Drain();
	REQUIRE(observed.cascade_drops == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'mem'") == 1);
}

TEST_CASE("Stable C++API: virtual catalog defaults", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<BareDatabase>(conn.GetFactory(), "vbare");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS bare (TYPE vbare)").Drain();

	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'bare'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'bare'") == 1);

	// What is not overridden is not supported.
	REQUIRE_THROWS_WITH(conn.Execute("CREATE SCHEMA bare.extra").Drain(),
	                    Catch::Matchers::Contains("Creating schemas is not supported"));
	// main is internal, whether or not dropping schemas is supported
	REQUIRE_THROWS_WITH(conn.Execute("DROP SCHEMA bare.main").Drain(),
	                    Catch::Matchers::Contains("Cannot drop entry \"main\" because it is an internal system entry"));
	REQUIRE_THROWS_WITH(conn.Execute("CREATE TABLE bare.main.t (i INTEGER)").Drain(),
	                    Catch::Matchers::Contains("Creating tables is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("CREATE VIEW bare.main.v AS SELECT 1").Drain(),
	                    Catch::Matchers::Contains("Creating views is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("DROP TABLE bare.main.plain").Drain(),
	                    Catch::Matchers::Contains("Dropping tables is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM bare.main.plain").Drain(),
	                    Catch::Matchers::Contains("has no scan"));
}

TEST_CASE("Stable C++API: virtual catalog transactions receive the context and start time",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("SET max_execution_time = 123456").Drain();

	conn.Execute("BEGIN").Drain();
	auto begins = observed.begins_with_context;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	REQUIRE(observed.begins_with_context == begins + 1);
	REQUIRE(observed.begin_setting == "123456");
	// The start time is the one get_current_timestamp() has in the transaction
	REQUIRE(QueryBigint(conn, "SELECT epoch_us(get_current_timestamp())") == observed.begin_start_time);
	conn.Execute("COMMIT").Drain();
	REQUIRE(observed.commit_setting == "123456");

	conn.Execute("SET max_execution_time = 654321").Drain();
	conn.Execute("BEGIN").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.numbers") == 3);
	conn.Execute("ROLLBACK").Drain();
	REQUIRE(observed.rollback_setting == "654321");
	conn.Execute("SET max_execution_time = 0").Drain();
}

TEST_CASE("Stable C++API: virtual catalog detach, checkpoint and size", "[cpp_api][cpp_api_vcatalog]") {
	int detaches = 0;
	{
		auto db = Instance(":memory:");
		auto conn = db.Connect();
		RegisterMem(conn);
		conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

		SECTION("CHECKPOINT") {
			conn.Execute("CHECKPOINT mem").Drain();
			REQUIRE(observed.checkpoints == 1);
			REQUIRE(observed.forced_checkpoints == 0);
			conn.Execute("FORCE CHECKPOINT mem").Drain();
			REQUIRE(observed.checkpoints == 2);
			REQUIRE(observed.forced_checkpoints == 1);
			observed.fail_checkpoint = true;
			REQUIRE_THROWS_WITH(conn.Execute("CHECKPOINT mem").Drain(),
			                    Catch::Matchers::Contains("the mem database refused to checkpoint"));
			observed.fail_checkpoint = false;
		}
		SECTION("database size") {
			REQUIRE(QueryBigint(conn, "SELECT count(*) FROM pragma_database_size() WHERE database_name = 'mem' AND "
			                          "database_size = '1.5 KiB' AND total_blocks = 0 AND block_size = 0") == 1);
			REQUIRE(observed.size_requests == 1);
			REQUIRE(observed.sizes_in_transaction == 1);
		}
		SECTION("DETACH") {
			conn.Execute("DETACH mem").Drain();
			REQUIRE(observed.detaches == 1);
			REQUIRE(observed.live_databases == 0);
		}
		SECTION("a failing detach still detaches") {
			observed.fail_detach = true;
			REQUIRE_THROWS_WITH(conn.Execute("DETACH mem").Drain(),
			                    Catch::Matchers::Contains("the mem database refused to detach"));
			REQUIRE(observed.detaches == 1);
			REQUIRE(observed.live_databases == 0);
			REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_databases() WHERE database_name = 'mem'") == 0);
			observed.fail_detach = false;
		}
		SECTION("ATTACH OR REPLACE detaches the replaced database") {
			observed.fail_detach = true;
			conn.Execute("ATTACH OR REPLACE 'y' AS mem (TYPE vmem)").Drain();
			REQUIRE(observed.detaches == 1);
			REQUIRE(observed.live_databases == 1);
			observed.fail_detach = false;
		}
		detaches = observed.detaches;
	}
	// The instance closing detaches nothing, and destroys the databases
	REQUIRE(observed.detaches == detaches);
	REQUIRE(observed.live_databases == 0);
}

TEST_CASE("Stable C++API: a virtual catalog database reports the path it sets", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'vmem:x' AS reported (reported_path 'vmem:canonical')").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_databases() WHERE database_name = 'reported' AND path = "
	                          "'vmem:canonical'") == 1);
}

TEST_CASE("Stable C++API: virtual catalog databases marked read-only refuse writes", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS snap (TYPE vmem, snapshot true)").Drain();
	// The ATTACH did not ask for it
	REQUIRE_FALSE(observed.attached_read_only);

	auto read_only = observed.read_only_begins;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM snap.numbers") == 3);
	REQUIRE(observed.read_only_begins == read_only + 1);
	for (auto statement :
	     {"CREATE TABLE snap.main.t (i BIGINT)", "CREATE SCHEMA snap.s", "DROP TABLE snap.main.pairs"}) {
		INFO(statement);
		REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(), Catch::Matchers::Contains("read-only"));
	}
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_databases() WHERE database_name = 'snap' AND readonly") ==
	        1);
}

TEST_CASE("Stable C++API: virtual catalog objects cast to the class of the implementation",
          "[cpp_api][cpp_api_vcatalog]") {
	BareTransaction transaction;
	VirtualCatalogTransaction &base = transaction;
	REQUIRE(&base.Cast<BareTransaction>() == &transaction);
	const VirtualCatalogTransaction &const_base = transaction;
	REQUIRE(&const_base.Cast<BareTransaction>() == &transaction);
}

TEST_CASE("Stable C++API: virtual catalog lists tables and views by kind", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	// duckdb_views() asks for the views only, which need no tables to be built.
	auto tables = observed.table_lists;
	auto views = observed.view_lists;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem'") == 3);
	REQUIRE(observed.table_lists == tables + 1);
	REQUIRE(observed.view_lists == views);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_views() WHERE database_name = 'mem'") == 2);
	REQUIRE(observed.view_lists == views + 1);
	REQUIRE(observed.table_lists == tables + 1);

	// A listing of tables includes the views: their columns are listed too.
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'mem' AND table_name = "
	                          "'doubled'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM information_schema.columns WHERE table_catalog = 'mem' AND "
	                          "table_name = 'doubled'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'mem'") == 6);
}

TEST_CASE("Stable C++API: virtual catalog tables carry defaults, constraints and comments",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	REQUIRE(QueryBigint(
	            conn,
	            "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem' AND comment = 'some numbers'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'mem' AND column_name = "
	                          "'value' AND comment = 'the value' AND column_default = '5'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = 'mem' AND "
	                          "constraint_type = 'PRIMARY KEY'") == 1);
	REQUIRE(QueryBigint(
	            conn,
	            "SELECT count(*) FROM duckdb_views() WHERE database_name = 'mem' AND comment = 'twice the numbers'") ==
	        1);
}

TEST_CASE("Stable C++API: virtual catalog scans of different tables stay apart", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	// Two tables of one layout in one database, read by the same scan function without arguments.
	conn.Execute("CREATE TABLE mem.main.empty_numbers (value BIGINT)").Drain();
	const std::string sums = "(SELECT sum(value)::BIGINT FROM mem.main.numbers UNION ALL SELECT sum(value)::BIGINT "
	                         "FROM mem.main.empty_numbers) sums(s)";
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM " + sums) == 2);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM " + sums + " WHERE s IS NULL") == 1);
	REQUIRE(QueryBigint(conn, "SELECT sum(s)::BIGINT FROM " + sums) == 33);

	// The same table name in two databases of one type.
	conn.Execute("ATTACH 'y' AS none (TYPE vmem, rows 0)").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (SELECT value FROM mem.main.numbers EXCEPT SELECT value FROM "
	                          "none.main.numbers)") == 3);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (SELECT value FROM none.main.numbers EXCEPT SELECT value FROM "
	                          "mem.main.numbers)") == 0);
}

TEST_CASE("Stable C++API: virtual catalog primary keys are NOT NULL", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM pragma_table_info('mem.main.numbers') WHERE \"notnull\" AND pk") ==
	        1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'mem' AND table_name = "
	                          "'numbers' AND NOT is_nullable") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = 'mem' AND table_name = "
	                          "'numbers' AND constraint_type = 'NOT NULL'") == 1);
}

TEST_CASE("Stable C++API: virtual catalog constraints name columns of their table", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);

	const char *invalid[] = {"UNIQUE (missing)",        "PRIMARY KEY (missing)",
	                         "UNIQUE (value, missing)", "CHECK (nosuch > 0)",
	                         "CHECK (t.nosuch > 0)",    "FOREIGN KEY (missing) REFERENCES other (id)"};
	for (auto constraint : invalid) {
		INFO(constraint);
		auto sql = std::string("ATTACH 'x' AS bad (TYPE vconstrained, constraint '") + constraint + "')";
		REQUIRE_THROWS_AS(conn.Execute(sql).Drain(), InvalidInputException);
		REQUIRE_THROWS_WITH(conn.Execute(sql).Drain(), Catch::Matchers::Contains("does not have"));
		// Nothing is attached, and the database is still usable.
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_databases() WHERE database_name = 'bad'") == 0);
		REQUIRE(QueryBigint(conn, "SELECT 42::BIGINT") == 42);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints()") == 0);
	}

	const char *valid[] = {"UNIQUE (value)", "PRIMARY KEY (VALUE)", "CHECK (value > 0)", "CHECK (t.value > 0)",
	                       "FOREIGN KEY (value) REFERENCES other (id)"};
	for (auto constraint : valid) {
		INFO(constraint);
		conn.Execute(std::string("ATTACH 'x' AS good (TYPE vconstrained, constraint '") + constraint + "')").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = 'good' AND "
		                          "constraint_type <> 'NOT NULL'") == 1);
		conn.Execute("DETACH good").Drain();
	}
}

TEST_CASE("Stable C++API: virtual catalog create callbacks keep the check mode of a constraint",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	conn.Execute("CREATE TABLE mem.main.deferred_key (id BIGINT UNIQUE DEFERRED)").Drain();
	REQUIRE(observed.created_constraints.size() == 1);
	REQUIRE(observed.created_constraints[0] == "UNIQUE(id) DEFERRED");
}

TEST_CASE("Stable C++API: virtual catalog refuses secure views", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("CREATE TABLE private_rows (i INTEGER, p VARCHAR)").Drain();

	observed.created_view_query.clear();
	REQUIRE_THROWS_WITH(
	    conn.Execute("CREATE SECURE VIEW mem.main.public_rows AS SELECT * FROM memory.main.private_rows").Drain(),
	    Catch::Matchers::Contains("secure views is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("CREATE OR REPLACE SECURE VIEW mem.main.doubled AS SELECT 1").Drain(),
	                    Catch::Matchers::Contains("secure views is not supported"));
	// The callback was never invoked, and the view it would have replaced is still there.
	REQUIRE(observed.created_view_query.empty());
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_views() WHERE database_name = 'mem'") == 2);
	REQUIRE(QueryBigint(conn, "SELECT sum(twice)::BIGINT FROM mem.main.doubled") == 66);
}

TEST_CASE("Stable C++API: virtual catalog refuses DML and indexes", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	const char *statements[] = {
	    "INSERT INTO mem.main.numbers VALUES (1)",
	    "DELETE FROM mem.main.numbers",
	    "DELETE FROM mem.main.numbers WHERE value = 10",
	    "UPDATE mem.main.numbers SET value = value + 1",
	    "TRUNCATE mem.main.numbers",
	    "MERGE INTO mem.main.numbers USING (SELECT 10 AS v) s ON value = v WHEN MATCHED THEN DELETE",
	    "MERGE INTO mem.main.numbers USING (SELECT 1 AS v) s ON value = v WHEN NOT MATCHED THEN INSERT VALUES (v)",
	    "ALTER TABLE mem.main.pairs ADD PRIMARY KEY (a)"};
	for (auto statement : statements) {
		INFO(statement);
		REQUIRE_THROWS_AS(conn.Execute(statement).Drain(), NotImplementedException);
		REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(), Catch::Matchers::Contains("not supported"));
		// The database is still usable.
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM mem.main.numbers") == 33);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_indexes() WHERE database_name = 'mem'") == 0);
	}
}

TEST_CASE("Stable C++API: virtual catalog indexes", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();

	conn.Execute("CREATE INDEX by_sum ON mem.main.pairs (a, (pairs.b + 1))").Drain();
	conn.Execute("CREATE UNIQUE INDEX by_value ON mem.numbers (value)").Drain();
	REQUIRE(observed.created_indexes ==
	        std::vector<std::string> {"CREATE INDEX by_sum ON pairs(a, (b + 1))",
	                                  "CREATE UNIQUE INDEX by_value ON numbers(\"value\")"});
	// The schema lists the indexes it built, with the SQL they were built from
	{
		auto result = conn.Execute("SELECT string_agg(index_name || ':' || table_name || ':' || is_unique, ',' "
		                           "ORDER BY index_name) FROM duckdb_indexes() WHERE database_name = 'mem'");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetVector(0).GetValue(0).ToText() == "by_sum:pairs:false,by_value:numbers:true");
	}
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_indexes() WHERE database_name = 'mem' AND "
	                          "sql = 'CREATE INDEX by_sum ON pairs(a, (b + 1))'") == 1);

	// DuckDB resolves IF NOT EXISTS and IF EXISTS through FindIndex
	conn.Execute("CREATE INDEX IF NOT EXISTS by_sum ON mem.main.pairs (b)").Drain();
	REQUIRE(observed.created_indexes.size() == 2);
	REQUIRE_THROWS_WITH(conn.Execute("CREATE INDEX by_sum ON mem.main.pairs (b)").Drain(),
	                    Catch::Matchers::Contains("already exists"));
	REQUIRE_THROWS_AS(conn.Execute("CREATE INDEX bad ON mem.main.pairs (missing)").Drain(), Exception);
	REQUIRE(observed.created_indexes.size() == 2);

	conn.Execute("DROP INDEX mem.main.by_sum").Drain();
	conn.Execute("DROP INDEX IF EXISTS mem.main.by_sum").Drain();
	REQUIRE(observed.dropped_indexes == std::vector<std::string> {"by_sum"});
	REQUIRE_THROWS_WITH(conn.Execute("DROP INDEX mem.main.by_sum").Drain(),
	                    Catch::Matchers::Contains("does not exist"));
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_indexes() WHERE database_name = 'mem'") == 1);
	// An index is not a table
	REQUIRE_THROWS_AS(conn.Execute("SELECT * FROM mem.main.by_value").Drain(), Exception);
}

TEST_CASE("Stable C++API: virtual catalog refuses DML on tables with constraints", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);

	const char *constraints[] = {"FOREIGN KEY (value) REFERENCES other (id)",
	                             "FOREIGN KEY (value) REFERENCES other",
	                             "FOREIGN KEY (value) REFERENCES t (value)",
	                             "FOREIGN KEY (value) REFERENCES s2.other (id)",
	                             "PRIMARY KEY (value)",
	                             "UNIQUE (value)",
	                             "CHECK (value > 0)"};
	struct Refused {
		const char *statement;
		const char *error;
	};
	const Refused statements[] = {
	    {"INSERT INTO v.main.t VALUES (1)", "Inserting rows is not supported in this database"},
	    {"DELETE FROM v.main.t", "DELETE is not supported for the table \"t\", which has no row identity"},
	    {"DELETE FROM v.main.t WHERE value = 1",
	     "DELETE is not supported for the table \"t\", which has no row identity"},
	    {"UPDATE v.main.t SET value = 2", "UPDATE is not supported for the table \"t\", which has no row identity"},
	    {"TRUNCATE v.main.t", "DELETE is not supported for the table \"t\", which has no row identity"},
	    {"MERGE INTO v.main.t USING (SELECT 1 AS id) s ON value = id WHEN MATCHED THEN DELETE "
	     "WHEN NOT MATCHED THEN INSERT VALUES (id)",
	     "is not supported for the table \"t\", which has no row identity"},
	    {"CREATE INDEX idx ON v.main.t (value)", "Creating indexes is not supported"}};
	for (auto constraint : constraints) {
		conn.Execute(std::string("ATTACH 'x' AS v (TYPE vconstrained, constraint '") + constraint + "')").Drain();
		// The table is readable, so each statement reaches the catalog that refuses it.
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM v.main.t") == 3);
		for (auto &refused : statements) {
			INFO(constraint << ": " << refused.statement);
			REQUIRE_THROWS_AS(conn.Execute(refused.statement).Drain(), NotImplementedException);
			REQUIRE_THROWS_WITH(conn.Execute(refused.statement).Drain(), Catch::Matchers::Contains(refused.error));
			// The database is still usable.
			REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = 'v' AND "
			                          "constraint_type <> 'NOT NULL'") == 1);
			REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM v.main.t") == 3);
		}
		conn.Execute("DETACH v").Drain();
	}
}

TEST_CASE("Stable C++API: virtual catalog foreign keys DuckDB cannot order refuse EXPORT and COPY",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);
	conn.Execute("ATTACH ':memory:' AS target").Drain();

	// The table itself, and a table its schema does not list, also when another schema lists it
	const char *constraints[] = {"FOREIGN KEY (value) REFERENCES t (value)",
	                             "FOREIGN KEY (value) REFERENCES other (id)",
	                             "FOREIGN KEY (value) REFERENCES main.other (id)"};
	auto dir = duckdb::TestCreatePath("vcatalog_fk_export");
	for (auto constraint : constraints) {
		INFO(constraint);
		conn.Execute(std::string("ATTACH 'x' AS v (TYPE vconstrained, constraint '") + constraint + "')").Drain();
		const std::string statements[] = {"EXPORT DATABASE v TO '" + dir + "'", "COPY FROM DATABASE v TO target"};
		for (auto &statement : statements) {
			INFO(statement);
			REQUIRE_THROWS_AS(conn.Execute(statement).Drain(), BinderException);
			REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(),
			                    Catch::Matchers::Contains("Cannot order the tables main.t by their foreign keys"));
		}
		// Nothing was copied, and the database is still usable.
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'target'") == 0);
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM v.main.t") == 3);
		conn.Execute("DETACH v").Drain();
	}
}

TEST_CASE("Stable C++API: virtual catalog foreign keys CREATE TABLE refuses refuse EXPORT and COPY",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);
	conn.Execute("ATTACH ':memory:' AS target").Drain();

	struct Refused {
		const char *constraint;
		//! The constraints of main.other and of s2.other
		const char *other;
		const char *s2_other;
		const char *error;
	};
	const Refused refused[] = {
	    // s2.other is not satisfied by main.other
	    {"FOREIGN KEY (value) REFERENCES s2.other (id)", "PRIMARY KEY (id)", "PRIMARY KEY (id)",
	     "Creating foreign keys across different schemas or catalogs is not supported"},
	    // main.other of another catalog, attached or not, is not main.other of v
	    {"FOREIGN KEY (value) REFERENCES elsewhere.main.other (id)", "PRIMARY KEY (id)", "PRIMARY KEY (id)",
	     "Creating foreign keys across different schemas or catalogs is not supported"},
	    {"FOREIGN KEY (value) REFERENCES target.main.other (id)", "PRIMARY KEY (id)", "PRIMARY KEY (id)",
	     "Creating foreign keys across different schemas or catalogs is not supported"},
	    {"FOREIGN KEY (value) REFERENCES other (id)", "", "PRIMARY KEY (id)",
	     "there is no primary key or unique constraint for referenced table \"other\""},
	    {"FOREIGN KEY (value) REFERENCES other", "UNIQUE (id)", "PRIMARY KEY (id)",
	     "there is no primary key for referenced table \"other\""},
	    {"FOREIGN KEY (value) REFERENCES other (missing)", "PRIMARY KEY (id)", "",
	     "referenced table \"other\" does not have a column named \"missing\""}};
	auto dir = duckdb::TestCreatePath("vcatalog_fk_refused_export");
	for (auto &fk : refused) {
		INFO(fk.constraint << " to other " << fk.other);
		conn.Execute(std::string("ATTACH 'x' AS v (TYPE vconstrained, constraint '") + fk.constraint + "', other '" +
		             fk.other + "', s2_other '" + fk.s2_other + "')")
		    .Drain();
		const std::string statements[] = {"EXPORT DATABASE v TO '" + dir + "'", "COPY FROM DATABASE v TO target"};
		for (auto &statement : statements) {
			INFO(statement);
			REQUIRE_THROWS_AS(conn.Execute(statement).Drain(), BinderException);
			REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(), Catch::Matchers::Contains(fk.error));
		}
		// Nothing was copied, and the database is still usable.
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'target'") == 0);
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM v.main.t") == 3);
		conn.Execute("DETACH v").Drain();
	}
}

TEST_CASE("Stable C++API: virtual catalog foreign keys round-trip through EXPORT and COPY",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);

	struct RoundTrip {
		const char *constraint;
		const char *other;
	};
	const RoundTrip round_trips[] = {
	    {"FOREIGN KEY (value) REFERENCES other (id)", "PRIMARY KEY (id)"},
	    {"FOREIGN KEY (value) REFERENCES other", "PRIMARY KEY (id)"},
	    {"FOREIGN KEY (value) REFERENCES main.other (id)", "UNIQUE (id)"},
	    // As in CREATE TABLE, a reference naming the catalog of the table is written without it
	    {"FOREIGN KEY (value) REFERENCES v.main.other (id)", "PRIMARY KEY (id)"}};
	for (auto &round_trip : round_trips) {
		INFO(round_trip.constraint << " to other " << round_trip.other);
		conn.Execute(std::string("ATTACH 'x' AS v (TYPE vconstrained, constraint '") + round_trip.constraint +
		             "', other '" + round_trip.other + "', s2_other 'PRIMARY KEY (id)')")
		    .Drain();

		auto dir = duckdb::TestCreatePath("vcatalog_fk_export");
		conn.Execute("EXPORT DATABASE v TO '" + dir + "'").Drain();
		auto imported = Instance(":memory:");
		auto import_conn = imported.Connect();
		import_conn.Execute("IMPORT DATABASE '" + dir + "'").Drain();

		conn.Execute("ATTACH ':memory:' AS target").Drain();
		conn.Execute("COPY FROM DATABASE v TO target").Drain();

		struct Copy {
			Connection &conn;
			std::string database;
		};
		Copy copies[] = {{import_conn, "memory"}, {conn, "target"}};
		for (auto &copy : copies) {
			INFO(copy.database);
			auto prefix = copy.database + ".";
			REQUIRE(QueryBigint(copy.conn, "SELECT sum(value)::BIGINT FROM " + prefix + "main.t") == 3);
			REQUIRE(QueryBigint(copy.conn, "SELECT sum(id)::BIGINT FROM " + prefix + "main.other") == 3);
			REQUIRE(QueryBigint(copy.conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = '" +
			                                   copy.database +
			                                   "' AND table_name = 't' AND constraint_type = 'FOREIGN KEY' AND "
			                                   "referenced_table = 'other'") == 1);
			// The copied foreign key is enforced.
			REQUIRE_THROWS_WITH(copy.conn.Execute("INSERT INTO " + prefix + "main.t VALUES (5)").Drain(),
			                    Catch::Matchers::Contains("foreign key constraint"));
			copy.conn.Execute("INSERT INTO " + prefix + "main.t VALUES (2)").Drain();
		}
		conn.Execute("DETACH target").Drain();
		conn.Execute("DETACH v").Drain();
	}
}

TEST_CASE("Stable C++API: virtual catalog tables with constraints round-trip through EXPORT and COPY",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);

	struct RoundTrip {
		const char *constraint;
		//! A row the copied constraint refuses, and the error refusing it
		const char *refused_row;
		const char *error;
	};
	const RoundTrip round_trips[] = {{"PRIMARY KEY (value)", "1", "violates primary key constraint"},
	                                 {"UNIQUE (value)", "2", "violates unique constraint"},
	                                 {"CHECK (value > 0)", "0", "CHECK constraint failed"}};
	for (auto &round_trip : round_trips) {
		INFO(round_trip.constraint);
		conn.Execute(std::string("ATTACH 'x' AS v (TYPE vconstrained, constraint '") + round_trip.constraint + "')")
		    .Drain();
		// Its main schema is internal, as DuckDB's own: EXPORT leaves it to the database imported into.
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'v' AND "
		                          "schema_name = 'main' AND internal") == 1);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'v' AND "
		                          "schema_name = 's2' AND NOT internal") == 1);

		auto dir = duckdb::TestCreatePath("vcatalog_constraint_export");
		conn.Execute("EXPORT DATABASE v TO '" + dir + "'").Drain();
		auto imported = Instance(":memory:");
		auto import_conn = imported.Connect();
		import_conn.Execute("IMPORT DATABASE '" + dir + "'").Drain();

		conn.Execute("ATTACH ':memory:' AS target").Drain();
		conn.Execute("COPY FROM DATABASE v TO target").Drain();

		struct Copy {
			Connection &conn;
			std::string database;
		};
		Copy copies[] = {{import_conn, "memory"}, {conn, "target"}};
		for (auto &copy : copies) {
			INFO(copy.database);
			auto prefix = copy.database + ".";
			REQUIRE(QueryBigint(copy.conn, "SELECT sum(value)::BIGINT FROM " + prefix + "main.t") == 3);
			REQUIRE(QueryBigint(copy.conn, "SELECT sum(id)::BIGINT FROM " + prefix + "s2.other") == 3);
			REQUIRE(QueryBigint(copy.conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = '" +
			                                   copy.database +
			                                   "' AND table_name = 't' AND constraint_type <> 'NOT NULL'") == 1);
			// The copied constraint is enforced.
			REQUIRE_THROWS_WITH(
			    copy.conn.Execute("INSERT INTO " + prefix + "main.t VALUES (" + round_trip.refused_row + ")").Drain(),
			    Catch::Matchers::Contains(round_trip.error));
		}
		conn.Execute("DETACH target").Drain();
		conn.Execute("DETACH v").Drain();
	}
}

TEST_CASE("Stable C++API: virtual catalog CHECKs bind where they are used, not when the table is found",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("CREATE TABLE memory.main.native_tbl (i INTEGER)").Drain();
	conn.Execute("ATTACH ':memory:' AS target").Drain();
	auto dir = duckdb::TestCreatePath("vcatalog_unbound_check_export");

	struct Unbindable {
		const char *constraint;
		const char *error;
	};
	const Unbindable unbindable[] = {
	    {"CHECK (sum(value) > 0)", "aggregate functions are not allowed in check constraints"},
	    {"CHECK (row_number() OVER () > 0)", "window functions are not allowed in check constraints"}};
	for (auto &check : unbindable) {
		INFO(check.constraint);
		conn.Execute(std::string("ATTACH 'x' AS mem (TYPE vmem, check '") + check.constraint + "')").Drain();
		// As a table whose CHECK no longer binds, the table is read, listed and looked past
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM mem.main.checked") == 33);
		conn.Execute("SHOW ALL TABLES").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem'") == 4);
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM memory.main.native_tbx").Drain(),
		                    Catch::Matchers::Contains("native_tbx does not exist"));
		conn.Execute("CREATE TABLE IF NOT EXISTS mem.main.checked (other INTEGER)").Drain();
		// duckdb_constraints() lists it by its text, as the constraints of tables of other catalogs
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = 'mem' AND "
		                          "table_name = 'checked' AND constraint_type = 'CHECK'") == 1);

		// Where the CHECK is used, it is bound and refused as CREATE TABLE refuses it
		const std::string statements[] = {"INSERT INTO mem.main.checked VALUES (1)",
		                                  "UPDATE mem.main.checked SET value = 1",
		                                  "DELETE FROM mem.main.checked",
		                                  "MERGE INTO mem.main.checked USING (SELECT 1 AS v) s ON value = v "
		                                  "WHEN NOT MATCHED THEN INSERT VALUES (v)",
		                                  "EXPORT DATABASE mem TO '" + dir + "'",
		                                  "COPY FROM DATABASE mem TO target",
		                                  "COPY FROM DATABASE mem TO target (SCHEMA)"};
		for (auto &statement : statements) {
			INFO(statement);
			REQUIRE_THROWS_AS(conn.Execute(statement).Drain(), BinderException);
			REQUIRE_THROWS_WITH(conn.Execute(statement).Drain(), Catch::Matchers::Contains(check.error));
		}
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'target'") == 0);

		// The table is dropped through the drop callback
		conn.Execute("DROP TABLE mem.main.checked").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem'") == 3);
		conn.Execute("DETACH mem").Drain();
	}

	// Each use binds the CHECK anew, in the session as it is then
	conn.Execute("CREATE MACRO positive(x) AS x > 0").Drain();
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem, check 'CHECK (positive(value))')").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO mem.main.checked VALUES (1)").Drain(),
	                    Catch::Matchers::Contains("Inserting rows is not supported in this database"));
	conn.Execute("DROP MACRO positive").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO mem.main.checked VALUES (1)").Drain(),
	                    Catch::Matchers::Contains("positive does not exist"));
	REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM mem.main.checked") == 33);
	conn.Execute("CREATE MACRO positive(x) AS x > 0").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO mem.main.checked VALUES (1)").Drain(),
	                    Catch::Matchers::Contains("Inserting rows is not supported in this database"));
}

TEST_CASE("Stable C++API: virtual catalog constraints are refused as CREATE TABLE refuses them",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<ConstrainedDatabase>(conn.GetFactory(), "vconstrained");
	conn.Register(catalog);

	auto attach = [&](const char *constraint) {
		conn.Execute(std::string("ATTACH 'x' AS bad (TYPE vconstrained, constraint '") + constraint + "')").Drain();
	};
	REQUIRE_THROWS_AS(attach("CHECK (list_transform([1], lambda x: x + missing) = [1])"), NotImplementedException);
	REQUIRE_THROWS_AS(attach("CHECK (list_transform([value], lambda x: x + 1) = [1])"), NotImplementedException);
	const char *invalid[] = {"UNIQUE (value, value)", "PRIMARY KEY (value, VALUE)",
	                         "FOREIGN KEY (value, value) REFERENCES other (a, b)"};
	for (auto constraint : invalid) {
		INFO(constraint);
		REQUIRE_THROWS_AS(attach(constraint), InvalidInputException);
	}
	REQUIRE_THROWS_AS(attach("PRIMARY KEY (value);PRIMARY KEY (value)"), InvalidInputException);
	REQUIRE_THROWS_WITH(attach("PRIMARY KEY (value);UNIQUE (value);PRIMARY KEY (value)"),
	                    Catch::Matchers::Contains("The table \"t\" has more than one primary key"));
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_databases() WHERE database_name = 'bad'") == 0);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints()") == 0);
	// What CREATE TABLE accepts is still accepted.
	attach("CHECK (value IN (1, 2))");
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_constraints() WHERE constraint_type = 'CHECK'") == 1);
}

namespace {

// --- A parallel scan of 0, 1, ..., count - 1 where every third row is NULL, accepting `value < constant` ---

struct NullableScanData {
	int64_t count = 0;
	//! The accepted upper bound of `value < bound`, or -1
	int64_t bound = -1;

	bool operator==(const NullableScanData &other) const {
		return count == other.count && bound == other.bound;
	}
};
struct NullableScanGlobal {
	std::atomic<int64_t> position {0};
};

//! The rows a thread claims at most per call, if the output chunk holds that many
constexpr int64_t NULLABLE_CLAIM_ROWS = 64;
std::atomic<int64_t> nullable_rows_produced {0};

void NullableScanPushdown(TableFunction::FilterPushdownInput &input) {
	auto &bind = input.GetBindData<NullableScanData>();
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto filter = input.GetFilter(i);
		if (filter.GetType() != ExpressionType::COMPARE_LESSTHAN) {
			continue;
		}
		auto left = filter.GetChild(0);
		auto right = filter.GetChild(1);
		if (left.GetType() != ExpressionType::BOUND_COLUMN_REF || right.GetType() != ExpressionType::VALUE_CONSTANT ||
		    input.GetColumnIndex(left.GetColumnIndex()) != 0) {
			continue;
		}
		bind.bound = right.GetConstantValue().Get<int64_t>();
		input.Accept(i);
	}
}

void NullableScanInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<NullableScanGlobal>();
	input.SetMaxThreads(4);
}

void NullableScanExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<NullableScanData>();
	auto &global = input.GetGlobalState<NullableScanGlobal>();
	auto chunk = input.GetOutputChunk();
	auto vector = chunk.GetVector(0);
	auto *out = vector.GetDataMutable<int64_t>();
	idx_t produced = 0;
	std::vector<idx_t> null_rows;
	// Capped by the capacity, so a tiny STANDARD_VECTOR_SIZE still splits the scan into many claims
	const auto claim = std::min<int64_t>(NULLABLE_CLAIM_ROWS, static_cast<int64_t>(chunk.GetCapacity()));
	// A claim the accepted filter leaves empty is followed by the next one: no rows ends the scan of this thread
	while (produced == 0) {
		const auto start = global.position.fetch_add(claim);
		if (start >= bind.count) {
			break;
		}
		const auto end = std::min<int64_t>(start + claim, bind.count);
		for (auto row = start; row < end; row++) {
			const bool is_null = row % 3 == 0;
			if (bind.bound >= 0 && (is_null || row >= bind.bound)) {
				continue;
			}
			out[produced] = row;
			if (is_null) {
				null_rows.push_back(produced);
			}
			produced++;
		}
	}
	nullable_rows_produced += static_cast<int64_t>(produced);
	vector.SetSize(produced);
	for (auto row : null_rows) {
		vector.SetNull(row);
	}
}

class NullableTable final : public VirtualTableEntry {
public:
	NullableTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info) : VirtualTableEntry(schema, info) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<NullableScanData>(NullableScanData {5000, -1});
	}
};

class NullableSchema final : public VirtualSchemaEntry {
public:
	NullableSchema(VirtualDatabase &database, Factory &factory, VirtualScanFunction &scan)
	    : VirtualSchemaEntry(database, "main") {
		VirtualTableInfo info("numbers");
		info.AddColumn("value", factory.ParseType("BIGINT")).SetScanFunction(scan);
		numbers = std::make_unique<NullableTable>(*this, info);
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override {
		return input.GetName() == "numbers" ? numbers.get() : nullptr;
	}
	void ListTables(TableListInput &input) override {
		input.Add(*numbers);
	}

	std::unique_ptr<VirtualTableEntry> numbers;
};

class NullableDatabase final : public VirtualDatabase {
public:
	explicit NullableDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())),
	      main(*this, input.GetContext().GetFactory(), scan) {
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetInitGlobalCallback(NullableScanInitGlobal)
		    .SetExecCallback(NullableScanExec)
		    .SetFilterPushdownCallback(NullableScanPushdown);
		return function;
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<BareTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	NullableSchema main;
};

} // namespace

TEST_CASE("Stable C++API: virtual catalog scans in parallel, with NULLs and an accepted filter",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<NullableDatabase>(conn.GetFactory(), "vnullable");
	conn.Register(catalog);
	conn.Execute("SET threads = 4").Drain();
	conn.Execute("ATTACH 'x' AS n (TYPE vnullable)").Drain();

	// 1667 of the 5000 rows are NULL
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM n.main.numbers") == 5000);
	REQUIRE(QueryBigint(conn, "SELECT count(value) FROM n.main.numbers") == 3333);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM n.main.numbers WHERE value IS NULL") == 1667);
	REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM n.main.numbers") == 8331667);

	// The scan applies the filter it accepted, and produces only the rows that pass it
	nullable_rows_produced = 0;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM n.main.numbers WHERE value < 100") == 66);
	REQUIRE(nullable_rows_produced == 66);
	REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT FROM n.main.numbers WHERE value < 100") == 3267);
	// A filter it did not accept is applied by DuckDB
	nullable_rows_produced = 0;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM n.main.numbers WHERE value > 4900") == 66);
	REQUIRE(nullable_rows_produced == 5000);
}

TEST_CASE("Stable C++API: virtual catalog time travel", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	versioned_observed = VersionedObserved();
	auto catalog = VirtualCatalog::Create<VersionedDatabase>(conn.GetFactory(), "vversioned");
	catalog.SetTimeTravel(true);
	conn.Register(catalog);
	auto without = VirtualCatalog::Create<VersionedDatabase>(conn.GetFactory(), "vcurrent");
	conn.Register(without);
	conn.Execute("ATTACH 'x' AS ver (TYPE vversioned)").Drain();
	conn.Execute("ATTACH 'x' AS cur (TYPE vcurrent)").Drain();

	// Without time travel, DuckDB refuses the AT clause
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cur.main.events") == 3);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cur.main.events AT (VERSION => 1)").Drain(),
	                    Catch::Matchers::Contains("does not support time travel"));

	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM ver.main.events") == 3);
	REQUIRE(QueryBigint(conn, "SELECT min(value) FROM ver.main.events AT (VERSION => 1)") == 100);
	REQUIRE(versioned_observed.table_unit == "VERSION");
	REQUIRE(versioned_observed.table_value == "1");
	REQUIRE(versioned_observed.schema_unit == "VERSION");
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM ver.main.events AT (TIMESTAMP => TIMESTAMP '2026-01-01')") == 2);
	REQUIRE(versioned_observed.table_value == "2026-01-01 00:00:00");
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM ver.main.events AT (VERSION => 9)").Drain(),
	                    Catch::Matchers::Contains("events has no version 9"));
	// Two versions of the table are two tables
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM ver.main.events a, ver.main.events b AT (VERSION => 2)") == 6);
	REQUIRE(QueryBigint(conn, "SELECT max(a.value) - min(b.value) FROM ver.main.events a, ver.main.events b AT "
	                          "(VERSION => 1)") == 202);
}

// --- Functions that reach a database of a virtual catalog from outside its callbacks ---

static std::vector<std::string> access_records;

static void AccessInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<bool>(false);
}

static void AccessExec(TableFunction::ExecInput &input) {
	auto &done = input.GetGlobalState<bool>();
	auto vec = input.GetOutputChunk().GetVector(0);
	if (done) {
		vec.SetSize(0);
		return;
	}
	done = true;
	vec.GetDataMutable<int64_t>()[0] = 3;
	vec.SetSize(1);
}

// mem_probe(database, mode): what the transaction of the database looks like to a table function
static void MemProbeBind(TableFunction::BindInput &input) {
	auto name = input.GetConstantArgument(0).ToText();
	auto mode = input.GetConstantArgument(1).ToText();
	input.AddResultColumn("n", input.GetContext().GetFactory().ParseType("BIGINT"));
	auto &context = input.GetContext();
	auto database = VirtualCatalog::FindDatabase(context, "vmem", name);
	if (!database) {
		access_records.push_back(name + ": none");
		return;
	}
	std::string record = name + ":";
	record += context.IsAutoCommit() ? " auto" : " explicit";
	record += database->TransactionModifies(context) ? " writing" : " reading";
	// The transaction arrives as the class of the implementation
	auto &transaction = database->GetTransaction(context, mode == "write").Cast<MemTransaction>();
	record += transaction.lookups >= 0 ? " mem" : " other";
	record += database->TransactionModifies(context) ? " writing" : " reading";
	access_records.push_back(record);
	if (mode == "changed") {
		input.SetStatementResult(StatementResult::CHANGED_ROWS);
	}
	if (mode == "touch") {
		input.RegisterDatabaseAccess(name, DatabaseAccess::MODIFY_DATA);
	}
}

static void RegisterMemProbe(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName("mem_probe");
	function.GetSignature().AddParameter("db", factory.ParseType("VARCHAR"));
	function.GetSignature().AddParameter("mode", factory.ParseType("VARCHAR"));
	function.SetBindCallback(MemProbeBind).SetInitGlobalCallback(AccessInitGlobal).SetExecCallback(AccessExec);
	conn.Register(function);
}

TEST_CASE("Stable C++API: virtual catalog nested schemas", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	tree_observed = TreeObserved();
	auto nested = VirtualCatalog::Create<TreeDatabase>(conn.GetFactory(), "vtree");
	nested.SetNestedSchemas(true);
	conn.Register(nested);
	auto flat = VirtualCatalog::Create<TreeDatabase>(conn.GetFactory(), "vflat");
	conn.Register(flat);

	SECTION("without nested schemas, DuckDB refuses nested paths and lists the schemas it is given") {
		REQUIRE_THROWS_WITH(conn.Execute("ATTACH 'x' AS flat (TYPE vflat)").Drain(),
		                    Catch::Matchers::Contains("no nested schemas"));
	}

	conn.Execute("ATTACH 'x' AS tree (TYPE vtree)").Drain();

	SECTION("a path resolves one level at a time") {
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM tree.main.t") == 1);
		tree_observed.finds.clear();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM tree.main.a.b.t") == 3);
		REQUIRE(std::find(tree_observed.finds.begin(), tree_observed.finds.end(), "a.b") != tree_observed.finds.end());
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM tree.main.a.t") == 2);
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM tree.main.nope.t").Drain(), Catch::Matchers::Contains("nope"));
	}
	SECTION("the schemas of every level are listed with their parents, parents first") {
		REQUIRE(QueryString(conn,
		                    "SELECT string_agg(schema_name || ':' || coalesce(parent_schema, '-'), ',' ORDER BY "
		                    "schema_name) FROM duckdb_schemas() WHERE database_name = 'tree'") == "a:main,b:a,main:-");
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'tree'") == 3);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'tree' AND internal") ==
		        1);
	}
	SECTION("schemas are created and dropped in their parent") {
		conn.Execute("CREATE SCHEMA tree.main.a.c").Drain();
		REQUIRE(tree_observed.created_parent == "a");
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM tree.main.a.c.t") == 3);
		REQUIRE_THROWS_WITH(conn.Execute("CREATE SCHEMA tree.main.a.c").Drain(),
		                    Catch::Matchers::Contains("already exists"));
		conn.Execute("CREATE SCHEMA IF NOT EXISTS tree.main.a.c").Drain();
		REQUIRE_THROWS_WITH(conn.Execute("CREATE SCHEMA tree.main.nope.c").Drain(), Catch::Matchers::Contains("nope"));
		conn.Execute("DROP SCHEMA tree.main.a.c").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'tree'") == 3);
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM tree.main.a.c.t").Drain(), Catch::Matchers::Contains("c"));
	}
	SECTION("a top-level CREATE SCHEMA reaches the create callback without a parent") {
		REQUIRE_THROWS_WITH(conn.Execute("CREATE SCHEMA tree.other").Drain(), Catch::Matchers::Contains("single root"));
	}
}

TEST_CASE("Stable C++API: virtual catalog databases are reached from table functions", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	RegisterMemProbe(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem)").Drain();
	conn.Execute("ATTACH 'y' AS mem2 (TYPE vmem)").Drain();
	access_records.clear();

	REQUIRE(QueryBigint(conn, "SELECT n FROM mem_probe('mem', 'read')") == 3);
	REQUIRE(QueryBigint(conn, "SELECT n FROM mem_probe('memory', 'read')") == 3);
	conn.Execute("BEGIN").Drain();
	REQUIRE(QueryBigint(conn, "SELECT n FROM mem_probe('mem', 'write')") == 3);
	REQUIRE_THROWS_AS(conn.Execute("SELECT n FROM mem_probe('mem2', 'write')").Drain(), Exception);
	conn.Execute("ROLLBACK").Drain();
	REQUIRE(access_records == std::vector<std::string> {"mem: auto reading mem reading", "memory: none",
	                                                    "mem: explicit reading mem writing"});

	// The statement of a call returns what the function says, and DuckDB checks what it registers
	REQUIRE(QueryBigint(conn, "CALL mem_probe('mem', 'changed')") == 3);
	conn.Execute("BEGIN TRANSACTION READ ONLY").Drain();
	REQUIRE_THROWS_AS(conn.Execute("SELECT n FROM mem_probe('mem', 'touch')").Drain(), Exception);
	conn.Execute("ROLLBACK").Drain();
}

TEST_CASE("Stable C++API: virtual catalog lists the attach options", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem, ROWS 4, default_schema main)").Drain();
	REQUIRE(observed.option_names == std::vector<std::string> {"default_schema", "rows"});
	conn.Execute("ATTACH 'y' AS mem2 (TYPE vmem)").Drain();
	REQUIRE(observed.option_names.empty());
	// Listing an option does not recognize it
	REQUIRE_THROWS_WITH(conn.Execute("ATTACH 'z' AS mem3 (TYPE vmem, unknown 1)").Drain(),
	                    Catch::Matchers::Contains("Unrecognized option"));
	REQUIRE(observed.option_names == std::vector<std::string> {"unknown"});
}

namespace {

// --- A database that looks itself up through SQL, on connections of its own ---

struct LookupObserved {
	Instance *instance = nullptr;
	int nesting = 0;
	int max_nesting = 0;
	int failed_lookups = 0;
};
LookupObserved lookup_observed;

class SelfLookupDatabase final : public VirtualDatabase {
public:
	explicit SelfLookupDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), main(*this, input.GetContext().GetFactory()) {
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<BareTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		LookUpMetadata();
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		LookUpMetadata();
		input.Add(main);
	}

	//! A metadata query that fails to find its table, on a connection independent of the statement
	void LookUpMetadata() {
		lookup_observed.nesting++;
		lookup_observed.max_nesting = std::max(lookup_observed.max_nesting, lookup_observed.nesting);
		// Bounded, so that a regression fails the test instead of overflowing the stack
		if (lookup_observed.nesting <= 3) {
			auto conn = lookup_observed.instance->Connect();
			try {
				conn.Execute("SELECT * FROM missing_metadata_table").Drain();
			} catch (std::exception &) {
				lookup_observed.failed_lookups++;
			}
		}
		lookup_observed.nesting--;
	}

	BareSchema main;
};

} // namespace

TEST_CASE("Stable C++API: a failed lookup on a connection of a virtual catalog does not re-enter it",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	lookup_observed = LookupObserved();
	lookup_observed.instance = &db;
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<SelfLookupDatabase>(conn.GetFactory(), "vselflookup");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS lake (TYPE vselflookup)").Drain();

	// The error of the inner lookup lists the schemas of the catalogs its own statement used, not those of the lake
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'lake'") == 1);
	REQUIRE(lookup_observed.max_nesting == 1);
	REQUIRE(lookup_observed.failed_lookups > 0);

	// A statement that used the lake does list its schemas for the hint of its own missing table
	lookup_observed.max_nesting = 0;
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM lake.main.missing").Drain(), Catch::Matchers::Contains("missing"));
	REQUIRE(lookup_observed.max_nesting == 1);
	conn.Execute("DETACH lake").Drain();
}

// --- A database whose schema has functions and macros ---

namespace {

struct CountUpGlobal {
	bool done = false;
};

// snapshots(): the rows 1, 2 and 3.
void CountUpBind(TableFunction::BindInput &input) {
	input.AddResultColumn("snapshot_id", input.GetContext().GetFactory().ParseType("BIGINT"));
}

void CountUpInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<CountUpGlobal>(CountUpGlobal {});
}

void CountUpExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<CountUpGlobal>();
	auto chunk = input.GetOutputChunk();
	auto vec = chunk.GetVector(0);
	if (global.done) {
		vec.SetSize(0);
		return;
	}
	global.done = true;
	auto data = vec.GetDataMutable<int64_t>();
	for (int64_t i = 0; i < 3; i++) {
		data[i] = i + 1;
	}
	vec.SetSize(3);
}

void FnTimesTenExec(ScalarFunction::ExecInput &input) {
	ScalarExecutor::Execute<int64_t, int64_t>(input, [](int64_t a) { return a * 10; });
}

// What the function schema saw, for the test to assert on.
struct FnObserved {
	std::string last_macro_sql;
	idx_t drops = 0;
	idx_t pushdowns = 0;
};
FnObserved fn_observed;

class FnSchema final : public VirtualSchemaEntry {
public:
	FnSchema(VirtualDatabase &database, Factory &factory) : VirtualSchemaEntry(database, "main") {
		auto bigint = factory.ParseType("BIGINT");
		auto snapshots_function = TableFunction::Create(factory);
		snapshots_function.SetName("snapshots")
		    .SetBindCallback(CountUpBind)
		    .SetInitGlobalCallback(CountUpInitGlobal)
		    .SetExecCallback(CountUpExec);
		snapshots = std::make_unique<VirtualFunctionEntry>(*this, std::move(snapshots_function));
		auto times_ten_function = ScalarFunction::Create(factory);
		times_ten_function.SetName("times_ten").SetExecCallback(FnTimesTenExec);
		times_ten_function.GetSignature().AddParameter("a", bigint).SetReturnType(bigint);
		times_ten = std::make_unique<VirtualFunctionEntry>(*this, std::move(times_ten_function));
		set_option = std::make_unique<VirtualFunctionEntry>(
		    *this, "CREATE MACRO set_option(option, value := NULL) AS TABLE SELECT option AS o, value AS v");
	}

	VirtualCatalogEntry *FindTable(TableFindInput &) override {
		return nullptr;
	}
	void ListTables(TableListInput &) override {
	}

	VirtualFunctionEntry *FindFunction(FunctionFindInput &input) override {
		for (auto entry : All()) {
			auto table_namespace = entry->GetFunctionKind() == VirtualFunctionEntry::FunctionKind::TABLE_FUNCTION ||
			                       entry->GetFunctionKind() == VirtualFunctionEntry::FunctionKind::TABLE_MACRO;
			if (entry->GetName() == input.GetName() &&
			    table_namespace == (input.GetKind() == FunctionNamespace::TABLE)) {
				return entry;
			}
		}
		return nullptr;
	}
	void ListFunctions(FunctionListInput &input) override {
		// Entries of the other namespace are skipped
		for (auto entry : All()) {
			input.Add(*entry);
		}
	}
	VirtualFunctionEntry &CreateMacro(MacroCreateInput &input) override {
		fn_observed.last_macro_sql = input.ToSQL();
		created.push_back(std::make_unique<VirtualFunctionEntry>(*this, fn_observed.last_macro_sql));
		return *created.back();
	}
	void DropFunction(VirtualFunctionEntry &function, FunctionDropInput &) override {
		for (auto it = created.begin(); it != created.end(); it++) {
			if (it->get() == &function) {
				fn_observed.drops++;
				dropped.push_back(std::move(*it));
				created.erase(it);
				return;
			}
		}
		throw std::runtime_error("built-in functions are not dropped");
	}

	std::vector<VirtualFunctionEntry *> All() {
		std::vector<VirtualFunctionEntry *> result {snapshots.get(), times_ten.get(), set_option.get()};
		for (auto &entry : created) {
			result.push_back(entry.get());
		}
		return result;
	}

	std::unique_ptr<VirtualFunctionEntry> snapshots;
	std::unique_ptr<VirtualFunctionEntry> times_ten;
	std::unique_ptr<VirtualFunctionEntry> set_option;
	std::vector<std::unique_ptr<VirtualFunctionEntry>> created;
	std::vector<std::unique_ptr<VirtualFunctionEntry>> dropped;
};

class FnDatabase final : public VirtualDatabase {
public:
	explicit FnDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), main(*this, input.GetContext().GetFactory()) {
		if (input.GetOption("pushdown")) {
			input.EnableQueryPushdown();
			input.EnableStatementPushdown();
		}
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<BareTransaction>();
	}
	void PushdownQuery(QueryPushdownInput &) override {
		fn_observed.pushdowns++;
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	FnSchema main;
};

} // namespace

TEST_CASE("Stable C++API: virtual catalog functions and macros", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<FnDatabase>(conn.GetFactory(), "vfn");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS lake (TYPE vfn)").Drain();
	fn_observed = FnObserved {};

	REQUIRE(QueryBigint(conn, "SELECT sum(snapshot_id)::BIGINT FROM lake.snapshots()") == 6);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM lake.main.snapshots()") == 3);
	REQUIRE(QueryBigint(conn, "SELECT lake.times_ten(4)") == 40);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM lake.set_option('a', 1) WHERE o = 'a' AND v = 1") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM lake.set_option('a') WHERE v IS NULL") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_functions() WHERE database_name = 'lake'") == 3);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_functions() WHERE database_name = 'lake' AND "
	                          "function_name = 'snapshots' AND function_type = 'table'") == 1);

	SECTION("unqualified names reach the schema on the search path") {
		conn.Execute("USE lake").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM snapshots()") == 3);
		REQUIRE(QueryBigint(conn, "SELECT times_ten(abs(-2))") == 20);
		conn.Execute("USE memory").Drain();
	}
	SECTION("a query that calls a function of the catalog is not pushed down") {
		conn.Execute("ATTACH 'x' AS pushed (TYPE vfn, pushdown true)").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM pushed.set_option('a', 1) WHERE o = 'a'") == 1);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM pushed.main.snapshots()") == 3);
		REQUIRE(fn_observed.pushdowns == 0);
	}
	SECTION("a scalar function is not a table function") {
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM lake.times_ten(1)").Drain(),
		                    Catch::Matchers::Contains("does not exist"));
	}
	SECTION("macros are created from the SQL the input renders, and dropped") {
		conn.Execute("CREATE MACRO lake.main.add_to(a BIGINT, b := 10) AS a + b, (a, b, c) AS a + b + c").Drain();
		CAPTURE(fn_observed.last_macro_sql);
		REQUIRE(fn_observed.last_macro_sql == "CREATE MACRO \"add_to\"(\"a\" BIGINT, \"b\" := 10) AS (a + b), "
		                                      "(\"a\", \"b\", \"c\") AS ((a + b) + c)");
		REQUIRE(QueryBigint(conn, "SELECT lake.add_to(1::BIGINT)") == 11);
		REQUIRE(QueryBigint(conn, "SELECT lake.add_to(1, 2, 3)::BIGINT") == 6);
		conn.Execute("CREATE MACRO lake.main.firsts(n) AS TABLE SELECT * FROM lake.snapshots() LIMIT n").Drain();
		REQUIRE(fn_observed.last_macro_sql.find("AS TABLE SELECT") != std::string::npos);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM lake.firsts(2)") == 2);
		conn.Execute("CREATE OR REPLACE MACRO lake.main.add_to(a) AS a * 2").Drain();
		REQUIRE(fn_observed.drops == 1);
		REQUIRE(QueryBigint(conn, "SELECT lake.add_to(21)::BIGINT") == 42);
		conn.Execute("DROP MACRO lake.main.add_to").Drain();
		conn.Execute("DROP MACRO TABLE lake.main.firsts").Drain();
		REQUIRE(fn_observed.drops == 3);
		REQUIRE_THROWS_WITH(conn.Execute("SELECT lake.add_to(1)").Drain(), Catch::Matchers::Contains("does not exist"));
		REQUIRE_THROWS_WITH(conn.Execute("DROP MACRO TABLE lake.main.set_option").Drain(),
		                    Catch::Matchers::Contains("built-in functions are not dropped"));
	}
	SECTION("a schema that overrides nothing has no functions and refuses macros") {
		auto bare = VirtualCatalog::Create<BareDatabase>(conn.GetFactory(), "vbare_fn");
		conn.Register(bare);
		conn.Execute("ATTACH 'x' AS bare (TYPE vbare_fn)").Drain();
		REQUIRE_THROWS_WITH(conn.Execute("SELECT bare.times_ten(1)").Drain(),
		                    Catch::Matchers::Contains("does not exist"));
		REQUIRE_THROWS_WITH(conn.Execute("CREATE MACRO bare.main.m() AS 1").Drain(),
		                    Catch::Matchers::Contains("not supported"));
	}
}

TEST_CASE("Stable C++API: virtual catalog query pushdown", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	observed.pushdowns = 0;
	observed.claim_pushdown = false;
	observed.pushdown_in_transaction = false;

	SECTION("a database without pushdown is not offered queries") {
		conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5)").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.numbers") == 5);
		REQUIRE(observed.pushdowns == 0);
	}

	SECTION("a query that is not claimed runs in DuckDB") {
		conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5, pushdown true)").Drain();
		REQUIRE(QueryBigint(conn, "SELECT sum(value)::BIGINT AS total FROM mem.main.numbers WHERE value > 11") == 39);
		REQUIRE(observed.pushdowns >= 1);
		REQUIRE(observed.pushdown_in_transaction);
		REQUIRE(observed.pushdown_columns == std::vector<std::string> {"total BIGINT"});
		REQUIRE(observed.pushdown_query.find("\"table_name\":\"numbers\"") != std::string::npos);
		REQUIRE(observed.pushdown_query.find("\"mem\"") == std::string::npos);
	}

	SECTION("a claimed query is replaced by the table function") {
		observed.claim_pushdown = true;
		conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5, pushdown true)").Drain();
		conn.Execute("CREATE TABLE local_one AS SELECT 1 AS one").Drain();
		// range(7) instead of the five rows of the table, for the input of the UNION that reads only from the database
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (SELECT value FROM mem.main.numbers UNION ALL SELECT one FROM "
		                          "local_one)") == 8);
		REQUIRE(QueryBigint(conn, "SELECT max(value) FROM (SELECT value FROM mem.main.numbers UNION ALL SELECT one "
		                          "FROM local_one)") == 6);
		REQUIRE(observed.pushdowns >= 2);
		// the whole query is claimed when it reads only from the database: one row per row of range(7)
		auto result = conn.Execute("SELECT count(*) FROM mem.main.numbers");
		idx_t rows = 0;
		for (auto chunk = result.FetchChunk(); chunk; chunk = result.FetchChunk()) {
			rows += chunk.GetRowCount();
		}
		REQUIRE(rows == 7);
	}
}

TEST_CASE("Stable C++API: virtual catalog statement pushdown and CONNECT", "[cpp_api][cpp_api_vcatalog]") {
	using Kind = VirtualDatabase::QueryPushdownInput::Kind;
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	observed.pushdowns = 0;
	observed.claim_pushdown = false;

	SECTION("statements are offered as SQL") {
		conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5, pushdown statements)").Drain();
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.numbers") == 5);
		REQUIRE(observed.pushdown_kind == Kind::QUERY);
		REQUIRE(observed.pushdown_sql.find("main.numbers") != std::string::npos);
		REQUIRE(observed.pushdown_sql.find("mem.") == std::string::npos);
		// a modification that is not claimed is bound as without pushdown: the table cannot be updated
		REQUIRE_THROWS_WITH(conn.Execute("UPDATE mem.main.numbers SET value = 1").Drain(),
		                    Catch::Matchers::Contains("not supported"));
		REQUIRE(observed.pushdown_sql.find("UPDATE main.numbers") != std::string::npos);
		REQUIRE(observed.pushdown_columns.empty());
		// a statement that is not claimed goes through the schema, as without pushdown
		conn.Execute("CREATE TABLE mem.main.made_here(i INTEGER)").Drain();
		REQUIRE(observed.pushdown_kind == Kind::STATEMENT);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem' AND "
		                          "table_name = 'made_here'") == 1);
		// references other than tables, joins and subqueries
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.numbers, (VALUES (1), (2)) v(x)") == 10);
		REQUIRE(QueryBigint(conn, "SELECT count(*) FROM mem.main.numbers, range(2)") == 10);
		observed.claim_pushdown = true;
		conn.Execute("CREATE TABLE mem.main.remote_only(i INTEGER)").Drain();
		REQUIRE(observed.pushdown_kind == Kind::STATEMENT);
		REQUIRE(observed.pushdown_sql.find("CREATE TABLE") != std::string::npos);
		// only the backing store knows the function
		auto result = conn.Execute("SELECT remote_only_function(value) FROM mem.main.numbers");
		idx_t rows = 0;
		for (auto chunk = result.FetchChunk(); chunk; chunk = result.FetchChunk()) {
			rows += chunk.GetRowCount();
		}
		REQUIRE(rows == 7);
	}

	SECTION("CONNECT offers the SQL as written") {
		conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5, pushdown connect)").Drain();
		conn.Execute("CONNECT mem").Drain();
		observed.claim_pushdown = true;
		observed.connected_at_query_end = false;
		auto result = conn.Execute("SELECT whatever FROM wherever");
		idx_t rows = 0;
		for (auto chunk = result.FetchChunk(); chunk; chunk = result.FetchChunk()) {
			rows += chunk.GetRowCount();
		}
		REQUIRE(rows == 7);
		REQUIRE(observed.pushdown_kind == Kind::CONNECT);
		REQUIRE(observed.pushdown_sql == "SELECT whatever FROM wherever");
		observed.claim_pushdown = false;
		REQUIRE_THROWS_WITH(conn.Execute("SELECT 1").Drain(), Catch::Matchers::Contains("did not take the statement"));
		// the state is told when a query ends, which also finds the database it is connected to
		REQUIRE(observed.connected_at_query_end);
		conn.Execute("DISCONNECT").Drain();
		REQUIRE(!observed.connected_at_query_end);
		REQUIRE(QueryBigint(conn, "SELECT 2::BIGINT") == 2);
	}
}

TEST_CASE("Stable C++API: virtual catalog indexes need the schema to create them", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<NullableDatabase>(conn.GetFactory(), "vnullable_index");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS n (TYPE vnullable_index)").Drain();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_indexes() WHERE database_name = 'n'") == 0);
	REQUIRE_THROWS_WITH(conn.Execute("DROP INDEX n.main.missing").Drain(), Catch::Matchers::Contains("does not exist"));
	REQUIRE_THROWS_WITH(conn.Execute("CREATE INDEX idx ON n.main.numbers (value)").Drain(),
	                    Catch::Matchers::Contains("Creating indexes is not supported"));
}

TEST_CASE("Stable C++API: virtual catalog tables report their number of rows", "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	conn.Execute("ATTACH 'x' AS mem (TYPE vmem, rows 7)").Drain();

	auto calls = observed.cardinality_calls;
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem' AND estimated_size = "
	                          "7") == 2);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mem' AND table_name = "
	                          "'opaque' AND estimated_size IS NULL") == 1);
	REQUIRE(observed.cardinality_calls > calls);
}

namespace {

// --- A database whose schema keeps user types ---

struct TypeObserved {
	int creates = 0;
	int drops = 0;
	int cascade_drops = 0;
	int finds = 0;
	std::string created_text;
};
TypeObserved type_observed;

class TypeSchema final : public VirtualSchemaEntry {
public:
	TypeSchema(VirtualDatabase &database, Factory &factory) : VirtualSchemaEntry(database, "main") {
		types.emplace("mood", factory.ParseType("ENUM('sad', 'ok', 'happy')"));
	}

	VirtualCatalogEntry *FindTable(TableFindInput &) override {
		return nullptr;
	}
	void ListTables(TableListInput &) override {
	}
	std::optional<LogicalType> FindType(TypeFindInput &input) override {
		type_observed.finds++;
		std::lock_guard<std::mutex> guard(lock);
		auto entry = types.find(std::string(input.GetName()));
		if (entry == types.end()) {
			return std::nullopt;
		}
		return entry->second.Copy();
	}
	void ListTypes(TypeListInput &input) override {
		std::lock_guard<std::mutex> guard(lock);
		for (auto &entry : types) {
			input.Add(entry.first, entry.second);
		}
	}
	void CreateType(TypeCreateInput &input) override {
		auto type = input.GetType();
		std::lock_guard<std::mutex> guard(lock);
		type_observed.creates++;
		type_observed.created_text = type.ToText();
		types.erase(std::string(input.GetName()));
		types.emplace(std::string(input.GetName()), std::move(type));
	}
	void DropType(TypeDropInput &input) override {
		std::lock_guard<std::mutex> guard(lock);
		type_observed.drops++;
		if (input.IsCascade()) {
			type_observed.cascade_drops++;
		}
		types.erase(std::string(input.GetName()));
	}

	std::mutex lock;
	std::map<std::string, LogicalType> types;
};

class TypeDatabase final : public VirtualDatabase {
public:
	explicit TypeDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), main(*this, input.GetContext().GetFactory()) {
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<BareTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	TypeSchema main;
};

} // namespace

TEST_CASE("Stable C++API: virtual catalog types are found, listed, created and dropped",
          "[cpp_api][cpp_api_vcatalog]") {
	type_observed = TypeObserved();
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<TypeDatabase>(conn.GetFactory(), "vtypes");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS v (TYPE vtypes)").Drain();

	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (SELECT UNNEST(enum_range(NULL::v.main.mood)))") == 3);
	REQUIRE(type_observed.finds > 0);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT 'meh'::v.main.mood").Drain(),
	                    Catch::Matchers::Contains("Could not convert"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT NULL::v.main.nope").Drain(), Catch::Matchers::Contains("nope"));
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_types() WHERE database_name = 'v'") == 1);

	conn.Execute("CREATE TYPE v.main.point AS STRUCT(x INTEGER, y INTEGER)").Drain();
	REQUIRE(type_observed.creates == 1);
	REQUIRE(type_observed.created_text == "STRUCT(x INTEGER, y INTEGER)");
	REQUIRE(QueryBigint(conn, "SELECT ({'x': 1, 'y': 2}::v.main.point).y::BIGINT") == 2);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_types() WHERE database_name = 'v'") == 2);
	REQUIRE_THROWS_WITH(conn.Execute("CREATE TYPE v.main.point AS ENUM ('a')").Drain(),
	                    Catch::Matchers::Contains("already exists"));
	conn.Execute("CREATE TYPE IF NOT EXISTS v.main.point AS ENUM ('a')").Drain();
	REQUIRE(type_observed.creates == 1);

	conn.Execute("DROP TYPE v.main.point CASCADE").Drain();
	REQUIRE(type_observed.drops == 1);
	REQUIRE(type_observed.cascade_drops == 1);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT NULL::v.main.point").Drain(), Catch::Matchers::Contains("point"));
	conn.Execute("DROP TYPE IF EXISTS v.main.point").Drain();
	REQUIRE(type_observed.drops == 1);
}

TEST_CASE("Stable C++API: virtual catalog types are not created or dropped unless supported",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<BareDatabase>(conn.GetFactory(), "vbare");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS bare (TYPE vbare)").Drain();

	REQUIRE_THROWS_WITH(conn.Execute("CREATE TYPE bare.main.mood AS ENUM ('a')").Drain(),
	                    Catch::Matchers::Contains("Creating types is not supported"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT NULL::bare.main.mood").Drain(), Catch::Matchers::Contains("mood"));
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM duckdb_types() WHERE database_name = 'bare'") == 0);
}

// mem_pushed(columns): one row of BIGINT columns x0, x1, ..., with projection pushdown
static void MemPushedBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto columns = input.GetConstantArgument(0).Get<int64_t>();
	for (int64_t i = 0; i < columns; i++) {
		input.AddResultColumn("x" + std::to_string(i), factory.ParseType("BIGINT"));
	}
}

static void MemPushedExec(TableFunction::ExecInput &input) {
	auto &done = input.GetGlobalState<bool>();
	auto chunk = input.GetOutputChunk();
	for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
		auto vec = chunk.GetVector(i);
		if (!done) {
			vec.GetDataMutable<int64_t>()[0] = 1;
		}
		vec.SetSize(done ? 0 : 1);
	}
	done = true;
}

static std::string ExplainText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute("EXPLAIN " + sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	return chunk.GetVector(1).GetValue(0).ToText();
}

TEST_CASE("Stable C++API: virtual catalog query pushdown names the columns of the query",
          "[cpp_api][cpp_api_vcatalog]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterMem(conn);
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName("mem_pushed").SetProjectionPushdown(true);
	function.GetSignature().AddParameter("columns", factory.ParseType("BIGINT"));
	function.SetBindCallback(MemPushedBind).SetInitGlobalCallback(AccessInitGlobal).SetExecCallback(MemPushedExec);
	conn.Register(function);
	observed.claim_pushdown = true;
	observed.pushdown_function = "mem_pushed";
	conn.Execute("ATTACH 'somewhere' AS mem (TYPE vmem, rows 5, pushdown true)").Drain();

	SECTION("unique names name the columns of the function") {
		auto plan = ExplainText(conn, "SELECT value AS total FROM mem.main.numbers");
		REQUIRE(plan.find("Projections: total") != std::string::npos);
		REQUIRE(plan.find("c0") == std::string::npos);
		REQUIRE(QueryBigint(conn, "SELECT value AS total FROM mem.main.numbers") == 1);
	}

	SECTION("duplicate names fall back to positional names") {
		auto plan = ExplainText(conn, "SELECT value AS v, value AS V FROM mem.main.numbers");
		REQUIRE(plan.find("Projections:") != std::string::npos);
		REQUIRE(plan.find("c0") != std::string::npos);
		REQUIRE(plan.find("c1") != std::string::npos);
		auto result = conn.Execute("SELECT value AS v, value AS V FROM mem.main.numbers");
		auto chunk = result.FetchChunk();
		REQUIRE(chunk.GetRowCount() == 1);
		REQUIRE(chunk.GetVector(1).GetValue(0).Get<int64_t>() == 1);
	}
}
