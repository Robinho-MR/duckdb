#include "parquet_file.hpp"

#include "parquet_crypto.hpp"
#include "parquet_statistics.hpp"

#include "yyjson.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace duckdb {
namespace parquet_v2 {

using namespace duckdb_yyjson; // NOLINT

//===--------------------------------------------------------------------===//
// Options
//===--------------------------------------------------------------------===//
static bool GetBooleanSetting(Context &context, const char *name, bool default_value) {
	auto option = context.GetConfig().TryGetOption(name);
	if (!option || option->value.IsNull()) {
		return default_value;
	}
	return option->value.Get<bool>();
}

ParquetOptions::ParquetOptions(Context &context) {
	binary_as_string = GetBooleanSetting(context, "binary_as_string", false);
	variant_legacy_encoding = GetBooleanSetting(context, "debug_delta_only_variant_encoding_enabled", false);
	geoparquet_conversion = GetBooleanSetting(context, "enable_geoparquet_conversion", false);
	metadata_cache = GetBooleanSetting(context, "parquet_metadata_cache", false);
	prefetching = !GetBooleanSetting(context, "disable_parquet_prefetching", false);
	can_have_nan = GetBooleanSetting(context, "parquet_can_have_nan", false);
}

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
LogicalType Types::List(Factory &factory, const LogicalType &child) {
	vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, child));
	return factory.CreateType(LogicalTypeId::LIST, params);
}

LogicalType Types::Map(Factory &factory, const LogicalType &key, const LogicalType &value) {
	vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, key));
	params.emplace_back(Value::Create(factory, value));
	return factory.CreateType(LogicalTypeId::MAP, params);
}

LogicalType Types::Struct(Factory &factory, const vector<std::pair<string, const LogicalType *>> &children) {
	// a type parameter with an empty name is positional, so the field names go through a STRUCT value instead
	vector<std::pair<string, Value>> fields;
	fields.reserve(children.size());
	for (auto &child : children) {
		fields.emplace_back(MaskInvalidUTF8(child.first), Value::CreateNull(factory, *child.second));
	}
	return Value::CreateStruct(factory, fields).GetLogicalType();
}

LogicalType Types::Decimal(Factory &factory, uint32_t width, uint32_t scale) {
	return factory.ParseType(Format("DECIMAL(%u, %u)", width, scale));
}

LogicalType Types::JSON(Factory &factory) {
	return factory.CreateType(LogicalTypeId::VARCHAR).WithAlias(factory, "JSON");
}

static string SQLQuote(const string &text) {
	string result = "'";
	for (auto c : text) {
		if (c == '\'') {
			result += '\'';
		}
		result += c;
	}
	return result + "'";
}

LogicalType Types::Geometry(Factory &factory, bool is_geography, const string &crs) {
	const char *name = is_geography ? "GEOGRAPHY" : "GEOMETRY";
	if (!crs.empty()) {
		// binding the type identifies the coordinate system; one that is not recognized is dropped
		try {
			return factory.ParseType(string(name) + "(" + SQLQuote(crs) + ")");
		} catch (std::exception &) {
		}
	}
	return factory.ParseType(name);
}

idx_t DecimalStorageSize(uint32_t width) {
	if (width <= 4) {
		return 2;
	}
	if (width <= 9) {
		return 4;
	}
	if (width <= 18) {
		return 8;
	}
	if (width <= 38) {
		return 16;
	}
	return 0;
}

//===--------------------------------------------------------------------===//
// GeoParquet metadata
//===--------------------------------------------------------------------===//
static unique_ptr<GeoParquetMetadata> TryReadGeoParquetMetadata(const FileMetaData &file_meta_data,
                                                                const ParquetOptions &options) {
	if (!options.geoparquet_conversion) {
		return nullptr;
	}
	for (auto &kv : file_meta_data.key_value_metadata) {
		if (kv.key != "geo") {
			continue;
		}
		const auto geo_metadata = yyjson_read(kv.value.c_str(), kv.value.size(), 0);
		if (!geo_metadata) {
			return nullptr;
		}
		try {
			const auto root = yyjson_doc_get_root(geo_metadata);
			if (!yyjson_is_obj(root)) {
				throw cxx::InvalidInputException("Geoparquet metadata is not an object");
			}
			auto result = make_uniq<GeoParquetMetadata>();
			const auto version_val = yyjson_obj_get(root, "version");
			if (!yyjson_is_str(version_val)) {
				throw cxx::InvalidInputException("Geoparquet metadata does not have a version");
			}
			string version = yyjson_get_str(version_val);
			if (StringUtil::StartsWith(version, "3")) {
				Throw<cxx::InvalidInputException>("Geoparquet version %s is not supported", version);
			}
			const auto columns_val = yyjson_obj_get(root, "columns");
			if (!yyjson_is_obj(columns_val)) {
				throw cxx::InvalidInputException("Geoparquet metadata does not have a columns object");
			}
			yyjson_obj_iter iter = yyjson_obj_iter_with(columns_val);
			yyjson_val *column_key;
			while ((column_key = yyjson_obj_iter_next(&iter))) {
				const auto column_val = yyjson_obj_iter_get_val(column_key);
				const string column_name = yyjson_get_str(column_key);
				auto &column = result->columns[column_name];
				if (!yyjson_is_obj(column_val)) {
					Throw<cxx::InvalidInputException>("Geoparquet column '%s' is not an object", column_name);
				}
				const auto encoding_val = yyjson_obj_get(column_val, "encoding");
				if (!yyjson_is_str(encoding_val)) {
					Throw<cxx::InvalidInputException>("Geoparquet column '%s' does not have an encoding", column_name);
				}
				const string encoding_str = yyjson_get_str(encoding_val);
				static constexpr const char *ENCODINGS[] = {"WKB",        "point",           "linestring",  "polygon",
				                                            "multipoint", "multilinestring", "multipolygon"};
				if (std::find_if(std::begin(ENCODINGS), std::end(ENCODINGS),
				                 [&](const char *e) { return encoding_str == e; }) == std::end(ENCODINGS)) {
					Throw<cxx::InvalidInputException>("Geoparquet column '%s' has an unsupported encoding",
					                                  column_name);
				}
				const auto geometry_types_val = yyjson_obj_get(column_val, "geometry_types");
				if (!yyjson_is_arr(geometry_types_val)) {
					Throw<cxx::InvalidInputException>("Geoparquet column '%s' does not have geometry types",
					                                  column_name);
				}
				const auto edges_val = yyjson_obj_get(column_val, "edges");
				if (edges_val && !yyjson_is_null(edges_val)) {
					if (!yyjson_is_str(edges_val)) {
						Throw<cxx::InvalidInputException>("Geoparquet column '%s' has invalid edges", column_name);
					}
					if (strcmp(yyjson_get_str(edges_val), "planar") != 0) {
						column.is_geography = true;
					}
				}
				const auto crs_val = yyjson_obj_get(column_val, "crs");
				if (crs_val && !yyjson_is_null(crs_val)) {
					if (!yyjson_is_obj(crs_val)) {
						Throw<cxx::InvalidInputException>("Geoparquet column '%s' has invalid CRS", column_name);
					}
					size_t crs_json_len = 0;
					const auto crs_json = yyjson_val_write(crs_val, 0, &crs_json_len);
					column.projjson = string(crs_json, crs_json_len);
					free(crs_json);
				} else if (!crs_val) {
					// GeoParquet's default: identified the same as its PROJJSON definition
					column.projjson = "OGC:CRS84";
				}
			}
			yyjson_doc_free(geo_metadata);
			return result;
		} catch (...) {
			yyjson_doc_free(geo_metadata);
			throw;
		}
	}
	return nullptr;
}

//===--------------------------------------------------------------------===//
// Footer
//===--------------------------------------------------------------------===//
static void ParseParquetFooter(const_data_ptr_t buffer, const string &file_path, idx_t file_size, idx_t &footer_len,
                               bool &footer_encrypted) {
	if (memcmp(buffer + 4, "PAR1", 4) == 0) {
		footer_encrypted = false;
	} else if (memcmp(buffer + 4, "PARE", 4) == 0) {
		footer_encrypted = true;
	} else {
		Throw<cxx::InvalidInputException>("No magic bytes found at end of file '%s'", file_path);
	}
	footer_len = Load<uint32_t>(buffer);
	if (footer_len == 0 || file_size < 12 + footer_len) {
		Throw<cxx::DataCorruptionException>("Footer length error in file '%s'", file_path);
	}
}

static std::shared_ptr<ParquetFileMetadata> LoadMetadata(Context &context, cxx::FileHandle &handle, const string &path,
                                                         idx_t file_size, const ParquetOptions &options) {
	if (file_size < 12) {
		Throw<cxx::InvalidInputException>("File '%s' too small to be a Parquet file", path);
	}
	auto transport = std::make_shared<ThriftFileTransport>(handle, path, file_size);
	if (options.footer_size) {
		auto provided_footer_len = *options.footer_size;
		if (provided_footer_len == 0 || provided_footer_len > std::numeric_limits<uint32_t>::max() ||
		    file_size < 12 + provided_footer_len) {
			Throw<cxx::InvalidInputException>("Invalid footer length provided for file '%s'", path);
		}
	}
	// read the end of the file in one go: the footer is likely in it
	static constexpr idx_t ESTIMATED_FOOTER_RATIO = 1000;
	static constexpr idx_t MIN_PREFETCH_SIZE = 16384;
	static constexpr idx_t MAX_PREFETCH_SIZE = 262144;
	idx_t prefetch_size = 8;
	if (options.footer_size) {
		// the footer and its tail in one read
		prefetch_size = *options.footer_size + 8;
	} else if (options.prefetching) {
		prefetch_size = std::min(std::max(file_size / ESTIMATED_FOOTER_RATIO, MIN_PREFETCH_SIZE), MAX_PREFETCH_SIZE);
		idx_t power = 1;
		while (power < prefetch_size) {
			power *= 2;
		}
		prefetch_size = std::min(power, file_size);
	}
	transport->Prefetch(file_size - prefetch_size, prefetch_size);
	uint8_t footer_tail[8];
	transport->SetLocation(file_size - 8);
	transport->read(footer_tail, 8);

	idx_t footer_len;
	bool footer_encrypted;
	ParseParquetFooter(footer_tail, path, file_size, footer_len, footer_encrypted);
	if (options.footer_size && footer_len != *options.footer_size) {
		Throw<cxx::InvalidInputException>(
		    "Parquet footer length stored in file is not equal to footer length provided");
	}
	if (!footer_encrypted && options.footer_key) {
		Throw<cxx::InvalidInputException>("File '%s' is not encrypted, but 'encryption_config' was set", path);
	}
	if (footer_encrypted && !options.footer_key) {
		Throw<cxx::InvalidInputException>("File '%s' is encrypted, but 'encryption_config' was not set", path);
	}
	auto metadata_pos = file_size - (footer_len + 8);
	if (footer_len > prefetch_size - 8) {
		transport->Prefetch(metadata_pos, footer_len);
	}
	transport->SetLocation(metadata_pos);

	// a list cannot hold more elements than the footer has bytes
	auto limit = std::min<idx_t>(footer_len, static_cast<idx_t>(std::numeric_limits<int32_t>::max()));
	ThriftFileProtocol protocol(transport, 0, static_cast<int32_t>(limit));

	auto result = std::make_shared<ParquetFileMetadata>();
	if (footer_encrypted) {
		duckdb_parquet::FileCryptoMetaData crypto_metadata(result->arena);
		crypto_metadata.read(&protocol);
		if (crypto_metadata.encryption_algorithm.__isset.AES_GCM_CTR_V1) {
			Throw<cxx::InvalidInputException>(
			    "File '%s' is encrypted with AES_GCM_CTR_V1, but only AES_GCM_V1 is supported", path);
		}
		auto &file_aad = crypto_metadata.encryption_algorithm.AES_GCM_V1.aad_file_unique;
		result->encrypted = true;
		result->file_aad = string(file_aad.data(), file_aad.size());
		result->key_fingerprint = ParquetCrypto::KeyFingerprint(context, *options.footer_key);
		// the encrypted footer follows the crypto metadata, up to the footer length
		auto module_pos = transport->GetLocation();
		uint8_t length_prefix[ParquetCrypto::LENGTH_BYTES];
		transport->read(length_prefix, ParquetCrypto::LENGTH_BYTES);
		auto module_size = ParquetCrypto::ModuleSize(length_prefix);
		if (module_pos + module_size > file_size - 8) {
			Throw<cxx::DataCorruptionException>("Footer length error in file '%s'", path);
		}
		vector<uint8_t> module(module_size);
		transport->SetLocation(module_pos);
		transport->read(module.data(), static_cast<uint32_t>(module_size));
		vector<uint8_t> plaintext(module_size - ParquetCrypto::FRAMING_BYTES);
		auto aad = ParquetCrypto::ModuleAAD(result->file_aad, ParquetCrypto::FOOTER);
		ParquetCrypto::DecryptModule(context, *options.footer_key, aad, module.data(), plaintext.data(),
		                             plaintext.size());
		ReadDecrypted(result->file_metadata, plaintext.data(), plaintext.size());
	} else {
		result->file_metadata.read(&protocol);
	}
	if (result->file_metadata.num_rows < 0) {
		Throw<cxx::InvalidInputException>("Failed to read Parquet file \"%s\": has negative number of rows", path);
	}
	result->footer_size = footer_len;
	result->file_size = file_size;
	result->geo_metadata = TryReadGeoParquetMetadata(result->file_metadata, options);
	return result;
}

static constexpr const char *METADATA_CACHE_TYPE = "parquet_v2_metadata";

ParquetFile::ParquetFile(Context &context, const string &path_p, const ParquetOptions &options_p)
    : path(path_p), options(options_p) {
	auto fs = context.GetFileSystem();
	Open(context, make_uniq<cxx::FileHandle>(
	                  fs.OpenFile(path, {cxx::FileFlags::READ, cxx::FileFlags::PARALLEL_ACCESS,
	                                     cxx::FileFlags::EXTERNAL_FILE_CACHE, cxx::FileFlags::EXACT_READS})));
}

ParquetFile::ParquetFile(Context &context, const Value &file, const ParquetOptions &options_p)
    : path(cxx::GetFilePath(file)), options(options_p) {
	auto fs = context.GetFileSystem();
	auto metadata = cxx::FileMetadata::Create();
	metadata.SetValues(file);
	// a lake format can hand the key of a file along with it
	if (auto key = metadata.GetValue("encryption_key")) {
		if (!key->IsNull()) {
			auto is_blob = key->GetLogicalType().GetTypeId() == LogicalTypeId::BLOB;
			options.footer_key = is_blob ? string(static_cast<string_view>(key->Get<blob_t>()))
			                             : string(static_cast<string_view>(key->Get<varchar_t>()));
		}
	}
	// and the length of its footer, which is then read without reading the end of the file first
	if (auto footer_size = metadata.GetValue("footer_size")) {
		if (!footer_size->IsNull()) {
			auto &factory = context.GetFactory();
			auto length = footer_size->Cast(factory, factory.CreateType(LogicalTypeId::UBIGINT)).Get<uint64_t>();
			if (length > std::numeric_limits<uint32_t>::max()) {
				Throw<cxx::InvalidInputException>("Invalid footer length provided for file '%s'", path);
			}
			options.footer_size = static_cast<idx_t>(length);
		}
	}
	Open(context,
	     make_uniq<cxx::FileHandle>(fs.OpenFile(path,
	                                            {cxx::FileFlags::READ, cxx::FileFlags::PARALLEL_ACCESS,
	                                             cxx::FileFlags::EXTERNAL_FILE_CACHE, cxx::FileFlags::EXACT_READS},
	                                            metadata.AsView())));
}

void ParquetFile::Open(Context &context, unique_ptr<cxx::FileHandle> file_handle) {
	handle = std::move(file_handle);
	file_size = handle->Size();
	LoadFileMetadata(context);
	factory = &context.GetFactory();
	ParseRootSchema();
	factory = nullptr;
}

//! Whether a remote file system holds the path
static bool IsRemoteFile(const string &path) {
	auto separator = path.find("://");
	return separator != string::npos && path.compare(0, separator, "file") != 0;
}

static string GetStringSetting(Context &context, const char *name) {
	auto option = context.GetConfig().TryGetOption(name);
	if (!option || option->value.IsNull()) {
		return string();
	}
	return option->value.ToText();
}

//! Whether a cached footer is checked against the file, as the external file cache decides it for the file
static bool ValidateCachedMetadata(Context &context, const string &path) {
	const bool remote = IsRemoteFile(path);
	if (!remote && !GetBooleanSetting(context, "cache_local_files", false)) {
		// a file the external file cache does not hold is always checked
		return true;
	}
	auto mode = StringUtil::Lower(GetStringSetting(context, "validate_external_file_cache"));
	if (mode == "no_validation") {
		return false;
	}
	if (mode == "validate_remote") {
		return remote;
	}
	return true;
}

//! Whether a cached footer still describes the file, which was last modified then and has that version tag
static bool CachedMetadataIsValid(Context &context, const string &path, const ParquetFileMetadata &entry,
                                  const std::optional<cxx::timestamp_t> &last_modified, const string &version_tag) {
	if (!ValidateCachedMetadata(context, path)) {
		return true;
	}
	auto entry_version_tag = entry.version_tag.value_or(string());
	if (!version_tag.empty() || !entry_version_tag.empty()) {
		return version_tag == entry_version_tag;
	}
	if (!last_modified || !entry.last_modified || last_modified->micros != entry.last_modified->micros) {
		return false;
	}
	// a coarse file system clock can miss a change made within the same tick
	static constexpr int64_t LAST_MODIFIED_THRESHOLD = 10LL * 1000LL * 1000LL;
	auto now =
	    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
	        .count();
	return now >= last_modified->micros && now - last_modified->micros > LAST_MODIFIED_THRESHOLD;
}

void ParquetFile::LoadFileMetadata(Context &context) {
	if (!options.metadata_cache) {
		metadata = LoadMetadata(context, *handle, path, file_size, options);
	} else {
		// the cached footer is valid while the file is unchanged
		auto stat = handle->Stat();
		auto last_modified = stat.GetLastModified();
		auto version_tag = stat.GetVersionTag().value_or(string());
		auto cache = context.GetObjectCache();
		auto cached = cache.Get<ParquetFileMetadata>(METADATA_CACHE_TYPE, path);
		if (cached && CachedMetadataIsValid(context, path, *cached, last_modified, version_tag)) {
			metadata = std::move(cached);
		} else {
			auto loaded = LoadMetadata(context, *handle, path, file_size, options);
			loaded->last_modified = last_modified;
			loaded->version_tag = version_tag;
			// accounted like the C++ reader: the struct plus the arena the footer was parsed into
			const auto cache_size = sizeof(ParquetFileMetadata) + loaded->arena.AllocationSize();
			cache.Put<ParquetFileMetadata>(METADATA_CACHE_TYPE, path, loaded, cache_size);
			metadata = std::move(loaded);
		}
	}
	// a cached footer may have been read with another encryption_config than this one
	if (metadata->encrypted) {
		if (!options.footer_key) {
			Throw<cxx::InvalidInputException>("File '%s' is encrypted, but 'encryption_config' was not set", path);
		}
		if (metadata->key_fingerprint != ParquetCrypto::KeyFingerprint(context, *options.footer_key)) {
			throw cxx::InvalidInputException(
			    "Computed AES tag differs from read AES tag, are you using the right key?");
		}
	} else if (options.footer_key) {
		Throw<cxx::InvalidInputException>("File '%s' is not encrypted, but 'encryption_config' was set", path);
	}
}

ParquetFile::ParquetFile(Context &context, const string &path_p, const ParquetOptions &options_p,
                         std::shared_ptr<const ParquetFileMetadata> metadata_p)
    : path(path_p), options(options_p), metadata(std::move(metadata_p)) {
	file_size = metadata->file_size;
	factory = &context.GetFactory();
	ParseRootSchema();
	factory = nullptr;
}

std::shared_ptr<const ParquetFileMetadata> ParquetFile::GetCachedMetadata(Context &context, const Value &file,
                                                                          const ParquetOptions &options) {
	if (!options.metadata_cache) {
		return nullptr;
	}
	auto path = cxx::GetFilePath(file);
	auto cached = context.GetObjectCache().Get<ParquetFileMetadata>(METADATA_CACHE_TYPE, path);
	if (!cached) {
		return nullptr;
	}
	// what the file list knows about the file tells whether the footer is still valid, without opening the file
	auto file_metadata = cxx::FileMetadata::Create();
	file_metadata.SetValues(file);
	auto last_modified = file_metadata.GetLastModified();
	auto version_tag = file_metadata.GetVersionTag().value_or(string());
	if (ValidateCachedMetadata(context, path) && !last_modified && version_tag.empty()) {
		return nullptr;
	}
	if (!CachedMetadataIsValid(context, path, *cached, last_modified, version_tag)) {
		return nullptr;
	}
	// a footer decrypted with another key than this scan has does not describe what the scan reads
	if (cached->encrypted) {
		if (!options.footer_key ||
		    cached->key_fingerprint != ParquetCrypto::KeyFingerprint(context, *options.footer_key)) {
			return nullptr;
		}
	} else if (options.footer_key) {
		return nullptr;
	}
	return cached;
}

//===--------------------------------------------------------------------===//
// Logical types
//===--------------------------------------------------------------------===//
static LogicalTypeId TimestampLogicalType(ParquetExtraTypeInfo type_info, bool adjusted_to_utc) {
	if (type_info == ParquetExtraTypeInfo::UNIT_NS) {
		return adjusted_to_utc ? LogicalTypeId::TIMESTAMP_TZ_NS : LogicalTypeId::TIMESTAMP_NS;
	}
	return adjusted_to_utc ? LogicalTypeId::TIMESTAMP_TZ : LogicalTypeId::TIMESTAMP;
}

static LogicalTypeId TimeLogicalType(ParquetExtraTypeInfo type_info, bool adjusted_to_utc) {
	if (adjusted_to_utc) {
		return LogicalTypeId::TIME_TZ;
	}
	return type_info == ParquetExtraTypeInfo::UNIT_NS ? LogicalTypeId::TIME_NS : LogicalTypeId::TIME;
}

LogicalType ParquetFile::DeriveLogicalType(Factory &factory, const SchemaElement &s_ele,
                                           ParquetColumnSchema &schema) const {
	auto make = [&](LogicalTypeId id) {
		if (id == LogicalTypeId::SQLNULL) {
			// the factory creates no NULL type from its id, but parses its name
			return factory.ParseType("\"NULL\"");
		}
		return factory.CreateType(id);
	};
	if (s_ele.type == ParquetType::FIXED_LEN_BYTE_ARRAY && !s_ele.__isset.type_length) {
		throw cxx::IOException("FIXED_LEN_BYTE_ARRAY requires length to be set");
	}
	if (s_ele.__isset.type_length) {
		if (s_ele.type_length < 0) {
			Throw<cxx::IOException>("Invalid negative type_length %d for column \"%s\"", s_ele.type_length,
			                        string(s_ele.name));
		}
		schema.type_length = static_cast<uint32_t>(s_ele.type_length);
	}
	schema.parquet_type = s_ele.type;
	if (s_ele.__isset.logicalType) {
		if (s_ele.logicalType.__isset.UNKNOWN) {
			return make(LogicalTypeId::SQLNULL);
		} else if (s_ele.logicalType.__isset.UUID) {
			if (s_ele.type == ParquetType::FIXED_LEN_BYTE_ARRAY) {
				return make(LogicalTypeId::UUID);
			}
		} else if (s_ele.logicalType.__isset.FLOAT16) {
			if (s_ele.type == ParquetType::FIXED_LEN_BYTE_ARRAY && s_ele.type_length == 2) {
				schema.type_info = ParquetExtraTypeInfo::FLOAT16;
				return make(LogicalTypeId::FLOAT);
			}
		} else if (s_ele.logicalType.__isset.TIMESTAMP) {
			if (s_ele.logicalType.TIMESTAMP.unit.__isset.MILLIS) {
				schema.type_info = ParquetExtraTypeInfo::UNIT_MS;
			} else if (s_ele.logicalType.TIMESTAMP.unit.__isset.MICROS) {
				schema.type_info = ParquetExtraTypeInfo::UNIT_MICROS;
			} else if (s_ele.logicalType.TIMESTAMP.unit.__isset.NANOS) {
				schema.type_info = ParquetExtraTypeInfo::UNIT_NS;
			} else {
				throw cxx::NotImplementedException("Unimplemented TIMESTAMP encoding - missing UNIT");
			}
			return make(TimestampLogicalType(schema.type_info, s_ele.logicalType.TIMESTAMP.isAdjustedToUTC));
		} else if (s_ele.logicalType.__isset.TIME) {
			if (s_ele.logicalType.TIME.unit.__isset.MILLIS) {
				schema.type_info = ParquetExtraTypeInfo::UNIT_MS;
			} else if (s_ele.logicalType.TIME.unit.__isset.MICROS) {
				schema.type_info = ParquetExtraTypeInfo::UNIT_MICROS;
			} else if (s_ele.logicalType.TIME.unit.__isset.NANOS) {
				schema.type_info = ParquetExtraTypeInfo::UNIT_NS;
			} else {
				throw cxx::NotImplementedException("Unimplemented TIME encoding - missing UNIT");
			}
			return make(TimeLogicalType(schema.type_info, s_ele.logicalType.TIME.isAdjustedToUTC));
		}
	}
	if (s_ele.__isset.converted_type) {
		// Legacy NULL type, does no longer exist, but files are still around of course
		if (static_cast<uint8_t>(s_ele.converted_type) == 24) {
			return make(LogicalTypeId::SQLNULL);
		}
		auto require = [&](ParquetType::type expected, LogicalTypeId result, const char *message) {
			if (s_ele.type != expected) {
				throw cxx::IOException(message);
			}
			return make(result);
		};
		switch (s_ele.converted_type) {
		case ConvertedType::INT_8:
			return require(ParquetType::INT32, LogicalTypeId::TINYINT,
			               "INT8 converted type can only be set for value of Type::INT32");
		case ConvertedType::INT_16:
			return require(ParquetType::INT32, LogicalTypeId::SMALLINT,
			               "INT16 converted type can only be set for value of Type::INT32");
		case ConvertedType::INT_32:
			return require(ParquetType::INT32, LogicalTypeId::INTEGER,
			               "INT32 converted type can only be set for value of Type::INT32");
		case ConvertedType::INT_64:
			return require(ParquetType::INT64, LogicalTypeId::BIGINT,
			               "INT64 converted type can only be set for value of Type::INT32");
		case ConvertedType::UINT_8:
			return require(ParquetType::INT32, LogicalTypeId::UTINYINT,
			               "UINT8 converted type can only be set for value of Type::INT32");
		case ConvertedType::UINT_16:
			return require(ParquetType::INT32, LogicalTypeId::USMALLINT,
			               "UINT16 converted type can only be set for value of Type::INT32");
		case ConvertedType::UINT_32:
			return require(ParquetType::INT32, LogicalTypeId::UINTEGER,
			               "UINT32 converted type can only be set for value of Type::INT32");
		case ConvertedType::UINT_64:
			return require(ParquetType::INT64, LogicalTypeId::UBIGINT,
			               "UINT64 converted type can only be set for value of Type::INT64");
		case ConvertedType::DATE:
			return require(ParquetType::INT32, LogicalTypeId::DATE,
			               "DATE converted type can only be set for value of Type::INT32");
		case ConvertedType::TIMESTAMP_MICROS:
			schema.type_info = ParquetExtraTypeInfo::UNIT_MICROS;
			return require(ParquetType::INT64, LogicalTypeId::TIMESTAMP,
			               "TIMESTAMP converted type can only be set for value of Type::INT64");
		case ConvertedType::TIMESTAMP_MILLIS:
			schema.type_info = ParquetExtraTypeInfo::UNIT_MS;
			return require(ParquetType::INT64, LogicalTypeId::TIMESTAMP,
			               "TIMESTAMP converted type can only be set for value of Type::INT64");
		case ConvertedType::DECIMAL:
			if (!s_ele.__isset.precision || !s_ele.__isset.scale) {
				throw cxx::IOException("DECIMAL requires a length and scale specifier!");
			}
			if (s_ele.precision < 1 || s_ele.scale < 0 || s_ele.scale > s_ele.precision) {
				Throw<cxx::IOException>("Invalid DECIMAL precision %d and scale %d", s_ele.precision, s_ele.scale);
			}
			schema.type_scale = static_cast<uint32_t>(s_ele.scale);
			switch (s_ele.type) {
			case ParquetType::BYTE_ARRAY:
			case ParquetType::FIXED_LEN_BYTE_ARRAY:
				schema.type_info = ParquetExtraTypeInfo::DECIMAL_BYTE_ARRAY;
				break;
			case ParquetType::INT32:
				schema.type_info = ParquetExtraTypeInfo::DECIMAL_INT32;
				break;
			case ParquetType::INT64:
				schema.type_info = ParquetExtraTypeInfo::DECIMAL_INT64;
				break;
			default:
				throw cxx::IOException(
				    "DECIMAL converted type can only be set for value of Type::(FIXED_LEN_)BYTE_ARRAY/INT32/INT64");
			}
			return Types::Decimal(factory, static_cast<uint32_t>(s_ele.precision), static_cast<uint32_t>(s_ele.scale));
		case ConvertedType::UTF8:
		case ConvertedType::ENUM:
			switch (s_ele.type) {
			case ParquetType::BYTE_ARRAY:
			case ParquetType::FIXED_LEN_BYTE_ARRAY:
				return make(LogicalTypeId::VARCHAR);
			default:
				throw cxx::IOException("UTF8 converted type can only be set for Type::(FIXED_LEN_)BYTE_ARRAY");
			}
		case ConvertedType::TIME_MILLIS:
			schema.type_info = ParquetExtraTypeInfo::UNIT_MS;
			return require(ParquetType::INT32, LogicalTypeId::TIME,
			               "TIME_MILLIS converted type can only be set for value of Type::INT32");
		case ConvertedType::TIME_MICROS:
			schema.type_info = ParquetExtraTypeInfo::UNIT_MICROS;
			return require(ParquetType::INT64, LogicalTypeId::TIME,
			               "TIME_MICROS converted type can only be set for value of Type::INT64");
		case ConvertedType::INTERVAL:
			if (s_ele.type != ParquetType::FIXED_LEN_BYTE_ARRAY || s_ele.type_length != 12) {
				throw cxx::DataCorruptionException(
				    "INTERVAL converted type can only be set for value of Type::FIXED_LEN_BYTE_ARRAY of length 12");
			}
			return make(LogicalTypeId::INTERVAL);
		case ConvertedType::JSON:
			return Types::JSON(factory);
		case ConvertedType::MAP:
		case ConvertedType::MAP_KEY_VALUE:
		case ConvertedType::LIST:
		case ConvertedType::BSON:
		default:
			Throw<cxx::IOException>("Unsupported converted type (%d)", static_cast<int32_t>(s_ele.converted_type));
		}
	}
	// no converted type set: use the default type for each physical type
	switch (s_ele.type) {
	case ParquetType::BOOLEAN:
		return make(LogicalTypeId::BOOLEAN);
	case ParquetType::INT32:
		return make(LogicalTypeId::INTEGER);
	case ParquetType::INT64:
		return make(LogicalTypeId::BIGINT);
	case ParquetType::INT96:
		schema.type_info = ParquetExtraTypeInfo::IMPALA_TIMESTAMP;
		switch (options.int96_as) {
		case ParquetInt96As::TIMESTAMP_NS:
			return make(LogicalTypeId::TIMESTAMP_NS);
		case ParquetInt96As::STRUCT:
			return factory.ParseType("STRUCT(date DATE, \"time\" TIME_NS)");
		default:
			return make(LogicalTypeId::TIMESTAMP);
		}
	case ParquetType::FLOAT:
		return make(LogicalTypeId::FLOAT);
	case ParquetType::DOUBLE:
		return make(LogicalTypeId::DOUBLE);
	case ParquetType::BYTE_ARRAY:
	case ParquetType::FIXED_LEN_BYTE_ARRAY:
		if (options.binary_as_string) {
			return make(LogicalTypeId::VARCHAR);
		}
		return make(LogicalTypeId::BLOB);
	default:
		return make(LogicalTypeId::INVALID);
	}
}

//===--------------------------------------------------------------------===//
// Schema
//===--------------------------------------------------------------------===//
ParquetColumnSchema ParquetFile::ParseColumnSchema(const SchemaElement &s_ele, idx_t max_define, idx_t max_repeat,
                                                   idx_t schema_index, idx_t column_index) {
	ParquetColumnSchema res;
	res.name = s_ele.name;
	res.max_define = max_define;
	res.max_repeat = max_repeat;
	res.schema_index = schema_index;
	res.column_index = column_index;
	res.schema_type = ParquetColumnSchemaType::COLUMN;
	res.type = DeriveLogicalType(*factory, s_ele, res);
	return res;
}

ParquetColumnSchema ParquetFile::FromChildSchemas(const string &name, LogicalType type, idx_t max_define,
                                                  idx_t max_repeat, idx_t schema_index, idx_t column_index,
                                                  vector<ParquetColumnSchema> &&children,
                                                  ParquetColumnSchemaType schema_type) {
	ParquetColumnSchema res;
	res.name = name;
	res.max_define = max_define;
	res.max_repeat = max_repeat;
	res.schema_index = schema_index;
	res.column_index = column_index;
	res.schema_type = schema_type;
	res.type = std::move(type);
	res.children = std::move(children);
	return res;
}

bool ParquetFile::IsGeometryType(const SchemaElement &s_ele, idx_t depth, string &crs, bool &is_geography) const {
	is_geography = false;
	const auto is_blob = s_ele.__isset.type && s_ele.type == ParquetType::BYTE_ARRAY;
	if (!is_blob) {
		return false;
	}
	if (s_ele.__isset.logicalType && s_ele.logicalType.__isset.GEOMETRY) {
		if (s_ele.logicalType.GEOMETRY.__isset.crs) {
			crs = s_ele.logicalType.GEOMETRY.crs;
		}
		return true;
	}
	if (s_ele.__isset.logicalType && s_ele.logicalType.__isset.GEOGRAPHY) {
		is_geography = true;
		if (s_ele.logicalType.GEOGRAPHY.__isset.crs) {
			crs = s_ele.logicalType.GEOGRAPHY.crs;
		}
		return true;
	}
	// GeoParquet columns are at the root of the schema, and listed in the "geo" metadata
	auto &geo_metadata = metadata->geo_metadata;
	if (depth != 1 || !geo_metadata || !s_ele.__isset.type) {
		return false;
	}
	auto entry = geo_metadata->columns.find(s_ele.name);
	if (entry == geo_metadata->columns.end()) {
		return false;
	}
	crs = entry->second.projjson;
	is_geography = entry->second.is_geography;
	return true;
}

static bool IsVariantType(const vector<ParquetColumnSchema> &children) {
	if (children.size() < 2) {
		return false;
	}
	// some writers mix up the order of 'metadata' and 'value'
	if (children[0].name != "metadata" && children[1].name != "metadata") {
		return false;
	}
	if (children[0].name != "value" && children[1].name != "value") {
		return false;
	}
	if (children[0].parquet_type != ParquetType::BYTE_ARRAY) {
		return false;
	}
	if (children[1].parquet_type != ParquetType::BYTE_ARRAY) {
		return false;
	}
	if (children.size() == 3) {
		auto &typed_value = children[2];
		if (typed_value.name != "typed_value") {
			return false;
		}
		throw cxx::NotImplementedException("Shredded Variants are not supported yet");
	} else if (children.size() != 2) {
		return false;
	}
	return true;
}

static constexpr idx_t MAX_PARQUET_SCHEMA_DEPTH = 500;

//! Reads the binary 'metadata' and 'value' columns of a VARIANT group as BLOB, also with binary_as_string: the
//! encoded values are not strings
static void ReadVariantBinaryAsBlob(Factory &factory, ParquetColumnSchema &group) {
	for (auto &child : group.children) {
		if (child.children.empty() && (child.name == "metadata" || child.name == "value")) {
			if (child.TypeId() == LogicalTypeId::VARCHAR) {
				child.type = Types::Make(factory, LogicalTypeId::BLOB);
			}
			continue;
		}
		if (child.name != "typed_value") {
			continue;
		}
		if (child.TypeId() == LogicalTypeId::STRUCT) {
			for (auto &field : child.children) {
				ReadVariantBinaryAsBlob(factory, field);
			}
		} else if (child.TypeId() == LogicalTypeId::LIST && child.children.size() == 1) {
			ReadVariantBinaryAsBlob(factory, child.children[0]);
		}
	}
}

static bool IsVariantBinaryColumn(const ParquetColumnSchema &schema) {
	const auto is_binary = schema.TypeId() == LogicalTypeId::BLOB || schema.TypeId() == LogicalTypeId::VARCHAR;
	return schema.children.empty() && schema.parquet_type == ParquetType::BYTE_ARRAY && is_binary &&
	       schema.schema_type == ParquetColumnSchemaType::COLUMN;
}

static const ParquetColumnSchema *FindNonBinaryShreddedValue(const ParquetColumnSchema &typed_value) {
	if (typed_value.TypeId() != LogicalTypeId::STRUCT && typed_value.TypeId() != LogicalTypeId::LIST) {
		return nullptr;
	}
	for (auto &group : typed_value.children) {
		for (auto &child : group.children) {
			if (child.name == "value" && !IsVariantBinaryColumn(child)) {
				return &child;
			}
			if (child.name == "typed_value") {
				auto shredded_value = FindNonBinaryShreddedValue(child);
				if (shredded_value) {
					return shredded_value;
				}
			}
		}
	}
	return nullptr;
}

struct ParquetFile::ParseSchemaFrame {
	ParseSchemaFrame(idx_t schema_idx, idx_t depth, idx_t max_define, idx_t max_repeat,
	                 FieldRepetitionType::type repetition_type, idx_t num_children)
	    : schema_idx(schema_idx), depth(depth), max_define(max_define), max_repeat(max_repeat),
	      repetition_type(repetition_type), num_children(num_children) {
	}

	idx_t schema_idx;
	idx_t depth;
	idx_t max_define;
	idx_t max_repeat;
	FieldRepetitionType::type repetition_type;
	idx_t num_children;
	vector<ParquetColumnSchema> child_schemas;
};

bool ParquetFile::ParseSchemaElement(idx_t depth, idx_t max_define, idx_t max_repeat, idx_t schema_idx,
                                     idx_t &next_file_idx, vector<ParseSchemaFrame> &frames,
                                     ParquetColumnSchema &result) {
	auto &file_meta_data = GetFileMetadata();
	auto &factory = *this->factory;
	if (depth > MAX_PARQUET_SCHEMA_DEPTH) {
		Throw<cxx::InvalidInputException>(
		    "Malformed Parquet schema in file \"%s\": the schema is nested more than %llu levels deep", path,
		    static_cast<unsigned long long>(MAX_PARQUET_SCHEMA_DEPTH));
	}
	if (schema_idx >= file_meta_data.schema.size()) {
		Throw<cxx::InvalidInputException>("Malformed Parquet schema in file \"%s\": invalid schema index %llu", path,
		                                  static_cast<unsigned long long>(schema_idx));
	}
	auto &s_ele = file_meta_data.schema[schema_idx];

	auto repetition_type = FieldRepetitionType::REQUIRED;
	if (s_ele.__isset.repetition_type && schema_idx > 0) {
		repetition_type = s_ele.repetition_type;
	}
	if (repetition_type != FieldRepetitionType::REQUIRED) {
		max_define++;
	}
	if (repetition_type == FieldRepetitionType::REPEATED) {
		max_repeat++;
	}

	string crs;
	bool is_geography = false;
	if (IsGeometryType(s_ele, depth, crs, is_geography)) {
		auto target_type = Types::Geometry(factory, is_geography, crs);
		vector<ParquetColumnSchema> geometry_child;
		geometry_child.emplace_back(ParseColumnSchema(s_ele, max_define, max_repeat, schema_idx, next_file_idx));
		result = FromChildSchemas(s_ele.name, std::move(target_type), max_define, max_repeat, schema_idx,
		                          next_file_idx++, std::move(geometry_child), ParquetColumnSchemaType::GEOMETRY);
		return false;
	}

	// nodes without a type are groups; non-standard files may set both type and num_children
	bool is_inner_node = !s_ele.__isset.type || (s_ele.__isset.num_children && s_ele.num_children > 0);
	if (is_inner_node && s_ele.__isset.type) {
		is_inner_node = s_ele.__isset.num_children && s_ele.num_children > 0;
	}

	if (is_inner_node) {
		idx_t num_children = 0;
		if (s_ele.__isset.num_children) {
			if (s_ele.num_children < 0) {
				Throw<cxx::InvalidInputException>(
				    "Failed to read Parquet file \"%s\": schema element has negative number of children", path);
			}
			num_children = static_cast<idx_t>(s_ele.num_children);
		}
		frames.emplace_back(schema_idx, depth, max_define, max_repeat, repetition_type, num_children);
		return true;
	}
	if (!s_ele.__isset.type) {
		Throw<cxx::InvalidInputException>(
		    "Node '%s' has neither num_children nor type set - this violates the Parquet spec (corrupted file)",
		    string(s_ele.name));
	}
	result = ParseColumnSchema(s_ele, max_define, max_repeat, schema_idx, next_file_idx++);
	if (s_ele.repetition_type == FieldRepetitionType::REPEATED) {
		auto list_type = Types::List(factory, result.GetType());
		vector<ParquetColumnSchema> list_child;
		list_child.push_back(std::move(result));
		result = FromChildSchemas(s_ele.name, std::move(list_type), max_define, max_repeat, schema_idx, next_file_idx,
		                          std::move(list_child));
	}
	return false;
}

ParquetColumnSchema ParquetFile::FinishSchemaElement(ParseSchemaFrame &frame, idx_t next_file_idx) {
	auto &file_meta_data = GetFileMetadata();
	auto &factory = *this->factory;
	const auto this_idx = frame.schema_idx;
	const auto max_define = frame.max_define;
	const auto max_repeat = frame.max_repeat;
	auto &s_ele = file_meta_data.schema[this_idx];
	auto &child_schemas = frame.child_schemas;

	// rename children with case-insensitive duplicate names by appending _1, _2 etc.
	std::unordered_map<string, idx_t> name_collision_count;
	for (auto &child_schema : child_schemas) {
		auto col_name = child_schema.name;
		while (name_collision_count.find(StringUtil::Lower(col_name)) != name_collision_count.end()) {
			auto &count = name_collision_count[StringUtil::Lower(col_name)];
			count += 1;
			col_name = col_name + "_" + std::to_string(count);
		}
		child_schema.name = col_name;
		name_collision_count[StringUtil::Lower(col_name)] = 0;
	}

	bool is_repeated = frame.repetition_type == FieldRepetitionType::REPEATED;
	const bool is_list = s_ele.__isset.converted_type && s_ele.converted_type == ConvertedType::LIST;
	const bool is_map = s_ele.__isset.converted_type && s_ele.converted_type == ConvertedType::MAP;
	bool is_map_kv = s_ele.__isset.converted_type && s_ele.converted_type == ConvertedType::MAP_KEY_VALUE;
	bool is_variant = s_ele.__isset.logicalType && s_ele.logicalType.__isset.VARIANT == true;
	if (!is_variant && options.variant_legacy_encoding && IsVariantType(child_schemas)) {
		is_variant = true;
	}
	if (is_variant) {
		if (child_schemas.size() < 2) {
			Throw<cxx::DataCorruptionException>("Failed to read Parquet file \"%s\": VARIANT column \"%s\" must have "
			                                    "a 'metadata' and a 'value' column",
			                                    path, string(s_ele.name));
		}
		for (auto &child_schema : child_schemas) {
			if (child_schema.name != "metadata" && child_schema.name != "value") {
				if (FindNonBinaryShreddedValue(child_schema)) {
					Throw<cxx::DataCorruptionException>(
					    "Failed to read Parquet file \"%s\": the 'value' column of a shredded field of VARIANT "
					    "column \"%s\" must be a binary BYTE_ARRAY column",
					    path, string(s_ele.name));
				}
				continue;
			}
			if (!IsVariantBinaryColumn(child_schema)) {
				Throw<cxx::DataCorruptionException>("Failed to read Parquet file \"%s\": the '%s' column of VARIANT "
				                                    "column \"%s\" must be a binary BYTE_ARRAY column",
				                                    path, child_schema.name, string(s_ele.name));
			}
		}
	}

	if (!is_map_kv && this_idx > 0) {
		// a group whose parent is a MAP with one child holds the key/value pairs
		auto &p_ele = file_meta_data.schema[this_idx - 1];
		bool parent_is_map = p_ele.__isset.converted_type && p_ele.converted_type == ConvertedType::MAP;
		bool parent_has_children = p_ele.__isset.num_children && p_ele.num_children == 1;
		is_map_kv = parent_is_map && parent_has_children;
	}

	if (is_map_kv) {
		if (child_schemas.size() != 2) {
			throw cxx::IOException("MAP_KEY_VALUE requires two children");
		}
		if (!is_repeated) {
			throw cxx::IOException("MAP_KEY_VALUE needs to be repeated");
		}
		auto result_type = Types::Map(factory, child_schemas[0].GetType(), child_schemas[1].GetType());
		auto entry_type =
		    Types::Struct(factory, {{"key", &child_schemas[0].GetType()}, {"value", &child_schemas[1].GetType()}});
		vector<ParquetColumnSchema> map_children;
		map_children.emplace_back(FromChildSchemas(s_ele.name, std::move(entry_type), max_define - 1, max_repeat - 1,
		                                           this_idx, next_file_idx, std::move(child_schemas)));
		return FromChildSchemas(s_ele.name, std::move(result_type), max_define, max_repeat, this_idx, next_file_idx,
		                        std::move(map_children));
	}
	ParquetColumnSchema result;
	if (child_schemas.size() > 1 || (!is_list && !is_map && !is_repeated)) {
		LogicalType result_type = [&]() {
			if (is_variant) {
				return factory.ParseType("VARIANT");
			}
			vector<std::pair<string, const LogicalType *>> struct_types;
			for (auto &child_schema : child_schemas) {
				struct_types.emplace_back(child_schema.name, &child_schema.GetType());
			}
			return Types::Struct(factory, struct_types);
		}();
		auto schema_type = is_variant ? ParquetColumnSchemaType::VARIANT : ParquetColumnSchemaType::COLUMN;
		result = FromChildSchemas(s_ele.name, std::move(result_type), max_define, max_repeat, this_idx, next_file_idx,
		                          std::move(child_schemas), schema_type);
		if (is_variant && options.binary_as_string) {
			ReadVariantBinaryAsBlob(factory, result);
		}
	} else if (child_schemas.empty()) {
		Throw<cxx::InvalidInputException>("Failed to read Parquet file \"%s\": schema element has no children", path);
	} else {
		// a group with a single child is pulled up
		result = std::move(child_schemas[0]);
		result.name = s_ele.name;
	}
	if (is_repeated) {
		auto list_type = Types::List(factory, result.GetType());
		vector<ParquetColumnSchema> list_child;
		list_child.push_back(std::move(result));
		result = FromChildSchemas(s_ele.name, std::move(list_type), max_define, max_repeat, this_idx, next_file_idx,
		                          std::move(list_child));
	}
	result.parent_schema_index = this_idx;
	return result;
}

ParquetColumnSchema ParquetFile::ParseSchemaTree(idx_t &next_schema_idx, idx_t &next_file_idx) {
	vector<ParseSchemaFrame> frames;
	ParquetColumnSchema root;
	if (!ParseSchemaElement(0, 0, 0, next_schema_idx, next_file_idx, frames, root)) {
		return root;
	}
	while (true) {
		auto &frame = frames.back();
		if (frame.child_schemas.size() < frame.num_children) {
			next_schema_idx++;
			ParquetColumnSchema child;
			auto depth = frame.depth + 1;
			auto max_define = frame.max_define;
			auto max_repeat = frame.max_repeat;
			// the frame may move when the child opens a frame of its own
			if (!ParseSchemaElement(depth, max_define, max_repeat, next_schema_idx, next_file_idx, frames, child)) {
				frames.back().child_schemas.push_back(std::move(child));
			}
			continue;
		}
		auto schema = FinishSchemaElement(frame, next_file_idx);
		frames.pop_back();
		if (frames.empty()) {
			return schema;
		}
		frames.back().child_schemas.push_back(std::move(schema));
	}
}

void ParquetFile::ParseRootSchema() {
	auto &file_meta_data = GetFileMetadata();
	if (file_meta_data.__isset.encryption_algorithm && file_meta_data.encryption_algorithm.__isset.AES_GCM_CTR_V1) {
		Throw<cxx::InvalidInputException>(
		    "File '%s' is encrypted with AES_GCM_CTR_V1, but only AES_GCM_V1 is supported", path);
	}
	if (file_meta_data.schema.size() < 2) {
		Throw<cxx::InvalidInputException>(
		    "Failed to read Parquet file '%s': Need at least one non-root column in the file", path);
	}
	if (file_meta_data.schema[0].num_children == 0) {
		Throw<cxx::IOException>("Failed to read Parquet file \"%s\": root schema element has no children", path);
	}
	idx_t next_schema_idx = 0;
	idx_t next_file_idx = 0;
	auto root = ParseSchemaTree(next_schema_idx, next_file_idx);
	if (root.TypeId() != LogicalTypeId::STRUCT) {
		Throw<cxx::InvalidInputException>(
		    "Failed to read Parquet file \"%s\": Root element of Parquet file must be a struct", path);
	}
	if (next_schema_idx != file_meta_data.schema.size() - 1) {
		Throw<cxx::InvalidInputException>(
		    "Failed to read Parquet file \"%s\": schema has elements that are not part of the schema tree", path);
	}
	if (!file_meta_data.row_groups.empty() && next_file_idx != file_meta_data.row_groups[0].columns.size()) {
		Throw<cxx::InvalidInputException>("Failed to read Parquet file \"%s\": row group does not have enough columns",
		                                  path);
	}
	root_schema = make_uniq<ParquetColumnSchema>(std::move(root));
}

idx_t ParquetFile::GetIntervalBloomFilterVersion() const {
	return parquet_v2::GetIntervalBloomFilterVersion(GetFileMetadata());
}

//===--------------------------------------------------------------------===//
// Strings
//===--------------------------------------------------------------------===//
static bool UTF8ExtraBytes(const char *s, idx_t len, idx_t &i, int nextra_bytes, int mask, int utf8char) {
	if ((len - i) < static_cast<idx_t>(nextra_bytes + 1)) {
		return false;
	}
	for (int j = 0; j < nextra_bytes; j++) {
		int c = static_cast<unsigned char>(s[++i]);
		if ((c & 0xC0) != 0x80) {
			return false;
		}
		utf8char = (utf8char << 6) | (c & 0x3F);
	}
	if ((utf8char & mask) == 0) {
		return false;
	}
	if (utf8char > 0x10FFFF) {
		return false;
	}
	if ((utf8char & 0x1FFF800) == 0xD800) {
		return false;
	}
	return true;
}

static constexpr uint64_t HIGH_BITS = 0x8080808080808080ULL;

bool BytesAreASCII(const uint8_t *data, idx_t length) {
	idx_t i = 0;
	for (; i + 4 * sizeof(uint64_t) <= length; i += 4 * sizeof(uint64_t)) {
		uint64_t words[4];
		std::memcpy(words, data + i, sizeof(words));
		if ((words[0] | words[1] | words[2] | words[3]) & HIGH_BITS) {
			return false;
		}
	}
	for (; i + sizeof(uint64_t) <= length; i += sizeof(uint64_t)) {
		uint64_t word;
		std::memcpy(&word, data + i, sizeof(word));
		if (word & HIGH_BITS) {
			return false;
		}
	}
	for (; i < length; i++) {
		if (data[i] & 0x80) {
			return false;
		}
	}
	return true;
}

bool StringIsValidUTF8(const char *s, idx_t len) {
	for (idx_t i = 0; i < len; i++) {
		// a word of ASCII bytes is skipped at once
		while (i + sizeof(uint64_t) <= len) {
			uint64_t word;
			std::memcpy(&word, s + i, sizeof(word));
			if (word & HIGH_BITS) {
				break;
			}
			i += sizeof(uint64_t);
		}
		if (i == len) {
			break;
		}
		int c = static_cast<unsigned char>(s[i]);
		if ((c & 0x80) == 0) {
			continue;
		}
		bool valid;
		if ((c & 0xE0) == 0xC0) {
			valid = UTF8ExtraBytes(s, len, i, 1, 0x000780, c & 0x1F);
		} else if ((c & 0xF0) == 0xE0) {
			valid = UTF8ExtraBytes(s, len, i, 2, 0x00F800, c & 0x0F);
		} else if ((c & 0xF8) == 0xF0) {
			valid = UTF8ExtraBytes(s, len, i, 3, 0x1F0000, c & 0x07);
		} else {
			valid = false;
		}
		if (!valid) {
			return false;
		}
	}
	return true;
}

string BlobToString(const string &blob) {
	static constexpr const char *HEX_TABLE = "0123456789ABCDEF";
	string result;
	result.reserve(blob.size());
	for (auto ch : blob) {
		auto c = static_cast<uint8_t>(ch);
		if (c >= 32 && c <= 126 && c != '\\' && c != '\'' && c != '"') {
			result += static_cast<char>(c);
		} else {
			result += '\\';
			result += 'x';
			result += HEX_TABLE[c >> 4];
			result += HEX_TABLE[c & 0x0F];
		}
	}
	return result;
}

} // namespace parquet_v2
} // namespace duckdb
