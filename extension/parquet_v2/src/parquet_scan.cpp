#include "parquet_scan.hpp"

#include "parquet_crypto.hpp"
#include "parquet_pruning.hpp"
#include "parquet_reader.hpp"
#include "parquet_statistics.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {
namespace parquet_v2 {

using cxx::MultiFileFunction;
using cxx::TableFunction;

namespace {

//! How many rows a thread reads before the progress counts them, besides at the end of a row group
constexpr idx_t PROGRESS_ROWS = 65536;

//===--------------------------------------------------------------------===//
// Bind
//===--------------------------------------------------------------------===//
//! The file a call reads, and how
//! The statistics of the columns of a file, merged over its row groups once per column as the engine first asks for
//! them, and never changed afterwards
class ParquetFileColumnStats {
public:
	//! The statistics of `column_index`, computed with `compute` the first time they are asked for
	template <class COMPUTE>
	auto Get(idx_t column_index, COMPUTE &&compute) -> const std::optional<cxx::Stats> & {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = columns.find(column_index);
		if (entry == columns.end()) {
			entry = columns.emplace(column_index, compute()).first;
		}
		return entry->second;
	}

private:
	std::mutex lock;
	std::unordered_map<idx_t, std::optional<cxx::Stats>> columns;
};

struct ParquetScanBindData {
	explicit ParquetScanBindData(Context &context) : options(context) {
	}

	ParquetOptions options;
	string path;
	std::shared_ptr<ParquetFile> file;
	idx_t row_count = 0;
	//! Bound to this file and these options: a changed file is bound again, and gets statistics of its own
	std::shared_ptr<ParquetFileColumnStats> column_stats = std::make_shared<ParquetFileColumnStats>();
	//! The columns the scan produces the byte length of, as a BIGINT, in place of the strings
	vector<idx_t> length_columns;

	bool IsLengthColumn(idx_t column_id) const {
		return std::find(length_columns.begin(), length_columns.end(), column_id) != length_columns.end();
	}
};

//! The named parameters of a scan, as the multi-file reader passes them to every file it reads
struct NamedParameter {
	const char *name;
	LogicalTypeId type;
};

constexpr NamedParameter NAMED_PARAMETERS[] = {{"binary_as_string", LogicalTypeId::BOOLEAN},
                                               {"debug_use_openssl", LogicalTypeId::BOOLEAN},
                                               {"compression", LogicalTypeId::VARCHAR},
                                               {"explicit_cardinality", LogicalTypeId::UBIGINT},
                                               {"encryption_config", LogicalTypeId::ANY},
                                               {"parquet_version", LogicalTypeId::VARCHAR},
                                               {"can_have_nan", LogicalTypeId::BOOLEAN},
                                               {"prefetch_strategy", LogicalTypeId::VARCHAR},
                                               {"utf8_validation", LogicalTypeId::VARCHAR},
                                               {"int96_as", LogicalTypeId::VARCHAR},
                                               {"variant_legacy_encoding", LogicalTypeId::BOOLEAN}};

std::optional<Value> GetNamedArgument(TableFunction::BindInput &input, const char *name) {
	auto index = input.FindArg(name);
	if (!index) {
		return std::nullopt;
	}
	auto value = input.GetConstantArgument(*index);
	if (value.IsNull()) {
		return std::nullopt;
	}
	return value;
}

string GetString(const Value &value) {
	return string(static_cast<string_view>(value.Get<varchar_t>()));
}

void ParseOptions(TableFunction::BindInput &input, ParquetOptions &options) {
	if (auto value = GetNamedArgument(input, "binary_as_string")) {
		options.binary_as_string = value->Get<bool>();
	}
	if (auto value = GetNamedArgument(input, "can_have_nan")) {
		options.can_have_nan = value->Get<bool>();
	}
	if (auto value = GetNamedArgument(input, "variant_legacy_encoding")) {
		options.variant_legacy_encoding = value->Get<bool>();
	}
	if (auto value = GetNamedArgument(input, "encryption_config")) {
		options.footer_key = ParseEncryptionConfig(input.GetContext(), *value);
	}
	if (auto value = GetNamedArgument(input, "prefetch_strategy")) {
		auto strategy = StringUtil::Lower(GetString(*value));
		if (strategy != "auto" && strategy != "whole_group") {
			Throw<cxx::BinderException>("Unrecognized prefetch_strategy '%s' (supported: 'auto', 'whole_group')",
			                            GetString(*value));
		}
		options.prefetch_whole_group = strategy == "whole_group";
	}
	if (auto value = GetNamedArgument(input, "utf8_validation")) {
		auto option = StringUtil::Lower(GetString(*value));
		if (option == "strict") {
			options.utf8_validation = ParquetUtf8Validation::STRICT_UTF8;
		} else if (option == "replace") {
			options.utf8_validation = ParquetUtf8Validation::REPLACE_UTF8;
		} else if (option == "ignore") {
			options.utf8_validation = ParquetUtf8Validation::IGNORE_UTF8;
		} else {
			Throw<cxx::BinderException>(
			    "utf8_validation option \"%s\" not recognized, must be one of 'strict', 'replace', 'ignore'",
			    GetString(*value));
		}
	}
	if (auto value = GetNamedArgument(input, "int96_as")) {
		auto option = StringUtil::Lower(GetString(*value));
		if (option == "timestamp") {
			options.int96_as = ParquetInt96As::TIMESTAMP;
		} else if (option == "timestamp_ns") {
			options.int96_as = ParquetInt96As::TIMESTAMP_NS;
		} else if (option == "struct") {
			options.int96_as = ParquetInt96As::STRUCT;
		} else {
			Throw<cxx::BinderException>("Unrecognized int96_as '%s' (supported: 'timestamp', 'timestamp_ns', 'struct')",
			                            GetString(*value));
		}
	}
}

void ParquetScanBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto file_value = input.GetConstantArgument(0);
	if (file_value.IsNull()) {
		throw cxx::BinderException("read_single_parquet_file requires a non-NULL file name");
	}
	auto file_type = file_value.GetLogicalType();
	auto file_type_id = file_type.GetTypeId();
	if (file_type_id != LogicalTypeId::VARCHAR && file_type_id != LogicalTypeId::STRUCT &&
	    file_type_id != LogicalTypeId::VARIANT) {
		throw cxx::BinderException(
		    "read_single_parquet_file reads a single file - given as a VARCHAR path or as a file struct, not as " +
		    file_type.ToText());
	}
	// the schema is read from the file, so a prepared statement binds the file again at every execution
	input.RequireRebind();
	ParquetScanBindData bind_data(context);
	ParseOptions(input, bind_data.options);
	bind_data.path = cxx::GetFilePath(file_value);
	// a file bound before to determine the schema of the scan is not opened and parsed again
	if (auto earlier = input.TryGetFileBindData<ParquetScanBindData>()) {
		if (earlier->path == bind_data.path &&
		    earlier->options.binary_as_string == bind_data.options.binary_as_string &&
		    earlier->options.int96_as == bind_data.options.int96_as &&
		    earlier->options.footer_key == bind_data.options.footer_key) {
			bind_data.file = earlier->file;
		}
	}
	if (!bind_data.file) {
		bind_data.file = std::make_shared<ParquetFile>(context, file_value, bind_data.options);
	}
	auto &file = *bind_data.file;
	for (auto &column : file.GetRootSchema().children) {
		input.AddResultColumn(MaskInvalidUTF8(column.name), column.GetType());
	}
	auto num_rows = file.GetFileMetadata().num_rows;
	bind_data.row_count = num_rows < 0 ? 0 : static_cast<idx_t>(num_rows);
	input.SetCardinality(bind_data.row_count, true);
	input.SetBindData<ParquetScanBindData>(std::move(bind_data));
}

//===--------------------------------------------------------------------===//
// Scan
//===--------------------------------------------------------------------===//
//! How the scan reads the column chunks of a row group ahead of decoding them
struct ParquetScanPrefetch {
	//! Whether the row groups are read through read heads
	bool enabled = false;
	//! The gap under which the byte ranges of column chunks are coalesced into one read head
	idx_t accepted_column_gap = DEFAULT_ACCEPTED_COLUMN_GAP;
	//! The leaf column chunks of the columns the scan reads, and of those the predicates read
	vector<idx_t> scanned_chunks;
	vector<idx_t> filter_chunks;
	//! The threads of the scheduler, which the reads of the bloom filters are spread over
	idx_t threads = 1;

	static constexpr idx_t DEFAULT_ACCEPTED_COLUMN_GAP = 16384;
	static constexpr idx_t MAX_ACCEPTED_COLUMN_GAP = idx_t(32) << 20;
};

//! A predicate the scan evaluates on the rows as they are read, so that the other columns of the rows it rules out are
//! skipped: one it took over from the engine. The bound of an ORDER BY ... LIMIT the engine keeps applying is one too,
//! but only orders the reads: its columns are read with those of the predicates, and it prunes row groups and pages
//! through the scan's predicates, as the C++ reader does with it
struct ParquetReaderFilter {
	cxx::Expression expression;
	//! The positions, in the output chunk, of the columns the predicate reads
	vector<idx_t> positions;
	//! Whether the engine no longer applies it: only such a predicate is evaluated on the rows
	bool taken_over;
};

//! How a row group is read ahead, named as in the ParquetPrefetch log
enum class ParquetPrefetchStrategy : uint8_t {
	NONE,
	//! The whole row group in one read
	WHOLE_GROUP,
	//! The columns of the predicates first, the others once a row is kept
	PREFETCH_FILTERS,
	//! Every column the scan reads, up front
	COLUMN_WISE_EAGER,
	//! As above, reading the pages the page index keeps
	PREFETCH_FILTERS_PAGES,
	COLUMN_WISE_EAGER_PAGES,
};

const char *PrefetchStrategyName(ParquetPrefetchStrategy strategy) {
	switch (strategy) {
	case ParquetPrefetchStrategy::WHOLE_GROUP:
		return "whole_group";
	case ParquetPrefetchStrategy::PREFETCH_FILTERS:
		return "prefetch_filters";
	case ParquetPrefetchStrategy::COLUMN_WISE_EAGER:
		return "column_wise_eager";
	case ParquetPrefetchStrategy::PREFETCH_FILTERS_PAGES:
		return "prefetch_filters_pages";
	case ParquetPrefetchStrategy::COLUMN_WISE_EAGER_PAGES:
		return "column_wise_eager_pages";
	default:
		return "none";
	}
}

struct ParquetScanGlobalState {
	ParquetScanGlobalState(std::shared_ptr<ParquetFile> file_p, vector<idx_t> column_ids_p,
	                       vector<idx_t> row_group_first_row_p, idx_t total_rows_p,
	                       std::shared_ptr<const ParquetScanPredicates> predicates_p, bool log_enabled_p,
	                       ParquetScanPrefetch prefetch_p, vector<ParquetReaderFilter> reader_filters_p,
	                       ParquetBloomFilterReads &bloom_reads_p)
	    : file(std::move(file_p)), column_ids(std::move(column_ids_p)),
	      row_group_first_row(std::move(row_group_first_row_p)), total_rows(total_rows_p),
	      predicates(std::move(predicates_p)), log_enabled(log_enabled_p), prefetch(std::move(prefetch_p)),
	      reader_filters(std::move(reader_filters_p)) {
		bloom_reads.enabled = bloom_reads_p.enabled;
		bloom_reads.accepted_column_gap = bloom_reads_p.accepted_column_gap;
		bloom_reads.concurrency = bloom_reads_p.concurrency;
		bloom_reads.planned = std::move(bloom_reads_p.planned);
	}

	std::shared_ptr<ParquetFile> file;
	//! The columns of the file, or virtual columns, of the output chunk
	vector<idx_t> column_ids;
	//! The first row of every row group, within the file
	vector<idx_t> row_group_first_row;
	std::atomic<idx_t> next_row_group {0};
	std::atomic<idx_t> rows_read {0};
	std::atomic<idx_t> row_groups_scanned_unreported {0};
	std::atomic<idx_t> bytes_scanned_unreported {0};
	idx_t total_rows = 0;
	//! The predicates each row group is planned with as it is claimed, nullptr when there are none
	std::shared_ptr<const ParquetScanPredicates> predicates;
	//! Whether logging was enabled as the scan started: the log entries are not built otherwise
	bool log_enabled = false;
	ParquetScanPrefetch prefetch;
	//! The predicates the scan evaluates as it reads the rows
	vector<ParquetReaderFilter> reader_filters;
	//! The coalesced reads of the bloom filters of the row groups
	ParquetBloomFilterReads bloom_reads;
	//! Whether the first read-ahead put every bloom filter read on the I/O pool
	std::atomic<bool> bloom_reads_scheduled {false};
};

//! How a thread evaluates a predicate the scan took over
struct ParquetReaderFilterState {
	//! Nothing for a predicate that is not evaluated on the rows
	std::optional<cxx::ExpressionExecutor> executor;
	//! The index of the predicate in the global state
	idx_t index;
	vector<idx_t> positions;
};

struct ParquetScanLocalState {
	explicit ParquetScanLocalState(const string &path) : decompressor(path) {
	}

	//! The reader of each column of the output chunk, nullptr for a virtual column
	vector<unique_ptr<ColumnReader>> readers;
	//! What rows that are skipped without jumping over their pages are read into
	std::optional<cxx::DataChunk> scratch;
	//! What the strings of a column the scan produces the lengths of are read into
	std::optional<cxx::DataChunk> strings;
	PageDecompressor decompressor;
	//! The plan of the claimed row group
	ParquetRowGroupPlan claimed_plan;
	//! The read heads of the claimed row group, once they are planned
	std::shared_ptr<ParquetReadHeads> heads;
	bool heads_planned = false;
	//! The page index plan of the claimed row group, nullptr when it reads every row
	const ParquetRowGroupPlan *row_group_plan = nullptr;
	idx_t row_range = 0;
	//! The row group this thread claimed
	idx_t row_group = 0;
	idx_t rows_left = 0;
	idx_t row_in_group = 0;
	bool begin_row_group = false;
	//! How the claimed row group is read ahead, and the columns of each read head (for the log)
	ParquetPrefetchStrategy strategy = ParquetPrefetchStrategy::NONE;
	vector<vector<string>> prefetch_groups;
	//! The read heads of the predicates' columns, which come first in `heads`: only these are read ahead when the
	//! others wait for a kept row
	idx_t filter_head_count = 0;
	bool lazy_payload = false;
	//! Whether the claimed row group was begun and is not finished yet
	bool row_group_open = false;
	//! Whether a predicate the scan evaluates ran on, and kept a row of, the claimed row group
	bool filter_ran = false;
	bool had_match = false;
	//! The row groups predicates ran on, and those with a kept row: how selective the predicates look
	idx_t row_groups_executed = 0;
	idx_t row_groups_with_matches = 0;
	//! The rows read that the progress does not count yet
	idx_t rows_unreported = 0;
	//! The output columns read to evaluate predicates in the claimed row group
	vector<bool> filter_columns_read;
	//! Per predicate of the global state: whether it ever ruled out every row of a vector
	vector<bool> eliminated_all;
	//! The predicates the scan evaluates, created on the first vector, in the order the engine gives them
	vector<ParquetReaderFilterState> filters;
	bool filters_created = false;
	//! The rows of the vector the predicates kept
	vector<uint32_t> selection;
	//! Whether each column of the output chunk was read for the current vector
	vector<bool> produced;
	//! Per column, the rows to skip before its next read: not skipped until then, so that a column no kept row needs
	//! is never read
	vector<idx_t> pending_skip;
};

const ParquetColumnSchema &GetColumnSchema(const ParquetFile &file, idx_t column_id) {
	auto &children = file.GetRootSchema().children;
	if (column_id >= children.size()) {
		Throw<cxx::InternalException>("Column %llu of a Parquet file with %llu columns",
		                              static_cast<unsigned long long>(column_id),
		                              static_cast<unsigned long long>(children.size()));
	}
	return children[column_id];
}

//! Adds the leaves of a column, each once
void GatherLeaves(const ParquetColumnSchema &schema, vector<const ParquetColumnSchema *> &leaves) {
	if (schema.children.empty()) {
		for (auto leaf : leaves) {
			if (leaf->column_index == schema.column_index) {
				return;
			}
		}
		leaves.push_back(&schema);
		return;
	}
	for (auto &child : schema.children) {
		GatherLeaves(child, leaves);
	}
}

//! Adds the leaf column chunks (by column ordinal) a column is stored in, each once
void GatherColumnChunks(const ParquetColumnSchema &schema, vector<idx_t> &chunks) {
	if (schema.children.empty()) {
		if (std::find(chunks.begin(), chunks.end(), schema.column_index) == chunks.end()) {
			chunks.push_back(schema.column_index);
		}
		return;
	}
	for (auto &child : schema.children) {
		GatherColumnChunks(child, chunks);
	}
}

void ParquetScanInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &file = *bind_data.file;
	vector<idx_t> column_ids;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto column_id = input.GetColumnIndex(i);
		if (!TableFunction::IsVirtualColumn(column_id)) {
			// fails for the columns that are not read yet, before the scan starts
			CreateColumnReader(input.GetContext(), file, GetColumnSchema(file, column_id), bind_data.options);
		}
		column_ids.push_back(column_id);
	}
	auto &row_groups = file.GetFileMetadata().row_groups;
	vector<idx_t> row_group_first_row;
	idx_t first_row = 0;
	for (auto &row_group : row_groups) {
		row_group_first_row.push_back(first_row);
		first_row += row_group.num_rows < 0 ? 0 : static_cast<idx_t>(row_group.num_rows);
	}
	input.SetMaxThreads(std::max<idx_t>(row_groups.size(), 1));
	auto predicates = GetParquetScanPredicates(input, file);
	auto logging = input.GetContext().GetConfig().TryGetOption("enable_logging");
	const bool log_enabled = logging && !logging->value.IsNull() && logging->value.Get<bool>();
	vector<idx_t> scanned_chunks;
	for (auto column_id : column_ids) {
		if (!TableFunction::IsVirtualColumn(column_id)) {
			GatherColumnChunks(GetColumnSchema(file, column_id), scanned_chunks);
		}
	}
	vector<idx_t> filter_chunks;
	if (predicates) {
		for (auto &predicate : predicates->predicates) {
			if (!TableFunction::IsVirtualColumn(predicate.column_id)) {
				GatherColumnChunks(GetColumnSchema(file, predicate.column_id), filter_chunks);
			}
		}
	}
	ParquetScanPrefetch prefetch;
	prefetch.scanned_chunks = std::move(scanned_chunks);
	prefetch.filter_chunks = std::move(filter_chunks);
	// an encrypted file is read module by module, which the read heads do not know about
	prefetch.enabled = bind_data.options.prefetching && !file.GetMetadata().encrypted;
	auto gap = input.GetContext().GetConfig().TryGetOption("parquet_prefetch_column_gap");
	if (gap && !gap->value.IsNull()) {
		prefetch.accepted_column_gap =
		    std::min<idx_t>(gap->value.Get<uint64_t>(), ParquetScanPrefetch::MAX_ACCEPTED_COLUMN_GAP);
	}
	auto threads = input.GetContext().GetConfig().TryGetOption("threads");
	if (threads && !threads->value.IsNull() && threads->value.Get<int64_t>() > 1) {
		prefetch.threads = static_cast<idx_t>(threads->value.Get<int64_t>());
	}
	// the predicates on a column the scan produces are evaluated as the rows are read, unless the engine keeps them
	vector<ParquetReaderFilter> reader_filters;
	auto reader_filters_option = input.GetContext().GetConfig().TryGetOption("debug_parquet_v2_reader_filters");
	if (!reader_filters_option || reader_filters_option->value.IsNull() || reader_filters_option->value.Get<bool>()) {
		for (idx_t i = 0; i < input.GetFilterCount(); i++) {
			idx_t position = 0;
			auto expression = input.GetFilter(i, position);
			auto positions = input.GetFilterColumns(i);
			const bool readable = std::all_of(positions.begin(), positions.end(), [&](idx_t p) {
				if (p >= column_ids.size()) {
					return false;
				}
				const auto column_id = column_ids[p];
				return !TableFunction::IsVirtualColumn(column_id) || TableFunction::IsCustomVirtualColumn(column_id) ||
				       TableFunction::GetVirtualColumn(column_id) != TableFunction::VirtualColumn::EMPTY;
			});
			if (positions.empty() || !readable) {
				continue;
			}
			if (input.AcceptFilter(i)) {
				reader_filters.push_back({std::move(expression), std::move(positions), true});
			} else if (input.GetFilterRefusal(i) == TableFunction::FilterRefusal::DYNAMIC) {
				// the bound of an ORDER BY ... LIMIT: not taken over, and not evaluated on the rows either, as the
				// engine evaluates it value by value. Its columns are read first, and its bound prunes row groups and
				// pages through the scan's predicates
				reader_filters.push_back({std::move(expression), std::move(positions), false});
			}
		}
	}
	for (auto &filter : reader_filters) {
		for (auto position : filter.positions) {
			if (!TableFunction::IsVirtualColumn(column_ids[position])) {
				GatherColumnChunks(GetColumnSchema(file, column_ids[position]), prefetch.filter_chunks);
			}
		}
	}
	// the bloom filters are planned before the scan starts, so no claim waits for it
	ParquetBloomFilterReads bloom_reads;
	bloom_reads.enabled = prefetch.enabled;
	bloom_reads.accepted_column_gap = prefetch.accepted_column_gap;
	bloom_reads.concurrency = prefetch.threads;
	if (predicates) {
		PlanParquetBloomFilterReads(input.GetContext(), file, bind_data.options, *predicates, bloom_reads);
	}
	input.SetGlobalState<ParquetScanGlobalState>(bind_data.file, std::move(column_ids), std::move(row_group_first_row),
	                                             first_row, std::move(predicates), log_enabled, std::move(prefetch),
	                                             std::move(reader_filters), bloom_reads);
}

//! Produces the byte length of a string column, as strlen and octet_length return it, in place of the strings: as the
//! Parquet reader does, not for a column with DELTA_LENGTH_BYTE_ARRAY pages. The answer only depends on the file, so a
//! file bound again for the same scan accepts again.
void ParquetScanProjectionExpression(TableFunction::ProjectionExpressionInput &input) {
	const auto name = input.GetFunctionName();
	if ((name != "strlen" && name != "octet_length") || input.GetResultType().GetTypeId() != LogicalTypeId::BIGINT) {
		return;
	}
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &file = *bind_data.file;
	const auto column_id = input.GetColumnIndex();
	auto &children = file.GetRootSchema().children;
	if (column_id >= children.size()) {
		return;
	}
	auto &schema = children[column_id];
	const auto type_id = schema.TypeId();
	if (!schema.children.empty() || schema.parquet_type != ParquetType::BYTE_ARRAY ||
	    (type_id != LogicalTypeId::VARCHAR && type_id != LogicalTypeId::BLOB) ||
	    input.GetArgumentType().GetTypeId() != type_id) {
		return;
	}
	for (auto &row_group : file.GetFileMetadata().row_groups) {
		if (schema.column_index >= row_group.columns.size()) {
			return;
		}
		for (auto encoding : row_group.columns[schema.column_index].meta_data.encodings) {
			if (encoding == Encoding::DELTA_LENGTH_BYTE_ARRAY) {
				return;
			}
		}
	}
	if (!bind_data.IsLengthColumn(column_id)) {
		bind_data.length_columns.push_back(column_id);
	}
	input.Accept();
}

//! Whether a side of a comparison is a column the scan evaluates the comparison on as it reads, as the C++ reader does
bool IsParquetComparisonColumn(const cxx::Expression &expression) {
	if (expression.GetType() != cxx::ExpressionType::BOUND_COLUMN_REF) {
		return false;
	}
	switch (expression.GetReturnType().GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::BLOB:
		return true;
	default:
		return false;
	}
}

//! Accepts a comparison of two columns, which the scan then evaluates as it reads the rows
void ParquetScanMultiColumnFilter(TableFunction::MultiColumnFilterInput &input) {
	auto expression = input.GetExpression();
	switch (expression.GetType()) {
	case cxx::ExpressionType::COMPARE_EQUAL:
	case cxx::ExpressionType::COMPARE_NOTEQUAL:
	case cxx::ExpressionType::COMPARE_LESSTHAN:
	case cxx::ExpressionType::COMPARE_GREATERTHAN:
	case cxx::ExpressionType::COMPARE_LESSTHANOREQUALTO:
	case cxx::ExpressionType::COMPARE_GREATERTHANOREQUALTO:
	case cxx::ExpressionType::COMPARE_DISTINCT_FROM:
	case cxx::ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		break;
	default:
		return;
	}
	if (expression.GetChildCount() == 2 && IsParquetComparisonColumn(expression.GetChild(0)) &&
	    IsParquetComparisonColumn(expression.GetChild(1))) {
		input.Accept();
	}
}

//! Takes over no predicate: the scan reads them as it starts (see GetParquetScanPredicates), the callback only makes
//! the engine hand them to the scan
void ParquetScanFilterPushdown(TableFunction::FilterPushdownInput &) {
}

//! Logs an event of the scan the way the C++ reader logs it: a PhysicalOperator entry of the ParquetReader class
void LogScanEvent(Context &context, const char *event, const vector<std::pair<string, string>> &info) {
	auto &factory = context.GetFactory();
	auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
	auto text = [&](const string &value) {
		return Value::Create(factory, varchar_t(value));
	};
	vector<std::pair<Value, Value>> entries;
	for (auto &entry : info) {
		entries.emplace_back(text(entry.first), text(entry.second));
	}
	vector<std::pair<string, Value>> fields;
	fields.emplace_back("operator_type", text("TABLE_SCAN"));
	fields.emplace_back("parameters", Value::CreateMap(factory, varchar, varchar));
	fields.emplace_back("class", text("ParquetReader"));
	fields.emplace_back("event", text(event));
	fields.emplace_back("info", entries.empty() ? Value::CreateMap(factory, varchar, varchar)
	                                            : Value::CreateMap(factory, entries));
	context.Log(cxx::LogLevel::LOG_DEBUG, Value::CreateStruct(factory, fields).ToText(), "PhysicalOperator");
}

//! Logs how the claimed row group was read ahead, the way the C++ reader logs it: a ParquetPrefetch entry
void LogRowGroupPrefetch(Context &context, const ParquetScanGlobalState &global, const ParquetScanLocalState &local) {
	auto &factory = context.GetFactory();
	auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
	auto text = [&](const string &value) {
		return Value::Create(factory, varchar_t(value));
	};
	auto list = [&](const vector<string> &names) {
		if (names.empty()) {
			return Value::CreateList(factory, varchar);
		}
		vector<Value> values;
		for (auto &name : names) {
			values.push_back(text(name));
		}
		return Value::CreateList(factory, values);
	};
	vector<Value> groups;
	for (auto &group : local.prefetch_groups) {
		groups.push_back(list(group));
	}
	vector<string> minimal_filters;
	for (idx_t i = 0; i < local.filter_columns_read.size(); i++) {
		const auto column_id = global.column_ids[i];
		if (local.filter_columns_read[i] && !TableFunction::IsVirtualColumn(column_id)) {
			minimal_filters.push_back(GetColumnSchema(*global.file, column_id).name);
		}
	}
	const bool prefetched = local.strategy != ParquetPrefetchStrategy::NONE;
	vector<std::pair<string, Value>> fields;
	fields.emplace_back("file_path", text(global.file->GetPath()));
	fields.emplace_back("row_group_id", Value::Create(factory, static_cast<int64_t>(local.row_group)));
	fields.emplace_back("fully_filtered", Value::Create(factory, !local.had_match));
	fields.emplace_back("strategy", text(PrefetchStrategyName(local.strategy)));
	fields.emplace_back("prefetch_groups", groups.empty() ? Value::CreateList(factory, factory.ParseType("VARCHAR[]"))
	                                                      : Value::CreateList(factory, groups));
	fields.emplace_back("minimal_filters", list(minimal_filters));
	fields.emplace_back(
	    "accepted_column_gap",
	    Value::Create(factory, static_cast<uint64_t>(prefetched ? global.prefetch.accepted_column_gap : 0)));
	context.Log(cxx::LogLevel::LOG_DEBUG, Value::CreateStruct(factory, fields).ToText(), "ParquetPrefetch");
}

//! Ends the claimed row group: logs how it was read ahead if a predicate ran on it, and counts whether one kept a row
void FinishRowGroup(Context &context, const ParquetScanGlobalState &global, ParquetScanLocalState &local) {
	if (!local.row_group_open) {
		return;
	}
	local.row_group_open = false;
	if (local.filter_ran) {
		if (global.log_enabled) {
			LogRowGroupPrefetch(context, global, local);
		}
		local.row_groups_executed++;
		if (local.had_match) {
			local.row_groups_with_matches++;
		}
	}
	local.filter_ran = false;
	local.had_match = false;
	std::fill(local.filter_columns_read.begin(), local.filter_columns_read.end(), false);
}

void ParquetScanInitLocal(TableFunction::InitLocalInput &input) {
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &global = input.GetGlobalState<ParquetScanGlobalState>();
	ParquetScanLocalState state(bind_data.path);
	// how selective the predicates looked carries over from the file this scan slot read before
	if (auto previous = input.TryGetPreviousLocalState<ParquetScanLocalState>()) {
		const bool open_ran = previous->row_group_open && previous->filter_ran;
		state.row_groups_executed = previous->row_groups_executed + (open_ran ? 1 : 0);
		state.row_groups_with_matches = previous->row_groups_with_matches + (open_ran && previous->had_match ? 1 : 0);
	}
	for (auto column_id : global.column_ids) {
		if (TableFunction::IsVirtualColumn(column_id)) {
			state.readers.push_back(nullptr);
			continue;
		}
		state.readers.push_back(CreateColumnReader(input.GetContext(), *global.file,
		                                           GetColumnSchema(*global.file, column_id), bind_data.options));
	}
	if (global.predicates || !global.reader_filters.empty()) {
		// rows the page index or the predicates rule out are read into a scratch chunk where their pages cannot be
		// jumped over
		auto &factory = input.GetContext().GetFactory();
		vector<LogicalType> types;
		for (auto column_id : global.column_ids) {
			types.push_back(TableFunction::IsVirtualColumn(column_id)
			                    ? factory.CreateType(LogicalTypeId::BIGINT)
			                    : GetColumnSchema(*global.file, column_id).GetType().Copy());
		}
		state.scratch.emplace(factory, types);
	}
	if (!bind_data.length_columns.empty()) {
		auto &factory = input.GetContext().GetFactory();
		vector<LogicalType> types;
		for (auto column_id : global.column_ids) {
			types.push_back(TableFunction::IsVirtualColumn(column_id) || !bind_data.IsLengthColumn(column_id)
			                    ? factory.CreateType(LogicalTypeId::BIGINT)
			                    : GetColumnSchema(*global.file, column_id).GetType().Copy());
		}
		state.strings.emplace(factory, types);
	}
	input.SetLocalState<ParquetScanLocalState>(std::move(state));
}

//! The share of a row group's bytes above which a scan that reads that much of it reads it whole
constexpr double WHOLE_GROUP_PREFETCH_MINIMUM_SCAN = 0.95;
//! The share of a row group's bytes the filter columns may take for the filters to look selective on the first group
constexpr double FIRST_GROUP_PREFETCH_MAXIMUM_FILTER_SCAN = 0.05;

//! The share of row groups predicates ran on that must keep a row for the predicates to look unselective
constexpr double PREFETCH_FILTER_MINIMUM_MATCH_RATIO = 0.9;

//! Where a column chunk starts, as the C++ reader logs it
idx_t ColumnChunkFileOffset(const duckdb_parquet::ColumnChunk &chunk) {
	auto &meta = chunk.meta_data;
	auto offset = static_cast<idx_t>(std::max<int64_t>(meta.data_page_offset, 0));
	if (meta.__isset.dictionary_page_offset && meta.dictionary_page_offset >= 0) {
		offset = std::min(offset, static_cast<idx_t>(meta.dictionary_page_offset));
	}
	if (meta.__isset.index_page_offset && meta.index_page_offset >= 0) {
		offset = std::min(offset, static_cast<idx_t>(meta.index_page_offset));
	}
	return offset;
}

//! The byte ranges of a row group registered into read heads in batches, as the C++ reader's transport merges them: a
//! range joins a head of the current batch it lies within the accepted gap of, batches are not merged with each other
struct ReadHeadRegistration {
	struct Head {
		idx_t start;
		idx_t end;
	};
	struct Column {
		string name;
		idx_t offset;
	};

	explicit ReadHeadRegistration(idx_t gap_p) : gap(gap_p) {
	}

	void Register(idx_t start, idx_t size) {
		if (size == 0) {
			return;
		}
		const auto end = start + size;
		auto widen = [&](idx_t position) {
			return position > std::numeric_limits<idx_t>::max() - gap ? position : position + gap;
		};
		for (idx_t h = batch_begin; h < heads.size(); h++) {
			auto &head = heads[h];
			const bool before = head.start < start && widen(head.end) < start;
			const bool after = start < head.start && widen(end) < head.start;
			if (!before && !after) {
				head.start = std::min(head.start, start);
				head.end = std::max(head.end, end);
				return;
			}
		}
		heads.push_back({start, end});
	}

	//! The newest head that holds pos
	std::optional<idx_t> HeadOf(idx_t pos) const {
		for (idx_t h = heads.size(); h > 0; h--) {
			if (pos >= heads[h - 1].start && pos < heads[h - 1].end) {
				return h - 1;
			}
		}
		return std::nullopt;
	}

	//! Ends the batch. With `groups`, adds the columns of each head of the batch to it, in file order, with the
	//! chunks no column asked for but that a head holds whole marked as *name*
	void FinishBatch(const duckdb_parquet::RowGroup &row_group, vector<vector<string>> *groups) {
		if (groups && !requested.empty()) {
			vector<idx_t> order;
			std::unordered_map<idx_t, vector<Column>> buckets;
			std::unordered_set<idx_t> registered;
			for (auto &column : requested) {
				registered.insert(column.offset);
				auto head = HeadOf(column.offset);
				if (!head) {
					continue;
				}
				if (buckets.find(*head) == buckets.end()) {
					order.push_back(*head);
				}
				buckets[*head].push_back(column);
			}
			for (auto &chunk : row_group.columns) {
				if (!chunk.__isset.meta_data) {
					continue;
				}
				const auto start = ColumnChunkFileOffset(chunk);
				if (registered.count(start) > 0) {
					continue;
				}
				const auto end =
				    start + static_cast<idx_t>(std::max<int64_t>(chunk.meta_data.total_compressed_size, 0));
				auto head = HeadOf(start);
				if (!head || end > heads[*head].end) {
					continue;
				}
				auto bucket = buckets.find(*head);
				if (bucket == buckets.end()) {
					continue;
				}
				string name;
				for (auto &part : chunk.meta_data.path_in_schema) {
					name += (name.empty() ? "" : ".") + string(part);
				}
				bucket->second.push_back({"*" + name + "*", start});
			}
			for (auto head : order) {
				auto &bucket = buckets[head];
				std::stable_sort(bucket.begin(), bucket.end(),
				                 [](const Column &a, const Column &b) { return a.offset < b.offset; });
				vector<string> names;
				for (auto &column : bucket) {
					names.push_back(column.name);
				}
				groups->push_back(std::move(names));
			}
		}
		requested.clear();
		batch_begin = heads.size();
	}

	idx_t gap;
	vector<Head> heads;
	idx_t batch_begin = 0;
	//! The columns registered in the current batch
	vector<Column> requested;
};

//! Plans the read heads of the claimed row group as the C++ reader does: the whole row group in one head when the
//! scan reads nearly all of it and the predicates do not look selective, else the column chunks it reads, coalesced
//! where they are at most the accepted gap apart; the columns of the predicates first, and only they are read ahead
//! when the predicates look selective. Completes the plan of the predicates first, which can still rule the row group
//! or pages of it out. Leaves no heads where the column readers read the row group on their own: page by page, or
//! with metadata they report as corrupt
void PlanReadHeads(Context &context, const ParquetScanBindData &bind_data, ParquetScanGlobalState &global,
                   ParquetScanLocalState &local) {
	local.heads_planned = true;
	local.heads.reset();
	local.strategy = ParquetPrefetchStrategy::NONE;
	local.prefetch_groups.clear();
	local.filter_head_count = 0;
	local.lazy_payload = false;
	auto *plan = local.row_group_plan ? &local.claimed_plan : nullptr;
	if (plan && plan->io_pending) {
		FinishParquetRowGroupPlan(context, *global.file, bind_data.options, *global.predicates, local.row_group,
		                          local.claimed_plan, &global.bloom_reads);
	}
	auto &prefetch = global.prefetch;
	if (!prefetch.enabled || prefetch.scanned_chunks.empty() || (plan && plan->skip)) {
		return;
	}
	auto &row_group = global.file->GetFileMetadata().row_groups[local.row_group];
	const auto file_size = global.file->GetFileSize();
	idx_t group_start = file_size;
	idx_t group_end = 0;
	vector<std::pair<idx_t, idx_t>> chunk_ranges(row_group.columns.size());
	for (idx_t i = 0; i < row_group.columns.size(); i++) {
		if (!ColumnChunkByteRange(row_group.columns[i], file_size, chunk_ranges[i].first, chunk_ranges[i].second)) {
			return;
		}
		group_start = std::min(group_start, chunk_ranges[i].first);
		group_end = std::max(group_end, chunk_ranges[i].first + chunk_ranges[i].second);
	}
	idx_t scanned_bytes = 0;
	for (auto chunk : prefetch.scanned_chunks) {
		if (chunk >= chunk_ranges.size()) {
			return;
		}
		scanned_bytes += chunk_ranges[chunk].second;
	}
	if (group_end <= group_start || scanned_bytes == 0 || scanned_bytes > group_end - group_start) {
		// the page offsets of the file are not where its column chunks lie: read without read heads
		return;
	}
	const bool page_index = plan && plan->page_index_active;
	const auto group_span = static_cast<double>(group_end - group_start);
	const auto scan_share = static_cast<double>(scanned_bytes) / group_span;
	bool filters_look_unselective = false;
	// the predicates on several columns are only evaluated as the rows are read
	const bool has_filters = global.predicates || !global.reader_filters.empty();
	if (has_filters) {
		if (local.row_groups_executed == 0) {
			// before any row group was filtered, only speculate on predicate columns that are cheap to read
			filters_look_unselective = true;
			if (scan_share > WHOLE_GROUP_PREFETCH_MINIMUM_SCAN) {
				idx_t filter_bytes = 0;
				for (auto chunk : prefetch.filter_chunks) {
					if (chunk < chunk_ranges.size()) {
						filter_bytes += chunk_ranges[chunk].second;
					}
				}
				filters_look_unselective =
				    prefetch.filter_chunks.empty() ||
				    static_cast<double>(filter_bytes) / group_span > FIRST_GROUP_PREFETCH_MAXIMUM_FILTER_SCAN;
			}
		} else {
			filters_look_unselective =
			    static_cast<double>(local.row_groups_with_matches) / static_cast<double>(local.row_groups_executed) >
			    PREFETCH_FILTER_MINIMUM_MATCH_RATIO;
		}
	}
	auto *groups = global.log_enabled ? &local.prefetch_groups : nullptr;
	ReadHeadRegistration registration(prefetch.accepted_column_gap);
	if (bind_data.options.prefetch_whole_group ||
	    ((!has_filters || filters_look_unselective) && scan_share > WHOLE_GROUP_PREFETCH_MINIMUM_SCAN && !page_index)) {
		// asked for explicitly, also with a page index: the columns read the pages they need from the one head
		local.strategy = ParquetPrefetchStrategy::WHOLE_GROUP;
		registration.heads.push_back({group_start, group_end});
		for (auto &chunk : row_group.columns) {
			string name;
			for (auto &part : chunk.meta_data.path_in_schema) {
				name += (name.empty() ? "" : ".") + string(part);
			}
			registration.requested.push_back({std::move(name), ColumnChunkFileOffset(chunk)});
		}
		registration.FinishBatch(row_group, groups);
	} else {
		const bool lazy = !global.reader_filters.empty() && !filters_look_unselective;
		if (page_index) {
			local.strategy = lazy ? ParquetPrefetchStrategy::PREFETCH_FILTERS_PAGES
			                      : ParquetPrefetchStrategy::COLUMN_WISE_EAGER_PAGES;
		} else {
			local.strategy =
			    lazy ? ParquetPrefetchStrategy::PREFETCH_FILTERS : ParquetPrefetchStrategy::COLUMN_WISE_EAGER;
		}
		auto &file = *global.file;
		// with a page index, a column the reader reads page by page registers the bytes in front of its first page
		// and the pages the page index keeps: adjacent ones are coalesced
		auto register_pages = [&](const ParquetColumnSchema &leaf) -> std::optional<idx_t> {
			// the leaves of a column that is not repeated, as the column readers read them
			if (!page_index || leaf.max_repeat != 0) {
				return std::nullopt;
			}
			const auto chunk = leaf.column_index;
			auto entry = plan->offset_indexes.find(chunk);
			if (entry == plan->offset_indexes.end() || entry->second.empty()) {
				return std::nullopt;
			}
			auto &locations = entry->second;
			const auto chunk_start = chunk_ranges[chunk].first;
			const auto chunk_end = chunk_start + chunk_ranges[chunk].second;
			const auto chunk_rows =
			    static_cast<idx_t>(std::max<int64_t>(row_group.columns[chunk].meta_data.num_values, 0));
			std::optional<idx_t> first;
			auto add = [&](idx_t start, idx_t end) {
				end = std::min(end, chunk_end);
				if (start >= end) {
					return;
				}
				registration.Register(start, end - start);
				first = first ? std::min(*first, start) : start;
			};
			vector<bool> page_needed(locations.size(), false);
			for (idx_t page_idx = 0; page_idx < locations.size(); page_idx++) {
				const auto begin = locations[page_idx].first_row_index;
				const auto end = begin + PageRowCount(locations, page_idx, chunk_rows);
				for (auto &range : plan->row_ranges) {
					if (range.begin < end && begin < range.end) {
						page_needed[page_idx] = true;
						break;
					}
				}
			}
			// decided before the heads are read, as the reader would decide on a cold read of the chunk: once the
			// heads are read, the pages they hold are cached
			if (ShouldReadColumnChunkWhole(context, file.GetHandle(), chunk_start, chunk_ranges[chunk].second,
			                               locations, page_needed)) {
				return std::nullopt;
			}
			add(chunk_start, locations[0].offset);
			for (idx_t page_idx = 0; page_idx < locations.size(); page_idx++) {
				if (page_needed[page_idx]) {
					add(locations[page_idx].offset,
					    locations[page_idx].offset + locations[page_idx].compressed_page_size);
				}
			}
			return first ? first : std::optional<idx_t>(chunk_start);
		};
		auto register_column = [&](idx_t position) {
			const auto column_id = global.column_ids[position];
			if (TableFunction::IsVirtualColumn(column_id)) {
				return;
			}
			auto &schema = GetColumnSchema(file, column_id);
			vector<const ParquetColumnSchema *> leaves;
			GatherLeaves(schema, leaves);
			std::optional<idx_t> offset;
			for (auto leaf : leaves) {
				const auto chunk = leaf->column_index;
				if (chunk >= chunk_ranges.size()) {
					continue;
				}
				if (auto page_offset = register_pages(*leaf)) {
					offset = offset ? std::min(*offset, *page_offset) : *page_offset;
					continue;
				}
				registration.Register(chunk_ranges[chunk].first, chunk_ranges[chunk].second);
				const auto chunk_offset = ColumnChunkFileOffset(row_group.columns[chunk]);
				offset = offset ? std::min(*offset, chunk_offset) : chunk_offset;
			}
			if (offset) {
				registration.requested.push_back({schema.name, *offset});
			}
		};
		vector<bool> filter_position(global.column_ids.size(), false);
		if (lazy) {
			// the predicates in the order they are evaluated, a new batch after one that ruled out a whole vector
			vector<std::pair<idx_t, const vector<idx_t> *>> order;
			if (local.filters_created) {
				for (auto &filter : local.filters) {
					order.emplace_back(filter.index, &filter.positions);
				}
			} else {
				for (idx_t f = 0; f < global.reader_filters.size(); f++) {
					order.emplace_back(f, &global.reader_filters[f].positions);
				}
			}
			for (idx_t k = 0; k < order.size(); k++) {
				if (k > 0 && order[k - 1].first < local.eliminated_all.size() &&
				    local.eliminated_all[order[k - 1].first]) {
					registration.FinishBatch(row_group, groups);
				}
				for (auto position : *order[k].second) {
					if (!filter_position[position]) {
						filter_position[position] = true;
						register_column(position);
					}
				}
			}
			registration.FinishBatch(row_group, groups);
			local.filter_head_count = registration.heads.size();
			local.lazy_payload = true;
		}
		for (idx_t position = 0; position < global.column_ids.size(); position++) {
			if (!filter_position[position]) {
				register_column(position);
			}
		}
		registration.FinishBatch(row_group, groups);
	}
	auto heads = std::make_shared<ParquetReadHeads>();
	for (auto &head : registration.heads) {
		heads->heads.push_back(std::make_shared<ParquetReadHead>(head.start, head.end - head.start));
	}
	local.heads = std::move(heads);
}

//! Puts the reads of the bloom filters on the I/O pool together, as the C++ reader fetches them: a claimed row group
//! would otherwise wait for the read that holds its bloom filter while the others stay idle
void ScheduleBloomFilterReads(TableFunction::ScheduleIOInput &input, ParquetScanGlobalState &global) {
	if (!global.bloom_reads.enabled || global.bloom_reads_scheduled.exchange(true)) {
		return;
	}
	vector<std::shared_ptr<ParquetReadHead>> heads;
	{
		std::lock_guard<std::mutex> guard(global.bloom_reads.lock);
		for (auto &predicate : global.bloom_reads.planned) {
			for (auto &entry : predicate.second) {
				if (std::find(heads.begin(), heads.end(), entry.second) == heads.end()) {
					heads.push_back(entry.second);
				}
			}
		}
	}
	if (heads.size() <= 1) {
		// a single read is made by the row group that needs it first
		return;
	}
	auto file = global.file;
	for (auto &head : heads) {
		if (file->GetHandle().GetCacheState(head->offset, head->size).fully_cached) {
			continue;
		}
		input.AddTask([head, file]() { head->Fetch(file->GetHandle(), file->GetFileSize(), 0); }, head->size);
	}
}

//! Reads the read heads of the claimed row group ahead of its scan: on the I/O pool, or right here for the bytes the
//! external file cache holds already
void ParquetScanScheduleIO(TableFunction::ScheduleIOInput &input) {
	auto &global = input.GetGlobalState<ParquetScanGlobalState>();
	auto &local = input.GetLocalState<ParquetScanLocalState>();
	if (local.rows_left == 0 || !global.prefetch.enabled) {
		return;
	}
	ScheduleBloomFilterReads(input, global);
	PlanReadHeads(input.GetContext(), input.GetBindData<ParquetScanBindData>(), global, local);
	if (!local.heads) {
		return;
	}
	auto file = global.file;
	// when the predicates look selective, the other columns are read only once they keep a row
	const auto ahead = local.lazy_payload ? local.filter_head_count : local.heads->heads.size();
	for (idx_t h = 0; h < ahead; h++) {
		auto &head = local.heads->heads[h];
		auto &handle = file->GetHandle();
		if (handle.GetCacheState(head->offset, head->size).fully_cached) {
			head->Fetch(handle, file->GetFileSize(), 0);
			input.AddResidentSize(head->size);
			continue;
		}
		input.AddTask([head, file]() { head->Fetch(file->GetHandle(), file->GetFileSize(), 0); }, head->size);
	}
}

void ParquetScanClaimBatch(TableFunction::ClaimBatchInput &input) {
	auto &global = input.GetGlobalState<ParquetScanGlobalState>();
	auto &local = input.GetLocalState<ParquetScanLocalState>();
	FinishRowGroup(input.GetContext(), global, local);
	auto &row_groups = global.file->GetFileMetadata().row_groups;
	while (true) {
		auto row_group = global.next_row_group.fetch_add(1);
		if (row_group >= row_groups.size()) {
			input.SetClaimed(false);
			return;
		}
		auto num_rows = row_groups[row_group].num_rows;
		if (num_rows < 0) {
			Throw<cxx::InvalidInputException>("Failed to read file \"%s\": metadata is corrupt. Row group has invalid "
			                                  "number of rows (%lld)",
			                                  global.file->GetPath(), static_cast<long long>(num_rows));
		}
		if (num_rows == 0) {
			continue;
		}
		const ParquetRowGroupPlan *plan = nullptr;
		if (global.predicates) {
			// only the statistics, which are in memory, are checked while the claim holds the scan's lock
			local.claimed_plan =
			    PlanParquetRowGroup(input.GetContext(), *global.file, input.GetBindData<ParquetScanBindData>().options,
			                        *global.predicates, row_group, global.row_group_first_row[row_group]);
			plan = &local.claimed_plan;
		}
		if (plan && plan->skip) {
			if (global.log_enabled) {
				LogScanEvent(input.GetContext(), "SkipRowGroup",
				             {{"file", global.file->GetPath()}, {"row_group_id", std::to_string(row_group)}});
			}
			global.rows_read += static_cast<idx_t>(num_rows);
			continue;
		}
		local.row_group = row_group;
		local.rows_left = static_cast<idx_t>(num_rows);
		local.row_in_group = 0;
		local.begin_row_group = true;
		local.row_group_plan = plan;
		local.row_range = 0;
		local.heads.reset();
		local.heads_planned = false;
		input.SetClaimed(true);
		return;
	}
}

//! Rows produced without reading a column chunk come from the row count of the row group alone. Every column chunk
//! has a value (or NULL) per row, so a row group cannot have more rows than its chunks have values
void ValidateRowGroupRowCount(const string &path, const duckdb_parquet::RowGroup &group) {
	for (auto &column : group.columns) {
		if (!column.__isset.meta_data) {
			// only the metadata of an encrypted column is not part of the footer
			if (!column.__isset.encrypted_column_metadata) {
				Throw<cxx::InvalidInputException>("Failed to read file \"%s\": column chunk is missing its metadata",
				                                  path);
			}
			continue;
		}
		if (column.meta_data.num_values < group.num_rows) {
			Throw<cxx::DataCorruptionException>(
			    "Failed to read file \"%s\": metadata is corrupt. Column has %lld values but row group has %lld rows",
			    path, static_cast<long long>(column.meta_data.num_values), static_cast<long long>(group.num_rows));
		}
	}
}

idx_t TakeBytesRead(ParquetScanLocalState &local) {
	idx_t bytes_read = 0;
	for (auto &reader : local.readers) {
		if (reader) {
			bytes_read += reader->TakeBytesRead();
		}
	}
	return bytes_read;
}

//! Skips the rows column i still has to skip: jumping over the pages that hold them where the page index allows it,
//! reading them otherwise
void FlushReaderSkip(ColumnReadContext &read_context, ParquetScanLocalState &local, idx_t i) {
	auto &reader = local.readers[i];
	if (!reader || i >= local.pending_skip.size()) {
		return;
	}
	auto remaining = local.pending_skip[i];
	local.pending_skip[i] = 0;
	while (remaining > 0) {
		remaining -= reader->SkipPages(read_context, remaining);
		if (remaining == 0) {
			break;
		}
		const auto read_now = std::min(remaining, std::min<idx_t>(reader->PageRowsAvailable(), STANDARD_VECTOR_SIZE));
		local.scratch->Clear();
		auto vector = local.scratch->GetVector(i);
		auto rows_read = reader->ReadRows(read_context, read_now, vector);
		if (rows_read != read_now) {
			Throw<cxx::InvalidInputException>("Mismatch in parquet read, expected %llu rows, got %llu",
			                                  static_cast<unsigned long long>(read_now),
			                                  static_cast<unsigned long long>(rows_read));
		}
		remaining -= read_now;
	}
}

//! Skips the next count rows of the claimed row group in column i, once the column is read again
void SkipReaderRows(ColumnReadContext &, ParquetScanLocalState &local, idx_t i, idx_t count) {
	if (!local.readers[i]) {
		return;
	}
	if (local.pending_skip.size() != local.readers.size()) {
		local.pending_skip.assign(local.readers.size(), 0);
	}
	local.pending_skip[i] += count;
}

//! Skips the next count rows of the claimed row group in every column
void SkipRows(ColumnReadContext &read_context, ParquetScanLocalState &local, idx_t count) {
	for (idx_t i = 0; i < local.readers.size(); i++) {
		SkipReaderRows(read_context, local, i, count);
	}
}

//! Completes the plan of the claimed row group with what is read from the file, and logs and counts it. Returns
//! whether the row group is still to be read.
bool BeginClaimedRowGroup(TableFunction::ExecInput &input, ParquetScanGlobalState &global,
                          ParquetScanLocalState &local) {
	if (!local.heads_planned) {
		// not read ahead: the heads are read as the columns need them
		PlanReadHeads(input.GetContext(), input.GetBindData<ParquetScanBindData>(), global, local);
	}
	auto *plan = local.row_group_plan ? &local.claimed_plan : nullptr;
	auto &path = global.file->GetPath();
	if (global.log_enabled && plan && plan->rows_skipped_by_pages) {
		LogScanEvent(input.GetContext(), "SkipPages",
		             {{"file", path},
		              {"row_group_id", std::to_string(local.row_group)},
		              {"rows_skipped", std::to_string(*plan->rows_skipped_by_pages)},
		              {"rows_total", std::to_string(local.rows_left)}});
	}
	bool skip = plan && plan->skip;
	if (global.log_enabled) {
		LogScanEvent(input.GetContext(), skip ? "SkipRowGroup" : "ReadRowGroup",
		             {{"file", path}, {"row_group_id", std::to_string(local.row_group)}});
	}
	// a row group claimed ahead of its scan may predate the current value of a dynamic filter
	skip = skip || (plan && PredicatesRuleOut(input.GetContext(), *global.file,
	                                          input.GetBindData<ParquetScanBindData>().options, *global.predicates,
	                                          local.row_group, global.row_group_first_row[local.row_group]));
	if (skip) {
		local.heads.reset();
		global.rows_read += local.rows_left;
		local.rows_left = 0;
		local.begin_row_group = false;
		local.row_group_plan = nullptr;
		return false;
	}
	local.row_group_plan = plan && plan->page_index_active ? plan : nullptr;
	global.row_groups_scanned_unreported++;
	local.row_group_open = true;
	local.filter_columns_read.assign(global.column_ids.size(), false);
	if (local.eliminated_all.size() != global.reader_filters.size()) {
		local.eliminated_all.assign(global.reader_filters.size(), false);
	}
	return true;
}

//! Writes the byte length of each string of `strings` to `lengths`, a BIGINT vector
void WriteLengths(const cxx::Vector &strings, idx_t count, cxx::Vector &lengths) {
	auto view = strings.GetView();
	auto source = view.Data<blob_t>();
	lengths.SetSize(count);
	auto data = lengths.GetDataMutable<int64_t>();
	for (idx_t row = 0; row < count; row++) {
		auto index = view.SelAt(row);
		if (!view.RowIsValid(index)) {
			lengths.SetNull(row);
			continue;
		}
		data[row] = static_cast<int64_t>(source[index].size());
	}
}

//! The rows of the next vector of the claimed row group, after skipping the rows the page index ruled out: 0 when the
//! row group is done
idx_t NextVectorRows(ColumnReadContext &read_context, ParquetScanGlobalState &global, ParquetScanLocalState &local,
                     cxx::DataChunk &chunk) {
	auto count = std::min<idx_t>(local.rows_left, std::min<idx_t>(chunk.GetCapacity(), STANDARD_VECTOR_SIZE));
	if (local.row_group_plan) {
		// only the rows of the pages the page index did not rule out are produced
		auto &ranges = local.row_group_plan->row_ranges;
		while (local.row_range < ranges.size() && ranges[local.row_range].end <= local.row_in_group) {
			local.row_range++;
		}
		idx_t skip = local.rows_left;
		if (local.row_range < ranges.size()) {
			auto begin = ranges[local.row_range].begin;
			skip = std::min(local.rows_left, begin > local.row_in_group ? begin - local.row_in_group : 0);
		}
		if (skip > 0) {
			SkipRows(read_context, local, skip);
			local.rows_left -= skip;
			local.row_in_group += skip;
			global.rows_read += skip;
			global.bytes_scanned_unreported += TakeBytesRead(local);
		}
		if (local.rows_left == 0) {
			return 0;
		}
		// stay within the range, so that no page that was ruled out is read
		count = std::min(count, ranges[local.row_range].end - local.row_in_group);
	}
	return count;
}

//! Reads (or produces, for a virtual column) column i of the next count rows into the output chunk
void ProduceColumn(TableFunction::ExecInput &input, ParquetScanGlobalState &global, ParquetScanLocalState &local,
                   ColumnReadContext &read_context, cxx::DataChunk &chunk, idx_t i, idx_t count, idx_t &bytes_read) {
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	local.produced[i] = true;
	auto vector = chunk.GetVector(i);
	auto &reader = local.readers[i];
	if (reader) {
		FlushReaderSkip(read_context, local, i);
		const bool lengths = local.strings && bind_data.IsLengthColumn(global.column_ids[i]);
		std::optional<cxx::Vector> strings;
		if (lengths) {
			strings.emplace(local.strings->GetVector(i));
		}
		auto rows_read = reader->ReadRows(read_context, count, strings ? *strings : vector);
		if (rows_read != count) {
			Throw<cxx::InvalidInputException>("Mismatch in parquet read for column %llu, expected %llu rows, got %llu",
			                                  static_cast<unsigned long long>(global.column_ids[i]),
			                                  static_cast<unsigned long long>(count),
			                                  static_cast<unsigned long long>(rows_read));
		}
		if (lengths) {
			WriteLengths(*strings, count, vector);
		}
		bytes_read += reader->TakeBytesRead();
		return;
	}
	const auto column_id = global.column_ids[i];
	if (!TableFunction::IsCustomVirtualColumn(column_id) &&
	    TableFunction::GetVirtualColumn(column_id) == TableFunction::VirtualColumn::EMPTY) {
		// as the multi-file reader produces it: a NULL for every row
		auto &factory = input.GetContext().GetFactory();
		vector.MakeConstant(Value::CreateNull(factory, vector.GetLogicalType()), count);
		return;
	}
	vector.SetSize(count);
	if (TableFunction::IsCustomVirtualColumn(column_id)) {
		// the only custom virtual column is file_row_group_number
		auto data = vector.GetDataMutable<uint64_t>();
		for (idx_t row = 0; row < count; row++) {
			data[row] = local.row_group;
		}
		return;
	}
	if (TableFunction::GetVirtualColumn(column_id) == TableFunction::VirtualColumn::FILE_ROW_NUMBER) {
		auto data = vector.GetDataMutable<int64_t>();
		const auto first = global.row_group_first_row[local.row_group] + local.row_in_group;
		for (idx_t row = 0; row < count; row++) {
			data[row] = static_cast<int64_t>(first + row);
		}
	}
}

//! Creates the executors of the predicates the scan took over, on the columns of the output chunk
void CreateReaderFilters(TableFunction::ExecInput &input, ParquetScanGlobalState &global, ParquetScanLocalState &local,
                         cxx::DataChunk &chunk) {
	local.filters_created = true;
	local.produced.assign(local.readers.size(), false);
	if (global.reader_filters.empty()) {
		return;
	}
	vector<LogicalType> types;
	for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
		types.push_back(chunk.GetVector(i).GetLogicalType());
	}
	auto &factory = input.GetContext().GetFactory();
	for (idx_t f = 0; f < global.reader_filters.size(); f++) {
		auto &filter = global.reader_filters[f];
		std::optional<cxx::ExpressionExecutor> executor;
		if (filter.taken_over) {
			executor = cxx::ExpressionExecutor::Create(factory, filter.expression, types);
		}
		local.filters.push_back({std::move(executor), f, filter.positions});
	}
	local.selection.resize(STANDARD_VECTOR_SIZE);
}

void ParquetScanExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<ParquetScanGlobalState>();
	auto &local = input.GetLocalState<ParquetScanLocalState>();
	auto chunk = input.GetOutputChunk();
	if (local.rows_left == 0) {
		// the claimed row group is done
		chunk.GetVector(0).SetSize(0);
		return;
	}
	auto &row_group = global.file->GetFileMetadata().row_groups[local.row_group];
	if (local.begin_row_group && !BeginClaimedRowGroup(input, global, local)) {
		// the bloom filters ruled the row group out: the batch ends, and the next one is claimed
		chunk.GetVector(0).SetSize(0);
		return;
	}
	if (local.begin_row_group) {
		// the schema is checked against the column chunks of the first row group: the others must have the same chunks
		auto &row_groups = global.file->GetFileMetadata().row_groups;
		const auto expected_column_count = row_groups[0].columns.size();
		if (row_group.columns.size() != expected_column_count) {
			Throw<cxx::DataCorruptionException>(
			    "Failed to read file \"%s\": Parquet row group %llu column count mismatch (expected %llu, found %llu)",
			    input.GetBindData<ParquetScanBindData>().path, static_cast<unsigned long long>(local.row_group),
			    static_cast<unsigned long long>(expected_column_count),
			    static_cast<unsigned long long>(row_group.columns.size()));
		}
		bool reads_a_column = false;
		// the rows a column skipped at the end of the previous row group are never read
		local.pending_skip.assign(local.readers.size(), 0);
		for (auto &reader : local.readers) {
			if (reader) {
				reader->BeginRowGroup(row_group);
				reads_a_column = true;
				if (local.row_group_plan) {
					reader->SetOffsetIndexes(local.row_group_plan->offset_indexes, local.row_group_plan->row_ranges);
				}
			}
		}
		if (!reads_a_column) {
			// nothing else compares the row count with the contents of the row group
			ValidateRowGroupRowCount(input.GetBindData<ParquetScanBindData>().path, row_group);
		}
		local.begin_row_group = false;
	}
	ColumnReadContext read_context {input.GetContext(), local.decompressor, local.heads};
	auto count = NextVectorRows(read_context, global, local, chunk);
	if (count == 0) {
		FinishRowGroup(input.GetContext(), global, local);
		chunk.GetVector(0).SetSize(0);
		return;
	}
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	if (!local.filters_created) {
		CreateReaderFilters(input, global, local, chunk);
	}
	while (true) {
		idx_t bytes_read = 0;
		if (local.strings) {
			local.strings->Clear();
		}
		std::fill(local.produced.begin(), local.produced.end(), false);
		// the predicates the scan took over first, each on the columns it reads, the other columns once a row is kept
		idx_t kept = count;
		const bool filtered = !local.filters.empty();
		for (idx_t f = 0; f < local.filters.size() && kept > 0; f++) {
			auto &filter = local.filters[f];
			for (auto position : filter.positions) {
				if (!local.produced[position]) {
					ProduceColumn(input, global, local, read_context, chunk, position, count, bytes_read);
				}
				local.filter_columns_read[position] = true;
			}
			if (!filter.executor) {
				continue;
			}
			const bool first_evaluated = kept == count;
			kept = filter.executor->Select(chunk, first_evaluated ? nullptr : local.selection.data(), kept,
			                               local.selection.data());
			if (kept == 0) {
				local.eliminated_all[filter.index] = true;
			}
		}
		if (filtered) {
			local.filter_ran = true;
			local.had_match = local.had_match || kept > 0;
		}
		if (kept > 0) {
			for (idx_t i = 0; i < local.readers.size(); i++) {
				if (!local.produced[i]) {
					ProduceColumn(input, global, local, read_context, chunk, i, count, bytes_read);
				}
			}
		} else {
			// no row of the vector passes: its other columns are skipped rather than read
			for (idx_t i = 0; i < local.readers.size(); i++) {
				if (!local.produced[i]) {
					SkipReaderRows(read_context, local, i, count);
				}
			}
			bytes_read += TakeBytesRead(local);
		}
		local.rows_left -= count;
		local.row_in_group += count;
		// the progress counts the rows in steps, and the bytes as pages are read
		local.rows_unreported += count;
		if (bytes_read > 0) {
			global.bytes_scanned_unreported += bytes_read;
		}
		if (local.rows_left == 0 || local.rows_unreported >= PROGRESS_ROWS) {
			global.rows_read += local.rows_unreported;
			local.rows_unreported = 0;
		}
		if (local.rows_left == 0) {
			// the column readers hold on to the heads they read from until the next row group begins
			local.heads.reset();
			FinishRowGroup(input.GetContext(), global, local);
		}
		if (kept == count) {
			return;
		}
		if (kept > 0) {
			chunk.Slice(local.selection.data(), kept);
			return;
		}
		// an empty chunk ends the batch: go on with the next vector of the row group, if there is one
		chunk.Clear();
		if (local.rows_left == 0) {
			chunk.GetVector(0).SetSize(0);
			return;
		}
		count = NextVectorRows(read_context, global, local, chunk);
		if (count == 0) {
			FinishRowGroup(input.GetContext(), global, local);
			chunk.GetVector(0).SetSize(0);
			return;
		}
	}
}

void ParquetScanProgress(TableFunction::ProgressInput &input) {
	auto global = input.TryGetGlobalState<ParquetScanGlobalState>();
	if (!global || global->total_rows == 0) {
		input.SetProgress(0);
		return;
	}
	input.SetProgress(
	    std::min(1.0, static_cast<double>(global->rows_read.load()) / static_cast<double>(global->total_rows)));
}

void ParquetScanMetrics(TableFunction::MetricsInput &input) {
	auto global = input.GetGlobalState<ParquetScanGlobalState>();
	if (!global) {
		return;
	}
	input.SetMetric("operator.row_groups_scanned", global->row_groups_scanned_unreported.exchange(0));
	input.SetMetric("operator.total_row_groups_to_scan", global->file->GetFileMetadata().row_groups.size());
	input.SetMetric("operator.bytes_scanned", global->bytes_scanned_unreported.exchange(0));
}

//! The field id of a column, or of the element it is the only child of
std::optional<int32_t> GetFieldId(const FileMetaData &metadata, const ParquetColumnSchema &schema) {
	if (schema.schema_index && *schema.schema_index < metadata.schema.size()) {
		auto &element = metadata.schema[*schema.schema_index];
		if (element.__isset.field_id) {
			return element.field_id;
		}
	}
	if (schema.parent_schema_index && *schema.parent_schema_index < metadata.schema.size()) {
		auto &parent = metadata.schema[*schema.parent_schema_index];
		if (parent.__isset.field_id) {
			return parent.field_id;
		}
	}
	return std::nullopt;
}

void SetFieldIds(TableFunction::GetBindInfoInput &input, Factory &factory, const FileMetaData &metadata,
                 idx_t column_index, const ParquetColumnSchema &schema, vector<idx_t> &path) {
	if (auto field_id = GetFieldId(metadata, schema)) {
		input.SetColumnIdentifier(column_index, path, Value::Create(factory, *field_id));
	}
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN) {
		return;
	}
	if (schema.TypeId() == LogicalTypeId::MAP) {
		// the keys and the values are addressed by 0 and 1, the entry holding them is not addressed
		auto &key_value = schema.children[0];
		for (idx_t i = 0; i < key_value.children.size(); i++) {
			path.push_back(i);
			SetFieldIds(input, factory, metadata, column_index, key_value.children[i], path);
			path.pop_back();
		}
		return;
	}
	for (idx_t i = 0; i < schema.children.size(); i++) {
		path.push_back(i);
		SetFieldIds(input, factory, metadata, column_index, schema.children[i], path);
		path.pop_back();
	}
}

//! Maps the columns of the file by their field ids when the scan asks for that
void ParquetScanGetBindInfo(TableFunction::GetBindInfoInput &input) {
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &factory = input.GetContext().GetFactory();
	auto &metadata = bind_data.file->GetFileMetadata();
	auto &columns = bind_data.file->GetRootSchema().children;
	vector<idx_t> path;
	for (idx_t i = 0; i < columns.size(); i++) {
		SetFieldIds(input, factory, metadata, i, columns[i], path);
	}
}

//===--------------------------------------------------------------------===//
// Statistics
//===--------------------------------------------------------------------===//
//! A file whose row groups are partitions of a scan, kept alive for as long as the engine keeps their data
struct ParquetPartitionFile {
	ParquetPartitionFile(std::shared_ptr<ParquetFile> file_p, ParquetOptions options_p)
	    : file(std::move(file_p)), options(std::move(options_p)) {
	}

	std::shared_ptr<ParquetFile> file;
	ParquetOptions options;
	//! The first row of every row group, within the file
	vector<idx_t> row_group_first_row;
};

//! A row group of a file, as a partition of a scan
struct ParquetPartitionData {
	std::shared_ptr<const ParquetPartitionFile> file;
	idx_t row_group;
};

//! Whether the bounds of a column in a row group are values the row group holds, as the C++ reader decides it
bool MinMaxIsExact(const ParquetColumnSchema &schema, const duckdb_parquet::RowGroup &row_group,
                   const ParquetOptions &options) {
	// row_group.columns is indexed by leaf column, so only leaf columns map to a column chunk
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN || !schema.children.empty() ||
	    schema.column_index >= row_group.columns.size()) {
		return false;
	}
	auto &column_chunk = row_group.columns[schema.column_index];
	if (!column_chunk.__isset.meta_data || !column_chunk.meta_data.__isset.statistics) {
		return false;
	}
	auto &stats = column_chunk.meta_data.statistics;
	if (!stats.__isset.is_min_value_exact || !stats.__isset.is_max_value_exact) {
		return false;
	}
	const auto type_id = schema.TypeId();
	const bool is_floating_point = type_id == LogicalTypeId::FLOAT || type_id == LogicalTypeId::DOUBLE;
	if (is_floating_point && options.can_have_nan && !stats.__isset.nan_count) {
		// the max is replaced by NaN as an upper bound, as the stored max leaves out NaN values
		return false;
	}
	return stats.is_min_value_exact && stats.is_max_value_exact;
}

bool IsFileRowNumber(idx_t column_index) {
	return TableFunction::IsVirtualColumn(column_index) &&
	       TableFunction::GetVirtualColumn(column_index) == TableFunction::VirtualColumn::FILE_ROW_NUMBER;
}

//! The statistics of a column of the file, or of a row group of it when the engine asks about a partition
void ParquetScanStats(TableFunction::StatsInput &input) {
	auto &factory = input.GetContext().GetFactory();
	const auto column_index = input.GetColumnIndex();
	auto result = input.GetResultStats();
	if (auto partition = input.GetPartitionData<ParquetPartitionData>()) {
		auto &file = *partition->file;
		auto &row_group = file.file->GetFileMetadata().row_groups[partition->row_group];
		auto first_row = file.row_group_first_row[partition->row_group];
		if (IsFileRowNumber(column_index)) {
			auto num_rows = row_group.num_rows < 0 ? 0 : static_cast<idx_t>(row_group.num_rows);
			result.Assign(GetRowNumberStats(factory, first_row, first_row + num_rows));
			input.SetMinMaxExact(true);
			return;
		}
		if (TableFunction::IsVirtualColumn(column_index)) {
			return;
		}
		auto &schema = GetColumnSchema(*file.file, column_index);
		auto stats = GetRowGroupColumnStats(factory, schema, row_group, file.options);
		if (!stats) {
			return;
		}
		result.Assign(ToStats(factory, schema, *stats));
		input.SetMinMaxExact(!stats->empty && MinMaxIsExact(schema, row_group, file.options));
		return;
	}
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &file = *bind_data.file;
	if (IsFileRowNumber(column_index)) {
		result.Assign(GetRowNumberStats(factory, 0, bind_data.row_count));
		return;
	}
	if (TableFunction::IsVirtualColumn(column_index)) {
		return;
	}
	auto &stats = bind_data.column_stats->Get(column_index, [&]() {
		return GetFileColumnStats(factory, GetColumnSchema(file, column_index), file.GetFileMetadata(),
		                          bind_data.options);
	});
	if (stats) {
		result.Assign(*stats);
	}
}

//! Whether the columns of a file are those of the bound file, by position: the statistics of its row groups then
//! describe the columns of the scan
bool HasSameColumns(const ParquetFile &file, const ParquetFile &bound_file) {
	auto &columns = file.GetRootSchema().children;
	auto &bound_columns = bound_file.GetRootSchema().children;
	if (columns.size() != bound_columns.size()) {
		return false;
	}
	for (idx_t i = 0; i < columns.size(); i++) {
		if (columns[i].name != bound_columns[i].name || !(columns[i].GetType() == bound_columns[i].GetType())) {
			return false;
		}
	}
	return true;
}

//! The row groups of a file as partitions: of the bound file, or of another file of the scan whose metadata is cached
void ParquetScanPartitionStats(TableFunction::PartitionStatsInput &input) {
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &context = input.GetContext();
	std::optional<Value> file_value;
	try {
		file_value = input.GetFile();
	} catch (const cxx::InvalidInputException &) {
		// a direct call of the single-file function: it describes the bound file
	}
	std::shared_ptr<ParquetFile> file;
	if (!file_value || cxx::GetFilePath(*file_value) == bind_data.path) {
		file = bind_data.file;
	} else {
		auto metadata = ParquetFile::GetCachedMetadata(context, *file_value, bind_data.options);
		if (!metadata) {
			// the file would have to be read to tell
			return;
		}
		file = std::make_shared<ParquetFile>(context, cxx::GetFilePath(*file_value), bind_data.options,
		                                     std::move(metadata));
	}
	auto partition_file = std::make_shared<ParquetPartitionFile>(file, bind_data.options);
	auto &row_groups = file->GetFileMetadata().row_groups;
	idx_t first_row = 0;
	for (auto &row_group : row_groups) {
		if (row_group.num_rows < 0) {
			// a corrupt row count is reported by the scan
			return;
		}
		partition_file->row_group_first_row.push_back(first_row);
		first_row += static_cast<idx_t>(row_group.num_rows);
	}
	// the column statistics of another file only describe the scan when its columns are those of the bound file
	const bool with_column_stats = file == bind_data.file || HasSameColumns(*file, *bind_data.file);
	std::shared_ptr<const ParquetPartitionFile> shared_file = std::move(partition_file);
	for (idx_t i = 0; i < row_groups.size(); i++) {
		input.AddPartition(static_cast<idx_t>(row_groups[i].num_rows));
		if (with_column_stats) {
			input.SetPartitionData<ParquetPartitionData>(ParquetPartitionData {shared_file, i});
		}
	}
}

TableFunction CreateSingleFileFunction(Factory &factory) {
	auto function = TableFunction::Create(factory);
	function.SetName("read_single_parquet_file");
	auto signature = function.GetSignature();
	signature.AddParameter("file", factory.CreateType(LogicalTypeId::ANY), cxx::FunctionParameterKind::POSITIONAL_ONLY);
	for (auto &parameter : NAMED_PARAMETERS) {
		auto type = factory.CreateType(parameter.type);
		// a value cannot have type ANY: an ANY option defaults to an untyped NULL
		auto null_type =
		    parameter.type == LogicalTypeId::ANY ? factory.ParseType("\"NULL\"") : factory.CreateType(parameter.type);
		signature.AddParameter(parameter.name, type, Value::CreateNull(factory, null_type),
		                       cxx::FunctionParameterKind::NAMED_ONLY);
	}
	function.SetBindCallback(ParquetScanBind)
	    .SetInitGlobalCallback(ParquetScanInitGlobal)
	    .SetInitLocalCallback(ParquetScanInitLocal)
	    .SetClaimBatchCallback(ParquetScanClaimBatch)
	    .SetScheduleIOCallback(ParquetScanScheduleIO)
	    .SetExecCallback(ParquetScanExec)
	    .SetProgressCallback(ParquetScanProgress)
	    .SetMetricsCallback(ParquetScanMetrics)
	    .SetGetBindInfoCallback(ParquetScanGetBindInfo)
	    .SetFilterPushdownCallback(ParquetScanFilterPushdown)
	    .SetMultiColumnFilterCallback(ParquetScanMultiColumnFilter)
	    .SetStatsCallback(ParquetScanStats)
	    .SetPartitionStatsCallback(ParquetScanPartitionStats)
	    .SetProjectionExpressionCallback(ParquetScanProjectionExpression)
	    .SetProjectionPushdown(true)
	    .SetExpressionFilterPushdown(true)
	    .SetLateMaterialization(true)
	    .AddVirtualColumn(TableFunction::VirtualColumn::FILE_ROW_NUMBER)
	    .AddVirtualColumn(TableFunction::VirtualColumn::EMPTY)
	    .AddCustomVirtualColumn(FILE_ROW_GROUP_NUMBER_ID, "file_row_group_number",
	                            factory.CreateType(LogicalTypeId::UBIGINT));
	return function;
}

} // namespace

void RegisterParquetScan(Extension &extension, Factory &factory) {
	auto single = CreateSingleFileFunction(factory);
	for (auto name : {"read_parquet", "parquet_scan"}) {
		auto multi = MultiFileFunction::Create(factory);
		multi.SetName(name).SetSingleFileFunction(single).SetReaderType("Parquet").SetFileExtension("parquet");
		extension.Register(multi);
	}
	// the single-file reader the multi-file functions above are built on
	extension.Register(single);
}

} // namespace parquet_v2
} // namespace duckdb
