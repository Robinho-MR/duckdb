//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_reader.hpp
//
// Reads the values of the columns of a Parquet file: the pages of a column chunk, decompressed and decoded into the
// vectors of a chunk, and the nested columns built from them through their repetition and definition levels.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_decoding.hpp"
#include "parquet_file.hpp"
#include "parquet_pruning.hpp"

namespace duckdb {
namespace parquet_v2 {

using duckdb_parquet::ColumnChunk;
using duckdb_parquet::CompressionCodec;
using duckdb_parquet::Encoding;
using duckdb_parquet::PageHeader;
using duckdb_parquet::PageType;
using duckdb_parquet::RowGroup;

//! Decompresses the pages of a file. Owned by one scanning thread
class PageDecompressor {
public:
	explicit PageDecompressor(string path_p) : path(std::move(path_p)) {
	}

	void Decompress(Context &context, CompressionCodec::type codec, const_data_ptr_t src, idx_t src_size,
	                data_ptr_t dst, idx_t dst_size);

private:
	cxx::FileDecompressor &GetDecompressor(Context &context, const char *codec);

	string path;
	std::unordered_map<string, cxx::FileDecompressor> decompressors;
};

//! The state the readers of the columns of a row group share
struct ColumnReadContext {
	Context &context;
	PageDecompressor &decompressor;
	//! The read heads of the row group, which column chunks are served from when one holds them
	std::shared_ptr<const ParquetReadHeads> heads = nullptr;
};

//! Where the bytes of a column chunk lie in the file, as the reader of the chunk reads them. False when the metadata of
//! the chunk cannot be used for that, which its reader reports as it begins the row group
bool ColumnChunkByteRange(const ColumnChunk &chunk, idx_t file_size, idx_t &start, idx_t &size);
//! Whether a column chunk the page index lets be read page by page is read whole instead: only once the cache holds
//! several pieces of it, a page that is needed misses the cache, and the chunk fits a share of the memory limit
bool ShouldReadColumnChunkWhole(Context &context, cxx::FileHandle &handle, idx_t chunk_start, idx_t chunk_size,
                                const ParquetOffsetIndex &locations, const vector<bool> &page_needed);

//! Reads the values of one column of a file, one row group at a time. A read produces one vector row per entry of
//! the column: a row of the column at the top, an element of a list below a list
class ColumnReader {
public:
	ColumnReader(ParquetFile &file, const ParquetColumnSchema &schema, const ParquetOptions &options);
	virtual ~ColumnReader();

	//! Starts reading the chunks of the column in a row group of the file
	virtual void BeginRowGroup(const RowGroup &row_group) = 0;
	//! Reads at most num_values (at most STANDARD_VECTOR_SIZE) entries into the vector from its first row, and the
	//! levels of each into define_out and repeat_out when they are set. Returns the number of entries read
	virtual idx_t Read(ColumnReadContext &read_context, idx_t num_values, uint8_t *define_out, uint8_t *repeat_out,
	                   cxx::Vector &result) = 0;
	//! The entries of the current row group that are not read yet
	virtual idx_t GroupRowsAvailable() const = 0;
	//! The bytes of the file read since the last call
	virtual idx_t TakeBytesRead() = 0;
	//! The pages of the column chunks of the current row group (by column ordinal), for SkipPages to jump over, and
	//! the rows of the row group that are read. Reset by BeginRowGroup
	virtual void SetOffsetIndexes(const std::unordered_map<idx_t, ParquetOffsetIndex> &offset_indexes,
	                              const vector<ParquetRowRange> &row_ranges) {
	}
	//! Skips at most count rows of a top-level column by jumping over whole pages, without reading them. Returns the
	//! number of rows skipped; the others are skipped by reading them
	virtual idx_t SkipPages(ColumnReadContext &read_context, idx_t count) {
		return 0;
	}
	//! The rows that can be read before the next page starts, when known
	virtual idx_t PageRowsAvailable() const {
		return STANDARD_VECTOR_SIZE;
	}

	//! Reads the next count rows of the row group of a top-level column. Returns the number of rows read
	idx_t ReadRows(ColumnReadContext &read_context, idx_t count, cxx::Vector &result) {
		return Read(read_context, count, nullptr, nullptr, result);
	}

	const ParquetColumnSchema &Schema() const {
		return schema;
	}
	const string &FilePath() const {
		return file.GetPath();
	}
	uint8_t MaxDefine() const {
		return max_define;
	}
	uint8_t MaxRepeat() const {
		return max_repeat;
	}

protected:
	ParquetFile &file;
	const ParquetColumnSchema &schema;
	const ParquetOptions &options;
	uint8_t max_define;
	uint8_t max_repeat;
};

//! Reads the values of a leaf column: the pages of its column chunk
class PrimitiveColumnReader : public ColumnReader {
public:
	PrimitiveColumnReader(ParquetFile &file, const ParquetColumnSchema &schema, const ParquetOptions &options);
	~PrimitiveColumnReader() override;

	void BeginRowGroup(const RowGroup &row_group) override;
	idx_t Read(ColumnReadContext &read_context, idx_t num_values, uint8_t *define_out, uint8_t *repeat_out,
	           cxx::Vector &result) override;
	idx_t GroupRowsAvailable() const override {
		return rows_left_in_chunk;
	}
	idx_t TakeBytesRead() override {
		auto result = bytes_read;
		bytes_read = 0;
		return result;
	}
	void SetOffsetIndexes(const std::unordered_map<idx_t, ParquetOffsetIndex> &offset_indexes,
	                      const vector<ParquetRowRange> &row_ranges) override;
	idx_t SkipPages(ColumnReadContext &read_context, idx_t count) override;
	idx_t PageRowsAvailable() const override {
		return page_rows_available == 0 ? STANDARD_VECTOR_SIZE : page_rows_available;
	}

protected:
	enum class PageEncoding : uint8_t { PLAIN, DICTIONARY, RLE_BOOLEAN, DECODED_STRINGS };

	//! Whether the strings the reader produces may point into its data pages, which the vectors then keep alive
	virtual bool SharesPages() const {
		return false;
	}
	//! The buffer of the current data page when the reader shares its pages, and the bytes of the page in it
	std::shared_ptr<DecodeBuffer> shared_page;
	const char *shared_page_begin = nullptr;
	const char *shared_page_end = nullptr;

	//! Converts the dictionary of the column chunk, PLAIN-encoded in the buffer
	virtual void LoadDictionary(ByteBuffer &buffer, idx_t count) = 0;
	//! Reads count entries of the current page, of which the defines (nullptr when all are valid) say which are NULL,
	//! into the result at the offset
	virtual void ReadValues(idx_t count, const uint8_t *defines, idx_t valid_count, cxx::Vector &result,
	                        idx_t result_offset) = 0;

	//! The dictionary indexes of the next count values
	void ReadDictionaryIndexes(uint32_t *indexes, idx_t count, idx_t dictionary_size);
	//! The values of a page that the encoding stores in a form PLAIN is decoded from
	void DecodeTransposed(ByteBuffer &values, idx_t value_width);
	void DecodeDeltaBinaryPacked(ByteBuffer &values);
	void DecodeDeltaLengthByteArray(ByteBuffer &values);
	void DecodeDeltaByteArray(ByteBuffer &values);

	//! Whether the rest of the current PLAIN page is ASCII, so its strings need no UTF-8 check. As the C++ reader does,
	//! the first read of a page checks its strings one by one and the second scans what is left of the page
	bool PlainRemainderIsASCII();

	//! The values of the current page
	PageEncoding encoding = PageEncoding::PLAIN;
	//! Whether the page is stored PLAIN, so plain_values holds its bytes as written
	bool plain_page = false;
	ByteBuffer plain_values;
	uint8_t plain_bit_pos = 0;
	RleBpDecoder dictionary_indexes;
	RleBpDecoder boolean_values;
	vector<string_view> decoded_strings;
	DecodeBuffer delta_lengths;
	DecodeBuffer delta_suffixes;
	idx_t decoded_string_offset = 0;
	bool has_dictionary = false;

private:
	//! Reads the bytes the next page needs, on the first read of the chunk deciding whether to read it whole
	void LoadChunkBytes(ColumnReadContext &read_context);
	//! Whether a chunk read page by page should be read whole instead: only once the cache holds several pieces of
	//! it, a page that is read misses the cache, and the chunk fits a share of the memory limit
	bool ShouldReadChunkWhole(ColumnReadContext &read_context) const;
	void ReadNextPage(ColumnReadContext &read_context);
	//! Reads the next page of the chunk: returns whether it is a data page with values to read
	bool ReadPage(ColumnReadContext &read_context);
	//! Fails when the data page at the offset holds another number of values than the OffsetIndex promises
	void VerifyPageAgainstOffsetIndex(idx_t header_offset, const PageHeader &page_header) const;
	//! The body of a page, decompressed if needed. Points into the prefetched chunk when the page is stored
	//! uncompressed
	const_data_ptr_t ReadPageBody(ColumnReadContext &read_context, const PageHeader &page_header, DecodeBuffer &target);
	void PrepareDataPage(ColumnReadContext &read_context, const PageHeader &page_header);
	//! The encryption module at the offset of the file: from the prefetched chunk, or read into module_buffer
	const_data_ptr_t ReadModule(idx_t offset, idx_t &module_size);
	//! Reads the header of the next page at read_offset, decrypting it if the file is encrypted
	void ReadPageHeader(ColumnReadContext &read_context, PageHeader &page_header);
	//! The bytes of a page body in the file, with the framing of an encrypted one
	idx_t OnDiskPageSize(const PageHeader &page_header) const;
	//! The bytes of the (decrypted) body of a page, as compressed
	idx_t PageBodySize(const PageHeader &page_header) const;

	std::shared_ptr<ThriftFileTransport> transport;
	unique_ptr<ThriftFileProtocol> protocol;
	unique_ptr<duckdb_parquet::ParquetArena> header_arena;
	const ColumnChunk *chunk = nullptr;
	idx_t read_offset = 0;
	idx_t rows_left_in_chunk = 0;
	idx_t page_rows_available = 0;
	RleBpDecoder defines_decoder;
	RleBpDecoder repeats_decoder;
	bool page_has_defines = false;
	enum class PlainASCII : uint8_t { FIRST_READ, CHECK_REMAINDER, ASCII, NOT_ASCII };
	PlainASCII plain_ascii = PlainASCII::FIRST_READ;
	idx_t bytes_read = 0;
	//! The pages of the column chunk, when the page index rules out some of its rows
	const ParquetOffsetIndex *offset_index = nullptr;
	//! For each page of the offset index, whether it holds rows that are read
	vector<bool> page_needed;
	//! Where the column chunk lies in the file
	idx_t chunk_start = 0;
	idx_t chunk_size = 0;
	//! Whether the first read of the chunk decided how to read it, and whether it reads it page by page
	bool chunk_loaded = false;
	bool read_by_page = false;
	//! The context of the read in progress, for the buffers to allocate with
	const Context *active_context = nullptr;
	//! The reservation of the small buffers of the reader, which only touch it when they resize
	SmallBufferAccount small_buffers;

	//! The state of the encryption of the column chunk: the ordinals its modules authenticate
	bool encrypted = false;
	int16_t row_group_ordinal = 0;
	uint16_t page_ordinal = 0;
	int16_t header_page_ordinal = -1;
	DecodeBuffer module_buffer;
	DecodeBuffer decrypted_header;
	DecodeBuffer decrypted_body;

	//! The buffers of the current page, and of the dictionary of the chunk
	DecodeBuffer page_buffer;
	DecodeBuffer compressed_buffer;
	DecodeBuffer decoded_buffer;
	vector<uint8_t> defines_buffer;
	DecodeBuffer dictionary_page_buffer;
	//! The page buffers a reader that shares its pages reuses once no vector holds them
	vector<std::shared_ptr<DecodeBuffer>> shared_page_pool;
};

//! The reader of a column of the file, and of the columns nested in it. Throws for the columns of types that are not
//! read yet
unique_ptr<ColumnReader> CreateColumnReader(Context &context, ParquetFile &file, const ParquetColumnSchema &schema,
                                            const ParquetOptions &options);

} // namespace parquet_v2
} // namespace duckdb
