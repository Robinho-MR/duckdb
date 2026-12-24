//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_file.hpp
//
// An open Parquet file: its footer (FileMetaData), read through the metadata cache when that is enabled, and the
// DuckDB schema derived from it.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"
#include "parquet_types.h"
#include "thrift_file_transport.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <tuple>

namespace duckdb {
namespace parquet_v2 {

using duckdb_parquet::ConvertedType;
using duckdb_parquet::FieldRepetitionType;
using duckdb_parquet::FileMetaData;
using duckdb_parquet::SchemaElement;
using ParquetType = duckdb_parquet::Type;

//! How an INT96 column is read
enum class ParquetInt96As : uint8_t { TIMESTAMP, TIMESTAMP_NS, STRUCT };
//! What reading a VARCHAR that is not valid UTF-8 does
enum class ParquetUtf8Validation : uint8_t { STRICT_UTF8, REPLACE_UTF8, IGNORE_UTF8 };

//! The settings a Parquet file is read with
struct ParquetOptions {
	explicit ParquetOptions(Context &context);

	bool binary_as_string = false;
	bool variant_legacy_encoding = false;
	bool geoparquet_conversion = true;
	bool metadata_cache = false;
	bool prefetching = true;
	//! Whether every row group is read in one go, whatever the scan reads of it (prefetch_strategy='whole_group')
	bool prefetch_whole_group = false;
	//! Whether a floating point column without a nan_count can hold NaN, which its bounds leave out
	bool can_have_nan = false;
	ParquetInt96As int96_as = ParquetInt96As::TIMESTAMP;
	ParquetUtf8Validation utf8_validation = ParquetUtf8Validation::STRICT_UTF8;
	//! The key the footer and the columns of an encrypted file are decrypted with
	std::optional<string> footer_key;
	//! The length of the footer, when the file is handed along with it
	std::optional<idx_t> footer_size;
};

enum class ParquetColumnSchemaType { COLUMN, VARIANT, GEOMETRY };

enum class ParquetExtraTypeInfo {
	NONE,
	IMPALA_TIMESTAMP,
	UNIT_NS,
	UNIT_MS,
	UNIT_MICROS,
	DECIMAL_BYTE_ARRAY,
	DECIMAL_INT32,
	DECIMAL_INT64,
	FLOAT16
};

//! The DuckDB view of a node of the Parquet schema
struct ParquetColumnSchema {
	ParquetColumnSchema() = default;
	ParquetColumnSchema(ParquetColumnSchema &&other) noexcept = default;
	ParquetColumnSchema &operator=(ParquetColumnSchema &&other) noexcept = default;

	string name;
	idx_t max_define = 0;
	idx_t max_repeat = 0;
	std::optional<idx_t> schema_index;
	idx_t column_index = 0;
	ParquetColumnSchemaType schema_type = ParquetColumnSchemaType::COLUMN;
	std::optional<LogicalType> type;
	std::optional<idx_t> parent_schema_index;
	uint32_t type_length = 0;
	uint32_t type_scale = 0;
	ParquetType::type parquet_type = ParquetType::INT32;
	ParquetExtraTypeInfo type_info = ParquetExtraTypeInfo::NONE;
	vector<ParquetColumnSchema> children;

	const LogicalType &GetType() const {
		return *type;
	}
	LogicalTypeId TypeId() const {
		return type->GetTypeId();
	}
};

//! The geometry columns GeoParquet metadata ("geo" key) declares
struct GeoParquetColumn {
	string projjson;
	bool is_geography = false;
	bool has_crs = false;
};

struct GeoParquetMetadata {
	std::map<string, GeoParquetColumn> columns;
};

//! The footer of a file, shared through the metadata cache. The arena backs all Thrift strings and lists, and is
//! declared first as it must outlive them
struct ParquetFileMetadata {
	ParquetFileMetadata() : file_metadata(arena) {
	}

	duckdb_parquet::ParquetArena arena;
	FileMetaData file_metadata;
	unique_ptr<GeoParquetMetadata> geo_metadata;
	idx_t footer_size = 0;
	//! Whether the footer is encrypted, the unique identifier of the file its modules authenticate, and what tells the
	//! key the footer was decrypted with apart from others
	bool encrypted = false;
	string file_aad;
	string key_fingerprint;
	//! What the cache entry is validated with
	std::optional<cxx::timestamp_t> last_modified;
	std::optional<string> version_tag;
	idx_t file_size = 0;
};

//! The statistics of the column chunks of a file as the engine takes them, per row group and column, converted once
//! for the scan's row group checks, bloom filter planning and statistics: they only depend on the footer and on the
//! options that change how bounds are taken, which are part of the key
class ParquetRowGroupStatsCache {
public:
	//! The statistics of a column chunk, from `convert` on first use. Nothing is kept when it throws
	const std::optional<cxx::Stats> &Get(idx_t row_group, idx_t column_id, uint8_t option_key,
	                                     const std::function<std::optional<cxx::Stats>()> &convert) {
		const auto key = std::make_tuple(row_group, column_id, option_key);
		{
			std::lock_guard<std::mutex> guard(lock);
			auto entry = entries.find(key);
			if (entry != entries.end()) {
				return *entry->second;
			}
		}
		// converted outside the lock: a thread that converts the same chunk at the same time keeps the first result
		auto stats = std::make_unique<std::optional<cxx::Stats>>(convert());
		std::lock_guard<std::mutex> guard(lock);
		return *entries.emplace(key, std::move(stats)).first->second;
	}

private:
	std::mutex lock;
	//! Never erased, so a returned reference stays valid as long as the file
	std::map<std::tuple<idx_t, idx_t, uint8_t>, std::unique_ptr<std::optional<cxx::Stats>>> entries;
};

//! An open Parquet file, as the metadata functions read it
class ParquetFile {
public:
	ParquetFile(Context &context, const string &path, const ParquetOptions &options);
	//! Opens the file a multi-file scan passes, with what the scan knows about it
	ParquetFile(Context &context, const Value &file, const ParquetOptions &options);
	//! Describes a file from its cached footer, without opening it: only its metadata and schema can be used
	ParquetFile(Context &context, const string &path, const ParquetOptions &options,
	            std::shared_ptr<const ParquetFileMetadata> metadata);

	//! The cached footer of the file a multi-file scan passes, when what the scan knows about the file shows it is
	//! valid and it was read with the key of the options
	static std::shared_ptr<const ParquetFileMetadata> GetCachedMetadata(Context &context, const Value &file,
	                                                                    const ParquetOptions &options);

	const FileMetaData &GetFileMetadata() const {
		return metadata->file_metadata;
	}
	const ParquetFileMetadata &GetMetadata() const {
		return *metadata;
	}
	const string &GetPath() const {
		return path;
	}
	//! The options the file was opened with, with the key it came with
	const ParquetOptions &GetOptions() const {
		return options;
	}
	idx_t GetFileSize() const {
		return file_size;
	}
	cxx::FileHandle &GetHandle() {
		return *handle;
	}
	//! A transport over the file, for reading structures outside the footer
	std::shared_ptr<ThriftFileTransport> CreateTransport() {
		return std::make_shared<ThriftFileTransport>(*handle, path, file_size);
	}

	//! The DuckDB type of a leaf schema element, filling in the Parquet details of the column schema
	LogicalType DeriveLogicalType(Factory &factory, const SchemaElement &s_ele, ParquetColumnSchema &schema) const;
	//! The schema of the file as a tree under the root
	const ParquetColumnSchema &GetRootSchema() const {
		return *root_schema;
	}
	//! The version of the interval bloom filter hashing the file was written with
	idx_t GetIntervalBloomFilterVersion() const;
	//! The converted statistics of the file's column chunks, shared by the threads of a scan
	ParquetRowGroupStatsCache &GetRowGroupStatsCache() const {
		return *row_group_stats;
	}

private:
	void Open(Context &context, unique_ptr<cxx::FileHandle> file_handle);
	void LoadFileMetadata(Context &context);
	void ParseRootSchema();
	struct ParseSchemaFrame;
	bool ParseSchemaElement(idx_t depth, idx_t max_define, idx_t max_repeat, idx_t schema_idx, idx_t &next_file_idx,
	                        vector<ParseSchemaFrame> &frames, ParquetColumnSchema &result);
	ParquetColumnSchema FinishSchemaElement(ParseSchemaFrame &frame, idx_t next_file_idx);
	ParquetColumnSchema ParseSchemaTree(idx_t &next_schema_idx, idx_t &next_file_idx);
	ParquetColumnSchema ParseColumnSchema(const SchemaElement &s_ele, idx_t max_define, idx_t max_repeat,
	                                      idx_t schema_index, idx_t column_index);
	ParquetColumnSchema FromChildSchemas(const string &name, LogicalType type, idx_t max_define, idx_t max_repeat,
	                                     idx_t schema_index, idx_t column_index, vector<ParquetColumnSchema> &&children,
	                                     ParquetColumnSchemaType schema_type = ParquetColumnSchemaType::COLUMN);
	bool IsGeometryType(const SchemaElement &s_ele, idx_t depth, string &crs, bool &is_geography) const;

private:
	//! The factory types are created with while the schema is parsed, in the constructor only
	Factory *factory = nullptr;
	string path;
	ParquetOptions options;
	unique_ptr<cxx::FileHandle> handle;
	idx_t file_size = 0;
	std::shared_ptr<const ParquetFileMetadata> metadata;
	unique_ptr<ParquetColumnSchema> root_schema;
	std::unique_ptr<ParquetRowGroupStatsCache> row_group_stats = std::make_unique<ParquetRowGroupStatsCache>();
};

//===--------------------------------------------------------------------===//
// Type helpers
//===--------------------------------------------------------------------===//
struct Types {
	static LogicalType Make(Factory &factory, LogicalTypeId id) {
		return factory.CreateType(id);
	}
	static LogicalType List(Factory &factory, const LogicalType &child);
	static LogicalType Map(Factory &factory, const LogicalType &key, const LogicalType &value);
	static LogicalType Struct(Factory &factory, const vector<std::pair<string, const LogicalType *>> &children);
	static LogicalType Decimal(Factory &factory, uint32_t width, uint32_t scale);
	static LogicalType JSON(Factory &factory);
	static LogicalType Geometry(Factory &factory, bool is_geography, const string &crs);
};

//! The physical type a DECIMAL of this width is stored as: 2, 4, 8 or 16 bytes, or 0 for a wide (BIGNUM) decimal
idx_t DecimalStorageSize(uint32_t width);

} // namespace parquet_v2
} // namespace duckdb
