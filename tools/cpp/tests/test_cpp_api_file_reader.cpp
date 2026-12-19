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
// Stable C++ API tests: a table function that lists the files a multi-file reader reads, called from SQL and as the
// scan of a virtual catalog table.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

int64_t QueryBigint(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(static_cast<bool>(chunk));
	REQUIRE(chunk.GetRowCount() == 1);
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.IsValid(0));
	return view.Data<int64_t>()[view.SelAt(0)];
}

//! The files of a scan, one per chunk
struct FileListData {
	std::vector<std::string> files;
	bool operator==(const FileListData &other) const {
		return files == other.files;
	}
};
struct FileListGlobal {
	size_t position = 0;
};

void FileListInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<FileListGlobal>();
}

void FileListExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<FileListData>();
	auto &global = input.GetGlobalState<FileListGlobal>();
	auto vector = input.GetOutputChunk().GetVector(0);
	if (global.position >= bind.files.size()) {
		vector.SetSize(0);
		return;
	}
	vector.AssignString(0, bind.files[global.position++]);
	vector.SetSize(1);
}

struct FileListUserData {
	std::vector<std::string> files;
};

//! cpp_list_files(cast_mode := 'strict'): the files of the user data, read by read_csv
void FileListBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	input.SetReaderOption("header", Value::Create(factory, true));
	input.SetReaderOption("cast_mode", input.GetConstantArgument(0));
	input.SetBindData<FileListData>(FileListData {input.GetUserData<FileListUserData>().files});
}

//! schema := MAP {column: {'name': column, 'type': type, 'default_value': NULL}}
Value MakeSchema(Factory &factory, const std::string &column, const std::string &type) {
	std::vector<std::pair<std::string, Value>> definition;
	definition.emplace_back("name", Value::Create(factory, varchar_t(column)));
	definition.emplace_back("type", Value::Create(factory, varchar_t(type)));
	definition.emplace_back("default_value", Value::CreateNull(factory, factory.ParseType(type)));
	std::vector<std::pair<Value, Value>> entries;
	entries.emplace_back(Value::Create(factory, varchar_t(column)), Value::CreateStruct(factory, definition));
	return Value::CreateMap(factory, entries);
}

//! cpp_list_none(): the files of the user data, read by read_csv without a schema
void FileListPlainBind(TableFunction::BindInput &input) {
	input.SetReaderOption("header", Value::Create(input.GetContext().GetFactory(), true));
	input.SetBindData<FileListData>(FileListData {input.GetUserData<FileListUserData>().files});
}

//! cpp_list_typed(): the files of the user data, read by read_csv with the schema i VARCHAR
void FileListSchemaBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	input.SetReaderOption("header", Value::Create(factory, true));
	input.SetReaderOption("schema", MakeSchema(factory, "i", "VARCHAR"));
	input.SetBindData<FileListData>(FileListData {input.GetUserData<FileListUserData>().files});
}

//! What a list function that narrows its files to the filters of the scan saw
struct PruneLog {
	idx_t pushdowns = 0;
	idx_t exec_calls_before_pushdown = 0;
};

//! cpp_list_pruned(): the files of the user data, read with a schema; a filter i = '<n>' keeps the n-th file only
struct PruneData {
	std::vector<std::string> files;
	std::shared_ptr<PruneLog> log;
	bool operator==(const PruneData &other) const {
		return files == other.files && log == other.log;
	}
};

struct PruneUserData {
	std::vector<std::string> files;
	std::shared_ptr<PruneLog> log;
};

void PruneBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto &user = input.GetUserData<PruneUserData>();
	input.SetReaderOption("header", Value::Create(factory, true));
	input.SetReaderOption("schema", MakeSchema(factory, "i", "VARCHAR"));
	input.SetBindData<PruneData>(PruneData {user.files, user.log});
}

void PrunePushdown(TableFunction::FilterPushdownInput &input) {
	auto &bind = input.GetBindData<PruneData>();
	bind.log->pushdowns++;
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto filter = input.GetFilter(i);
		if (filter.GetType() != ExpressionType::COMPARE_EQUAL ||
		    filter.GetChild(1).GetType() != ExpressionType::VALUE_CONSTANT) {
			continue;
		}
		auto n = std::stoul(filter.GetChild(1).GetConstantValue().ToText());
		std::vector<std::string> kept;
		if (n >= 1 && n <= bind.files.size()) {
			kept.push_back(bind.files[n - 1]);
		}
		bind.files = kept;
	}
}

void PruneExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<PruneData>();
	if (bind.log->pushdowns == 0) {
		bind.log->exec_calls_before_pushdown++;
	}
	auto &global = input.GetGlobalState<FileListGlobal>();
	auto vector = input.GetOutputChunk().GetVector(0);
	if (global.position >= bind.files.size()) {
		vector.SetSize(0);
		return;
	}
	vector.AssignString(0, bind.files[global.position++]);
	vector.SetSize(1);
}

TableFunction MakeFileList(Factory &factory, const std::string &name, std::vector<std::string> files,
                           TableFunction::BindCallback bind) {
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.SetUserData<FileListUserData>(FileListUserData {std::move(files)});
	function.SetFileReader("read_csv", factory.ParseType("VARCHAR"));
	function.SetBindCallback(bind);
	function.SetInitGlobalCallback(FileListInitGlobal).SetExecCallback(FileListExec);
	return function;
}

std::vector<std::string> WriteFiles(Connection &conn, const std::string &prefix) {
	std::vector<std::string> files;
	files.push_back(duckdb::TestCreatePath(prefix + "_1.csv"));
	files.push_back(duckdb::TestCreatePath(prefix + "_2.csv"));
	conn.Execute("COPY (SELECT 1 AS i, 'a' AS s UNION ALL SELECT 2, 'b') TO '" + files[0] + "'").Drain();
	conn.Execute("COPY (SELECT 30 AS i, 'c' AS s) TO '" + files[1] + "'").Drain();
	return files;
}

// --- A virtual catalog whose tables are the files of a directory ---

class FileTable final : public VirtualTableEntry {
public:
	FileTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info, std::vector<std::string> files,
	          std::string schema_column = std::string(), bool is_csv = true)
	    : VirtualTableEntry(schema, info), files(std::move(files)), schema_column(std::move(schema_column)),
	      is_csv(is_csv) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<FileListData>(FileListData {files});
		auto &factory = input.GetContext().GetFactory();
		if (is_csv) {
			input.SetReaderOption("header", Value::Create(factory, true));
		}
		if (!schema_column.empty()) {
			input.SetReaderOption("schema", MakeSchema(factory, schema_column, "VARCHAR"));
		}
	}

	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override;

	std::vector<std::string> files;
	std::string schema_column;
	bool is_csv;
};

//! The rows deleted from a table, as filename:file_row_number
std::vector<std::string> &DeletedRows() {
	static std::vector<std::string> rows;
	return rows;
}

//! A delete that records the row identity it receives: the file and the position of each row
class FileDelete final : public VirtualTableModification {
public:
	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		auto filenames = chunk.GetVector(0);
		auto positions = chunk.GetVector(1);
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			DeletedRows().push_back(filenames.GetValue(row).ToText() + ":" + positions.GetValue(row).ToText());
		}
	}
};

std::unique_ptr<VirtualTableModification> FileTable::BeginModification(ModifyBeginInput &input) {
	REQUIRE(input.GetKind() == Modification::DELETE_ROWS);
	REQUIRE(input.GetIdentityCount() == 2);
	return std::make_unique<FileDelete>();
}

class FileSchema final : public VirtualSchemaEntry {
public:
	FileSchema(VirtualDatabase &database, std::string_view name) : VirtualSchemaEntry(database, name) {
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

	std::map<std::string, std::unique_ptr<FileTable>> tables;
};

class FileTransaction final : public VirtualCatalogTransaction {
public:
	void Commit(Context &) override {
	}
	void Rollback(Context &) override {
	}
};

class FileDatabase final : public VirtualDatabase {
public:
	explicit FileDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory(), "read_csv")),
	      parquet_scan(*this, MakeScan(input.GetContext().GetFactory(), "read_parquet")), main(*this, "main") {
		auto &factory = input.GetContext().GetFactory();
		auto &files = input.GetUserData<FileListUserData>().files;

		// the columns of the table, read from the files by name
		VirtualTableInfo numbers("numbers");
		numbers.AddColumn("i", factory.ParseType("BIGINT")).SetScanFunction(scan);
		main.tables["numbers"] = std::make_unique<FileTable>(main, numbers, files);

		// a column no file has is NULL
		VirtualTableInfo wide("wide");
		wide.AddColumn("s", factory.ParseType("VARCHAR")).AddColumn("missing", factory.ParseType("INTEGER"));
		wide.SetScanFunction(scan);
		main.tables["wide"] = std::make_unique<FileTable>(main, wide, files);

		// a schema that does not produce the columns of the table
		VirtualTableInfo mismatched("mismatched");
		mismatched.AddColumn("i", factory.ParseType("BIGINT")).SetScanFunction(scan);
		main.tables["mismatched"] = std::make_unique<FileTable>(main, mismatched, files, "s");

		// a table without files is read through the schema of its columns
		VirtualTableInfo empty("empty");
		empty.AddColumn("i", factory.ParseType("BIGINT")).SetScanFunction(scan);
		main.tables["empty"] = std::make_unique<FileTable>(main, empty, std::vector<std::string>());

		// the reader's virtual columns identify the rows of the table: the parquet copies of the files
		VirtualTableInfo deletable("deletable");
		deletable.AddColumn("i", factory.ParseType("BIGINT")).SetScanFunction(parquet_scan);
		auto filename = deletable.AddVirtualColumn("filename", factory.ParseType("VARCHAR"));
		auto position = deletable.AddVirtualColumn("file_row_number", factory.ParseType("BIGINT"));
		deletable.SetRowIdentity({filename, position});
		std::vector<std::string> parquet_files;
		for (auto &file : files) {
			parquet_files.push_back(file + ".parquet");
		}
		main.tables["deletable"] = std::make_unique<FileTable>(main, deletable, parquet_files, std::string(), false);

		// the reader's virtual columns keep their types, other ones are declared to the reader
		VirtualTableInfo declared("declared");
		declared.AddColumn("i", factory.ParseType("BIGINT")).SetScanFunction(parquet_scan);
		declared.AddVirtualColumn("snapshot_id", factory.ParseType("BIGINT"));
		declared.AddVirtualColumn("file_row_number", factory.ParseType("BIGINT"));
		declared.AddVirtualColumn("origin", factory.ParseType("VARCHAR"));
		main.tables["declared"] = std::make_unique<FileTable>(main, declared, parquet_files, std::string(), false);
		VirtualTableInfo mistyped("mistyped");
		mistyped.AddColumn("i", factory.ParseType("BIGINT")).SetScanFunction(scan);
		mistyped.AddVirtualColumn("file_row_number", factory.ParseType("INTEGER"));
		REQUIRE_THROWS_WITH(FileTable(main, mistyped, files), Catch::Matchers::Contains("must have the type BIGINT"));
	}

	static TableFunction MakeScan(Factory &factory, const std::string &reader) {
		auto function = TableFunction::Create(factory);
		function.SetFileReader(reader, factory.ParseType("VARCHAR"));
		function.SetInitGlobalCallback(FileListInitGlobal).SetExecCallback(FileListExec);
		return function;
	}

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &) override {
		return std::make_unique<FileTransaction>();
	}
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override {
		return input.GetName() == "main" ? &main : nullptr;
	}
	void ListSchemas(SchemaListInput &input) override {
		input.Add(main);
	}

	VirtualScanFunction scan;
	VirtualScanFunction parquet_scan;
	FileSchema main;
};

} // namespace

TEST_CASE("Stable C++API: a table function lists the files a reader reads", "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto files = WriteFiles(conn, "cpp_file_reader");

	auto function = TableFunction::Create(factory);
	function.SetName("cpp_list_files");
	function.WithSignature([&](FunctionSignature &signature) {
		signature.AddParameter("cast_mode", factory.ParseType("VARCHAR"), Value::Create(factory, varchar_t("strict")));
	});
	function.SetUserData<FileListUserData>(FileListUserData {files});
	function.SetFileReader("read_csv", factory.ParseType("VARCHAR"));
	function.SetBindCallback(FileListBind);
	function.SetInitGlobalCallback(FileListInitGlobal).SetExecCallback(FileListExec);
	conn.Register(function);

	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM cpp_list_files()") == 33);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_files() WHERE s <> 'a'") == 2);
	REQUIRE(QueryBigint(conn, "SELECT count(DISTINCT filename) FROM cpp_list_files()") == 2);
	// the function's own parameters reach its bind, which passes them to the reader
	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM cpp_list_files(cast_mode := 'try')") == 33);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_list_files(cast_mode := 'lenient')").Drain(),
	                    Catch::Matchers::Contains("cast_mode must be 'strict' or 'try'"));
	// the reader's own parameters are not parameters of the function
	REQUIRE_THROWS(conn.Execute("SELECT * FROM cpp_list_files(union_by_name := true)").Drain());

	// the bind gives the reader the schema of the files
	auto typed = MakeFileList(factory, "cpp_list_typed", files, FileListSchemaBind);
	conn.Register(typed);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_typed() WHERE typeof(i) = 'VARCHAR'") == 3);
	REQUIRE(QueryBigint(conn, "SELECT sum(i::BIGINT)::BIGINT FROM cpp_list_typed()") == 33);

	// without files, the reader needs a schema to know the columns
	auto none = MakeFileList(factory, "cpp_list_none", {}, FileListPlainBind);
	conn.Register(none);
	REQUIRE_THROWS(conn.Execute("SELECT * FROM cpp_list_none()").Drain());
	auto none_typed = MakeFileList(factory, "cpp_list_none_typed", {}, FileListSchemaBind);
	conn.Register(none_typed);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_none_typed()") == 0);

	// filters pushed down through a subquery, and when the plan is only explained
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (SELECT * FROM cpp_list_files() WHERE i > 1) WHERE s <> 'c'") == 1);
	conn.Execute("EXPLAIN SELECT count(*) FROM (SELECT * FROM cpp_list_files() WHERE i > 1) WHERE s <> 'c'").Drain();

	// the reader must be registered
	auto unknown = TableFunction::Create(factory);
	unknown.SetName("cpp_list_unknown");
	unknown.SetFileReader("read_nothing", factory.ParseType("VARCHAR"));
	unknown.SetBindCallback(FileListBind);
	unknown.SetExecCallback(FileListExec);
	REQUIRE_THROWS_WITH(conn.Register(unknown), Catch::Matchers::Contains("does not exist"));
	REQUIRE_THROWS_WITH(unknown.SetFileReader("read_csv", factory.ParseType("INTEGER")),
	                    Catch::Matchers::Contains("VARCHAR paths, or a STRUCT with a VARCHAR filename field"));
}

TEST_CASE("Stable C++API: a virtual catalog table is scanned by a reader", "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto files = WriteFiles(conn, "cpp_file_reader_table");
	auto catalog = VirtualCatalog::Create<FileDatabase>(conn.GetFactory(), "vfiles");
	catalog.SetUserData<FileListUserData>(FileListUserData {files});
	conn.Register(catalog);
	conn.Execute("ATTACH 'somewhere' AS files (TYPE vfiles)").Drain();

	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM files.numbers") == 33);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.numbers WHERE i > 1") == 2);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.wide") == 3);
	REQUIRE(QueryBigint(conn, "SELECT count(missing) FROM files.wide") == 0);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.wide WHERE s = 'c'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.numbers n JOIN files.wide w ON n.i = 30 AND w.s = 'c'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.empty") == 0);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (SELECT * FROM files.numbers WHERE i > 1) WHERE i < 30") == 1);
	conn.Execute("EXPLAIN SELECT count(*) FROM (SELECT * FROM files.numbers WHERE i > 1) WHERE i < 30").Drain();
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM files.mismatched").Drain(),
	                    Catch::Matchers::Contains("not the columns of the table"));
}

TEST_CASE("Stable C++API: the reader's virtual columns identify the rows of a virtual catalog table",
          "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto files = WriteFiles(conn, "cpp_file_reader_identity");
	for (auto &file : files) {
		conn.Execute("COPY (FROM read_csv('" + file + "', header = true)) TO '" + file + ".parquet'").Drain();
	}
	auto catalog = VirtualCatalog::Create<FileDatabase>(conn.GetFactory(), "vfiles");
	catalog.SetUserData<FileListUserData>(FileListUserData {files});
	conn.Register(catalog);
	conn.Execute("ATTACH 'somewhere' AS files (TYPE vfiles)").Drain();

	REQUIRE(QueryBigint(conn,
	                    "SELECT max(file_row_number) FROM files.deletable WHERE filename LIKE '%_1.csv.parquet'") == 1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.deletable WHERE i > 1") == 2);
	DeletedRows().clear();
	REQUIRE(QueryBigint(conn, "DELETE FROM files.deletable WHERE i > 1") == 2);
	auto deleted = DeletedRows();
	std::sort(deleted.begin(), deleted.end());
	REQUIRE(deleted == std::vector<std::string> {files[0] + ".parquet:1", files[1] + ".parquet:0"});
	// a table without a row identity cannot be deleted from
	REQUIRE_THROWS(conn.Execute("DELETE FROM files.numbers").Drain());
}

TEST_CASE("Stable C++API: a virtual catalog table in reader mode declares its other virtual columns to the reader",
          "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto files = WriteFiles(conn, "cpp_file_reader_declared");
	for (auto &file : files) {
		conn.Execute("COPY (FROM read_csv('" + file + "', header = true)) TO '" + file + ".parquet'").Drain();
	}
	auto catalog = VirtualCatalog::Create<FileDatabase>(conn.GetFactory(), "vfiles");
	catalog.SetUserData<FileListUserData>(FileListUserData {files});
	conn.Register(catalog);
	conn.Execute("ATTACH 'somewhere' AS files (TYPE vfiles)").Drain();

	// the files give no value for them, so they are NULL; the reader's own one still has its values
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.declared WHERE snapshot_id IS NULL AND origin IS NULL") == 3);
	REQUIRE(QueryBigint(conn, "SELECT sum(file_row_number) FROM files.declared") == 1);
	// they are not part of *
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM (DESCRIBE SELECT * FROM files.declared)") == 1);
}

TEST_CASE("Stable C++API: a list function with a schema narrows its files to the filters before it lists them",
          "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto files = WriteFiles(conn, "cpp_file_reader_pruned");
	auto log = std::make_shared<PruneLog>();

	auto function = TableFunction::Create(factory);
	function.SetName("cpp_list_pruned");
	function.SetUserData<PruneUserData>(PruneUserData {files, log});
	function.SetFileReader("read_csv", factory.ParseType("VARCHAR"));
	function.SetBindCallback(PruneBind);
	function.SetFilterPushdownCallback(PrunePushdown);
	function.SetInitGlobalCallback(FileListInitGlobal).SetExecCallback(PruneExec);
	conn.Register(function);

	// the schema gives the columns, so the files are only listed once the filter narrowed them down: i = '2' keeps
	// the second file, which has no such row, although the first one has
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_pruned() WHERE i = '2'") == 0);
	REQUIRE(log->pushdowns >= 1);
	REQUIRE(log->exec_calls_before_pushdown == 0);
	*log = PruneLog();
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_pruned() WHERE i = '1'") == 1);
	REQUIRE(log->pushdowns >= 1);
	REQUIRE(log->exec_calls_before_pushdown == 0);
	// without a filter every file is read
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_pruned()") == 3);
	REQUIRE(QueryBigint(conn, "SELECT count(DISTINCT filename) FROM cpp_list_pruned()") == 2);
	// a filter that leaves no file
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_pruned() WHERE i = '3'") == 0);
}
