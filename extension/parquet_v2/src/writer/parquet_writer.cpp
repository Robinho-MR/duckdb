#include "writer/parquet_writer.hpp"

#include "parquet_compression.hpp"
#include "parquet_crypto.hpp"
#include "writer/decimal_column_writer.hpp"
#include "writer/variant_column_writer.hpp"

#include "yyjson.hpp"

#include <unordered_map>

#include "thrift/TBase.h"
#include "thrift/protocol/TCompactProtocol.h"
#include "thrift/transport/TBufferTransports.h"

#include <algorithm>

namespace duckdb {
namespace parquet_v2 {
namespace writer {

using duckdb_parquet::CompressionCodec;
using duckdb_parquet::ConvertedType;
using duckdb_parquet::FileCryptoMetaData;
using ParquetRowGroup = duckdb_parquet::RowGroup;
using duckdb_parquet::Type;
using namespace duckdb_yyjson; // NOLINT

//===--------------------------------------------------------------------===//
// Thrift
//===--------------------------------------------------------------------===//
//! A Thrift transport that writes into a stream
class StreamTransport : public duckdb_apache::thrift::transport::TVirtualTransport<StreamTransport> {
public:
	explicit StreamTransport(WriteStream &stream_p) : stream(stream_p) {
	}

	void write(const uint8_t *buf, uint32_t len) {
		stream.WriteData(buf, len);
	}

private:
	WriteStream &stream;
};

using StreamProtocol = duckdb_apache::thrift::protocol::TCompactProtocolT<StreamTransport>;

static void WriteThrift(const duckdb_apache::thrift::TBase &object, WriteStream &stream) {
	StreamProtocol protocol(std::make_shared<StreamTransport>(stream));
	object.write(&protocol);
}

//! A stream into the file of the writer
class FileWriteStream : public WriteStream {
public:
	explicit FileWriteStream(ParquetWriter &writer_p) : writer(writer_p) {
	}

	void WriteData(const_data_ptr_t buffer, idx_t write_size) override {
		writer.WriteRaw(buffer, write_size);
	}

private:
	ParquetWriter &writer;
};

//===--------------------------------------------------------------------===//
// Prepared buffers
//===--------------------------------------------------------------------===//
PreparedBuffer::PreparedBuffer(unique_ptr<MemoryStream> stream_p, AllocatedData data_p, idx_t size_p)
    : stream(std::move(stream_p)), data(std::move(data_p)), size(size_p) {
	D_ASSERT(stream || data.IsSet() || size == 0);
}

PreparedBuffer::PreparedBuffer(unique_ptr<MemoryStream> stream_p) : stream(std::move(stream_p)), size(0) {
	D_ASSERT(stream);
	size = stream->GetPosition();
}

const_data_ptr_t PreparedBuffer::Ptr() const {
	if (data.IsSet()) {
		return data.get();
	}
	return stream ? stream->GetData() : nullptr;
}

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
bool ParquetWriter::TryGetParquetType(const LogicalType &duckdb_type, optional_ptr<Type::type> parquet_type_ptr,
                                      bool write_timestamp_as_int96) {
	Type::type parquet_type;
	switch (duckdb_type.id()) {
	case LogicalTypeId::BOOLEAN:
		parquet_type = Type::BOOLEAN;
		break;
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::DATE:
		parquet_type = Type::INT32;
		break;
	case LogicalTypeId::BIGINT:
		parquet_type = Type::INT64;
		break;
	case LogicalTypeId::FLOAT:
		parquet_type = Type::FLOAT;
		break;
	case LogicalTypeId::DOUBLE:
		parquet_type = Type::DOUBLE;
		break;
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::HUGEINT:
		// written as DECIMAL(39,0), which holds the full range of both types
		parquet_type = Type::FIXED_LEN_BYTE_ARRAY;
		break;
	case LogicalTypeId::ENUM:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::GEOGRAPHY:
		parquet_type = Type::BYTE_ARRAY;
		break;
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
		parquet_type = Type::INT64;
		break;
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
		parquet_type = write_timestamp_as_int96 ? Type::INT96 : Type::INT64;
		break;
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		parquet_type = Type::INT32;
		break;
	case LogicalTypeId::UBIGINT:
		parquet_type = Type::INT64;
		break;
	case LogicalTypeId::INTERVAL:
	case LogicalTypeId::UUID:
		parquet_type = Type::FIXED_LEN_BYTE_ARRAY;
		break;
	case LogicalTypeId::SQLNULL:
		parquet_type = Type::INT32;
		break;
	case LogicalTypeId::DECIMAL:
		switch (duckdb_type.InternalType()) {
		case PhysicalType::INT16:
		case PhysicalType::INT32:
			parquet_type = Type::INT32;
			break;
		case PhysicalType::INT64:
			parquet_type = Type::INT64;
			break;
		case PhysicalType::INT128:
			parquet_type = Type::FIXED_LEN_BYTE_ARRAY;
			break;
		case PhysicalType::VARCHAR:
			// wide decimals are written as big-endian two's complement bytes
			parquet_type = Type::FIXED_LEN_BYTE_ARRAY;
			break;
		default:
			throw InternalException("Unsupported internal decimal type");
		}
		break;
	default:
		// Anything that is not supported
		return false;
	}
	if (parquet_type_ptr) {
		*parquet_type_ptr = parquet_type;
	}
	return true;
}

Type::type ParquetWriter::DuckDBTypeToParquetType(const LogicalType &duckdb_type, bool write_timestamp_as_int96) {
	Type::type result;
	if (TryGetParquetType(duckdb_type, &result, write_timestamp_as_int96)) {
		return result;
	}
	throw NotImplementedException("Unimplemented type for Parquet \"%s\"", duckdb_type.ToString());
}

static bool GetTimestampIsAdjustedToUTC(const LogicalTypeId type_id, const TimeStampIsAdjustedToUTC setting) {
	switch (setting) {
	case TimeStampIsAdjustedToUTC::AUTO:
		return type_id == LogicalTypeId::TIMESTAMP_TZ || type_id == LogicalTypeId::TIMESTAMP_TZ_NS;
	case TimeStampIsAdjustedToUTC::ALWAYS_TRUE:
		return true;
	case TimeStampIsAdjustedToUTC::ALWAYS_FALSE:
		return false;
	default:
		throw InternalException("Unhandled TimeStampIsAdjustedToUTC setting");
	}
}

static void SetDecimalProperties(uint32_t width, uint32_t scale, PhysicalType internal_type,
                                 duckdb_parquet::SchemaElement &schema_ele) {
	schema_ele.converted_type = ConvertedType::DECIMAL;
	schema_ele.precision = NumericCast<int32_t>(width);
	schema_ele.scale = NumericCast<int32_t>(scale);
	schema_ele.__isset.converted_type = true;
	schema_ele.__isset.precision = true;
	schema_ele.__isset.scale = true;
	if (internal_type == PhysicalType::INT128) {
		schema_ele.type_length = 16;
		schema_ele.__isset.type_length = true;
	} else if (internal_type == PhysicalType::VARCHAR) {
		// wide decimal
		schema_ele.type_length = NumericCast<int32_t>(ParquetDecimalUtils::WideDecimalByteLength(width));
		schema_ele.__isset.type_length = true;
	}
	schema_ele.__isset.logicalType = true;
	schema_ele.logicalType.__isset.DECIMAL = true;
	schema_ele.logicalType.DECIMAL.precision = schema_ele.precision;
	schema_ele.logicalType.DECIMAL.scale = schema_ele.scale;
}

void ParquetWriter::SetSchemaProperties(const LogicalType &duckdb_type, duckdb_parquet::SchemaElement &schema_ele,
                                        bool write_timestamp_as_int96,
                                        TimeStampIsAdjustedToUTC timestamp_is_adjusted_to_utc) {
	if (duckdb_type.id() == LogicalTypeId::VARCHAR && duckdb_type.Get().GetName() == "JSON") {
		schema_ele.converted_type = ConvertedType::JSON;
		schema_ele.__isset.converted_type = true;
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__set_JSON(duckdb_parquet::JsonType());
		return;
	}
	switch (duckdb_type.id()) {
	case LogicalTypeId::TINYINT:
		schema_ele.converted_type = ConvertedType::INT_8;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::SMALLINT:
		schema_ele.converted_type = ConvertedType::INT_16;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::INTEGER:
		schema_ele.converted_type = ConvertedType::INT_32;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::BIGINT:
		schema_ele.converted_type = ConvertedType::INT_64;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::UTINYINT:
		schema_ele.converted_type = ConvertedType::UINT_8;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::USMALLINT:
		schema_ele.converted_type = ConvertedType::UINT_16;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::UINTEGER:
		schema_ele.converted_type = ConvertedType::UINT_32;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::UBIGINT:
		schema_ele.converted_type = ConvertedType::UINT_64;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::DATE:
		schema_ele.converted_type = ConvertedType::DATE;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIME:
		schema_ele.converted_type = ConvertedType::TIME_MICROS;
		schema_ele.__isset.converted_type = true;
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__isset.TIME = true;
		schema_ele.logicalType.TIME.isAdjustedToUTC = (duckdb_type.id() == LogicalTypeId::TIME_TZ);
		schema_ele.logicalType.TIME.unit.__isset.MICROS = true;
		break;
	case LogicalTypeId::TIME_NS:
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__isset.TIME = true;
		schema_ele.logicalType.TIME.isAdjustedToUTC = false;
		schema_ele.logicalType.TIME.unit.__isset.NANOS = true;
		break;
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
		if (write_timestamp_as_int96) {
			return;
		}
		schema_ele.converted_type = ConvertedType::TIMESTAMP_MICROS;
		schema_ele.__isset.converted_type = true;
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__isset.TIMESTAMP = true;
		schema_ele.logicalType.TIMESTAMP.isAdjustedToUTC =
		    GetTimestampIsAdjustedToUTC(duckdb_type.id(), timestamp_is_adjusted_to_utc);
		schema_ele.logicalType.TIMESTAMP.unit.__isset.MICROS = true;
		break;
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		if (write_timestamp_as_int96) {
			return;
		}
		schema_ele.__isset.converted_type = false;
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__isset.TIMESTAMP = true;
		schema_ele.logicalType.TIMESTAMP.isAdjustedToUTC =
		    GetTimestampIsAdjustedToUTC(duckdb_type.id(), timestamp_is_adjusted_to_utc);
		schema_ele.logicalType.TIMESTAMP.unit.__isset.NANOS = true;
		break;
	case LogicalTypeId::TIMESTAMP_MS:
		if (write_timestamp_as_int96) {
			return;
		}
		schema_ele.converted_type = ConvertedType::TIMESTAMP_MILLIS;
		schema_ele.__isset.converted_type = true;
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__isset.TIMESTAMP = true;
		schema_ele.logicalType.TIMESTAMP.isAdjustedToUTC =
		    GetTimestampIsAdjustedToUTC(duckdb_type.id(), timestamp_is_adjusted_to_utc);
		schema_ele.logicalType.TIMESTAMP.unit.__isset.MILLIS = true;
		break;
	case LogicalTypeId::ENUM:
	case LogicalTypeId::VARCHAR:
		schema_ele.converted_type = ConvertedType::UTF8;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::INTERVAL:
		schema_ele.type_length = 12;
		schema_ele.converted_type = ConvertedType::INTERVAL;
		schema_ele.__isset.type_length = true;
		schema_ele.__isset.converted_type = true;
		break;
	case LogicalTypeId::UUID:
		schema_ele.type_length = 16;
		schema_ele.__isset.type_length = true;
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__isset.UUID = true;
		break;
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
		// the full range of HUGEINT / UHUGEINT needs 39 digits, so the column is declared as a DECIMAL(39,0)
		SetDecimalProperties(ParquetHugeintDecimalTargetType::DECIMAL_WIDTH, 0, PhysicalType::VARCHAR, schema_ele);
		// with a length that is longer than the width needs, see ParquetHugeintDecimalTargetType
		schema_ele.type_length = NumericCast<int32_t>(ParquetHugeintDecimalTargetType::PARQUET_SIZE);
		break;
	case LogicalTypeId::DECIMAL:
		if (duckdb_type.Get().GetDecimalWidth() > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
			throw NotImplementedException("Parquet DECIMAL precision is a 32-bit integer, %s cannot be written",
			                              duckdb_type.ToString());
		}
		SetDecimalProperties(duckdb_type.Get().GetDecimalWidth(), duckdb_type.Get().GetDecimalScale(),
		                     duckdb_type.InternalType(), schema_ele);
		break;
	case LogicalTypeId::SQLNULL:
		schema_ele.__isset.logicalType = true;
		schema_ele.logicalType.__set_UNKNOWN(duckdb_parquet::NullType());
		break;
	default:
		break;
	}
}

//===--------------------------------------------------------------------===//
// Writing
//===--------------------------------------------------------------------===//
static constexpr idx_t WRITE_BUFFER_SIZE = 1ULL << 20;

static Context &CurrentContext() {
	auto context = WriterCallbackScope::Current();
	if (!context) {
		throw InternalException("The Parquet writer is used outside of a copy callback");
	}
	return *context;
}

Factory &ParquetWriter::GetFactory() {
	return CurrentContext().GetFactory();
}

void ParquetWriter::FlushWriteBuffer() {
	if (write_buffer.empty()) {
		return;
	}
	handle->Write(write_buffer.data(), write_buffer.size());
	write_buffer.clear();
}

void ParquetWriter::WriteRaw(const_data_ptr_t data, idx_t size) {
	if (size == 0) {
		return;
	}
	if (write_buffer.size() + size > WRITE_BUFFER_SIZE) {
		FlushWriteBuffer();
	}
	if (size >= WRITE_BUFFER_SIZE) {
		handle->Write(data, size);
	} else {
		write_buffer.insert(write_buffer.end(), data, data + size);
	}
	total_written += size;
}

unique_ptr<MemoryStream> ParquetWriter::Serialize(const duckdb_apache::thrift::TBase &object) {
	auto stream = make_uniq<MemoryStream>(allocator);
	WriteThrift(object, *stream);
	return stream;
}

unique_ptr<PreparedBuffer> ParquetWriter::Encrypt(const_data_ptr_t data, idx_t size) {
	D_ASSERT(options.footer_key);
	auto &context = CurrentContext();
	auto &key = *options.footer_key;
	const auto module_size = ParquetCrypto::FRAMING_BYTES + size;
	auto stream = make_uniq<MemoryStream>(allocator, NextPowerOfTwo(module_size));
	// the length counts the nonce, the ciphertext and the tag
	stream->Write<uint32_t>(NumericCast<uint32_t>(module_size - ParquetCrypto::LENGTH_BYTES));
	uint8_t nonce[ParquetCrypto::NONCE_BYTES];
	context.RandomBytes(nonce, ParquetCrypto::NONCE_BYTES);
	stream->WriteData(nonce, ParquetCrypto::NONCE_BYTES);
	auto cipher = context.CreateCipher(cxx::CryptoCipher::AES_GCM, cxx::CryptoMode::ENCRYPT,
	                                   reinterpret_cast<const uint8_t *>(key.data()), key.size());
	// the files DuckDB writes have no additional authenticated data
	cipher.Init(nonce, ParquetCrypto::NONCE_BYTES, nullptr, 0);
	if (size > 0) {
		D_ASSERT(stream->GetCapacity() >= module_size);
		const auto position = stream->GetPosition();
		auto written = cipher.Update(data, size, stream->GetData() + position, size);
		if (written != size) {
			throw InternalException("AES-GCM produced %llu bytes for %llu", static_cast<unsigned long long>(written),
			                        static_cast<unsigned long long>(size));
		}
		stream->SetPosition(position + size);
	}
	uint8_t tag[ParquetCrypto::TAG_BYTES];
	cipher.Finalize(tag, ParquetCrypto::TAG_BYTES);
	stream->WriteData(tag, ParquetCrypto::TAG_BYTES);
	return make_uniq<PreparedBuffer>(std::move(stream));
}

uint32_t ParquetWriter::Write(const duckdb_apache::thrift::TBase &object) {
	if (options.footer_key) {
		return WriteData(PrepareWrite(object));
	}
	const auto start = total_written;
	FileWriteStream stream(*this);
	WriteThrift(object, stream);
	return NumericCast<uint32_t>(total_written - start);
}

unique_ptr<PreparedBuffer> ParquetWriter::PrepareWrite(const duckdb_apache::thrift::TBase &object) {
	auto stream = Serialize(object);
	if (options.footer_key) {
		return Encrypt(stream->GetData(), stream->GetPosition());
	}
	return make_uniq<PreparedBuffer>(std::move(stream));
}

unique_ptr<PreparedBuffer> ParquetWriter::PrepareWriteData(unique_ptr<PreparedBuffer> buffer) {
	if (!options.footer_key) {
		return buffer;
	}
	return Encrypt(buffer->Ptr(), buffer->Size());
}

uint32_t ParquetWriter::WriteData(unique_ptr<PreparedBuffer> buffer) {
	auto size = buffer->Size();
	WriteRaw(buffer->Ptr(), size);
	return NumericCast<uint32_t>(size);
}

//===--------------------------------------------------------------------===//
// Compression
//===--------------------------------------------------------------------===//
static const char *CompressorName(CompressionCodec::type codec) {
	switch (codec) {
	case CompressionCodec::GZIP:
		return "gzip";
	case CompressionCodec::ZSTD:
		return "zstd";
	default:
		throw InternalException("Unsupported codec for Parquet Writer");
	}
}

unique_ptr<cxx::FileCompressor> ParquetWriter::TakeCompressor() {
	{
		lock_guard<mutex> guard(compressor_lock);
		if (!idle_compressors.empty()) {
			auto result = std::move(idle_compressors.back());
			idle_compressors.pop_back();
			return result;
		}
	}
	const auto name = CompressorName(options.codec);
	auto compressor = CurrentContext().CreateFileCompressor(name, "");
	if (!compressor) {
		throw InvalidInputException("There is no function to compress codec \"%s\"", name);
	}
	auto result = make_uniq<cxx::FileCompressor>(std::move(*compressor));
	if (options.codec == CompressionCodec::ZSTD) {
		result->SetLevel(NumericCast<int32_t>(options.compression_level));
	}
	return result;
}

void ParquetWriter::ReturnCompressor(unique_ptr<cxx::FileCompressor> compressor) {
	lock_guard<mutex> guard(compressor_lock);
	idle_compressors.push_back(std::move(compressor));
}

AllocatedData ParquetWriter::CompressPage(const_data_ptr_t data, idx_t size, size_t &compressed_size) {
	const char *block_codec = nullptr;
	switch (options.codec) {
	case CompressionCodec::SNAPPY:
		block_codec = "snappy";
		break;
	case CompressionCodec::LZ4_RAW:
		block_codec = "lz4_raw";
		break;
	case CompressionCodec::BROTLI:
		block_codec = "brotli";
		break;
	case CompressionCodec::GZIP:
	case CompressionCodec::ZSTD:
		break;
	default:
		throw InternalException("Unsupported codec for Parquet Writer");
	}
	AllocatedData result;
	if (block_codec) {
		string compressed;
		CompressPageBlock(block_codec, data, size, compressed);
		result = allocator.Allocate(compressed.size());
		std::memcpy(result.get(), compressed.data(), compressed.size());
		compressed_size = compressed.size();
		return result;
	}
	auto compressor = TakeCompressor();
	auto compressed = compressor->CompressBlock(data, size);
	result = allocator.Allocate(compressed.second);
	std::memcpy(result.get(), compressed.first, compressed.second);
	compressed_size = compressed.second;
	ReturnCompressor(std::move(compressor));
	return result;
}

//===--------------------------------------------------------------------===//
// Statistics
//===--------------------------------------------------------------------===//
struct ColumnStatsUnifier {
	virtual ~ColumnStatsUnifier() = default;

	string column_name;
	//! The layout of the VARIANT the column is the 'metadata' of, as the C++ writer reports it
	string variant_type;
	string global_min;
	string global_max;
	idx_t null_count = 0;
	idx_t num_values = 0;
	bool all_min_max_set = true;
	bool all_nulls_set = true;
	bool min_is_set = false;
	bool max_is_set = false;
	bool min_is_exact = true;
	bool max_is_exact = true;
	idx_t column_size_bytes = 0;
	bool can_have_nan = false;
	idx_t nan_count = 0;
	//! The geometry statistics of a GEOMETRY or GEOGRAPHY column
	std::optional<cxx::Stats> geo_stats;

	virtual void UnifyMinMax(const string &new_min, const string &new_max) = 0;
	virtual string StatsToString(Factory &factory, const string &stats) = 0;
};

class ParquetStatsAccumulator {
public:
	struct NestedColumnStats {
		string column_name;
		idx_t null_count = 0;
		idx_t num_values = 0;
	};

	vector<unique_ptr<ColumnStatsUnifier>> stats_unifiers;
	map<idx_t, NestedColumnStats> nested_stats;
};

template <class T>
struct BaseNumericStatsUnifier : public ColumnStatsUnifier {
	void UnifyMinMax(const string &new_min, const string &new_max) override {
		if (new_min.size() != sizeof(T) || new_max.size() != sizeof(T)) {
			throw InternalException("Incorrect size for stats in UnifyMinMax");
		}
		if (!min_is_set ||
		    Load<T>(const_data_ptr_cast(new_min.data())) < Load<T>(const_data_ptr_cast(global_min.data()))) {
			global_min = new_min;
			min_is_set = true;
		}
		if (!max_is_set ||
		    Load<T>(const_data_ptr_cast(new_max.data())) > Load<T>(const_data_ptr_cast(global_max.data()))) {
			global_max = new_max;
			max_is_set = true;
		}
	}
};

//! Renders the stored T as the value type V of the column
template <class T, class V>
struct NumericStatsUnifier : public BaseNumericStatsUnifier<T> {
	string StatsToString(Factory &factory, const string &stats) override {
		if (stats.empty()) {
			return string();
		}
		return Value::Create(factory, V {Load<T>(const_data_ptr_cast(stats.data()))}).ToText();
	}
};

struct TimeTZStatsUnifier : public BaseNumericStatsUnifier<int64_t> {
	string StatsToString(Factory &factory, const string &stats) override {
		if (stats.empty()) {
			return string();
		}
		// TIME_TZ is written normalized to UTC
		auto micros = Load<int64_t>(const_data_ptr_cast(stats.data()));
		return Value::Create(factory, dtime_tz_t(micros, 0)).ToText();
	}
};

//! Formats an unsigned big-endian magnitude as decimal digits
static string MagnitudeToDigits(std::vector<uint8_t> magnitude) {
	string digits;
	bool non_zero = true;
	while (non_zero) {
		non_zero = false;
		uint32_t remainder = 0;
		for (auto &byte : magnitude) {
			auto current = (remainder << 8) | byte;
			byte = static_cast<uint8_t>(current / 10);
			remainder = current % 10;
			non_zero = non_zero || byte != 0;
		}
		digits += static_cast<char>('0' + remainder);
	}
	std::reverse(digits.begin(), digits.end());
	return digits;
}

//! Formats a decimal from its sign, digits and scale, as the engine renders a DECIMAL
static string FormatDecimal(bool negative, string digits, uint32_t scale) {
	if (scale > 0) {
		if (digits.size() <= scale) {
			digits = string(scale - digits.size() + 1, '0') + digits;
		}
		digits.insert(digits.size() - scale, ".");
	}
	return negative ? "-" + digits : digits;
}

//! A big-endian two's complement value: its sign and magnitude
static string TwosComplementToDecimal(const string &bytes, uint32_t scale) {
	if (bytes.empty()) {
		return string();
	}
	std::vector<uint8_t> magnitude(bytes.begin(), bytes.end());
	const bool negative = (magnitude[0] & 0x80) != 0;
	if (negative) {
		// negate: invert and add one
		for (auto &byte : magnitude) {
			byte = static_cast<uint8_t>(~byte);
		}
		for (idx_t i = magnitude.size(); i > 0; i--) {
			if (++magnitude[i - 1] != 0) {
				break;
			}
		}
	}
	return FormatDecimal(negative, MagnitudeToDigits(std::move(magnitude)), scale);
}

//! Compares big-endian two's complement values, sign-extending the shorter one
static int CompareTwosComplement(const string &a, const string &b) {
	const auto a_negative = !a.empty() && (static_cast<uint8_t>(a[0]) & 0x80) != 0;
	const auto b_negative = !b.empty() && (static_cast<uint8_t>(b[0]) & 0x80) != 0;
	if (a_negative != b_negative) {
		return a_negative ? -1 : 1;
	}
	const auto length = MaxValue<idx_t>(a.size(), b.size());
	const uint8_t a_fill = a_negative ? 0xFF : 0x00;
	const uint8_t b_fill = b_negative ? 0xFF : 0x00;
	for (idx_t i = 0; i < length; i++) {
		auto a_byte = i + a.size() >= length ? static_cast<uint8_t>(a[i + a.size() - length]) : a_fill;
		auto b_byte = i + b.size() >= length ? static_cast<uint8_t>(b[i + b.size() - length]) : b_fill;
		if (a_byte != b_byte) {
			return a_byte < b_byte ? -1 : 1;
		}
	}
	return 0;
}

//! INT32/INT64-backed decimals, little-endian
template <class T>
struct DecimalStatsUnifier : public BaseNumericStatsUnifier<T> {
	explicit DecimalStatsUnifier(uint32_t scale) : scale(scale) {
	}

	uint32_t scale;

	string StatsToString(Factory &factory, const string &stats) override {
		if (stats.empty()) {
			return string();
		}
		auto value = static_cast<int64_t>(Load<T>(const_data_ptr_cast(stats.data())));
		const bool negative = value < 0;
		auto magnitude = negative ? uint64_t(0) - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
		return FormatDecimal(negative, std::to_string(magnitude), scale);
	}
};

//! FIXED_LEN_BYTE_ARRAY decimals (and HUGEINT / UHUGEINT): big-endian two's complement bytes
struct FixedDecimalStatsUnifier : public ColumnStatsUnifier {
	explicit FixedDecimalStatsUnifier(uint32_t scale) : scale(scale) {
	}

	uint32_t scale;

	string StatsToString(Factory &factory, const string &stats) override {
		return TwosComplementToDecimal(stats, scale);
	}

	void UnifyMinMax(const string &new_min, const string &new_max) override {
		if (!min_is_set || CompareTwosComplement(new_min, global_min) < 0) {
			global_min = new_min;
			min_is_set = true;
		}
		if (!max_is_set || CompareTwosComplement(new_max, global_max) > 0) {
			global_max = new_max;
			max_is_set = true;
		}
	}
};

struct BaseStringStatsUnifier : public ColumnStatsUnifier {
	void UnifyMinMax(const string &new_min, const string &new_max) override {
		// std::string compares its bytes as unsigned, as string_t does
		if (!min_is_set || new_min < global_min) {
			global_min = new_min;
			min_is_set = true;
		}
		if (!max_is_set || new_max > global_max) {
			global_max = new_max;
			max_is_set = true;
		}
	}
};

struct StringStatsUnifier : public BaseStringStatsUnifier {
	string StatsToString(Factory &factory, const string &stats) override {
		return stats;
	}
};

struct BlobStatsUnifier : public BaseStringStatsUnifier {
	string StatsToString(Factory &factory, const string &stats) override {
		static constexpr const char *HEX_TABLE = "0123456789ABCDEF";
		string result;
		result.reserve(stats.size() * 2);
		for (auto c : stats) {
			auto byte = static_cast<uint8_t>(c);
			result += HEX_TABLE[byte >> 4];
			result += HEX_TABLE[byte & 0x0F];
		}
		return result;
	}
};

struct UUIDStatsUnifier : public BaseStringStatsUnifier {
	string StatsToString(Factory &factory, const string &stats) override {
		if (stats.size() != 16) {
			return string();
		}
		static constexpr const char *UUID_DIGITS = "0123456789abcdef";
		string result;
		// UUID format is XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXX
		for (idx_t i = 0; i < 16; i++) {
			if (i == 4 || i == 6 || i == 8 || i == 10) {
				result += "-";
			}
			auto byte = static_cast<uint8_t>(stats[i]);
			result += UUID_DIGITS[byte >> 4];
			result += UUID_DIGITS[byte & 0xf];
		}
		return result;
	}
};

struct NullStatsUnifier : public ColumnStatsUnifier {
	void UnifyMinMax(const string &new_min, const string &new_max) override {
	}

	string StatsToString(Factory &factory, const string &stats) override {
		return string();
	}
};

static unique_ptr<ColumnStatsUnifier> GetBaseStatsUnifier(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return make_uniq<NumericStatsUnifier<int8_t, int8_t>>();
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
		return make_uniq<NumericStatsUnifier<int32_t, int32_t>>();
	case LogicalTypeId::DATE:
		return make_uniq<NumericStatsUnifier<int32_t, date_t>>();
	case LogicalTypeId::BIGINT:
		return make_uniq<NumericStatsUnifier<int64_t, int64_t>>();
	case LogicalTypeId::TIME:
		return make_uniq<NumericStatsUnifier<int64_t, dtime_t>>();
	case LogicalTypeId::TIME_NS:
		return make_uniq<NumericStatsUnifier<int64_t, dtime_ns_t>>();
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP:
		return make_uniq<NumericStatsUnifier<int64_t, timestamp_t>>();
	case LogicalTypeId::TIMESTAMP_TZ:
		return make_uniq<NumericStatsUnifier<int64_t, cxx::timestamp_tz_t>>();
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return make_uniq<NumericStatsUnifier<int64_t, cxx::timestamp_tz_ns_t>>();
	case LogicalTypeId::TIMESTAMP_MS:
		return make_uniq<NumericStatsUnifier<int64_t, cxx::timestamp_ms_t>>();
	case LogicalTypeId::TIMESTAMP_NS:
		return make_uniq<NumericStatsUnifier<int64_t, cxx::timestamp_ns_t>>();
	case LogicalTypeId::TIME_TZ:
		return make_uniq<TimeTZStatsUnifier>();
	case LogicalTypeId::UINTEGER:
		return make_uniq<NumericStatsUnifier<uint32_t, uint32_t>>();
	case LogicalTypeId::UBIGINT:
		return make_uniq<NumericStatsUnifier<uint64_t, uint64_t>>();
	case LogicalTypeId::FLOAT:
		return make_uniq<NumericStatsUnifier<float, float>>();
	case LogicalTypeId::DOUBLE:
		return make_uniq<NumericStatsUnifier<double, double>>();
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
		// written as DECIMAL(39,0)
		return make_uniq<FixedDecimalStatsUnifier>(0);
	case LogicalTypeId::DECIMAL: {
		auto scale = type.Get().GetDecimalScale();
		switch (type.InternalType()) {
		case PhysicalType::INT16:
		case PhysicalType::INT32:
			return make_uniq<DecimalStatsUnifier<int32_t>>(scale);
		case PhysicalType::INT64:
			return make_uniq<DecimalStatsUnifier<int64_t>>(scale);
		case PhysicalType::INT128:
		case PhysicalType::VARCHAR:
			return make_uniq<FixedDecimalStatsUnifier>(scale);
		default:
			return make_uniq<NullStatsUnifier>();
		}
	}
	case LogicalTypeId::BLOB:
		return make_uniq<BlobStatsUnifier>();
	case LogicalTypeId::VARCHAR:
		return make_uniq<StringStatsUnifier>();
	case LogicalTypeId::UUID:
		return make_uniq<UUIDStatsUnifier>();
	case LogicalTypeId::INTERVAL:
	case LogicalTypeId::ENUM:
	default:
		return make_uniq<NullStatsUnifier>();
	}
}

//! Always double-quoted, as the C++ writer names the columns of the written statistics
static string AlwaysQuotedIdentifier(const string &name) {
	string result = "\"";
	for (auto c : name) {
		if (c == '"') {
			result += '"';
		}
		result += c;
	}
	result += '"';
	return result;
}

static void GetStatsUnifier(const ColumnWriter &column_writer, ParquetStatsAccumulator &accumulator,
                            string base_name = string()) {
	auto &schema = column_writer.Schema();
	if (schema.repetition_type != duckdb_parquet::FieldRepetitionType::REPEATED) {
		if (!base_name.empty()) {
			base_name += ".";
		}
		base_name += AlwaysQuotedIdentifier(schema.name);
	}

	auto &children = column_writer.ChildWriters();
	if (children.empty()) {
		auto unifier = GetBaseStatsUnifier(schema.type);
		unifier->column_name = std::move(base_name);
		auto parent = column_writer.parent;
		if (parent && parent->Type().id() == LogicalTypeId::VARIANT && schema.name == "metadata") {
			unifier->variant_type = parent->Cast<VariantColumnWriter>().TransformedTypeText();
		}
		accumulator.stats_unifiers.push_back(std::move(unifier));
		return;
	}
	if (schema.repetition_type != duckdb_parquet::FieldRepetitionType::REPEATED) {
		accumulator.nested_stats[column_writer.SchemaIndex()].column_name = base_name;
	}
	for (auto &child_writer : children) {
		GetStatsUnifier(*child_writer, accumulator, base_name);
	}
}

void ParquetWriter::FlushNestedColumnStats(idx_t schema_idx, idx_t null_count, idx_t num_values) {
	if (!stats_accumulator) {
		return;
	}
	auto entry = stats_accumulator->nested_stats.find(schema_idx);
	if (entry != stats_accumulator->nested_stats.end()) {
		entry->second.null_count += null_count;
		entry->second.num_values += num_values;
	}
}

void ParquetWriter::FlushColumnStats(idx_t col_idx, duckdb_parquet::ColumnChunk &column,
                                     optional_ptr<ColumnWriterStatistics> writer_stats) {
	if (!stats_accumulator) {
		return;
	}
	auto &stats_unifier = stats_accumulator->stats_unifiers[col_idx];
	if (writer_stats) {
		stats_unifier->can_have_nan = writer_stats->CanHaveNaN();
		stats_unifier->nan_count += writer_stats->GetNaNCount();
	}
	auto &meta_data = column.meta_data;
	if (meta_data.__isset.statistics) {
		auto &statistics = meta_data.statistics;
		if (statistics.__isset.min_value && statistics.__isset.max_value) {
			stats_unifier->UnifyMinMax(string(statistics.min_value.data(), statistics.min_value.size()),
			                           string(statistics.max_value.data(), statistics.max_value.size()));
			stats_unifier->min_is_exact =
			    stats_unifier->min_is_exact && statistics.__isset.is_min_value_exact && statistics.is_min_value_exact;
			stats_unifier->max_is_exact =
			    stats_unifier->max_is_exact && statistics.__isset.is_max_value_exact && statistics.is_max_value_exact;
		} else if (statistics.__isset.null_count && statistics.null_count == meta_data.num_values) {
			// an all-NULL chunk has no min/max to contribute: the other row groups still describe every value
		} else {
			stats_unifier->all_min_max_set = false;
		}
		if (statistics.__isset.null_count) {
			stats_unifier->null_count += statistics.null_count;
		} else {
			stats_unifier->all_nulls_set = false;
		}
		stats_unifier->column_size_bytes += meta_data.total_compressed_size;
		stats_unifier->num_values += meta_data.num_values;
	}
}

static ParquetWrittenStatistics::ColumnStatistic NumberStatistic(string name, idx_t number) {
	ParquetWrittenStatistics::ColumnStatistic result;
	result.name = std::move(name);
	result.number = number;
	return result;
}

static ParquetWrittenStatistics::ColumnStatistic BooleanStatistic(string name, bool boolean) {
	ParquetWrittenStatistics::ColumnStatistic result;
	result.name = std::move(name);
	result.boolean = boolean;
	return result;
}

static ParquetWrittenStatistics::ColumnStatistic TextStatistic(string name, string text) {
	ParquetWrittenStatistics::ColumnStatistic result;
	result.name = std::move(name);
	result.text = std::move(text);
	return result;
}

//===--------------------------------------------------------------------===//
// Geometry statistics
//===--------------------------------------------------------------------===//
//! The field of a STRUCT value, NULL when it has no field of that name
static std::optional<cxx::Value> GetStructField(const cxx::Value &value, const char *name) {
	if (value.IsNull()) {
		return std::nullopt;
	}
	auto type = value.GetLogicalType();
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		if (type.GetStructChildName(i) == name) {
			auto field = value.GetChild(i);
			if (field.IsNull()) {
				return std::nullopt;
			}
			return field;
		}
	}
	return std::nullopt;
}

//! The extent of geometry statistics, as GeometryExtent holds it: +inf/-inf for a dimension without values
struct GeometryBounds {
	double x_min = std::numeric_limits<double>::infinity();
	double x_max = -std::numeric_limits<double>::infinity();
	double y_min = std::numeric_limits<double>::infinity();
	double y_max = -std::numeric_limits<double>::infinity();
	double z_min = std::numeric_limits<double>::infinity();
	double z_max = -std::numeric_limits<double>::infinity();
	double m_min = std::numeric_limits<double>::infinity();
	double m_max = -std::numeric_limits<double>::infinity();

	bool HasXY() const {
		return std::isfinite(x_min) && std::isfinite(x_max) && std::isfinite(y_min) && std::isfinite(y_max);
	}
	bool HasZ() const {
		return std::isfinite(z_min) && std::isfinite(z_max);
	}
	bool HasM() const {
		return std::isfinite(m_min) && std::isfinite(m_max);
	}
};

//! The extent and type names (as stats() gives them: 'point', 'linestring_z', ...) of geometry statistics
struct GeometryStatsSummary {
	GeometryBounds bounds;
	vector<string> types;

	static GeometryStatsSummary FromValue(const cxx::Value &value) {
		GeometryStatsSummary result;
		if (auto extent = GetStructField(value, "extent")) {
			auto read = [&](const char *name, double &target) {
				if (auto bound = GetStructField(*extent, name)) {
					target = bound->Get<double>();
				}
			};
			read("x_min", result.bounds.x_min);
			read("x_max", result.bounds.x_max);
			read("y_min", result.bounds.y_min);
			read("y_max", result.bounds.y_max);
			read("z_min", result.bounds.z_min);
			read("z_max", result.bounds.z_max);
			read("m_min", result.bounds.m_min);
			read("m_max", result.bounds.m_max);
		}
		if (auto types = GetStructField(value, "types")) {
			for (idx_t i = 0; i < types->GetChildCount(); i++) {
				result.types.emplace_back(static_cast<string_view>(types->GetChild(i).Get<varchar_t>()));
			}
		}
		return result;
	}
};

static constexpr const char *GEOMETRY_TYPE_NAMES[] = {
    "unknown", "point", "linestring", "polygon", "multipoint", "multilinestring", "multipolygon", "geometrycollection"};
static constexpr const char *GEOMETRY_TYPE_TITLES[] = {
    "Unknown", "Point", "LineString", "Polygon", "MultiPoint", "MultiLineString", "MultiPolygon", "GeometryCollection"};
static constexpr const char *VERTEX_SUFFIXES[] = {"", "_z", "_m", "_zm"};
static constexpr const char *VERTEX_TITLES[] = {"", " Z", " M", " ZM"};

//! The geometry and vertex index of a stats() type name, as GeometryTypeSet numbers them
static bool ParseGeometryTypeName(const string &name, idx_t &geometry_idx, idx_t &vertex_idx) {
	for (idx_t v = 0; v < 4; v++) {
		for (idx_t g = 0; g < 8; g++) {
			if (name == string(GEOMETRY_TYPE_NAMES[g]) + VERTEX_SUFFIXES[v]) {
				geometry_idx = g;
				vertex_idx = v;
				return true;
			}
		}
	}
	return false;
}

static void SetGeospatialStatistics(const GeometryStatsSummary &summary,
                                    duckdb_parquet::GeospatialStatistics &geospatial) {
	auto &bounds = summary.bounds;
	if (bounds.HasXY()) {
		geospatial.__isset.bbox = true;
		geospatial.bbox.xmin = bounds.x_min;
		geospatial.bbox.xmax = bounds.x_max;
		geospatial.bbox.ymin = bounds.y_min;
		geospatial.bbox.ymax = bounds.y_max;
		if (bounds.HasZ()) {
			geospatial.bbox.__isset.zmin = true;
			geospatial.bbox.__isset.zmax = true;
			geospatial.bbox.zmin = bounds.z_min;
			geospatial.bbox.zmax = bounds.z_max;
		}
		if (bounds.HasM()) {
			geospatial.bbox.__isset.mmin = true;
			geospatial.bbox.__isset.mmax = true;
			geospatial.bbox.mmin = bounds.m_min;
			geospatial.bbox.mmax = bounds.m_max;
		}
	}
	geospatial.__isset.geospatial_types = true;
	for (auto &name : summary.types) {
		idx_t geometry_idx;
		idx_t vertex_idx;
		// the WKB codes of the types, which leave out the unknown type
		if (ParseGeometryTypeName(name, geometry_idx, vertex_idx) && geometry_idx > 0) {
			geospatial.geospatial_types.push_back(static_cast<int32_t>(geometry_idx + vertex_idx * 1000));
		}
	}
}

static ParquetWrittenStatistics::ColumnStatistic RealStatistic(string name, double real) {
	ParquetWrittenStatistics::ColumnStatistic result;
	result.name = std::move(name);
	result.real = real;
	return result;
}

static void AddGeometryWrittenStatistics(const cxx::Stats &stats,
                                         vector<ParquetWrittenStatistics::ColumnStatistic> &result) {
	auto summary = GeometryStatsSummary::FromValue(stats.GetValue());
	auto &bounds = summary.bounds;
	if (bounds.HasXY()) {
		result.push_back(RealStatistic("bbox_xmin", bounds.x_min));
		result.push_back(RealStatistic("bbox_xmax", bounds.x_max));
		result.push_back(RealStatistic("bbox_ymin", bounds.y_min));
		result.push_back(RealStatistic("bbox_ymax", bounds.y_max));
		if (bounds.HasZ()) {
			result.push_back(RealStatistic("bbox_zmin", bounds.z_min));
			result.push_back(RealStatistic("bbox_zmax", bounds.z_max));
		}
		if (bounds.HasM()) {
			result.push_back(RealStatistic("bbox_mmin", bounds.m_min));
			result.push_back(RealStatistic("bbox_mmax", bounds.m_max));
		}
	}
	if (!summary.types.empty()) {
		ParquetWrittenStatistics::ColumnStatistic types;
		types.name = "geo_types";
		types.text_list = summary.types;
		result.push_back(std::move(types));
	}
}

//! The coordinate system of a GeoParquet column: PROJJSON, nothing for the default OGC:CRS84, or for V2 the
//! definition as it is. The C++ writer also converts other definitions to PROJJSON, which needs a conversion the
//! C API does not have
static string GeoParquetCRS(const LogicalType &type, const string &column_name, GeoParquetVersion version) {
	auto &cxx_type = type.Get();
	if (cxx_type.GetParamCount() == 0) {
		return string();
	}
	auto param = cxx_type.GetParam(0);
	if (param.GetValue().IsNull()) {
		return string();
	}
	string definition(static_cast<string_view>(param.GetValue().Get<varchar_t>()));
	if (StringUtil::CIEquals(definition, "OGC:CRS84")) {
		return string();
	}
	auto first = definition.find_first_not_of(" \t\r\n");
	if (first != string::npos && definition[first] == '{') {
		return definition;
	}
	if (version != GeoParquetVersion::V2) {
		Throw<cxx::InvalidInputException>("Cannot write GeoParquet V1 metadata for column '%s': GeoParquet V1 only "
		                                  "supports PROJJSON CRS definitions",
		                                  column_name);
	}
	return definition;
}

void ParquetWriter::AddGeometryStats(idx_t col_idx, const string &column_name, const LogicalType &type,
                                     const cxx::Value &geometry_stats, duckdb_parquet::ColumnChunk &column_chunk) {
	auto &factory = GetFactory();
	auto stats = cxx::Stats::Create(factory, type.Get());
	stats.SetValue(geometry_stats);
	const auto version = options.geoparquet_version;
	if (version == GeoParquetVersion::NONE || version == GeoParquetVersion::BOTH || version == GeoParquetVersion::V2) {
		column_chunk.meta_data.__isset.geospatial_statistics = true;
		SetGeospatialStatistics(GeometryStatsSummary::FromValue(geometry_stats),
		                        column_chunk.meta_data.geospatial_statistics);
	}
	if (version == GeoParquetVersion::V1 || version == GeoParquetVersion::BOTH || version == GeoParquetVersion::V2) {
		auto entry = std::find_if(geoparquet_columns.begin(), geoparquet_columns.end(),
		                          [&](const GeoParquetColumnStats &column) { return column.name == column_name; });
		if (entry == geoparquet_columns.end()) {
			auto column_stats = cxx::Stats::Create(factory, type.Get());
			column_stats.Assign(stats);
			geoparquet_columns.push_back(GeoParquetColumnStats {column_name, type.id() == LogicalTypeId::GEOGRAPHY,
			                                                    GeoParquetCRS(type, column_name, version),
			                                                    std::move(column_stats)});
		} else {
			entry->stats.Merge(stats);
		}
	}
	if (stats_accumulator) {
		auto &unifier = *stats_accumulator->stats_unifiers[col_idx];
		if (!unifier.geo_stats) {
			unifier.geo_stats = cxx::Stats::Create(factory, type.Get());
			unifier.geo_stats->Assign(stats);
		} else {
			unifier.geo_stats->Merge(stats);
		}
	}
}

void ParquetWriter::WriteGeoParquetMetadata() {
	struct GeoColumn {
		const GeoParquetColumnStats *column;
		GeometryStatsSummary summary;
	};
	// the C++ writer emits the columns in the order of a hash map they are inserted in as they are first flushed
	std::unordered_map<string, idx_t> emit_order;
	for (idx_t i = 0; i < geoparquet_columns.size(); i++) {
		emit_order.emplace(geoparquet_columns[i].name, i);
	}
	vector<GeoColumn> columns;
	optional_ptr<const string> primary;
	idx_t primary_idx = 0;
	for (auto &order : emit_order) {
		auto &column = geoparquet_columns[order.second];
		auto summary = GeometryStatsSummary::FromValue(column.stats.GetValue());
		// GeoParquet has no M coordinates: those columns are left out
		if (summary.bounds.HasM()) {
			continue;
		}
		// the first column flushed is the primary one
		if (!primary || order.second < primary_idx) {
			primary = &column.name;
			primary_idx = order.second;
		}
		columns.push_back(GeoColumn {&column, std::move(summary)});
	}
	if (columns.empty()) {
		return;
	}
	auto doc = yyjson_mut_doc_new(nullptr);
	auto root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);
	const auto version = options.geoparquet_version;
	yyjson_mut_obj_add_strcpy(doc, root, "version", version == GeoParquetVersion::V2 ? "2.0.0" : "1.0.0");
	yyjson_mut_obj_add_strncpy(doc, root, "primary_column", primary->c_str(), primary->size());
	auto json_columns = yyjson_mut_obj_add_obj(doc, root, "columns");
	for (auto &entry : columns) {
		auto &column = *entry.column;
		auto column_json = yyjson_mut_obj_add_obj(doc, json_columns, column.name.c_str());
		yyjson_mut_obj_add_str(doc, column_json, "encoding", "WKB");
		auto geometry_types = yyjson_mut_obj_add_arr(doc, column_json, "geometry_types");
		for (auto &name : entry.summary.types) {
			idx_t geometry_idx;
			idx_t vertex_idx;
			if (ParseGeometryTypeName(name, geometry_idx, vertex_idx)) {
				auto title = string(GEOMETRY_TYPE_TITLES[geometry_idx]) + VERTEX_TITLES[vertex_idx];
				yyjson_mut_arr_add_strcpy(doc, geometry_types, title.c_str());
			}
		}
		if (column.is_geography) {
			yyjson_mut_obj_add_str(doc, column_json, "edges", "spherical");
		}
		auto &bounds = entry.summary.bounds;
		if (bounds.HasXY()) {
			auto bbox = yyjson_mut_obj_add_arr(doc, column_json, "bbox");
			yyjson_mut_arr_add_real(doc, bbox, bounds.x_min);
			yyjson_mut_arr_add_real(doc, bbox, bounds.y_min);
			if (bounds.HasZ()) {
				yyjson_mut_arr_add_real(doc, bbox, bounds.z_min);
			}
			yyjson_mut_arr_add_real(doc, bbox, bounds.x_max);
			yyjson_mut_arr_add_real(doc, bbox, bounds.y_max);
			if (bounds.HasZ()) {
				yyjson_mut_arr_add_real(doc, bbox, bounds.z_max);
			}
		}
		if (!column.crs.empty()) {
			auto crs_doc = yyjson_read(column.crs.c_str(), column.crs.size(), 0);
			if (crs_doc) {
				auto crs_val = yyjson_val_mut_copy(doc, yyjson_doc_get_root(crs_doc));
				yyjson_mut_obj_add(column_json, yyjson_mut_strcpy(doc, "crs"), crs_val);
				yyjson_doc_free(crs_doc);
			} else if (version != GeoParquetVersion::V2) {
				yyjson_mut_doc_free(doc);
				Throw<SerializationException>("Failed to parse CRS PROJJSON for column '%s'", column.name);
			}
		}
	}
	yyjson_write_err err;
	size_t len;
	char *json = yyjson_mut_write_opts(doc, 0, nullptr, &len, &err);
	if (!json) {
		yyjson_mut_doc_free(doc);
		Throw<SerializationException>("Failed to write JSON string: %s", err.msg);
	}
	file_meta_data.key_value_metadata.emplace_back();
	auto &kv = file_meta_data.key_value_metadata.back();
	kv.__set_key("geo");
	kv.__set_value(string(json, len));
	file_meta_data.__isset.key_value_metadata = true;
	free(json);
	yyjson_mut_doc_free(doc);
}

void ParquetWriter::GatherWrittenStatistics() {
	auto &factory = GetFactory();
	written_stats.row_count = NumericCast<idx_t>(file_meta_data.num_rows);
	for (auto &entry : stats_accumulator->nested_stats) {
		auto &stats = entry.second;
		vector<ParquetWrittenStatistics::ColumnStatistic> column_stats;
		column_stats.push_back(NumberStatistic("null_count", stats.null_count));
		column_stats.push_back(NumberStatistic("num_values", stats.num_values));
		written_stats.column_statistics.emplace_back(stats.column_name, std::move(column_stats));
	}
	for (auto &stats_unifier : stats_accumulator->stats_unifiers) {
		vector<ParquetWrittenStatistics::ColumnStatistic> column_stats;
		column_stats.push_back(NumberStatistic("column_size_bytes", stats_unifier->column_size_bytes));
		column_stats.push_back(NumberStatistic("num_values", stats_unifier->num_values));
		if (stats_unifier->all_min_max_set) {
			if (stats_unifier->min_is_set) {
				column_stats.push_back(
				    TextStatistic("min", stats_unifier->StatsToString(factory, stats_unifier->global_min)));
				column_stats.push_back(BooleanStatistic("min_is_exact", stats_unifier->min_is_exact));
			}
			if (stats_unifier->max_is_set) {
				column_stats.push_back(
				    TextStatistic("max", stats_unifier->StatsToString(factory, stats_unifier->global_max)));
				column_stats.push_back(BooleanStatistic("max_is_exact", stats_unifier->max_is_exact));
			}
		}
		if (stats_unifier->all_nulls_set) {
			column_stats.push_back(NumberStatistic("null_count", stats_unifier->null_count));
		}
		if (stats_unifier->can_have_nan) {
			column_stats.push_back(BooleanStatistic("has_nan", stats_unifier->nan_count != 0));
			column_stats.push_back(NumberStatistic("nan_count", stats_unifier->nan_count));
		}
		if (stats_unifier->geo_stats) {
			AddGeometryWrittenStatistics(*stats_unifier->geo_stats, column_stats);
		}
		if (!stats_unifier->variant_type.empty()) {
			column_stats.push_back(TextStatistic("variant_type", stats_unifier->variant_type));
		}
		written_stats.column_statistics.emplace_back(stats_unifier->column_name, std::move(column_stats));
	}
}

//===--------------------------------------------------------------------===//
// Writer
//===--------------------------------------------------------------------===//
static bool ContainsInterval(Factory &factory, const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::INTERVAL:
		return true;
	case LogicalTypeId::LIST:
		return ContainsInterval(factory, type.Get().GetListChildType());
	case LogicalTypeId::ARRAY:
		return ContainsInterval(factory, type.Get().GetArrayChildType());
	case LogicalTypeId::MAP:
		return ContainsInterval(factory, type.Get().GetMapKeyType()) ||
		       ContainsInterval(factory, type.Get().GetMapValueType());
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
	case LogicalTypeId::UNION:
		for (auto &child : GetNamedChildTypes(factory, type)) {
			if (ContainsInterval(factory, child.second)) {
				return true;
			}
		}
		return false;
	default:
		return false;
	}
}

static string CreatedBy() {
	auto result = "DuckDB version " + cxx::LibraryVersion();
#ifdef EXT_VERSION_PARQUET
	result += " (build " + string(EXT_VERSION_PARQUET) + ")";
#endif
	return result;
}

ParquetWriter::ParquetWriter(Context &context, ParquetWriterOptions &&options_p)
    : options(std::move(options_p)), file_meta_data(metadata_arena) {
	auto &factory = context.GetFactory();
	auto geoparquet_option = context.GetConfig().TryGetOption("enable_geoparquet_conversion");
	geoparquet_conversion =
	    geoparquet_option && !geoparquet_option->value.IsNull() && geoparquet_option->value.Get<bool>();
	fs = make_uniq<cxx::FileSystem>(context.GetFileSystem());
	std::vector<cxx::FileFlags> flags {cxx::FileFlags::WRITE, cxx::FileFlags::FILE_CREATE_NEW};
	// checking a remote path costs a request, so a remote output is opened like one that may exist
	if (!fs->IsRemote(options.file_name) && !fs->Exists(options.file_name)) {
		flags.push_back(cxx::FileFlags::EXCLUSIVE_CREATE);
	}
	handle = make_uniq<cxx::FileHandle>(fs->OpenFile(options.file_name, flags));

	if (options.footer_key) {
		// encrypted parquet files start with the string "PARE"
		WriteRaw(const_data_ptr_cast("PARE"), 4);
		// we only support this one for now, not "AES_GCM_CTR_V1"
		file_meta_data.encryption_algorithm.__isset.AES_GCM_V1 = true;
	} else {
		// parquet files start with the string "PAR1"
		WriteRaw(const_data_ptr_cast("PAR1"), 4);
	}

	file_meta_data.num_rows = 0;
	file_meta_data.version = UnsafeNumericCast<int32_t>(options.parquet_version);
	file_meta_data.__isset.created_by = true;
	file_meta_data.created_by = CreatedBy();

	auto add_kv = [&](const string &key, const string &value) {
		file_meta_data.key_value_metadata.emplace_back();
		auto &kv = file_meta_data.key_value_metadata.back();
		kv.__set_key(key);
		kv.__set_value(value);
		file_meta_data.__isset.key_value_metadata = true;
	};
	for (auto &kv_pair : options.kv_metadata) {
		add_kv(kv_pair.first, kv_pair.second);
	}
	if (options.enable_bloom_filters) {
		for (const auto &type : options.sql_types) {
			if (ContainsInterval(factory, type)) {
				// readers require this capability before probing the additional normalized hashes
				add_kv("duckdb.interval_bloom_filter", "normalized-v1");
				break;
			}
		}
	}
	if (options.gather_statistics) {
		stats_accumulator = make_uniq<ParquetStatsAccumulator>();
	}
	InitializeColumnWriters();
	bool needs_analysis = false;
	for (auto &column_writer : column_writers) {
		if (column_writer->Type().id() == LogicalTypeId::VARIANT) {
			has_variant_columns = true;
			needs_analysis = needs_analysis || column_writer->Cast<VariantColumnWriter>().NeedsAnalysis();
		}
	}
	if (!needs_analysis) {
		InitializeSchemaElements();
	}
}

std::optional<string> ParquetWriter::GetShreddingType(const string &column_name) const {
	for (auto &entry : options.shredding_types) {
		if (StringUtil::CIEquals(entry.first, column_name)) {
			return entry.second;
		}
	}
	return std::nullopt;
}

cxx::LogicalType ParquetWriter::WrittenType(idx_t col_idx) const {
	auto &column_writer = *column_writers[col_idx];
	if (column_writer.Type().id() == LogicalTypeId::VARIANT) {
		return column_writer.Cast<VariantColumnWriter>().TransformedType().Get().Copy();
	}
	return options.sql_types[col_idx].Get().Copy();
}

//! The name of column col_idx in the expressions that convert the columns of a row group
static string TransformInputName(idx_t col_idx) {
	return "c" + std::to_string(col_idx);
}

void ParquetWriter::AnalyzeVariantColumns(cxx::ColumnDataCollection &buffer) {
	// as the C++ writer: the first row group picks the shredding, which the schema of the file then keeps
	lock_guard<mutex> glock(lock);
	if (!file_meta_data.schema.empty()) {
		return;
	}
	auto &factory = GetFactory();
	for (idx_t col_idx = 0; col_idx < column_writers.size(); col_idx++) {
		auto &column_writer = *column_writers[col_idx];
		if (column_writer.Type().id() != LogicalTypeId::VARIANT ||
		    !column_writer.Cast<VariantColumnWriter>().NeedsAnalysis()) {
			continue;
		}
		vector<cxx::LogicalType> types;
		types.push_back(options.sql_types[col_idx].Get().Copy());
		auto executor = cxx::ExpressionExecutor::Create(factory, "variant_shredding_type(v)", {"v"}, types);
		auto shared = buffer.CreateSharedScanState({col_idx});
		auto worker = buffer.CreateWorkerScanState();
		cxx::DataChunk chunk(factory, types);
		while (buffer.Scan(shared, worker, chunk)) {
			if (chunk.GetRowCount() != 0) {
				executor.Update(chunk);
			}
		}
		vector<cxx::LogicalType> result_types;
		result_types.push_back(executor.GetReturnType());
		cxx::DataChunk result_chunk(factory, result_types);
		auto result = result_chunk.GetVector(0);
		executor.Finalize(result);
		auto shredding = result.GetValue(0);
		column_writer.Cast<VariantColumnWriter>().SetShredding(
		    shredding.IsNull() ? "VARIANT" : string(static_cast<string_view>(shredding.Get<varchar_t>())));
	}
	InitializeSchemaElements();
}

cxx::ColumnDataCollection ParquetWriter::TransformVariantColumns(cxx::ColumnDataCollection &buffer) {
	auto &factory = GetFactory();
	vector<string> names;
	vector<cxx::LogicalType> input_types;
	vector<cxx::LogicalType> written_types;
	for (idx_t col_idx = 0; col_idx < column_writers.size(); col_idx++) {
		names.push_back(TransformInputName(col_idx));
		input_types.push_back(options.sql_types[col_idx].Get().Copy());
		written_types.push_back(WrittenType(col_idx));
	}
	// an executor per VARIANT column, created for the row group: executors are not shared between threads
	vector<std::optional<cxx::ExpressionExecutor>> executors(column_writers.size());
	for (idx_t col_idx = 0; col_idx < column_writers.size(); col_idx++) {
		if (column_writers[col_idx]->Type().id() != LogicalTypeId::VARIANT) {
			continue;
		}
		auto &variant_writer = column_writers[col_idx]->Cast<VariantColumnWriter>();
		executors[col_idx].emplace(cxx::ExpressionExecutor::Create(
		    factory, variant_writer.TransformExpression(cxx::RenderQuotedIdentifier(names[col_idx])), names,
		    input_types));
	}
	cxx::ColumnDataCollection result(factory, written_types);
	auto shared = buffer.CreateSharedScanState();
	auto worker = buffer.CreateWorkerScanState();
	cxx::DataChunk input(factory, input_types);
	cxx::DataChunk output(factory, written_types);
	while (buffer.Scan(shared, worker, input)) {
		if (input.GetRowCount() == 0) {
			continue;
		}
		output.Clear();
		for (idx_t col_idx = 0; col_idx < column_writers.size(); col_idx++) {
			auto target = output.GetVector(col_idx);
			if (executors[col_idx]) {
				executors[col_idx]->Execute(input, target);
			} else {
				target.Reference(input.GetVector(col_idx));
			}
		}
		result.Append(output);
	}
	return result;
}

ParquetWriter::~ParquetWriter() {
}

void ParquetWriter::InitializeColumnWriters() {
	auto &names = options.column_names;
	auto &types = options.sql_types;
	D_ASSERT(types.size() == names.size());
	column_writers.clear();
	for (idx_t i = 0; i < types.size(); i++) {
		const bool can_have_nulls = options.not_null_columns.empty() || !options.not_null_columns[i];
		column_writers.push_back(ColumnWriter::CreateWriterRecursive(*this, vector<string>(), types[i], names[i],
		                                                             &options.field_ids, 0, 1, can_have_nulls));
		auto &column_writer = *column_writers.back();
		column_writer.bloom_filter_fallback = options.enable_bloom_filters &&
		                                      options.bloom_filter_fallback_size_threshold > 0 &&
		                                      column_writer.SupportsBloomFilterFallback();
	}
}

void ParquetWriter::InitializeSchemaElements() {
	// the root of the schema
	file_meta_data.schema.resize(1);
	file_meta_data.schema[0].name = "duckdb_schema";
	file_meta_data.schema[0].num_children = NumericCast<int32_t>(options.sql_types.size());
	file_meta_data.schema[0].__isset.num_children = true;
	file_meta_data.schema[0].repetition_type = duckdb_parquet::FieldRepetitionType::REQUIRED;
	file_meta_data.schema[0].__isset.repetition_type = true;

	idx_t unique_columns = 0;
	for (auto &column_writer : column_writers) {
		unique_columns += column_writer->FinalizeSchema(file_meta_data.schema);
	}

	duckdb_parquet::ColumnOrder column_order;
	column_order.__set_TYPE_ORDER(duckdb_parquet::TypeDefinedOrder());
	file_meta_data.column_orders.resize(unique_columns, column_order);
	file_meta_data.__isset.column_orders = true;

	if (stats_accumulator) {
		for (auto &column_writer : column_writers) {
			GetStatsUnifier(*column_writer, *stats_accumulator);
		}
	}
}

static bool IsNestedType(LogicalTypeId id) {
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

void ParquetWriter::PrepareRowGroup(cxx::ColumnDataCollection &buffer, PreparedRowGroup &result) {
	auto &factory = GetFactory();
	std::optional<cxx::ColumnDataCollection> transformed;
	if (has_variant_columns) {
		AnalyzeVariantColumns(buffer);
		transformed.emplace(TransformVariantColumns(buffer));
		for (auto &column_writer : column_writers) {
			result.variant_shredding.push_back(column_writer->Type().id() == LogicalTypeId::VARIANT
			                                       ? column_writer->Cast<VariantColumnWriter>().Shredding()
			                                       : std::nullopt);
		}
	}
	auto &data = transformed ? *transformed : buffer;
	const auto row_count = data.GetRowCount();
	const auto column_count = column_writers.size();

	auto &row_group = result.row_group;
	row_group.num_rows = NumericCast<int64_t>(row_count);
	row_group.__isset.file_offset = true;

	result.fallback_filter_bytes_remaining = options.bloom_filter_fallback_size_threshold;
	auto &states = result.states;

	// each pass scans only its own group of columns
	auto scan = [&](idx_t begin, idx_t end,
	                const std::function<void(idx_t col_idx, const ColumnInput &input)> &callback) {
		std::vector<idx_t> column_ids;
		std::vector<cxx::LogicalType> types;
		for (idx_t col_idx = begin; col_idx < end; col_idx++) {
			column_ids.push_back(col_idx);
			types.push_back(WrittenType(col_idx));
		}
		auto shared = data.CreateSharedScanState(column_ids);
		auto worker = data.CreateWorkerScanState();
		cxx::DataChunk chunk(factory, types);
		while (data.Scan(shared, worker, chunk)) {
			const auto count = chunk.GetRowCount();
			if (count == 0) {
				continue;
			}
			for (idx_t col_idx = begin; col_idx < end; col_idx++) {
				auto vector = chunk.GetVector(col_idx - begin);
				if (IsNestedType(options.sql_types[col_idx].id()) ||
				    options.sql_types[col_idx].id() == LogicalTypeId::VARIANT) {
					FlattenNested(vector);
				}
				ColumnInput input(vector, count);
				callback(col_idx, input);
			}
		}
	};

	// columns are written in groups, so a group's folded Bloom filters give bytes back to later groups
	static constexpr idx_t COLUMNS_PER_PASS = 8;
	for (idx_t begin = 0; begin < column_count; begin += COLUMNS_PER_PASS) {
		const auto end = MinValue<idx_t>(column_count, begin + COLUMNS_PER_PASS);
		bool needs_analyze = false;
		for (idx_t col_idx = begin; col_idx < end; col_idx++) {
			states.push_back(column_writers[col_idx]->InitializeWriteState(row_group));
			states.back()->fallback_filter_bytes_remaining = &result.fallback_filter_bytes_remaining;
			needs_analyze = needs_analyze || column_writers[col_idx]->HasAnalyze();
		}
		if (needs_analyze) {
			scan(begin, end, [&](idx_t col_idx, const ColumnInput &input) {
				auto &column_writer = *column_writers[col_idx];
				if (column_writer.HasAnalyze()) {
					column_writer.Analyze(*states[col_idx], nullptr, input);
				}
			});
			for (idx_t col_idx = begin; col_idx < end; col_idx++) {
				if (column_writers[col_idx]->HasAnalyze()) {
					column_writers[col_idx]->FinalizeAnalyze(*states[col_idx]);
				}
			}
		}

		// reserving these once at the start really pays off
		for (idx_t col_idx = begin; col_idx < end; col_idx++) {
			states[col_idx]->definition_levels.reserve(row_count);
		}
		scan(begin, end, [&](idx_t col_idx, const ColumnInput &input) {
			column_writers[col_idx]->Prepare(*states[col_idx], nullptr, input, true);
		});
		for (idx_t col_idx = begin; col_idx < end; col_idx++) {
			column_writers[col_idx]->BeginWrite(*states[col_idx]);
		}
		scan(begin, end,
		     [&](idx_t col_idx, const ColumnInput &input) { column_writers[col_idx]->Write(*states[col_idx], input); });
		for (idx_t col_idx = begin; col_idx < end; col_idx++) {
			column_writers[col_idx]->PrepareWrite(*states[col_idx]);
		}
	}
}

// Validation code adapted from Impala
static void ValidateOffsetInFile(const string &filename, idx_t col_idx, idx_t file_length, idx_t offset,
                                 const string &offset_name) {
	if (offset >= file_length) {
		// LCOV_EXCL_START
		throw IOException("File '%s': metadata is corrupt. Column %llu has invalid "
		                  "%s (offset=%llu file_size=%llu).",
		                  filename, static_cast<unsigned long long>(col_idx), offset_name,
		                  static_cast<unsigned long long>(offset), static_cast<unsigned long long>(file_length));
		// LCOV_EXCL_STOP
	}
}

static void ValidateColumnOffsets(const string &filename, idx_t file_length, const ParquetRowGroup &row_group) {
	for (idx_t i = 0; i < row_group.columns.size(); ++i) {
		const auto &col_chunk = row_group.columns[i];
		ValidateOffsetInFile(filename, i, file_length, NumericCast<idx_t>(col_chunk.meta_data.data_page_offset),
		                     "data page offset");
		auto col_start = NumericCast<idx_t>(col_chunk.meta_data.data_page_offset);
		// the file format requires that if a dictionary page exists, it be before data pages
		if (col_chunk.meta_data.__isset.dictionary_page_offset) {
			auto dictionary_offset = NumericCast<idx_t>(col_chunk.meta_data.dictionary_page_offset);
			ValidateOffsetInFile(filename, i, file_length, dictionary_offset, "dictionary page offset");
			if (dictionary_offset >= col_start) {
				// LCOV_EXCL_START
				throw IOException("Parquet file '%s': metadata is corrupt. Dictionary "
				                  "page (offset=%llu) must come before any data pages (offset=%llu).",
				                  filename, static_cast<unsigned long long>(dictionary_offset),
				                  static_cast<unsigned long long>(col_start));
				// LCOV_EXCL_STOP
			}
			col_start = dictionary_offset;
		}
		auto col_len = NumericCast<idx_t>(col_chunk.meta_data.total_compressed_size);
		auto col_end = col_start + col_len;
		if (col_end <= 0 || col_end > file_length) {
			// LCOV_EXCL_START
			throw IOException("Parquet file '%s': metadata is corrupt. Column %llu has "
			                  "invalid column offsets (offset=%llu, size=%llu, file_size=%llu).",
			                  filename, static_cast<unsigned long long>(i), static_cast<unsigned long long>(col_start),
			                  static_cast<unsigned long long>(col_len), static_cast<unsigned long long>(file_length));
			// LCOV_EXCL_STOP
		}
	}
}

void ParquetWriter::InitializeFromPreparedRowGroup(const PreparedRowGroup &prepared) {
	auto &shredding = prepared.variant_shredding;
	if (shredding.empty()) {
		return;
	}
	D_ASSERT(shredding.size() == column_writers.size());
	const bool initialize = file_meta_data.schema.empty();
	for (idx_t col_idx = 0; col_idx < column_writers.size(); col_idx++) {
		auto &column_writer = *column_writers[col_idx];
		if (column_writer.Type().id() != LogicalTypeId::VARIANT) {
			continue;
		}
		auto &variant_writer = column_writer.Cast<VariantColumnWriter>();
		if (initialize && variant_writer.NeedsAnalysis()) {
			variant_writer.SetShredding(*shredding[col_idx]);
		} else if (variant_writer.Shredding() != shredding[col_idx]) {
			throw InternalException(
			    "A row group prepared with another VARIANT shredding was flushed into a Parquet file");
		}
	}
	if (initialize) {
		InitializeSchemaElements();
	}
}

void ParquetWriter::FlushRowGroup(PreparedRowGroup &prepared) {
	lock_guard<mutex> glock(lock);
	auto &row_group = prepared.row_group;
	auto &states = prepared.states;
	if (states.empty()) {
		throw InternalException("Attempting to flush a row group with no rows");
	}
	InitializeFromPreparedRowGroup(prepared);
	row_group.file_offset = NumericCast<int64_t>(total_written);
	for (idx_t col_idx = 0; col_idx < states.size(); col_idx++) {
		auto write_state = std::move(states[col_idx]);
		column_writers[col_idx]->FinalizeWrite(*write_state);
	}
	// let's make sure all offsets are ay-okay
	ValidateColumnOffsets(options.file_name, total_written, row_group);

	row_group.total_compressed_size = NumericCast<int64_t>(total_written) - row_group.file_offset;
	row_group.__isset.total_compressed_size = true;

	if (options.footer_key) {
		const auto row_group_ordinal = file_meta_data.row_groups.size();
		if (row_group_ordinal > static_cast<idx_t>(std::numeric_limits<int16_t>::max())) {
			throw InvalidInputException("RowGroup ordinal exceeds 32767 when encryption enabled");
		}
		row_group.ordinal = NumericCast<int16_t>(row_group_ordinal);
		row_group.__isset.ordinal = true;
	}

	// append the row group to the file metadata
	file_meta_data.row_groups.push_back(row_group);
	file_meta_data.num_rows += row_group.num_rows;
	if (buffered_fallback_filter_bytes > options.bloom_filter_fallback_size_threshold) {
		FlushBloomFilters();
	}
}

void ParquetWriter::FlushBloomFilters() {
	std::sort(bloom_filters.begin(), bloom_filters.end(),
	          [](const ParquetBloomFilterEntry &a, const ParquetBloomFilterEntry &b) {
		          return a.column_idx < b.column_idx ||
		                 (a.column_idx == b.column_idx && a.row_group_idx < b.row_group_idx);
	          });
	for (auto &bloom_filter_entry : bloom_filters) {
		duckdb_parquet::BloomFilterHeader filter_header;
		auto &bloom_filter = *bloom_filter_entry.bloom_filter->Get();
		const auto bloom_filter_size = bloom_filter.GetLength();
		filter_header.numBytes = NumericCast<int32_t>(bloom_filter_size);
		filter_header.algorithm.__set_BLOCK(duckdb_parquet::SplitBlockAlgorithm());
		filter_header.compression.__set_UNCOMPRESSED(duckdb_parquet::Uncompressed());
		filter_header.hash.__set_XXHASH(duckdb_parquet::XxHash());

		auto &column_chunk =
		    file_meta_data.row_groups[bloom_filter_entry.row_group_idx].columns[bloom_filter_entry.column_idx];
		column_chunk.meta_data.__isset.bloom_filter_offset = true;
		column_chunk.meta_data.bloom_filter_offset = NumericCast<int64_t>(total_written);

		// in an encrypted file the header and the bitset are their own encrypted modules
		auto header_size = Write(filter_header);
		uint32_t bitset_size;
		if (options.footer_key) {
			bitset_size = WriteData(Encrypt(bloom_filter.GetCurrentLoc(), bloom_filter_size));
		} else {
			WriteRaw(bloom_filter.GetCurrentLoc(), bloom_filter_size);
			bitset_size = NumericCast<uint32_t>(bloom_filter_size);
		}
		column_chunk.meta_data.__isset.bloom_filter_length = true;
		column_chunk.meta_data.bloom_filter_length = NumericCast<int32_t>(header_size + bitset_size);
		bloom_filter_entry.bloom_filter.reset();
	}
	bloom_filters.clear();
	buffered_fallback_filter_bytes = 0;
}

void ParquetWriter::Finalize() {
	if (file_meta_data.schema.empty()) {
		// no row group picked the shredding: the VARIANT columns are not shredded
		for (auto &column_writer : column_writers) {
			if (column_writer->Type().id() == LogicalTypeId::VARIANT &&
			    column_writer->Cast<VariantColumnWriter>().NeedsAnalysis()) {
				column_writer->Cast<VariantColumnWriter>().SetShredding("VARIANT");
			}
		}
		InitializeSchemaElements();
	}
	// the remaining bloom filters go right before the page index and the footer
	FlushBloomFilters();

	// the page index goes right in front of the footer, so that a reader fetches it with the footer: first the
	// ColumnIndex of every column chunk, then the OffsetIndex of every column chunk
	for (auto &page_index : page_indexes) {
		D_ASSERT(!options.footer_key);
		if (!page_index.has_column_index) {
			continue;
		}
		auto &column_chunk = file_meta_data.row_groups[page_index.row_group_idx].columns[page_index.column_idx];
		column_chunk.column_index_offset = NumericCast<int64_t>(total_written);
		column_chunk.__isset.column_index_offset = true;
		column_chunk.column_index_length = NumericCast<int32_t>(Write(page_index.column_index));
		column_chunk.__isset.column_index_length = true;
	}
	for (auto &page_index : page_indexes) {
		auto &column_chunk = file_meta_data.row_groups[page_index.row_group_idx].columns[page_index.column_idx];
		column_chunk.offset_index_offset = NumericCast<int64_t>(total_written);
		column_chunk.__isset.offset_index_offset = true;
		column_chunk.offset_index_length = NumericCast<int32_t>(Write(page_index.offset_index));
		column_chunk.__isset.offset_index_length = true;
	}
	page_indexes.clear();

	if (geoparquet_conversion && options.geoparquet_version != GeoParquetVersion::NONE) {
		WriteGeoParquetMetadata();
	}
	const auto metadata_start_offset = total_written;
	if (options.footer_key) {
		// the crypto metadata is written unencrypted
		FileCryptoMetaData crypto_metadata(metadata_arena);
		duckdb_parquet::AesGcmV1 aes_gcm_v1(metadata_arena);
		duckdb_parquet::EncryptionAlgorithm alg(metadata_arena);
		alg.__set_AES_GCM_V1(aes_gcm_v1);
		crypto_metadata.__set_encryption_algorithm(alg);
		FileWriteStream stream(*this);
		WriteThrift(crypto_metadata, stream);
	}
	Write(file_meta_data);

	auto footer_size = NumericCast<uint32_t>(total_written - metadata_start_offset);
	WriteRaw(const_data_ptr_cast(&footer_size), sizeof(uint32_t));
	// parquet files also end with the string "PAR1", encrypted ones with "PARE"
	WriteRaw(const_data_ptr_cast(options.footer_key ? "PARE" : "PAR1"), 4);
	FlushWriteBuffer();

	if (stats_accumulator) {
		GatherWrittenStatistics();
	}
	written_stats.file_size_bytes = total_written;
	written_stats.footer_size_bytes = footer_size;
	written_stats.row_group_count = NumberOfRowGroups();

	handle->Close();
	handle.reset();
}

void ParquetWriter::Abort() {
	if (!handle) {
		return;
	}
	write_buffer.clear();
	handle->Abort();
	handle.reset();
}

void ParquetWriter::BufferPageIndex(idx_t col_idx, ParquetPageIndexEntry page_index) {
	if (options.footer_key) {
		// the page index of an encrypted file has to be encrypted as well - not supported (yet)
		return;
	}
	page_index.column_idx = col_idx;
	page_index.row_group_idx = file_meta_data.row_groups.size();
	page_indexes.push_back(std::move(page_index));
}

void ParquetWriter::BufferBloomFilter(idx_t col_idx, unique_ptr<ParquetBloomFilter> bloom_filter, bool fallback) {
	if (fallback) {
		buffered_fallback_filter_bytes += bloom_filter->Get()->GetLength();
	}
	ParquetBloomFilterEntry new_entry;
	new_entry.bloom_filter = std::move(bloom_filter);
	new_entry.column_idx = col_idx;
	new_entry.row_group_idx = file_meta_data.row_groups.size();
	bloom_filters.push_back(std::move(new_entry));
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
