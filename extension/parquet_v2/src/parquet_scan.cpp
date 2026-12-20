#include "parquet_scan.hpp"

#include "parquet_crypto.hpp"
#include "parquet_reader.hpp"

#include <atomic>

namespace duckdb {
namespace parquet_v2 {

using cxx::MultiFileFunction;
using cxx::TableFunction;

namespace {

//===--------------------------------------------------------------------===//
// Bind
//===--------------------------------------------------------------------===//
//! The file a call reads, and how
struct ParquetScanBindData {
	explicit ParquetScanBindData(Context &context) : options(context) {
	}

	ParquetOptions options;
	string path;
	std::shared_ptr<ParquetFile> file;
	idx_t row_count = 0;
};

//! The named parameters of a scan, as the multi-file reader passes them to every file it reads
struct NamedParameter {
	const char *name;
	LogicalTypeId type;
};

constexpr NamedParameter NAMED_PARAMETERS[] = {
    {"binary_as_string", LogicalTypeId::BOOLEAN}, {"debug_use_openssl", LogicalTypeId::BOOLEAN},
    {"compression", LogicalTypeId::VARCHAR},      {"explicit_cardinality", LogicalTypeId::UBIGINT},
    {"encryption_config", LogicalTypeId::ANY},    {"parquet_version", LogicalTypeId::VARCHAR},
    {"can_have_nan", LogicalTypeId::BOOLEAN},     {"prefetch_strategy", LogicalTypeId::VARCHAR},
    {"utf8_validation", LogicalTypeId::VARCHAR},  {"int96_as", LogicalTypeId::VARCHAR}};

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
	if (auto value = GetNamedArgument(input, "encryption_config")) {
		options.footer_key = ParseEncryptionConfig(input.GetContext(), *value);
	}
	if (auto value = GetNamedArgument(input, "prefetch_strategy")) {
		auto strategy = StringUtil::Lower(GetString(*value));
		if (strategy != "auto" && strategy != "whole_group") {
			Throw<cxx::BinderException>("Unrecognized prefetch_strategy '%s' (supported: 'auto', 'whole_group')",
			                            GetString(*value));
		}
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
struct ParquetScanGlobalState {
	ParquetScanGlobalState(std::shared_ptr<ParquetFile> file_p, vector<idx_t> column_ids_p,
	                       vector<idx_t> row_group_first_row_p, idx_t total_rows_p)
	    : file(std::move(file_p)), column_ids(std::move(column_ids_p)),
	      row_group_first_row(std::move(row_group_first_row_p)), total_rows(total_rows_p) {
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
};

struct ParquetScanLocalState {
	explicit ParquetScanLocalState(const string &path) : decompressor(path) {
	}

	//! The reader of each column of the output chunk, nullptr for a virtual column
	vector<unique_ptr<ColumnReader>> readers;
	PageDecompressor decompressor;
	//! The row group this thread claimed
	idx_t row_group = 0;
	idx_t rows_left = 0;
	idx_t row_in_group = 0;
	bool begin_row_group = false;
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
	input.SetGlobalState<ParquetScanGlobalState>(bind_data.file, std::move(column_ids), std::move(row_group_first_row),
	                                             first_row);
}

void ParquetScanInitLocal(TableFunction::InitLocalInput &input) {
	auto &bind_data = input.GetBindData<ParquetScanBindData>();
	auto &global = input.GetGlobalState<ParquetScanGlobalState>();
	ParquetScanLocalState state(bind_data.path);
	for (auto column_id : global.column_ids) {
		if (TableFunction::IsVirtualColumn(column_id)) {
			state.readers.push_back(nullptr);
			continue;
		}
		state.readers.push_back(CreateColumnReader(input.GetContext(), *global.file,
		                                           GetColumnSchema(*global.file, column_id), bind_data.options));
	}
	input.SetLocalState<ParquetScanLocalState>(std::move(state));
}

void ParquetScanClaimBatch(TableFunction::ClaimBatchInput &input) {
	auto &global = input.GetGlobalState<ParquetScanGlobalState>();
	auto &local = input.GetLocalState<ParquetScanLocalState>();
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
		local.row_group = row_group;
		local.rows_left = static_cast<idx_t>(num_rows);
		local.row_in_group = 0;
		local.begin_row_group = true;
		global.row_groups_scanned_unreported++;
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
		for (auto &reader : local.readers) {
			if (reader) {
				reader->BeginRowGroup(row_group);
				reads_a_column = true;
			}
		}
		if (!reads_a_column) {
			// nothing else compares the row count with the contents of the row group
			ValidateRowGroupRowCount(input.GetBindData<ParquetScanBindData>().path, row_group);
		}
		local.begin_row_group = false;
	}
	const auto count = std::min<idx_t>(local.rows_left, std::min<idx_t>(chunk.GetCapacity(), STANDARD_VECTOR_SIZE));
	ColumnReadContext read_context {input.GetContext(), local.decompressor};
	idx_t bytes_read = 0;
	for (idx_t i = 0; i < local.readers.size(); i++) {
		auto vector = chunk.GetVector(i);
		auto &reader = local.readers[i];
		if (reader) {
			auto rows_read = reader->ReadRows(read_context, count, vector);
			if (rows_read != count) {
				Throw<cxx::InvalidInputException>(
				    "Mismatch in parquet read for column %llu, expected %llu rows, got %llu",
				    static_cast<unsigned long long>(global.column_ids[i]), static_cast<unsigned long long>(count),
				    static_cast<unsigned long long>(rows_read));
			}
			bytes_read += reader->TakeBytesRead();
			continue;
		}
		vector.SetSize(count);
		const auto column_id = global.column_ids[i];
		if (TableFunction::IsCustomVirtualColumn(column_id)) {
			// the only custom virtual column is file_row_group_number
			auto data = vector.GetDataMutable<uint64_t>();
			for (idx_t row = 0; row < count; row++) {
				data[row] = local.row_group;
			}
			continue;
		}
		if (TableFunction::GetVirtualColumn(column_id) == TableFunction::VirtualColumn::FILE_ROW_NUMBER) {
			auto data = vector.GetDataMutable<int64_t>();
			const auto first = global.row_group_first_row[local.row_group] + local.row_in_group;
			for (idx_t row = 0; row < count; row++) {
				data[row] = static_cast<int64_t>(first + row);
			}
		}
	}
	local.rows_left -= count;
	local.row_in_group += count;
	global.rows_read += count;
	global.bytes_scanned_unreported += bytes_read;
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

//! The id of the file_row_group_number virtual column: the row group of the file a row is read from
constexpr idx_t FILE_ROW_GROUP_NUMBER_ID = TableFunction::CUSTOM_VIRTUAL_COLUMN_START;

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
	    .SetExecCallback(ParquetScanExec)
	    .SetProgressCallback(ParquetScanProgress)
	    .SetMetricsCallback(ParquetScanMetrics)
	    .SetGetBindInfoCallback(ParquetScanGetBindInfo)
	    .SetProjectionPushdown(true)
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
