#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <map>
#include <optional>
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
	          std::string schema_column = std::string())
	    : VirtualTableEntry(schema, info), files(std::move(files)), schema_column(std::move(schema_column)) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<FileListData>(FileListData {files});
		auto &factory = input.GetContext().GetFactory();
		input.SetReaderOption("header", Value::Create(factory, true));
		if (!schema_column.empty()) {
			input.SetReaderOption("schema", MakeSchema(factory, schema_column, "VARCHAR"));
		}
	}

	std::vector<std::string> files;
	std::string schema_column;
};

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
	void Commit() override {
	}
	void Rollback() override {
	}
};

class FileDatabase final : public VirtualDatabase {
public:
	explicit FileDatabase(VirtualCatalog::AttachInput &input)
	    : VirtualDatabase(input), scan(*this, MakeScan(input.GetContext().GetFactory())), main(*this, "main") {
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
	}

	static TableFunction MakeScan(Factory &factory) {
		auto function = TableFunction::Create(factory);
		function.SetFileReader("read_csv", factory.ParseType("VARCHAR"));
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

namespace {

//! The files of a scan with their column defaults for "part": none, NULL or a value
struct DefaultFile {
	std::string path;
	bool has_default = false;
	std::optional<std::string> part;
};
struct DefaultFileList {
	std::string reader;
	bool by_field_id = false;
	std::vector<DefaultFile> files;
};
struct DefaultFileListGlobal {
	size_t position = 0;
};
struct DefaultFileListBindData {
	bool operator==(const DefaultFileListBindData &) const {
		return true;
	}
};

void DefaultFileListInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<DefaultFileListGlobal>();
}

void DefaultFileListExec(TableFunction::ExecInput &input) {
	auto &files = input.GetUserData<DefaultFileList>().files;
	auto &global = input.GetGlobalState<DefaultFileListGlobal>();
	auto &factory = input.GetContext().GetFactory();
	auto vector = input.GetOutputChunk().GetVector(0);
	if (global.position >= files.size()) {
		vector.SetSize(0);
		return;
	}
	auto &file = files[global.position++];
	auto varchar = factory.ParseType("VARCHAR");
	std::vector<std::pair<Value, Value>> defaults;
	if (file.has_default) {
		defaults.emplace_back(Value::Create(factory, varchar_t(std::string("part"))),
		                      file.part ? Value::Create(factory, varchar_t(*file.part))
		                                : Value::CreateNull(factory, varchar));
	}
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("filename", Value::Create(factory, varchar_t(file.path)));
	fields.emplace_back("column_defaults", defaults.empty() ? Value::CreateMap(factory, varchar, varchar)
	                                                        : Value::CreateMap(factory, defaults));
	vector.SetSize(1);
	vector.SetValue(0, Value::CreateStruct(factory, fields));
}

//! schema := the columns i BIGINT and part INTEGER DEFAULT -1, keyed by field id or by name
void DefaultFileListBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto &list = input.GetUserData<DefaultFileList>();
	auto column = [&](const std::string &name, const std::string &type, const char *default_value) {
		std::vector<std::pair<std::string, Value>> definition;
		definition.emplace_back("name", Value::Create(factory, varchar_t(name)));
		definition.emplace_back("type", Value::Create(factory, varchar_t(type)));
		definition.emplace_back("default_value", default_value
		                                             ? Value::Create(factory, varchar_t(std::string(default_value)))
		                                             : Value::CreateNull(factory, factory.ParseType("VARCHAR")));
		return Value::CreateStruct(factory, definition);
	};
	std::vector<std::pair<Value, Value>> schema;
	auto key = [&](int32_t id, const std::string &name) {
		return list.by_field_id ? Value::Create(factory, id) : Value::Create(factory, varchar_t(name));
	};
	schema.emplace_back(key(1, "i"), column("i", "BIGINT", nullptr));
	schema.emplace_back(key(2, "part"), column("part", "INTEGER", "-1"));
	input.SetReaderOption("schema", Value::CreateMap(factory, schema));
	if (list.reader == "read_csv") {
		input.SetReaderOption("header", Value::Create(factory, true));
	}
	input.SetBindData<DefaultFileListBindData>(DefaultFileListBindData {});
}

void RegisterDefaultFileList(Connection &conn, const std::string &name, DefaultFileList list) {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	auto reader = list.reader;
	function.SetUserData<DefaultFileList>(std::move(list));
	function.SetFileReader(reader,
	                       factory.ParseType("STRUCT(filename VARCHAR, column_defaults MAP(VARCHAR, VARCHAR))"));
	function.SetBindCallback(DefaultFileListBind);
	function.SetInitGlobalCallback(DefaultFileListInitGlobal).SetExecCallback(DefaultFileListExec);
	conn.Register(function);
}

void CheckColumnDefaults(Connection &conn, const std::string &name) {
	// the file with the column keeps its value, the file without takes the default given for it
	REQUIRE(QueryBigint(conn, "SELECT part::BIGINT FROM " + name + "() WHERE i = 1") == 7);
	REQUIRE(QueryBigint(conn, "SELECT part::BIGINT FROM " + name + "() WHERE i = 10") == 5);
	// a NULL default is a NULL column, no default is the default of the schema
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM " + name + "() WHERE i = 20 AND part IS NULL") == 1);
	REQUIRE(QueryBigint(conn, "SELECT part::BIGINT FROM " + name + "() WHERE i = 30") == -1);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM " + name + "() WHERE part = 5") == 1);
}

} // namespace

TEST_CASE("Stable C++API: column defaults give the columns a file lacks", "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	std::vector<std::string> csv;
	std::vector<std::string> parquet;
	for (auto &rows : {"SELECT 1 AS i, 7 AS part", "SELECT 10 AS i", "SELECT 20 AS i", "SELECT 30 AS i"}) {
		auto index = std::to_string(csv.size());
		csv.push_back(duckdb::TestCreatePath("cpp_column_defaults_" + index + ".csv"));
		parquet.push_back(duckdb::TestCreatePath("cpp_column_defaults_" + index + ".parquet"));
		conn.Execute(std::string("COPY (") + rows + ") TO '" + csv.back() + "'").Drain();
		auto field_ids = csv.size() == 1 ? "{i: 1, part: 2}" : "{i: 1}";
		conn.Execute(std::string("COPY (") + rows + ") TO '" + parquet.back() + "' (FORMAT parquet, FIELD_IDS " +
		             field_ids + ")")
		    .Drain();
	}
	auto files = [](const std::vector<std::string> &paths) {
		return std::vector<DefaultFile> {{paths[0], true, std::string("5")},
		                                 {paths[1], true, std::string("5")},
		                                 {paths[2], true, std::nullopt},
		                                 {paths[3], false, std::nullopt}};
	};
	// by name
	RegisterDefaultFileList(conn, "cpp_defaults_csv", DefaultFileList {"read_csv", false, files(csv)});
	CheckColumnDefaults(conn, "cpp_defaults_csv");
	// by field id
	RegisterDefaultFileList(conn, "cpp_defaults_parquet", DefaultFileList {"read_parquet", true, files(parquet)});
	CheckColumnDefaults(conn, "cpp_defaults_parquet");

	// a default that does not cast to the type of the column fails the scan, naming the column
	RegisterDefaultFileList(conn, "cpp_defaults_bad",
	                        DefaultFileList {"read_csv", false, {{csv[1], true, std::string("five")}}});
	REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_defaults_bad()").Drain(),
	                    Catch::Matchers::Contains("for column \"part\", which cannot be cast to its type INTEGER"));
}
