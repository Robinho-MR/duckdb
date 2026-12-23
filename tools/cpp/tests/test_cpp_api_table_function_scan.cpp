#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: what a table function that reads files needs of a scan: the filters of the query as hints,
// virtual columns, and metrics.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

std::vector<int64_t> CollectBigints(QueryResult result) {
	std::vector<int64_t> out;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			REQUIRE(view.IsValid(i));
			out.push_back(view.Data<int64_t>()[view.SelAt(i)]);
		}
	}
	return out;
}

std::vector<int64_t> CollectSortedBigints(QueryResult result) {
	auto out = CollectBigints(std::move(result));
	std::sort(out.begin(), out.end());
	return out;
}

std::vector<std::string> CollectStrings(QueryResult result) {
	std::vector<std::string> out;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(0).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			REQUIRE(view.IsValid(i));
			out.emplace_back(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	return out;
}

// ---------------------------------------------------------------------------
// cpp_hint(n): two BIGINT columns, i = 0..n-1 and j = 2i. It reads the filters of the query, which it records, but
// produces every row regardless: it is up to the engine to apply them.
// ---------------------------------------------------------------------------

struct HintBind {
	int64_t count = 0;
};
struct HintGlobal {
	int64_t position = 0;
};

// What the last scan was told about the filters: the declared column of each, and the filter as text
std::vector<std::pair<idx_t, std::string>> seen_filters;
// The columns of the filters of every call, for the tests to clear
std::vector<idx_t> seen_filter_columns;

std::string Render(const TableFunction::FilterPushdownInput &input, const Expression &expression) {
	switch (expression.GetType()) {
	case ExpressionType::BOUND_COLUMN_REF:
		return "#" + std::to_string(input.GetColumnIndex(expression.GetColumnIndex()));
	case ExpressionType::VALUE_CONSTANT:
		return expression.GetConstantValue().ToText();
	default:
		break;
	}
	std::string name;
	switch (expression.GetType()) {
	case ExpressionType::COMPARE_EQUAL:
		name = "=";
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		name = ">=";
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		name = "<";
		break;
	case ExpressionType::CONJUNCTION_AND:
		name = "AND";
		break;
	default:
		name = "?";
		break;
	}
	std::string result = "(";
	for (idx_t i = 0; i < expression.GetChildCount(); i++) {
		result += (i ? " " + name + " " : "") + Render(input, expression.GetChild(i));
	}
	return result + ")";
}

void HintBindFunction(TableFunction::BindInput &input) {
	input.AddResultColumn("i", input.GetContext().GetFactory().ParseType("BIGINT"));
	input.AddResultColumn("j", input.GetContext().GetFactory().ParseType("BIGINT"));
	input.SetBindData<HintBind>(HintBind {input.GetConstantArgument(0).Get<int64_t>()});
}

// The declared column a predicate on a single column applies to
idx_t FilterColumn(const TableFunction::FilterPushdownInput &input, const Expression &expression) {
	if (expression.GetType() == ExpressionType::BOUND_COLUMN_REF) {
		return input.GetColumnIndex(expression.GetColumnIndex());
	}
	for (idx_t i = 0; i < expression.GetChildCount(); i++) {
		if (expression.GetChild(i).GetType() != ExpressionType::VALUE_CONSTANT) {
			return FilterColumn(input, expression.GetChild(i));
		}
	}
	return 0;
}

// Called while the query is optimized and again as the scan starts; the last call is the one that matters
void HintPushdown(TableFunction::FilterPushdownInput &input) {
	seen_filters.clear();
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto filter = input.GetFilter(i);
		seen_filters.emplace_back(FilterColumn(input, filter), Render(input, filter));
		seen_filter_columns.push_back(seen_filters.back().first);
	}
}

void HintInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<HintGlobal>();
}

void HintExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<HintBind>();
	auto &global = input.GetGlobalState<HintGlobal>();
	auto chunk = input.GetOutputChunk();
	const auto produced = std::min<int64_t>(std::min<int64_t>(bind.count - global.position, 5),
	                                        static_cast<int64_t>(chunk.GetCapacity()));
	for (idx_t v = 0; v < input.GetColumnCount(); v++) {
		auto vector = chunk.GetVector(v);
		auto *data = vector.GetDataMutable<int64_t>();
		const auto column = input.GetColumnIndex(v);
		for (int64_t row = 0; row < produced; row++) {
			data[row] = column == 0 ? global.position + row : 2 * (global.position + row);
		}
		vector.SetSize(static_cast<idx_t>(std::max<int64_t>(produced, 0)));
	}
	global.position += std::max<int64_t>(produced, 0);
}

// ---------------------------------------------------------------------------
// cpp_lines(file): one VARCHAR column "line", a row per line of the file, and the file_row_number virtual column.
// The lines of the tests are longer than blob_t::INLINE_LENGTH: an assertion build compiles the engine with
// DUCKDB_DEBUG_NO_INLINE, whose string_t reads the pointer even for values the API would inline.
// ---------------------------------------------------------------------------

struct LinesBind {
	std::vector<std::string> lines;
};
struct LinesGlobal {
	std::atomic<idx_t> position {0};
};

// How often the exec callback of cpp_lines was called, over all files
std::atomic<idx_t> lines_exec_calls {0};
std::atomic<idx_t> lines_empty_columns {0};
// The id of the line_pair custom virtual column a variant of cpp_lines declares
constexpr idx_t LINE_PAIR_COLUMN = TableFunction::CUSTOM_VIRTUAL_COLUMN_START + 7;

void LinesBindFunction(TableFunction::BindInput &input) {
	input.AddResultColumn("line", input.GetContext().GetFactory().ParseType("VARCHAR"));
	LinesBind bind;
	std::ifstream file(GetFilePath(input.GetConstantArgument(0)));
	std::string line;
	while (std::getline(file, line)) {
		bind.lines.push_back(line);
	}
	input.SetBindData<LinesBind>(std::move(bind));
}

// Like cpp_lines, but opens the file through the file system with what the multi-file reader knew about it
void LinesThroughFsBindFunction(TableFunction::BindInput &input) {
	input.AddResultColumn("line", input.GetContext().GetFactory().ParseType("VARCHAR"));
	auto file = input.GetConstantArgument(0);
	auto metadata = FileMetadata::Create();
	metadata.SetValues(file);
	auto handle = input.GetContext().GetFileSystem().OpenFile(GetFilePath(file), {FileFlags::READ}, metadata.AsView());
	std::string contents;
	char buffer[256];
	while (auto read = handle.Read(buffer, sizeof(buffer))) {
		contents.append(buffer, read);
	}
	LinesBind bind;
	std::istringstream stream(contents);
	std::string line;
	while (std::getline(stream, line)) {
		bind.lines.push_back(line);
	}
	input.SetBindData<LinesBind>(std::move(bind));
}

void LinesInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<LinesGlobal>();
}

void LinesExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<LinesBind>();
	auto &global = input.GetGlobalState<LinesGlobal>();
	lines_exec_calls++;
	auto chunk = input.GetOutputChunk();
	const auto start = global.position.fetch_add(chunk.GetCapacity());
	if (start >= bind.lines.size()) {
		return;
	}
	const auto count = std::min<idx_t>(bind.lines.size() - start, chunk.GetCapacity());
	for (idx_t v = 0; v < input.GetColumnCount(); v++) {
		auto vector = chunk.GetVector(v);
		vector.SetSize(count);
		const auto column = input.GetColumnIndex(v);
		if (TableFunction::IsCustomVirtualColumn(column)) {
			// the line_pair custom virtual column: which pair of lines of its file the line is in
			if (TableFunction::GetCustomVirtualColumnId(column) != LINE_PAIR_COLUMN) {
				throw InvalidInputException("unexpected custom virtual column");
			}
			auto *data = vector.GetDataMutable<int64_t>();
			for (idx_t row = 0; row < count; row++) {
				data[row] = static_cast<int64_t>((start + row) / 2);
			}
			continue;
		}
		if (TableFunction::IsVirtualColumn(column)) {
			// exec runs on worker threads, where Catch assertions are not thread-safe: fail the query instead
			if (TableFunction::GetVirtualColumn(column) == TableFunction::VirtualColumn::EMPTY) {
				// only the size of the vector counts
				lines_empty_columns++;
				continue;
			}
			if (TableFunction::GetVirtualColumn(column) != TableFunction::VirtualColumn::FILE_ROW_NUMBER) {
				throw InvalidInputException("unexpected virtual column");
			}
			auto *data = vector.GetDataMutable<int64_t>();
			for (idx_t row = 0; row < count; row++) {
				data[row] = static_cast<int64_t>(start + row);
			}
			continue;
		}
		if (column != 0) {
			throw InvalidInputException("unexpected column");
		}
		for (idx_t row = 0; row < count; row++) {
			vector.AssignString(row, bind.lines[start + row]);
		}
	}
}

// ---------------------------------------------------------------------------
// cpp_metrics(n): reports n row groups, of which the scan has read half
// ---------------------------------------------------------------------------

struct MetricsGlobal {
	std::atomic<idx_t> scanned {0};
	std::atomic<idx_t> position {0};
};

std::atomic<bool> metrics_rejected_unknown {false};

auto MetricRejected(TableFunction::MetricsInput &input, std::string_view name) -> bool {
	try {
		input.SetMetric(name, 1);
	} catch (const InvalidInputException &) {
		return true;
	}
	return false;
}

void MetricsBind(TableFunction::BindInput &input) {
	input.AddResultColumn("i", input.GetContext().GetFactory().ParseType("BIGINT"));
	input.SetBindData<HintBind>(HintBind {input.GetConstantArgument(0).Get<int64_t>()});
}

void MetricsInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<MetricsGlobal>();
}

void MetricsExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<MetricsGlobal>();
	constexpr idx_t ROWS = 3;
	auto chunk = input.GetOutputChunk();
	const auto start = global.position.fetch_add(chunk.GetCapacity());
	if (start >= ROWS) {
		return;
	}
	if (start == 0) {
		global.scanned = 5;
	}
	const auto count = std::min<idx_t>(ROWS - start, chunk.GetCapacity());
	auto vector = chunk.GetVector(0);
	auto *data = vector.GetDataMutable<int64_t>();
	for (idx_t row = 0; row < count; row++) {
		data[row] = static_cast<int64_t>(start + row);
	}
	vector.SetSize(count);
}

void MetricsReport(TableFunction::MetricsInput &input) {
	auto global = input.GetGlobalState<MetricsGlobal>();
	if (!global) {
		return;
	}
	input.SetMetric("operator.row_groups_scanned", global->scanned.exchange(0));
	input.SetMetric("operator.total_row_groups_to_scan", input.GetBindData<HintBind>().count);
	if (MetricRejected(input, "operator.no_such_metric") && MetricRejected(input, "latency") &&
	    MetricRejected(input, "operator.cpu_time")) {
		metrics_rejected_unknown = true;
	}
}

std::optional<QueryMetricsNode> FindOperator(const QueryMetricsNode &node, std::string_view name) {
	for (idx_t i = 0; i < node.GetChildCount(); i++) {
		auto child = node.GetChild(i);
		if (child.GetName() == name) {
			return child;
		}
		auto found = FindOperator(child, name);
		if (found) {
			return found;
		}
	}
	return std::nullopt;
}

} // namespace

TEST_CASE("Stable C++API: table function sees the filters when the scan starts", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = TableFunction::Create(factory);
	function.SetName("cpp_hint");
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	function.SetBindCallback(HintBindFunction)
	    .SetInitGlobalCallback(HintInitGlobal)
	    .SetExecCallback(HintExec)
	    .SetProjectionPushdown(true)
	    .SetFilterPushdownCallback(HintPushdown);
	conn.Register(function);

	// No filters, nothing offered
	seen_filters.clear();
	REQUIRE(CollectBigints(conn.Execute("SELECT i FROM cpp_hint(10)")).size() == 10);
	REQUIRE(seen_filters.empty());

	// The function produces every row, so it is the engine that leaves the ones that pass
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_hint(10) WHERE i >= 5 AND i < 8")) ==
	        std::vector<int64_t> {5, 6, 7});
	REQUIRE_FALSE(seen_filters.empty());
	for (auto &filter : seen_filters) {
		// The filter applies to the declared column i, and is written against it
		REQUIRE(filter.first == 0);
		REQUIRE(filter.second.find("#0") != std::string::npos);
	}
	std::string all_filters;
	for (auto &filter : seen_filters) {
		all_filters += filter.second;
	}
	REQUIRE(all_filters.find("5") != std::string::npos);

	// A filter on a column the query does not otherwise read keeps that column in the scan
	seen_filters.clear();
	REQUIRE(CollectBigints(conn.Execute("SELECT j FROM cpp_hint(10) WHERE i = 3")) == std::vector<int64_t> {6});
	REQUIRE(seen_filters.size() == 1);
	REQUIRE(seen_filters[0].first == 0);
	REQUIRE(seen_filters[0].second == "(#0 = 3)");

	// Filters on both columns
	seen_filters.clear();
	REQUIRE(CollectBigints(conn.Execute("SELECT i FROM cpp_hint(10) WHERE j = 8 AND i < 7")) ==
	        std::vector<int64_t> {4});
	std::vector<idx_t> columns;
	for (auto &filter : seen_filters) {
		columns.push_back(filter.first);
	}
	std::sort(columns.begin(), columns.end());
	REQUIRE(columns.front() == 0);
	REQUIRE(columns.back() == 1);

	// Everything it produces is filtered, batch after batch, and the scan still goes on to the end
	REQUIRE(CollectBigints(conn.Execute("SELECT i FROM cpp_hint(100) WHERE i = 99")) == std::vector<int64_t> {99});
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_hint(100) WHERE i > 1000")) ==
	        std::vector<int64_t> {0});

	// A scan whose rows all fail the filters can still be interrupted
	conn.Execute("SET max_execution_time = 200").Drain();
	REQUIRE_THROWS_AS(conn.Execute("SELECT count(*) FROM cpp_hint(1000000000000000) WHERE i < 0").Drain(),
	                  InterruptException);
}

TEST_CASE("Stable C++API: table function virtual columns need projection pushdown", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto virtual_function = TableFunction::Create(factory);
	virtual_function.SetName("cpp_virtual_without");
	virtual_function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	virtual_function.SetBindCallback(HintBindFunction)
	    .SetExecCallback(HintExec)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER);
	REQUIRE_THROWS_AS(conn.Register(virtual_function), Exception);
}

TEST_CASE("Stable C++API: table function virtual columns", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_virtual_columns";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "x is a long line\ny is a long line\nz is a long line\n";
	std::ofstream(second) << "p is a long line\nq is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER)
	    .AddVirtualColumn(TableFunction::VirtualColumn::EMPTY);
	conn.Register(single);

	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines").SetSingleFileFunction("cpp_lines").SetReaderType("Lines").SetFileExtension("lines");
	conn.Register(multi);

	const std::string files = "['" + first + "', '" + second + "']";
	lines_empty_columns = 0;
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_read_lines(" + files + ")")) ==
	        std::vector<int64_t> {5});
	// a query reading no column is served by the empty column
	REQUIRE(lines_empty_columns.load() > 0);
	REQUIRE(CollectStrings(conn.Execute("SELECT line || ':' || file_row_number FROM cpp_read_lines(" + files +
	                                    ") ORDER BY line")) ==
	        std::vector<std::string> {"p is a long line:0", "q is a long line:1", "x is a long line:0",
	                                  "y is a long line:1", "z is a long line:2"});
	REQUIRE(CollectStrings(conn.Execute("SELECT line FROM cpp_read_lines(" + files +
	                                    ") WHERE file_row_number = 1 ORDER BY line")) ==
	        std::vector<std::string> {"q is a long line", "y is a long line"});
	REQUIRE(CollectBigints(conn.Execute("SELECT max(file_row_number) FROM cpp_read_lines(" + files + ")")) ==
	        std::vector<int64_t> {2});

	// Not selected by default
	auto described = conn.Execute("SELECT * FROM cpp_read_lines('" + first + "')");
	REQUIRE(described.FetchChunk().GetVectorCount() == 1);

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: a multi-file function opens local files with what the glob knew", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_set_values";
	std::filesystem::create_directories(directory);
	// Binary, so that Windows writes no CRLF: the file system hands over the bytes as they are.
	std::ofstream((directory / "a.lines").string(), std::ios::binary) << "x is a long line\ny is a long line\n";
	std::ofstream((directory / "b.lines").string(), std::ios::binary) << "z is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_fs");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesThroughFsBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_fs").SetSingleFileFunction("cpp_lines_fs").SetReaderType("Lines");
	conn.Register(multi);

	// A glob of the local file system hands each file over with its version tag, which is a BLOB.
	const auto pattern = (directory / "*.lines").string();
	REQUIRE(CollectStrings(conn.Execute("SELECT line FROM cpp_read_lines_fs('" + pattern + "') ORDER BY line")) ==
	        std::vector<std::string> {"x is a long line", "y is a long line", "z is a long line"});
	// A single path is globbed too.
	const auto single_file = (directory / "b.lines").string();
	REQUIRE(CollectStrings(conn.Execute("SELECT line FROM cpp_read_lines_fs('" + single_file + "')")) ==
	        std::vector<std::string> {"z is a long line"});

	std::filesystem::remove_all(directory);
}

namespace {

// cpp_bytes_single(file): no rows; reports 100 bytes scanned per file, once, as the bytes since the last report
struct BytesScan {
	std::atomic<bool> reported {false};
};

void BytesBind(TableFunction::BindInput &input) {
	input.AddResultColumn("v", input.GetContext().GetFactory().ParseType("BIGINT"));
}

void BytesInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<BytesScan>();
}

void BytesExec(TableFunction::ExecInput &input) {
	input.GetOutputChunk().GetVector(0).SetSize(0);
}

void BytesMetrics(TableFunction::MetricsInput &input) {
	auto scan = input.GetGlobalState<BytesScan>();
	input.SetMetric("operator.bytes_scanned", scan && !scan->reported.exchange(true) ? 100 : 0);
}

std::optional<uint64_t> FindScanBytes(const QueryMetricsNode &node) {
	if (auto bytes = node.GetMetric("operator.bytes_scanned")) {
		return bytes->Get<uint64_t>();
	}
	for (idx_t i = 0; i < node.GetChildCount(); i++) {
		if (auto bytes = FindScanBytes(node.GetChild(i))) {
			return bytes;
		}
	}
	return std::nullopt;
}

} // namespace

TEST_CASE("Stable C++API: the bytes the files of a multi-file scan report are the query's bytes scanned",
          "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_bytes_scanned";
	std::filesystem::create_directories(directory);
	for (auto name : {"a.bytes", "b.bytes", "c.bytes"}) {
		std::ofstream((directory / name).string(), std::ios::binary) << "x";
	}

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_bytes_single");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(BytesBind)
	    .SetInitGlobalCallback(BytesInitGlobal)
	    .SetExecCallback(BytesExec)
	    .SetMetricsCallback(BytesMetrics);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_bytes").SetSingleFileFunction("cpp_bytes_single").SetReaderType("Bytes");
	conn.Register(multi);

	conn.Execute("SET threads = 2").Drain();
	conn.Execute("SET enable_profiling = 'no_output'").Drain();
	conn.EnableProfiling();
	const auto pattern = (directory / "*.bytes").string();
	conn.Execute("SELECT * FROM cpp_bytes('" + pattern + "')").Drain();

	// The query's total is the sum of what the files reported, as for the built-in readers
	auto metrics = conn.GetQueryMetrics();
	auto root = metrics.GetRoot();
	auto total = root.GetMetric("query.total_bytes_scanned");
	REQUIRE(total.has_value());
	REQUIRE(total->Get<uint64_t>() == 300);
	REQUIRE(FindScanBytes(root) == std::optional<uint64_t>(300));

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: table function virtual column indexes", "[cpp_api]") {
	REQUIRE_FALSE(TableFunction::IsVirtualColumn(0));
	REQUIRE_FALSE(TableFunction::IsVirtualColumn(1000));
	REQUIRE(TableFunction::IsVirtualColumn(TableFunction::VIRTUAL_COLUMN_START));
	REQUIRE(TableFunction::GetVirtualColumn(TableFunction::VIRTUAL_COLUMN_START) ==
	        TableFunction::VirtualColumn::FILE_ROW_NUMBER);
	REQUIRE_THROWS_AS(TableFunction::GetVirtualColumn(3), InvalidInputException);
	REQUIRE_THROWS_AS(TableFunction::GetVirtualColumn(TableFunction::VIRTUAL_COLUMN_START + 1000),
	                  InvalidInputException);
}

TEST_CASE("Stable C++API: table function metrics", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = TableFunction::Create(factory);
	function.SetName("cpp_metrics");
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	function.SetBindCallback(MetricsBind)
	    .SetInitGlobalCallback(MetricsInitGlobal)
	    .SetExecCallback(MetricsExec)
	    .SetMetricsCallback(MetricsReport);
	conn.Register(function);

	conn.Execute("SET enable_profiling = 'no_output'").Drain();
	conn.Execute("SET tracked_metrics = ['operator.row_groups_scanned', 'operator.total_row_groups_to_scan']").Drain();
	conn.EnableProfiling();
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_metrics(12)")) == std::vector<int64_t> {0, 1, 2});

	auto query_metrics = conn.GetQueryMetrics();
	auto scan = FindOperator(query_metrics.GetRoot(), "TABLE_SCAN");
	REQUIRE(scan.has_value());
	auto scanned = scan->GetMetric("operator.row_groups_scanned");
	auto total = scan->GetMetric("operator.total_row_groups_to_scan");
	REQUIRE(scanned.has_value());
	REQUIRE(total.has_value());
	REQUIRE(scanned->Get<uint64_t>() == 5);
	REQUIRE(total->Get<uint64_t>() == 12);
	REQUIRE(metrics_rejected_unknown.load());
}

TEST_CASE("Stable C++API: filter pushdown sees the index of a virtual column", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_virtual_column_filters";
	std::filesystem::create_directories(directory);
	const auto file = (directory / "a.lines").string();
	std::ofstream(file) << "x is a long line\ny is a long line\nz is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_hint");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .SetFilterPushdownCallback(HintPushdown)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER);
	conn.Register(single);

	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_hint")
	    .SetSingleFileFunction("cpp_lines_hint")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	// Scanned directly: the callback runs while the query is optimized and as the scan starts
	for (auto function : {"cpp_lines_hint", "cpp_read_lines_hint"}) {
		INFO(function);
		seen_filter_columns.clear();
		REQUIRE(CollectStrings(conn.Execute(std::string("SELECT line FROM ") + function + "('" + file +
		                                    "') WHERE file_row_number = 1")) ==
		        std::vector<std::string> {"y is a long line"});
		REQUIRE_FALSE(seen_filter_columns.empty());
		for (auto column : seen_filter_columns) {
			REQUIRE(TableFunction::IsVirtualColumn(column));
			REQUIRE(TableFunction::GetVirtualColumn(column) == TableFunction::VirtualColumn::FILE_ROW_NUMBER);
		}
	}

	std::filesystem::remove_all(directory);
}

namespace {

// ---------------------------------------------------------------------------
// cpp_numbers(file): one column "i" of the type on the first line of the file, with a row per other line.
// ---------------------------------------------------------------------------

struct NumbersBind {
	bool is_bigint = false;
	std::vector<int64_t> values;
};

void NumbersBindFunction(TableFunction::BindInput &input) {
	std::ifstream file(GetFilePath(input.GetConstantArgument(0)));
	std::string line;
	std::getline(file, line);
	NumbersBind bind;
	bind.is_bigint = line == "BIGINT";
	input.AddResultColumn("i", input.GetContext().GetFactory().ParseType(line));
	while (std::getline(file, line)) {
		bind.values.push_back(std::stoll(line));
	}
	input.SetBindData<NumbersBind>(std::move(bind));
}

void NumbersExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<NumbersBind>();
	auto &global = input.GetGlobalState<LinesGlobal>();
	auto chunk = input.GetOutputChunk();
	const auto start = global.position.fetch_add(chunk.GetCapacity());
	if (start >= bind.values.size()) {
		return;
	}
	const auto count = std::min<idx_t>(bind.values.size() - start, chunk.GetCapacity());
	auto vector = chunk.GetVector(0);
	for (idx_t row = 0; row < count; row++) {
		if (bind.is_bigint) {
			vector.GetDataMutable<int64_t>()[row] = bind.values[start + row];
		} else {
			vector.GetDataMutable<int32_t>()[row] = static_cast<int32_t>(bind.values[start + row]);
		}
	}
	vector.SetSize(count);
}

} // namespace

TEST_CASE("Stable C++API: filters of a multi-file scan apply to the values in the type of the scan", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_filter_types";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.numbers").string();
	const auto second = (directory / "b.numbers").string();
	std::ofstream(first) << "INTEGER\n1\n2\n";
	std::ofstream(second) << "BIGINT\n3000000000\n5\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_numbers");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(NumbersBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(NumbersExec)
	    .SetProjectionPushdown(true)
	    .SetFilterPushdownCallback(HintPushdown);
	conn.Register(single);

	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_numbers")
	    .SetSingleFileFunction("cpp_numbers")
	    .SetReaderType("Numbers")
	    .SetFileExtension("numbers");
	conn.Register(multi);

	// The INTEGER file is read as BIGINT, the type of the scan, before the filters apply
	const auto source = "FROM cpp_read_numbers(['" + first + "', '" + second + "'], union_by_name = true) ";
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i " + source)) == std::vector<int64_t> {1, 2, 5, 3000000000});
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i " + source + "WHERE i >= 2147483648")) ==
	        std::vector<int64_t> {3000000000});
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i " + source + "WHERE i = 2 OR i = 5")) ==
	        std::vector<int64_t> {2, 5});
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i " + source + "WHERE i < 3")) == std::vector<int64_t> {1, 2});
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i " + source + "WHERE i > 1 AND i < 2147483648")) ==
	        std::vector<int64_t> {2, 5});

	std::filesystem::remove_all(directory);
}

namespace {

// How often the statistics callback of cpp_lines_stats was called
std::atomic<idx_t> lines_stats_calls {0};

// The bounds of the lines of the file
void LinesStats(TableFunction::StatsInput &input) {
	lines_stats_calls++;
	auto &bind = input.GetBindData<LinesBind>();
	auto bounds = std::minmax_element(bind.lines.begin(), bind.lines.end());
	auto &factory = input.GetContext().GetFactory();
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, varchar_t(*bounds.first)));
	fields.emplace_back("max", Value::Create(factory, varchar_t(*bounds.second)));
	input.GetResultStats().SetValue(Value::CreateStruct(factory, fields));
}

} // namespace

TEST_CASE("Stable C++API: multi-file function uses the stats callback of its table function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_stats";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "b is a long line\nc is a long line\n";
	std::ofstream(second) << "x is a long line\ny is a long line\nz is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_stats");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .SetStatsCallback(LinesStats);
	conn.Register(single);

	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_stats")
	    .SetSingleFileFunction("cpp_lines_stats")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	auto count = [&](const std::string &files, const std::string &predicate) {
		lines_stats_calls = 0;
		lines_exec_calls = 0;
		return CollectBigints(
		    conn.Execute("SELECT count(*) FROM cpp_read_lines_stats(" + files + ") WHERE line " + predicate));
	};

	// The statistics rule out the predicate, so no file is scanned
	const auto one_file = "'" + first + "'";
	REQUIRE(count(one_file, "> 'd'") == std::vector<int64_t> {0});
	REQUIRE(lines_stats_calls > 0);
	REQUIRE(lines_exec_calls == 0);
	REQUIRE(count(one_file, "> 'b'") == std::vector<int64_t> {2});
	REQUIRE(lines_exec_calls > 0);

	// The statistics of a scan of several files are those of all of them, which union_by_name opens at bind
	const auto both_files = "['" + first + "', '" + second + "'], union_by_name = true";
	REQUIRE(count(both_files, "< 'a'") == std::vector<int64_t> {0});
	REQUIRE(lines_stats_calls > 0);
	REQUIRE(lines_exec_calls == 0);
	REQUIRE(count(both_files, "> 'zz'") == std::vector<int64_t> {0});
	REQUIRE(lines_exec_calls == 0);
	REQUIRE(count(both_files, "> 'x'") == std::vector<int64_t> {3});
	REQUIRE(lines_exec_calls > 0);
	REQUIRE(count(both_files, "< 'c'") == std::vector<int64_t> {1});
	REQUIRE(lines_exec_calls > 0);

	std::filesystem::remove_all(directory);
}

namespace {

std::vector<std::string> CollectExplainValues(QueryResult result) {
	std::vector<std::string> out;
	while (auto chunk = result.FetchChunk()) {
		auto view = chunk.GetVector(1).GetView();
		for (idx_t i = 0; i < chunk.GetRowCount(); i++) {
			REQUIRE(view.IsValid(i));
			out.emplace_back(view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
	return out;
}

std::atomic<idx_t> to_string_calls {0};

void HintToString(TableFunction::ToStringInput &input) {
	to_string_calls++;
	auto &bind = input.GetBindData<HintBind>();
	input.Set("Remote Table", "remote.rows_" + std::to_string(bind.count));
	input.Set("Mode", "first");
	// Setting a key again replaces its value, in place
	input.Set("Mode", "streaming");
}

void FailingToString(TableFunction::ToStringInput &) {
	throw InvalidInputException("cannot describe the scan");
}

void EmptyKeyToString(TableFunction::ToStringInput &input) {
	input.Set("", "nothing");
}

void RegisterToStringFunction(Connection &conn, const std::string &name, TableFunction::ToStringCallback callback) {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	function.SetBindCallback(HintBindFunction)
	    .SetInitGlobalCallback(HintInitGlobal)
	    .SetExecCallback(HintExec)
	    .SetToStringCallback(callback);
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: table function describes its scan in the query plan", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterToStringFunction(conn, "cpp_described", HintToString);
	RegisterToStringFunction(conn, "cpp_describe_fails", FailingToString);
	RegisterToStringFunction(conn, "cpp_describe_empty_key", EmptyKeyToString);

	// The physical plan shows what the callback reports instead of the name of the function
	to_string_calls = 0;
	auto plan = CollectExplainValues(conn.Execute("EXPLAIN SELECT i FROM cpp_described(7) WHERE j > 2"));
	REQUIRE(plan.size() == 1);
	auto &text = plan[0];
	REQUIRE(text.find("Remote Table") != std::string::npos);
	REQUIRE(text.find("remote.rows_7") != std::string::npos);
	REQUIRE(text.find("streaming") != std::string::npos);
	REQUIRE(text.find("first") == std::string::npos);
	REQUIRE(text.find("CPP_DESCRIBED") == std::string::npos);
	REQUIRE(to_string_calls > 0);

	// The logical plans show it too
	conn.Execute("SET explain_output = 'all'").Drain();
	auto plans = CollectExplainValues(conn.Execute("EXPLAIN SELECT i FROM cpp_described(3)"));
	REQUIRE(plans.size() == 3);
	for (auto &entry : plans) {
		REQUIRE(entry.find("remote.rows_3") != std::string::npos);
	}
	conn.Execute("SET explain_output = 'physical_only'").Drain();

	// The scan itself is unaffected (assertion builds also render plans while executing, so calls are not counted)
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_described(3)")) == std::vector<int64_t> {0, 1, 2});

	// The errors of the callback fail the EXPLAIN
	REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN SELECT * FROM cpp_describe_fails(3)").Drain(),
	                    Catch::Contains("cannot describe the scan"));
	REQUIRE_THROWS_WITH(conn.Execute("EXPLAIN SELECT * FROM cpp_describe_empty_key(3)").Drain(),
	                    Catch::Contains("the key cannot be empty"));
}

namespace {

void UserDataToString(TableFunction::ToStringInput &input) {
	input.Set("Server", input.GetUserData<std::string>());
}

} // namespace

TEST_CASE("Stable C++API: table function to string callback with user data, profiling and no callback", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterToStringFunction(conn, "cpp_described", HintToString);
	RegisterToStringFunction(conn, "cpp_describe_fails", FailingToString);
	RegisterToStringFunction(conn, "cpp_not_described", nullptr);
	{
		auto &factory = conn.GetFactory();
		auto function = TableFunction::Create(factory);
		function.SetName("cpp_described_by_user_data");
		function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
		function.SetBindCallback(HintBindFunction)
		    .SetInitGlobalCallback(HintInitGlobal)
		    .SetExecCallback(HintExec)
		    .SetToStringCallback(UserDataToString)
		    .SetUserData<std::string>("db.example.com");
		conn.Register(function);
	}

	// Without the callback the physical plan shows the default Function entry
	auto plain = CollectExplainValues(conn.Execute("EXPLAIN SELECT * FROM cpp_not_described(3)"));
	REQUIRE(plain.size() == 1);
	REQUIRE(plain[0].find("Function") != std::string::npos);
	REQUIRE(plain[0].find("CPP_NOT_DESCRIBED") != std::string::npos);

	// The callback reads the user data
	auto with_user_data = CollectExplainValues(conn.Execute("EXPLAIN SELECT * FROM cpp_described_by_user_data(3)"));
	REQUIRE(with_user_data.size() == 1);
	REQUIRE(with_user_data[0].find("db.example.com") != std::string::npos);

	// EXPLAIN ANALYZE runs the query with profiling and shows the reported pairs
	auto analyzed = CollectExplainValues(conn.Execute("EXPLAIN ANALYZE SELECT * FROM cpp_described(3)"));
	REQUIRE(analyzed.size() == 1);
	REQUIRE(analyzed[0].find("remote.rows_3") != std::string::npos);

	// With profiling enabled the callback runs while the query executes, so its errors fail the query
	conn.Execute("SET enable_profiling = 'no_output'").Drain();
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_described(2)")) == std::vector<int64_t> {0, 1});
	REQUIRE_THROWS_WITH(conn.Execute("SELECT i FROM cpp_describe_fails(2)").Drain(),
	                    Catch::Contains("cannot describe the scan"));
}

namespace {

// cpp_tasks(count, mode): one row per call. Before each row the scan blocks: with mode 0 on Yield(), with mode 1 on a
// task computing the next value, with mode 2 on a task that throws.
struct TasksBind {
	int64_t count;
	int64_t mode;
};
struct TasksGlobal {
	int64_t next = 0;
	bool blocked = false;
	// Written by the task, read by the next call
	std::atomic<int64_t> computed {-1};
};

std::atomic<int64_t> tasks_exec_calls {0};

void TasksBindFunction(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	input.AddResultColumn("v", factory.ParseType("BIGINT"));
	input.SetBindData<TasksBind>(
	    TasksBind {input.GetConstantArgument(0).Get<int64_t>(), input.GetConstantArgument(1).Get<int64_t>()});
}

void TasksInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<TasksGlobal>();
}

void TasksExec(TableFunction::ExecInput &input) {
	const auto &bind = input.GetBindData<TasksBind>();
	auto &global = input.GetGlobalState<TasksGlobal>();
	tasks_exec_calls++;
	auto vec = input.GetOutputChunk().GetVector(0);
	if (global.next >= bind.count) {
		vec.SetSize(0);
		input.SetResult(ScanResult::FINISHED);
		return;
	}
	if (!global.blocked) {
		global.blocked = true;
		vec.SetSize(0);
		switch (bind.mode) {
		case 0:
			input.Yield();
			break;
		case 1: {
			auto value = global.next * 10;
			auto &computed = global.computed;
			input.AddTask([value, &computed]() { computed = value; });
			break;
		}
		default:
			input.AddTask([]() { throw InvalidInputException("the task threw"); });
			break;
		}
		return;
	}
	global.blocked = false;
	auto value = global.next;
	if (bind.mode == 1) {
		// the task ran before this call
		value = global.computed.exchange(-1);
	}
	global.next++;
	vec.GetDataMutable<int64_t>()[0] = value;
	vec.SetSize(1);
	input.SetResult(ScanResult::HAVE_MORE_OUTPUT);
}

// ---------------------------------------------------------------------------
// cpp_nested_file(file): one row with column c. The file holds the type of c, the text of its value, and optionally
// the field ids of c and of the elements of its list, which the get bind info callback reports.
// ---------------------------------------------------------------------------

struct NestedFileBind {
	std::string type;
	std::string value;
	std::vector<int32_t> field_ids;
};
struct NestedFileGlobal {
	bool done = false;
};

void NestedFileBindFunction(TableFunction::BindInput &input) {
	NestedFileBind bind;
	std::ifstream file(GetFilePath(input.GetConstantArgument(0)));
	std::getline(file, bind.type);
	std::getline(file, bind.value);
	int32_t field_id;
	while (file >> field_id) {
		bind.field_ids.push_back(field_id);
	}
	input.AddResultColumn("c", input.GetContext().GetFactory().ParseType(bind.type));
	input.SetBindData<NestedFileBind>(std::move(bind));
}

void NestedFileGetBindInfo(TableFunction::GetBindInfoInput &input) {
	auto &bind = input.GetBindData<NestedFileBind>();
	auto &factory = input.GetContext().GetFactory();
	if (bind.field_ids.size() >= 1) {
		input.SetColumnIdentifier(0, Value::Create(factory, bind.field_ids[0]));
	}
	if (bind.field_ids.size() >= 2) {
		input.SetColumnIdentifier(0, {0}, Value::Create(factory, bind.field_ids[1]));
	}
}

void NestedFileInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<NestedFileGlobal>();
}

void NestedFileExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<NestedFileBind>();
	auto &global = input.GetGlobalState<NestedFileGlobal>();
	if (global.done) {
		return;
	}
	global.done = true;
	auto &factory = input.GetContext().GetFactory();
	auto value = Value::Create(factory, varchar_t(bind.value)).Cast(factory, factory.ParseType(bind.type));
	auto vector = input.GetOutputChunk().GetVector(0);
	vector.SetSize(1);
	vector.SetValue(0, value);
}

} // namespace

TEST_CASE("Stable C++API: table function blocks its scan on tasks", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	const auto bigint = factory.ParseType("BIGINT");

	auto function = TableFunction::Create(factory);
	function.SetName("cpp_tasks").WithSignature([&](FunctionSignature &sig) {
		sig.AddParameter("count", bigint);
		sig.AddParameter("mode", bigint);
	});
	function.SetBindCallback(TasksBindFunction).SetInitGlobalCallback(TasksInitGlobal).SetExecCallback(TasksExec);
	conn.Register(function);

	for (auto strategy : {"DEFAULT", "SYNCHRONOUS"}) {
		INFO(strategy);
		conn.Execute(std::string("SET debug_physical_table_scan_execution_strategy=") + strategy).Drain();

		// an empty batch after Yield does not end the scan: the rows after it are still produced
		tasks_exec_calls = 0;
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM cpp_tasks(3, 0)")) == std::vector<int64_t> {0, 1, 2});
		// three blocked calls, three producing a row, and the one declaring the scan finished
		REQUIRE(tasks_exec_calls == 7);

		// a task runs before the next call, which reads what it computed
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM cpp_tasks(3, 1)")) == std::vector<int64_t> {0, 10, 20});
		REQUIRE(CollectBigints(conn.Execute("SELECT * FROM cpp_tasks(0, 1)")).empty());

		// an exception a task throws fails the query
		REQUIRE_THROWS_WITH(conn.Execute("SELECT * FROM cpp_tasks(3, 2)").Drain(), Catch::Contains("the task threw"));
	}
}

namespace {

// cpp_blocks(n): cpp_hint's rows, with the custom virtual columns "block" (the row divided by 5) and "label"
constexpr idx_t BLOCK_COLUMN = TableFunction::CUSTOM_VIRTUAL_COLUMN_START;
constexpr idx_t LABEL_COLUMN = TableFunction::CUSTOM_VIRTUAL_COLUMN_END - 1;

void BlocksExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<HintBind>();
	auto &global = input.GetGlobalState<HintGlobal>();
	auto chunk = input.GetOutputChunk();
	const auto produced = std::min<int64_t>(std::min<int64_t>(bind.count - global.position, 5),
	                                        static_cast<int64_t>(chunk.GetCapacity()));
	const auto count = static_cast<idx_t>(std::max<int64_t>(produced, 0));
	for (idx_t v = 0; v < input.GetColumnCount(); v++) {
		auto vector = chunk.GetVector(v);
		vector.SetSize(count);
		const auto column = input.GetColumnIndex(v);
		if (TableFunction::IsCustomVirtualColumn(column) &&
		    TableFunction::GetCustomVirtualColumnId(column) == LABEL_COLUMN) {
			for (idx_t row = 0; row < count; row++) {
				vector.AssignString(row, "label of a row, longer than inlined " +
				                             std::to_string(global.position + static_cast<int64_t>(row)));
			}
			continue;
		}
		auto *data = vector.GetDataMutable<int64_t>();
		for (idx_t row = 0; row < count; row++) {
			const auto value = global.position + static_cast<int64_t>(row);
			if (TableFunction::IsCustomVirtualColumn(column)) {
				if (TableFunction::GetCustomVirtualColumnId(column) != BLOCK_COLUMN) {
					throw InvalidInputException("unexpected custom virtual column");
				}
				data[row] = value / 5;
			} else {
				data[row] = column == 0 ? value : 2 * value;
			}
		}
	}
	global.position += static_cast<int64_t>(count);
}

auto MakeBlocksFunction(Connection &conn, const std::string &name) -> TableFunction {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	function.SetBindCallback(HintBindFunction)
	    .SetInitGlobalCallback(HintInitGlobal)
	    .SetExecCallback(BlocksExec)
	    .SetProjectionPushdown(true);
	return function;
}

} // namespace

TEST_CASE("Stable C++API: table function custom virtual columns", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto function = MakeBlocksFunction(conn, "cpp_blocks");
	function.AddCustomVirtualColumn(BLOCK_COLUMN, "block", factory.ParseType("BIGINT"))
	    .AddCustomVirtualColumn(LABEL_COLUMN, "label", factory.ParseType("VARCHAR"));
	conn.Register(function);

	REQUIRE(CollectBigints(conn.Execute("SELECT block FROM cpp_blocks(12) ORDER BY i")) ==
	        std::vector<int64_t> {0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 2});
	REQUIRE(CollectBigints(conn.Execute("SELECT j FROM cpp_blocks(12) WHERE block = 2 ORDER BY j")) ==
	        std::vector<int64_t> {20, 22});
	REQUIRE(CollectStrings(conn.Execute("SELECT label FROM cpp_blocks(12) WHERE i = 7")) ==
	        std::vector<std::string> {"label of a row, longer than inlined 7"});
	REQUIRE(CollectBigints(conn.Execute("SELECT count(DISTINCT label) + max(block) FROM cpp_blocks(12)")) ==
	        std::vector<int64_t> {14});

	// Not selected by default
	{
		auto described = conn.Execute("SELECT * FROM cpp_blocks(3)");
		REQUIRE(described.FetchChunk().GetVectorCount() == 2);
	}

	// A declared column of the same name hides it
	auto hidden = MakeBlocksFunction(conn, "cpp_blocks_hidden");
	hidden.AddCustomVirtualColumn(BLOCK_COLUMN, "j", factory.ParseType("BIGINT"));
	conn.Register(hidden);
	REQUIRE(CollectBigints(conn.Execute("SELECT j FROM cpp_blocks_hidden(3) ORDER BY j")) ==
	        std::vector<int64_t> {0, 2, 4});
}

TEST_CASE("Stable C++API: table function custom virtual column refusals", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto bigint = factory.ParseType("BIGINT");

	auto function = MakeBlocksFunction(conn, "cpp_blocks_refused");
	REQUIRE_THROWS_WITH(function.AddCustomVirtualColumn(TableFunction::CUSTOM_VIRTUAL_COLUMN_START - 1, "a", bigint),
	                    Catch::Contains("is not at least 1024"));
	REQUIRE_THROWS_WITH(function.AddCustomVirtualColumn(TableFunction::CUSTOM_VIRTUAL_COLUMN_END, "a", bigint),
	                    Catch::Contains("is not at least 1024"));
	REQUIRE_THROWS_WITH(function.AddCustomVirtualColumn(BLOCK_COLUMN, "", bigint),
	                    Catch::Contains("the name cannot be empty"));
	REQUIRE_THROWS_WITH(function.AddCustomVirtualColumn(BLOCK_COLUMN, "a", factory.CreateType(LogicalTypeId::ANY)),
	                    Catch::Contains("fully defined concrete type"));
	function.AddCustomVirtualColumn(BLOCK_COLUMN, "a", bigint);
	REQUIRE_THROWS_WITH(function.AddCustomVirtualColumn(BLOCK_COLUMN, "b", bigint),
	                    Catch::Contains("already declared a virtual column"));
	REQUIRE_THROWS_WITH(function.AddCustomVirtualColumn(BLOCK_COLUMN + 1, "a", bigint),
	                    Catch::Contains("already declared a virtual column"));

	// Like the built-in virtual columns, they need projection pushdown
	auto without_projection = MakeBlocksFunction(conn, "cpp_blocks_no_projection");
	without_projection.SetProjectionPushdown(false).AddCustomVirtualColumn(BLOCK_COLUMN, "block", bigint);
	REQUIRE_THROWS_WITH(conn.Register(without_projection), Catch::Contains("requires projection pushdown"));

	// They cannot take the name of the built-in one next to it
	auto clash = MakeBlocksFunction(conn, "cpp_blocks_clash");
	clash.AddCustomVirtualColumn(BLOCK_COLUMN, "file_row_number", bigint)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER);
	REQUIRE_THROWS_WITH(conn.Register(clash), Catch::Contains("named file_row_number"));

	REQUIRE(TableFunction::IsCustomVirtualColumn(TableFunction::VIRTUAL_COLUMN_START + BLOCK_COLUMN));
	REQUIRE_FALSE(TableFunction::IsCustomVirtualColumn(TableFunction::VIRTUAL_COLUMN_START));
	REQUIRE_FALSE(TableFunction::IsCustomVirtualColumn(BLOCK_COLUMN));
	REQUIRE(TableFunction::GetCustomVirtualColumnId(TableFunction::VIRTUAL_COLUMN_START + LABEL_COLUMN) ==
	        LABEL_COLUMN);
	REQUIRE_THROWS_WITH(TableFunction::GetCustomVirtualColumnId(TableFunction::VIRTUAL_COLUMN_START),
	                    Catch::Contains("does not stand for a custom virtual column"));
}

TEST_CASE("Stable C++API: multi-file function produces the custom virtual columns of its files", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_custom_virtual_columns";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "x is a long line\ny is a long line\nz is a long line\n";
	std::ofstream(second) << "p is a long line\nq is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_pairs");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER)
	    .AddCustomVirtualColumn(LINE_PAIR_COLUMN, "line_pair", factory.ParseType("BIGINT"));
	conn.Register(single);

	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_pairs")
	    .SetSingleFileFunction("cpp_lines_pairs")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	const std::string files = "['" + first + "', '" + second + "']";
	REQUIRE(CollectStrings(conn.Execute("SELECT line || ':' || line_pair || ':' || file_row_number FROM "
	                                    "cpp_read_lines_pairs(" +
	                                    files + ") ORDER BY line")) ==
	        std::vector<std::string> {"p is a long line:0:0", "q is a long line:0:1", "x is a long line:0:0",
	                                  "y is a long line:0:1", "z is a long line:1:2"});
	REQUIRE(CollectStrings(conn.Execute("SELECT line FROM cpp_read_lines_pairs(" + files + ") WHERE line_pair = 1")) ==
	        std::vector<std::string> {"z is a long line"});
	// On a single file, through the function itself
	REQUIRE(CollectBigints(conn.Execute("SELECT line_pair FROM cpp_lines_pairs('" + first + "') ORDER BY line")) ==
	        std::vector<int64_t> {0, 0, 1});

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: multi-file scan with an explicit schema produces virtual columns", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_virtual_columns_schema";
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "x is a long line\ny is a long line\nz is a long line\n";
	std::ofstream(second) << "p is a long line\nq is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_schema");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER)
	    .AddCustomVirtualColumn(LINE_PAIR_COLUMN, "line_pair", factory.ParseType("BIGINT"));
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_schema")
	    .SetSingleFileFunction("cpp_lines_schema")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	// the schema renames the column, and binds no file: the virtual columns still come from the function
	const std::string call = "cpp_read_lines_schema(['" + first + "', '" + second +
	                         "'], schema = map {'line': {name: 'text', type: 'VARCHAR', default_value: NULL}}";
	REQUIRE(CollectStrings(conn.Execute("SELECT text || ':' || line_pair || ':' || file_row_number FROM " + call +
	                                    ") ORDER BY text")) ==
	        std::vector<std::string> {"p is a long line:0:0", "q is a long line:0:1", "x is a long line:0:0",
	                                  "y is a long line:0:1", "z is a long line:1:2"});
	REQUIRE(CollectStrings(conn.Execute("SELECT text FROM " + call + ") WHERE line_pair = 1")) ==
	        std::vector<std::string> {"z is a long line"});
	// the file_row_number option reads the same virtual column
	REQUIRE(CollectBigints(
	            conn.Execute("SELECT count(*) FROM " + call + ", file_row_number = true) WHERE file_row_number < 2")) ==
	        std::vector<int64_t> {4});
	REQUIRE_THROWS_WITH(conn.Execute("SELECT no_such_column FROM " + call + ")").Drain(),
	                    Catch::Contains("no_such_column"));

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: custom virtual columns of a hive-partitioned multi-file scan", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_custom_virtual_columns_hive";
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory / "part=1");
	std::filesystem::create_directories(directory / "part=2");
	std::ofstream((directory / "part=1" / "a.lines").string())
	    << "x is a long line\ny is a long line\nz is a long line\n";
	std::ofstream((directory / "part=2" / "b.lines").string()) << "p is a long line\nq is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_pairs_hive");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .AddCustomVirtualColumn(LINE_PAIR_COLUMN, "line_pair", factory.ParseType("BIGINT"));
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_pairs_hive")
	    .SetSingleFileFunction("cpp_lines_pairs_hive")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	// every file's reader produces the column, next to the partition column and the file name
	const auto pattern = (directory / "*" / "*.lines").string();
	REQUIRE(
	    CollectStrings(conn.Execute("SELECT line || ':' || line_pair || ':' || part FROM cpp_read_lines_pairs_hive('" +
	                                pattern + "', hive_partitioning = true) ORDER BY line")) ==
	    std::vector<std::string> {"p is a long line:0:2", "q is a long line:0:2", "x is a long line:0:1",
	                              "y is a long line:0:1", "z is a long line:1:1"});
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_read_lines_pairs_hive('" + pattern +
	                                    "', hive_partitioning = true) WHERE part = 1 AND line_pair = 0")) ==
	        std::vector<int64_t> {2});
	REQUIRE(CollectBigints(conn.Execute("SELECT max(line_pair) FROM cpp_read_lines_pairs_hive('" + pattern +
	                                    "', hive_partitioning = true) WHERE filename LIKE '%a.lines'")) ==
	        std::vector<int64_t> {1});

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: custom virtual columns of a multi-file scan with union_by_name", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_custom_virtual_columns_union";
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "x is a long line\ny is a long line\nz is a long line\n";
	std::ofstream(second) << "p is a long line\nq is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_pairs_union");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER)
	    .AddCustomVirtualColumn(LINE_PAIR_COLUMN, "line_pair", factory.ParseType("BIGINT"));
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_pairs_union")
	    .SetSingleFileFunction("cpp_lines_pairs_union")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	// without a combine schema callback every file is bound on its own: the columns still come from the first file
	const std::string files = "['" + first + "', '" + second + "']";
	for (auto single_file : {false, true}) {
		INFO(single_file);
		const auto source = single_file ? "'" + first + "'" : files;
		REQUIRE(CollectBigints(conn.Execute("SELECT max(line_pair) FROM cpp_read_lines_pairs_union(" + source +
		                                    ", union_by_name = true)")) == std::vector<int64_t> {1});
	}
	REQUIRE(CollectStrings(conn.Execute("SELECT line || ':' || line_pair || ':' || file_row_number FROM "
	                                    "cpp_read_lines_pairs_union(" +
	                                    files + ", union_by_name = true) ORDER BY line")) ==
	        std::vector<std::string> {"p is a long line:0:0", "q is a long line:0:1", "x is a long line:0:0",
	                                  "y is a long line:0:1", "z is a long line:1:2"});

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: a schema maps the nested fields of the files of a multi-file function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_nested_schema";
	std::filesystem::create_directories(directory);
	const auto plain = (directory / "plain.nested").string();
	const auto with_ids = (directory / "with_ids.nested").string();
	const auto map_file = (directory / "map.nested").string();
	const auto list_file = (directory / "list.nested").string();
	const std::string struct_type = "STRUCT(names VARCHAR[], items STRUCT(x INTEGER, y VARCHAR)[])";
	std::ofstream(plain) << struct_type << "\n{'names': [a, b], 'items': [{'x': 1, 'y': p}, {'x': 2, 'y': q}]}\n";
	std::ofstream(with_ids) << "INTEGER[]\n[5, 6]\n7 8\n";
	std::ofstream(map_file) << "MAP(VARCHAR, INTEGER[])\n{k=[1, 2]}\n";
	std::ofstream(list_file) << "INTEGER[]\n[3]\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_nested_file");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(NestedFileBindFunction)
	    .SetGetBindInfoCallback(NestedFileGetBindInfo)
	    .SetInitGlobalCallback(NestedFileInitGlobal)
	    .SetExecCallback(NestedFileExec);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_nested").SetSingleFileFunction("cpp_nested_file").SetReaderType("Nested");
	conn.Register(multi);

	// The keys of the elements of a list are not part of the logical type: whatever the schema calls them, they map
	// onto the elements of the file, here inside a STRUCT and inside the STRUCT elements of a LIST
	for (auto element : {"list", "array", "element"}) {
		INFO(element);
		const std::string schema =
		    "{'c': {name: 'c', type: '" + struct_type +
		    "', default_value: NULL, children: MAP {"
		    "'names': {name: 'names', type: 'VARCHAR[]', default_value: NULL, children: MAP {'" +
		    element +
		    "': {name: 'element', type: 'VARCHAR', default_value: NULL, children: NULL}}}, "
		    "'items': {name: 'items', type: 'STRUCT(x INTEGER, y VARCHAR)[]', default_value: NULL, children: MAP {'" +
		    element +
		    "': {name: 'element', type: 'STRUCT(x INTEGER, y VARCHAR)', default_value: NULL, children: MAP {"
		    "'x': {name: 'x', type: 'INTEGER', default_value: NULL, children: NULL}, "
		    "'y': {name: 'y', type: 'VARCHAR', default_value: NULL, children: NULL}}}}}}}}";
		REQUIRE(CollectStrings(conn.Execute("SELECT c::VARCHAR FROM cpp_read_nested('" + plain + "', schema = MAP " +
		                                    schema + ")")) ==
		        std::vector<std::string> {"{'names': [a, b], 'items': [{'x': 1, 'y': p}, {'x': 2, 'y': q}]}"});
	}

	// The values of a MAP, and the elements of a root LIST, in a scan where one file has field ids and one has none
	REQUIRE(CollectStrings(conn.Execute(
	            "SELECT c::VARCHAR FROM cpp_read_nested('" + map_file +
	            "', schema = MAP {'c': {name: 'c', type: 'MAP(VARCHAR, INTEGER[])', default_value: NULL, children: "
	            "MAP {'key': {name: 'key', type: 'VARCHAR', default_value: NULL, children: NULL}, "
	            "'value': {name: 'value', type: 'INTEGER[]', default_value: NULL, children: MAP {"
	            "'bag': {name: 'element', type: 'INTEGER', default_value: NULL, children: NULL}}}}}})")) ==
	        std::vector<std::string> {"{k=[1, 2]}"});
	const std::string list_schema =
	    "{'c': {name: 'c', type: 'INTEGER[]', default_value: NULL, children: MAP {"
	    "'array': {name: 'element', type: 'INTEGER', default_value: NULL, children: NULL}}}}";
	REQUIRE(CollectStrings(conn.Execute("SELECT c::VARCHAR FROM cpp_read_nested(['" + with_ids + "', '" + list_file +
	                                    "'], schema = MAP " + list_schema + ") ORDER BY ALL")) ==
	        std::vector<std::string> {"[3]", "[5, 6]"});
	// By field id, the file without field ids gets the default
	const std::string id_schema = "{7: {name: 'c', type: 'INTEGER[]', default_value: [42], children: MAP {"
	                              "8: {name: 'element', type: 'INTEGER', default_value: NULL, children: NULL}}}}";
	REQUIRE(CollectStrings(conn.Execute("SELECT c::VARCHAR FROM cpp_read_nested(['" + with_ids + "', '" + list_file +
	                                    "'], schema = MAP " + id_schema + ") ORDER BY ALL")) ==
	        std::vector<std::string> {"[42]", "[5, 6]"});

	std::filesystem::remove_all(directory);
}

namespace {

// cpp_partitioned(n): cpp_hint's rows, reported as partitions of 5 rows each
std::atomic<idx_t> partitioned_exec_calls {0};
std::atomic<idx_t> partition_stats_calls {0};

void PartitionedExec(TableFunction::ExecInput &input) {
	partitioned_exec_calls++;
	HintExec(input);
}

void ReportPartitions(TableFunction::PartitionStatsInput &input, bool is_exact) {
	partition_stats_calls++;
	auto remaining = static_cast<idx_t>(input.GetBindData<HintBind>().count);
	while (remaining > 0) {
		const auto rows = std::min<idx_t>(remaining, 5);
		input.AddPartition(rows, is_exact);
		remaining -= rows;
	}
}

void ExactPartitions(TableFunction::PartitionStatsInput &input) {
	ReportPartitions(input, true);
}

void EstimatedPartitions(TableFunction::PartitionStatsInput &input) {
	ReportPartitions(input, false);
}

void FailingPartitions(TableFunction::PartitionStatsInput &) {
	throw InvalidInputException("cannot count the partitions");
}

// Accepts every predicate, which it then ignores: only the rows it produces matter to the test
void AcceptAllFilters(TableFunction::FilterPushdownInput &input) {
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		input.Accept(i);
	}
}

void RegisterPartitioned(Connection &conn, const std::string &name, TableFunction::PartitionStatsCallback callback,
                         TableFunction::FilterPushdownCallback filter_pushdown = nullptr) {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	function.SetBindCallback(HintBindFunction)
	    .SetInitGlobalCallback(HintInitGlobal)
	    .SetExecCallback(PartitionedExec)
	    .SetPartitionStatsCallback(callback);
	if (filter_pushdown) {
		function.SetFilterPushdownCallback(filter_pushdown);
	}
	conn.Register(function);
}

void LinesPartitions(TableFunction::PartitionStatsInput &input) {
	partition_stats_calls++;
	input.AddPartition(input.GetBindData<LinesBind>().lines.size());
}

} // namespace

TEST_CASE("Stable C++API: table function partition stats answer count(*)", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterPartitioned(conn, "cpp_partitioned", ExactPartitions);
	RegisterPartitioned(conn, "cpp_partitioned_estimate", EstimatedPartitions);
	RegisterPartitioned(conn, "cpp_partitioned_fails", FailingPartitions);
	RegisterPartitioned(conn, "cpp_partitioned_filtered", ExactPartitions, AcceptAllFilters);

	auto count = [&](const std::string &sql) {
		partitioned_exec_calls = 0;
		partition_stats_calls = 0;
		return CollectBigints(conn.Execute(sql));
	};

	// Exact counts answer count(*) without a scan
	REQUIRE(count("SELECT count(*) FROM cpp_partitioned(12)") == std::vector<int64_t> {12});
	REQUIRE(partition_stats_calls > 0);
	REQUIRE(partitioned_exec_calls == 0);
	// No partitions tell the optimizer nothing
	REQUIRE(count("SELECT count(*) FROM cpp_partitioned(0)") == std::vector<int64_t> {0});
	REQUIRE(partitioned_exec_calls > 0);

	// A filter or a sample the engine applies needs the rows
	REQUIRE(count("SELECT count(*) FROM cpp_partitioned(12) WHERE i < 4") == std::vector<int64_t> {4});
	REQUIRE(partitioned_exec_calls > 0);
	REQUIRE(count("SELECT count(i) FROM cpp_partitioned(12)") == std::vector<int64_t> {12});
	REQUIRE(partitioned_exec_calls > 0);

	// Estimates do not answer a query
	REQUIRE(count("SELECT count(*) FROM cpp_partitioned_estimate(12)") == std::vector<int64_t> {12});
	REQUIRE(partitioned_exec_calls > 0);

	// Not asked once the function applies a predicate itself: the counts would not account for it
	REQUIRE(count("SELECT count(*) FROM cpp_partitioned_filtered(12) WHERE i < 4") == std::vector<int64_t> {12});
	REQUIRE(partition_stats_calls == 0);
	REQUIRE(partitioned_exec_calls > 0);
	REQUIRE(count("SELECT count(*) FROM cpp_partitioned_filtered(12)") == std::vector<int64_t> {12});
	REQUIRE(partitioned_exec_calls == 0);

	// The errors of the callback fail the query
	REQUIRE_THROWS_WITH(conn.Execute("SELECT count(*) FROM cpp_partitioned_fails(3)").Drain(),
	                    Catch::Contains("cannot count the partitions"));
	REQUIRE(count("SELECT i FROM cpp_partitioned_fails(2) ORDER BY i") == std::vector<int64_t> {0, 1});
}

TEST_CASE("Stable C++API: multi-file function uses the partition stats of a single file", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_partition_stats";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "x is a long line\ny is a long line\nz is a long line\n";
	std::ofstream(second) << "p is a long line\nq is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_partitions");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .SetPartitionStatsCallback(LinesPartitions);
	conn.Register(single);

	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_partitions")
	    .SetSingleFileFunction("cpp_lines_partitions")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	auto count = [&](const std::string &files) {
		lines_exec_calls = 0;
		partition_stats_calls = 0;
		return CollectBigints(conn.Execute("SELECT count(*) FROM cpp_read_lines_partitions(" + files + ")"));
	};

	REQUIRE(count("'" + first + "'") == std::vector<int64_t> {3});
	REQUIRE(partition_stats_calls > 0);
	REQUIRE(lines_exec_calls == 0);

	// A scan of several files reads them
	REQUIRE(count("['" + first + "', '" + second + "']") == std::vector<int64_t> {5});
	REQUIRE(lines_exec_calls > 0);

	std::filesystem::remove_all(directory);
}

namespace {

// cpp_kv_file(file): a file of comma-separated BIGINT columns, named by its first line. Its bind keeps the bounds of
// the columns in kv_cache, which its partition stats callback describes the files of a scan from without reading them
struct KvSummary {
	std::vector<std::string> names;
	idx_t rows = 0;
	std::vector<int64_t> min;
	std::vector<int64_t> max;
};
struct KvBind {
	std::vector<std::string> names;
	std::vector<std::vector<int64_t>> rows;
};
using KvPartition = std::shared_ptr<const KvSummary>;

std::mutex kv_cache_lock;
std::map<std::string, KvPartition> kv_cache;
std::atomic<idx_t> kv_exec_calls {0};

std::vector<std::string> SplitKv(const std::string &line) {
	std::vector<std::string> result;
	std::stringstream stream(line);
	std::string part;
	while (std::getline(stream, part, ',')) {
		result.push_back(part);
	}
	return result;
}

void KvBindFunction(TableFunction::BindInput &input) {
	auto path = GetFilePath(input.GetConstantArgument(0));
	std::ifstream file(path);
	std::string line;
	KvBind bind;
	std::getline(file, line);
	bind.names = SplitKv(line);
	auto summary = std::make_shared<KvSummary>();
	summary->names = bind.names;
	summary->min.assign(bind.names.size(), std::numeric_limits<int64_t>::max());
	summary->max.assign(bind.names.size(), std::numeric_limits<int64_t>::min());
	while (std::getline(file, line)) {
		std::vector<int64_t> row;
		for (auto &part : SplitKv(line)) {
			int64_t value = std::stoll(part);
			summary->min[row.size()] = std::min(summary->min[row.size()], value);
			summary->max[row.size()] = std::max(summary->max[row.size()], value);
			row.push_back(value);
		}
		bind.rows.push_back(std::move(row));
	}
	summary->rows = bind.rows.size();
	for (auto &name : bind.names) {
		input.AddResultColumn(name, input.GetContext().GetFactory().ParseType("BIGINT"));
	}
	{
		std::lock_guard<std::mutex> guard(kv_cache_lock);
		kv_cache[path] = std::move(summary);
	}
	input.SetBindData<KvBind>(std::move(bind));
}

void KvExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<KvBind>();
	auto &global = input.GetGlobalState<LinesGlobal>();
	kv_exec_calls++;
	auto chunk = input.GetOutputChunk();
	const auto start = global.position.fetch_add(chunk.GetCapacity());
	if (start >= bind.rows.size()) {
		return;
	}
	const auto count = std::min<idx_t>(bind.rows.size() - start, chunk.GetCapacity());
	for (idx_t v = 0; v < input.GetColumnCount(); v++) {
		auto vector = chunk.GetVector(v);
		vector.SetSize(count);
		const auto column = input.GetColumnIndex(v);
		if (TableFunction::IsVirtualColumn(column)) {
			continue;
		}
		auto *data = vector.GetDataMutable<int64_t>();
		for (idx_t row = 0; row < count; row++) {
			data[row] = bind.rows[start + row][column];
		}
	}
}

// Describes a file from kv_cache: a file that is not in it is not described
void KvPartitionStats(TableFunction::PartitionStatsInput &input) {
	auto path = GetFilePath(input.GetFile());
	KvPartition summary;
	{
		std::lock_guard<std::mutex> guard(kv_cache_lock);
		auto entry = kv_cache.find(path);
		if (entry == kv_cache.end()) {
			return;
		}
		summary = entry->second;
	}
	input.AddPartition(summary->rows);
	input.SetPartitionData<KvPartition>(std::move(summary));
}

// The bounds of a column of a partition, when the file has the column of the bind data at that position
void KvStats(TableFunction::StatsInput &input) {
	auto partition = input.GetPartitionData<KvPartition>();
	if (!partition) {
		return;
	}
	auto &summary = **partition;
	auto column = input.GetColumnIndex();
	auto &names = input.GetBindData<KvBind>().names;
	if (column >= summary.names.size() || column >= names.size() || summary.names[column] != names[column] ||
	    summary.rows == 0) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, summary.min[column]));
	fields.emplace_back("max", Value::Create(factory, summary.max[column]));
	fields.emplace_back("has_null", Value::Create(factory, false));
	input.GetResultStats().SetValue(Value::CreateStruct(factory, fields));
	input.SetMinMaxExact(true);
}

} // namespace

TEST_CASE("Stable C++API: multi-file function aggregates the partition stats of its files", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_file_partition_stats";
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory / "x=7");
	std::filesystem::create_directories(directory / "x=8");
	const auto a = (directory / "a.kv").string();
	const auto b = (directory / "b.kv").string();
	const auto swapped = (directory / "swapped.kv").string();
	const auto hive = (directory / "x=7" / "h.kv").string();
	const auto hive2 = (directory / "x=8" / "g.kv").string();
	std::ofstream(a) << "x,y\n1,100\n2,200\n3,300\n";
	std::ofstream(b) << "x,y\n10,1000\n20,2000\n";
	std::ofstream(swapped) << "y,x\n5,50\n";
	std::ofstream(hive) << "x,y\n1,1\n";
	std::ofstream(hive2) << "x,y\n2,2\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_kv_file");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(KvBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(KvExec)
	    .SetProjectionPushdown(true)
	    .SetPartitionStatsCallback(KvPartitionStats)
	    .SetStatsCallback(KvStats);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_kv").SetSingleFileFunction("cpp_kv_file").SetReaderType("KV").SetFileExtension("kv");
	conn.Register(multi);

	auto run = [&](const std::string &select, const std::string &files, const std::string &options = "") {
		kv_exec_calls = 0;
		auto result = conn.Execute("SELECT " + select + " FROM cpp_read_kv(" + files + options + ")");
		// the BIGINT cells of the result, row by row
		std::vector<int64_t> values;
		while (auto chunk = result.FetchChunk()) {
			for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
				for (idx_t column = 0; column < chunk.GetVectorCount(); column++) {
					auto view = chunk.GetVector(column).GetView();
					REQUIRE(view.IsValid(row));
					values.push_back(view.Data<int64_t>()[view.SelAt(row)]);
				}
			}
		}
		return values;
	};
	const auto both = "['" + a + "', '" + b + "']";

	// a single file is described from its bind data, without a scan
	REQUIRE(run("min(x), max(y), count(*)", "'" + a + "'") == std::vector<int64_t> {1, 300, 3});
	REQUIRE(kv_exec_calls == 0);

	// several files the function holds the bounds of: the files are not read
	REQUIRE(run("count(*)", both) == std::vector<int64_t> {5});
	REQUIRE(run("min(x), max(x), min(y), max(y), count(*)", both) == std::vector<int64_t> {1, 20, 100, 2000, 5});
	REQUIRE(kv_exec_calls == 0);

	// a file the function cannot describe without reading it leaves the scan undescribed
	{
		std::lock_guard<std::mutex> guard(kv_cache_lock);
		kv_cache.erase(b);
	}
	auto bind_count = run("count(*)", both);
	REQUIRE(bind_count == std::vector<int64_t> {5});
	// the binds of that scan described b again
	REQUIRE(kv_exec_calls > 0);

	// a file whose columns are at other positions: its bounds do not describe the columns of the scan
	run("count(*)", "['" + a + "', '" + swapped + "']");
	REQUIRE(run("min(x), max(x), count(*)", "['" + a + "', '" + swapped + "']") == std::vector<int64_t> {1, 50, 4});
	REQUIRE(kv_exec_calls > 0);

	// union_by_name: the row counts answer count(*), the columns are read
	REQUIRE(run("count(*)", "['" + a + "', '" + swapped + "']", ", union_by_name=true") == std::vector<int64_t> {4});
	REQUIRE(kv_exec_calls == 0);
	REQUIRE(run("min(x), max(x)", "['" + a + "', '" + swapped + "']", ", union_by_name=true") ==
	        std::vector<int64_t> {1, 50});
	REQUIRE(kv_exec_calls > 0);

	// a hive partition overrides the column of the file: its bounds are not those of the column
	const auto hive_files = "['" + hive + "', '" + hive2 + "']";
	REQUIRE(run("count(*)", hive_files, ", hive_partitioning=true") == std::vector<int64_t> {2});
	REQUIRE(run("min(x), max(x)", hive_files, ", hive_partitioning=true") == std::vector<int64_t> {7, 8});

	std::filesystem::remove_all(directory);
}

namespace {

std::atomic<idx_t> row_number_stats_calls {0};

// The bounds of the line numbers of the file; the lines themselves are left unknown
void LinesRowNumberStats(TableFunction::StatsInput &input) {
	auto column = input.GetColumnIndex();
	if (!TableFunction::IsVirtualColumn(column)) {
		return;
	}
	if (TableFunction::GetVirtualColumn(column) != TableFunction::VirtualColumn::FILE_ROW_NUMBER) {
		throw InvalidInputException("asked about another virtual column");
	}
	row_number_stats_calls++;
	auto &bind = input.GetBindData<LinesBind>();
	auto &factory = input.GetContext().GetFactory();
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("min", Value::Create(factory, int64_t {0}));
	fields.emplace_back("max", Value::Create(factory, static_cast<int64_t>(bind.lines.size()) - 1));
	fields.emplace_back("has_null", Value::Create(factory, false));
	input.GetResultStats().SetValue(Value::CreateStruct(factory, fields));
}

} // namespace

TEST_CASE("Stable C++API: the stats callback describes the file_row_number virtual column", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_row_number_stats";
	std::filesystem::create_directories(directory);
	const auto file = (directory / "a.lines").string();
	std::ofstream(file) << "a\nb\nc\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_row_number_stats");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true)
	    .SetStatsCallback(LinesRowNumberStats)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_row_number_stats")
	    .SetSingleFileFunction("cpp_lines_row_number_stats")
	    .SetReaderType("Lines")
	    .SetFileExtension("lines");
	conn.Register(multi);

	auto count = [&](const std::string &predicate) {
		row_number_stats_calls = 0;
		lines_exec_calls = 0;
		return CollectBigints(conn.Execute("SELECT count(*) FROM cpp_read_lines_row_number_stats('" + file +
		                                   "', file_row_number = true) WHERE file_row_number " + predicate));
	};
	// the bounds rule the predicates out: the file is not scanned
	REQUIRE(count("> 2") == std::vector<int64_t> {0});
	REQUIRE(row_number_stats_calls > 0);
	REQUIRE(lines_exec_calls == 0);
	REQUIRE(count("IS NULL") == std::vector<int64_t> {0});
	REQUIRE(lines_exec_calls == 0);
	REQUIRE(count("< 0") == std::vector<int64_t> {0});
	REQUIRE(lines_exec_calls == 0);
	// and leave the others to the scan
	REQUIRE(count("> 0") == std::vector<int64_t> {2});
	REQUIRE(lines_exec_calls > 0);

	std::filesystem::remove_all(directory);
}

namespace {

// cpp_cap_file(file): CAP_ROWS rows 0..CAP_ROWS-1 per file. Every thread that scans a file gets a local state of its
// own, and the most local states one file had is recorded.
constexpr int64_t CAP_ROWS = 5000;

struct CapGlobal {
	explicit CapGlobal(bool wait_for_company_p) : wait_for_company(wait_for_company_p) {
	}
	std::atomic<int64_t> position {0};
	std::atomic<idx_t> local_states {0};
	//! Whether a thread waits a while for a second one to join the file, so that a cap above 1 is reached
	const bool wait_for_company;
};

std::atomic<idx_t> cap_max_local_states {0};

void CapBind(TableFunction::BindInput &input) {
	input.AddResultColumn("v", input.GetContext().GetFactory().ParseType("BIGINT"));
}

void CapInitGlobalDefault(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<CapGlobal>(false);
}

void CapInitGlobalFour(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<CapGlobal>(true);
	input.SetMaxThreads(4);
}

void CapInitLocal(TableFunction::InitLocalInput &input) {
	auto count = input.GetGlobalState<CapGlobal>().local_states.fetch_add(1) + 1;
	auto seen = cap_max_local_states.load();
	while (count > seen && !cap_max_local_states.compare_exchange_weak(seen, count)) {
	}
}

void CapExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<CapGlobal>();
	if (global.wait_for_company) {
		// bounded: a scan that only ever gets one thread still finishes
		for (idx_t i = 0; i < 2000 && global.local_states.load() < 2; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	auto chunk = input.GetOutputChunk();
	const auto capacity = static_cast<int64_t>(chunk.GetCapacity());
	auto start = global.position.fetch_add(capacity);
	const int64_t produced = start < CAP_ROWS ? std::min(capacity, CAP_ROWS - start) : 0;
	auto vec = chunk.GetVector(0);
	auto out = vec.GetDataMutable<int64_t>();
	for (int64_t i = 0; i < produced; i++) {
		out[i] = start + i;
	}
	vec.SetSize(static_cast<idx_t>(produced));
}

void RegisterCap(Connection &conn, const std::string &name, TableFunction::InitGlobalCallback init_global) {
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName(name + "_file");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(CapBind)
	    .SetInitGlobalCallback(init_global)
	    .SetInitLocalCallback(CapInitLocal)
	    .SetExecCallback(CapExec)
	    .SetProjectionPushdown(true);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName(name).SetSingleFileFunction(name + "_file").SetReaderType("Cap").SetFileExtension("cap");
	conn.Register(multi);
}

} // namespace

TEST_CASE("Stable C++API: a multi-file scan lets at most max_threads threads into a file", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 8").Drain();
	RegisterCap(conn, "cpp_cap_default", CapInitGlobalDefault);
	RegisterCap(conn, "cpp_cap_four", CapInitGlobalFour);

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_max_threads";
	std::filesystem::create_directories(directory);
	constexpr int64_t FILES = 8;
	for (int64_t i = 0; i < FILES; i++) {
		std::ofstream((directory / (std::to_string(i) + ".cap")).string()) << "x";
	}
	const auto glob = (directory / "*.cap").string();
	const auto single = (directory / "0.cap").string();
	const int64_t file_sum = CAP_ROWS * (CAP_ROWS - 1) / 2;

	for (idx_t round = 0; round < 10; round++) {
		// with the default of one thread, each file is scanned once, by one thread, and every file is scanned
		cap_max_local_states = 0;
		REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_cap_default('" + glob + "')")) ==
		        std::vector<int64_t> {FILES * CAP_ROWS});
		REQUIRE(CollectBigints(conn.Execute("SELECT sum(v)::BIGINT FROM cpp_cap_default('" + glob + "')")) ==
		        std::vector<int64_t> {FILES * file_sum});
		REQUIRE(CollectBigints(conn.Execute("SELECT sum(v)::BIGINT FROM cpp_cap_default('" + single + "')")) ==
		        std::vector<int64_t> {file_sum});
		REQUIRE(cap_max_local_states == 1);
	}

	// with four threads allowed, a file gets more than one of them, but never more than four
	cap_max_local_states = 0;
	REQUIRE(CollectBigints(conn.Execute("SELECT sum(v)::BIGINT FROM cpp_cap_four('" + single + "')")) ==
	        std::vector<int64_t> {file_sum});
	REQUIRE(cap_max_local_states >= 2);
	REQUIRE(cap_max_local_states <= 4);
	cap_max_local_states = 0;
	REQUIRE(CollectBigints(conn.Execute("SELECT sum(v)::BIGINT FROM cpp_cap_four('" + glob + "')")) ==
	        std::vector<int64_t> {FILES * file_sum});
	REQUIRE(cap_max_local_states <= 4);

	std::filesystem::remove_all(directory);
}

namespace {

void RegisterHintFunction(Connection &conn, const std::string &name, bool expression_filters,
                          bool projection_pushdown = true) {
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	function.SetBindCallback(HintBindFunction)
	    .SetInitGlobalCallback(HintInitGlobal)
	    .SetExecCallback(HintExec)
	    .SetProjectionPushdown(projection_pushdown)
	    .SetFilterPushdownCallback(HintPushdown)
	    .SetExpressionFilterPushdown(expression_filters);
	conn.Register(function);
}

//! Whether the plan has a filter operator: a box titled FILTER (or Filter), not the "Filters:" of a scan
bool PlanHasFilterOperator(Connection &conn, const std::string &sql) {
	for (auto plan : CollectExplainValues(conn.Execute("EXPLAIN " + sql))) {
		for (auto &c : plan) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		if (plan.find("\xe2\x94\x80 filter \xe2\x94\x80") != std::string::npos) {
			return true;
		}
	}
	return false;
}

} // namespace

TEST_CASE("Stable C++API: expression filters reach the scan of a function that asks for them", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterHintFunction(conn, "cpp_expr_scan", true);
	RegisterHintFunction(conn, "cpp_plain_scan", false);
	// Without projection pushdown the function does not read the filters, so the setting has no effect
	RegisterHintFunction(conn, "cpp_expr_unread", true, false);
	// The same rows in a table, whose scan also takes expression filters
	conn.Execute("CREATE TABLE cpp_expr_native AS SELECT range AS i, 2 * range AS j FROM range(20)").Drain();

	for (std::string predicate :
	     {"i = 1 OR i > 7", "i IS NOT DISTINCT FROM 3", "i % 3 = 1", "coalesce(nullif(i, 3), -1) = -1",
	      "list_contains([2, 4, 40], i)", "CAST(i AS VARCHAR) = '5'", "(i = 2 OR i = 9) AND j > 3"}) {
		INFO(predicate);
		const auto plain = CollectSortedBigints(conn.Execute("SELECT i FROM cpp_plain_scan(20) WHERE " + predicate));
		seen_filters.clear();
		const auto pushed = CollectSortedBigints(conn.Execute("SELECT i FROM cpp_expr_scan(20) WHERE " + predicate));
		// The function produces every row, so the result is the engine applying the pushed filter
		REQUIRE(pushed == plain);
		// The scan was offered the predicate on i as it started
		REQUIRE_FALSE(seen_filters.empty());
		bool on_i = false;
		for (auto &filter : seen_filters) {
			on_i |= filter.first == 0;
		}
		REQUIRE(on_i);
		// The plan is that of a table: the engine keeps an OR above the optional filter it pushes
		REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_expr_native WHERE " + predicate)) == plain);
		const bool table_keeps_filter = PlanHasFilterOperator(conn, "SELECT i FROM cpp_expr_native WHERE " + predicate);
		REQUIRE(table_keeps_filter ==
		        (predicate.find(" OR ") != std::string::npos || predicate.find("list_contains") != std::string::npos));
		REQUIRE(PlanHasFilterOperator(conn, "SELECT i FROM cpp_expr_scan(20) WHERE " + predicate) ==
		        table_keeps_filter);
		REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_expr_unread(20) WHERE " + predicate)) == plain);
		REQUIRE(PlanHasFilterOperator(conn, "SELECT i FROM cpp_expr_unread(20) WHERE " + predicate));
	}

	// A predicate on two columns is not offered: it stays above the scan
	seen_filters.clear();
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_expr_scan(20) WHERE i + 3 < j AND j < 12")) ==
	        std::vector<int64_t> {4, 5});
	REQUIRE(PlanHasFilterOperator(conn, "SELECT i FROM cpp_expr_scan(20) WHERE i + 3 < j"));
	for (auto &filter : seen_filters) {
		REQUIRE(filter.second.find("+") == std::string::npos);
	}

	// A join filter on the column still yields the rows of the join
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT i FROM cpp_expr_scan(20) JOIN (VALUES (3), (17), (30)) v(x) "
	                                          "ON i % 20 = x")) == std::vector<int64_t> {3, 17});
}

TEST_CASE("Stable C++API: a multi-file scan takes over expression filters", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_expression_filters";
	std::filesystem::create_directories(directory);
	const auto file = (directory / "a.lines").string();
	std::ofstream(file) << "x is a long line\ny is a long line\nz is a long line\n";

	for (bool expression_filters : {true, false}) {
		const std::string suffix = expression_filters ? "_expr" : "_plain";
		auto single = TableFunction::Create(factory);
		single.SetName("cpp_lines" + suffix);
		single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
		single.SetBindCallback(LinesBindFunction)
		    .SetInitGlobalCallback(LinesInitGlobal)
		    .SetExecCallback(LinesExec)
		    .SetProjectionPushdown(true)
		    .SetFilterPushdownCallback(HintPushdown)
		    .SetExpressionFilterPushdown(expression_filters)
		    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER);
		conn.Register(single);
		auto multi = MultiFileFunction::Create(factory);
		multi.SetName("cpp_read_lines" + suffix)
		    .SetSingleFileFunction("cpp_lines" + suffix)
		    .SetReaderType("Lines")
		    .SetFileExtension("lines");
		conn.Register(multi);
	}

	const std::string predicate = " WHERE line = 'x is a long line' OR line LIKE 'z%'";
	const auto plain = CollectStrings(
	    conn.Execute("SELECT line FROM cpp_read_lines_plain('" + file + "')" + predicate + " ORDER BY line"));
	REQUIRE(plain == std::vector<std::string> {"x is a long line", "z is a long line"});
	seen_filters.clear();
	REQUIRE(CollectStrings(conn.Execute("SELECT line FROM cpp_read_lines_expr('" + file + "')" + predicate +
	                                    " ORDER BY line")) == plain);
	REQUIRE_FALSE(seen_filters.empty());
	REQUIRE_FALSE(PlanHasFilterOperator(conn, "SELECT line FROM cpp_read_lines_expr('" + file + "')" + predicate));
	REQUIRE(PlanHasFilterOperator(conn, "SELECT line FROM cpp_read_lines_plain('" + file + "')" + predicate));
	// The same for the virtual column, and with a filter on a column the query does not read
	REQUIRE(CollectStrings(
	            conn.Execute("SELECT line FROM cpp_read_lines_expr('" + file + "') WHERE file_row_number % 2 = 1")) ==
	        std::vector<std::string> {"y is a long line"});
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_read_lines_expr('" + file +
	                                    "') WHERE line IS NOT DISTINCT FROM 'y is a long line'")) ==
	        std::vector<int64_t> {1});

	std::filesystem::remove_all(directory);
}

TEST_CASE("Stable C++API: a multi-file function takes the options of the multi-file reader", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_file_options";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first) << "x is a long line\ny is a long line\n";
	std::ofstream(second) << "z is a long line\n";

	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_options");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LinesExec)
	    .SetProjectionPushdown(true);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_options").SetSingleFileFunction("cpp_lines_options").SetReaderType("Lines");
	conn.Register(multi);

	const std::string files = "cpp_read_lines_options(['" + first + "', '" + second + "']";
	REQUIRE(CollectStrings(
	            conn.Execute("SELECT line FROM " + files +
	                         ", bound_schema = {'line': 'VARCHAR'}, hive_partitioning = false) ORDER BY line")) ==
	        std::vector<std::string> {"x is a long line", "y is a long line", "z is a long line"});
	REQUIRE_THROWS_WITH(conn.Execute("SELECT line FROM " + files +
	                                 ", bound_schema = 42, "
	                                 "hive_partitioning = false)")
	                        .Drain(),
	                    Catch::Contains("'bound_schema' expects a non-NULL STRUCT"));
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM " + files + ", maximum_files_for_stats = 2)")) ==
	        std::vector<int64_t> {3});

	std::filesystem::remove_all(directory);
}

// ---------------------------------------------------------------------------
// cpp_lines_len(file): the lines of a file as cpp_lines, whose projection expression callback produces the byte
// length of a line in place of the line for any function of it producing a BIGINT
// ---------------------------------------------------------------------------

namespace {

struct LenLinesBind {
	std::vector<std::string> lines;
	bool lengths = false;
};

enum class LenLinesMode { ACCEPT, ACCEPT_ONCE, DECLINE };

LenLinesMode len_lines_mode = LenLinesMode::ACCEPT;
std::atomic<idx_t> len_lines_calls {0};
std::string len_lines_name;
LogicalTypeId len_lines_argument = LogicalTypeId::INVALID;

void LenLinesBindFunction(TableFunction::BindInput &input) {
	input.AddResultColumn("line", input.GetContext().GetFactory().ParseType("VARCHAR"));
	LenLinesBind bind;
	std::ifstream file(GetFilePath(input.GetConstantArgument(0)));
	std::string line;
	while (std::getline(file, line)) {
		bind.lines.push_back(line);
	}
	input.SetBindData<LenLinesBind>(std::move(bind));
}

void LenLinesProjection(TableFunction::ProjectionExpressionInput &input) {
	const auto call = len_lines_calls++;
	len_lines_name = input.GetFunctionName();
	len_lines_argument = input.GetArgumentType().GetTypeId();
	if (input.GetColumnIndex() != 0 || input.GetResultType().GetTypeId() != LogicalTypeId::BIGINT) {
		return;
	}
	if (len_lines_mode == LenLinesMode::DECLINE || (len_lines_mode == LenLinesMode::ACCEPT_ONCE && call > 0)) {
		return;
	}
	input.GetBindData<LenLinesBind>().lengths = true;
	input.Accept();
}

void LenLinesExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<LenLinesBind>();
	auto &global = input.GetGlobalState<LinesGlobal>();
	auto chunk = input.GetOutputChunk();
	const auto start = global.position.fetch_add(chunk.GetCapacity());
	if (start >= bind.lines.size()) {
		return;
	}
	const auto count = std::min<idx_t>(bind.lines.size() - start, chunk.GetCapacity());
	for (idx_t v = 0; v < input.GetColumnCount(); v++) {
		auto vector = chunk.GetVector(v);
		vector.SetSize(count);
		if (input.GetColumnIndex(v) != 0) {
			throw InvalidInputException("unexpected column");
		}
		for (idx_t row = 0; row < count; row++) {
			if (bind.lengths) {
				vector.GetDataMutable<int64_t>()[row] = static_cast<int64_t>(bind.lines[start + row].size());
			} else {
				vector.AssignString(row, bind.lines[start + row]);
			}
		}
	}
}

void RegisterLenLines(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto single = TableFunction::Create(factory);
	single.SetName("cpp_lines_len");
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(LenLinesBindFunction)
	    .SetInitGlobalCallback(LinesInitGlobal)
	    .SetExecCallback(LenLinesExec)
	    .SetProjectionPushdown(true)
	    .SetProjectionExpressionCallback(LenLinesProjection);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_lines_len").SetSingleFileFunction("cpp_lines_len").SetReaderType("Lines");
	conn.Register(multi);
}

void ResetLenLines(LenLinesMode mode) {
	len_lines_mode = mode;
	len_lines_calls = 0;
	len_lines_name.clear();
	len_lines_argument = LogicalTypeId::INVALID;
}

} // namespace

TEST_CASE("Stable C++API: projection expression callback produces a function of a column", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterLenLines(conn);

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_projection_expression";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.lines").string();
	const auto second = (directory / "b.lines").string();
	std::ofstream(first, std::ios::binary) << "x\nyy\nzzz\n";
	std::ofstream(second, std::ios::binary) << "pppp\n";
	const std::vector<int64_t> lengths {1, 2, 3};

	// of the function itself
	ResetLenLines(LenLinesMode::ACCEPT);
	REQUIRE(CollectBigints(conn.Execute("SELECT strlen(line) FROM cpp_lines_len('" + first + "')")) == lengths);
	REQUIRE(len_lines_calls.load() == 1);
	REQUIRE(len_lines_name == "strlen");
	REQUIRE(len_lines_argument == LogicalTypeId::VARCHAR);

	// of a multi-file scan of a single file
	ResetLenLines(LenLinesMode::ACCEPT);
	REQUIRE(CollectBigints(conn.Execute("SELECT strlen(line) FROM cpp_read_lines_len('" + first + "')")) == lengths);
	REQUIRE(len_lines_calls.load() == 1);

	// the same as the engine computes it
	conn.Execute("SET disabled_optimizers = 'scalar_fn_pushdown'").Drain();
	ResetLenLines(LenLinesMode::ACCEPT);
	REQUIRE(CollectBigints(conn.Execute("SELECT strlen(line) FROM cpp_read_lines_len('" + first + "')")) == lengths);
	REQUIRE(len_lines_calls.load() == 0);
	conn.Execute("RESET disabled_optimizers").Drain();

	// declined
	ResetLenLines(LenLinesMode::DECLINE);
	REQUIRE(CollectBigints(conn.Execute("SELECT strlen(line) FROM cpp_read_lines_len('" + first + "')")) == lengths);
	REQUIRE(len_lines_calls.load() == 1);

	// A scan of several files is not offered the expression
	ResetLenLines(LenLinesMode::ACCEPT);
	REQUIRE(CollectSortedBigints(conn.Execute("SELECT strlen(line) FROM cpp_read_lines_len(['" + first + "', '" +
	                                          second + "'])")) == std::vector<int64_t> {1, 2, 3, 4});
	REQUIRE(len_lines_calls.load() == 0);

	// A prepared scan is asked again every time it runs
	const std::string sql = "SELECT strlen(line) FROM cpp_read_lines_len('" + first + "')";
	{
		ResetLenLines(LenLinesMode::ACCEPT);
		auto statements = conn.ParseSQL(sql);
		auto prepared = conn.Prepare(statements.Next());
		REQUIRE(CollectBigints(prepared.Execute()) == lengths);
		REQUIRE(CollectBigints(prepared.Execute()) == lengths);
		REQUIRE(len_lines_calls.load() >= 2);
	}
	// and one that declines then reads the column as is
	{
		ResetLenLines(LenLinesMode::ACCEPT_ONCE);
		auto statements = conn.ParseSQL(sql);
		auto prepared = conn.Prepare(statements.Next());
		REQUIRE(CollectBigints(prepared.Execute()) == lengths);
		REQUIRE(CollectBigints(prepared.Execute()) == lengths);
		REQUIRE(len_lines_calls.load() == 2);
	}

	std::filesystem::remove_all(directory);
}

// ---------------------------------------------------------------------------
// cpp_list_lines(file): every line of a file as a list l of the comma-separated numbers on it, a BIGINT[], or an
// INTEGER[] when the file starts with a line "int"
// ---------------------------------------------------------------------------

namespace {

struct ListLinesBind {
	bool integers = false;
	std::vector<std::vector<int64_t>> lists;
};

void ListLinesBindFunction(TableFunction::BindInput &input) {
	ListLinesBind bind;
	std::ifstream file(GetFilePath(input.GetConstantArgument(0)));
	std::string line;
	bool first = true;
	while (std::getline(file, line)) {
		if (first && line == "int") {
			bind.integers = true;
			first = false;
			continue;
		}
		first = false;
		std::vector<int64_t> list;
		std::istringstream items(line);
		std::string item;
		while (std::getline(items, item, ',')) {
			list.push_back(std::stoll(item));
		}
		bind.lists.push_back(std::move(list));
	}
	input.AddResultColumn("l", input.GetContext().GetFactory().ParseType(bind.integers ? "INTEGER[]" : "BIGINT[]"));
	input.SetBindData<ListLinesBind>(std::move(bind));
}

void ListLinesExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<ListLinesBind>();
	auto &global = input.GetGlobalState<LinesGlobal>();
	auto &factory = input.GetContext().GetFactory();
	auto chunk = input.GetOutputChunk();
	const auto start = global.position.fetch_add(chunk.GetCapacity());
	if (start >= bind.lists.size()) {
		return;
	}
	const auto count = std::min<idx_t>(bind.lists.size() - start, chunk.GetCapacity());
	for (idx_t v = 0; v < input.GetColumnCount(); v++) {
		auto vector = chunk.GetVector(v);
		vector.SetSize(count);
		for (idx_t row = 0; row < count; row++) {
			std::vector<Value> items;
			for (auto item : bind.lists[start + row]) {
				items.push_back(bind.integers ? Value::Create(factory, static_cast<int32_t>(item))
				                              : Value::Create(factory, item));
			}
			vector.SetValue(
			    row, items.empty() ? Value::CreateList(factory, factory.ParseType(bind.integers ? "INTEGER" : "BIGINT"))
			                       : Value::CreateList(factory, items));
		}
	}
}

} // namespace

TEST_CASE("Stable C++API: a multi-file scan offers the expression filters on a LIST column", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_list_filters";
	std::filesystem::create_directories(directory);
	const auto bigints = (directory / "a.lists").string();
	const auto integers = (directory / "b.lists").string();
	std::ofstream(bigints, std::ios::binary) << "1,2\n3\n4,5,6\n";
	std::ofstream(integers, std::ios::binary) << "int\n3,7\n8\n";

	for (bool expression_filters : {true, false}) {
		const std::string suffix = expression_filters ? "_expr" : "_plain";
		auto single = TableFunction::Create(factory);
		single.SetName("cpp_list_lines" + suffix);
		single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
		single.SetBindCallback(ListLinesBindFunction)
		    .SetInitGlobalCallback(LinesInitGlobal)
		    .SetExecCallback(ListLinesExec)
		    .SetProjectionPushdown(true)
		    .SetFilterPushdownCallback(HintPushdown)
		    .SetExpressionFilterPushdown(expression_filters);
		conn.Register(single);
		auto multi = MultiFileFunction::Create(factory);
		multi.SetName("cpp_read_lists" + suffix)
		    .SetSingleFileFunction("cpp_list_lines" + suffix)
		    .SetReaderType("Lists");
		conn.Register(multi);
	}
	auto count = [&](const std::string &function, const std::string &files, const std::string &predicate) {
		return CollectBigints(conn.Execute("SELECT count(*) FROM " + function + "(" + files + ") WHERE " + predicate));
	};

	// The file maps onto the scan as it is: the scan of the file is offered the filter
	for (std::string predicate : {"list_contains(l, 3)", "l[1] = 4", "len(l) > 1"}) {
		INFO(predicate);
		const auto files = "'" + bigints + "'";
		const auto plain = count("cpp_read_lists_plain", files, predicate);
		seen_filters.clear();
		REQUIRE(count("cpp_read_lists_expr", files, predicate) == plain);
		REQUIRE(seen_filters.size() == 1);
		REQUIRE(seen_filters[0].first == 0);
	}
	REQUIRE(count("cpp_read_lists_expr", "'" + bigints + "'", "list_contains(l, 3)") == std::vector<int64_t> {1});

	// A file whose list elements have another type is read with a cast, so the filter applies to the cast values
	for (std::string options : {"", ", union_by_name = true"}) {
		INFO(options);
		const auto files = "['" + bigints + "', '" + integers + "']" + options;
		for (std::string predicate : {"list_contains(l, 3)", "l[1] = 8", "list_contains(l, 7) OR len(l) = 3"}) {
			INFO(predicate);
			REQUIRE(count("cpp_read_lists_expr", files, predicate) == count("cpp_read_lists_plain", files, predicate));
		}
		REQUIRE(count("cpp_read_lists_expr", files, "list_contains(l, 3)") == std::vector<int64_t> {2});
	}

	std::filesystem::remove_all(directory);
}

// ---------------------------------------------------------------------------
// Read-ahead: every file "<n>.sched" holds SCHED_BATCHES claimed batches of SCHED_ROWS rows, v = batch * SCHED_ROWS +
// row. The schedule I/O callback adds a task that "loads" the batch, and the exec callback records whether it ran
// before the batch was scanned.
// ---------------------------------------------------------------------------

namespace {

constexpr int64_t SCHED_BATCHES = 4;
constexpr int64_t SCHED_ROWS = 1000;
constexpr int64_t SCHED_FILES = 6;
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
	single.GetSignature().AddParameter("file", factory.CreateType(LogicalTypeId::ANY));
	single.SetBindCallback(SchedBind)
	    .SetInitGlobalCallback(SchedInitGlobal)
	    .SetInitLocalCallback(SchedInitLocal)
	    .SetClaimBatchCallback(SchedClaim)
	    .SetScheduleIOCallback(SchedScheduleIO)
	    .SetExecCallback(SchedExec)
	    .SetProjectionPushdown(true);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_sched").SetSingleFileFunction("cpp_sched_single").SetFileExtension("sched");
	conn.Register(multi);
}

int64_t SchedScalar(Connection &conn, const std::string &sql) {
	auto rows = CollectBigints(conn.Execute(sql));
	REQUIRE(rows.size() == 1);
	return rows[0];
}

} // namespace

TEST_CASE("Stable C++API: a schedule I/O callback loads a batch before it is scanned", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 4").Drain();
	RegisterSched(conn);
	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_schedule_io";
	std::filesystem::create_directories(directory);
	for (int64_t i = 0; i < SCHED_FILES; i++) {
		// the exec callback produces the rows: the files only need to exist
		std::ofstream((directory / (std::to_string(i) + ".sched")).string(), std::ios::binary) << "x";
	}
	const auto glob = (directory / "*.sched").string();
	const auto sql = "SELECT sum(v)::BIGINT FROM cpp_sched('" + glob + "')";
	const int64_t file_rows = SCHED_BATCHES * SCHED_ROWS;
	const int64_t expected = SCHED_FILES * (file_rows * (file_rows - 1) / 2);

	for (auto depth : {"-1", "0"}) {
		INFO("read_ahead_depth " << depth);
		conn.Execute(std::string("SET read_ahead_depth = ") + depth).Drain();
		sched_schedule_calls = 0;
		sched_tasks_run = 0;
		sched_execs_before_load = 0;
		REQUIRE(SchedScalar(conn, sql) == expected);
		REQUIRE(sched_execs_before_load == 0);
		REQUIRE(sched_tasks_run == sched_schedule_calls);
		REQUIRE(sched_schedule_calls <= SCHED_FILES * SCHED_BATCHES);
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
	REQUIRE(SchedScalar(conn, "SELECT count(*) FROM (SELECT v FROM cpp_sched('" + glob + "') LIMIT 1)") == 1);
	REQUIRE(sched_locals_alive == 0);
	REQUIRE(sched_execs_before_load == 0);

	// a schedule I/O callback needs a claim batch callback
	auto &factory = conn.GetFactory();
	auto unclaimed = TableFunction::Create(factory);
	unclaimed.SetName("cpp_sched_unclaimed");
	unclaimed.SetBindCallback(SchedBind).SetExecCallback(SchedExec).SetScheduleIOCallback(SchedScheduleIO);
	REQUIRE_THROWS_WITH(conn.Register(unclaimed), Catch::Contains("must also have a claim batch callback"));

	std::filesystem::remove_all(directory);
}

namespace {

//! What the init global callback of cpp_accept saw: the predicates it took over, and those the engine kept
std::atomic<idx_t> accept_taken {0};
std::atomic<idx_t> accept_kept {0};
std::atomic<idx_t> accept_mismatches {0};
std::atomic<idx_t> accept_dynamic {0};
std::atomic<idx_t> accept_optional {0};
std::atomic<idx_t> accept_pending {0};

void ResetAccept() {
	accept_taken = 0;
	accept_kept = 0;
	accept_dynamic = 0;
	accept_optional = 0;
	accept_pending = 0;
}

// A join publishes the filters it builds from its build side only to a scan with a cardinality estimate
void AcceptBindFunction(TableFunction::BindInput &input) {
	HintBindFunction(input);
	input.SetCardinality(static_cast<idx_t>(input.GetConstantArgument(0).Get<int64_t>()), true);
}

void AcceptInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<HintGlobal>();
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		const bool accepted = input.AcceptFilter(i);
		// accepting again reports the same
		const auto refusal = input.GetFilterRefusal(i);
		if (input.AcceptFilter(i) != accepted || accepted != (refusal == TableFunction::FilterRefusal::NONE)) {
			accept_mismatches++;
		}
		(accepted ? accept_taken : accept_kept)++;
		if (refusal == TableFunction::FilterRefusal::DYNAMIC) {
			accept_dynamic++;
		} else if (refusal == TableFunction::FilterRefusal::OPTIONAL_FILTER) {
			accept_optional++;
		} else if (refusal == TableFunction::FilterRefusal::PENDING) {
			accept_pending++;
		}
	}
	REQUIRE_THROWS_WITH(input.AcceptFilter(input.GetFilterCount()), Catch::Contains("out of bounds"));
	REQUIRE_THROWS_WITH(input.GetFilterRefusal(input.GetFilterCount()), Catch::Contains("out of bounds"));
}

} // namespace

TEST_CASE("Stable C++API: a table function takes a predicate of its scan over", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 1").Drain();
	auto &factory = conn.GetFactory();
	auto function = TableFunction::Create(factory);
	function.SetName("cpp_accept");
	function.GetSignature().AddParameter("n", factory.ParseType("BIGINT"));
	// it takes every predicate it can over but applies none: the rows it produces reach the query unfiltered
	function.SetBindCallback(AcceptBindFunction)
	    .SetInitGlobalCallback(AcceptInitGlobal)
	    .SetExecCallback(HintExec)
	    .SetProjectionPushdown(true)
	    .SetFilterPushdownCallback(HintPushdown);
	conn.Register(function);

	ResetAccept();
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_accept(100) WHERE i >= 90")) ==
	        std::vector<int64_t> {100});
	REQUIRE(accept_taken >= 1);
	REQUIRE(accept_kept == 0);
	REQUIRE(accept_dynamic + accept_optional + accept_pending == 0);

	// the bound of an ORDER BY ... LIMIT is kept by the engine
	ResetAccept();
	REQUIRE(CollectBigints(conn.Execute("SELECT i FROM cpp_accept(100) ORDER BY i DESC LIMIT 1")) ==
	        std::vector<int64_t> {99});
	REQUIRE(accept_taken == 0);
	REQUIRE(accept_kept >= 1);
	REQUIRE(accept_dynamic == accept_kept);
	REQUIRE(accept_optional + accept_pending == 0);

	// the filters a join builds from its build side
	conn.Execute("SET disabled_optimizers = 'statistics_propagation,join_order,build_side_probe_side'").Drain();
	conn.Execute("SET dynamic_or_filter_threshold = 0").Drain();
	// dense integer keys: a prefix range filter the join publishes
	ResetAccept();
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_accept(1000) s JOIN (SELECT (k * 7)::BIGINT AS k "
	                                    "FROM range(30) t(k)) b ON s.i = b.k")) == std::vector<int64_t> {30});
	REQUIRE(accept_pending >= 1);
	REQUIRE(accept_dynamic + accept_optional == 0);
	// an inequality: an advisory filter on the build side's minimum
	ResetAccept();
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_accept(1000) s JOIN (SELECT k::BIGINT AS k "
	                                    "FROM range(900, 905) t(k)) b ON s.i > b.k")) == std::vector<int64_t> {485});
	REQUIRE(accept_optional >= 1);
	REQUIRE(accept_dynamic + accept_pending == 0);
	conn.Execute("RESET disabled_optimizers").Drain();
	conn.Execute("RESET dynamic_or_filter_threshold").Drain();
	REQUIRE(accept_mismatches == 0);
}

// ---------------------------------------------------------------------------
// cpp_pair(n): BIGINT columns a = row, b = (7 * row) % 10, c = row % 3 and a DOUBLE column d = row. Its multi-column
// filter callback accepts a predicate on BIGINT columns; in TAKE_OVER mode its init global callback takes the
// predicates on several columns over and evaluates them itself.
// ---------------------------------------------------------------------------

namespace {

enum class PairMode : int { DECLINE, ACCEPT, TAKE_OVER };
std::atomic<int> pair_mode {0};
std::atomic<idx_t> pair_offers {0};
std::atomic<bool> pair_saw_bind_data {false};
std::atomic<idx_t> pair_taken_over {0};
std::atomic<idx_t> pair_rows_produced {0};
std::vector<idx_t> pair_filter_columns;

struct PairBind {
	int64_t count = 0;
};

struct PairGlobal {
	explicit PairGlobal(std::vector<Expression> predicates_p) : predicates(std::move(predicates_p)) {
	}
	int64_t position = 0;
	std::vector<Expression> predicates;
	std::vector<ExpressionExecutor> executors;
};

bool AllColumnsBigint(const Expression &expression) {
	if (expression.GetType() == ExpressionType::BOUND_COLUMN_REF) {
		return expression.GetReturnType().GetTypeId() == LogicalTypeId::BIGINT;
	}
	for (idx_t i = 0; i < expression.GetChildCount(); i++) {
		if (!AllColumnsBigint(expression.GetChild(i))) {
			return false;
		}
	}
	return true;
}

void PairAddColumns(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	for (auto name : {"a", "b", "c"}) {
		input.AddResultColumn(name, factory.ParseType("BIGINT"));
	}
	input.AddResultColumn("d", factory.ParseType("DOUBLE"));
}

void PairBindFunction(TableFunction::BindInput &input) {
	PairAddColumns(input);
	input.SetBindData<PairBind>(PairBind {input.GetConstantArgument(0).Get<int64_t>()});
}

// The single-file variant reads its row count from the file
void PairFileBindFunction(TableFunction::BindInput &input) {
	PairAddColumns(input);
	std::ifstream file(GetFilePath(input.GetConstantArgument(0)));
	int64_t count = 0;
	file >> count;
	input.SetBindData<PairBind>(PairBind {count});
}

void PairMultiColumnFilter(TableFunction::MultiColumnFilterInput &input) {
	pair_offers++;
	pair_saw_bind_data = input.TryGetBindData<PairBind>() != nullptr;
	if (static_cast<PairMode>(pair_mode.load()) != PairMode::DECLINE && AllColumnsBigint(input.GetExpression())) {
		input.Accept();
	}
}

void PairInitGlobal(TableFunction::InitGlobalInput &input) {
	std::vector<Expression> predicates;
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto columns = input.GetFilterColumns(i);
		idx_t column = 0;
		auto filter = input.GetFilter(i, column);
		if (columns.size() < 2) {
			continue;
		}
		// the column reported is the lowest the predicate reads
		if (column != columns[0]) {
			throw InvalidInputException("unexpected filter column");
		}
		pair_filter_columns = columns;
		if (static_cast<PairMode>(pair_mode.load()) == PairMode::TAKE_OVER && input.AcceptFilter(i)) {
			pair_taken_over++;
			predicates.push_back(std::move(filter));
		}
	}
	input.SetGlobalState<PairGlobal>(std::move(predicates));
}

void PairExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<PairBind>();
	auto &global = input.GetGlobalState<PairGlobal>();
	auto chunk = input.GetOutputChunk();
	if (global.executors.size() != global.predicates.size()) {
		std::vector<LogicalType> types;
		for (idx_t v = 0; v < input.GetColumnCount(); v++) {
			types.push_back(chunk.GetVector(v).GetLogicalType());
		}
		for (auto &predicate : global.predicates) {
			global.executors.push_back(ExpressionExecutor::Create(input.GetContext().GetFactory(), predicate, types));
		}
	}
	std::vector<uint32_t> selection(chunk.GetCapacity());
	while (global.position < bind.count) {
		const auto produced =
		    static_cast<idx_t>(std::min<int64_t>(bind.count - global.position, static_cast<int64_t>(16)));
		for (idx_t v = 0; v < input.GetColumnCount(); v++) {
			auto vector = chunk.GetVector(v);
			const auto column = input.GetColumnIndex(v);
			for (idx_t row = 0; row < produced; row++) {
				const auto value = global.position + static_cast<int64_t>(row);
				if (column == 3) {
					vector.GetDataMutable<double>()[row] = static_cast<double>(value);
				} else {
					vector.GetDataMutable<int64_t>()[row] = column == 0   ? value
					                                        : column == 1 ? (7 * value) % 10
					                                                      : value % 3;
				}
			}
			vector.SetSize(produced);
		}
		global.position += static_cast<int64_t>(produced);
		idx_t kept = produced;
		for (idx_t p = 0; p < global.executors.size() && kept > 0; p++) {
			kept = global.executors[p].Select(chunk, p == 0 ? nullptr : selection.data(), kept, selection.data());
		}
		pair_rows_produced += kept;
		if (kept == produced) {
			return;
		}
		if (kept > 0) {
			chunk.Slice(selection.data(), kept);
			return;
		}
		chunk.Clear();
	}
	chunk.GetVector(0).SetSize(0);
}

TableFunction MakePairFunction(Factory &factory, const char *name, TableFunction::BindCallback bind,
                               LogicalTypeId parameter, bool with_callback = true) {
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.GetSignature().AddParameter("n", factory.CreateType(parameter));
	function.SetBindCallback(bind)
	    .SetInitGlobalCallback(PairInitGlobal)
	    .SetExecCallback(PairExec)
	    .SetProjectionPushdown(true)
	    .SetFilterPushdownCallback([](TableFunction::FilterPushdownInput &) {});
	if (with_callback) {
		function.SetMultiColumnFilterCallback(PairMultiColumnFilter);
	}
	return function;
}

// The rows of cpp_pair(n) where the predicate holds, for each row (a, b, c, d)
template <class PREDICATE>
int64_t PairExpected(int64_t n, PREDICATE predicate) {
	int64_t count = 0;
	for (int64_t row = 0; row < n; row++) {
		count += predicate(row, (7 * row) % 10, row % 3, static_cast<double>(row)) ? 1 : 0;
	}
	return count;
}

std::string PairPlan(Connection &conn, const std::string &query) {
	std::string plan;
	for (auto &value : CollectExplainValues(conn.Execute("EXPLAIN " + query))) {
		plan += value;
	}
	return plan;
}

} // namespace

TEST_CASE("Stable C++API: a filter on several columns of a table function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	conn.Execute("SET threads=1").Drain();
	auto pair = MakePairFunction(factory, "cpp_pair", PairBindFunction, LogicalTypeId::BIGINT);
	conn.Register(pair);
	auto plain = MakePairFunction(factory, "cpp_pair_plain", PairBindFunction, LogicalTypeId::BIGINT, false);
	conn.Register(plain);

	const auto a_less_b = PairExpected(100, [](int64_t a, int64_t b, int64_t, double) { return a < b; });
	REQUIRE(a_less_b > 0);
	const std::string query = "SELECT count(*) FROM cpp_pair(100) WHERE a < b";

	// Accepted: a filter of the scan, which the engine applies to every row the function produces
	pair_mode = static_cast<int>(PairMode::ACCEPT);
	pair_offers = 0;
	auto plan = PairPlan(conn, query);
	REQUIRE(plan.find("a < b") != std::string::npos);
	REQUIRE(plan.find("Filter ") == std::string::npos);
	REQUIRE(pair_offers > 0);
	REQUIRE(pair_saw_bind_data.load());
	pair_rows_produced = 0;
	pair_taken_over = 0;
	REQUIRE(CollectBigints(conn.Execute(query)) == std::vector<int64_t> {a_less_b});
	REQUIRE(pair_rows_produced == 100);
	REQUIRE(pair_taken_over == 0);
	REQUIRE(pair_filter_columns.size() == 2);

	// Declined: a filter above the scan, as without the callback
	pair_mode = static_cast<int>(PairMode::DECLINE);
	REQUIRE(PairPlan(conn, query).find("Filter ") != std::string::npos);
	REQUIRE(CollectBigints(conn.Execute(query)) == std::vector<int64_t> {a_less_b});
	REQUIRE(PairPlan(conn, "SELECT count(*) FROM cpp_pair_plain(100) WHERE a < b").find("Filter ") != std::string::npos);
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_pair_plain(100) WHERE a < b")) ==
	        std::vector<int64_t> {a_less_b});

	// Taken over: the function applies it itself
	pair_mode = static_cast<int>(PairMode::TAKE_OVER);
	pair_rows_produced = 0;
	pair_taken_over = 0;
	REQUIRE(CollectBigints(conn.Execute(query)) == std::vector<int64_t> {a_less_b});
	REQUIRE(pair_taken_over == 1);
	REQUIRE(pair_rows_produced == static_cast<idx_t>(a_less_b));

	// With a column filter, which the engine keeps applying, and a second predicate sharing a column
	const auto combined =
	    PairExpected(100, [](int64_t a, int64_t b, int64_t c, double) { return a < b && a > 2 && c < b; });
	pair_taken_over = 0;
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_pair(100) WHERE a < b AND a > 2 AND c < b")) ==
	        std::vector<int64_t> {combined});
	REQUIRE(pair_taken_over == 2);
	pair_mode = static_cast<int>(PairMode::ACCEPT);
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_pair(100) WHERE a < b AND a > 2 AND c < b")) ==
	        std::vector<int64_t> {combined});
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_pair(100) WHERE a IS DISTINCT FROM b")) ==
	        std::vector<int64_t> {PairExpected(100, [](int64_t a, int64_t b, int64_t, double) { return a != b; })});

	// The callback declines a column of another type
	pair_offers = 0;
	REQUIRE(PairPlan(conn, "SELECT count(*) FROM cpp_pair(100) WHERE a < d").find("Filter ") != std::string::npos);
	REQUIRE(pair_offers > 0);
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_pair(100) WHERE a < d")) == std::vector<int64_t> {0});

	// A predicate that can fail, or is volatile, is not offered
	pair_offers = 0;
	REQUIRE(PairPlan(conn, "SELECT count(*) FROM cpp_pair(100) WHERE a + 1 < b").find("Filter ") != std::string::npos);
	REQUIRE(PairPlan(conn, "SELECT count(*) FROM cpp_pair(100) WHERE a < b + random()").find("Filter ") !=
	        std::string::npos);
	REQUIRE(pair_offers == 0);
	REQUIRE(CollectBigints(conn.Execute("SELECT count(*) FROM cpp_pair(100) WHERE a + 1 < b")) ==
	        std::vector<int64_t> {PairExpected(100, [](int64_t a, int64_t b, int64_t, double) { return a + 1 < b; })});
}

TEST_CASE("Stable C++API: a filter on several columns of a multi-file function", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	conn.Execute("SET threads=1").Drain();
	auto single = MakePairFunction(factory, "cpp_pair_file", PairFileBindFunction, LogicalTypeId::ANY);
	conn.Register(single);
	auto multi = MultiFileFunction::Create(factory);
	multi.SetName("cpp_read_pairs").SetSingleFileFunction("cpp_pair_file").SetReaderType("Pairs");
	conn.Register(multi);

	const auto directory = std::filesystem::temp_directory_path() / "cpp_api_multi_column_filters";
	std::filesystem::create_directories(directory);
	const auto first = (directory / "a.pairs").string();
	const auto second = (directory / "b.pairs").string();
	std::ofstream(first) << "100\n";
	std::ofstream(second) << "30\n";
	const auto expected = PairExpected(100, [](int64_t a, int64_t b, int64_t, double) { return a < b; }) +
	                      PairExpected(30, [](int64_t a, int64_t b, int64_t, double) { return a < b; });
	const std::string query = "SELECT count(*) FROM cpp_read_pairs(['" + first + "', '" + second + "']) WHERE a < b";

	for (auto mode : {PairMode::ACCEPT, PairMode::TAKE_OVER}) {
		pair_mode = static_cast<int>(mode);
		pair_offers = 0;
		pair_saw_bind_data = true;
		auto plan = PairPlan(conn, query);
		REQUIRE(plan.find("a < b") != std::string::npos);
		REQUIRE(plan.find("Filter ") == std::string::npos);
		// asked once for all of the files, without bind data
		REQUIRE(pair_offers > 0);
		REQUIRE_FALSE(pair_saw_bind_data.load());
		pair_taken_over = 0;
		REQUIRE(CollectBigints(conn.Execute(query)) == std::vector<int64_t> {expected});
		REQUIRE(pair_taken_over == (mode == PairMode::TAKE_OVER ? 2 : 0));
	}
	pair_mode = static_cast<int>(PairMode::DECLINE);
	REQUIRE(PairPlan(conn, query).find("Filter ") != std::string::npos);
	REQUIRE(CollectBigints(conn.Execute(query)) == std::vector<int64_t> {expected});

	std::filesystem::remove_all(directory);
}
