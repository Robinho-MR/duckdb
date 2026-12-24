//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/parquet_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/column_writer.hpp"
#include "writer/parquet_bloom_filter.hpp"
#include "writer/parquet_field_id.hpp"
#include "writer/parquet_write_stats.hpp"

namespace duckdb_apache {
namespace thrift {
class TBase;
} // namespace thrift
} // namespace duckdb_apache

namespace duckdb {
namespace parquet_v2 {
namespace writer {

class ParquetStatsAccumulator;

//! Bytes prepared for writing: a stream or an allocation that owns them
class PreparedBuffer {
public:
	PreparedBuffer(unique_ptr<MemoryStream> stream, AllocatedData data, idx_t size);
	explicit PreparedBuffer(unique_ptr<MemoryStream> stream);

	const_data_ptr_t Ptr() const;
	idx_t Size() const {
		return size;
	}

private:
	unique_ptr<MemoryStream> stream;
	AllocatedData data;
	idx_t size;
};

struct PreparedRowGroup {
	PreparedRowGroup() : arena(make_uniq<duckdb_parquet::ParquetArena>()), row_group(*arena) {
	}
	//! Backs the Thrift metadata of this row group - must outlive it
	unique_ptr<duckdb_parquet::ParquetArena> arena;
	duckdb_parquet::RowGroup row_group;
	vector<unique_ptr<ColumnWriterState>> states;
	idx_t fallback_filter_bytes_remaining = 0;
	//! The shredding of each column the states were written with, set when the file has VARIANT columns: a row
	//! group can be flushed into another file than the one it was prepared for
	vector<std::optional<string>> variant_shredding;
};

struct ParquetBloomFilterEntry {
	unique_ptr<ParquetBloomFilter> bloom_filter;
	idx_t row_group_idx;
	idx_t column_idx;
};

//! The page index of one column chunk, buffered until the footer is written
struct ParquetPageIndexEntry {
	explicit ParquetPageIndexEntry(duckdb_parquet::ParquetArena &arena) : column_index(arena), offset_index(arena) {
	}
	idx_t row_group_idx = 0;
	idx_t column_idx = 0;
	//! The ColumnIndex is only written when every page has (or needs no) min/max statistics
	bool has_column_index = false;
	duckdb_parquet::ColumnIndex column_index;
	duckdb_parquet::OffsetIndex offset_index;
};

enum class ParquetVersion : uint8_t {
	V1 = 1, //! Excludes DELTA_BINARY_PACKED, DELTA_LENGTH_BYTE_ARRAY, BYTE_STREAM_SPLIT
	V2 = 2, //! Includes the encodings above
};

//! The GeoParquet metadata written for the GEOMETRY and GEOGRAPHY columns
enum class GeoParquetVersion : uint8_t {
	//! No metadata; the columns are Parquet geometry types
	NONE,
	//! GeoParquet 1.0 metadata; the columns are plain BLOBs
	V1,
	//! GeoParquet 2.0 metadata; the columns are Parquet geometry types
	V2,
	//! GeoParquet 1.0 metadata; the columns are Parquet geometry types
	BOTH
};

enum class TimeStampIsAdjustedToUTC : uint8_t {
	//! true if TZ, false if not
	AUTO,
	//! Always true
	ALWAYS_TRUE,
	//! Always false
	ALWAYS_FALSE,
};

//! The statistics of a written file, which RETURN_STATS reports
struct ParquetWrittenStatistics {
	idx_t row_count = 0;
	idx_t file_size_bytes = 0;
	idx_t footer_size_bytes = 0;
	idx_t row_group_count = 0;
	//! Per column: the name and the value (as text, or a number) of each statistic
	struct ColumnStatistic {
		string name;
		//! Exactly one of these is set
		std::optional<string> text;
		std::optional<idx_t> number;
		std::optional<bool> boolean;
		std::optional<double> real;
		std::optional<vector<string>> text_list;
	};
	vector<pair<string, vector<ColumnStatistic>>> column_statistics;
};

struct ParquetWriterOptions {
	//! The file path to use for the written parquet file
	string file_name;
	//! Types of the columns
	vector<LogicalType> sql_types;
	//! Names of the columns
	vector<string> column_names;
	//! The compression codec to use for the written file
	duckdb_parquet::CompressionCodec::type codec = duckdb_parquet::CompressionCodec::SNAPPY;
	//! The field-ids to assign to the column(s) and their fields
	ChildFieldIDs field_ids;
	//! The footer key, when the file is encrypted
	std::optional<string> footer_key;
	//! The maximum amount of items that can be put in a dictionary, per column/field
	optional_idx dictionary_size_limit;
	//! The maximum bytes of string-data to put into the dictionary, per column/field
	idx_t string_dictionary_page_size_limit = 0;
	//! The maximum uncompressed size of a data page
	idx_t data_page_size_limit = 0;
	//! Whether to use bloom filters or not
	bool enable_bloom_filters = true;
	//! Whether to write the page index (ColumnIndex and OffsetIndex per column chunk)
	bool write_page_index = false;
	//! Maximum ratio of false-positives to allow in the written bloom filter
	double bloom_filter_false_positive_ratio = 0.01;
	//! Per-row-group budget for building fallback filters, and the buffered size at which they are flushed
	idx_t bloom_filter_fallback_size_threshold = ParquetBloomFilter::DEFAULT_FALLBACK_SIZE_THRESHOLD;
	//! For the given 'codec', the compression level to use
	int64_t compression_level = 0;
	//! Parquet version to use, higher versions enable more advanced compression modes
	ParquetVersion parquet_version = ParquetVersion::V1;
	//! Whether timestamp columns should be written as the INT96 type in the parquet file
	bool write_timestamp_as_int96 = false;
	//! Whether to adjust timestamp values to UTC when writing
	TimeStampIsAdjustedToUTC timestamp_is_adjusted_to_utc = TimeStampIsAdjustedToUTC::AUTO;
	//! Which columns should be marked as 'required' in the written parquet file
	vector<bool> not_null_columns;
	//! The SHREDDING type of a VARIANT column, by name: a VARIANT column without one is shredded into the type its
	//! first row group suggests
	vector<pair<string, string>> shredding_types;
	//! The GeoParquet metadata to write
	GeoParquetVersion geoparquet_version = GeoParquetVersion::V1;
	//! The key-value metadata of the file
	vector<pair<string, string>> kv_metadata;
	//! Whether the statistics of the written file are gathered
	bool gather_statistics = true;
};

class ParquetWriter {
public:
	ParquetWriter(Context &context, ParquetWriterOptions &&options);
	~ParquetWriter();

public:
	//! Prepares a row group: may run on several threads at once
	void PrepareRowGroup(cxx::ColumnDataCollection &buffer, PreparedRowGroup &result);
	//! Writes a prepared row group: never concurrently
	void FlushRowGroup(PreparedRowGroup &row_group);
	void Finalize();
	//! Abandons the file, when the copy fails
	void Abort();

	static duckdb_parquet::Type::type DuckDBTypeToParquetType(const LogicalType &duckdb_type,
	                                                          bool write_timestamp_as_int96);
	static void SetSchemaProperties(const LogicalType &duckdb_type, duckdb_parquet::SchemaElement &schema_ele,
	                                bool write_timestamp_as_int96,
	                                TimeStampIsAdjustedToUTC timestamp_is_adjusted_to_utc);
	static bool TryGetParquetType(const LogicalType &duckdb_type,
	                              optional_ptr<duckdb_parquet::Type::type> type = nullptr,
	                              bool write_timestamp_as_int96 = false);

	//! The factory of the callback running on this thread
	Factory &GetFactory();
	//! The SHREDDING type of the VARIANT column, none when it is picked from the values
	std::optional<string> GetShreddingType(const string &column_name) const;
	Allocator &GetAllocator() {
		return allocator;
	}
	duckdb_parquet::CompressionCodec::type GetCodec() {
		return options.codec;
	}
	duckdb_parquet::Type::type GetType(idx_t schema_idx) {
		return file_meta_data.schema[schema_idx].type;
	}
	idx_t GetTotalWritten() const {
		return total_written;
	}
	idx_t FileSize() const {
		return total_written;
	}
	optional_idx DictionarySizeLimit() const {
		return options.dictionary_size_limit;
	}
	idx_t StringDictionaryPageSizeLimit() const {
		return options.string_dictionary_page_size_limit;
	}
	idx_t DataPageSizeLimit() const {
		return options.data_page_size_limit;
	}
	bool EnableBloomFilters() const {
		return options.enable_bloom_filters;
	}
	bool WritePageIndex() const {
		// the page index of an encrypted file would have to be encrypted as well - not supported (yet)
		return options.write_page_index && !options.footer_key;
	}
	double BloomFilterFalsePositiveRatio() const {
		return options.bloom_filter_false_positive_ratio;
	}
	int64_t CompressionLevel() const {
		return options.compression_level;
	}
	idx_t NumberOfRowGroups() const {
		return file_meta_data.row_groups.size();
	}
	ParquetVersion GetParquetVersion() const {
		return options.parquet_version;
	}
	bool WriteTimestampAsInt96() const {
		return options.write_timestamp_as_int96;
	}
	TimeStampIsAdjustedToUTC TimestampIsAdjustedToUTC() const {
		return options.timestamp_is_adjusted_to_utc;
	}
	const string &GetFileName() const {
		return options.file_name;
	}
	const ParquetWrittenStatistics &GetWrittenStatistics() const {
		return written_stats;
	}
	GeoParquetVersion GetGeoParquetVersion() const {
		return options.geoparquet_version;
	}
	//! Adds the geometry_stats of a column chunk to the chunk's geospatial statistics, the GeoParquet metadata and
	//! the written statistics; called while the row group is flushed
	void AddGeometryStats(idx_t col_idx, const string &column_name, const LogicalType &type,
	                      const cxx::Value &geometry_stats, duckdb_parquet::ColumnChunk &column_chunk);

	//! Compresses a page with the codec of the file
	AllocatedData CompressPage(const_data_ptr_t data, idx_t size, size_t &compressed_size);

	uint32_t Write(const duckdb_apache::thrift::TBase &object);
	unique_ptr<PreparedBuffer> PrepareWrite(const duckdb_apache::thrift::TBase &object);
	unique_ptr<PreparedBuffer> PrepareWriteData(unique_ptr<PreparedBuffer> buffer);
	uint32_t WriteData(unique_ptr<PreparedBuffer> buffer);
	//! Writes bytes to the file, through the write buffer
	void WriteRaw(const_data_ptr_t data, idx_t size);

	void BufferBloomFilter(idx_t col_idx, unique_ptr<ParquetBloomFilter> bloom_filter, bool fallback);
	void BufferPageIndex(idx_t col_idx, ParquetPageIndexEntry page_index);
	//! The arena that backs the Thrift metadata of the file, including the page indexes
	duckdb_parquet::ParquetArena &GetMetadataArena() {
		return metadata_arena;
	}
	void FlushColumnStats(idx_t col_idx, duckdb_parquet::ColumnChunk &chunk,
	                      optional_ptr<ColumnWriterStatistics> writer_stats);
	void FlushNestedColumnStats(idx_t schema_idx, idx_t null_count, idx_t num_values);

private:
	void GatherWrittenStatistics();
	//! Adds the "geo" key with the GeoParquet metadata of the geometry columns
	void WriteGeoParquetMetadata();
	void FlushBloomFilters();
	void InitializeSchemaElements();
	void FlushWriteBuffer();
	//! Encrypts a module with the footer key: length, nonce, ciphertext and tag
	unique_ptr<PreparedBuffer> Encrypt(const_data_ptr_t data, idx_t size);
	//! Serializes a Thrift object into memory, unencrypted
	unique_ptr<MemoryStream> Serialize(const duckdb_apache::thrift::TBase &object);
	void InitializeColumnWriters();
	//! Picks the shredding of the VARIANT columns that have none from the row group, and finalizes the schema
	void AnalyzeVariantColumns(cxx::ColumnDataCollection &buffer);
	//! Picks the shredding of a file from the first row group flushed into it, when it was prepared for another file
	void InitializeFromPreparedRowGroup(const PreparedRowGroup &prepared);
	//! The row group with its VARIANT columns converted into Parquet Variant groups
	cxx::ColumnDataCollection TransformVariantColumns(cxx::ColumnDataCollection &buffer);
	//! The type column col_idx is written as
	cxx::LogicalType WrittenType(idx_t col_idx) const;
	unique_ptr<cxx::FileCompressor> TakeCompressor();
	void ReturnCompressor(unique_ptr<cxx::FileCompressor> compressor);

private:
	ParquetWriterOptions options;
	Allocator allocator;
	unique_ptr<cxx::FileSystem> fs;
	unique_ptr<cxx::FileHandle> handle;
	//! Small writes are gathered here before they go to the file
	std::vector<uint8_t> write_buffer;
	idx_t total_written = 0;
	//! The gzip and zstd compressors, each used by one thread at a time
	mutex compressor_lock;
	vector<unique_ptr<cxx::FileCompressor>> idle_compressors;
	//! Backs the Thrift metadata of the file - must outlive it
	duckdb_parquet::ParquetArena metadata_arena;
	duckdb_parquet::FileMetaData file_meta_data;
	std::mutex lock;
	//! Whether a column writer converts its column: a VARIANT is written as a Parquet Variant group
	bool has_variant_columns = false;
	vector<unique_ptr<ColumnWriter>> column_writers;
	vector<ParquetBloomFilterEntry> bloom_filters;
	idx_t buffered_fallback_filter_bytes = 0;
	vector<ParquetPageIndexEntry> page_indexes;
	unique_ptr<ParquetStatsAccumulator> stats_accumulator;
	ParquetWrittenStatistics written_stats;
	//! Whether enable_geoparquet_conversion was set when the file was opened
	bool geoparquet_conversion = false;
	//! The GeoParquet metadata of each geometry column, in the order the columns were first flushed
	struct GeoParquetColumnStats {
		string name;
		bool is_geography;
		//! The coordinate system as PROJJSON (or, for V2, as the type defines it), empty for the default
		string crs;
		cxx::Stats stats;
	};
	vector<GeoParquetColumnStats> geoparquet_columns;
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
