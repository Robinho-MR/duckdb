#include "parquet_statistics.hpp"

#include "xxhash64.hpp"

#include <cmath>

namespace duckdb {
namespace parquet_v2 {

static constexpr int64_t MICROS_PER_MSEC = 1000;
static constexpr int64_t NANOS_PER_MICRO = 1000;
static constexpr int64_t NANOS_PER_MSEC = 1000000;
static constexpr int64_t MSECS_PER_DAY = 86400000;
static constexpr int64_t MICROS_PER_DAY = MSECS_PER_DAY * 1000;
static constexpr int64_t NANOS_PER_DAY = MICROS_PER_DAY * 1000;
static constexpr int64_t JULIAN_TO_UNIX_EPOCH_DAYS = 2440588LL;
static constexpr int64_t TIMESTAMP_INFINITY = std::numeric_limits<int64_t>::max();
static constexpr int64_t TIMESTAMP_NINFINITY = -std::numeric_limits<int64_t>::max();

using int128 = __int128;

//===--------------------------------------------------------------------===//
// Numbers
//===--------------------------------------------------------------------===//
float Float16ToFloat32(uint16_t float16_value) {
	uint32_t sign = float16_value >> 15;
	uint32_t exponent = (float16_value >> 10) & 0x1F;
	uint32_t fraction = (float16_value & 0x3FF);
	uint32_t float32_value = 0;
	if (exponent == 0) {
		if (fraction == 0) {
			float32_value = (sign << 31);
		} else {
			exponent = 127 - 14;
			while ((fraction & (1 << 10)) == 0) {
				exponent--;
				fraction <<= 1;
			}
			fraction &= 0x3FF;
			float32_value = (sign << 31) | (exponent << 23) | (fraction << 13);
		}
	} else if (exponent == 0x1F) {
		float32_value = (sign << 31) | (0xFF << 23) | (fraction << 13);
	} else {
		float32_value = (sign << 31) | ((exponent + (127 - 15)) << 23) | (fraction << 13);
	}
	float result;
	std::memcpy(&result, &float32_value, sizeof(result));
	return result;
}

//! The decimal digits of a non-negative number held as base-10^9 limbs, most significant first
static string DigitsOfMagnitude(vector<uint32_t> magnitude_bytes) {
	// magnitude_bytes are big-endian bytes; repeatedly divide by 10^9
	vector<uint32_t> chunks;
	while (true) {
		bool all_zero = true;
		uint64_t remainder = 0;
		for (auto &byte : magnitude_bytes) {
			uint64_t current = (remainder << 8) | byte;
			byte = static_cast<uint32_t>(current / 1000000000ULL);
			remainder = current % 1000000000ULL;
			if (byte != 0) {
				all_zero = false;
			}
		}
		chunks.push_back(static_cast<uint32_t>(remainder));
		if (all_zero) {
			break;
		}
	}
	string result = std::to_string(chunks.back());
	for (idx_t i = chunks.size() - 1; i > 0; i--) {
		auto part = std::to_string(chunks[i - 1]);
		result += string(9 - part.size(), '0') + part;
	}
	return result;
}

//! Renders an unscaled decimal, given as sign and digits, at a scale: the way DuckDB casts a DECIMAL to VARCHAR
static string RenderDecimal(bool negative, string digits, uint32_t scale) {
	if (scale > 0) {
		if (digits.size() <= scale) {
			digits = string(scale - digits.size() + 1, '0') + digits;
		}
		digits.insert(digits.size() - scale, ".");
	}
	if (negative && digits.find_first_not_of("0.") != string::npos) {
		digits = "-" + digits;
	}
	return digits;
}

static string Int128ToDigits(int128 magnitude) {
	if (magnitude == 0) {
		return "0";
	}
	string digits;
	while (magnitude > 0) {
		digits += static_cast<char>('0' + static_cast<int>(magnitude % 10));
		magnitude /= 10;
	}
	return string(digits.rbegin(), digits.rend());
}

static std::optional<string> DecimalInt128ToString(int128 value, uint32_t width, uint32_t scale) {
	bool negative = value < 0;
	// -2^127 does not occur: the readers below never produce it
	auto magnitude = negative ? -value : value;
	auto digits = Int128ToDigits(magnitude);
	if (width <= 38 && digits.size() > width && magnitude != 0) {
		return std::nullopt;
	}
	return RenderDecimal(negative, digits, scale);
}

std::optional<string> DecimalIntegerToString(int64_t value, uint32_t width, uint32_t scale) {
	return DecimalInt128ToString(static_cast<int128>(value), width, scale);
}

//! A byte array decimal of a column whose values are held in storage_size bytes (2, 4, 8 or 16); 0 for a wide decimal
std::optional<string> DecimalBytesToString(const_data_ptr_t data, idx_t size, uint32_t width, uint32_t scale,
                                           idx_t storage_size) {
	if (size == 0) {
		return RenderDecimal(false, "0", scale);
	}
	const bool positive = (data[0] & 0x80) == 0;
	if (storage_size == 0) {
		// a wide decimal: any number of bytes
		vector<uint32_t> magnitude(size);
		for (idx_t i = 0; i < size; i++) {
			magnitude[i] = positive ? data[i] : static_cast<uint8_t>(data[i] ^ 0xFF);
		}
		if (!positive) {
			// two's complement: the magnitude is the inverted bytes plus one
			for (idx_t i = size; i > 0; i--) {
				if (++magnitude[i - 1] <= 0xFF) {
					break;
				}
				magnitude[i - 1] = 0;
			}
		}
		auto digits = DigitsOfMagnitude(std::move(magnitude));
		if (digits.size() > width && digits != "0") {
			return std::nullopt;
		}
		return RenderDecimal(!positive, digits, scale);
	}
	// the bytes beyond the storage size may only extend the sign
	uint8_t res_bytes[16] = {0};
	for (idx_t i = 0; i < std::min<idx_t>(size, storage_size); i++) {
		auto byte = data[size - i - 1];
		res_bytes[i] = positive ? byte : static_cast<uint8_t>(byte ^ 0xFF);
	}
	bool invalid = false;
	for (idx_t i = storage_size; i < size; i++) {
		auto byte = data[size - i - 1];
		if (!positive) {
			byte ^= 0xFF;
		}
		invalid |= byte != 0;
	}
	// the inverted value must be non-negative in the storage width
	invalid |= (res_bytes[storage_size - 1] & 0x80) != 0;
	if (invalid) {
		throw cxx::DataCorruptionException("Invalid decimal encoding in Parquet file");
	}
	int128 res = 0;
	for (idx_t i = storage_size; i > 0; i--) {
		res = (res << 8) | res_bytes[i - 1];
	}
	if (!positive) {
		res = -res - 1;
	}
	return DecimalInt128ToString(res, width, scale);
}

//===--------------------------------------------------------------------===//
// Statistics values
//===--------------------------------------------------------------------===//
static bool ParquetTimeIsValid(int64_t raw, int64_t day) {
	return raw >= 0 && raw <= day;
}

template <class T>
static T ParquetWrapTime(T raw, T day) {
	if (raw == day) {
		return raw;
	}
	const auto modulus = raw % day;
	return modulus + (modulus < 0) * day;
}

static bool TryMultiply(int64_t a, int64_t b, int64_t &result) {
	return !__builtin_mul_overflow(a, b, &result);
}

static bool IsFiniteTimestamp(int64_t value) {
	return value != TIMESTAMP_INFINITY && value != TIMESTAMP_NINFINITY;
}

static int64_t ImpalaToMicros(const_data_ptr_t data) {
	auto days_since_epoch = static_cast<int64_t>(Load<uint32_t>(data + 8)) - JULIAN_TO_UNIX_EPOCH_DAYS;
	auto nanoseconds = Load<int64_t>(data);
	auto microseconds = nanoseconds / NANOS_PER_MICRO;
	int64_t result;
	if (!TryMultiply(days_since_epoch, MICROS_PER_DAY, result) ||
	    __builtin_add_overflow(result, microseconds, &result)) {
		throw cxx::InvalidInputException("Int96 timestamp is out of range");
	}
	return result;
}

static int64_t ImpalaToNanos(const_data_ptr_t data) {
	auto days_since_epoch = static_cast<int64_t>(Load<uint32_t>(data + 8)) - JULIAN_TO_UNIX_EPOCH_DAYS;
	auto nanoseconds = Load<int64_t>(data);
	int64_t day_nanoseconds;
	int64_t result;
	if (days_since_epoch < 0) {
		if (!TryMultiply(days_since_epoch + 1, NANOS_PER_DAY, day_nanoseconds) ||
		    __builtin_sub_overflow(nanoseconds, NANOS_PER_DAY, &nanoseconds) ||
		    __builtin_add_overflow(day_nanoseconds, nanoseconds, &result)) {
			return TIMESTAMP_NINFINITY;
		}
		return result;
	}
	if (!TryMultiply(days_since_epoch, NANOS_PER_DAY, day_nanoseconds) ||
	    __builtin_add_overflow(day_nanoseconds, nanoseconds, &result)) {
		return TIMESTAMP_INFINITY;
	}
	return result;
}

static void CheckStatsSize(const string &stats, idx_t size, const char *type_name) {
	if (stats.size() != size) {
		Throw<cxx::InvalidInputException>("Incorrect stats size for type %s", type_name);
	}
}

static int64_t LoadTimeValue(const string &stats, const char *type_name) {
	auto data = reinterpret_cast<const_data_ptr_t>(stats.data());
	if (stats.size() == sizeof(int32_t)) {
		return Load<int32_t>(data);
	}
	if (stats.size() == sizeof(int64_t)) {
		return Load<int64_t>(data);
	}
	Throw<cxx::InvalidInputException>("Incorrect stats size for type %s", type_name);
}

static string UUIDToString(const_data_ptr_t bytes) {
	static constexpr const char *HEX = "0123456789abcdef";
	string result;
	for (idx_t i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			result += '-';
		}
		result += HEX[bytes[i] >> 4];
		result += HEX[bytes[i] & 0x0F];
	}
	return result;
}

//! The statistics value as a DuckDB value of (close to) the column type, or nothing for NULL
static std::optional<Value> ConvertStatsValue(Factory &factory, const ParquetColumnSchema &schema,
                                              const string &stats) {
	auto &type = schema.GetType();
	auto data = reinterpret_cast<const_data_ptr_t>(stats.data());
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
		if (stats.size() != sizeof(bool)) {
			throw cxx::InvalidInputException("Incorrect stats size for type BOOLEAN");
		}
		return Value::Create(factory, Load<uint8_t>(data) != 0);
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		CheckStatsSize(stats, sizeof(uint32_t), "UINTEGER");
		return Value::Create(factory, Load<uint32_t>(data));
	case LogicalTypeId::UBIGINT:
		CheckStatsSize(stats, sizeof(uint64_t), "UBIGINT");
		return Value::Create(factory, Load<uint64_t>(data));
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
		CheckStatsSize(stats, sizeof(int32_t), "INTEGER");
		return Value::Create(factory, Load<int32_t>(data));
	case LogicalTypeId::BIGINT:
		CheckStatsSize(stats, sizeof(int64_t), "BIGINT");
		return Value::Create(factory, Load<int64_t>(data));
	case LogicalTypeId::FLOAT: {
		float val;
		if (schema.type_info == ParquetExtraTypeInfo::FLOAT16) {
			CheckStatsSize(stats, sizeof(uint16_t), "FLOAT16");
			val = Float16ToFloat32(Load<uint16_t>(data));
		} else {
			CheckStatsSize(stats, sizeof(float), "FLOAT");
			val = Load<float>(data);
		}
		if (!std::isfinite(val)) {
			return std::nullopt;
		}
		return Value::Create(factory, val);
	}
	case LogicalTypeId::DOUBLE: {
		CheckStatsSize(stats, sizeof(double), "DOUBLE");
		auto val = Load<double>(data);
		if (!std::isfinite(val)) {
			return std::nullopt;
		}
		return Value::Create(factory, val);
	}
	case LogicalTypeId::DECIMAL: {
		auto width = type.GetDecimalWidth();
		auto scale = type.GetDecimalScale();
		auto type_name = type.ToText();
		std::optional<string> text;
		switch (schema.type_info) {
		case ParquetExtraTypeInfo::DECIMAL_INT32:
			CheckStatsSize(stats, sizeof(int32_t), type_name.c_str());
			text = DecimalIntegerToString(Load<int32_t>(data), width, scale);
			break;
		case ParquetExtraTypeInfo::DECIMAL_INT64:
			CheckStatsSize(stats, sizeof(int64_t), type_name.c_str());
			text = DecimalIntegerToString(Load<int64_t>(data), width, scale);
			break;
		case ParquetExtraTypeInfo::DECIMAL_BYTE_ARRAY:
			text = DecimalBytesToString(data, stats.size(), width, scale, DecimalStorageSize(width));
			break;
		default:
			throw cxx::NotImplementedException("Unrecognized Parquet type for Decimal");
		}
		if (!text) {
			return std::nullopt;
		}
		return Value::Create(factory, varchar_t(*text));
	}
	case LogicalTypeId::VARCHAR:
		if (!StringIsValidUTF8(stats)) {
			return Value::Create(factory, varchar_t(BlobToString(stats)));
		}
		return Value::Create(factory, varchar_t(stats));
	case LogicalTypeId::BLOB:
		return Value::Create(factory, blob_t(stats));
	case LogicalTypeId::DATE:
		CheckStatsSize(stats, sizeof(int32_t), "DATE");
		return Value::Create(factory, cxx::date_t {Load<int32_t>(data)});
	case LogicalTypeId::TIME: {
		auto val = LoadTimeValue(stats, "TIME");
		if (schema.type_info == ParquetExtraTypeInfo::UNIT_MS) {
			if (!ParquetTimeIsValid(val, MSECS_PER_DAY)) {
				return std::nullopt;
			}
			return Value::Create(factory, cxx::dtime_t {val * MICROS_PER_MSEC});
		}
		if (!ParquetTimeIsValid(val, MICROS_PER_DAY)) {
			return std::nullopt;
		}
		return Value::Create(factory, cxx::dtime_t {val});
	}
	case LogicalTypeId::TIME_NS: {
		CheckStatsSize(stats, sizeof(int64_t), "TIME_NS");
		if (schema.type_info != ParquetExtraTypeInfo::UNIT_NS) {
			throw cxx::InternalException("TIME_NS requires nanosecond type info");
		}
		auto nanos = Load<int64_t>(data);
		if (!ParquetTimeIsValid(nanos, NANOS_PER_DAY)) {
			return std::nullopt;
		}
		return Value::Create(factory, cxx::dtime_ns_t {nanos});
	}
	case LogicalTypeId::TIME_TZ: {
		auto val = LoadTimeValue(stats, "TIMETZ");
		int64_t micros;
		switch (schema.type_info) {
		case ParquetExtraTypeInfo::UNIT_MS:
			micros =
			    static_cast<int64_t>(ParquetWrapTime(static_cast<int32_t>(val), static_cast<int32_t>(MSECS_PER_DAY))) *
			    MICROS_PER_MSEC;
			break;
		case ParquetExtraTypeInfo::UNIT_NS:
			micros = ParquetWrapTime(val, NANOS_PER_DAY) / NANOS_PER_MICRO;
			break;
		default:
			micros = ParquetWrapTime(val, MICROS_PER_DAY);
			break;
		}
		return Value::Create(factory, cxx::dtime_tz_t(micros, 0));
	}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ: {
		int64_t micros;
		if (schema.type_info == ParquetExtraTypeInfo::IMPALA_TIMESTAMP) {
			CheckStatsSize(stats, 12, "TIMESTAMP");
			micros = ImpalaToMicros(data);
		} else {
			CheckStatsSize(stats, sizeof(int64_t), "TIMESTAMP");
			micros = Load<int64_t>(data);
			if (schema.type_info == ParquetExtraTypeInfo::UNIT_MS && IsFiniteTimestamp(micros) &&
			    !TryMultiply(micros, MICROS_PER_MSEC, micros)) {
				throw cxx::ConversionException("Could not convert Timestamp(MS) to Timestamp(US)");
			}
		}
		if (type.GetTypeId() == LogicalTypeId::TIMESTAMP_TZ) {
			return Value::Create(factory, cxx::timestamp_tz_t {micros});
		}
		return Value::Create(factory, cxx::timestamp_t {micros});
	}
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::TIMESTAMP_NS: {
		int64_t nanos;
		if (schema.type_info == ParquetExtraTypeInfo::IMPALA_TIMESTAMP) {
			CheckStatsSize(stats, 12, "TIMESTAMP_NS");
			nanos = ImpalaToNanos(data);
		} else {
			CheckStatsSize(stats, sizeof(int64_t), "TIMESTAMP_NS");
			nanos = Load<int64_t>(data);
			// the engine helpers these mirror scale milliseconds by 1000 and microseconds by 1000000
			if (schema.type_info == ParquetExtraTypeInfo::UNIT_MS && IsFiniteTimestamp(nanos) &&
			    !TryMultiply(nanos, NANOS_PER_MICRO, nanos)) {
				throw cxx::ConversionException("Could not convert Timestamp(US) to Timestamp(NS)");
			} else if (schema.type_info != ParquetExtraTypeInfo::UNIT_MS &&
			           schema.type_info != ParquetExtraTypeInfo::UNIT_NS && IsFiniteTimestamp(nanos) &&
			           !TryMultiply(nanos, NANOS_PER_MSEC, nanos)) {
				throw cxx::ConversionException("Could not convert Timestamp(MS) to Timestamp(NS)");
			}
		}
		if (type.GetTypeId() == LogicalTypeId::TIMESTAMP_TZ_NS) {
			return Value::Create(factory, cxx::timestamp_tz_ns_t {nanos});
		}
		return Value::Create(factory, cxx::timestamp_ns_t {nanos});
	}
	case LogicalTypeId::UUID:
		CheckStatsSize(stats, 16, "UUID");
		return Value::Create(factory, varchar_t(UUIDToString(data)));
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::INTERVAL:
		return std::nullopt;
	default:
		Throw<cxx::InternalException>("Unsupported type for stats %s", type.ToText());
	}
}

Value ConvertStatsToVarchar(Factory &factory, const ParquetColumnSchema &schema, bool is_set, const string &stats) {
	auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
	if (!is_set) {
		return Value::CreateNull(factory, varchar);
	}
	auto value = ConvertStatsValue(factory, schema, stats);
	if (!value) {
		return Value::CreateNull(factory, varchar);
	}
	// a value that does not fit the column type is no statistic
	std::optional<Value> typed;
	try {
		typed = value->Cast(factory, schema.GetType());
	} catch (std::exception &) {
		return Value::CreateNull(factory, varchar);
	}
	return typed->Cast(factory, varchar);
}

//===--------------------------------------------------------------------===//
// Bloom filters
//===--------------------------------------------------------------------===//
static constexpr const char *INTERVAL_BLOOM_FILTER_KEY = "duckdb.interval_bloom_filter";
static constexpr const char *INTERVAL_BLOOM_FILTER_VALUE = "normalized-v1";

idx_t GetIntervalBloomFilterVersion(const FileMetaData &file_meta_data) {
	if (!file_meta_data.__isset.key_value_metadata) {
		return 0;
	}
	for (const auto &kv : file_meta_data.key_value_metadata) {
		if (kv.key == INTERVAL_BLOOM_FILTER_KEY && kv.__isset.value && kv.value == INTERVAL_BLOOM_FILTER_VALUE) {
			return 1;
		}
	}
	return 0;
}

std::optional<ParquetBloomFilterHashStrategy> GetBloomFilterHashStrategy(const ParquetColumnSchema &schema,
                                                                         idx_t interval_bloom_filter_version) {
	using Strategy = ParquetBloomFilterHashStrategy;
	switch (schema.TypeId()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::DATE:
		return Strategy::STANDARD;
	case LogicalTypeId::INTERVAL:
		if (interval_bloom_filter_version == 1 && schema.parquet_type == ParquetType::FIXED_LEN_BYTE_ARRAY &&
		    schema.type_length == 12) {
			return Strategy::NORMALIZED_INTERVAL_V1;
		}
		return std::nullopt;
	case LogicalTypeId::UUID:
		if (schema.parquet_type == ParquetType::FIXED_LEN_BYTE_ARRAY && schema.type_length == 16) {
			return Strategy::STANDARD;
		}
		return std::nullopt;
	case LogicalTypeId::DECIMAL:
		if (DecimalStorageSize(schema.GetType().GetDecimalWidth()) == 0) {
			return std::nullopt;
		}
		if (schema.parquet_type == ParquetType::INT32 || schema.parquet_type == ParquetType::INT64) {
			return Strategy::STANDARD;
		}
		return std::nullopt;
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		if (schema.parquet_type == ParquetType::INT64 && (schema.type_info == ParquetExtraTypeInfo::UNIT_MS ||
		                                                  schema.type_info == ParquetExtraTypeInfo::UNIT_MICROS)) {
			return Strategy::STANDARD;
		}
		return std::nullopt;
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		if (schema.parquet_type == ParquetType::INT64 && schema.type_info == ParquetExtraTypeInfo::UNIT_NS) {
			return Strategy::STANDARD;
		}
		return std::nullopt;
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_TZ:
		if (schema.parquet_type == ParquetType::INT32 && schema.type_info == ParquetExtraTypeInfo::UNIT_MS) {
			return Strategy::STANDARD;
		}
		if (schema.parquet_type == ParquetType::INT64 && schema.type_info == ParquetExtraTypeInfo::UNIT_MICROS) {
			return Strategy::STANDARD;
		}
		return std::nullopt;
	case LogicalTypeId::TIME_NS:
		if (schema.parquet_type == ParquetType::INT32 && schema.type_info == ParquetExtraTypeInfo::UNIT_MS) {
			return Strategy::STANDARD;
		}
		if (schema.parquet_type == ParquetType::INT64 && (schema.type_info == ParquetExtraTypeInfo::UNIT_MICROS ||
		                                                  schema.type_info == ParquetExtraTypeInfo::UNIT_NS)) {
			return Strategy::STANDARD;
		}
		return std::nullopt;
	default:
		return std::nullopt;
	}
}

template <class T>
static uint64_t HashFixedWidth(T val) {
	return XXHash64::Hash(&val, sizeof(val), 0);
}

//! interval_t::Normalize: carries micros into days and days into months, saturating at the int32 range
static cxx::interval_t NormalizeInterval(const cxx::interval_t &input) {
	static constexpr int64_t DAYS_PER_MONTH = 30;
	int64_t micros = input.micros;
	int64_t carry_days = micros / MICROS_PER_DAY;
	micros -= carry_days * MICROS_PER_DAY;
	if (micros < 0) {
		--carry_days;
		micros += MICROS_PER_DAY;
	}
	int64_t days = input.days;
	days += carry_days;
	int64_t carry_months = days / DAYS_PER_MONTH;
	days -= carry_months * DAYS_PER_MONTH;
	if (days < 0) {
		--carry_months;
		days += DAYS_PER_MONTH;
	}
	int64_t months = input.months;
	months += carry_months;

	auto borrow = [](int64_t msf, int64_t &lsf, int32_t &f, int64_t scale) {
		constexpr auto MAX32 = std::numeric_limits<int32_t>::max();
		constexpr auto MIN32 = std::numeric_limits<int32_t>::min();
		if (msf > MAX32) {
			f = MAX32;
		} else if (msf < MIN32) {
			f = MIN32;
		} else {
			f = static_cast<int32_t>(msf);
			return;
		}
		const int64_t remainder = msf - f;
		const int64_t max_units = std::numeric_limits<int64_t>::max() / scale - 1;
		if (remainder > max_units) {
			lsf = std::numeric_limits<int64_t>::max();
		} else if (remainder < -max_units) {
			lsf = std::numeric_limits<int64_t>::min();
		} else {
			lsf += remainder * scale;
		}
	};
	cxx::interval_t result {};
	result.micros = micros;
	borrow(months, days, result.months, DAYS_PER_MONTH);
	borrow(days, result.micros, result.days, MICROS_PER_DAY);
	return result;
}

static std::optional<uint64_t> TryHashNormalizedInterval(const cxx::interval_t &interval) {
	const auto normalized = NormalizeInterval(interval);
	const auto days = int64_t(normalized.days) + normalized.micros / MICROS_PER_DAY;
	const auto micros = normalized.micros % MICROS_PER_DAY;
	if (normalized.months < 0 || days < 0 || micros < 0) {
		return std::nullopt;
	}
	uint32_t parts[3] = {static_cast<uint32_t>(normalized.months), static_cast<uint32_t>(days),
	                     static_cast<uint32_t>(micros / MICROS_PER_MSEC)};
	data_t bytes[12];
	std::memcpy(bytes, parts, sizeof(bytes));
	return XXHash64::Hash(bytes, sizeof(bytes), 0);
}

static std::optional<uint64_t> TryHashTime(const Value &constant, const ParquetColumnSchema &schema) {
	int64_t micros;
	switch (constant.GetLogicalType().GetTypeId()) {
	case LogicalTypeId::TIME:
		micros = constant.Get<cxx::dtime_t>().micros;
		break;
	case LogicalTypeId::TIME_TZ: {
		// normalized to UTC
		auto time_tz = constant.Get<cxx::dtime_tz_t>();
		micros = (time_tz.GetMicros() - static_cast<int64_t>(time_tz.GetOffset()) * 1000000) % MICROS_PER_DAY;
		if (micros < 0) {
			micros += MICROS_PER_DAY;
		}
		break;
	}
	case LogicalTypeId::TIME_NS: {
		auto nanos = constant.Get<cxx::dtime_ns_t>().nanos;
		switch (schema.type_info) {
		case ParquetExtraTypeInfo::UNIT_MS:
			return HashFixedWidth(static_cast<int32_t>(nanos / NANOS_PER_MSEC));
		case ParquetExtraTypeInfo::UNIT_MICROS:
			return HashFixedWidth(nanos / NANOS_PER_MICRO);
		case ParquetExtraTypeInfo::UNIT_NS:
			return HashFixedWidth(nanos);
		default:
			return std::nullopt;
		}
	}
	default:
		return std::nullopt;
	}
	switch (schema.type_info) {
	case ParquetExtraTypeInfo::UNIT_MS:
		return HashFixedWidth(static_cast<int32_t>(micros / MICROS_PER_MSEC));
	case ParquetExtraTypeInfo::UNIT_MICROS:
		return HashFixedWidth(micros);
	default:
		return std::nullopt;
	}
}

static std::optional<uint64_t> ValueXXH64(const Value &constant, const ParquetColumnSchema &schema,
                                          ParquetBloomFilterHashStrategy hash_strategy) {
	auto type = constant.GetLogicalType();
	switch (type.GetTypeId()) {
	case LogicalTypeId::UUID: {
		auto bytes = constant.Get<cxx::uuid_t>().Decode();
		return XXHash64::Hash(bytes.bytes, sizeof(bytes.bytes), 0);
	}
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
		return TryHashTime(constant, schema);
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ: {
		auto value = type.GetTypeId() == LogicalTypeId::TIMESTAMP ? constant.Get<cxx::timestamp_t>().micros
		                                                          : constant.Get<cxx::timestamp_tz_t>().micros;
		switch (schema.type_info) {
		case ParquetExtraTypeInfo::UNIT_MS:
			if (IsFiniteTimestamp(value)) {
				value /= MICROS_PER_MSEC;
			}
			return HashFixedWidth(value);
		case ParquetExtraTypeInfo::UNIT_MICROS:
			return HashFixedWidth(value);
		default:
			return std::nullopt;
		}
	}
	case LogicalTypeId::TIMESTAMP_NS:
		return HashFixedWidth(constant.Get<cxx::timestamp_ns_t>().nanos);
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return HashFixedWidth(constant.Get<cxx::timestamp_tz_ns_t>().nanos);
	case LogicalTypeId::INTERVAL: {
		if (hash_strategy != ParquetBloomFilterHashStrategy::NORMALIZED_INTERVAL_V1) {
			return std::nullopt;
		}
		auto interval = constant.Get<cxx::interval_t>();
		if (NormalizeInterval(interval).micros >= MICROS_PER_DAY) {
			return std::nullopt;
		}
		return TryHashNormalizedInterval(interval);
	}
	case LogicalTypeId::DECIMAL: {
		if (DecimalStorageSize(type.GetDecimalWidth()) == 0) {
			return std::nullopt;
		}
		auto decimal = constant.GetDecimal();
		auto value = static_cast<int64_t>(decimal.value.lower);
		if (schema.parquet_type == ParquetType::INT32) {
			return HashFixedWidth(static_cast<int32_t>(value));
		} else if (schema.parquet_type == ParquetType::INT64) {
			return HashFixedWidth(value);
		}
		return std::nullopt;
	}
	case LogicalTypeId::UTINYINT:
		return HashFixedWidth(static_cast<int32_t>(constant.Get<uint8_t>()));
	case LogicalTypeId::TINYINT:
		return HashFixedWidth(static_cast<int32_t>(constant.Get<int8_t>()));
	case LogicalTypeId::USMALLINT:
		return HashFixedWidth(static_cast<int32_t>(constant.Get<uint16_t>()));
	case LogicalTypeId::SMALLINT:
		return HashFixedWidth(static_cast<int32_t>(constant.Get<int16_t>()));
	case LogicalTypeId::UINTEGER:
		return HashFixedWidth(constant.Get<uint32_t>());
	case LogicalTypeId::INTEGER:
		return HashFixedWidth(constant.Get<int32_t>());
	case LogicalTypeId::DATE:
		return HashFixedWidth(constant.Get<cxx::date_t>().days);
	case LogicalTypeId::UBIGINT:
		return HashFixedWidth(constant.Get<uint64_t>());
	case LogicalTypeId::BIGINT:
		return HashFixedWidth(constant.Get<int64_t>());
	case LogicalTypeId::FLOAT:
		return HashFixedWidth(constant.Get<float>());
	case LogicalTypeId::DOUBLE:
		return HashFixedWidth(constant.Get<double>());
	case LogicalTypeId::VARCHAR: {
		auto text = constant.Get<varchar_t>();
		auto view = static_cast<std::string_view>(text);
		return XXHash64::Hash(view.data(), view.size(), 0);
	}
	case LogicalTypeId::BLOB: {
		auto blob = constant.Get<blob_t>();
		auto view = static_cast<std::string_view>(blob);
		return XXHash64::Hash(view.data(), view.size(), 0);
	}
	default:
		return std::nullopt;
	}
}

namespace {
struct BloomBlock {
	uint32_t block[8];
};

bool BloomFilterCheck(const vector<BloomBlock> &blocks, uint64_t x) {
	static constexpr uint32_t SALT[8] = {0x47b6137bU, 0x44974d91U, 0x8824ad5bU, 0xa2b7289dU,
	                                     0x705495c7U, 0x2df1424bU, 0x9efc4947U, 0x5c6bfb31U};
	auto i = ((x >> 32) * blocks.size()) >> 32;
	auto &b = blocks[i];
	auto key = static_cast<uint32_t>(x);
	for (idx_t j = 0; j < 8; j++) {
		auto bit = static_cast<uint8_t>((key * SALT[j]) >> 27);
		if (((b.block[j] >> bit) & 1U) == 0) {
			return false;
		}
	}
	return true;
}
} // namespace

static bool ConstantExcluded(const Value &constant, const vector<BloomBlock> &blocks, const ParquetColumnSchema &schema,
                             ParquetBloomFilterHashStrategy hash_strategy) {
	// equality treats +0.0 and -0.0 as equal and every NaN as equal, but Parquet hashes their bit patterns
	auto type_id = constant.GetLogicalType().GetTypeId();
	if (type_id == LogicalTypeId::FLOAT) {
		auto value = constant.Get<float>();
		if (std::isnan(value)) {
			return false;
		}
		if (value == 0.0f) {
			return !BloomFilterCheck(blocks, HashFixedWidth(0.0f)) && !BloomFilterCheck(blocks, HashFixedWidth(-0.0f));
		}
	} else if (type_id == LogicalTypeId::DOUBLE) {
		auto value = constant.Get<double>();
		if (std::isnan(value)) {
			return false;
		}
		if (value == 0.0) {
			return !BloomFilterCheck(blocks, HashFixedWidth(0.0)) && !BloomFilterCheck(blocks, HashFixedWidth(-0.0));
		}
	}
	auto hash = ValueXXH64(constant, schema, hash_strategy);
	return hash && !BloomFilterCheck(blocks, *hash);
}

bool BloomFilterExcludes(ParquetFile &file, const duckdb_parquet::ColumnMetaData &column_meta_data,
                         const ParquetColumnSchema &schema, ParquetBloomFilterHashStrategy hash_strategy,
                         const Value &constant) {
	if (constant.IsNull() || !column_meta_data.__isset.bloom_filter_offset ||
	    column_meta_data.bloom_filter_offset <= 0) {
		return false;
	}
	if (file.GetMetadata().encrypted) {
		return false;
	}
	auto transport = file.CreateTransport();
	auto file_size = transport->GetSize();
	auto bloom_filter_start = static_cast<idx_t>(column_meta_data.bloom_filter_offset);
	if (bloom_filter_start >= file_size) {
		return false;
	}
	idx_t bloom_filter_length = 0;
	if (column_meta_data.__isset.bloom_filter_length) {
		if (column_meta_data.bloom_filter_length <= 0) {
			return false;
		}
		bloom_filter_length = static_cast<idx_t>(column_meta_data.bloom_filter_length);
		if (bloom_filter_length > file_size || bloom_filter_start > file_size - bloom_filter_length) {
			return false;
		}
		transport->Prefetch(bloom_filter_start, bloom_filter_length);
	}
	transport->SetLocation(bloom_filter_start);
	ThriftFileProtocol protocol(transport);

	duckdb_parquet::BloomFilterHeader filter_header;
	filter_header.read(&protocol);
	if (!filter_header.algorithm.__isset.BLOCK || !filter_header.compression.__isset.UNCOMPRESSED ||
	    !filter_header.hash.__isset.XXHASH) {
		return false;
	}
	if (filter_header.numBytes <= 0) {
		return false;
	}
	auto bloom_filter_data_start = transport->GetLocation();
	auto bloom_filter_data_size = static_cast<idx_t>(filter_header.numBytes);
	if (bloom_filter_data_size % sizeof(BloomBlock) != 0) {
		return false;
	}
	if (bloom_filter_data_start < bloom_filter_start || bloom_filter_data_size > file_size ||
	    bloom_filter_data_start > file_size - bloom_filter_data_size) {
		return false;
	}
	if (bloom_filter_length > 0) {
		auto bloom_filter_header_size = bloom_filter_data_start - bloom_filter_start;
		if (bloom_filter_header_size > bloom_filter_length ||
		    bloom_filter_data_size != bloom_filter_length - bloom_filter_header_size) {
			return false;
		}
	}
	vector<BloomBlock> blocks(bloom_filter_data_size / sizeof(BloomBlock));
	transport->read(reinterpret_cast<uint8_t *>(blocks.data()), static_cast<uint32_t>(bloom_filter_data_size));
	return ConstantExcluded(constant, blocks, schema, hash_strategy);
}

} // namespace parquet_v2
} // namespace duckdb
