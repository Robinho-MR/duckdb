//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_reader.hpp
//
// Reads the values of the columns of a Parquet file: the pages of a column chunk, decompressed and decoded into the
// vectors of a chunk. Reads the columns that are not nested.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_decoding.hpp"
#include "parquet_file.hpp"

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
};

//! Reads the values of one column of a file, one row group at a time
class ColumnReader {
public:
	ColumnReader(ParquetFile &file, const ParquetColumnSchema &schema, const ParquetOptions &options);
	virtual ~ColumnReader();

	//! Starts reading the chunk of the column in a row group of the file
	void BeginRowGroup(const RowGroup &row_group);
	//! Reads the next count (at most STANDARD_VECTOR_SIZE) rows of the row group into the vector
	void Read(ColumnReadContext &read_context, idx_t count, cxx::Vector &result);
	//! The bytes of the file read since the last call
	idx_t TakeBytesRead() {
		auto result = bytes_read;
		bytes_read = 0;
		return result;
	}

	const ParquetColumnSchema &Schema() const {
		return schema;
	}
	const string &FilePath() const {
		return file.GetPath();
	}

protected:
	enum class PageEncoding : uint8_t { PLAIN, DICTIONARY, RLE_BOOLEAN, DECODED_STRINGS };

	//! Converts the dictionary of the column chunk, PLAIN-encoded in the buffer
	virtual void LoadDictionary(ByteBuffer &buffer, idx_t count) = 0;
	//! Reads count rows of the current page, of which the defines (nullptr when all are valid) say which are NULL,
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

	ParquetFile &file;
	const ParquetColumnSchema &schema;
	const ParquetOptions &options;
	uint8_t max_define;

	//! The values of the current page
	PageEncoding encoding = PageEncoding::PLAIN;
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
	void ReadNextPage(ColumnReadContext &read_context);
	//! The body of a page, decompressed if needed. Points into the prefetched chunk when the page is stored
	//! uncompressed
	const_data_ptr_t ReadPageBody(ColumnReadContext &read_context, const PageHeader &page_header, DecodeBuffer &target);
	void PrepareDataPage(ColumnReadContext &read_context, const PageHeader &page_header);

	std::shared_ptr<ThriftFileTransport> transport;
	unique_ptr<ThriftFileProtocol> protocol;
	unique_ptr<duckdb_parquet::ParquetArena> header_arena;
	const ColumnChunk *chunk = nullptr;
	idx_t read_offset = 0;
	idx_t rows_left_in_chunk = 0;
	idx_t page_rows_available = 0;
	RleBpDecoder defines_decoder;
	bool page_has_defines = false;
	idx_t bytes_read = 0;

	//! The buffers of the current page, and of the dictionary of the chunk
	DecodeBuffer page_buffer;
	DecodeBuffer compressed_buffer;
	DecodeBuffer decoded_buffer;
	vector<uint8_t> defines_buffer;
	DecodeBuffer dictionary_page_buffer;
};

//! The reader of a column of the file. Throws for columns of types that are not read yet (nested ones)
unique_ptr<ColumnReader> CreateColumnReader(ParquetFile &file, const ParquetColumnSchema &schema,
                                            const ParquetOptions &options);

} // namespace parquet_v2
} // namespace duckdb
