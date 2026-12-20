#include "parquet_crypto.hpp"

namespace duckdb {
namespace parquet_v2 {

using duckdb_parquet::PageType;

//===--------------------------------------------------------------------===//
// Modules
//===--------------------------------------------------------------------===//
int8_t ParquetCrypto::GetModuleHeader(const duckdb_parquet::ColumnChunk &chunk, uint16_t page_ordinal) {
	if (page_ordinal > 0) {
		return DATA_PAGE_HEADER;
	}
	// a column chunk has at most one dictionary or index page, before its data pages
	if (chunk.meta_data.__isset.dictionary_page_offset) {
		return DICTIONARY_PAGE_HEADER;
	}
	if (chunk.meta_data.__isset.index_page_offset) {
		return OFFSET_INDEX;
	}
	return DATA_PAGE_HEADER;
}

int8_t ParquetCrypto::GetModule(const duckdb_parquet::ColumnChunk &chunk, PageType::type page_type) {
	switch (page_type) {
	case PageType::DATA_PAGE:
	case PageType::DATA_PAGE_V2:
		return DATA_PAGE;
	case PageType::DICTIONARY_PAGE:
		return DICTIONARY_PAGE;
	case PageType::INDEX_PAGE:
		if (chunk.meta_data.__isset.index_page_offset) {
			return OFFSET_INDEX;
		}
		return COLUMN_INDEX;
	default:
		throw cxx::InvalidInputException("Module not found");
	}
}

static int16_t CheckedPageOrdinal(uint16_t page_ordinal) {
	constexpr auto max_ordinal = std::numeric_limits<int16_t>::max();
	if (page_ordinal > static_cast<uint16_t>(max_ordinal)) {
		Throw<cxx::InvalidInputException>("An encrypted column chunk has more than %d data pages, exceeding the "
		                                  "maximum page ordinal supported by Parquet modular encryption",
		                                  max_ordinal + 1);
	}
	return static_cast<int16_t>(page_ordinal);
}

int16_t ParquetCrypto::GetFinalPageOrdinal(const duckdb_parquet::ColumnChunk &chunk, int8_t module,
                                           uint16_t page_ordinal) {
	switch (module) {
	case DATA_PAGE_HEADER:
		if (chunk.meta_data.__isset.dictionary_page_offset || chunk.meta_data.__isset.index_page_offset) {
			page_ordinal -= 1;
		}
		return CheckedPageOrdinal(page_ordinal);
	case DATA_PAGE:
		return CheckedPageOrdinal(page_ordinal);
	default:
		return -1;
	}
}

template <class T>
static void AppendLittleEndian(string &target, T value) {
	char bytes[sizeof(T)];
	std::memcpy(bytes, &value, sizeof(T));
	target.append(bytes, sizeof(T));
}

string ParquetCrypto::ModuleAAD(const string &file_aad, int8_t module, int16_t row_group_ordinal,
                                int16_t column_ordinal, int16_t page_ordinal) {
	if (file_aad.empty()) {
		return string();
	}
	// the unique file identifier, then the module type and the ordinals of the module
	auto result = file_aad;
	AppendLittleEndian<int8_t>(result, module);
	if (row_group_ordinal < 0) {
		if (module != FOOTER) {
			throw cxx::InvalidInputException("Parquet Encryption: Row group not initialized");
		}
		return result;
	}
	AppendLittleEndian<int16_t>(result, row_group_ordinal);
	if (column_ordinal < 0) {
		return result;
	}
	AppendLittleEndian<int16_t>(result, column_ordinal);
	if (page_ordinal < 0) {
		return result;
	}
	AppendLittleEndian<int16_t>(result, page_ordinal);
	return result;
}

idx_t ParquetCrypto::ModuleSize(const_data_ptr_t length_prefix) {
	auto total_bytes = Load<uint32_t>(length_prefix);
	if (total_bytes < NONCE_BYTES + TAG_BYTES) {
		Throw<cxx::InvalidInputException>("Encoded ciphertext length %d is smaller than the nonce and tag",
		                                  static_cast<int32_t>(total_bytes));
	}
	return LENGTH_BYTES + total_bytes;
}

void ParquetCrypto::DecryptModule(Context &context, const string &key, const string &aad, const_data_ptr_t module,
                                  data_ptr_t out, idx_t plaintext_size) {
	const auto ciphertext_size = ModuleSize(module) - FRAMING_BYTES;
	// the page header and the module must agree on the decrypted size before decrypting
	if (ciphertext_size != plaintext_size) {
		Throw<cxx::DataCorruptionException>(
		    "Encrypted Parquet module size mismatch (expected %u bytes, actual %u bytes)",
		    static_cast<uint32_t>(plaintext_size), static_cast<uint32_t>(ciphertext_size));
	}
	auto cipher = context.CreateCipher(cxx::CryptoCipher::AES_GCM, cxx::CryptoMode::DECRYPT,
	                                   reinterpret_cast<const uint8_t *>(key.data()), key.size());
	auto nonce = module + LENGTH_BYTES;
	cipher.Init(nonce, NONCE_BYTES, aad.empty() ? nullptr : reinterpret_cast<const uint8_t *>(aad.data()), aad.size());
	auto ciphertext = nonce + NONCE_BYTES;
	if (ciphertext_size > 0) {
		cipher.Update(ciphertext, ciphertext_size, out, plaintext_size);
	}
	// the tag is only taken from the module, never written
	uint8_t tag[TAG_BYTES];
	std::memcpy(tag, ciphertext + ciphertext_size, TAG_BYTES);
	cipher.Finalize(tag, TAG_BYTES);
}

string ParquetCrypto::KeyFingerprint(Context &context, const string &key) {
	// the keystream of the key at a fixed nonce: AES is a pseudorandom function of the key
	static constexpr idx_t FINGERPRINT_BYTES = 32;
	auto cipher = context.CreateCipher(cxx::CryptoCipher::AES_GCM, cxx::CryptoMode::DECRYPT,
	                                   reinterpret_cast<const uint8_t *>(key.data()), key.size());
	const uint8_t nonce[NONCE_BYTES] = {};
	cipher.Init(nonce, NONCE_BYTES);
	const uint8_t zeros[FINGERPRINT_BYTES] = {};
	uint8_t fingerprint[FINGERPRINT_BYTES];
	cipher.Update(zeros, FINGERPRINT_BYTES, fingerprint, FINGERPRINT_BYTES);
	return string(reinterpret_cast<const char *>(fingerprint), FINGERPRINT_BYTES);
}

//===--------------------------------------------------------------------===//
// Keys
//===--------------------------------------------------------------------===//
static constexpr const char *PARQUET_KEYS_TYPE = "parquet_keys";

std::shared_ptr<ParquetKeys> ParquetKeys::Get(Context &context) {
	return context.GetObjectCache().GetOrCreate<ParquetKeys>(PARQUET_KEYS_TYPE, PARQUET_KEYS_TYPE,
	                                                         [](idx_t &) { return std::make_shared<ParquetKeys>(); });
}

static string CastToString(Factory &factory, const Value &value, LogicalTypeId type) {
	auto cast = value.Cast(factory, factory.CreateType(type));
	if (type == LogicalTypeId::BLOB) {
		return string(static_cast<string_view>(cast.Get<blob_t>()));
	}
	return string(static_cast<string_view>(cast.Get<varchar_t>()));
}

string ParseEncryptionConfig(Context &context, const Value &config) {
	auto &factory = context.GetFactory();
	auto type = config.GetLogicalType();
	if (type.GetTypeId() != LogicalTypeId::STRUCT) {
		throw cxx::BinderException("Parquet encryption_config must be of type STRUCT");
	}
	string footer_key;
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		auto name = type.GetStructChildName(i);
		auto child = config.GetChild(i);
		if ((name == "footer_key" || name == "footer_key_value") && child.IsNull()) {
			Throw<cxx::BinderException>("Parquet encryption_config %s cannot be NULL", name);
		}
		if (name == "footer_key") {
			auto key_name = CastToString(factory, child, LogicalTypeId::VARCHAR);
			auto keys = ParquetKeys::Get(context);
			std::lock_guard<std::mutex> guard(keys->lock);
			auto entry = keys->keys.find(key_name);
			if (entry == keys->keys.end()) {
				Throw<cxx::BinderException>(
				    "No key with name \"%s\" exists. Add it with PRAGMA add_parquet_key('<key_name>','<key>');",
				    key_name);
			}
			footer_key = entry->second;
		} else if (name == "footer_key_value") {
			footer_key = CastToString(factory, child, LogicalTypeId::BLOB);
		} else if (name == "column_keys") {
			throw cxx::NotImplementedException("Parquet encryption_config column_keys not yet implemented");
		} else {
			Throw<cxx::BinderException>("Unknown key in encryption_config %s", name);
		}
	}
	return footer_key;
}

} // namespace parquet_v2
} // namespace duckdb
