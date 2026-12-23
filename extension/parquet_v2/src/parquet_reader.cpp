#include "parquet_reader.hpp"

#include "parquet_compression.hpp"
#include "parquet_crypto.hpp"
#include "parquet_statistics.hpp"

#include "yyjson.hpp"

#include <algorithm>
#include <deque>

namespace duckdb {
namespace parquet_v2 {

using namespace duckdb_yyjson; // NOLINT

void ThrowOutOfBuffer() {
	throw cxx::InvalidInputException("Out of buffer");
}

//! Rethrows the error of reading a file with the file named in its message
[[noreturn]] static void RethrowForFile(const string &path, const std::exception &ex) {
	auto cxx_exception = dynamic_cast<const cxx::Exception *>(&ex);
	string message =
	    cxx_exception && !cxx_exception->GetRawMessage().empty() ? cxx_exception->GetRawMessage() : string(ex.what());
	message = Format("Failed to read file \"%s\": %s", path, message);
	if (cxx_exception) {
		throw cxx::Exception(cxx_exception->GetCode(), message, message);
	}
	throw cxx::InvalidInputException(message);
}

//===--------------------------------------------------------------------===//
// Page decompression
//===--------------------------------------------------------------------===//
cxx::FileDecompressor &PageDecompressor::GetDecompressor(Context &context, const char *codec) {
	auto entry = decompressors.find(codec);
	if (entry != decompressors.end()) {
		return entry->second;
	}
	auto decompressor = context.CreateFileDecompressor(codec, path);
	if (!decompressor) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": there is no function to decompress codec \"%s\"",
		                                  path, codec);
	}
	return decompressors.emplace(codec, std::move(*decompressor)).first->second;
}

void PageDecompressor::Decompress(Context &context, CompressionCodec::type codec, const_data_ptr_t src, idx_t src_size,
                                  data_ptr_t dst, idx_t dst_size) {
	try {
		switch (codec) {
		case CompressionCodec::SNAPPY:
			DecompressPageBlock("snappy", src, src_size, dst, dst_size);
			return;
		case CompressionCodec::LZ4_RAW:
			DecompressPageBlock("lz4_raw", src, src_size, dst, dst_size);
			return;
		case CompressionCodec::LZ4:
			try {
				DecompressPageBlock("lz4_hadoop", src, src_size, dst, dst_size);
			} catch (std::exception &) {
				// early parquet-cpp writers used raw LZ4 under the legacy codec identifier
				DecompressPageBlock("lz4_raw", src, src_size, dst, dst_size);
			}
			return;
		case CompressionCodec::BROTLI:
			DecompressPageBlock("brotli", src, src_size, dst, dst_size);
			return;
		case CompressionCodec::GZIP:
			GetDecompressor(context, "gzip").DecompressBlock(src, src_size, dst, dst_size);
			return;
		case CompressionCodec::ZSTD:
			GetDecompressor(context, "zstd").DecompressBlock(src, src_size, dst, dst_size);
			return;
		default:
			break;
		}
	} catch (std::exception &ex) {
		RethrowForFile(path, ex);
	}
	Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Unsupported compression codec \"%s\". Supported "
	                                  "options are uncompressed, brotli, gzip, lz4, lz4_raw, snappy or zstd",
	                                  path, duckdb_parquet::to_string(codec));
}

//===--------------------------------------------------------------------===//
// Value conversions
//===--------------------------------------------------------------------===//
struct Int96 {
	uint32_t value[3];
};

static constexpr int64_t JULIAN_TO_UNIX_EPOCH_DAYS = 2440588LL;
static constexpr int64_t MSECS_PER_DAY = 86400000LL;
static constexpr int64_t MICROS_PER_DAY = MSECS_PER_DAY * 1000LL;
static constexpr int64_t NANOS_PER_DAY = MICROS_PER_DAY * 1000LL;
static constexpr int64_t TIMESTAMP_INFINITY = std::numeric_limits<int64_t>::max();
static constexpr int64_t TIMESTAMP_NINFINITY = -std::numeric_limits<int64_t>::max();

static bool TryMultiply(int64_t a, int64_t b, int64_t &result) {
	constexpr auto max = std::numeric_limits<int64_t>::max();
	constexpr auto min = std::numeric_limits<int64_t>::min();
	if (a != 0 && b != 0) {
		if ((a == -1 && b == min) || (b == -1 && a == min)) {
			return false;
		}
		if (a > 0 ? (b > 0 ? a > max / b : b < min / a) : (b > 0 ? a < min / b : a < max / b)) {
			return false;
		}
	}
	result = a * b;
	return true;
}
static bool TryAdd(int64_t a, int64_t b, int64_t &result) {
	constexpr auto max = std::numeric_limits<int64_t>::max();
	constexpr auto min = std::numeric_limits<int64_t>::min();
	if ((b > 0 && a > max - b) || (b < 0 && a < min - b)) {
		return false;
	}
	result = a + b;
	return true;
}
static bool IsFinite(int64_t value) {
	return value != TIMESTAMP_INFINITY && value != TIMESTAMP_NINFINITY;
}

//! What a conversion needs to know besides the value
struct ConvertState {
	const ParquetColumnSchema &schema;
	const ParquetOptions &options;
	const string &path;
	bool is_json;
	//! Backs the strings a conversion produces
	std::deque<string> *storage;
};

template <class P>
struct Identity {
	using OUT = P;
	static OUT Convert(const P &input, ConvertState &) {
		return input;
	}
};

template <class P, class T>
struct CastTo {
	using OUT = T;
	static OUT Convert(const P &input, ConvertState &) {
		return static_cast<T>(input);
	}
};

struct BoolConvert {
	using OUT = bool;
	static OUT Convert(const uint8_t &input, ConvertState &) {
		return input != 0;
	}
};

[[noreturn]] static void ThrowInvalidTime(int64_t raw) {
	Throw<cxx::InvalidInputException>("Invalid TIME value %lld in Parquet file - TIME values must be within a day",
	                                  static_cast<long long>(raw));
}

template <class T>
static T WrapTime(T raw, T day) {
	if (raw == day) {
		return raw;
	}
	const auto modulus = raw % day;
	return modulus + (modulus < 0) * day;
}

static uint64_t TimeTzBits(int64_t micros) {
	return cxx::dtime_tz_t(micros, 0).GetBits();
}

struct TimeMsConvert {
	using OUT = int64_t;
	static OUT Convert(const int32_t &input, ConvertState &) {
		if (input < 0 || input > MSECS_PER_DAY) {
			ThrowInvalidTime(input);
		}
		return static_cast<int64_t>(input) * 1000;
	}
};

template <int64_t DAY>
struct TimeConvert {
	using OUT = int64_t;
	static OUT Convert(const int64_t &input, ConvertState &) {
		if (input < 0 || input > DAY) {
			ThrowInvalidTime(input);
		}
		return input;
	}
};

struct TimeTzMsConvert {
	using OUT = uint64_t;
	static OUT Convert(const int32_t &input, ConvertState &) {
		return TimeTzBits(static_cast<int64_t>(WrapTime<int32_t>(input, static_cast<int32_t>(MSECS_PER_DAY))) * 1000);
	}
};

struct TimeTzMicrosConvert {
	using OUT = uint64_t;
	static OUT Convert(const int64_t &input, ConvertState &) {
		return TimeTzBits(WrapTime<int64_t>(input, MICROS_PER_DAY));
	}
};

struct TimeTzNanosConvert {
	using OUT = uint64_t;
	static OUT Convert(const int64_t &input, ConvertState &) {
		return TimeTzBits(WrapTime<int64_t>(input, NANOS_PER_DAY) / 1000);
	}
};

struct ImpalaTimestampConvert {
	using OUT = int64_t;
	static OUT Convert(const Int96 &input, ConvertState &) {
		auto days = static_cast<int64_t>(input.value[2]) - JULIAN_TO_UNIX_EPOCH_DAYS;
		auto nanos = Load<int64_t>(reinterpret_cast<const_data_ptr_t>(input.value));
		int64_t result;
		if (!TryMultiply(days, MICROS_PER_DAY, result) || !TryAdd(result, nanos / 1000, result)) {
			throw cxx::InvalidInputException("Int96 timestamp is out of range");
		}
		return result;
	}
};

struct ImpalaTimestampNsConvert {
	using OUT = int64_t;
	static OUT Convert(const Int96 &input, ConvertState &) {
		auto days = static_cast<int64_t>(input.value[2]) - JULIAN_TO_UNIX_EPOCH_DAYS;
		auto nanos = Load<int64_t>(reinterpret_cast<const_data_ptr_t>(input.value));
		int64_t day_nanos;
		int64_t result;
		if (days < 0) {
			if (!TryMultiply(days + 1, NANOS_PER_DAY, day_nanos) || !TryAdd(nanos, -NANOS_PER_DAY, nanos) ||
			    !TryAdd(day_nanos, nanos, result)) {
				return TIMESTAMP_NINFINITY;
			}
			return result;
		}
		if (!TryMultiply(days, NANOS_PER_DAY, day_nanos) || !TryAdd(day_nanos, nanos, result)) {
			return TIMESTAMP_INFINITY;
		}
		return result;
	}
};

//! An INT96 value read as STRUCT(date DATE, "time" TIME_NS)
struct Int96Struct {
	int32_t date;
	int64_t time;
};

struct Int96StructConvert {
	using OUT = Int96Struct;
	static OUT Convert(const Int96 &input, ConvertState &) {
		auto days = static_cast<int64_t>(input.value[2]) - JULIAN_TO_UNIX_EPOCH_DAYS;
		// the Julian day is unsigned, so the day count can lie outside the finite DATE range
		constexpr int64_t date_infinity = std::numeric_limits<int32_t>::max();
		if (days <= -date_infinity || days >= date_infinity) {
			throw cxx::InvalidInputException("Int96 timestamp is out of range");
		}
		auto nanos = Load<int64_t>(reinterpret_cast<const_data_ptr_t>(input.value));
		if (nanos < 0 || nanos > NANOS_PER_DAY) {
			ThrowInvalidTime(nanos);
		}
		return Int96Struct {static_cast<int32_t>(days), nanos};
	}
};

//! Scales an epoch value up to a finer unit; infinities stay infinite
template <int64_t FACTOR>
struct TimestampScaleConvert {
	using OUT = int64_t;
	static OUT Convert(const int64_t &input, ConvertState &) {
		if (!IsFinite(input)) {
			return input;
		}
		int64_t result;
		if (!TryMultiply(input, FACTOR, result)) {
			throw cxx::ConversionException("Could not convert Timestamp to a finer unit: value out of range");
		}
		return result;
	}
};

template <class P, class T>
struct DecimalIntConvert {
	using OUT = T;
	static OUT Convert(const P &input, ConvertState &) {
		return static_cast<T>(input);
	}
};

template <class P>
struct DecimalIntConvert<P, cxx::int128_t> {
	using OUT = cxx::int128_t;
	static OUT Convert(const P &input, ConvertState &) {
		cxx::int128_t result;
		result.lower = static_cast<uint64_t>(static_cast<int64_t>(input));
		result.upper = input < 0 ? -1 : 0;
		return result;
	}
};

//! A big-endian two's complement decimal of any length, in the little-endian storage type of the column
template <class T>
struct DecimalBytesConvert {
	using OUT = T;
	static OUT Convert(const string_view &input, ConvertState &) {
		T result;
		std::memset(&result, 0, sizeof(T));
		const auto size = input.size();
		if (size == 0) {
			return result;
		}
		auto data = reinterpret_cast<const uint8_t *>(input.data());
		const bool negative = (data[0] & 0x80) != 0;
		const uint8_t sign_byte = negative ? 0xFF : 0x00;
		uint8_t bytes[sizeof(T)];
		for (idx_t i = 0; i < sizeof(T); i++) {
			bytes[i] = i < size ? data[size - 1 - i] : sign_byte;
		}
		bool invalid = false;
		for (idx_t i = sizeof(T); i < size; i++) {
			invalid |= data[size - 1 - i] != sign_byte;
		}
		invalid |= ((bytes[sizeof(T) - 1] & 0x80) != 0) != negative;
		if (invalid) {
			throw cxx::DataCorruptionException("Invalid decimal encoding in Parquet file");
		}
		std::memcpy(&result, bytes, sizeof(T));
		return result;
	}
};

//! A wide decimal (more than 38 digits) is a BIGNUM blob of its backing integer
static string_view EncodeWideDecimal(std::vector<uint8_t> magnitude, bool negative, ConvertState &state) {
	idx_t start = 0;
	while (start + 1 < magnitude.size() && magnitude[start] == 0) {
		start++;
	}
	cxx::bignum_t::Decoded decoded;
	decoded.magnitude.assign(magnitude.begin() + static_cast<std::ptrdiff_t>(start), magnitude.end());
	if (decoded.magnitude.empty()) {
		decoded.magnitude.push_back(0);
	}
	decoded.is_negative = negative && !(decoded.magnitude.size() == 1 && decoded.magnitude[0] == 0);
	auto encoded = cxx::bignum_t::Encode(decoded);
	state.storage->emplace_back(encoded.begin(), encoded.end());
	return state.storage->back();
}

//! The magnitude of a big-endian two's complement number
static std::vector<uint8_t> TwosComplementMagnitude(const uint8_t *data, idx_t size, bool &negative) {
	std::vector<uint8_t> magnitude(data, data + size);
	negative = size > 0 && (magnitude[0] & 0x80) != 0;
	if (negative) {
		for (auto &byte : magnitude) {
			byte = static_cast<uint8_t>(~byte);
		}
		for (idx_t i = size; i > 0; i--) {
			if (++magnitude[i - 1] != 0) {
				break;
			}
		}
	}
	return magnitude;
}

struct WideDecimalBytesConvert {
	using OUT = string_view;
	static OUT Convert(const string_view &input, ConvertState &state) {
		bool negative;
		auto magnitude =
		    TwosComplementMagnitude(reinterpret_cast<const uint8_t *>(input.data()), input.size(), negative);
		return EncodeWideDecimal(std::move(magnitude), negative, state);
	}
};

//! An INT32/INT64-backed decimal whose declared width is above 38
template <class P>
struct WideDecimalIntConvert {
	using OUT = string_view;
	static OUT Convert(const P &input, ConvertState &state) {
		uint8_t bytes[sizeof(P)];
		auto value = static_cast<uint64_t>(static_cast<int64_t>(input));
		for (idx_t i = 0; i < sizeof(P); i++) {
			bytes[sizeof(P) - 1 - i] = static_cast<uint8_t>(value >> (8 * i));
		}
		bool negative;
		auto magnitude = TwosComplementMagnitude(bytes, sizeof(P), negative);
		return EncodeWideDecimal(std::move(magnitude), negative, state);
	}
};

static void CheckFixedLength(const string_view &input, idx_t expected, const char *type_name) {
	if (input.size() != expected) {
		Throw<cxx::InvalidInputException>("Invalid %s value of %llu bytes in Parquet file, expected %llu", type_name,
		                                  static_cast<unsigned long long>(input.size()),
		                                  static_cast<unsigned long long>(expected));
	}
}

struct UUIDConvert {
	using OUT = cxx::int128_t;
	static OUT Convert(const string_view &input, ConvertState &) {
		CheckFixedLength(input, 16, "UUID");
		auto data = reinterpret_cast<const uint8_t *>(input.data());
		uint64_t upper = 0;
		uint64_t lower = 0;
		for (idx_t i = 0; i < 8; i++) {
			upper = (upper << 8) | data[i];
			lower = (lower << 8) | data[i + 8];
		}
		cxx::int128_t result;
		result.lower = lower;
		result.upper = static_cast<int64_t>(upper ^ (uint64_t(1) << 63));
		return result;
	}
};

struct IntervalConvert {
	using OUT = cxx::interval_t;
	static OUT Convert(const string_view &input, ConvertState &) {
		CheckFixedLength(input, 12, "INTERVAL");
		auto data = reinterpret_cast<const_data_ptr_t>(input.data());
		cxx::interval_t result;
		result.months = static_cast<int32_t>(Load<uint32_t>(data));
		result.days = static_cast<int32_t>(Load<uint32_t>(data + 4));
		result.micros = static_cast<int64_t>(Load<uint32_t>(data + 8)) * 1000;
		return result;
	}
};

struct Float16Convert {
	using OUT = float;
	static OUT Convert(const string_view &input, ConvertState &) {
		CheckFixedLength(input, 2, "FLOAT16");
		return Float16ToFloat32(Load<uint16_t>(reinterpret_cast<const_data_ptr_t>(input.data())));
	}
};

struct BlobConvert {
	using OUT = string_view;
	static OUT Convert(const string_view &input, ConvertState &) {
		return input;
	}
};

//! Replaces the bytes of invalid UTF-8 sequences with '?' (REPLACE) or drops them (IGNORE)
static string RepairUTF8(const string_view &input, bool replace) {
	string result;
	result.reserve(input.size());
	idx_t i = 0;
	while (i < input.size()) {
		auto c = static_cast<uint8_t>(input[i]);
		idx_t length = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
		if (length > 0 && i + length <= input.size() && StringIsValidUTF8(input.data() + i, length)) {
			result.append(input.data() + i, length);
			i += length;
			continue;
		}
		// an invalid sequence: its first byte, and the continuation bytes that follow it
		idx_t end = i + 1;
		while (length > 1 && end < input.size() && end < i + length &&
		       (static_cast<uint8_t>(input[end]) & 0xC0) == 0x80) {
			end++;
		}
		if (replace) {
			result.append(end - i, '?');
		}
		i = end;
	}
	return result;
}

struct VarcharConvert {
	using OUT = string_view;
	static OUT Convert(const string_view &input, ConvertState &state) {
		if (state.is_json) {
			yyjson_read_err error;
			auto doc =
			    yyjson_read_opts(const_cast<char *>(input.data()), input.size(), YYJSON_READ_NOFLAG, nullptr, &error);
			if (!doc) {
				Throw<cxx::InvalidInputException>("Invalid JSON found in Parquet file: %s", string(error.msg));
			}
			yyjson_doc_free(doc);
			return input;
		}
		if (StringIsValidUTF8(input.data(), input.size())) {
			return input;
		}
		switch (state.options.utf8_validation) {
		case ParquetUtf8Validation::REPLACE_UTF8:
			state.storage->push_back(RepairUTF8(input, true));
			return state.storage->back();
		case ParquetUtf8Validation::IGNORE_UTF8:
			state.storage->push_back(RepairUTF8(input, false));
			return state.storage->back();
		default:
			Throw<cxx::InvalidInputException>(
			    "Invalid string encoding found in Parquet file \"%s\": value \"%s\" is not valid UTF8!", state.path,
			    BlobToString(string(input)));
		}
	}
};

//===--------------------------------------------------------------------===//
// Column reader
//===--------------------------------------------------------------------===//
ColumnReader::ColumnReader(ParquetFile &file_p, const ParquetColumnSchema &schema_p, const ParquetOptions &options_p)
    : file(file_p), schema(schema_p), options(options_p), max_define(static_cast<uint8_t>(schema_p.max_define)),
      max_repeat(static_cast<uint8_t>(schema_p.max_repeat)) {
	// the definition and repetition levels of a page are read into bytes
	const idx_t max_level = std::numeric_limits<uint8_t>::max();
	if (schema.max_define > max_level || schema.max_repeat > max_level) {
		Throw<cxx::NotImplementedException>(
		    "Failed to read file \"%s\": column \"%s\" is nested too deeply, it has definition level %llu and "
		    "repetition level %llu and levels above %llu are not supported",
		    file.GetPath(), schema.name, static_cast<unsigned long long>(schema.max_define),
		    static_cast<unsigned long long>(schema.max_repeat), static_cast<unsigned long long>(max_level));
	}
}

ColumnReader::~ColumnReader() = default;

PrimitiveColumnReader::PrimitiveColumnReader(ParquetFile &file_p, const ParquetColumnSchema &schema_p,
                                             const ParquetOptions &options_p)
    : ColumnReader(file_p, schema_p, options_p) {
	transport = file.CreateTransport();
	protocol = make_uniq<ThriftFileProtocol>(transport);
	for (auto buffer : {&delta_lengths, &delta_suffixes, &module_buffer, &decrypted_header, &decrypted_body,
	                    &page_buffer, &compressed_buffer, &decoded_buffer, &dictionary_page_buffer}) {
		buffer->SetContextSlot(&active_context, small_buffers);
	}
}

void PrimitiveColumnReader::SetOffsetIndexes(const std::unordered_map<idx_t, ParquetOffsetIndex> &offset_indexes,
                                             const vector<ParquetRowRange> &row_ranges) {
	auto entry = offset_indexes.find(schema.column_index);
	offset_index = max_repeat == 0 && !encrypted && entry != offset_indexes.end() ? &entry->second : nullptr;
	page_needed.clear();
	if (!offset_index) {
		return;
	}
	auto &locations = *offset_index;
	const auto chunk_rows = static_cast<idx_t>(chunk->meta_data.num_values);
	page_needed.resize(locations.size(), false);
	for (idx_t page_idx = 0; page_idx < locations.size(); page_idx++) {
		const auto begin = locations[page_idx].first_row_index;
		const auto end = begin + PageRowCount(locations, page_idx, chunk_rows);
		for (auto &range : row_ranges) {
			if (range.begin < end && begin < range.end) {
				page_needed[page_idx] = true;
				break;
			}
		}
	}
}

//! A chunk with at least this many small cached blocks may be read whole instead of page by page ...
static constexpr idx_t WHOLE_CHUNK_AFTER_CACHED_BLOCKS = 4;
//! ... when it is at most this share of the memory limit
static constexpr idx_t WHOLE_CHUNK_MAX_MEMORY_SHARE = 4;
//! How many page buffers a reader that shares its pages keeps for reuse
static constexpr idx_t SHARED_PAGE_POOL_SIZE = 8;

//! The memory limit, from the setting as `duckdb_settings()` shows it (e.g. "8.0 MiB"); 0 when it cannot be read
static idx_t MemoryLimit(Context &context) {
	auto option = context.GetConfig().TryGetOption("memory_limit");
	if (!option || option->value.IsNull()) {
		return 0;
	}
	auto text = string(static_cast<string_view>(option->value.Get<cxx::varchar_t>()));
	char *end = nullptr;
	auto number = std::strtod(text.c_str(), &end);
	if (end == text.c_str() || number < 0) {
		return 0;
	}
	auto unit = string(end);
	unit.erase(0, unit.find_first_not_of(' '));
	static const std::pair<const char *, double> UNITS[] = {
	    {"byte", 1.0},         {"bytes", 1.0},           {"KiB", 1024.0}, {"MiB", 1048576.0},
	    {"GiB", 1073741824.0}, {"TiB", 1099511627776.0}, {"kB", 1000.0},  {"MB", 1000000.0},
	    {"GB", 1000000000.0},  {"TB", 1000000000000.0}};
	for (auto &entry : UNITS) {
		if (unit == entry.first) {
			return static_cast<idx_t>(number * entry.second);
		}
	}
	return 0;
}

bool ShouldReadColumnChunkWhole(Context &context, cxx::FileHandle &handle, idx_t chunk_start, idx_t chunk_size,
                                const ParquetOffsetIndex &locations, const vector<bool> &page_needed) {
	if (handle.GetCacheState(chunk_start, chunk_size).cached_block_count < WHOLE_CHUNK_AFTER_CACHED_BLOCKS) {
		return false;
	}
	bool all_cached = true;
	for (idx_t page_idx = 0; page_idx < locations.size() && all_cached; page_idx++) {
		if (page_idx < page_needed.size() && page_needed[page_idx]) {
			all_cached =
			    handle.GetCacheState(locations[page_idx].offset, locations[page_idx].compressed_page_size).fully_cached;
		}
	}
	if (all_cached) {
		// the pages need no I/O at all
		return false;
	}
	return chunk_size <= MemoryLimit(context) / WHOLE_CHUNK_MAX_MEMORY_SHARE;
}

bool PrimitiveColumnReader::ShouldReadChunkWhole(ColumnReadContext &read_context) const {
	return ShouldReadColumnChunkWhole(read_context.context, file.GetHandle(), chunk_start, chunk_size, *offset_index,
	                                  page_needed);
}

void PrimitiveColumnReader::LoadChunkBytes(ColumnReadContext &read_context) {
	active_context = &read_context.context;
	if (!chunk_loaded) {
		chunk_loaded = true;
		read_by_page = offset_index && !ShouldReadChunkWhole(read_context);
		if (!read_by_page && chunk_size > 0) {
			if (!transport->PrefetchFromHeads(read_context.context, read_context.heads, chunk_start, chunk_size)) {
				transport->Prefetch(read_context.context, chunk_start, chunk_size);
			}
			bytes_read += chunk_size;
		}
	}
	if (!read_by_page || transport->GetPrefetched(read_offset, 1)) {
		return;
	}
	// read by page: the bytes in front of the first data page (the dictionary), or a run of adjacent pages that are
	// read
	auto &locations = *offset_index;
	if (read_offset < locations[0].offset) {
		const auto size = locations[0].offset - read_offset;
		if (!transport->PrefetchFromHeads(read_context.context, read_context.heads, read_offset, size)) {
			transport->Prefetch(read_context.context, read_offset, size);
		}
		bytes_read += size;
		return;
	}
	auto it =
	    std::lower_bound(locations.begin(), locations.end(), read_offset,
	                     [](const ParquetPageLocation &location, idx_t offset) { return location.offset < offset; });
	if (it == locations.end() || it->offset != read_offset) {
		// not where a page starts: read without prefetching
		return;
	}
	auto page_idx = static_cast<idx_t>(it - locations.begin());
	auto end = locations[page_idx].offset + locations[page_idx].compressed_page_size;
	while (page_idx + 1 < locations.size() && page_needed[page_idx + 1] && locations[page_idx + 1].offset == end) {
		page_idx++;
		end += locations[page_idx].compressed_page_size;
	}
	end = std::min(end, file.GetFileSize());
	if (!transport->PrefetchFromHeads(read_context.context, read_context.heads, read_offset, end - read_offset)) {
		transport->Prefetch(read_context.context, read_offset, end - read_offset);
	}
	bytes_read += end - read_offset;
}

PrimitiveColumnReader::~PrimitiveColumnReader() = default;

bool ColumnChunkByteRange(const ColumnChunk &chunk, idx_t file_size, idx_t &start, idx_t &size) {
	if (!chunk.__isset.meta_data || chunk.__isset.file_path) {
		return false;
	}
	auto &meta = chunk.meta_data;
	if (meta.data_page_offset < 0 || meta.dictionary_page_offset < 0 || meta.index_page_offset < 0 ||
	    meta.total_compressed_size < 0) {
		return false;
	}
	// as PrimitiveColumnReader::BeginRowGroup: the chunk starts at the first of its pages
	start = static_cast<idx_t>(meta.data_page_offset);
	if (meta.__isset.dictionary_page_offset) {
		start = std::min(start, static_cast<idx_t>(meta.dictionary_page_offset));
	}
	if (meta.__isset.index_page_offset) {
		start = std::min(start, static_cast<idx_t>(meta.index_page_offset));
	}
	start = std::min(start, file_size);
	size = std::min(static_cast<idx_t>(meta.total_compressed_size), file_size - start);
	return true;
}

void PrimitiveColumnReader::BeginRowGroup(const RowGroup &row_group) {
	if (schema.column_index >= row_group.columns.size()) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": the row group has no column %llu", FilePath(),
		                                  static_cast<unsigned long long>(schema.column_index));
	}
	chunk = &row_group.columns[schema.column_index];
	offset_index = nullptr;
	encrypted = file.GetMetadata().encrypted;
	if (chunk->__isset.crypto_metadata && !encrypted) {
		throw cxx::InvalidInputException("File is encrypted but no file crypto metadata is set");
	}
	row_group_ordinal = row_group.ordinal;
	page_ordinal = 0;
	header_page_ordinal = -1;
	if (!chunk->__isset.meta_data) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": column chunk is missing its metadata",
		                                  FilePath());
	}
	if (chunk->__isset.file_path) {
		Throw<cxx::InvalidInputException>(
		    "Failed to read file \"%s\": Only inlined data files are supported (no references)", FilePath());
	}
	auto &meta = chunk->meta_data;
	if (meta.data_page_offset < 0 || meta.dictionary_page_offset < 0 || meta.index_page_offset < 0 ||
	    meta.total_compressed_size < 0) {
		Throw<cxx::DataCorruptionException>(
		    "Failed to read file \"%s\": metadata is corrupt. Column chunk has a negative offset or size", FilePath());
	}
	if (meta.num_values < 0) {
		Throw<cxx::DataCorruptionException>(
		    "Failed to read file \"%s\": metadata is corrupt. Column has invalid number of values (%lld)", FilePath(),
		    static_cast<long long>(meta.num_values));
	}
	if (schema.max_repeat == 0 && meta.num_values != row_group.num_rows) {
		Throw<cxx::DataCorruptionException>(
		    "Failed to read file \"%s\": metadata is corrupt. Column has %lld values but row group has %lld rows",
		    FilePath(), static_cast<long long>(meta.num_values), static_cast<long long>(row_group.num_rows));
	}
	// a column without definition levels cannot hold NULL values
	if (schema.max_define == 0 && meta.__isset.statistics && meta.statistics.__isset.null_count &&
	    meta.statistics.null_count > 0) {
		Throw<cxx::DataCorruptionException>("Failed to read file \"%s\": metadata is corrupt. Column \"%s\" cannot "
		                                    "hold NULL values but its statistics count %lld NULL values",
		                                    FilePath(), schema.name,
		                                    static_cast<long long>(meta.statistics.null_count));
	}
	// sometimes there is an extra offset for the dictionary, sometimes it is wrong
	read_offset = static_cast<idx_t>(meta.data_page_offset);
	if (meta.__isset.dictionary_page_offset && meta.dictionary_page_offset >= 4) {
		read_offset = static_cast<idx_t>(meta.dictionary_page_offset);
	}
	// the chunk starts at the first of its pages
	chunk_start = static_cast<idx_t>(meta.data_page_offset);
	if (meta.__isset.dictionary_page_offset && meta.dictionary_page_offset >= 0) {
		chunk_start = std::min(chunk_start, static_cast<idx_t>(meta.dictionary_page_offset));
	}
	if (meta.__isset.index_page_offset && meta.index_page_offset >= 0) {
		chunk_start = std::min(chunk_start, static_cast<idx_t>(meta.index_page_offset));
	}
	const auto file_size = file.GetFileSize();
	chunk_start = std::min(chunk_start, file_size);
	chunk_size = std::min(static_cast<idx_t>(meta.total_compressed_size), file_size - chunk_start);
	// the bytes are read by the first read, which knows whether the page index rules out pages
	transport->ClearPrefetch();
	chunk_loaded = false;
	read_by_page = false;
	page_needed.clear();
	header_arena = make_uniq<duckdb_parquet::ParquetArena>();
	rows_left_in_chunk = static_cast<idx_t>(meta.num_values);
	page_rows_available = 0;
	has_dictionary = false;
	encoding = PageEncoding::PLAIN;
}

const_data_ptr_t PrimitiveColumnReader::ReadPageBody(ColumnReadContext &read_context, const PageHeader &page_header,
                                                     DecodeBuffer &target) {
	const auto compressed_size = PageBodySize(page_header);
	const auto uncompressed_size = static_cast<idx_t>(page_header.uncompressed_page_size);
	const_data_ptr_t body;
	if (encrypted) {
		idx_t module_size;
		auto module = ReadModule(read_offset, module_size);
		auto module_type = ParquetCrypto::GetModule(*chunk, page_header.type);
		auto ordinal =
		    ParquetCrypto::GetFinalPageOrdinal(*chunk, module_type, static_cast<uint16_t>(header_page_ordinal));
		auto aad = ParquetCrypto::ModuleAAD(file.GetMetadata().file_aad, module_type, row_group_ordinal,
		                                    static_cast<int16_t>(schema.column_index), ordinal);
		auto plaintext = decrypted_body.Resize(compressed_size);
		ParquetCrypto::DecryptModule(read_context.context, *file.GetOptions().footer_key, aad, module, plaintext,
		                             compressed_size);
		body = plaintext;
		read_offset += module_size;
	} else {
		body = transport->GetPrefetched(read_offset, compressed_size);
		if (!body) {
			auto buffer = compressed_buffer.Resize(compressed_size);
			transport->ReadAt(buffer, compressed_size, read_offset);
			bytes_read += compressed_size;
			body = buffer;
		}
		read_offset += compressed_size;
	}
	if (page_header.type == PageType::DATA_PAGE_V2) {
		auto &v2 = page_header.data_page_header_v2;
		if (v2.repetition_levels_byte_length < 0 || v2.definition_levels_byte_length < 0) {
			Throw<cxx::InvalidInputException>(
			    "Failed to read file \"%s\": header inconsistency, repetition_levels_byte_length and "
			    "definition_levels_byte_length must be >= 0",
			    FilePath());
		}
		const auto levels_size =
		    static_cast<idx_t>(v2.repetition_levels_byte_length) + static_cast<idx_t>(v2.definition_levels_byte_length);
		const bool uncompressed =
		    (v2.__isset.is_compressed && !v2.is_compressed) || chunk->meta_data.codec == CompressionCodec::UNCOMPRESSED;
		if (uncompressed) {
			if (compressed_size != uncompressed_size) {
				Throw<cxx::InvalidInputException>(
				    "Parquet file (%s) corrupted: uncompressed page size mismatch (expected %d, actual: %d)",
				    FilePath(), page_header.uncompressed_page_size, page_header.compressed_page_size);
			}
			return body;
		}
		if (levels_size > uncompressed_size) {
			Throw<cxx::InvalidInputException>(
			    "Failed to read file \"%s\": header inconsistency, uncompressed_page_size "
			    "needs to be larger than repetition_levels_byte_length + "
			    "definition_levels_byte_length",
			    FilePath());
		}
		if (compressed_size < levels_size) {
			Throw<cxx::InvalidInputException>("Failed to read file \"%s\": header inconsistency, compressed_page_size "
			                                  "is smaller than repetition_levels_byte_length + "
			                                  "definition_levels_byte_length",
			                                  FilePath());
		}
		auto output = target.Resize(uncompressed_size);
		std::memcpy(output, body, levels_size);
		const auto compressed_values = compressed_size - levels_size;
		if (compressed_values == 0 && uncompressed_size > levels_size) {
			Throw<cxx::InvalidInputException>("Failed to read file \"%s\": header inconsistency, compressed_page_size "
			                                  "is too small for the declared value region",
			                                  FilePath());
		}
		if (compressed_values > 0) {
			read_context.decompressor.Decompress(read_context.context, chunk->meta_data.codec, body + levels_size,
			                                     compressed_values, output + levels_size,
			                                     uncompressed_size - levels_size);
		}
		return output;
	}
	if (chunk->meta_data.codec == CompressionCodec::UNCOMPRESSED) {
		if (compressed_size != uncompressed_size) {
			Throw<cxx::InvalidInputException>(
			    "Parquet file (%s) corrupted: uncompressed page size mismatch (expected %d, actual: %d)", FilePath(),
			    page_header.uncompressed_page_size, page_header.compressed_page_size);
		}
		return body;
	}
	auto output = target.Resize(uncompressed_size);
	read_context.decompressor.Decompress(read_context.context, chunk->meta_data.codec, body, compressed_size, output,
	                                     uncompressed_size);
	return output;
}

bool PrimitiveColumnReader::ReadPage(ColumnReadContext &read_context) {
	if (read_offset >= file.GetFileSize()) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": the column chunk ends before its values",
		                                  FilePath());
	}
	LoadChunkBytes(read_context);
	const auto header_offset = read_offset;
	PageHeader page_header(*header_arena);
	ReadPageHeader(read_context, page_header);
	if (page_header.compressed_page_size < 0 || page_header.uncompressed_page_size < 0) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Page sizes must be >= 0", FilePath());
	}
	switch (page_header.type) {
	case PageType::DATA_PAGE:
	case PageType::DATA_PAGE_V2:
		if (offset_index) {
			VerifyPageAgainstOffsetIndex(header_offset, page_header);
		}
		PrepareDataPage(read_context, page_header);
		return page_rows_available != 0;
	case PageType::DICTIONARY_PAGE: {
		auto body = ReadPageBody(read_context, page_header, dictionary_page_buffer);
		if (body != dictionary_page_buffer.Data()) {
			// the dictionary outlives the pages: keep a copy of what points into the prefetched chunk
			const auto size = static_cast<idx_t>(page_header.uncompressed_page_size);
			auto copy = dictionary_page_buffer.Resize(size);
			std::memcpy(copy, body, size);
			body = copy;
		}
		auto dictionary_size = page_header.dictionary_page_header.num_values;
		if (dictionary_size < 0) {
			Throw<cxx::InvalidInputException>(
			    "Failed to read file \"%s\": Invalid dictionary page header (num_values < 0)", FilePath());
		}
		ByteBuffer buffer(body, static_cast<idx_t>(page_header.uncompressed_page_size));
		plain_bit_pos = 0;
		LoadDictionary(buffer, static_cast<idx_t>(dictionary_size));
		has_dictionary = true;
		return false;
	}
	default:
		// index pages and unknown pages are skipped
		read_offset += OnDiskPageSize(page_header);
		return false;
	}
}

void PrimitiveColumnReader::ReadNextPage(ColumnReadContext &read_context) {
	while (!ReadPage(read_context)) {
	}
}

void PrimitiveColumnReader::VerifyPageAgainstOffsetIndex(idx_t header_offset, const PageHeader &page_header) const {
	// the page index is only used for non-repeated columns, whose pages hold one value per row
	auto &locations = *offset_index;
	auto it =
	    std::lower_bound(locations.begin(), locations.end(), header_offset,
	                     [](const ParquetPageLocation &location, idx_t offset) { return location.offset < offset; });
	if (it == locations.end() || it->offset != header_offset) {
		return;
	}
	const auto page_idx = static_cast<idx_t>(it - locations.begin());
	const auto index_rows = PageRowCount(locations, page_idx, static_cast<idx_t>(chunk->meta_data.num_values));
	const auto page_values = page_header.type == PageType::DATA_PAGE
	                             ? static_cast<idx_t>(page_header.data_page_header.num_values)
	                             : static_cast<idx_t>(page_header.data_page_header_v2.num_values);
	if (page_values != index_rows) {
		Throw<cxx::InvalidInputException>(
		    "Failed to read file \"%s\": the OffsetIndex of column \"%s\" is corrupt. Page %llu should hold %llu rows "
		    "according to the index, but holds %llu values. The file can be read without its page index: SET "
		    "parquet_use_page_index = false",
		    FilePath(), schema.name, static_cast<unsigned long long>(page_idx),
		    static_cast<unsigned long long>(index_rows), static_cast<unsigned long long>(page_values));
	}
}

idx_t PrimitiveColumnReader::SkipPages(ColumnReadContext &read_context, idx_t count) {
	active_context = &read_context.context;
	if (!offset_index || page_rows_available != 0 || count == 0) {
		// no page index, or still inside a page
		return 0;
	}
	auto &locations = *offset_index;
	while (read_offset < locations[0].offset) {
		// read the dictionary page (and anything else in front of the first data page) before jumping
		if (ReadPage(read_context)) {
			// a data page where the OffsetIndex has none: leave the page index alone
			return 0;
		}
	}
	// a non-repeated column has one value per row: the value count tells the row the next page starts at
	const auto chunk_rows = static_cast<idx_t>(chunk->meta_data.num_values);
	const auto current_row = chunk_rows - rows_left_in_chunk;
	const auto target_row = current_row + count;
	if (target_row >= chunk_rows) {
		// everything that is left is skipped: move past the last page
		auto &last = locations.back();
		read_offset = last.offset + last.compressed_page_size;
		rows_left_in_chunk = 0;
		return count;
	}
	// the last page that starts at or before the target row
	auto it =
	    std::upper_bound(locations.begin(), locations.end(), target_row,
	                     [](idx_t row, const ParquetPageLocation &location) { return row < location.first_row_index; });
	auto &target_page = *(it - 1);
	if (target_page.first_row_index <= current_row) {
		// the target lies in the page that starts here - read its header as usual
		return 0;
	}
	read_offset = target_page.offset;
	const auto skipped = target_page.first_row_index - current_row;
	rows_left_in_chunk -= skipped;
	return skipped;
}

const_data_ptr_t PrimitiveColumnReader::ReadModule(idx_t offset, idx_t &module_size) {
	uint8_t length_prefix[ParquetCrypto::LENGTH_BYTES];
	if (auto prefetched = transport->GetPrefetched(offset, ParquetCrypto::LENGTH_BYTES)) {
		std::memcpy(length_prefix, prefetched, ParquetCrypto::LENGTH_BYTES);
	} else {
		transport->ReadAt(length_prefix, ParquetCrypto::LENGTH_BYTES, offset);
		bytes_read += ParquetCrypto::LENGTH_BYTES;
	}
	module_size = ParquetCrypto::ModuleSize(length_prefix);
	if (auto prefetched = transport->GetPrefetched(offset, module_size)) {
		return prefetched;
	}
	auto buffer = module_buffer.Resize(module_size);
	transport->ReadAt(buffer, module_size, offset);
	bytes_read += module_size;
	return buffer;
}

void PrimitiveColumnReader::ReadPageHeader(ColumnReadContext &read_context, PageHeader &page_header) {
	if (!encrypted) {
		transport->SetLocation(read_offset);
		page_header.read(protocol.get());
		read_offset = transport->GetLocation();
		return;
	}
	// the header of every page is a module of its own, the ordinal of which counts the pages of the chunk
	auto module_type = ParquetCrypto::GetModuleHeader(*chunk, page_ordinal);
	header_page_ordinal = ParquetCrypto::GetFinalPageOrdinal(*chunk, module_type, page_ordinal);
	auto aad = ParquetCrypto::ModuleAAD(file.GetMetadata().file_aad, module_type, row_group_ordinal,
	                                    static_cast<int16_t>(schema.column_index), header_page_ordinal);
	idx_t module_size;
	auto module = ReadModule(read_offset, module_size);
	const auto plaintext_size = module_size - ParquetCrypto::FRAMING_BYTES;
	auto plaintext = decrypted_header.Resize(plaintext_size);
	ParquetCrypto::DecryptModule(read_context.context, *file.GetOptions().footer_key, aad, module, plaintext,
	                             plaintext_size);
	ReadDecrypted(page_header, plaintext, plaintext_size);
	read_offset += module_size;
	page_ordinal++;
}

idx_t PrimitiveColumnReader::PageBodySize(const PageHeader &page_header) const {
	auto size = static_cast<idx_t>(page_header.compressed_page_size);
	if (encrypted && chunk->__isset.crypto_metadata && !file.GetMetadata().file_aad.empty()) {
		// writers that authenticate the modules of a file (Arrow) count the framing of a body in its page size
		if (size < ParquetCrypto::FRAMING_BYTES) {
			Throw<cxx::DataCorruptionException>("Parquet file (%s) corrupted: compressed page size %d is smaller than "
			                                    "the encryption framing",
			                                    FilePath(), page_header.compressed_page_size);
		}
		size -= ParquetCrypto::FRAMING_BYTES;
	}
	return size;
}

idx_t PrimitiveColumnReader::OnDiskPageSize(const PageHeader &page_header) const {
	if (!encrypted) {
		return static_cast<idx_t>(page_header.compressed_page_size);
	}
	return PageBodySize(page_header) + ParquetCrypto::FRAMING_BYTES;
}

void PrimitiveColumnReader::PrepareDataPage(ColumnReadContext &read_context, const PageHeader &page_header) {
	const bool is_v1 = page_header.type == PageType::DATA_PAGE;
	if (is_v1 && !page_header.__isset.data_page_header) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Missing data page header from data page",
		                                  FilePath());
	}
	if (!is_v1 && !page_header.__isset.data_page_header_v2) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Missing data page header from data page v2",
		                                  FilePath());
	}
	const_data_ptr_t body;
	const auto page_size = static_cast<idx_t>(page_header.uncompressed_page_size);
	if (SharesPages()) {
		// a buffer no vector holds any more, as the vectors keep the pages their strings point into
		shared_page.reset();
		for (auto &buffer : shared_page_pool) {
			if (buffer.use_count() == 1) {
				shared_page = buffer;
				break;
			}
		}
		if (!shared_page) {
			shared_page = std::make_shared<DecodeBuffer>();
			shared_page->SetContextSlot(&active_context, small_buffers);
			if (shared_page_pool.size() < SHARED_PAGE_POOL_SIZE) {
				shared_page_pool.push_back(shared_page);
			}
		}
		body = ReadPageBody(read_context, page_header, *shared_page);
		if (body != shared_page->Data()) {
			// stored uncompressed: the page is in a buffer of the reader, which the next page reuses
			auto copy = shared_page->Resize(page_size);
			std::memcpy(copy, body, page_size);
			body = copy;
		}
		shared_page_begin = reinterpret_cast<const char *>(body);
		shared_page_end = shared_page_begin + page_size;
	} else {
		body = ReadPageBody(read_context, page_header, page_buffer);
	}
	ByteBuffer block(body, page_size);
	auto &v1 = page_header.data_page_header;
	auto &v2 = page_header.data_page_header_v2;
	auto num_values = is_v1 ? v1.num_values : v2.num_values;
	if (num_values < 0) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Invalid data page header (num_values < 0)",
		                                  FilePath());
	}
	page_rows_available = static_cast<idx_t>(num_values);
	auto page_encoding = is_v1 ? v1.encoding : v2.encoding;

	if (max_repeat > 0) {
		uint32_t rep_length = is_v1 ? block.Read<uint32_t>() : static_cast<uint32_t>(v2.repetition_levels_byte_length);
		block.Available(rep_length);
		repeats_decoder =
		    RleBpDecoder(block.GetCurrentLoc(), rep_length, DecodeUtils::ComputeBitWidthFromMaxValue(max_repeat));
		block.Inc(rep_length);
	} else if (!is_v1 && v2.repetition_levels_byte_length > 0) {
		block.Inc(static_cast<idx_t>(v2.repetition_levels_byte_length));
	}
	page_has_defines = max_define > 0;
	if (page_has_defines) {
		uint32_t def_length = is_v1 ? block.Read<uint32_t>() : static_cast<uint32_t>(v2.definition_levels_byte_length);
		block.Available(def_length);
		defines_decoder =
		    RleBpDecoder(block.GetCurrentLoc(), def_length, DecodeUtils::ComputeBitWidthFromMaxValue(max_define));
		block.Inc(def_length);
	} else if (!is_v1 && v2.definition_levels_byte_length > 0) {
		block.Inc(static_cast<idx_t>(v2.definition_levels_byte_length));
	}

	ByteBuffer values(block.GetCurrentLoc(), block.GetRemaining());
	plain_bit_pos = 0;
	plain_page = false;
	plain_ascii = PlainASCII::FIRST_READ;
	switch (page_encoding) {
	case Encoding::RLE_DICTIONARY:
	case Encoding::PLAIN_DICTIONARY: {
		if (!has_dictionary) {
			Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Parquet file is likely corrupted, missing "
			                                  "dictionary",
			                                  FilePath());
		}
		auto width = values.Read<uint8_t>();
		dictionary_indexes = RleBpDecoder(values.GetCurrentLoc(), values.GetRemaining(), width);
		encoding = PageEncoding::DICTIONARY;
		break;
	}
	case Encoding::RLE:
		if (schema.parquet_type != ParquetType::BOOLEAN) {
			throw cxx::InvalidInputException("RLE encoding is only supported for boolean data");
		}
		values.Inc(sizeof(uint32_t));
		boolean_values = RleBpDecoder(values.GetCurrentLoc(), values.GetRemaining(), 1);
		encoding = PageEncoding::RLE_BOOLEAN;
		break;
	case Encoding::DELTA_BINARY_PACKED:
		DecodeDeltaBinaryPacked(values);
		break;
	case Encoding::DELTA_LENGTH_BYTE_ARRAY:
		DecodeDeltaLengthByteArray(values);
		break;
	case Encoding::DELTA_BYTE_ARRAY:
		DecodeDeltaByteArray(values);
		break;
	case Encoding::BYTE_STREAM_SPLIT: {
		idx_t width;
		switch (schema.parquet_type) {
		case ParquetType::FLOAT:
		case ParquetType::INT32:
			width = 4;
			break;
		case ParquetType::DOUBLE:
		case ParquetType::INT64:
			width = 8;
			break;
		case ParquetType::FIXED_LEN_BYTE_ARRAY:
			width = schema.type_length;
			break;
		default:
			throw cxx::InvalidInputException("BYTE_STREAM_SPLIT encoding is only supported for FLOAT, DOUBLE, INT32, "
			                                 "INT64 or FIXED_LEN_BYTE_ARRAY data");
		}
		DecodeTransposed(values, width);
		break;
	}
	case Encoding::PLAIN:
		plain_values = values;
		encoding = PageEncoding::PLAIN;
		plain_page = true;
		break;
	default:
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": Unsupported page encoding", FilePath());
	}
}

bool PrimitiveColumnReader::PlainRemainderIsASCII() {
	if (!plain_page) {
		return false;
	}
	if (plain_ascii == PlainASCII::FIRST_READ) {
		// a small LIMIT reads a page once, and does not pay for the scan
		plain_ascii = PlainASCII::CHECK_REMAINDER;
	} else if (plain_ascii == PlainASCII::CHECK_REMAINDER) {
		// with the length prefixes ASCII as well, every string that is left is valid UTF-8
		plain_ascii = BytesAreASCII(plain_values.GetCurrentLoc(), plain_values.GetRemaining()) ? PlainASCII::ASCII
		                                                                                       : PlainASCII::NOT_ASCII;
	}
	return plain_ascii == PlainASCII::ASCII;
}

void PrimitiveColumnReader::DecodeTransposed(ByteBuffer &values, idx_t width) {
	if (width == 0) {
		throw cxx::InvalidInputException("BYTE_STREAM_SPLIT encoding requires a non-zero value width");
	}
	const auto size = values.GetRemaining();
	if (size % width != 0) {
		throw cxx::InvalidInputException("Data buffer size for the BYTE_STREAM_SPLIT encoding (" +
		                                 std::to_string(size) + ") should be a multiple of the type size (" +
		                                 std::to_string(width) + ")");
	}
	const auto count = size / width;
	auto output = decoded_buffer.Resize(size);
	auto src = values.GetCurrentLoc();
	for (idx_t stream = 0; stream < width; stream++) {
		auto stream_data = src + stream * count;
		for (idx_t i = 0; i < count; i++) {
			output[i * width + stream] = stream_data[i];
		}
	}
	plain_values = ByteBuffer(output, size);
	encoding = PageEncoding::PLAIN;
}

void PrimitiveColumnReader::DecodeDeltaBinaryPacked(ByteBuffer &values) {
	DbpDecoder decoder(values.GetCurrentLoc(), values.GetRemaining());
	// a page holds at most a value per row: values the header declares beyond that are never read
	const auto count = std::min<idx_t>(decoder.TotalValues(), page_rows_available);
	idx_t width;
	switch (schema.parquet_type) {
	case ParquetType::INT32:
		width = sizeof(int32_t);
		decoder.GetBatch<int32_t>(reinterpret_cast<int32_t *>(decoded_buffer.Resize(count * width)), count);
		break;
	case ParquetType::INT64:
		width = sizeof(int64_t);
		decoder.GetBatch<int64_t>(reinterpret_cast<int64_t *>(decoded_buffer.Resize(count * width)), count);
		break;
	default:
		throw cxx::InvalidInputException("DELTA_BINARY_PACKED should only be INT32 or INT64");
	}
	plain_values = ByteBuffer(decoded_buffer.Data(), count * width);
	encoding = PageEncoding::PLAIN;
}

//! Reads the DELTA_BINARY_PACKED lengths that DELTA_LENGTH_BYTE_ARRAY and DELTA_BYTE_ARRAY pages start with
static const uint32_t *ReadDbpLengths(ByteBuffer &values, DecodeBuffer &buffer, idx_t &count) {
	DbpDecoder decoder(values.GetCurrentLoc(), values.GetRemaining());
	count = decoder.TotalValues();
	// the count is read from the file, so the buffer size can overflow on a corrupt input
	if (count > std::numeric_limits<idx_t>::max() / sizeof(uint32_t)) {
		throw cxx::InvalidInputException("DELTA_BYTE_ARRAY value count is too large - corrupt file?");
	}
	auto result = reinterpret_cast<uint32_t *>(buffer.Resize(count * sizeof(uint32_t)));
	decoder.GetBatch<uint32_t>(result, count);
	decoder.Finalize();
	values.Inc(decoder.BytesConsumed());
	return result;
}

void PrimitiveColumnReader::DecodeDeltaLengthByteArray(ByteBuffer &values) {
	if (schema.parquet_type != ParquetType::BYTE_ARRAY) {
		throw cxx::InvalidInputException("Delta Length Byte Array encoding is only supported for string/blob data");
	}
	idx_t count;
	auto lengths = ReadDbpLengths(values, delta_lengths, count);
	idx_t total_length = 0;
	for (idx_t i = 0; i < count; i++) {
		total_length += lengths[i];
	}
	values.Available(total_length);
	decoded_strings.resize(count);
	for (idx_t i = 0; i < count; i++) {
		decoded_strings[i] = string_view(reinterpret_cast<const char *>(values.GetCurrentLoc()), lengths[i]);
		values.UnsafeInc(lengths[i]);
	}
	decoded_string_offset = 0;
	encoding = PageEncoding::DECODED_STRINGS;
}

void PrimitiveColumnReader::DecodeDeltaByteArray(ByteBuffer &values) {
	if (schema.parquet_type != ParquetType::BYTE_ARRAY && schema.parquet_type != ParquetType::FIXED_LEN_BYTE_ARRAY) {
		throw cxx::DataCorruptionException(
		    "DELTA_BYTE_ARRAY encoding is only supported for BYTE_ARRAY or FIXED_LEN_BYTE_ARRAY data");
	}
	idx_t count, suffix_count;
	auto prefixes = ReadDbpLengths(values, delta_lengths, count);
	auto suffixes = ReadDbpLengths(values, delta_suffixes, suffix_count);
	if (suffix_count != count) {
		throw cxx::InvalidInputException("DELTA_BYTE_ARRAY - prefix and suffix counts are different - corrupt file?");
	}
	const bool is_fixed_len = schema.parquet_type == ParquetType::FIXED_LEN_BYTE_ARRAY;
	const auto fixed_len = is_fixed_len ? static_cast<idx_t>(schema.type_length) : 0;
	idx_t total = 0;
	for (idx_t i = 0; i < count; i++) {
		// the lengths are read from the file - add them as idx_t so the sum cannot wrap around
		const auto len = static_cast<idx_t>(prefixes[i]) + static_cast<idx_t>(suffixes[i]);
		if (len >= std::numeric_limits<uint32_t>::max()) {
			throw cxx::InvalidInputException("DELTA_BYTE_ARRAY - value length is out of range - corrupt file?");
		}
		if (is_fixed_len && len != fixed_len) {
			throw cxx::InvalidInputException(
			    "DELTA_BYTE_ARRAY on FIXED_LEN_BYTE_ARRAY: decoded length does not match type length");
		}
		if (total + len < total) {
			throw cxx::InvalidInputException("DELTA_BYTE_ARRAY - total length is too large - corrupt file?");
		}
		total += len;
	}
	auto output = reinterpret_cast<char *>(decoded_buffer.Resize(total));
	decoded_strings.resize(count);
	idx_t offset = 0;
	string_view previous;
	for (idx_t i = 0; i < count; i++) {
		const idx_t prefix = prefixes[i];
		const idx_t suffix = suffixes[i];
		if (prefix > previous.size()) {
			throw cxx::InvalidInputException("DELTA_BYTE_ARRAY - prefix is out of range - corrupt file?");
		}
		auto target = output + offset;
		values.Available(suffix);
		std::memmove(target, previous.data(), prefix);
		std::memcpy(target + prefix, values.GetCurrentLoc(), suffix);
		values.UnsafeInc(suffix);
		decoded_strings[i] = string_view(target, prefix + suffix);
		previous = decoded_strings[i];
		offset += prefix + suffix;
	}
	decoded_string_offset = 0;
	encoding = PageEncoding::DECODED_STRINGS;
}

void PrimitiveColumnReader::ReadDictionaryIndexes(uint32_t *indexes, idx_t count, idx_t dictionary_size) {
	dictionary_indexes.GetBatch<uint32_t>(indexes, static_cast<uint32_t>(count));
	uint32_t max_index = 0;
	for (idx_t i = 0; i < count; i++) {
		max_index = std::max(max_index, indexes[i]);
	}
	if (count > 0 && max_index >= dictionary_size) {
		throw cxx::InvalidInputException("Parquet file is likely corrupted, dictionary offset out of range");
	}
}

idx_t PrimitiveColumnReader::Read(ColumnReadContext &read_context, idx_t count, uint8_t *define_out,
                                  uint8_t *repeat_out, cxx::Vector &result) {
	active_context = &read_context.context;
	if (count > rows_left_in_chunk) {
		Throw<cxx::InvalidInputException>("Failed to read file \"%s\": the column chunk has fewer values than the row "
		                                  "group has rows",
		                                  FilePath());
	}
	result.SetSize(count);
	idx_t read = 0;
	std::optional<cxx::ValidityMask> validity;
	while (read < count) {
		if (page_rows_available == 0) {
			ReadNextPage(read_context);
		}
		const auto read_now = std::min(count - read, page_rows_available);
		if (max_repeat > 0) {
			repeats_decoder.GetBatch<uint8_t>(repeat_out + read, static_cast<uint32_t>(read_now));
		} else if (repeat_out) {
			std::memset(repeat_out + read, 0, read_now);
		}
		const uint8_t *defines = nullptr;
		idx_t valid_count = read_now;
		if (page_has_defines &&
		    (max_repeat > 0 || !defines_decoder.HasRepeatedBatch(static_cast<uint32_t>(read_now), max_define))) {
			uint8_t *target = define_out ? define_out + read : nullptr;
			if (!target) {
				defines_buffer.resize(read_now);
				target = defines_buffer.data();
			}
			defines_decoder.GetBatch<uint8_t>(target, static_cast<uint32_t>(read_now));
			valid_count = 0;
			for (idx_t i = 0; i < read_now; i++) {
				valid_count += target[i] == max_define;
			}
			if (valid_count < read_now) {
				defines = target;
				if (!validity) {
					validity = result.GetValidityMutable();
					validity->SetAllValid(count);
				}
				for (idx_t i = 0; i < read_now; i++) {
					if (target[i] != max_define) {
						validity->SetInvalid(read + i);
					}
				}
			}
		} else {
			if (page_has_defines) {
				defines_decoder.SkipRepeatedBatch(static_cast<uint32_t>(read_now));
			}
			if (define_out) {
				std::memset(define_out + read, max_define, read_now);
			}
		}
		ReadValues(read_now, defines, valid_count, result, read);
		page_rows_available -= read_now;
		read += read_now;
	}
	rows_left_in_chunk -= count;
	return count;
}

//===--------------------------------------------------------------------===//
// Typed readers
//===--------------------------------------------------------------------===//
//! Decodes PLAIN values of the physical type P
template <class P>
struct PlainDecoder {
	static void Decode(ByteBuffer &buffer, uint8_t &, const ParquetColumnSchema &, P *out, idx_t count) {
		buffer.Available(count * sizeof(P));
		std::memcpy(out, buffer.GetCurrentLoc(), count * sizeof(P));
		buffer.UnsafeInc(count * sizeof(P));
	}
};

//! Booleans are bit-packed
template <>
struct PlainDecoder<uint8_t> {
	static void Decode(ByteBuffer &buffer, uint8_t &bit_pos, const ParquetColumnSchema &, uint8_t *out, idx_t count) {
		DecodeUtils::BitUnpack<uint8_t>(buffer, bit_pos, out, count, 1);
	}
};

template <>
struct PlainDecoder<string_view> {
	static void Decode(ByteBuffer &buffer, uint8_t &, const ParquetColumnSchema &schema, string_view *out,
	                   idx_t count) {
		if (schema.parquet_type == ParquetType::FIXED_LEN_BYTE_ARRAY) {
			const idx_t length = schema.type_length;
			buffer.Available(count * length);
			for (idx_t i = 0; i < count; i++) {
				out[i] = string_view(reinterpret_cast<const char *>(buffer.GetCurrentLoc()), length);
				buffer.UnsafeInc(length);
			}
			return;
		}
		for (idx_t i = 0; i < count; i++) {
			auto length = buffer.Read<uint32_t>();
			buffer.Available(length);
			out[i] = string_view(reinterpret_cast<const char *>(buffer.GetCurrentLoc()), length);
			buffer.UnsafeInc(length);
		}
	}
};

//! Places the values of the rows that are valid
template <class T, class S>
static void ScatterValues(const S *values, const uint8_t *defines, uint8_t max_define, idx_t count, T *out) {
	if (!defines) {
		std::copy(values, values + count, out);
		return;
	}
	idx_t value_idx = 0;
	for (idx_t i = 0; i < count; i++) {
		if (defines[i] == max_define) {
			out[i] = static_cast<T>(values[value_idx++]);
		}
	}
}

//! The page a vector's strings may point into instead of being copied, which the vector then keeps alive
struct SharedPage {
	const std::shared_ptr<DecodeBuffer> &buffer;
	const char *begin;
	const char *end;

	bool Holds(const string_view &value) const {
		return value.data() >= begin && value.data() + value.size() <= end;
	}
};

//! Writes strings to rows of a VARCHAR or BLOB vector. The ones that are not inlined point into the page when they
//! are in it, and are copied into the vector's heap otherwise
static void WriteStrings(cxx::Vector &result, idx_t offset, const string_view *values, const uint8_t *defines,
                         uint8_t max_define, idx_t count, const SharedPage *page = nullptr) {
	auto out = result.GetDataMutable<cxx::blob_t>() + offset;
	idx_t heap_size = 0;
	idx_t valid_count = 0;
	bool references_page = false;
	for (idx_t i = 0; i < count; i++) {
		if (defines && defines[i] != max_define) {
			continue;
		}
		auto &value = values[valid_count++];
		if (value.size() > cxx::blob_t::INLINE_LENGTH) {
			if (page && page->Holds(value)) {
				references_page = true;
			} else {
				heap_size += value.size();
			}
		}
	}
	if (references_page) {
		result.KeepAlive(page->buffer);
	}
	char *heap = nullptr;
	if (heap_size > 0) {
		auto arena = result.GetHeap();
		heap = reinterpret_cast<char *>(arena.Allocate(heap_size));
	}
	idx_t value_idx = 0;
	for (idx_t i = 0; i < count; i++) {
		if (defines && defines[i] != max_define) {
			out[i] = cxx::blob_t();
			continue;
		}
		auto &value = values[value_idx++];
		if (value.size() > cxx::blob_t::INLINE_LENGTH && page && page->Holds(value)) {
			out[i] = cxx::blob_t(value.data(), static_cast<uint32_t>(value.size()));
		} else if (value.size() > cxx::blob_t::INLINE_LENGTH) {
			std::memcpy(heap, value.data(), value.size());
			out[i] = cxx::blob_t(heap, static_cast<uint32_t>(value.size()));
			heap += value.size();
		} else {
			out[i] = cxx::blob_t(value.data(), static_cast<uint32_t>(value.size()));
		}
	}
}

template <class P, class CONV>
class TypedColumnReader : public PrimitiveColumnReader {
public:
	using OUT = typename CONV::OUT;
	//! vector<bool> has no data(), so booleans are kept as bytes
	using STORE_T = typename std::conditional<std::is_same<OUT, bool>::value, uint8_t, OUT>::type;

	TypedColumnReader(ParquetFile &file, const ParquetColumnSchema &schema, const ParquetOptions &options)
	    : PrimitiveColumnReader(file, schema, options) {
		is_json = schema.GetType().GetTypeId() == LogicalTypeId::VARCHAR && schema.GetType().GetName() == "JSON";
	}

protected:
	bool SharesPages() const override {
		return std::is_same<OUT, string_view>::value;
	}

	ConvertState MakeState(std::deque<string> &storage) {
		return ConvertState {schema, options, FilePath(), is_json, &storage};
	}

	void LoadDictionary(ByteBuffer &buffer, idx_t count) override {
		dictionary_storage.clear();
		output_dictionary.reset();
		if constexpr (DIRECT && std::is_same<CONV, Identity<P>>::value) {
			// the values are stored as they are output: decoded straight into the dictionary
			dictionary.resize(count);
			PlainDecoder<P>::Decode(buffer, plain_bit_pos, schema, dictionary.data(), count);
			return;
		}
		vector<P> values(count);
		const auto buffer_start = buffer.GetCurrentLoc();
		const auto buffer_size = buffer.GetRemaining();
		PlainDecoder<P>::Decode(buffer, plain_bit_pos, schema, values.data(), count);
		dictionary.resize(count);
		if constexpr (PLAIN_STRINGS) {
			// as in the C++ reader, a dictionary page that is ASCII holds strings that need no UTF-8 check
			if (!is_json && BytesAreASCII(buffer_start, buffer_size)) {
				std::copy(values.begin(), values.end(), dictionary.begin());
				output_dictionary.reset();
				return;
			}
		}
		auto state = MakeState(dictionary_storage);
		for (idx_t i = 0; i < count; i++) {
			dictionary[i] = CONV::Convert(values[i], state);
		}
		output_dictionary.reset();
	}

public:
	idx_t Read(ColumnReadContext &read_context, idx_t num_values, uint8_t *define_out, uint8_t *repeat_out,
	           cxx::Vector &result) override {
		if constexpr (DICTIONARY_OUTPUT) {
			if (!define_out && !repeat_out && !is_json) {
				// the rows of dictionary-encoded pages become indexes into the dictionary, which the vector refers to
				collected_indexes.resize(num_values);
				collecting = true;
				auto read = PrimitiveColumnReader::Read(read_context, num_values, nullptr, nullptr, result);
				if (collecting) {
					collecting = false;
					result.SetDictionary(GetOutputDictionary(read_context, result), collected_indexes.data(), read);
				}
				return read;
			}
		}
		return PrimitiveColumnReader::Read(read_context, num_values, define_out, repeat_out, result);
	}

protected:
	void ReadValues(idx_t count, const uint8_t *defines, idx_t valid_count, cxx::Vector &result,
	                idx_t result_offset) override {
		row_storage.clear();
		if constexpr (DICTIONARY_OUTPUT) {
			if (collecting) {
				if (encoding == PageEncoding::DICTIONARY) {
					CollectIndexes(count, defines, valid_count, result_offset);
					return;
				}
				// a page that is not dictionary-encoded: the rows so far are written as strings, and so are the rest
				collecting = false;
				WriteCollected(result, result_offset);
			}
		}
		if constexpr (PLAIN_STRINGS) {
			if (encoding == PageEncoding::PLAIN && plain_page && shared_page && !is_json &&
			    schema.parquet_type != ParquetType::FIXED_LEN_BYTE_ARRAY) {
				ReadPlainStrings(count, defines, result, result_offset);
				return;
			}
		}
		if constexpr (DIRECT) {
			if (!defines && encoding != PageEncoding::DECODED_STRINGS && encoding != PageEncoding::RLE_BOOLEAN) {
				// every row is valid: decode straight into the result
				ReadDirect(valid_count, result.GetDataMutable<OUT>() + result_offset);
				return;
			}
		}
		converted.resize(valid_count);
		switch (encoding) {
		case PageEncoding::DICTIONARY:
			indexes.resize(valid_count);
			ReadDictionaryIndexes(indexes.data(), valid_count, dictionary.size());
			for (idx_t i = 0; i < valid_count; i++) {
				converted[i] = dictionary[indexes[i]];
			}
			break;
		case PageEncoding::DECODED_STRINGS:
			if constexpr (std::is_same<P, string_view>::value) {
				if (decoded_string_offset + valid_count > decoded_strings.size()) {
					ThrowOutOfBuffer();
				}
				auto state = MakeState(row_storage);
				for (idx_t i = 0; i < valid_count; i++) {
					converted[i] = CONV::Convert(decoded_strings[decoded_string_offset + i], state);
				}
				decoded_string_offset += valid_count;
				break;
			} else {
				throw cxx::InternalException("Decoded strings for a column that holds no strings");
			}
		case PageEncoding::RLE_BOOLEAN:
			if constexpr (std::is_same<P, uint8_t>::value) {
				physical.resize(valid_count);
				boolean_values.GetBatch<uint8_t>(physical.data(), static_cast<uint32_t>(valid_count));
				ConvertPhysical(valid_count);
				break;
			} else {
				throw cxx::InternalException("RLE booleans for a column that holds no booleans");
			}
		case PageEncoding::PLAIN:
			physical.resize(valid_count);
			PlainDecoder<P>::Decode(plain_values, plain_bit_pos, schema, physical.data(), valid_count);
			ConvertPhysical(valid_count);
			break;
		}
		if constexpr (std::is_same<OUT, string_view>::value) {
			if (shared_page) {
				SharedPage page {shared_page, shared_page_begin, shared_page_end};
				WriteStrings(result, result_offset, converted.data(), defines, max_define, count, &page);
			} else {
				WriteStrings(result, result_offset, converted.data(), defines, max_define, count);
			}
		} else if constexpr (std::is_same<OUT, Int96Struct>::value) {
			WriteInt96Structs(result, result_offset, converted.data(), defines, count);
		} else {
			auto out = result.GetDataMutable<OUT>() + result_offset;
			ScatterValues<OUT>(converted.data(), defines, max_define, count, out);
		}
	}

private:
	//! The values are written to the result as they are converted, without a NULL to place
	static constexpr bool DIRECT = std::is_same<STORE_T, OUT>::value && !std::is_same<OUT, string_view>::value &&
	                               !std::is_same<OUT, Int96Struct>::value;

	void ReadDirect(idx_t count, OUT *out) {
		if (encoding == PageEncoding::DICTIONARY) {
			indexes.resize(count);
			ReadDictionaryIndexes(indexes.data(), count, dictionary.size());
			auto dict = dictionary.data();
			for (idx_t i = 0; i < count; i++) {
				out[i] = dict[indexes[i]];
			}
			return;
		}
		D_ASSERT(encoding == PageEncoding::PLAIN);
		if constexpr (std::is_same<CONV, Identity<P>>::value) {
			PlainDecoder<P>::Decode(plain_values, plain_bit_pos, schema, out, count);
		} else {
			physical.resize(count);
			PlainDecoder<P>::Decode(plain_values, plain_bit_pos, schema, physical.data(), count);
			auto state = MakeState(row_storage);
			for (idx_t i = 0; i < count; i++) {
				out[i] = CONV::Convert(physical[i], state);
			}
		}
	}

	//! VARCHAR values of a PLAIN page that is shared: decoded into the result in one pass, pointing into the page
	static constexpr bool PLAIN_STRINGS = std::is_same<CONV, VarcharConvert>::value;

	void ReadPlainStrings(idx_t count, const uint8_t *defines, cxx::Vector &result, idx_t offset) {
		D_ASSERT(plain_values.GetCurrentLoc() >= reinterpret_cast<const_data_ptr_t>(shared_page_begin) &&
		         plain_values.GetCurrentLoc() <= reinterpret_cast<const_data_ptr_t>(shared_page_end));
		const bool validate = !PlainRemainderIsASCII();
		auto out = result.GetDataMutable<cxx::blob_t>() + offset;
		auto state = MakeState(row_storage);
		bool references_page = false;
		for (idx_t i = 0; i < count; i++) {
			if (defines && defines[i] != max_define) {
				out[i] = cxx::blob_t();
				continue;
			}
			const auto length = plain_values.Read<uint32_t>();
			plain_values.Available(length);
			string_view value(reinterpret_cast<const char *>(plain_values.GetCurrentLoc()), length);
			plain_values.UnsafeInc(length);
			if (validate) {
				auto valid = VarcharConvert::Convert(value, state);
				if (valid.data() != value.data()) {
					// repaired into row_storage: copied, as the repair does not outlive the read
					out[i] = CopyToHeap(result, valid);
					continue;
				}
			}
			references_page = references_page || length > cxx::blob_t::INLINE_LENGTH;
			out[i] = cxx::blob_t(value.data(), static_cast<uint32_t>(length));
		}
		if (references_page) {
			result.KeepAlive(shared_page);
		}
	}

	static cxx::blob_t CopyToHeap(cxx::Vector &result, const string_view &value) {
		if (value.size() <= cxx::blob_t::INLINE_LENGTH) {
			return cxx::blob_t(value.data(), static_cast<uint32_t>(value.size()));
		}
		auto arena = result.GetHeap();
		auto heap = reinterpret_cast<char *>(arena.Allocate(value.size()));
		std::memcpy(heap, value.data(), value.size());
		return cxx::blob_t(heap, static_cast<uint32_t>(value.size()));
	}

	void WriteInt96Structs(cxx::Vector &result, idx_t offset, const Int96Struct *values, const uint8_t *defines,
	                       idx_t count) {
		auto date_vector = result.GetChild(0);
		auto time_vector = result.GetChild(1);
		auto dates = date_vector.GetDataMutable<int32_t>() + offset;
		auto times = time_vector.GetDataMutable<int64_t>() + offset;
		idx_t value_idx = 0;
		for (idx_t i = 0; i < count; i++) {
			if (defines && defines[i] != max_define) {
				result.SetNull(offset + i);
				continue;
			}
			dates[i] = values[value_idx].date;
			times[i] = values[value_idx].time;
			value_idx++;
		}
	}

	void ConvertPhysical(idx_t count) {
		auto state = MakeState(row_storage);
		for (idx_t i = 0; i < count; i++) {
			converted[i] = CONV::Convert(physical[i], state);
		}
	}

	//! VARCHAR and fixed-width rows of dictionary-encoded pages are produced as a dictionary vector
	static constexpr bool DICTIONARY_OUTPUT = std::is_same<CONV, VarcharConvert>::value || DIRECT;

	//! The dictionary index of each of the count rows at the offset; a NULL row gets the NULL entry after the values
	void CollectIndexes(idx_t count, const uint8_t *defines, idx_t valid_count, idx_t offset) {
		auto out = collected_indexes.data() + offset;
		if (!defines) {
			ReadDictionaryIndexes(out, count, dictionary.size());
			return;
		}
		indexes.resize(valid_count);
		ReadDictionaryIndexes(indexes.data(), valid_count, dictionary.size());
		const auto null_index = static_cast<uint32_t>(dictionary.size());
		idx_t value_idx = 0;
		for (idx_t i = 0; i < count; i++) {
			out[i] = defines[i] == max_define ? indexes[value_idx++] : null_index;
		}
	}

	//! Writes the values of the first count rows, collected as dictionary indexes, into the result
	void WriteCollected(cxx::Vector &result, idx_t count) {
		if (count == 0) {
			return;
		}
		const auto null_index = static_cast<uint32_t>(dictionary.size());
		if constexpr (DIRECT) {
			// the rows that are NULL are already marked in the result's validity
			auto out = result.GetDataMutable<OUT>();
			auto dict = dictionary.data();
			for (idx_t i = 0; i < count; i++) {
				const auto index = collected_indexes[i];
				if (index != null_index) {
					out[i] = dict[index];
				}
			}
		} else {
			converted.resize(count);
			collected_defines.resize(count);
			idx_t valid_count = 0;
			for (idx_t i = 0; i < count; i++) {
				const bool valid = collected_indexes[i] != null_index;
				collected_defines[i] = valid ? max_define : 0;
				if (valid) {
					converted[valid_count++] = dictionary[collected_indexes[i]];
				}
			}
			WriteStrings(result, 0, converted.data(), valid_count == count ? nullptr : collected_defines.data(),
			             max_define, count);
		}
	}

	//! The dictionary of the column chunk as the engine's, with a NULL entry after the values
	cxx::VectorDictionary &GetOutputDictionary(ColumnReadContext &read_context, cxx::Vector &result) {
		if (!output_dictionary) {
			auto &factory = read_context.context.GetFactory();
			output_dictionary.emplace(
			    cxx::VectorDictionary::Create(factory, result.GetLogicalType(), dictionary.size() + 1));
			auto values = output_dictionary->GetVector();
			if constexpr (DIRECT) {
				std::copy(dictionary.begin(), dictionary.end(), values.GetDataMutable<OUT>());
			} else {
				WriteStrings(values, 0, dictionary.data(), nullptr, max_define, dictionary.size());
			}
			values.SetNull(dictionary.size());
		}
		return *output_dictionary;
	}

	bool is_json = false;
	//! Whether the rows of the current read are collected as dictionary indexes so far
	bool collecting = false;
	vector<uint32_t> collected_indexes;
	vector<uint8_t> collected_defines;
	//! The dictionary of the current column chunk as the engine's, made when a read first refers to it
	std::optional<cxx::VectorDictionary> output_dictionary;
	using STORE = STORE_T;
	vector<STORE> dictionary;
	std::deque<string> dictionary_storage;
	vector<P> physical;
	vector<STORE> converted;
	vector<uint32_t> indexes;
	std::deque<string> row_storage;
};

//! A column of only NULLs: its values are not read
class NullColumnReader : public PrimitiveColumnReader {
public:
	using PrimitiveColumnReader::PrimitiveColumnReader;

protected:
	void LoadDictionary(ByteBuffer &, idx_t) override {
	}
	void ReadValues(idx_t count, const uint8_t *, idx_t, cxx::Vector &result, idx_t result_offset) override {
		auto validity = result.GetValidityMutable();
		for (idx_t i = 0; i < count; i++) {
			validity.SetInvalid(result_offset + i);
		}
	}
};

//===--------------------------------------------------------------------===//
// Nested readers
//===--------------------------------------------------------------------===//
//! Whether the values of a column are read in another type and converted: a VARIANT is read as its Parquet Variant
//! struct and a GEOMETRY as its WKB, in the column or nested in it
static bool IsConverted(const ParquetColumnSchema &schema) {
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN) {
		return true;
	}
	for (auto &child : schema.children) {
		if (IsConverted(child)) {
			return true;
		}
	}
	return false;
}

//! The type the values of a column are read in, before a conversion of the column (see IsConverted). Below a VARIANT
//! the types are rebuilt from the leaves, whose binary columns are read as BLOB
static LogicalType ReadType(Factory &factory, const ParquetColumnSchema &schema, bool in_variant = false) {
	if (schema.children.empty() || (!in_variant && !IsConverted(schema))) {
		return schema.GetType().Copy();
	}
	switch (schema.schema_type) {
	case ParquetColumnSchemaType::GEOMETRY:
		return ReadType(factory, schema.children[0], in_variant);
	case ParquetColumnSchemaType::VARIANT:
		in_variant = true;
		break;
	default:
		switch (schema.TypeId()) {
		case LogicalTypeId::LIST:
			return Types::List(factory, ReadType(factory, schema.children[0], in_variant));
		case LogicalTypeId::MAP: {
			auto &entry = schema.children[0];
			return Types::Map(factory, ReadType(factory, entry.children[0], in_variant),
			                  ReadType(factory, entry.children[1], in_variant));
		}
		default:
			break;
		}
	}
	vector<LogicalType> child_types;
	for (auto &child : schema.children) {
		child_types.push_back(ReadType(factory, child, in_variant));
	}
	vector<std::pair<string, const LogicalType *>> children;
	for (idx_t i = 0; i < schema.children.size(); i++) {
		children.emplace_back(schema.children[i].name, &child_types[i]);
	}
	return Types::Struct(factory, children);
}

//! The bytes a value of a leaf column takes in a vector, or 0 for a string and for a column of only NULLs
static idx_t FixedValueWidth(const ParquetColumnSchema &schema, bool &is_string) {
	is_string = false;
	switch (schema.TypeId()) {
	case LogicalTypeId::SQLNULL:
		return 0;
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
		return 1;
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
		return 2;
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::DATE:
	case LogicalTypeId::FLOAT:
		return 4;
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return 8;
	case LogicalTypeId::UUID:
	case LogicalTypeId::INTERVAL:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
		return 16;
	case LogicalTypeId::DECIMAL: {
		auto size = DecimalStorageSize(schema.GetType().GetDecimalWidth());
		is_string = size == 0;
		return size;
	}
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
		is_string = true;
		return 0;
	default:
		Throw<cxx::InternalException>("Copying a nested value of type %s is not supported", schema.GetType().ToText());
	}
}

static bool HasInvalidRows(const cxx::VectorView &view, idx_t start, idx_t count) {
	if (!view.validity) {
		return false;
	}
	for (idx_t i = start; i < start + count; i++) {
		if (!view.IsValid(i)) {
			return true;
		}
	}
	return false;
}

//! Copies the validity of rows [start, start + count) of a vector to the rows from offset of another
static void AppendValidity(const cxx::VectorView &source, idx_t start, idx_t count, cxx::Vector &target, idx_t offset) {
	if (!HasInvalidRows(source, start, count)) {
		return;
	}
	auto validity = target.GetValidityMutable();
	for (idx_t i = 0; i < count; i++) {
		if (source.IsValid(start + i)) {
			validity.SetValid(offset + i);
		} else {
			validity.SetInvalid(offset + i);
		}
	}
}

static void AppendFixed(const cxx::VectorView &source, idx_t start, idx_t count, idx_t width, cxx::Vector &target,
                        idx_t offset) {
	if (width == 0 || count == 0) {
		return;
	}
	auto src = static_cast<const uint8_t *>(source.data);
	auto dst = static_cast<uint8_t *>(target.GetDataMutable()) + offset * width;
	if (!source.sel) {
		std::memcpy(dst, src + start * width, count * width);
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		std::memcpy(dst + i * width, src + source.SelAt(start + i) * width, width);
	}
}

static void AppendStrings(const cxx::VectorView &source, idx_t start, idx_t count, cxx::Vector &target, idx_t offset) {
	auto src = source.Data<blob_t>();
	auto dst = target.GetDataMutable<blob_t>() + offset;
	idx_t heap_size = 0;
	for (idx_t i = 0; i < count; i++) {
		auto row = source.SelAt(start + i);
		if (source.RowIsValid(row) && !src[row].is_inlined()) {
			heap_size += src[row].size();
		}
	}
	char *heap = nullptr;
	if (heap_size > 0) {
		auto arena = target.GetHeap();
		heap = reinterpret_cast<char *>(arena.Allocate(heap_size));
	}
	for (idx_t i = 0; i < count; i++) {
		auto row = source.SelAt(start + i);
		if (!source.RowIsValid(row)) {
			dst[i] = blob_t();
			continue;
		}
		auto &value = src[row];
		if (value.is_inlined()) {
			dst[i] = value;
			continue;
		}
		std::memcpy(heap, value.data(), value.size());
		dst[i] = blob_t(heap, value.size());
		heap += value.size();
	}
}

//! Copies rows [start, start + count) of a vector read for the column to the rows from offset of another, which it
//! sizes to end there
static void AppendRange(const ParquetColumnSchema &schema, const cxx::Vector &source, idx_t start, idx_t count,
                        cxx::Vector &target, idx_t offset) {
	target.SetSize(offset + count);
	if (count == 0) {
		return;
	}
	if (schema.schema_type == ParquetColumnSchemaType::GEOMETRY) {
		AppendRange(schema.children[0], source, start, count, target, offset);
		return;
	}
	auto view = source.GetView();
	AppendValidity(view, start, count, target, offset);
	const auto type_id = schema.TypeId();
	if (type_id == LogicalTypeId::STRUCT || schema.schema_type == ParquetColumnSchemaType::VARIANT) {
		if (schema.children.empty()) {
			// an INT96 value read as a struct of a date and a time
			const idx_t widths[] = {sizeof(int32_t), sizeof(int64_t)};
			for (idx_t i = 0; i < 2; i++) {
				auto source_child = source.GetChild(i);
				auto target_child = target.GetChild(i);
				auto child_view = source_child.GetView();
				AppendValidity(child_view, start, count, target_child, offset);
				AppendFixed(child_view, start, count, widths[i], target_child, offset);
			}
			return;
		}
		for (idx_t i = 0; i < schema.children.size(); i++) {
			auto source_child = source.GetChild(i);
			auto target_child = target.GetChild(i);
			AppendRange(schema.children[i], source_child, start, count, target_child, offset);
		}
		return;
	}
	if (type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::MAP) {
		// the elements of the rows lie between the lowest and the highest element any row starts or ends at
		auto entries = view.Data<cxx::list_entry_t>();
		idx_t lowest = std::numeric_limits<idx_t>::max();
		idx_t highest = 0;
		for (idx_t i = 0; i < count; i++) {
			auto row = view.SelAt(start + i);
			if (!view.RowIsValid(row)) {
				continue;
			}
			lowest = std::min<idx_t>(lowest, entries[row].offset);
			highest = std::max<idx_t>(highest, entries[row].offset + entries[row].length);
		}
		auto target_child = target.GetChild(0);
		// the elements are appended after the ones of the rows before, which this function sized the child to
		const auto child_offset = offset == 0 ? 0 : target_child.GetSize();
		auto target_entries = target.GetDataMutable<cxx::list_entry_t>() + offset;
		for (idx_t i = 0; i < count; i++) {
			auto row = view.SelAt(start + i);
			if (!view.RowIsValid(row)) {
				target_entries[i] = cxx::list_entry_t();
				continue;
			}
			target_entries[i].offset = entries[row].offset - lowest + child_offset;
			target_entries[i].length = entries[row].length;
		}
		if (lowest < highest) {
			auto source_child = source.GetChild(0);
			AppendRange(schema.children[0], source_child, lowest, highest - lowest, target_child, child_offset);
		} else {
			target_child.SetSize(child_offset);
		}
		return;
	}
	bool is_string;
	auto width = FixedValueWidth(schema, is_string);
	if (is_string) {
		AppendStrings(view, start, count, target, offset);
	} else {
		AppendFixed(view, start, count, width, target, offset);
	}
}

//! Whether the reader of a column reads as many entries as its parent has: not so for a list
static bool HasExactRowCount(const ParquetColumnSchema &schema) {
	switch (schema.TypeId()) {
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP:
		return false;
	case LogicalTypeId::STRUCT:
		if (schema.children.empty()) {
			return true;
		}
		for (auto &child : schema.children) {
			if (HasExactRowCount(child)) {
				return true;
			}
		}
		return false;
	default:
		return true;
	}
}

//! Reads a LIST or MAP column: the entries of its child, collapsed into lists by their repetition levels
class ListColumnReader : public ColumnReader {
public:
	ListColumnReader(Context &context, ParquetFile &file, const ParquetColumnSchema &schema,
	                 const ParquetOptions &options, unique_ptr<ColumnReader> child_reader_p)
	    : ColumnReader(file, schema, options), child_reader(std::move(child_reader_p)),
	      child_chunk(context.GetFactory(), MakeTypes(context.GetFactory(), schema)),
	      child_defines(STANDARD_VECTOR_SIZE), child_repeats(STANDARD_VECTOR_SIZE) {
	}

	void BeginRowGroup(const RowGroup &row_group) override {
		child_reader->BeginRowGroup(row_group);
		overflow_count = 0;
	}

	idx_t GroupRowsAvailable() const override {
		return child_reader->GroupRowsAvailable() + overflow_count;
	}

	idx_t TakeBytesRead() override {
		return child_reader->TakeBytesRead();
	}

	idx_t Read(ColumnReadContext &read_context, idx_t num_values, uint8_t *define_out, uint8_t *repeat_out,
	           cxx::Vector &result) override {
		result.SetSize(num_values);
		auto entries = result.GetDataMutable<cxx::list_entry_t>();
		auto result_child = result.GetChild(0);
		result_child.SetSize(0);
		std::optional<cxx::ValidityMask> validity;
		idx_t child_size = 0;
		idx_t result_offset = 0;
		bool finished = false;
		while (!finished) {
			idx_t start;
			idx_t available;
			if (overflow_count == 0) {
				// the number of entries the lists hold is not known in advance: read up to a vector of them, and keep
				// the ones beyond the lists of this read for the next one
				child_chunk.Clear();
				auto child_vector = child_chunk.GetVector(0);
				auto to_read = std::min<idx_t>(STANDARD_VECTOR_SIZE, child_reader->GroupRowsAvailable());
				start = 0;
				available =
				    child_reader->Read(read_context, to_read, child_defines.data(), child_repeats.data(), child_vector);
			} else {
				start = overflow_start;
				available = overflow_count;
				overflow_count = 0;
			}
			if (available == 0) {
				break;
			}
			// only the entries repeated on this level are collapsed into lists, the others start a list, an empty one
			// or a NULL
			const auto end = start + available;
			idx_t child_idx;
			for (child_idx = start; child_idx < end; child_idx++) {
				if (child_repeats[child_idx] == max_repeat) {
					if (result_offset == 0) {
						Throw<cxx::DataCorruptionException>(
						    "Corrupt Parquet file: a value in list column \"%s\" repeats a list before any list "
						    "started",
						    schema.name);
					}
					entries[result_offset - 1].length++;
					continue;
				}
				if (result_offset >= num_values) {
					finished = true;
					break;
				}
				const auto define = child_defines[child_idx];
				if (define >= max_define) {
					entries[result_offset] = cxx::list_entry_t {child_size + child_idx - start, 1};
				} else if (define == max_define - 1) {
					entries[result_offset] = cxx::list_entry_t {child_size + child_idx - start, 0};
				} else {
					if (!validity) {
						validity = result.GetValidityMutable();
						validity->SetAllValid(num_values);
					}
					validity->SetInvalid(result_offset);
					entries[result_offset] = cxx::list_entry_t();
				}
				if (repeat_out) {
					repeat_out[result_offset] = child_repeats[child_idx];
				}
				if (define_out) {
					define_out[result_offset] = define;
				}
				result_offset++;
			}
			auto child_vector = child_chunk.GetVector(0);
			AppendRange(schema.children[0], child_vector, start, child_idx - start, result_child, child_size);
			child_size += child_idx - start;
			if (child_idx < end && result_offset == num_values) {
				overflow_start = child_idx;
				overflow_count = end - child_idx;
			}
		}
		result.SetSize(result_offset);
		return result_offset;
	}

private:
	static vector<LogicalType> MakeTypes(Factory &factory, const ParquetColumnSchema &schema) {
		vector<LogicalType> types;
		types.push_back(ReadType(factory, schema.children[0]));
		return types;
	}

	unique_ptr<ColumnReader> child_reader;
	//! The entries read from the child, of which the ones from overflow_start on belong to the next read
	cxx::DataChunk child_chunk;
	vector<uint8_t> child_defines;
	vector<uint8_t> child_repeats;
	idx_t overflow_start = 0;
	idx_t overflow_count = 0;
};

//! Reads a STRUCT column: the columns of its fields, side by side
class StructColumnReader : public ColumnReader {
public:
	StructColumnReader(ParquetFile &file, const ParquetColumnSchema &schema, const ParquetOptions &options,
	                   vector<unique_ptr<ColumnReader>> child_readers_p)
	    : ColumnReader(file, schema, options), child_readers(std::move(child_readers_p)) {
	}

	void BeginRowGroup(const RowGroup &row_group) override {
		for (auto &child : child_readers) {
			child->BeginRowGroup(row_group);
		}
		pending_skip.assign(child_readers.size(), 0);
		page_index = false;
	}

	idx_t GroupRowsAvailable() const override {
		for (idx_t i = 0; i < child_readers.size(); i++) {
			if (HasExactRowCount(schema.children[i])) {
				return child_readers[i]->GroupRowsAvailable() - pending_skip[i];
			}
		}
		return child_readers[0]->GroupRowsAvailable() - pending_skip[0];
	}

	//! The children of a struct that is not repeated read the pages of their own chunks the page index keeps
	void SetOffsetIndexes(const std::unordered_map<idx_t, ParquetOffsetIndex> &offset_indexes,
	                      const vector<ParquetRowRange> &row_ranges) override {
		if (max_repeat != 0) {
			return;
		}
		for (auto &child : child_readers) {
			child->SetOffsetIndexes(offset_indexes, row_ranges);
		}
		page_index = true;
	}

	//! The pages of the children start at different rows: each child skips the rows on its own, as it is read next
	idx_t SkipPages(ColumnReadContext &, idx_t count) override {
		if (!page_index) {
			return 0;
		}
		for (auto &skip : pending_skip) {
			skip += count;
		}
		return count;
	}

	idx_t TakeBytesRead() override {
		idx_t result = 0;
		for (auto &child : child_readers) {
			result += child->TakeBytesRead();
		}
		return result;
	}

	idx_t Read(ColumnReadContext &read_context, idx_t num_values, uint8_t *define_out, uint8_t *repeat_out,
	           cxx::Vector &result) override {
		if (!define_out) {
			defines.resize(num_values);
			define_out = defines.data();
		}
		std::memset(define_out, max_define, num_values);
		std::optional<idx_t> read_count;
		for (idx_t i = 0; i < child_readers.size(); i++) {
			auto child_vector = result.GetChild(i);
			FlushSkip(read_context, i, child_vector);
			auto child_count = child_readers[i]->Read(read_context, num_values, define_out, repeat_out, child_vector);
			if (!read_count) {
				read_count = child_count;
			} else if (*read_count != child_count) {
				throw cxx::InvalidInputException("Struct child row count mismatch");
			}
		}
		const auto count = read_count ? *read_count : num_values;
		result.SetSize(count);
		std::optional<cxx::ValidityMask> validity;
		for (idx_t i = 0; i < count; i++) {
			if (define_out[i] < max_define) {
				if (!validity) {
					validity = result.GetValidityMutable();
					validity->SetAllValid(count);
				}
				validity->SetInvalid(i);
			}
		}
		return count;
	}

private:
	//! Skips the rows child i still has to skip: jumping over its pages where it can, reading them into the vector
	//! its values are read into next otherwise
	void FlushSkip(ColumnReadContext &read_context, idx_t i, cxx::Vector &child_vector) {
		auto remaining = pending_skip[i];
		pending_skip[i] = 0;
		auto &child = *child_readers[i];
		while (remaining > 0) {
			remaining -= child.SkipPages(read_context, remaining);
			if (remaining == 0) {
				break;
			}
			const auto read_now = std::min(remaining, std::min<idx_t>(child.PageRowsAvailable(), STANDARD_VECTOR_SIZE));
			skip_defines.resize(read_now);
			const auto rows_read = child.Read(read_context, read_now, skip_defines.data(), nullptr, child_vector);
			if (rows_read != read_now) {
				Throw<cxx::InvalidInputException>("Mismatch in parquet read, expected %llu rows, got %llu",
				                                  static_cast<unsigned long long>(read_now),
				                                  static_cast<unsigned long long>(rows_read));
			}
			remaining -= read_now;
		}
	}

	vector<unique_ptr<ColumnReader>> child_readers;
	vector<uint8_t> defines;
	//! Per child, the rows to skip before its next read
	vector<idx_t> pending_skip;
	//! Whether the children read with the page index, which lets the struct skip pages
	bool page_index = false;
	vector<uint8_t> skip_defines;
};

template <class P, class CONV>
static unique_ptr<ColumnReader> Make(ParquetFile &file, const ParquetColumnSchema &schema,
                                     const ParquetOptions &options) {
	return make_uniq<TypedColumnReader<P, CONV>>(file, schema, options);
}

[[noreturn]] static void ThrowUnsupported(const ParquetColumnSchema &schema, const char *what) {
	Throw<cxx::NotImplementedException>("Reading the %s column \"%s\" of type %s from Parquet is not implemented yet",
	                                    what, schema.name, schema.GetType().ToText());
}

template <class P>
static unique_ptr<ColumnReader> MakeDecimalInt(ParquetFile &file, const ParquetColumnSchema &schema,
                                               const ParquetOptions &options) {
	switch (DecimalStorageSize(schema.GetType().GetDecimalWidth())) {
	case 2:
		return Make<P, DecimalIntConvert<P, int16_t>>(file, schema, options);
	case 4:
		return Make<P, DecimalIntConvert<P, int32_t>>(file, schema, options);
	case 8:
		return Make<P, DecimalIntConvert<P, int64_t>>(file, schema, options);
	case 16:
		return Make<P, DecimalIntConvert<P, cxx::int128_t>>(file, schema, options);
	default:
		return Make<P, WideDecimalIntConvert<P>>(file, schema, options);
	}
}

static unique_ptr<ColumnReader> MakeDecimalBytes(ParquetFile &file, const ParquetColumnSchema &schema,
                                                 const ParquetOptions &options) {
	switch (DecimalStorageSize(schema.GetType().GetDecimalWidth())) {
	case 2:
		return Make<string_view, DecimalBytesConvert<int16_t>>(file, schema, options);
	case 4:
		return Make<string_view, DecimalBytesConvert<int32_t>>(file, schema, options);
	case 8:
		return Make<string_view, DecimalBytesConvert<int64_t>>(file, schema, options);
	case 16:
		return Make<string_view, DecimalBytesConvert<cxx::int128_t>>(file, schema, options);
	default:
		return Make<string_view, WideDecimalBytesConvert>(file, schema, options);
	}
}

static unique_ptr<ColumnReader> CreateLeafReader(ParquetFile &file, const ParquetColumnSchema &schema,
                                                 const ParquetOptions &options) {
	const auto physical = schema.parquet_type;
	const auto info = schema.type_info;
	auto unexpected = [&]() -> unique_ptr<ColumnReader> {
		Throw<cxx::NotImplementedException>("Reading the column \"%s\" of type %s stored as Parquet type %s is not "
		                                    "implemented",
		                                    schema.name, schema.GetType().ToText(),
		                                    duckdb_parquet::to_string(physical));
	};
	switch (schema.TypeId()) {
	case LogicalTypeId::SQLNULL:
		return make_uniq<NullColumnReader>(file, schema, options);
	case LogicalTypeId::BOOLEAN:
		return Make<uint8_t, BoolConvert>(file, schema, options);
	case LogicalTypeId::TINYINT:
		return Make<int32_t, CastTo<int32_t, int8_t>>(file, schema, options);
	case LogicalTypeId::SMALLINT:
		return Make<int32_t, CastTo<int32_t, int16_t>>(file, schema, options);
	case LogicalTypeId::INTEGER:
		return Make<int32_t, Identity<int32_t>>(file, schema, options);
	case LogicalTypeId::BIGINT:
		return Make<int64_t, Identity<int64_t>>(file, schema, options);
	case LogicalTypeId::UTINYINT:
		return Make<int32_t, CastTo<int32_t, uint8_t>>(file, schema, options);
	case LogicalTypeId::USMALLINT:
		return Make<int32_t, CastTo<int32_t, uint16_t>>(file, schema, options);
	case LogicalTypeId::UINTEGER:
		return Make<int32_t, CastTo<int32_t, uint32_t>>(file, schema, options);
	case LogicalTypeId::UBIGINT:
		return Make<int64_t, CastTo<int64_t, uint64_t>>(file, schema, options);
	case LogicalTypeId::FLOAT:
		if (info == ParquetExtraTypeInfo::FLOAT16) {
			return Make<string_view, Float16Convert>(file, schema, options);
		}
		return Make<float, Identity<float>>(file, schema, options);
	case LogicalTypeId::DOUBLE:
		return Make<double, Identity<double>>(file, schema, options);
	case LogicalTypeId::DATE:
		return Make<int32_t, Identity<int32_t>>(file, schema, options);
	case LogicalTypeId::TIME:
		if (info == ParquetExtraTypeInfo::UNIT_MS) {
			return Make<int32_t, TimeMsConvert>(file, schema, options);
		}
		return Make<int64_t, TimeConvert<MICROS_PER_DAY>>(file, schema, options);
	case LogicalTypeId::TIME_NS:
		return Make<int64_t, TimeConvert<NANOS_PER_DAY>>(file, schema, options);
	case LogicalTypeId::TIME_TZ:
		switch (info) {
		case ParquetExtraTypeInfo::UNIT_MS:
			return Make<int32_t, TimeTzMsConvert>(file, schema, options);
		case ParquetExtraTypeInfo::UNIT_NS:
			return Make<int64_t, TimeTzNanosConvert>(file, schema, options);
		default:
			return Make<int64_t, TimeTzMicrosConvert>(file, schema, options);
		}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		switch (info) {
		case ParquetExtraTypeInfo::IMPALA_TIMESTAMP:
			return Make<Int96, ImpalaTimestampConvert>(file, schema, options);
		case ParquetExtraTypeInfo::UNIT_MS:
			return Make<int64_t, TimestampScaleConvert<1000>>(file, schema, options);
		default:
			return Make<int64_t, Identity<int64_t>>(file, schema, options);
		}
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		switch (info) {
		case ParquetExtraTypeInfo::IMPALA_TIMESTAMP:
			return Make<Int96, ImpalaTimestampNsConvert>(file, schema, options);
		case ParquetExtraTypeInfo::UNIT_MS:
			return Make<int64_t, TimestampScaleConvert<1000000>>(file, schema, options);
		case ParquetExtraTypeInfo::UNIT_MICROS:
			return Make<int64_t, TimestampScaleConvert<1000>>(file, schema, options);
		default:
			return Make<int64_t, Identity<int64_t>>(file, schema, options);
		}
	case LogicalTypeId::VARCHAR:
		if (physical != ParquetType::BYTE_ARRAY && physical != ParquetType::FIXED_LEN_BYTE_ARRAY) {
			return unexpected();
		}
		return Make<string_view, VarcharConvert>(file, schema, options);
	case LogicalTypeId::BLOB:
		if (physical != ParquetType::BYTE_ARRAY && physical != ParquetType::FIXED_LEN_BYTE_ARRAY) {
			return unexpected();
		}
		return Make<string_view, BlobConvert>(file, schema, options);
	case LogicalTypeId::DECIMAL:
		switch (info) {
		case ParquetExtraTypeInfo::DECIMAL_INT32:
			return MakeDecimalInt<int32_t>(file, schema, options);
		case ParquetExtraTypeInfo::DECIMAL_INT64:
			return MakeDecimalInt<int64_t>(file, schema, options);
		case ParquetExtraTypeInfo::DECIMAL_BYTE_ARRAY:
			return MakeDecimalBytes(file, schema, options);
		default:
			return unexpected();
		}
	case LogicalTypeId::UUID:
		if (physical != ParquetType::FIXED_LEN_BYTE_ARRAY) {
			return unexpected();
		}
		return Make<string_view, UUIDConvert>(file, schema, options);
	case LogicalTypeId::INTERVAL:
		return Make<string_view, IntervalConvert>(file, schema, options);
	case LogicalTypeId::STRUCT:
		if (physical == ParquetType::INT96) {
			return Make<Int96, Int96StructConvert>(file, schema, options);
		}
		return unexpected();
	default:
		ThrowUnsupported(schema, "special");
	}
}

//! Builds the SQL that converts a column read in its ReadType into its type, of which 'input' is the SQL
static string ConversionExpression(const ParquetColumnSchema &schema, const string &input, idx_t depth) {
	if (!IsConverted(schema)) {
		return input;
	}
	switch (schema.schema_type) {
	case ParquetColumnSchemaType::VARIANT:
		return "variant_from_parquet_variant(" + input + ")";
	case ParquetColumnSchemaType::GEOMETRY:
		// as the C++ reader: GEOGRAPHY additionally validates the coordinate ranges
		return string(schema.TypeId() == LogicalTypeId::GEOGRAPHY ? "ST_GeogFromWKB(" : "ST_GeomFromWKB(") + input +
		       ")";
	default:
		break;
	}
	const auto element = cxx::RenderQuotedIdentifier("__parquet_element_" + std::to_string(depth));
	switch (schema.TypeId()) {
	case LogicalTypeId::LIST:
		return "list_transform(" + input + ", lambda " + element + ": " +
		       ConversionExpression(schema.children[0], element, depth + 1) + ")";
	case LogicalTypeId::MAP: {
		auto &entry = schema.children[0];
		auto key = ConversionExpression(entry.children[0], "struct_extract(" + element + ", 'key')", depth + 1);
		auto value = ConversionExpression(entry.children[1], "struct_extract(" + element + ", 'value')", depth + 1);
		return "map_from_entries(list_transform(map_entries(" + input + "), lambda " + element + ": {'key': " + key +
		       ", 'value': " + value + "}))";
	}
	case LogicalTypeId::STRUCT: {
		string fields;
		for (auto &child : schema.children) {
			if (!fields.empty()) {
				fields += ", ";
			}
			auto field = "struct_extract(" + input + ", " + cxx::RenderStringLiteral(child.name) + ")";
			fields += cxx::RenderQuotedIdentifier(child.name) + " := " + ConversionExpression(child, field, depth + 1);
		}
		return "CASE WHEN " + input + " IS NULL THEN NULL ELSE struct_pack(" + fields + ") END";
	}
	default:
		Throw<cxx::InternalException>("Converting a Parquet column of type %s is not supported",
		                              schema.GetType().ToText());
	}
}

//! Reads a column that holds a VARIANT or a GEOMETRY in its ReadType, and converts it into its type with an
//! expression: variant_from_parquet_variant for a VARIANT, ST_GeomFromWKB for a GEOMETRY
class ConvertingColumnReader : public ColumnReader {
public:
	ConvertingColumnReader(Context &context, ParquetFile &file, const ParquetColumnSchema &schema,
	                       const ParquetOptions &options, unique_ptr<ColumnReader> reader_p)
	    : ColumnReader(file, schema, options), reader(std::move(reader_p)),
	      read_chunk(context.GetFactory(), MakeTypes(ReadType(context.GetFactory(), schema))),
	      executor(CreateExecutor(context, schema)) {
		auto return_type = executor.GetReturnType();
		if (!(return_type == schema.GetType())) {
			// e.g. the CRS of a GEOMETRY, which ST_GeomFromWKB does not set
			converted_chunk.emplace(context.GetFactory(), MakeTypes(std::move(return_type)));
		}
	}

	void BeginRowGroup(const RowGroup &row_group) override {
		reader->BeginRowGroup(row_group);
	}
	idx_t GroupRowsAvailable() const override {
		return reader->GroupRowsAvailable();
	}
	idx_t TakeBytesRead() override {
		return reader->TakeBytesRead();
	}
	void SetOffsetIndexes(const std::unordered_map<idx_t, ParquetOffsetIndex> &offset_indexes,
	                      const vector<ParquetRowRange> &row_ranges) override {
		reader->SetOffsetIndexes(offset_indexes, row_ranges);
	}
	idx_t SkipPages(ColumnReadContext &read_context, idx_t count) override {
		return reader->SkipPages(read_context, count);
	}
	idx_t PageRowsAvailable() const override {
		return reader->PageRowsAvailable();
	}

	idx_t Read(ColumnReadContext &read_context, idx_t num_values, uint8_t *define_out, uint8_t *repeat_out,
	           cxx::Vector &result) override {
		read_chunk.Clear();
		auto read_vector = read_chunk.GetVector(0);
		auto count = reader->Read(read_context, num_values, define_out, repeat_out, read_vector);
		read_vector.SetSize(count);
		if (!converted_chunk) {
			executor.Execute(read_chunk, result);
			return count;
		}
		converted_chunk->Clear();
		auto converted = converted_chunk->GetVector(0);
		executor.Execute(read_chunk, converted);
		converted.Cast(read_context.context.GetFactory(), result);
		return count;
	}

private:
	static vector<LogicalType> MakeTypes(LogicalType type) {
		vector<LogicalType> types;
		types.push_back(std::move(type));
		return types;
	}

	static cxx::ExpressionExecutor CreateExecutor(Context &context, const ParquetColumnSchema &schema) {
		static constexpr const char *INPUT_NAME = "__parquet_column";
		auto &factory = context.GetFactory();
		vector<LogicalType> types;
		types.push_back(ReadType(factory, schema));
		auto expression = ConversionExpression(schema, cxx::RenderQuotedIdentifier(INPUT_NAME), 0);
		return cxx::ExpressionExecutor::Create(factory, expression, {INPUT_NAME}, types);
	}

	unique_ptr<ColumnReader> reader;
	cxx::DataChunk read_chunk;
	std::optional<cxx::DataChunk> converted_chunk;
	cxx::ExpressionExecutor executor;
};

//! The reader of a column in its ReadType
static unique_ptr<ColumnReader> CreateReadTypeReader(Context &context, ParquetFile &file,
                                                     const ParquetColumnSchema &schema, const ParquetOptions &options) {
	if (schema.schema_type == ParquetColumnSchemaType::GEOMETRY) {
		return CreateReadTypeReader(context, file, schema.children[0], options);
	}
	if (schema.children.empty()) {
		return CreateLeafReader(file, schema, options);
	}
	vector<unique_ptr<ColumnReader>> children;
	for (auto &child : schema.children) {
		children.push_back(CreateReadTypeReader(context, file, child, options));
	}
	if (schema.schema_type == ParquetColumnSchemaType::VARIANT) {
		auto &kids = schema.children;
		const bool has_layout = kids.size() >= 2 && ((kids[0].name == "metadata" && kids[1].name == "value") ||
		                                             (kids[1].name == "metadata" && kids[0].name == "value"));
		if (!has_layout) {
			Throw<cxx::DataCorruptionException>("Failed to read file \"%s\": the Variant column must have 'metadata' "
			                                    "and 'value' as the first two columns",
			                                    file.GetPath());
		}
		return make_uniq<StructColumnReader>(file, schema, options, std::move(children));
	}
	switch (schema.TypeId()) {
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP:
		if (children.size() != 1) {
			Throw<cxx::InternalException>("List column \"%s\" with %llu children", schema.name,
			                              static_cast<unsigned long long>(children.size()));
		}
		return make_uniq<ListColumnReader>(context, file, schema, options, std::move(children[0]));
	case LogicalTypeId::STRUCT:
		return make_uniq<StructColumnReader>(file, schema, options, std::move(children));
	default:
		throw cxx::InternalException("Unsupported schema type for schema with children");
	}
}

unique_ptr<ColumnReader> CreateColumnReader(Context &context, ParquetFile &file, const ParquetColumnSchema &schema,
                                            const ParquetOptions &options) {
	auto reader = CreateReadTypeReader(context, file, schema, options);
	if (!IsConverted(schema)) {
		return reader;
	}
	return make_uniq<ConvertingColumnReader>(context, file, schema, options, std::move(reader));
}

} // namespace parquet_v2
} // namespace duckdb
