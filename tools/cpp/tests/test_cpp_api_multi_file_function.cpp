#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: MultiFileFunction schema sampling. A single-file function whose columns are named by the
// file it reads ("a_b.kv" has the columns a and b) is wrapped, to test how the schemas of several files are
// combined: the number of sampled files, the combine schema callback, and the expected schema of the binds.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;
namespace fs = std::filesystem;

struct KvBind {
	//! The columns the file has
	std::vector<std::string> file_columns;
	//! The columns the call produces
	std::vector<std::string> columns;

	bool operator==(const KvBind &other) const {
		return file_columns == other.file_columns && columns == other.columns;
	}
};

struct KvScan {
	std::atomic<bool> done {false};
};

// What the callbacks saw, latched for the test to assert on afterwards. A callback must not use REQUIRE: it would
// throw through the callback boundary into the engine.
std::atomic<int> binds_without_expected {0};
std::atomic<int> binds_with_expected {0};
std::atomic<int> binds_with_expected_data {0};
std::atomic<int> combine_calls {0};
std::atomic<idx_t> combine_files {0};
std::atomic<idx_t> combine_by_name_columns {0};
std::atomic<bool> combine_union_by_name {false};

void ResetObserved() {
	binds_without_expected = 0;
	binds_with_expected = 0;
	binds_with_expected_data = 0;
	combine_calls = 0;
	combine_files = 0;
	combine_by_name_columns = 0;
	combine_union_by_name = false;
}

std::vector<std::string> ColumnsOfFile(const std::string &path) {
	auto name = fs::path(path).stem().string();
	std::vector<std::string> columns;
	size_t start = 0;
	while (start <= name.size()) {
		auto end = name.find('_', start);
		if (end == std::string::npos) {
			end = name.size();
		}
		columns.push_back(name.substr(start, end - start));
		start = end + 1;
	}
	return columns;
}

void KvBindCallback(TableFunction::BindInput &input) {
	auto file = input.GetConstantArgument(0);
	KvBind bind;
	bind.file_columns = ColumnsOfFile(GetFilePath(file));
	if (input.GetExpectedColumnCount() > 0) {
		binds_with_expected++;
		if (input.TryGetExpectedBindData<KvBind>()) {
			binds_with_expected_data++;
		}
		for (idx_t i = 0; i < input.GetExpectedColumnCount(); i++) {
			bind.columns.push_back(input.GetExpectedColumnName(i));
		}
	} else {
		binds_without_expected++;
		bind.columns = bind.file_columns;
	}
	auto bigint = input.GetContext().GetFactory().ParseType("BIGINT");
	for (auto &column : bind.columns) {
		input.AddResultColumn(column, bigint);
	}
	input.SetBindData<KvBind>(std::move(bind));
}

void KvInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<KvScan>();
}

// One row per file: 1 for the columns the file has, 0 for the others
void KvExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<KvBind>();
	auto &scan = input.GetGlobalState<KvScan>();
	auto chunk = input.GetOutputChunk();
	// the threads scanning a file share the state: the one that sets it produces the row of the file
	if (scan.done.exchange(true)) {
		chunk.GetVector(0).SetSize(0);
		return;
	}
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto vec = chunk.GetVector(i);
		auto &column = bind.columns[input.GetColumnIndex(i)];
		auto has = std::find(bind.file_columns.begin(), bind.file_columns.end(), column);
		vec.GetDataMutable<int64_t>()[0] = has != bind.file_columns.end() ? 1 : 0;
		vec.SetSize(1);
	}
}

// Combines the columns of the sampled files, sorted by name
void KvCombine(MultiFileFunction::CombineSchemaInput &input) {
	combine_calls++;
	combine_files = input.GetFileCount();
	combine_union_by_name = input.GetUnionByName();
	combine_by_name_columns = input.GetCombinedColumnCount();
	std::vector<std::string> columns;
	for (idx_t i = 0; i < input.GetFileCount(); i++) {
		for (auto &column : input.GetBindData<KvBind>(i).file_columns) {
			if (std::find(columns.begin(), columns.end(), column) == columns.end()) {
				columns.push_back(column);
			}
		}
	}
	std::sort(columns.begin(), columns.end());
	auto bigint = input.GetContext().GetFactory().ParseType("BIGINT");
	for (auto &column : columns) {
		input.AddResultColumn(column, bigint);
	}
	input.SetBindData<KvBind>(KvBind {{}, columns});
}

//! A directory of the files a.kv, b.kv and c_d.kv that is removed again
class KvFiles {
public:
	KvFiles() {
		static std::atomic<int> counter {0};
		// processes running the tests concurrently share the temporary directory
		std::random_device random;
		directory = fs::temp_directory_path() / ("cpp_api_kv_" + std::to_string(counter++) + "_" +
		                                         std::to_string(random()) + std::to_string(random()));
		fs::create_directories(directory);
		for (auto name : {"a.kv", "b.kv", "c_d.kv"}) {
			std::ofstream(directory / name) << "x";
		}
	}
	~KvFiles() {
		std::error_code ignored;
		fs::remove_all(directory, ignored);
	}
	std::string Glob() const {
		return (directory / "*.kv").string();
	}

private:
	fs::path directory;
};

void RegisterKv(Connection &conn, bool combine, bool register_single = true) {
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName("cpp_kv_single");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", factory.CreateType(LogicalTypeId::ANY), FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(KvBindCallback)
	    .SetInitGlobalCallback(KvInitGlobal)
	    .SetExecCallback(KvExec)
	    .SetProjectionPushdown(true);
	auto multi = MultiFileFunction::Create(factory);
	if (combine) {
		multi.SetCombineSchemaCallback(KvCombine);
	}
	if (register_single) {
		conn.Register(single);
		multi.SetSingleFileFunction("cpp_kv_single");
	} else {
		multi.SetSingleFileFunction(single);
	}
	multi.SetName("cpp_kv").SetFileExtension("kv");
	conn.Register(multi);
}

std::vector<int64_t> CollectKvRow(QueryResult result, idx_t columns) {
	std::vector<int64_t> out;
	while (auto chunk = result.FetchChunk()) {
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			for (idx_t c = 0; c < columns; c++) {
				auto view = chunk.GetVector(c).GetView();
				REQUIRE(view.IsValid(row));
				out.push_back(view.Data<int64_t>()[view.SelAt(row)]);
			}
		}
	}
	return out;
}

} // namespace

TEST_CASE("Stable C++API: multi-file function binds the other files against the first by default",
          "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterKv(conn, false);
	KvFiles files;
	ResetObserved();

	// only the first file is sampled: the columns of the other files are not part of the result
	REQUIRE(CollectKvRow(conn.Execute("SELECT a FROM cpp_kv('" + files.Glob() + "') ORDER BY a"), 1) ==
	        std::vector<int64_t> {0, 0, 1});
	REQUIRE(binds_without_expected >= 1);
	REQUIRE(binds_with_expected >= 2);
	REQUIRE(binds_with_expected_data == binds_with_expected);
	REQUIRE(combine_calls == 0);
}

TEST_CASE("Stable C++API: multi-file function combines the schemas of the sampled files", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterKv(conn, true);
	KvFiles files;
	ResetObserved();

	// the combined columns, sorted by the callback, are the schema every file is read with
	REQUIRE(CollectKvRow(conn.Execute("SELECT a, b, c, d FROM cpp_kv('" + files.Glob() +
	                                  "', maximum_sample_files = 8) ORDER BY a DESC, b DESC"),
	                     4) == std::vector<int64_t> {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1});
	REQUIRE(combine_calls == 1);
	REQUIRE(combine_files == 3);
	REQUIRE(combine_by_name_columns == 4);
	REQUIRE_FALSE(combine_union_by_name);
	// the files are read with the combined schema and the bind data of the callback
	REQUIRE(binds_with_expected >= 3);
	REQUIRE(binds_with_expected_data == binds_with_expected);

	ResetObserved();
	REQUIRE(CollectKvRow(conn.Execute("SELECT a FROM cpp_kv('" + files.Glob() + "', union_by_name = true) ORDER BY a"),
	                     1) == std::vector<int64_t> {0, 0, 1});
	REQUIRE(combine_calls == 1);
	REQUIRE(combine_files == 3);
	REQUIRE(combine_union_by_name);
}

TEST_CASE("Stable C++API: multi-file function samples the number of files its option names", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterKv(conn, true);
	KvFiles files;

	// without the option only the first file is sampled: there is nothing to combine
	ResetObserved();
	REQUIRE(CollectKvRow(conn.Execute("SELECT * FROM cpp_kv('" + files.Glob() + "')"), 1).size() == 3);
	REQUIRE(combine_calls == 0);

	ResetObserved();
	REQUIRE(
	    CollectKvRow(conn.Execute("SELECT b FROM cpp_kv('" + files.Glob() + "', maximum_sample_files = 2) ORDER BY b"),
	                 1) == std::vector<int64_t> {0, 0, 1});
	REQUIRE(combine_calls == 1);
	REQUIRE(combine_files == 2);

	ResetObserved();
	REQUIRE(
	    CollectKvRow(conn.Execute("SELECT d FROM cpp_kv('" + files.Glob() + "', maximum_sample_files = -1) ORDER BY d"),
	                 1) == std::vector<int64_t> {0, 0, 1});
	REQUIRE(combine_calls == 1);
	REQUIRE(combine_files == 3);
}

TEST_CASE("Stable C++API: multi-file function over an unregistered single-file function", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterKv(conn, true, false);
	KvFiles files;
	ResetObserved();

	REQUIRE(CollectKvRow(conn.Execute("SELECT a, b, c, d FROM cpp_kv('" + files.Glob() +
	                                  "', maximum_sample_files = 8) ORDER BY a DESC, b DESC"),
	                     4) == std::vector<int64_t> {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1});
	REQUIRE(combine_calls == 1);
	// the single-file function is not callable on its own, nor listed
	REQUIRE_THROWS(conn.Execute("SELECT * FROM cpp_kv_single('x_y.kv')").Drain());
	REQUIRE(CollectKvRow(conn.Execute("SELECT count(*) FROM duckdb_functions() WHERE function_name = 'cpp_kv_single'"),
	                     1) == std::vector<int64_t> {0});
}

TEST_CASE("Stable C++API: multi-file function refusals", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	// no expected schema outside of a multi-file scan
	auto single = TableFunction::Create(conn.GetFactory());
	single.SetName("cpp_kv_direct");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", conn.GetFactory().CreateType(LogicalTypeId::ANY),
		                 FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(KvBindCallback).SetInitGlobalCallback(KvInitGlobal).SetExecCallback(KvExec);
	conn.Register(single);
	ResetObserved();
	REQUIRE(CollectKvRow(conn.Execute("SELECT * FROM cpp_kv_direct('x_y.kv')"), 2) == std::vector<int64_t> {1, 1});
	REQUIRE(binds_without_expected == 1);
	REQUIRE(binds_with_expected == 0);
}

namespace {

// What the binds of the file-bind-context function saw
std::atomic<int> ctx_parses {0};
std::atomic<int> ctx_reused {0};
std::atomic<int> ctx_schema_only {0};
std::atomic<int> ctx_multi_file {0};
std::atomic<int> ctx_binds {0};

void ResetContextObserved() {
	ctx_parses = 0;
	ctx_reused = 0;
	ctx_schema_only = 0;
	ctx_multi_file = 0;
	ctx_binds = 0;
}

// Parses the columns of the file only when no earlier bind of the same file did
void KvContextBind(TableFunction::BindInput &input) {
	ctx_binds++;
	ctx_schema_only += input.IsSchemaOnly() ? 1 : 0;
	ctx_multi_file += input.IsMultiFileScan() ? 1 : 0;
	auto path = GetFilePath(input.GetConstantArgument(0));
	KvBind bind;
	auto earlier = input.TryGetFileBindData<KvBind>();
	if (earlier) {
		ctx_reused++;
		bind.file_columns = earlier->file_columns;
	} else {
		ctx_parses++;
		bind.file_columns = ColumnsOfFile(path);
	}
	if (input.GetExpectedColumnCount() > 0) {
		for (idx_t i = 0; i < input.GetExpectedColumnCount(); i++) {
			bind.columns.push_back(input.GetExpectedColumnName(i));
		}
	} else {
		bind.columns = bind.file_columns;
	}
	auto bigint = input.GetContext().GetFactory().ParseType("BIGINT");
	for (auto &column : bind.columns) {
		input.AddResultColumn(column, bigint);
	}
	input.SetBindData<KvBind>(std::move(bind));
}

void RegisterKvContext(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName("cpp_kv_ctx_single");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", factory.CreateType(LogicalTypeId::ANY), FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(KvContextBind)
	    .SetInitGlobalCallback(KvInitGlobal)
	    .SetExecCallback(KvExec)
	    .SetProjectionPushdown(true);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetSingleFileFunction(single);
	multi.SetName("cpp_kv_ctx").SetFileExtension("kv");
	conn.Register(multi);
}

} // namespace

TEST_CASE("Stable C++API: a file bound for the schema is not parsed again for the scan", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterKvContext(conn);
	KvFiles files;
	auto single_file = files.Glob().substr(0, files.Glob().size() - 4) + "c_d.kv";

	// the schema bind parses the file, the scan bind of the same file takes what it parsed
	ResetContextObserved();
	REQUIRE(CollectKvRow(conn.Execute("SELECT c, d FROM cpp_kv_ctx('" + single_file + "')"), 2) ==
	        std::vector<int64_t> {1, 1});
	REQUIRE(ctx_parses == 1);
	REQUIRE(ctx_binds == ctx_parses + ctx_reused);
	REQUIRE(ctx_schema_only >= 1);
	REQUIRE(ctx_multi_file == 0);

	// with several files, only the first one was bound before: the others have no earlier bind data
	ResetContextObserved();
	REQUIRE(CollectKvRow(conn.Execute("SELECT a FROM cpp_kv_ctx('" + files.Glob() + "') ORDER BY a"), 1) ==
	        std::vector<int64_t> {0, 0, 1});
	REQUIRE(ctx_parses == 3);
	REQUIRE(ctx_binds == ctx_parses + ctx_reused);
	REQUIRE(ctx_multi_file >= 3);
}

TEST_CASE("Stable C++API: no file bind context outside of a multi-file scan", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto single = TableFunction::Create(conn.GetFactory());
	single.SetName("cpp_kv_ctx_direct");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", conn.GetFactory().CreateType(LogicalTypeId::ANY),
		                 FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(KvContextBind).SetInitGlobalCallback(KvInitGlobal).SetExecCallback(KvExec);
	conn.Register(single);
	ResetContextObserved();
	REQUIRE(CollectKvRow(conn.Execute("SELECT * FROM cpp_kv_ctx_direct('x_y.kv')"), 2) == std::vector<int64_t> {1, 1});
	REQUIRE(ctx_parses == 1);
	REQUIRE(ctx_reused == 0);
	REQUIRE(ctx_schema_only == 0);
	REQUIRE(ctx_multi_file == 0);
}

// ---------------------------------------------------------------------------
// Late materialization and scan-lifetime filters. Every file "<seed>.lm" holds 1000 rows in 10 batches of 100: k =
// seed * 1000 + row, and a payload. The single-file function produces file_row_number, keeps the predicates of the
// scan from its global init and skips a batch whose row numbers or values they rule out.
// ---------------------------------------------------------------------------

namespace {

constexpr idx_t LM_BATCHES = 10;
constexpr idx_t LM_BATCH_ROWS = 100;

struct LmBind {
	int64_t seed = 0;
};

struct LmPredicate {
	Expression expression;
	idx_t column;
};

struct LmScan {
	LmScan(std::vector<LmPredicate> predicates_p, std::vector<idx_t> columns_p)
	    : predicates(std::move(predicates_p)), columns(std::move(columns_p)) {
	}
	std::atomic<idx_t> next_batch {0};
	std::vector<LmPredicate> predicates;
	std::vector<idx_t> columns;
};

std::atomic<idx_t> lm_batches_read {0};
std::atomic<idx_t> lm_batches_skipped {0};
std::atomic<idx_t> lm_filters_seen {0};

void LmBindCallback(TableFunction::BindInput &input) {
	auto path = fs::path(GetFilePath(input.GetConstantArgument(0)));
	LmBind bind;
	bind.seed = std::stoll(path.stem().string());
	auto &factory = input.GetContext().GetFactory();
	input.AddResultColumn("k", factory.ParseType("BIGINT"));
	input.AddResultColumn("payload", factory.ParseType("VARCHAR"));
	input.SetBindData<LmBind>(bind);
}

void LmInitGlobal(TableFunction::InitGlobalInput &input) {
	std::vector<idx_t> columns;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		columns.push_back(input.GetColumnIndex(i));
	}
	std::vector<LmPredicate> predicates;
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		idx_t column = 0;
		auto expression = input.GetFilter(i, column);
		predicates.push_back({std::move(expression), column});
		lm_filters_seen++;
	}
	input.SetGlobalState<LmScan>(std::move(predicates), std::move(columns));
	input.SetMaxThreads(4);
}

Stats BigintStats(Factory &factory, int64_t min, int64_t max) {
	auto stats = Stats::Create(factory, factory.ParseType("BIGINT"));
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, min));
	fields.emplace_back("max", Value::Create(factory, max));
	fields.emplace_back("has_null", Value::Create(factory, false));
	stats.SetValue(Value::CreateStruct(factory, fields));
	return stats;
}

//! Whether the predicates rule out a batch, checked against the bounds of the column each applies to
bool LmRuledOut(Context &context, const LmScan &scan, const LmBind &bind, idx_t batch) {
	auto &factory = context.GetFactory();
	const auto first_row = static_cast<int64_t>(batch * LM_BATCH_ROWS);
	const auto last_row = first_row + static_cast<int64_t>(LM_BATCH_ROWS) - 1;
	for (auto &predicate : scan.predicates) {
		auto column = scan.columns[predicate.column];
		std::optional<Stats> stats;
		if (TableFunction::IsVirtualColumn(column) &&
		    TableFunction::GetVirtualColumn(column) == TableFunction::VirtualColumn::FILE_ROW_NUMBER) {
			stats = BigintStats(factory, first_row, last_row);
		} else if (column == 0) {
			stats = BigintStats(factory, bind.seed * 1000 + first_row, bind.seed * 1000 + last_row);
		} else {
			continue;
		}
		auto result = predicate.expression.CheckStatistics(context, *stats);
		if (result == FilterPropagateResult::ALWAYS_FALSE || result == FilterPropagateResult::FALSE_OR_NULL) {
			return true;
		}
	}
	return false;
}

void LmExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<LmBind>();
	auto &scan = input.GetGlobalState<LmScan>();
	auto chunk = input.GetOutputChunk();
	while (true) {
		auto batch = scan.next_batch++;
		if (batch >= LM_BATCHES) {
			chunk.GetVector(0).SetSize(0);
			return;
		}
		if (LmRuledOut(input.GetContext(), scan, bind, batch)) {
			lm_batches_skipped++;
			continue;
		}
		lm_batches_read++;
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			auto vec = chunk.GetVector(i);
			auto column = input.GetColumnIndex(i);
			for (idx_t row = 0; row < LM_BATCH_ROWS; row++) {
				const auto file_row = static_cast<int64_t>(batch * LM_BATCH_ROWS + row);
				if (column == 1) {
					vec.AssignString(row, "p" + std::to_string(bind.seed * 1000 + file_row));
				} else if (column == 0) {
					vec.GetDataMutable<int64_t>()[row] = bind.seed * 1000 + file_row;
				} else {
					vec.GetDataMutable<int64_t>()[row] = file_row;
				}
			}
			vec.SetSize(LM_BATCH_ROWS);
		}
		return;
	}
}

void LmPushdown(TableFunction::FilterPushdownInput &) {
}

void RegisterLm(Connection &conn, bool late_materialization) {
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName(late_materialization ? "cpp_lm_single" : "cpp_nolm_single");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", factory.CreateType(LogicalTypeId::ANY), FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(LmBindCallback)
	    .SetInitGlobalCallback(LmInitGlobal)
	    .SetExecCallback(LmExec)
	    .SetFilterPushdownCallback(LmPushdown)
	    .SetProjectionPushdown(true)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER)
	    .SetLateMaterialization(late_materialization);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetSingleFileFunction(single);
	multi.SetName(late_materialization ? "cpp_lm" : "cpp_nolm").SetFileExtension("lm");
	conn.Register(multi);
}

//! A directory of the files <seed>.lm, possibly in hive partitions, that is removed again
class LmFiles {
public:
	explicit LmFiles(const std::vector<std::string> &names) {
		static std::atomic<int> counter {0};
		std::random_device random;
		directory = fs::temp_directory_path() / ("cpp_api_lm_" + std::to_string(counter++) + "_" +
		                                         std::to_string(random()) + std::to_string(random()));
		for (auto &name : names) {
			auto path = directory / name;
			fs::create_directories(path.parent_path());
			std::ofstream(path) << "x";
		}
	}
	~LmFiles() {
		std::error_code ignored;
		fs::remove_all(directory, ignored);
	}
	std::string Glob(const std::string &pattern) const {
		return (directory / pattern).string();
	}

private:
	fs::path directory;
};

std::vector<std::string> CollectText(QueryResult result) {
	std::vector<std::string> rows;
	while (auto chunk = result.FetchChunk()) {
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			std::string line;
			for (idx_t c = 0; c < chunk.GetVectorCount(); c++) {
				line += chunk.GetVector(c).GetValue(row).ToText() + "|";
			}
			rows.push_back(line);
		}
	}
	return rows;
}

bool PlanHasSemiJoin(Connection &conn, const std::string &sql) {
	auto rows = CollectText(conn.Execute("EXPLAIN " + sql));
	for (auto &row : rows) {
		if (row.find("SEMI") != std::string::npos) {
			return true;
		}
	}
	return false;
}

} // namespace

TEST_CASE("Stable C++API: late materialization reads the selected rows once more", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 4").Drain();
	RegisterLm(conn, true);
	RegisterLm(conn, false);
	LmFiles files({"3.lm", "1.lm", "2.lm"});
	auto glob = files.Glob("*.lm");

	for (auto query : {"SELECT * FROM %s ORDER BY k DESC LIMIT 3", "SELECT * FROM %s ORDER BY k LIMIT 4",
	                   "SELECT * FROM %s WHERE k % 97 = 0 ORDER BY k DESC LIMIT 5"}) {
		auto with = std::string(query).replace(std::string(query).find("%s"), 2, "cpp_lm('" + glob + "')");
		auto without = std::string(query).replace(std::string(query).find("%s"), 2, "cpp_nolm('" + glob + "')");
		INFO(with);
		REQUIRE(PlanHasSemiJoin(conn, with));
		REQUIRE_FALSE(PlanHasSemiJoin(conn, without));
		lm_batches_read = 0;
		lm_batches_skipped = 0;
		auto expected = CollectText(conn.Execute(without));
		auto without_read = lm_batches_read.load();
		lm_batches_read = 0;
		lm_batches_skipped = 0;
		REQUIRE(CollectText(conn.Execute(with)) == expected);
		// the second scan is offered the selected row numbers, and skips the batches that hold none of them
		REQUIRE(lm_batches_skipped > 0);
		REQUIRE(lm_batches_read <= without_read + LM_BATCHES);
	}
	// the selected rows are those of the right files after the files are pruned, too
	auto pruned = "SELECT * FROM cpp_lm('" + glob + "') WHERE k >= 2000 ORDER BY k LIMIT 2";
	REQUIRE(CollectText(conn.Execute(pruned)) ==
	        CollectText(conn.Execute("SELECT * FROM cpp_nolm('" + glob + "') WHERE k >= 2000 ORDER BY k LIMIT 2")));
}

TEST_CASE("Stable C++API: late materialization keeps the file of a row across hive and union_by_name scans",
          "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 4").Drain();
	RegisterLm(conn, true);
	RegisterLm(conn, false);
	LmFiles files({"part=a/5.lm", "part=b/4.lm", "part=b/6.lm", "part=c/7.lm"});
	auto glob = files.Glob("*/*.lm");
	for (auto options : {", hive_partitioning = true", ", union_by_name = true", ""}) {
		for (auto filter : {"", " WHERE part = 'b'", " WHERE part <> 'a'"}) {
			if (std::string(options).find("hive") == std::string::npos && std::string(filter).size() > 0) {
				continue;
			}
			auto query = std::string("SELECT * FROM %s") + filter + " ORDER BY k DESC LIMIT 3";
			auto with = query;
			with.replace(with.find("%s"), 2, "cpp_lm('" + glob + "'" + options + ")");
			auto without = query;
			without.replace(without.find("%s"), 2, "cpp_nolm('" + glob + "'" + options + ")");
			INFO(with);
			REQUIRE(CollectText(conn.Execute(with)) == CollectText(conn.Execute(without)));
		}
	}
}

TEST_CASE("Stable C++API: late materialization requires file_row_number", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lm_no_row_number");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", factory.CreateType(LogicalTypeId::ANY), FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(LmBindCallback)
	    .SetExecCallback(LmExec)
	    .SetProjectionPushdown(true)
	    .SetLateMaterialization(true);
	REQUIRE_THROWS_WITH(conn.Register(single), Catch::Contains("file_row_number"));
}

// ---------------------------------------------------------------------------
// Read-ahead: every file "<n>.sched" holds SCHED_BATCHES claimed batches of SCHED_ROWS rows, v = batch * SCHED_ROWS +
// row. The schedule I/O callback adds a task that "loads" the batch, and the exec callback records whether it ran
// before the batch was scanned.
// ---------------------------------------------------------------------------

namespace {

constexpr int64_t SCHED_BATCHES = 4;
constexpr int64_t SCHED_ROWS = 1000;
//! What every task claims to read, and what every batch claims is resident, for the read-ahead budget
constexpr idx_t SCHED_TASK_BYTES = idx_t(48) << 20;
constexpr idx_t SCHED_RESIDENT_BYTES = idx_t(16) << 20;

std::atomic<idx_t> sched_schedule_calls {0};
std::atomic<idx_t> sched_tasks_run {0};
std::atomic<idx_t> sched_execs_before_load {0};
std::atomic<idx_t> sched_locals_alive {0};
std::atomic<bool> sched_fail {false};

struct SchedScan {
	std::atomic<int64_t> next_batch {0};
};

struct SchedLocal {
	SchedLocal() {
		sched_locals_alive++;
	}
	~SchedLocal() {
		sched_locals_alive--;
	}
	int64_t batch = -1;
	int64_t produced = 0;
	bool scheduled = false;
	std::atomic<bool> loaded {false};
};

void SchedBind(TableFunction::BindInput &input) {
	input.AddResultColumn("v", input.GetContext().GetFactory().ParseType("BIGINT"));
}

void SchedInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<SchedScan>();
}

void SchedInitLocal(TableFunction::InitLocalInput &input) {
	input.SetLocalState<SchedLocal>();
}

void SchedClaim(TableFunction::ClaimBatchInput &input) {
	auto &local = input.GetLocalState<SchedLocal>();
	local.batch = input.GetGlobalState<SchedScan>().next_batch++;
	local.produced = 0;
	local.scheduled = false;
	local.loaded = false;
	input.SetClaimed(local.batch < SCHED_BATCHES);
}

void SchedScheduleIO(TableFunction::ScheduleIOInput &input) {
	sched_schedule_calls++;
	auto &local = input.GetLocalState<SchedLocal>();
	local.scheduled = true;
	input.AddTask(
	    [&local]() {
		    if (sched_fail) {
			    throw IOException("the schedule I/O task failed on purpose");
		    }
		    sched_tasks_run++;
		    local.loaded = true;
	    },
	    SCHED_TASK_BYTES);
	input.AddResidentSize(SCHED_RESIDENT_BYTES);
}

void SchedExec(TableFunction::ExecInput &input) {
	auto &local = input.GetLocalState<SchedLocal>();
	if (local.scheduled && !local.loaded) {
		sched_execs_before_load++;
	}
	auto chunk = input.GetOutputChunk();
	auto vec = chunk.GetVector(0);
	auto produced = std::min<int64_t>(static_cast<int64_t>(chunk.GetCapacity()), SCHED_ROWS - local.produced);
	auto data = vec.GetDataMutable<int64_t>();
	for (int64_t i = 0; i < produced; i++) {
		data[i] = local.batch * SCHED_ROWS + local.produced + i;
	}
	local.produced += produced;
	vec.SetSize(static_cast<idx_t>(produced));
}

void RegisterSched(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName("cpp_sched_single");
	single.WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("file", factory.CreateType(LogicalTypeId::ANY), FunctionParameterKind::POSITIONAL_ONLY);
	});
	single.SetBindCallback(SchedBind)
	    .SetInitGlobalCallback(SchedInitGlobal)
	    .SetInitLocalCallback(SchedInitLocal)
	    .SetClaimBatchCallback(SchedClaim)
	    .SetScheduleIOCallback(SchedScheduleIO)
	    .SetExecCallback(SchedExec)
	    .SetProjectionPushdown(true);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetSingleFileFunction(single);
	multi.SetName("cpp_sched").SetFileExtension("sched");
	conn.Register(multi);
}

int64_t SchedScalar(Connection &conn, const std::string &sql) {
	auto rows = CollectText(conn.Execute(sql));
	REQUIRE(rows.size() == 1);
	return std::stoll(rows[0]);
}

} // namespace

TEST_CASE("Stable C++API: a schedule I/O callback loads a batch before it is scanned", "[cpp_api][multi_file]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 4").Drain();
	RegisterSched(conn);
	LmFiles files({"0.sched", "1.sched", "2.sched", "3.sched", "4.sched", "5.sched"});
	const auto sql = "SELECT sum(v)::BIGINT FROM cpp_sched('" + files.Glob("*.sched") + "')";
	const int64_t file_rows = SCHED_BATCHES * SCHED_ROWS;
	const int64_t expected = 6 * (file_rows * (file_rows - 1) / 2);

	for (auto depth : {"-1", "0"}) {
		INFO("read_ahead_depth " << depth);
		conn.Execute(std::string("SET read_ahead_depth = ") + depth).Drain();
		sched_schedule_calls = 0;
		sched_tasks_run = 0;
		sched_execs_before_load = 0;
		REQUIRE(SchedScalar(conn, sql) == expected);
		REQUIRE(sched_execs_before_load == 0);
		REQUIRE(sched_tasks_run == sched_schedule_calls);
		REQUIRE(sched_schedule_calls <= 6 * SCHED_BATCHES);
		REQUIRE(sched_locals_alive == 0);
	}
	// the read-ahead charges the bytes the batches declared to its budget
	conn.Execute("SET async_threads = 2").Drain();
	conn.Execute("SET read_ahead_depth = 4").Drain();
	conn.Execute("CALL enable_logging('ReadAheadBudget')").Drain();
	REQUIRE(SchedScalar(conn, sql) == expected);
	conn.Execute("CALL disable_logging()").Drain();
	REQUIRE(
	    SchedScalar(conn, "SELECT (max(pending_bytes) >= " + std::to_string(SCHED_TASK_BYTES + SCHED_RESIDENT_BYTES) +
	                          ")::BIGINT FROM duckdb_logs_parsed('ReadAheadBudget')") == 1);
	conn.Execute("RESET read_ahead_depth").Drain();
	conn.Execute("RESET async_threads").Drain();

	// an exception thrown by a task fails the query with its message
	sched_fail = true;
	REQUIRE_THROWS_WITH(SchedScalar(conn, sql), Catch::Contains("the schedule I/O task failed on purpose"));
	sched_fail = false;

	// a LIMIT that stops the scan early leaves no local state behind
	REQUIRE(SchedScalar(conn, "SELECT count(*) FROM (SELECT v FROM cpp_sched('" + files.Glob("*.sched") +
	                              "') LIMIT 1)") == 1);
	REQUIRE(sched_locals_alive == 0);
	REQUIRE(sched_execs_before_load == 0);

	// a schedule I/O callback needs a claim batch callback
	auto &factory = conn.GetFactory();
	auto unclaimed = TableFunction::Create(factory);
	unclaimed.SetName("cpp_sched_unclaimed");
	unclaimed.SetBindCallback(SchedBind).SetExecCallback(SchedExec).SetScheduleIOCallback(SchedScheduleIO);
	REQUIRE_THROWS_WITH(conn.Register(unclaimed), Catch::Contains("must also have a claim batch callback"));
}
