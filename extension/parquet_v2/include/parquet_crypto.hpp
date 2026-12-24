//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_crypto.hpp
//
// Parquet modular encryption on read: the keys add_parquet_key registers, the footer key an encryption_config names,
// and the AES-GCM modules (footer, page headers, page bodies) with their additional authenticated data.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"
#include "parquet_types.h"

#include "thrift/protocol/TCompactProtocol.h"
#include "thrift/transport/TBufferTransports.h"

#include <map>

namespace duckdb {
namespace parquet_v2 {

struct ParquetCrypto {
	//! The framing of a module: its length, the nonce before the ciphertext and the tag after it
	static constexpr idx_t LENGTH_BYTES = 4;
	static constexpr idx_t NONCE_BYTES = 12;
	static constexpr idx_t TAG_BYTES = 16;
	static constexpr idx_t FRAMING_BYTES = LENGTH_BYTES + NONCE_BYTES + TAG_BYTES;

	//! The module types of the additional authenticated data
	static constexpr int8_t FOOTER = 0;
	static constexpr int8_t COLUMN_META_DATA = 1;
	static constexpr int8_t DATA_PAGE = 2;
	static constexpr int8_t DICTIONARY_PAGE = 3;
	static constexpr int8_t DATA_PAGE_HEADER = 4;
	static constexpr int8_t DICTIONARY_PAGE_HEADER = 5;
	static constexpr int8_t COLUMN_INDEX = 6;
	static constexpr int8_t OFFSET_INDEX = 7;
	static constexpr int8_t BLOOM_FILTER_HEADER = 8;
	static constexpr int8_t BLOOM_FILTER_BITSET = 9;

	//! The module of the header of the page_ordinal-th page of a column chunk
	static int8_t GetModuleHeader(const duckdb_parquet::ColumnChunk &chunk, uint16_t page_ordinal);
	//! The module of the body of a page
	static int8_t GetModule(const duckdb_parquet::ColumnChunk &chunk, duckdb_parquet::PageType::type page_type);
	//! The page ordinal a module's additional authenticated data holds, -1 when it holds none
	static int16_t GetFinalPageOrdinal(const duckdb_parquet::ColumnChunk &chunk, int8_t module, uint16_t page_ordinal);
	//! The additional authenticated data of a module: empty when the file has no unique identifier, as the files
	//! older DuckDB versions wrote. A negative ordinal is left out
	static string ModuleAAD(const string &file_aad, int8_t module, int16_t row_group_ordinal = -1,
	                        int16_t column_ordinal = -1, int16_t page_ordinal = -1);

	//! The bytes a module takes up in the file, from its length prefix
	static idx_t ModuleSize(const_data_ptr_t length_prefix);
	//! Decrypts the module at `module` into `out`, which receives its plaintext of exactly `plaintext_size` bytes
	static void DecryptModule(Context &context, const string &key, const string &aad, const_data_ptr_t module,
	                          data_ptr_t out, idx_t plaintext_size);
	//! Something that tells keys apart without holding them, to compare the key a cached footer was decrypted with
	static string KeyFingerprint(Context &context, const string &key);
};

//! The keys registered with add_parquet_key, shared through the object cache
struct ParquetKeys {
	std::mutex lock;
	std::map<string, string> keys;

	static std::shared_ptr<ParquetKeys> Get(Context &context);
};

//! The footer key an encryption_config names (footer_key) or holds (footer_key_value)
string ParseEncryptionConfig(Context &context, const Value &config);

//! A Thrift transport over bytes in memory: a decrypted module
class ThriftMemoryTransport : public duckdb_apache::thrift::transport::TVirtualTransport<ThriftMemoryTransport> {
public:
	ThriftMemoryTransport(const_data_ptr_t data_p, idx_t size_p) : data(data_p), size(size_p) {
	}

	uint32_t read(uint8_t *buf, uint32_t len) {
		const auto read_size = std::min<idx_t>(len, size - offset);
		if (read_size > 0) {
			std::memcpy(buf, data + offset, read_size);
			offset += read_size;
		}
		return static_cast<uint32_t>(read_size);
	}

private:
	const_data_ptr_t data;
	idx_t size;
	idx_t offset = 0;
};

using ThriftMemoryProtocol = duckdb_apache::thrift::protocol::TCompactProtocolT<ThriftMemoryTransport>;

//! Reads a Thrift object from a decrypted module
template <class T>
void ReadDecrypted(T &object, const_data_ptr_t data, idx_t size) {
	auto limit = std::min<idx_t>(size, static_cast<idx_t>(std::numeric_limits<int32_t>::max()));
	ThriftMemoryProtocol protocol(std::make_shared<ThriftMemoryTransport>(data, size), 0, static_cast<int32_t>(limit));
	object.read(&protocol);
}

} // namespace parquet_v2
} // namespace duckdb
