#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <cctype>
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
	//! The same files as parquet, if parquet is loaded
	std::vector<std::string> parquet_files;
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
	//! The estimate the pushdown sets, or 0 to keep the one of the bind
	idx_t pushdown_estimate = 0;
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
	if (bind.log->pushdown_estimate != 0) {
		input.SetCardinality(bind.log->pushdown_estimate, false);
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

//! The plan EXPLAIN shows for a query
std::string Explain(Connection &conn, const std::string &sql) {
	auto result = conn.Execute("EXPLAIN " + sql);
	std::string plan;
	while (auto chunk = result.FetchChunk()) {
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			plan += chunk.GetVector(1).GetValue(row).ToText();
		}
	}
	return plan;
}

//! The files of the scan EXPLAIN shows as "Scanning Files: <n>/<total>", or "" without one
std::string ScanningFiles(Connection &conn, const std::string &sql) {
	auto plan = Explain(conn, sql);
	auto pos = plan.find("Scanning Files:");
	if (pos == std::string::npos) {
		return std::string();
	}
	pos += 15;
	while (pos < plan.size() && !std::isdigit(static_cast<unsigned char>(plan[pos]))) {
		pos++;
	}
	auto end = pos;
	while (end < plan.size() && (std::isdigit(static_cast<unsigned char>(plan[end])) || plan[end] == '/')) {
		end++;
	}
	return plan.substr(pos, end - pos);
}

//! The estimate EXPLAIN shows as "~<n> row(s)" for the lowest operator of a query
idx_t ScanEstimate(Connection &conn, const std::string &sql) {
	auto plan = Explain(conn, sql);
	INFO(plan);
	auto start = plan.rfind('~');
	REQUIRE(start != std::string::npos);
	idx_t estimate = 0;
	idx_t digits = 0;
	for (auto i = start + 1; i < plan.size() && (std::isdigit(static_cast<unsigned char>(plan[i])) || plan[i] == ',');
	     i++) {
		if (plan[i] != ',') {
			estimate = estimate * 10 + static_cast<idx_t>(plan[i] - '0');
			digits++;
		}
	}
	REQUIRE(digits > 0);
	return estimate;
}

//! The files of a scan that a filter on i = <constant> narrows down, and the statistics of each file
struct PartsData {
	std::vector<std::string> files;
	std::vector<int64_t> mins;
	std::vector<int64_t> maxes;
	std::vector<std::string> string_mins;
	std::vector<std::string> string_maxes;
	std::vector<bool> keep;
	bool csv = true;
	bool operator==(const PartsData &other) const {
		return files == other.files && keep == other.keep;
	}
};
//! How many files the scan of the parts table produced since its last global state was created
size_t parts_files_produced = 0;

void PartsInitGlobal(TableFunction::InitGlobalInput &input) {
	parts_files_produced = 0;
	input.SetGlobalState<FileListGlobal>();
}

void PartsExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<PartsData>();
	auto &global = input.GetGlobalState<FileListGlobal>();
	auto vector = input.GetOutputChunk().GetVector(0);
	while (global.position < bind.files.size()) {
		auto index = global.position++;
		if (!bind.keep[index]) {
			continue;
		}
		auto &factory = input.GetContext().GetFactory();
		auto stats = [&](const std::string &min, const std::string &max) {
			std::vector<std::pair<Value, Value>> entries;
			entries.emplace_back(Value::Create(factory, varchar_t("min")), Value::Create(factory, varchar_t(min)));
			entries.emplace_back(Value::Create(factory, varchar_t("max")), Value::Create(factory, varchar_t(max)));
			return Value::CreateMap(factory, entries);
		};
		std::vector<std::pair<Value, Value>> columns;
		columns.emplace_back(Value::Create(factory, varchar_t("i")),
		                     stats(std::to_string(bind.mins[index]), std::to_string(bind.maxes[index])));
		columns.emplace_back(Value::Create(factory, varchar_t("s")),
		                     stats(bind.string_mins[index], bind.string_maxes[index]));
		std::vector<std::pair<std::string, Value>> file;
		file.emplace_back("filename", Value::Create(factory, varchar_t(bind.files[index])));
		file.emplace_back("column_statistics", Value::CreateMap(factory, columns));
		vector.SetSize(1);
		vector.SetValue(0, Value::CreateStruct(factory, file));
		parts_files_produced++;
		return;
	}
	vector.SetSize(0);
}

//! Keeps the files whose bounds of column i hold the constant of an i = <constant> filter
void PartsFilterPushdown(TableFunction::FilterPushdownInput &input) {
	auto &bind = input.GetBindData<PartsData>();
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto filter = input.GetFilter(i);
		if (filter.GetType() != ExpressionType::COMPARE_EQUAL || filter.GetChildCount() != 2) {
			continue;
		}
		auto column = filter.GetChild(0);
		auto constant = filter.GetChild(1);
		if (column.GetType() != ExpressionType::BOUND_COLUMN_REF ||
		    constant.GetType() != ExpressionType::VALUE_CONSTANT ||
		    input.GetColumnIndex(column.GetColumnIndex()) != 0) {
			continue;
		}
		auto value = std::stoll(constant.GetConstantValue().ToText());
		for (size_t file = 0; file < bind.files.size(); file++) {
			bind.keep[file] = bind.keep[file] && bind.mins[file] <= value && value <= bind.maxes[file];
		}
	}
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

//! Whether the scan bind of a PartsTable turns late materialization on (1) or off (0), or leaves it to the reader (-1)
int parts_late_materialization = -1;

//! The files of WriteFiles with their statistics, narrowed down by the filters of each scan
class PartsTable final : public VirtualTableEntry {
public:
	PartsTable(VirtualSchemaEntry &schema, const VirtualTableInfo &info, PartsData data)
	    : VirtualTableEntry(schema, info), data(std::move(data)) {
	}

	void BindScan(ScanBindInput &input) override {
		input.SetBindData<PartsData>(PartsData(data));
		if (data.csv) {
			input.SetReaderOption("header", Value::Create(input.GetContext().GetFactory(), true));
		}
		if (parts_late_materialization >= 0) {
			input.SetLateMaterialization(parts_late_materialization == 1);
		}
	}

	//! The files and their statistics: every file is kept until a filter rules it out
	PartsData data;
};

//! The files of WriteFiles (csv), or their parquet copies in reverse order, with their statistics
PartsData MakePartsData(const std::vector<std::string> &files, bool reversed) {
	PartsData data;
	data.files = files;
	data.csv = !reversed;
	data.mins = {1, 30};
	data.maxes = {2, 30};
	data.string_mins = {"a", "c"};
	data.string_maxes = {"b", "c"};
	if (reversed) {
		std::reverse(data.mins.begin(), data.mins.end());
		std::reverse(data.maxes.begin(), data.maxes.end());
		std::reverse(data.string_mins.begin(), data.string_mins.end());
		std::reverse(data.string_maxes.begin(), data.string_maxes.end());
	}
	data.keep = {true, true};
	return data;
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

	std::map<std::string, std::unique_ptr<VirtualTableEntry>> tables;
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
	      parquet_scan(*this, MakeScan(input.GetContext().GetFactory(), "read_parquet")),
	      parts_scan(*this, MakePartsScan(input.GetContext().GetFactory(), "read_csv")),
	      parquet_parts_scan(*this, MakePartsScan(input.GetContext().GetFactory(), "read_parquet")),
	      main(*this, "main") {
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

		// files with statistics, which each scan narrows down to its own filters
		VirtualTableInfo parts("parts");
		parts.AddColumn("i", factory.ParseType("BIGINT")).AddColumn("s", factory.ParseType("VARCHAR"));
		parts.SetScanFunction(parts_scan);
		main.tables["parts"] = std::make_unique<PartsTable>(main, parts, MakePartsData(files, false));
		auto &topn_files = input.GetUserData<FileListUserData>().parquet_files;
		if (!topn_files.empty()) {
			VirtualTableInfo parquet_parts("parquet_parts");
			parquet_parts.AddColumn("i", factory.ParseType("BIGINT")).AddColumn("s", factory.ParseType("VARCHAR"));
			parquet_parts.SetScanFunction(parquet_parts_scan);
			main.tables["parquet_parts"] =
			    std::make_unique<PartsTable>(main, parquet_parts, MakePartsData(topn_files, true));
			// the same files, whose rows the reader's virtual columns identify
			VirtualTableInfo parquet_rows("parquet_rows");
			parquet_rows.AddColumn("i", factory.ParseType("BIGINT")).AddColumn("s", factory.ParseType("VARCHAR"));
			parquet_rows.SetScanFunction(parquet_parts_scan);
			auto row_file = parquet_rows.AddVirtualColumn("filename", factory.ParseType("VARCHAR"));
			auto row_position = parquet_rows.AddVirtualColumn("file_row_number", factory.ParseType("BIGINT"));
			parquet_rows.SetRowIdentity({row_file, row_position});
			main.tables["parquet_rows"] =
			    std::make_unique<PartsTable>(main, parquet_rows, MakePartsData(topn_files, true));
		}
	}

	static TableFunction MakePartsScan(Factory &factory, const std::string &reader) {
		auto function = TableFunction::Create(factory);
		function.SetFileReader(reader, factory.ParseType("STRUCT(filename VARCHAR, column_statistics MAP(VARCHAR, "
		                                                 "MAP(VARCHAR, VARCHAR)))"));
		function.SetInitGlobalCallback(PartsInitGlobal).SetExecCallback(PartsExec);
		function.SetFilterPushdownCallback(PartsFilterPushdown);
		return function;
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
	VirtualScanFunction parts_scan;
	VirtualScanFunction parquet_parts_scan;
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

	// the pushdown replaces the estimate of the scan whose files it narrowed down
	auto reader_estimate = ScanEstimate(conn, "SELECT * FROM cpp_list_pruned() WHERE i = '1'");
	INFO("reader estimate " << reader_estimate);
	REQUIRE(reader_estimate < 100000);
	log->pushdown_estimate = 5000000;
	REQUIRE(ScanEstimate(conn, "SELECT * FROM cpp_list_pruned() WHERE i = '1'") >= 100000);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM cpp_list_pruned() WHERE i = '1'") == 1);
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

TEST_CASE("Stable C++API: each scan of a virtual catalog table prunes the files with its own filters",
          "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto files = WriteFiles(conn, "cpp_file_reader_parts");
	auto catalog = VirtualCatalog::Create<FileDatabase>(conn.GetFactory(), "vparts");
	catalog.SetUserData<FileListUserData>(FileListUserData {files});
	conn.Register(catalog);
	conn.Execute("ATTACH 'somewhere' AS files (TYPE vparts)").Drain();

	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM files.parts") == 33);
	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM files.parts WHERE i = 30") == 30);
	REQUIRE(parts_files_produced == 1);
	// the string bounds of the files prune them
	REQUIRE(ScanningFiles(conn, "SELECT * FROM files.parts WHERE s = 'c'") == "1/2");
	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM files.parts WHERE s = 'c'") == 30);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.parts WHERE s = 'a' OR i = 30") == 2);

	// the scans of one query, copied or repeated, keep the files of their own filters
	REQUIRE(QueryBigint(conn, "SELECT sum(i)::BIGINT FROM (SELECT i FROM files.parts WHERE i = 1 UNION ALL "
	                          "SELECT i FROM files.parts WHERE i = 30)") == 31);
	REQUIRE(QueryBigint(conn, "SELECT count(*) FROM files.parts a JOIN files.parts b ON a.i = 1 AND b.i = 30") == 1);
	for (std::string materialized : {"MATERIALIZED", "NOT MATERIALIZED"}) {
		INFO(materialized);
		auto cte = "WITH c AS " + materialized + " (FROM files.parts) ";
		REQUIRE(QueryBigint(conn, cte + "SELECT ((SELECT sum(i) FROM c WHERE i = 1) + (SELECT sum(i) FROM c WHERE "
		                                "i = 30))::BIGINT") == 31);
		REQUIRE(QueryBigint(conn, cte + "SELECT sum(i)::BIGINT FROM ((SELECT i FROM c WHERE i = 1 ORDER BY s LIMIT 1) "
		                                "UNION ALL (SELECT i FROM c WHERE i = 30 ORDER BY s LIMIT 1))") == 31);
	}
	// a prepared statement binds the scan anew for each value
	conn.Execute("PREPARE parts_sum AS SELECT sum(i)::BIGINT FROM files.parts WHERE i = $1").Drain();
	REQUIRE(QueryBigint(conn, "EXECUTE parts_sum(1)") == 1);
	REQUIRE(QueryBigint(conn, "EXECUTE parts_sum(30)") == 30);
	REQUIRE(QueryBigint(conn, "EXECUTE parts_sum(2)") == 2);
}

TEST_CASE("Stable C++API: a Top-N over a virtual catalog table reads the file of its first rows first",
          "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	if (QueryBigint(conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'read_parquet'") == 0) {
		// the Top-N filter reaches only a reader with filter pushdown
		return;
	}
	auto files = WriteFiles(conn, "cpp_file_reader_topn");
	// the file of the highest values first, so that only the order of an ascending Top-N changes
	std::vector<std::string> parquet_files;
	for (auto index : {1, 0}) {
		auto path = files[index] + ".parquet";
		conn.Execute("COPY (FROM read_csv('" + files[index] + "')) TO '" + path + "' (FORMAT parquet)").Drain();
		parquet_files.push_back(path);
	}
	auto catalog = VirtualCatalog::Create<FileDatabase>(conn.GetFactory(), "vtopn");
	catalog.SetUserData<FileListUserData>(FileListUserData {files, parquet_files});
	conn.Register(catalog);
	conn.Execute("ATTACH 'somewhere' AS files (TYPE vtopn)").Drain();
	conn.Execute("SET threads = 1").Drain();
	// files opened ahead of the scan are opened before the Top-N has rows to skip them with
	conn.Execute("SET read_ahead_depth = 0").Drain();

	REQUIRE(QueryBigint(conn, "SELECT i FROM files.parquet_parts ORDER BY i DESC LIMIT 1") == 30);
	REQUIRE(QueryBigint(conn, "SELECT i FROM files.parquet_parts ORDER BY i LIMIT 1") == 1);
	// without an order, the files are read as they are listed
	REQUIRE(QueryBigint(conn, "SELECT i FROM files.parquet_parts LIMIT 1") == 30);
	for (std::string order : {"i", "i DESC", "s", "s DESC"}) {
		INFO(order);
		auto plan = Explain(conn, "ANALYZE SELECT i FROM files.parquet_parts ORDER BY " + order + " LIMIT 1");
		REQUIRE_THAT(plan, Catch::Matchers::Contains("Total Files Read: 1"));
		REQUIRE_THAT(plan, Catch::Matchers::Contains("Total Files Skipped: 1"));
	}
}

TEST_CASE("Stable C++API: the scan bind of a virtual catalog table turns late materialization on and off",
          "[cpp_api][cpp_api_file_reader]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	if (QueryBigint(conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'read_parquet'") == 0) {
		return;
	}
	auto files = WriteFiles(conn, "cpp_file_reader_late");
	std::vector<std::string> parquet_files;
	for (auto index : {1, 0}) {
		auto path = files[index] + ".parquet";
		conn.Execute("COPY (FROM read_csv('" + files[index] + "')) TO '" + path + "' (FORMAT parquet)").Drain();
		parquet_files.push_back(path);
	}
	auto catalog = VirtualCatalog::Create<FileDatabase>(conn.GetFactory(), "vlate");
	catalog.SetUserData<FileListUserData>(FileListUserData {files, parquet_files});
	conn.Register(catalog);
	conn.Execute("ATTACH 'somewhere' AS files (TYPE vlate)").Drain();
	conn.Execute("SET explain_output = 'optimized_only'").Drain();

	std::string top_n = "SELECT * FROM files.parquet_rows ORDER BY i DESC LIMIT 2";
	std::string top_n_sum = "SELECT sum(i + length(s))::BIGINT FROM (" + top_n + ")";
	// the reader decides by default: parquet late-materializes, joining on the row identity of the table
	parts_late_materialization = -1;
	auto plan = Explain(conn, top_n);
	REQUIRE_THAT(plan, Catch::Matchers::Contains("Comparison Join"));
	REQUIRE_THAT(plan, Catch::Matchers::Contains("filename"));
	REQUIRE_THAT(plan, !Catch::Matchers::Contains("file_index"));
	REQUIRE(QueryBigint(conn, top_n_sum) == 34);
	// a table whose row identity is not the reader's virtual columns joins on the reader's row ids
	REQUIRE_THAT(Explain(conn, "SELECT * FROM files.parquet_parts ORDER BY i DESC LIMIT 2"),
	             Catch::Matchers::Contains("file_index"));

	parts_late_materialization = 0;
	REQUIRE_THAT(Explain(conn, top_n), !Catch::Matchers::Contains("Comparison Join"));
	REQUIRE(QueryBigint(conn, top_n_sum) == 34);

	parts_late_materialization = 1;
	REQUIRE_THAT(Explain(conn, top_n), Catch::Matchers::Contains("Comparison Join"));
	REQUIRE(QueryBigint(conn, top_n_sum) == 34);
	conn.Execute("SET disabled_optimizers = 'late_materialization'").Drain();
	REQUIRE(QueryBigint(conn, top_n_sum) == 34);
	conn.Execute("RESET disabled_optimizers").Drain();

	// a filter over a virtual column is applied to the scan of the row ids too
	std::string filtered = "SELECT * FROM files.parquet_rows WHERE file_row_number = 0 ORDER BY i DESC LIMIT 2";
	REQUIRE(QueryBigint(conn, "SELECT sum(i + length(s))::BIGINT FROM (" + filtered + ")") == 33);
	// a prepared statement binds the scan with the setting of each execution
	conn.Execute("PREPARE late_top AS " + top_n_sum).Drain();
	REQUIRE(QueryBigint(conn, "EXECUTE late_top") == 34);
	parts_late_materialization = 0;
	REQUIRE(QueryBigint(conn, "EXECUTE late_top") == 34);
	parts_late_materialization = -1;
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
