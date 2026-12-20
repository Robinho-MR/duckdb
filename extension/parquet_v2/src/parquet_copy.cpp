#include "parquet_copy.hpp"

#include "parquet_crypto.hpp"
#include "writer/parquet_writer.hpp"
#include "writer/primitive_column_writer.hpp"

namespace duckdb {
namespace parquet_v2 {

using cxx::CopyFunction;
using writer::FieldID;
using writer::GeoParquetVersion;
using writer::ParquetVersion;
using writer::ParquetWriter;
using writer::ParquetWriterOptions;
using writer::PreparedRowGroup;
using writer::PrimitiveColumnWriter;
using writer::TimeStampIsAdjustedToUTC;
using writer::WriterCallbackScope;
using CompressionCodec = duckdb_parquet::CompressionCodec;
using std::pair;
using std::unordered_set;

namespace {

//! The bounds of the ZSTD compression level
constexpr int64_t ZSTD_MIN_LEVEL = -131072;
constexpr int64_t ZSTD_MAX_LEVEL = 22;
constexpr int64_t ZSTD_DEFAULT_LEVEL = 3;
//! The rows of a row group, unless the statement sets ROW_GROUP_SIZE
constexpr idx_t DEFAULT_ROW_GROUP_SIZE = 122880;

struct ParquetWriteBindData {
	vector<writer::LogicalType> sql_types;
	vector<string> column_names;
	CompressionCodec::type codec = CompressionCodec::SNAPPY;
	vector<pair<string, string>> kv_metadata;
	std::optional<string> footer_key;
	writer::optional_idx dictionary_size_limit;
	idx_t string_dictionary_page_size_limit = PrimitiveColumnWriter::MAX_UNCOMPRESSED_DICT_PAGE_SIZE;
	//! 0 when not set: the default then depends on whether the page index is written
	idx_t data_page_size_limit = 0;
	bool enable_bloom_filters = true;
	bool write_page_index = false;
	double bloom_filter_false_positive_ratio = 0.01;
	idx_t bloom_filter_fallback_size_threshold = writer::ParquetBloomFilter::DEFAULT_FALLBACK_SIZE_THRESHOLD;
	writer::ChildFieldIDs field_ids;
	int64_t compression_level = ZSTD_DEFAULT_LEVEL;
	vector<bool> not_null_columns;
	//! The SHREDDING type of VARIANT columns, by name
	vector<pair<string, string>> shredding_types;
	ParquetVersion parquet_version = ParquetVersion::V1;
	GeoParquetVersion geoparquet_version = GeoParquetVersion::V1;
	bool write_timestamp_as_int96 = false;
	TimeStampIsAdjustedToUTC timestamp_is_adjusted_to_utc = TimeStampIsAdjustedToUTC::AUTO;
};

struct ParquetWriteInitData {
	unique_ptr<ParquetWriter> writer;
};

struct ParquetWriteBatchData {
	unique_ptr<PreparedRowGroup> row_group;
};

//===--------------------------------------------------------------------===//
// Options
//===--------------------------------------------------------------------===//
string Upper(string str) {
	for (auto &c : str) {
		if (c >= 'a' && c <= 'z') {
			c = static_cast<char>(c - 'a' + 'A');
		}
	}
	return str;
}

string OptionText(const Value &value) {
	return value.ToText();
}

bool IsSpace(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

//! Parses a size such as "64MB" or "1GiB" as the engine's TryParseFormattedBytes, returning an error or ""
string TryParseFormattedBytes(const string &arg, idx_t &result) {
	idx_t idx = 0;
	while (idx < arg.size() && IsSpace(arg[idx])) {
		idx++;
	}
	const auto num_start = idx;
	while (idx < arg.size() && ((arg[idx] >= '0' && arg[idx] <= '9') || arg[idx] == '.' || arg[idx] == 'e' ||
	                            arg[idx] == 'E' || arg[idx] == '-')) {
		idx++;
	}
	if (idx == num_start) {
		return "Memory must have a number (e.g. 1GB)";
	}
	const auto number = arg.substr(num_start, idx - num_start);
	char *end = nullptr;
	errno = 0;
	const auto limit = std::strtod(number.c_str(), &end);
	if (!end || *end != '\0' || errno == ERANGE || std::isnan(limit) || std::isinf(limit)) {
		return "Invalid memory limit: '" + number + "'";
	}
	while (idx < arg.size() && IsSpace(arg[idx])) {
		idx++;
	}
	const auto unit_start = idx;
	while (idx < arg.size() && !IsSpace(arg[idx])) {
		idx++;
	}
	if (limit < 0) {
		return "Memory cannot be negative";
	}
	const auto unit = StringUtil::Lower(arg.substr(unit_start, idx - unit_start));
	uint64_t multiplier;
	if (unit == "byte" || unit == "bytes" || unit == "b") {
		multiplier = 1;
	} else if (unit == "kilobyte" || unit == "kilobytes" || unit == "kb" || unit == "k") {
		multiplier = 1000ULL;
	} else if (unit == "megabyte" || unit == "megabytes" || unit == "mb" || unit == "m") {
		multiplier = 1000ULL * 1000ULL;
	} else if (unit == "gigabyte" || unit == "gigabytes" || unit == "gb" || unit == "g") {
		multiplier = 1000ULL * 1000ULL * 1000ULL;
	} else if (unit == "terabyte" || unit == "terabytes" || unit == "tb" || unit == "t") {
		multiplier = 1000ULL * 1000ULL * 1000ULL * 1000ULL;
	} else if (unit == "kib") {
		multiplier = 1024ULL;
	} else if (unit == "mib") {
		multiplier = 1024ULL * 1024ULL;
	} else if (unit == "gib") {
		multiplier = 1024ULL * 1024ULL * 1024ULL;
	} else if (unit == "tib") {
		multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
	} else {
		return "Unknown unit for memory: '" + unit +
		       "' (expected: KB, MB, GB, TB for 1000^i units or KiB, MiB, GiB, TiB for 1024^i units)";
	}
	// integer values are multiplied exactly - going through a double loses precision above 2^53
	if (number.find_first_not_of("0123456789") == string::npos) {
		errno = 0;
		const auto integer_limit = std::strtoull(number.c_str(), nullptr, 10);
		if (errno == ERANGE ||
		    (integer_limit != 0 && multiplier > std::numeric_limits<uint64_t>::max() / integer_limit)) {
			return "Memory value out of range: value is too large";
		}
		result = integer_limit * multiplier;
		return string();
	}
	const auto bytes = limit * static_cast<double>(multiplier);
	if (!(bytes < 18446744073709551615.0)) {
		return "Memory value out of range: value is too large";
	}
	result = static_cast<idx_t>(bytes);
	return string();
}

idx_t ParseBytesArg(Factory &factory, const string &name, const Value &value) {
	if (value.IsNull()) {
		Throw<cxx::BinderException>("NULL is not supported as a valid option for COPY option \"%s\"", Upper(name));
	}
	bool valid = true;
	idx_t result = 0;
	if (value.GetLogicalType().GetTypeId() == LogicalTypeId::VARCHAR) {
		// as the engine's ParseMemoryLimit: negative, "null" and "none" mean unlimited, which is not a size
		const auto text = value.ToText();
		if (text.empty() || text[0] == '-' || text == "null" || text == "none") {
			valid = false;
		} else {
			const auto error = TryParseFormattedBytes(text, result);
			if (error == "Memory cannot be negative") {
				valid = false;
			} else if (!error.empty()) {
				Throw<cxx::InvalidInputException>("%s", error);
			}
		}
	} else {
		try {
			result = value.Cast(factory, factory.CreateType(LogicalTypeId::UBIGINT)).Get<uint64_t>();
		} catch (std::exception &) {
			Throw<cxx::BinderException>("Unable to parse bytes from \"%s\" for copy option \"%s\" ", value.ToText(),
			                            Upper(name));
		}
	}
	if (!valid || result == idx_t(-1)) {
		Throw<cxx::BinderException>("Copy option \"%s\" must be a valid size, not \"%s\"", Upper(name), value.ToText());
	}
	return result;
}

CompressionCodec::type ParseCodec(const string &option_name, const Value &value) {
	const auto codec = StringUtil::Lower(OptionText(value));
	if (codec == "uncompressed") {
		return CompressionCodec::UNCOMPRESSED;
	} else if (codec == "snappy") {
		return CompressionCodec::SNAPPY;
	} else if (codec == "gzip") {
		return CompressionCodec::GZIP;
	} else if (codec == "zstd") {
		return CompressionCodec::ZSTD;
	} else if (codec == "brotli") {
		return CompressionCodec::BROTLI;
	} else if (codec == "lz4" || codec == "lz4_raw") {
		// LZ4 is deprecated: arrow uses the two interchangeably
		return CompressionCodec::LZ4_RAW;
	}
	Throw<cxx::BinderException>(
	    "Expected \"%s\" argument to be any of [uncompressed, brotli, gzip, snappy, lz4, lz4_raw or zstd]",
	    option_name);
}

void ParquetWriteBind(CopyFunction::CopyToBindInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	ParquetWriteBindData bind_data;
	const auto column_count = input.GetColumnCount();
	for (idx_t i = 0; i < column_count; i++) {
		bind_data.column_names.push_back(input.GetColumnName(i));
		bind_data.sql_types.emplace_back(input.GetColumnType(i));
	}

	bool compression_level_set = false;
	for (idx_t option_idx = 0; option_idx < input.GetOptionCount(); option_idx++) {
		const auto option_name = StringUtil::Lower(input.GetOptionName(option_idx));
		const auto value = input.GetOptionValue(option_idx);
		if (option_name == "compression" || option_name == "codec") {
			bind_data.codec = ParseCodec(option_name, value);
		} else if (option_name == "field_ids") {
			if (value.GetLogicalType().GetTypeId() == LogicalTypeId::VARCHAR &&
			    StringUtil::CIEquals(value.ToText(), "auto")) {
				idx_t field_id = 0;
				FieldID::GenerateFieldIDs(factory, bind_data.field_ids, field_id, bind_data.column_names,
				                          bind_data.sql_types);
			} else {
				unordered_set<uint32_t> unique_field_ids;
				vector<pair<string, writer::LogicalType>> name_to_type;
				for (idx_t col_idx = 0; col_idx < column_count; col_idx++) {
					if (StringUtil::CIEquals(bind_data.column_names[col_idx], FieldID::DUCKDB_FIELD_ID)) {
						Throw<cxx::BinderException>("Cannot have a column named \"%s\" when writing FIELD_IDS",
						                            FieldID::DUCKDB_FIELD_ID);
					}
					name_to_type.emplace_back(bind_data.column_names[col_idx], bind_data.sql_types[col_idx]);
				}
				FieldID::GetFieldIDs(context, value, bind_data.field_ids, unique_field_ids, name_to_type);
			}
		} else if (option_name == "kv_metadata") {
			auto type = value.GetLogicalType();
			if (type.GetTypeId() != LogicalTypeId::STRUCT) {
				throw cxx::BinderException("Expected kv_metadata argument to be a STRUCT");
			}
			for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
				auto key = type.GetStructChildName(i);
				auto child = value.GetChild(i);
				if (child.IsNull()) {
					Throw<cxx::BinderException>("kv_metadata value for key \"%s\" cannot be NULL", key);
				}
				// a blob is written as its raw bytes, anything else as its text
				if (child.GetLogicalType().GetTypeId() == LogicalTypeId::BLOB) {
					bind_data.kv_metadata.emplace_back(key, string(static_cast<string_view>(child.Get<blob_t>())));
				} else {
					bind_data.kv_metadata.emplace_back(key, child.ToText());
				}
			}
		} else if (option_name == "encryption_config") {
			bind_data.footer_key = ParseEncryptionConfig(context, value);
		} else if (option_name == "dictionary_compression_ratio_threshold" || option_name == "debug_use_openssl" ||
		           option_name == "chunk_size") {
			// deprecated, ignore setting
		} else if (option_name == "dictionary_size_limit") {
			auto limit = value.Get<int64_t>();
			if (limit < 0) {
				throw cxx::BinderException("dictionary_size_limit must be greater than 0 or 0 to disable");
			}
			bind_data.dictionary_size_limit = static_cast<idx_t>(limit);
		} else if (option_name == "string_dictionary_page_size_limit") {
			auto limit = value.Get<uint64_t>();
			if (limit > PrimitiveColumnWriter::MAX_UNCOMPRESSED_DICT_PAGE_SIZE || limit == 0) {
				Throw<cxx::BinderException>(
				    "string_dictionary_page_size_limit cannot be 0 and must be less than or equal to %llu",
				    static_cast<unsigned long long>(PrimitiveColumnWriter::MAX_UNCOMPRESSED_DICT_PAGE_SIZE));
			}
			bind_data.string_dictionary_page_size_limit = limit;
		} else if (option_name == "data_page_size_limit") {
			auto limit = value.Get<uint64_t>();
			if (limit > PrimitiveColumnWriter::MAX_UNCOMPRESSED_PAGE_SIZE || limit == 0) {
				Throw<cxx::BinderException>(
				    "data_page_size_limit cannot be 0 and must be less than or equal to %llu",
				    static_cast<unsigned long long>(PrimitiveColumnWriter::MAX_UNCOMPRESSED_PAGE_SIZE));
			}
			bind_data.data_page_size_limit = limit;
		} else if (option_name == "write_bloom_filter") {
			bind_data.enable_bloom_filters = value.Get<bool>();
		} else if (option_name == "bloom_filter_fallback_size_threshold") {
			bind_data.bloom_filter_fallback_size_threshold = ParseBytesArg(factory, option_name, value);
		} else if (option_name == "write_page_index") {
			bind_data.write_page_index = value.Get<bool>();
		} else if (option_name == "bloom_filter_false_positive_ratio") {
			auto ratio = value.Get<double>();
			if (!(ratio > 0 && ratio <= 1)) {
				throw cxx::BinderException("bloom_filter_false_positive_ratio must be greater than 0 and at most 1");
			}
			bind_data.bloom_filter_false_positive_ratio = ratio;
		} else if (option_name == "compression_level") {
			auto level = value.Get<int64_t>();
			if (level < ZSTD_MIN_LEVEL || level > ZSTD_MAX_LEVEL) {
				Throw<cxx::BinderException>("Compression level must be between %lld and %lld",
				                            static_cast<long long>(ZSTD_MIN_LEVEL),
				                            static_cast<long long>(ZSTD_MAX_LEVEL));
			}
			bind_data.compression_level = level;
			compression_level_set = true;
		} else if (option_name == "parquet_version") {
			const auto version = Upper(OptionText(value));
			if (version == "V1") {
				bind_data.parquet_version = ParquetVersion::V1;
			} else if (version == "V2") {
				bind_data.parquet_version = ParquetVersion::V2;
			} else {
				throw cxx::BinderException("Expected parquet_version 'V1' or 'V2'");
			}
		} else if (option_name == "geoparquet_version") {
			const auto version = Upper(OptionText(value));
			if (version == "NONE") {
				bind_data.geoparquet_version = GeoParquetVersion::NONE;
			} else if (version == "V1") {
				bind_data.geoparquet_version = GeoParquetVersion::V1;
			} else if (version == "V2") {
				bind_data.geoparquet_version = GeoParquetVersion::V2;
			} else if (version == "BOTH") {
				bind_data.geoparquet_version = GeoParquetVersion::BOTH;
			} else {
				throw cxx::BinderException("Expected geoparquet_version 'NONE', 'V1' or 'BOTH'");
			}
		} else if (option_name == "shredding") {
			auto type = value.GetLogicalType();
			if (type.GetTypeId() == LogicalTypeId::VARCHAR && StringUtil::CIEquals(value.ToText(), "auto")) {
				throw cxx::NotImplementedException("The 'auto' option is not yet implemented for 'shredding'");
			}
			if (type.GetTypeId() != LogicalTypeId::STRUCT) {
				throw cxx::BinderException("SHREDDING value should be a STRUCT of column names to types, i.e: {col1: "
				                           "'INTEGER[]', col2: 'BOOLEAN'}");
			}
			string variant_names;
			for (idx_t col_idx = 0; col_idx < column_count; col_idx++) {
				if (bind_data.sql_types[col_idx].id() == LogicalTypeId::VARIANT) {
					variant_names += (variant_names.empty() ? "" : ", ") + bind_data.column_names[col_idx];
				}
			}
			for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
				const auto col_name = type.GetStructChildName(i);
				bool found = false;
				for (idx_t col_idx = 0; col_idx < column_count; col_idx++) {
					found = found || (bind_data.sql_types[col_idx].id() == LogicalTypeId::VARIANT &&
					                  StringUtil::CIEquals(bind_data.column_names[col_idx], col_name));
				}
				if (!found && variant_names.empty()) {
					Throw<cxx::BinderException>("VARIANT by name \"%s\" specified in SHREDDING not found. There are "
					                            "no VARIANT columns present.",
					                            col_name);
				}
				if (!found) {
					Throw<cxx::BinderException>(
					    "VARIANT by name \"%s\" specified in SHREDDING not found. Consider using "
					    "WRITE_PARTITION_COLUMNS if this column is a partition column. Available names of VARIANT "
					    "columns: [%s]",
					    col_name, variant_names);
				}
				auto child = value.GetChild(i);
				if (child.GetLogicalType().GetTypeId() != LogicalTypeId::VARCHAR) {
					throw cxx::BinderException(
					    "SHREDDING value should be of type VARCHAR, a stringified type to use for the column");
				}
				// the type is validated as the writer converts the column into it; a NULL is the NULL type, which
				// leaves the column unshredded, as in the C++ writer
				bind_data.shredding_types.emplace_back(
				    col_name,
				    child.IsNull() ? string("NULL") : string(static_cast<string_view>(child.Get<varchar_t>())));
			}
		} else if (option_name == "write_timestamp_as_int96") {
			bind_data.write_timestamp_as_int96 = value.Get<bool>();
		} else if (option_name == "timestamp_is_adjusted_to_utc") {
			const auto setting = Upper(OptionText(value));
			if (setting == "AUTO") {
				bind_data.timestamp_is_adjusted_to_utc = TimeStampIsAdjustedToUTC::AUTO;
			} else if (setting == "TRUE") {
				bind_data.timestamp_is_adjusted_to_utc = TimeStampIsAdjustedToUTC::ALWAYS_TRUE;
			} else if (setting == "FALSE") {
				bind_data.timestamp_is_adjusted_to_utc = TimeStampIsAdjustedToUTC::ALWAYS_FALSE;
			} else {
				Throw<cxx::NotImplementedException>("Enum value: '%s' not implemented", setting);
			}
		} else {
			Throw<cxx::InternalException>("Unrecognized option for PARQUET: %s", option_name);
		}
	}
	if (compression_level_set && bind_data.codec != CompressionCodec::ZSTD) {
		throw cxx::BinderException("Compression level is only supported for the ZSTD compression codec");
	}
	input.SetBindData<ParquetWriteBindData>(std::move(bind_data));
}

void ParquetWriteBindStats(CopyFunction::CopyToBindStatsInput &input) {
	auto &bind_data = input.GetBindData<ParquetWriteBindData>();
	const auto count = bind_data.sql_types.size();
	if (input.GetColumnCount() != count) {
		return;
	}
	bind_data.not_null_columns.assign(count, false);
	for (idx_t i = 0; i < count; i++) {
		auto stats = input.GetColumnStats(i);
		if (!stats.CanHaveNull()) {
			bind_data.not_null_columns[i] = true;
		}
	}
}

//===--------------------------------------------------------------------===//
// Select
//===--------------------------------------------------------------------===//
bool IsNestedType(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
	case LogicalTypeId::UNION:
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
		return true;
	default:
		return false;
	}
}

bool IsTypeNotSupported(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::VARIANT:
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::GEOGRAPHY:
		// written as they are
		return false;
	default:
		break;
	}
	if (IsNestedType(type.GetTypeId())) {
		return false;
	}
	return !ParquetWriter::TryGetParquetType(writer::LogicalType(type));
}

bool IsTypeLossy(const LogicalType &type) {
	return type.GetTypeId() == LogicalTypeId::HUGEINT || type.GetTypeId() == LogicalTypeId::UHUGEINT;
}

template <class F>
bool ContainsType(const LogicalType &type, F &&predicate) {
	if (predicate(type)) {
		return true;
	}
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		return ContainsType(type.GetListChildType(), predicate);
	case LogicalTypeId::ARRAY:
		return ContainsType(type.GetArrayChildType(), predicate);
	case LogicalTypeId::MAP:
		return ContainsType(type.GetMapKeyType(), predicate) || ContainsType(type.GetMapValueType(), predicate);
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			if (ContainsType(type.GetStructChildType(i), predicate)) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			if (ContainsType(type.GetUnionMemberType(i), predicate)) {
				return true;
			}
		}
		return false;
	default:
		return false;
	}
}

//! The type with every part the predicate holds for replaced by VARCHAR
template <class F>
LogicalType ReplaceType(Factory &factory, const LogicalType &type, F &&predicate) {
	if (predicate(type)) {
		return factory.CreateType(LogicalTypeId::VARCHAR);
	}
	if (!ContainsType(type, predicate)) {
		return type.Copy();
	}
	std::vector<cxx::TypeParam> params;
	auto add = [&](std::string_view name, const LogicalType &child) {
		params.emplace_back(name, Value::Create(factory, ReplaceType(factory, child, predicate)));
	};
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		add("", type.GetListChildType());
		break;
	case LogicalTypeId::ARRAY:
		add("", type.GetArrayChildType());
		params.emplace_back("", Value::Create(factory, static_cast<uint32_t>(type.GetArraySize())));
		break;
	case LogicalTypeId::MAP:
		add("", type.GetMapKeyType());
		add("", type.GetMapValueType());
		break;
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			add(type.GetStructChildName(i), type.GetStructChildType(i));
		}
		break;
	case LogicalTypeId::TUPLE:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			add("", type.GetStructChildType(i));
		}
		break;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			add(type.GetUnionMemberName(i), type.GetUnionMemberType(i));
		}
		break;
	default:
		throw cxx::InternalException("Unexpected nested type in the parquet copy");
	}
	return factory.CreateType(type.GetTypeId(), params);
}

void ParquetWriteSelect(CopyFunction::CopyToSelectInput &input) {
	auto &factory = input.GetContext().GetFactory();
	const auto is_export = input.GetKind() == CopyFunction::CopyToKind::EXPORT_DATABASE;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto type = input.GetColumnType(i);
		if (is_export && ContainsType(type, IsTypeLossy)) {
			// an export casts HUGEINT / UHUGEINT to VARCHAR: a COPY writes them as DECIMAL(39,0), which is exact, but
			// DuckDB versions without wide decimals read that back as a lossy DOUBLE
			input.SetColumnType(i, ReplaceType(factory, type, IsTypeLossy));
		} else if (ContainsType(type, IsTypeNotSupported)) {
			input.SetColumnType(i, ReplaceType(factory, type, IsTypeNotSupported));
		}
	}
}

//===--------------------------------------------------------------------===//
// Writing
//===--------------------------------------------------------------------===//
void ParquetWriteBatchSize(CopyFunction::CopyToBatchSizeInput &input) {
	input.SetTarget(DEFAULT_ROW_GROUP_SIZE);
}

void ParquetWriteInit(CopyFunction::CopyToInitInput &input) {
	auto &context = input.GetContext();
	WriterCallbackScope scope(context);
	auto &bind_data = input.GetBindData<ParquetWriteBindData>();

	ParquetWriterOptions options;
	options.file_name = input.GetFilePath();
	options.sql_types = bind_data.sql_types;
	options.column_names = bind_data.column_names;
	options.codec = bind_data.codec;
	options.field_ids = bind_data.field_ids;
	options.shredding_types = bind_data.shredding_types;
	options.footer_key = bind_data.footer_key;
	options.dictionary_size_limit = bind_data.dictionary_size_limit;
	options.string_dictionary_page_size_limit = bind_data.string_dictionary_page_size_limit;
	// with the page index, pages follow the 1 MiB default of the other writers; without it the whole column chunk
	// stays one page
	options.data_page_size_limit =
	    bind_data.data_page_size_limit != 0
	        ? bind_data.data_page_size_limit
	        : (bind_data.write_page_index ? PrimitiveColumnWriter::DEFAULT_DATA_PAGE_SIZE_LIMIT
	                                      : PrimitiveColumnWriter::MAX_UNCOMPRESSED_PAGE_SIZE);
	options.enable_bloom_filters = bind_data.enable_bloom_filters;
	options.write_page_index = bind_data.write_page_index;
	options.bloom_filter_false_positive_ratio = bind_data.bloom_filter_false_positive_ratio;
	options.bloom_filter_fallback_size_threshold = bind_data.bloom_filter_fallback_size_threshold;
	options.compression_level = bind_data.compression_level;
	options.parquet_version = bind_data.parquet_version;
	options.geoparquet_version = bind_data.geoparquet_version;
	options.write_timestamp_as_int96 = bind_data.write_timestamp_as_int96;
	options.timestamp_is_adjusted_to_utc = bind_data.timestamp_is_adjusted_to_utc;
	options.not_null_columns = bind_data.not_null_columns;
	options.kv_metadata = bind_data.kv_metadata;

	ParquetWriteInitData init_data;
	init_data.writer = make_uniq<ParquetWriter>(context, std::move(options));
	input.SetInitData<ParquetWriteInitData>(std::move(init_data));
}

void ParquetWriteBatch(CopyFunction::CopyToBatchInput &input) {
	WriterCallbackScope scope(input.GetContext());
	auto &init_data = input.GetInitData<ParquetWriteInitData>();
	auto batch = input.TakeBatch();
	ParquetWriteBatchData batch_data;
	if (batch.GetRowCount() > 0) {
		batch_data.row_group = make_uniq<PreparedRowGroup>();
		init_data.writer->PrepareRowGroup(batch, *batch_data.row_group);
	}
	input.SetBatchData<ParquetWriteBatchData>(std::move(batch_data));
}

void ParquetWriteFlush(CopyFunction::CopyToFlushInput &input) {
	WriterCallbackScope scope(input.GetContext());
	auto &batch_data = input.GetBatchData<ParquetWriteBatchData>();
	if (!batch_data.row_group) {
		return;
	}
	input.GetInitData<ParquetWriteInitData>().writer->FlushRowGroup(*batch_data.row_group);
	batch_data.row_group.reset();
}

void ParquetWriteFinalize(CopyFunction::CopyToFinalizeInput &input) {
	WriterCallbackScope scope(input.GetContext());
	input.GetInitData<ParquetWriteInitData>().writer->Finalize();
}

void ParquetWriteFileSize(CopyFunction::CopyToFileSizeInput &input) {
	input.SetFileSize(input.GetInitData<ParquetWriteInitData>().writer->FileSize());
}

void ParquetWriteStatistics(CopyFunction::CopyToStatisticsInput &input) {
	auto &context = input.GetContext();
	WriterCallbackScope scope(context);
	auto &factory = context.GetFactory();
	auto &stats = input.GetInitData<ParquetWriteInitData>().writer->GetWrittenStatistics();
	input.SetRowCount(stats.row_count);
	input.SetFileSize(stats.file_size_bytes);
	input.SetFooterSize(stats.footer_size_bytes);
	input.SetExtraInfo("row_group_count", stats.row_group_count);
	for (auto &column : stats.column_statistics) {
		for (auto &statistic : column.second) {
			if (statistic.text) {
				const auto &text = *statistic.text;
				input.SetColumnStatistic(
				    column.first, statistic.name,
				    Value::Create(factory, varchar_t(text.data(), static_cast<uint32_t>(text.size()))));
			} else if (statistic.number) {
				input.SetColumnStatistic(column.first, statistic.name,
				                         Value::Create(factory, static_cast<uint64_t>(*statistic.number)));
			} else if (statistic.boolean) {
				input.SetColumnStatistic(column.first, statistic.name, Value::Create(factory, *statistic.boolean));
			} else if (statistic.real) {
				input.SetColumnStatistic(column.first, statistic.name, Value::Create(factory, *statistic.real));
			} else if (statistic.text_list) {
				vector<Value> values;
				for (auto &text : *statistic.text_list) {
					values.push_back(Value::Create(factory, varchar_t(text)));
				}
				auto list = values.empty() ? Value::CreateList(factory, factory.CreateType(LogicalTypeId::VARCHAR))
				                           : Value::CreateList(factory, values);
				input.SetColumnStatistic(column.first, statistic.name, list);
			}
		}
	}
}

} // namespace

void RegisterParquetCopy(Extension &extension, Factory &factory) {
	using Mode = CopyFunction::OptionMode;
	auto t = [&](LogicalTypeId id) {
		return factory.CreateType(id);
	};
	auto function = CopyFunction::Create(factory);
	function.SetName("parquet").SetFileExtension("parquet").SetCopyFromTableFunction("read_parquet");
	function.SetCopyToSelectCallback(ParquetWriteSelect)
	    .SetCopyToBindCallback(ParquetWriteBind)
	    .SetCopyToBindStatsCallback(ParquetWriteBindStats)
	    .SetCopyToBatchSizeCallback(ParquetWriteBatchSize)
	    .SetCopyToInitCallback(ParquetWriteInit)
	    .SetCopyToBatchCallback(ParquetWriteBatch)
	    .SetCopyToFlushCallback(ParquetWriteFlush)
	    .SetCopyToFinalizeCallback(ParquetWriteFinalize)
	    .SetCopyToStatisticsCallback(ParquetWriteStatistics)
	    .SetCopyToFileSizeCallback(ParquetWriteFileSize);

	// the reading options are those read_parquet takes, which COPY ... FROM passes on to it
	function.AddOption("compression", t(LogicalTypeId::VARCHAR), Mode::READ_WRITE)
	    .AddOption("codec", t(LogicalTypeId::VARCHAR), Mode::WRITE)
	    .AddOption("field_ids", t(LogicalTypeId::ANY), Mode::WRITE)
	    .AddOption("kv_metadata", t(LogicalTypeId::ANY), Mode::WRITE)
	    .AddOption("encryption_config", t(LogicalTypeId::ANY), Mode::READ_WRITE)
	    .AddOption("dictionary_size_limit", t(LogicalTypeId::BIGINT), Mode::WRITE)
	    .AddOption("string_dictionary_page_size_limit", t(LogicalTypeId::UBIGINT), Mode::WRITE)
	    .AddOption("data_page_size_limit", t(LogicalTypeId::UBIGINT), Mode::WRITE)
	    .AddOption("bloom_filter_false_positive_ratio", t(LogicalTypeId::DOUBLE), Mode::WRITE)
	    .AddOption("debug_use_openssl", t(LogicalTypeId::BOOLEAN), Mode::READ_WRITE)
	    .AddOption("write_bloom_filter", t(LogicalTypeId::BOOLEAN), Mode::WRITE)
	    .AddOption("bloom_filter_fallback_size_threshold", t(LogicalTypeId::ANY), Mode::WRITE)
	    .AddOption("write_page_index", t(LogicalTypeId::BOOLEAN), Mode::WRITE)
	    .AddOption("compression_level", t(LogicalTypeId::BIGINT), Mode::WRITE)
	    .AddOption("parquet_version", t(LogicalTypeId::VARCHAR), Mode::WRITE)
	    .AddOption("binary_as_string", t(LogicalTypeId::BOOLEAN), Mode::READ)
	    .AddOption("file_row_number", t(LogicalTypeId::BOOLEAN), Mode::READ)
	    .AddOption("can_have_nan", t(LogicalTypeId::BOOLEAN), Mode::READ)
	    .AddOption("int96_as", t(LogicalTypeId::VARCHAR), Mode::READ)
	    .AddOption("geoparquet_version", t(LogicalTypeId::VARCHAR), Mode::WRITE)
	    .AddOption("shredding", t(LogicalTypeId::ANY), Mode::WRITE)
	    .AddOption("write_timestamp_as_int96", t(LogicalTypeId::BOOLEAN), Mode::WRITE)
	    .AddOption("timestamp_is_adjusted_to_utc", t(LogicalTypeId::ANY), Mode::WRITE)
	    .AddOption("chunk_size", t(LogicalTypeId::UBIGINT), Mode::WRITE)
	    .AddOption("dictionary_compression_ratio_threshold", t(LogicalTypeId::ANY), Mode::WRITE);
	extension.Register(function);
}

} // namespace parquet_v2
} // namespace duckdb
