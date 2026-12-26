#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: a VirtualCatalog whose inserts write parquet files.
// PlanModification and PlanCreateTableAs declare the write stage, and the
// modification receives the files through SinkInput::GetWrittenFiles. The
// files are read back with read_parquet and parquet_metadata. PlanRowChanges
// sees the updates and deletes, and can refuse them before they run.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct LakeObserved {
	int plans = 0;
	int create_table_as_plans = 0;
	std::string create_table_as_columns;
	std::vector<std::string> create_table_as_partition_keys;
	std::vector<std::string> create_table_as_options;
	bool writes_files = false;
	std::vector<VirtualTableModification::WrittenFile> files;
	int live_modifications = 0;
	//! Whether the begin callback chooses the path and the field ids of each execution, and how many it chose
	bool begin_chooses_path = false;
	int begin_paths = 0;
	//! What setting a generic option in the begin callback threw
	std::string begin_generic_option_error;
	//! The PARTITION_PATH the plan of events names its directories with; hive directories when empty
	std::string partition_path;
	std::string plan_table_name;
	//! The ids of the rows the sink received as rows, within the inline row limit
	std::vector<int64_t> held_ids;
	//! What PlanRowChanges saw: "<kind> <statement> <returning> <table>" per call
	std::vector<std::string> row_changes;
	//! Whether PlanRowChanges refuses the statement
	bool refuse_row_changes = false;
};
LakeObserved lake_observed;

int64_t LakeQueryBigint(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	return chunk.GetVector(0).GetValue(0).Get<int64_t>();
}

std::string LakeFileList() {
	std::string result = "[";
	for (auto &file : lake_observed.files) {
		result += (result.size() > 1 ? ", '" : "'") + file.path + "'";
	}
	return result + "]";
}

// The rows live in the files: the scan finds none
void LakeScanExec(TableFunction::ExecInput &) {
}

class LakeModification final : public VirtualTableModification {
public:
	LakeModification() {
		lake_observed.live_modifications++;
	}
	~LakeModification() override {
		lake_observed.live_modifications--;
	}

	void Sink(SinkInput &input) override {
		if (input.HoldsRows()) {
			auto chunk = input.GetChunk();
			REQUIRE(chunk.GetVectorCount() == 2);
			for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
				lake_observed.held_ids.push_back(chunk.GetVector(0).GetValue(row).Get<int64_t>());
			}
			REQUIRE_THROWS_WITH(input.GetWrittenFiles(), Catch::Contains("holds the rows"));
			return;
		}
		for (auto &file : input.GetWrittenFiles()) {
			lake_observed.files.push_back(std::move(file));
		}
	}
};

class LakeSchema;

//! The files of a table go to a directory of its own; those of `events` are partitioned by `part`
class LakeTable final : public VirtualTableEntry {
public:
	LakeTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info, std::string directory, std::string format)
	    : VirtualTableEntry(schema, info), directory(std::move(directory)), format(std::move(format)) {
	}

	void PlanModification(ModifyPlanInput &input) override {
		lake_observed.plans++;
		auto &factory = input.GetContext().GetFactory();
		REQUIRE_FALSE(input.IsCreateTableAs());
		REQUIRE_THROWS_WITH(input.GetColumnCount(), Catch::Contains("no CREATE TABLE AS"));
		lake_observed.plan_table_name = std::string(input.GetTableName());
		input.WriteFiles(format, directory);
		if (GetName() == "small") {
			// Inserts of up to 3 rows reach the sink as rows; rotated files otherwise
			input.SetWriteOption("FILE_SIZE_BYTES", Value::Create(factory, int64_t(1000000)));
			input.SetOrderBy("id DESC");
			input.SetInlineRowLimit(3);
			return;
		}
		if (GetName() == "grouped") {
			// One file whose row groups are limited by their size in bytes only
			input.SetWriteOption("ROW_GROUP_SIZE_BYTES", Value::Create(factory, varchar_t("100MB")));
			return;
		}
		input.SetWriteOption("FILENAME_PATTERN", Value::Create(factory, varchar_t("data_{uuidv7}")));
		// Each insert adds files to the directory that earlier inserts wrote to
		input.SetWriteOption("OVERWRITE_OR_IGNORE", Value::Create(factory, true));
		if (GetName() != "events") {
			input.SetWriteOption("PER_THREAD_OUTPUT", Value::Create(factory, true));
			return;
		}
		input.SetWriteOption("PARTITION_BY", Value::Create(factory, varchar_t("part")));
		if (!lake_observed.partition_path.empty()) {
			input.SetWriteOption("PARTITION_PATH", Value::Create(factory, varchar_t(lake_observed.partition_path)));
		}
		std::vector<std::pair<std::string, Value>> field_ids;
		field_ids.emplace_back("id", Value::Create(factory, int32_t(1)));
		input.SetWriteOption("FIELD_IDS", Value::CreateStruct(factory, field_ids));
	}

	void PlanRowChanges(RowChangesPlanInput &input) override {
		auto kind = input.GetKind() == Modification::DELETE_ROWS ? "DELETE" : "UPDATE";
		REQUIRE(input.GetKind() != Modification::INSERT_ROWS);
		auto statement = input.GetStatementType() == StatementType::MERGE_INTO ? "MERGE_INTO"
		                 : input.GetStatementType() == StatementType::DELETE   ? "DELETE"
		                 : input.GetStatementType() == StatementType::UPDATE   ? "UPDATE"
		                                                                       : "OTHER";
		lake_observed.row_changes.push_back(std::string(kind) + " " + statement + " " +
		                                    (input.IsReturning() ? "true" : "false") + " " +
		                                    std::string(input.GetTableName()));
		if (lake_observed.refuse_row_changes) {
			throw NotImplementedException(std::string("Lake refuses ") + kind + " in " + statement);
		}
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override;

	std::string directory;
	std::string format;
};

class LakeSchema final : public VirtualSchemaEntry {
public:
	LakeSchema(VirtualDatabase &database, Factory &factory, const VirtualScanFunction &scan, std::string root)
	    : VirtualSchemaEntry(database, "main"), scan(scan), root(std::move(root)) {
		VirtualTableInfo info("events");
		info.AddColumn("id", factory.ParseType("BIGINT"));
		info.AddColumn("part", factory.ParseType("VARCHAR"));
		info.SetRowId();
		info.SetScanFunction(scan);
		tables["events"] = std::make_unique<LakeTable>(*this, info, this->root + "/events", "parquet");
		VirtualTableInfo notes_info("notes");
		notes_info.AddColumn("id", factory.ParseType("BIGINT"));
		notes_info.SetScanFunction(scan);
		tables["notes"] = std::make_unique<LakeTable>(*this, notes_info, this->root + "/notes", "csv");
		VirtualTableInfo broken_info("broken");
		broken_info.AddColumn("id", factory.ParseType("BIGINT"));
		broken_info.SetScanFunction(scan);
		tables["broken"] = std::make_unique<LakeTable>(*this, broken_info, this->root + "/broken", "no_such_format");
		VirtualTableInfo small_info("small");
		small_info.AddColumn("id", factory.ParseType("BIGINT"));
		small_info.AddColumn("label", factory.ParseType("VARCHAR"));
		small_info.SetScanFunction(scan);
		tables["small"] = std::make_unique<LakeTable>(*this, small_info, this->root + "/small", "parquet");
		VirtualTableInfo grouped_info("grouped");
		grouped_info.AddColumn("id", factory.ParseType("BIGINT"));
		grouped_info.SetScanFunction(scan);
		tables["grouped"] =
		    std::make_unique<LakeTable>(*this, grouped_info, this->root + "/grouped.parquet", "parquet");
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

	void PlanCreateTableAs(ModifyPlanInput &input) override {
		lake_observed.create_table_as_plans++;
		REQUIRE(input.IsCreateTableAs());
		lake_observed.plan_table_name = std::string(input.GetTableName());
		lake_observed.create_table_as_columns.clear();
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			lake_observed.create_table_as_columns += std::string(i ? " " : "") + std::string(input.GetColumnName(i)) +
			                                         ":" + std::string(input.GetColumnType(i).GetName());
		}
		lake_observed.create_table_as_partition_keys = input.GetKeys(TableClause::PARTITIONED_BY);
		lake_observed.create_table_as_options.clear();
		for (auto &option : input.GetOptions()) {
			lake_observed.create_table_as_options.push_back(option.first + "=" + option.second.ToText());
		}
		// One file of the rows, and a column computed from them
		input.WriteFiles("parquet", root + "/created.parquet");
		input.AddWriteColumn("a", "a");
		input.AddWriteColumn("doubled", "a * 2");
	}

	VirtualTableEntry &CreateTable(TableCreateInput &input) override {
		auto name = std::string(input.GetName());
		VirtualTableInfo info(name);
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			info.AddColumn(std::string(input.GetColumnName(i)), input.GetColumnType(i));
		}
		info.SetScanFunction(scan);
		auto &slot = tables[name];
		slot = std::make_unique<LakeTable>(*this, info, root + "/" + name, "parquet");
		return *slot;
	}

	const VirtualScanFunction &scan;
	std::string root;
	std::map<std::string, std::unique_ptr<LakeTable>> tables;
};

std::unique_ptr<VirtualTableModification> LakeTable::BeginModification(ModifyBeginInput &input) {
	lake_observed.writes_files = input.WritesFiles();
	if (lake_observed.begin_chooses_path && input.WritesFiles()) {
		auto &factory = input.GetContext().GetFactory();
		auto n = ++lake_observed.begin_paths;
		// A CREATE TABLE AS writes one file, an insert into events a partitioned directory
		auto &root = static_cast<LakeSchema &>(GetSchema()).root;
		auto single_file = GetName() != "events";
		input.SetWritePath(root + "/begin_" + std::to_string(n) + (single_file ? ".parquet" : ""));
		std::vector<std::pair<std::string, Value>> field_ids;
		field_ids.emplace_back(single_file ? "a" : "id", Value::Create(factory, int32_t(100 + n)));
		input.SetWriteOption("field_ids", Value::CreateStruct(factory, field_ids));
		try {
			input.SetWriteOption("PARTITION_BY", Value::Create(factory, varchar_t("part")));
		} catch (std::exception &ex) {
			lake_observed.begin_generic_option_error = ex.what();
		}
	}
	return std::make_unique<LakeModification>();
}

class LakeTransaction final : public VirtualCatalogTransaction {
public:
	void Commit(Context &) override {
	}
	void Rollback(Context &) override {
	}
};

std::string lake_root;

class LakeDatabase final : public VirtualDatabase {
public:
	explicit LakeDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())),
	      main(*this, input.GetContext().GetFactory(), scan, lake_root) {
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetProjectionPushdown(true);
		function.SetExecCallback(LakeScanExec);
		return function;
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<LakeTransaction>();
	}

	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}

	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	LakeSchema main;
};

} // namespace

TEST_CASE("Stable C++API: virtual catalog inserts write files", "[cpp_api][cpp_api_vcatalog]") {
	lake_observed = LakeObserved();
	lake_root = duckdb::TestCreatePath("cpp_vcatalog_lake");
	duckdb::TestCreateDirectory(lake_root);
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<LakeDatabase>(conn.GetFactory(), "vlake");
	catalog.SetTableClauseSupported(TableClause::PARTITIONED_BY).SetTableClauseSupported(TableClause::WITH_OPTIONS);
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS lake (TYPE vlake)").Drain();

	SECTION("an insert writes partitioned files with field ids") {
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.events SELECT range, 'p' || (range % 3) FROM range(300)") ==
		        300);
		REQUIRE(lake_observed.plans == 1);
		REQUIRE(lake_observed.writes_files);
		REQUIRE(lake_observed.live_modifications == 0);
		REQUIRE(lake_observed.files.size() == 3);
		std::map<std::string, idx_t> rows_per_part;
		for (auto &file : lake_observed.files) {
			REQUIRE(file.path.find(lake_root + "/events/part=") == 0);
			REQUIRE(file.path.find("data_") != std::string::npos);
			REQUIRE(file.file_size > file.footer_size);
			REQUIRE(file.partition_keys.size() == 1);
			rows_per_part[file.partition_keys.at("part")] += file.row_count;
			// The statistics of the id column, and how many row groups the file has
			REQUIRE(file.column_statistics.count("\"id\"") == 1);
			REQUIRE(file.column_statistics.at("\"id\"").count("min") == 1);
			REQUIRE(file.extra_info.count("row_group_count") == 1);
			REQUIRE(file.extra_info.at("row_group_count").ToText() == "1");
		}
		REQUIRE(rows_per_part == std::map<std::string, idx_t> {{"p0", 100}, {"p1", 100}, {"p2", 100}});
		auto files = LakeFileList();
		REQUIRE(LakeQueryBigint(conn, "SELECT count(*) FROM read_parquet(" + files +
		                                  ") WHERE id % 3 = 1 AND part = "
		                                  "'p1'") == 100);
		REQUIRE(LakeQueryBigint(conn, "SELECT sum(row_group_num_rows)::BIGINT FROM (SELECT DISTINCT file_name, "
		                              "row_group_id, row_group_num_rows FROM parquet_metadata(" +
		                                  files + "))") == 300);
		REQUIRE(LakeQueryBigint(conn, "SELECT max(field_id)::BIGINT FROM parquet_schema(" + files + ")") == 1);

		// A prepared insert runs again, into new files
		auto statements = conn.ParseSQL("INSERT INTO lake.events SELECT range, 'p0' FROM range(10)");
		auto prepared = conn.Prepare(statements.Next());
		lake_observed.files.clear();
		REQUIRE(prepared.Execute().FetchChunk().GetVector(0).GetValue(0).Get<int64_t>() == 10);
		REQUIRE(prepared.Execute().FetchChunk().GetVector(0).GetValue(0).Get<int64_t>() == 10);
		// The catalog has no version, so each execution plans the insert again
		REQUIRE(lake_observed.plans == 4);
		REQUIRE(lake_observed.files.size() == 2);
		REQUIRE(lake_observed.files[0].path != lake_observed.files[1].path);
	}

	SECTION("ROW_GROUP_SIZE_BYTES alone cuts the row groups by their size, without the row default of COPY") {
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.grouped SELECT range FROM range(300000)") == 300000);
		REQUIRE(lake_observed.files.size() == 1);
		REQUIRE(lake_observed.files[0].row_count == 300000);
		REQUIRE(LakeQueryBigint(conn, "SELECT count(DISTINCT row_group_id) FROM parquet_metadata('" + lake_root +
		                                  "/grouped.parquet')") == 1);
	}

	SECTION("PARTITION_PATH names the partition directories") {
		lake_observed.partition_path = "'dir_' || part";
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.events SELECT range, 'p' || (range % 2) FROM range(10)") == 10);
		REQUIRE(lake_observed.files.size() == 2);
		for (auto &file : lake_observed.files) {
			auto part = file.partition_keys.at("part");
			REQUIRE(file.path.find(lake_root + "/events/dir_" + part + "/data_") == 0);
			REQUIRE(file.row_count == 5);
		}
		// One over a column that is not a partition column fails the statement
		lake_observed.partition_path = "'dir_' || id";
		REQUIRE_THROWS_WITH(LakeQueryBigint(conn, "INSERT INTO lake.events VALUES (1, 'p0')"),
		                    Catch::Contains("is not a PARTITION_BY column"));
	}

	SECTION("an insert action of MERGE INTO writes files") {
		REQUIRE(LakeQueryBigint(conn, "MERGE INTO lake.events USING (SELECT range AS id FROM range(5)) s ON "
		                              "events.id = s.id WHEN NOT MATCHED THEN INSERT VALUES (s.id, 'merged')") == 5);
		REQUIRE(lake_observed.plans == 1);
		REQUIRE(lake_observed.files.size() == 1);
		REQUIRE(lake_observed.files[0].row_count == 5);
		REQUIRE(lake_observed.files[0].partition_keys.at("part") == "merged");
		// an insert-only MERGE INTO plans no row changes
		REQUIRE(lake_observed.row_changes.empty());
	}

	SECTION("CREATE TABLE AS plans on the schema, before the table exists") {
		REQUIRE(LakeQueryBigint(conn, "CREATE TABLE lake.created AS SELECT range AS a FROM range(4)") == 4);
		REQUIRE(lake_observed.create_table_as_plans == 1);
		REQUIRE(lake_observed.plans == 0);
		REQUIRE(lake_observed.create_table_as_columns == "a:BIGINT");
		REQUIRE(lake_observed.plan_table_name == "created");
		REQUIRE(lake_observed.files.size() == 1);
		REQUIRE(LakeQueryBigint(conn, "SELECT sum(doubled)::BIGINT FROM read_parquet('" + lake_root +
		                                  "/created.parquet')") == 12);
		// The table created writes its rows to files of its own
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.created VALUES (1)") == 1);
		REQUIRE(lake_observed.plans == 1);
	}

	SECTION("the begin callback chooses the path and the field ids of each execution") {
		lake_observed.begin_chooses_path = true;
		// The plan names created.parquet; the begin callback writes begin_1.parquet once the table exists
		REQUIRE(LakeQueryBigint(conn, "CREATE TABLE lake.staged AS SELECT range AS a FROM range(4)") == 4);
		REQUIRE(lake_observed.begin_paths == 1);
		REQUIRE(lake_observed.begin_generic_option_error.find("no option of the copy function") != std::string::npos);
		REQUIRE(lake_observed.files.size() == 1);
		REQUIRE(lake_observed.files[0].path == lake_root + "/begin_1.parquet");
		REQUIRE(LakeQueryBigint(conn, "SELECT sum(doubled)::BIGINT FROM read_parquet('" + lake_root +
		                                  "/begin_1.parquet')") == 12);
		REQUIRE(LakeQueryBigint(conn, "SELECT max(field_id)::BIGINT FROM parquet_schema('" + lake_root +
		                                  "/begin_1.parquet')") == 101);

		// A prepared insert writes each execution to the directory its begin chose, with its field ids
		auto statements = conn.ParseSQL("INSERT INTO lake.events SELECT range, 'p0' FROM range(10)");
		auto prepared = conn.Prepare(statements.Next());
		for (int n = 2; n <= 3; n++) {
			lake_observed.files.clear();
			REQUIRE(prepared.Execute().FetchChunk().GetVector(0).GetValue(0).Get<int64_t>() == 10);
			REQUIRE(lake_observed.begin_paths == n);
			REQUIRE(lake_observed.files.size() == 1);
			auto directory = lake_root + "/begin_" + std::to_string(n) + "/part=p0/";
			REQUIRE(lake_observed.files[0].path.find(directory) == 0);
			REQUIRE(LakeQueryBigint(conn, "SELECT max(field_id)::BIGINT FROM parquet_schema('" +
			                                  lake_observed.files[0].path + "')") == 100 + n);
		}
	}

	SECTION("CREATE TABLE AS plans with the clauses of the table") {
		REQUIRE(LakeQueryBigint(conn,
		                        "CREATE TABLE lake.created PARTITIONED BY (a) WITH (k = 'v') AS SELECT range AS a "
		                        "FROM range(4)") == 4);
		REQUIRE(lake_observed.create_table_as_partition_keys == std::vector<std::string> {"a"});
		REQUIRE(lake_observed.create_table_as_options == std::vector<std::string> {"k=v"});
		REQUIRE_THROWS_WITH(conn.Execute("CREATE TABLE lake.sorted SORTED BY (a) AS SELECT 1 AS a").Drain(),
		                    Catch::Contains("SORTED BY is not supported"));
		REQUIRE(lake_observed.create_table_as_plans == 1);
	}

	SECTION("an insert writes CSV files") {
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.notes SELECT range FROM range(50)") == 50);
		REQUIRE_FALSE(lake_observed.files.empty());
		idx_t rows = 0;
		for (auto &file : lake_observed.files) {
			REQUIRE(file.path.find(lake_root + "/notes/data_") == 0);
			REQUIRE(file.file_size > 0);
			REQUIRE(file.column_statistics.empty());
			rows += file.row_count;
		}
		REQUIRE(rows == 50);
		REQUIRE(LakeQueryBigint(conn, "SELECT sum(id)::BIGINT FROM read_csv(" + LakeFileList() + ")") == 1225);
	}

	SECTION("an inline row limit hands small inserts to the sink as rows") {
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.small VALUES (1, 'a'), (3, 'c'), (2, 'b')") == 3);
		REQUIRE(lake_observed.plan_table_name == "small");
		REQUIRE(lake_observed.held_ids == std::vector<int64_t> {3, 2, 1});
		REQUIRE(lake_observed.files.empty());
		REQUIRE(LakeQueryBigint(conn, "SELECT count(*) FROM glob('" + lake_root + "/small/**')") == 0);
		REQUIRE(LakeQueryBigint(conn, "INSERT INTO lake.small SELECT range, 'x' FROM range(4)") == 4);
		REQUIRE(lake_observed.held_ids.size() == 3);
		REQUIRE(lake_observed.files.size() == 1);
		REQUIRE(lake_observed.files[0].row_count == 4);
		REQUIRE(lake_observed.live_modifications == 0);
	}

	SECTION("the write stage fails the statement") {
		REQUIRE_THROWS_WITH(conn.Execute("INSERT INTO lake.broken VALUES (1)").Drain(),
		                    Catch::Contains("no_such_format"));
		REQUIRE(lake_observed.live_modifications == 0);
	}
}

TEST_CASE("Stable C++API: virtual catalog plans updates and deletes", "[cpp_api][cpp_api_vcatalog]") {
	lake_observed = LakeObserved();
	lake_root = duckdb::TestCreatePath("cpp_vcatalog_lake_row_changes");
	duckdb::TestCreateDirectory(lake_root);
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto catalog = VirtualCatalog::Create<LakeDatabase>(conn.GetFactory(), "vlake");
	conn.Register(catalog);
	conn.Execute("ATTACH 'x' AS lake (TYPE vlake)").Drain();

	SECTION("plain EXPLAIN plans the change, so a refusal fails it") {
		lake_observed.refuse_row_changes = true;
		REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN DELETE FROM lake.events WHERE id = 1").Drain(),
		                    Catch::Contains("Lake refuses DELETE in DELETE"));
		REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN UPDATE lake.events SET part = 'x'").Drain(),
		                    Catch::Contains("Lake refuses UPDATE in UPDATE"));
		REQUIRE(lake_observed.row_changes ==
		        std::vector<std::string> {"DELETE DELETE false events", "UPDATE UPDATE false events"});
		// PlanModification never sees an update or a delete
		REQUIRE(lake_observed.plans == 0);
	}

	SECTION("a change that is not refused plans and runs") {
		conn.Execute("EXPLAIN DELETE FROM lake.events WHERE id = 1").Drain();
		conn.Execute("UPDATE lake.events SET part = 'x' WHERE id = 1").Drain();
		REQUIRE(lake_observed.row_changes ==
		        std::vector<std::string> {"DELETE DELETE false events", "UPDATE UPDATE false events"});
		REQUIRE(lake_observed.plans == 0);
	}

	SECTION("RETURNING is reported") {
		conn.Execute("EXPLAIN DELETE FROM lake.events RETURNING id").Drain();
		conn.Execute("EXPLAIN UPDATE lake.events SET part = 'x' RETURNING id").Drain();
		REQUIRE(lake_observed.row_changes ==
		        std::vector<std::string> {"DELETE DELETE true events", "UPDATE UPDATE true events"});
	}

	SECTION("the update and delete actions of MERGE INTO report MERGE INTO") {
		conn.Execute("EXPLAIN MERGE INTO lake.events USING (SELECT range AS id FROM range(5)) s ON events.id = s.id "
		             "WHEN MATCHED AND s.id = 1 THEN UPDATE SET part = 'u' WHEN MATCHED THEN DELETE "
		             "WHEN NOT MATCHED THEN INSERT VALUES (s.id, 'merged')")
		    .Drain();
		auto changes = lake_observed.row_changes;
		std::sort(changes.begin(), changes.end());
		REQUIRE(changes ==
		        std::vector<std::string> {"DELETE MERGE_INTO false events", "UPDATE MERGE_INTO false events"});
		// the insert action is planned as an insert
		REQUIRE(lake_observed.plans == 1);
	}

	SECTION("a refused MERGE INTO leaves later statements their own type") {
		lake_observed.refuse_row_changes = true;
		REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN MERGE INTO lake.events USING (SELECT 1 AS id) s ON events.id = s.id "
		                                 "WHEN MATCHED THEN UPDATE SET part = 'u'")
		                        .Drain(),
		                    Catch::Contains("Lake refuses UPDATE in MERGE_INTO"));
		REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN DELETE FROM lake.events").Drain(),
		                    Catch::Contains("Lake refuses DELETE in DELETE"));
		lake_observed.refuse_row_changes = false;
		conn.Execute("EXPLAIN UPDATE lake.events SET part = 'x'").Drain();
		REQUIRE(lake_observed.row_changes.back() == "UPDATE UPDATE false events");
	}
}
