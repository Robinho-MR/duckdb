#include "parquet_statistics.hpp"

#include "parquet_crypto.hpp"

#include "xxhash64.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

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
// Column statistics
//===--------------------------------------------------------------------===//
ParquetStatsBounds ParquetStatsBounds::FromStatistics(const duckdb_parquet::Statistics &statistics) {
	ParquetStatsBounds result;
	if (statistics.__isset.min_value) {
		result.min_value = string(statistics.min_value);
	}
	if (statistics.__isset.max_value) {
		result.max_value = string(statistics.max_value);
	}
	if (statistics.__isset.min) {
		result.min = string(statistics.min);
	}
	if (statistics.__isset.max) {
		result.max = string(statistics.max);
	}
	result.is_min_value_exact = statistics.__isset.is_min_value_exact && statistics.is_min_value_exact;
	result.is_max_value_exact = statistics.__isset.is_max_value_exact && statistics.is_max_value_exact;
	if (statistics.__isset.null_count) {
		result.null_count = statistics.null_count;
	}
	if (statistics.__isset.nan_count) {
		result.nan_count = statistics.nan_count;
	}
	return result;
}

//! The deprecated min/max fields are bounds under a signed comparison of the bytes. For BYTE_ARRAY and
//! FIXED_LEN_BYTE_ARRAY columns that is not the order of the values, so these bounds can only be used when equal
static bool CanUseDeprecatedMinMax(const ParquetColumnSchema &schema, const ParquetStatsBounds &bounds) {
	if (schema.parquet_type != ParquetType::BYTE_ARRAY && schema.parquet_type != ParquetType::FIXED_LEN_BYTE_ARRAY) {
		return true;
	}
	return bounds.min && bounds.max && *bounds.min == *bounds.max;
}

//! A statistics value as a value of the column type, nothing when it is NULL or does not convert
static std::optional<Value> ConvertBound(Factory &factory, const ParquetColumnSchema &schema, const string &stats) {
	auto value = ConvertStatsValue(factory, schema, stats);
	if (!value) {
		return std::nullopt;
	}
	try {
		return value->Cast(factory, schema.GetType());
	} catch (std::exception &) {
		return std::nullopt;
	}
}

//! The bound of a column: the bound, or the deprecated bound where it can be used
static const std::optional<string> &PickBound(const std::optional<string> &bound,
                                              const std::optional<string> &deprecated, bool use_deprecated) {
	static const std::optional<string> NONE;
	if (bound) {
		return bound;
	}
	return use_deprecated ? deprecated : NONE;
}

static void AddNumericBounds(Factory &factory, const ParquetColumnSchema &schema, const ParquetStatsBounds &bounds,
                             bool with_max, StatsFields &result) {
	const bool use_deprecated = CanUseDeprecatedMinMax(schema, bounds);
	auto &min = PickBound(bounds.min_value, bounds.min, use_deprecated);
	if (min) {
		if (auto value = ConvertBound(factory, schema, *min)) {
			result.emplace_back("min", std::move(*value));
		}
	}
	if (!with_max) {
		return;
	}
	auto &max = PickBound(bounds.max_value, bounds.max, use_deprecated);
	if (max) {
		if (auto value = ConvertBound(factory, schema, *max)) {
			result.emplace_back("max", std::move(*value));
		}
	}
}

static Value NaNValue(Factory &factory, const ParquetColumnSchema &schema) {
	if (schema.TypeId() == LogicalTypeId::FLOAT) {
		return Value::Create(factory, std::numeric_limits<float>::quiet_NaN());
	}
	return Value::Create(factory, std::numeric_limits<double>::quiet_NaN());
}

bool StatsCanHaveNaN(const ParquetStatsBounds &bounds, bool can_have_nan) {
	if (bounds.nan_count) {
		return *bounds.nan_count != 0;
	}
	return can_have_nan;
}

//! Exact string bounds have to be valid, as they may be emitted; truncated ones can be cut within a character
static bool StringBoundIsValid(const string &bound, bool is_varchar, bool exact) {
	return !exact || !is_varchar || StringIsValidUTF8(bound);
}

static const std::optional<string> &PickStringBound(const std::optional<string> &bound,
                                                    const std::optional<string> &deprecated, bool use_deprecated,
                                                    bool is_varchar, bool exact) {
	static const std::optional<string> NONE;
	if (bound && StringBoundIsValid(*bound, is_varchar, exact)) {
		return bound;
	}
	if (use_deprecated && deprecated && StringBoundIsValid(*deprecated, is_varchar, exact)) {
		return deprecated;
	}
	return NONE;
}

StatsFields TransformParquetStatistics(Factory &factory, const ParquetColumnSchema &schema,
                                       const ParquetStatsBounds &bounds, const ParquetOptions &options,
                                       bool can_have_nan, const duckdb_parquet::ColumnChunk *column_chunk) {
	StatsFields result;
	// INT96 has no defined sort order: unless the file declares INT96_TIMESTAMP_ORDER, its statistics bound the
	// values by byte comparison, so they are ignored
	if (schema.parquet_type == ParquetType::INT96) {
		return result;
	}
	switch (schema.TypeId()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::UUID:
		AddNumericBounds(factory, schema, bounds, true, result);
		break;
	case LogicalTypeId::DECIMAL:
		// a decimal wider than 38 digits is a BIGNUM blob, whose bounds are not described
		if (DecimalStorageSize(schema.GetType().GetDecimalWidth()) != 0) {
			AddNumericBounds(factory, schema, bounds, true, result);
		}
		break;
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		const bool all_nan = column_chunk && bounds.nan_count && bounds.null_count && *bounds.nan_count > 0 &&
		                     *bounds.nan_count == column_chunk->meta_data.num_values - *bounds.null_count;
		if (all_nan) {
			result.emplace_back("min", NaNValue(factory, schema));
			result.emplace_back("max", NaNValue(factory, schema));
			break;
		}
		if (StatsCanHaveNaN(bounds, can_have_nan)) {
			// NaN compares above every value and is left out of the bounds: there is no upper bound but NaN
			AddNumericBounds(factory, schema, bounds, false, result);
			result.emplace_back("max", NaNValue(factory, schema));
			break;
		}
		AddNumericBounds(factory, schema, bounds, true, result);
		break;
	}
	case LogicalTypeId::BLOB:
	case LogicalTypeId::VARCHAR: {
		const bool is_varchar = schema.TypeId() == LogicalTypeId::VARCHAR;
		// JSON is validated but never repaired, so its bounds hold
		const bool is_json = is_varchar && schema.GetType().GetName() == "JSON";
		if (is_varchar && !is_json && options.utf8_validation != ParquetUtf8Validation::STRICT_UTF8) {
			// a repaired value can lie below the minimum or above the maximum of the stored bytes
			break;
		}
		const bool use_deprecated = CanUseDeprecatedMinMax(schema, bounds);
		auto &min =
		    PickStringBound(bounds.min_value, bounds.min, use_deprecated, is_varchar, bounds.is_min_value_exact);
		auto &max =
		    PickStringBound(bounds.max_value, bounds.max, use_deprecated, is_varchar, bounds.is_max_value_exact);
		// the bounds are taken as the bytes they are, and are truncated prefixes unless the file says otherwise
		if (min) {
			result.emplace_back("min", Value::Create(factory, blob_t(*min)));
			if (bounds.is_min_value_exact) {
				result.emplace_back("min_exact", Value::Create(factory, true));
			}
		}
		if (max) {
			result.emplace_back("max", Value::Create(factory, blob_t(*max)));
			if (bounds.is_max_value_exact) {
				result.emplace_back("max_exact", Value::Create(factory, true));
			}
		}
		break;
	}
	default:
		break;
	}
	return result;
}

static void ValidateNullCount(const ParquetColumnSchema &schema, const duckdb_parquet::ColumnChunk &column) {
	if (schema.max_define != 0 || !column.__isset.meta_data || !column.meta_data.__isset.statistics) {
		return;
	}
	auto &statistics = column.meta_data.statistics;
	if (!statistics.__isset.null_count || statistics.null_count <= 0) {
		return;
	}
	// the column has no definition levels, so its values cannot be NULL
	Throw<cxx::DataCorruptionException>("Parquet metadata is corrupt. Column \"%s\" cannot hold NULL values but its "
	                                    "statistics count %lld NULL values",
	                                    schema.name, static_cast<long long>(statistics.null_count));
}

//! The checks the C++ reader makes on the metadata of a column chunk before trusting its statistics
static void ValidateColumnMetadata(const ParquetColumnSchema &schema, const duckdb_parquet::ColumnChunk &column,
                                   int64_t row_group_num_rows) {
	if (row_group_num_rows < 0) {
		Throw<cxx::InvalidInputException>("Parquet metadata is corrupt. Row group has invalid number of rows (%lld)",
		                                  static_cast<long long>(row_group_num_rows));
	}
	if (!column.__isset.meta_data) {
		return;
	}
	auto &metadata = column.meta_data;
	if (metadata.data_page_offset < 0 || metadata.dictionary_page_offset < 0 || metadata.index_page_offset < 0 ||
	    metadata.total_compressed_size < 0) {
		Throw<cxx::DataCorruptionException>("Parquet metadata is corrupt. Column chunk has a negative offset or size");
	}
	if (metadata.num_values < 0) {
		Throw<cxx::DataCorruptionException>("Parquet metadata is corrupt. Column has invalid number of values (%lld)",
		                                    static_cast<long long>(metadata.num_values));
	}
	if (schema.max_repeat == 0 && metadata.num_values != row_group_num_rows) {
		Throw<cxx::DataCorruptionException>(
		    "Parquet metadata is corrupt. Column has %lld values but row group has %lld rows",
		    static_cast<long long>(metadata.num_values), static_cast<long long>(row_group_num_rows));
	}
}

static Value StatsStruct(Factory &factory, StatsFields fields) {
	return Value::CreateStruct(factory, fields);
}

//===--------------------------------------------------------------------===//
// GEOMETRY statistics
//===--------------------------------------------------------------------===//
//! The name stats() gives a WKB geometry type code, nothing for a code outside the geometry types
static std::optional<string> GeometryTypeName(int32_t wkb_type) {
	static constexpr const char *GEOMETRY_NAMES[] = {
	    "point", "linestring", "polygon", "multipoint", "multilinestring", "multipolygon", "geometrycollection"};
	static constexpr const char *VERTEX_SUFFIXES[] = {"", "_z", "_m", "_zm"};
	const auto vertex_idx = wkb_type / 1000;
	const auto geometry_idx = wkb_type % 1000;
	if (vertex_idx < 0 || vertex_idx > 3 || geometry_idx < 1 || geometry_idx > 7) {
		return std::nullopt;
	}
	return string(GEOMETRY_NAMES[geometry_idx - 1]) + VERTEX_SUFFIXES[vertex_idx];
}

//! The extent and types of the geospatial statistics of a chunk, as the C++ reader takes them
static void AddGeometryStats(Factory &factory, bool is_geography, const duckdb_parquet::GeospatialStatistics &stats,
                             StatsFields &result) {
	if (stats.__isset.bbox) {
		auto &bbox = stats.bbox;
		StatsFields extent;
		// a box whose X wraps across the antimeridian is valid only for GEOGRAPHY, whose X must lie in [-180, 180]
		const bool valid_x =
		    is_geography ? bbox.xmin >= -180.0 && bbox.xmin <= 180.0 && bbox.xmax >= -180.0 && bbox.xmax <= 180.0
		                 : bbox.xmin <= bbox.xmax;
		auto add_range = [&](const char *min_name, const char *max_name, double min, double max) {
			extent.emplace_back(min_name, Value::Create(factory, min));
			extent.emplace_back(max_name, Value::Create(factory, max));
		};
		if (valid_x) {
			add_range("x_min", "x_max", bbox.xmin, bbox.xmax);
		}
		if (bbox.ymin <= bbox.ymax) {
			add_range("y_min", "y_max", bbox.ymin, bbox.ymax);
		}
		if (bbox.__isset.zmin && bbox.__isset.zmax && bbox.zmin <= bbox.zmax) {
			add_range("z_min", "z_max", bbox.zmin, bbox.zmax);
		}
		if (bbox.__isset.mmin && bbox.__isset.mmax && bbox.mmin <= bbox.mmax) {
			add_range("m_min", "m_max", bbox.mmin, bbox.mmax);
		}
		if (!extent.empty()) {
			result.emplace_back("extent", Value::CreateStruct(factory, extent));
		}
	}
	// types that are set but empty still mean any type
	if (stats.__isset.geospatial_types && !stats.geospatial_types.empty()) {
		vector<Value> types;
		for (auto &wkb_type : stats.geospatial_types) {
			auto name = GeometryTypeName(wkb_type);
			if (!name) {
				throw cxx::DataCorruptionException("Invalid geometry type in Parquet file");
			}
			types.push_back(Value::Create(factory, varchar_t(*name)));
		}
		result.emplace_back("types", Value::CreateList(factory, types));
	}
}

static std::optional<RowGroupColumnStats> GetGeometryStats(Factory &factory, const ParquetColumnSchema &schema,
                                                           const duckdb_parquet::RowGroup &row_group) {
	auto &blob = schema.children[0];
	if (blob.column_index >= row_group.columns.size()) {
		return std::nullopt;
	}
	auto &column_chunk = row_group.columns[blob.column_index];
	ValidateColumnMetadata(blob, column_chunk, row_group.num_rows);
	if (!column_chunk.__isset.meta_data) {
		return std::nullopt;
	}
	auto &metadata = column_chunk.meta_data;
	const bool is_geography = schema.TypeId() == LogicalTypeId::GEOGRAPHY;
	// as the C++ reader: GEOGRAPHY statistics count only alongside the regular ones
	const bool has_geo_stats =
	    !is_geography && metadata.__isset.geospatial_statistics && metadata.geospatial_statistics.__isset.bbox;
	if (!metadata.__isset.statistics && !has_geo_stats) {
		return std::nullopt;
	}
	ValidateNullCount(blob, column_chunk);
	auto bounds = ParquetStatsBounds::FromStatistics(metadata.statistics);
	if (bounds.null_count && *bounds.null_count == metadata.num_values) {
		StatsFields fields;
		fields.emplace_back("has_null", Value::Create(factory, *bounds.null_count > 0));
		fields.emplace_back("has_no_null", Value::Create(factory, false));
		return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), true};
	}
	StatsFields fields;
	if (metadata.__isset.geospatial_statistics) {
		AddGeometryStats(factory, is_geography, metadata.geospatial_statistics, fields);
	}
	if (bounds.null_count && *bounds.null_count == 0) {
		fields.emplace_back("has_null", Value::Create(factory, false));
	}
	return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), false};
}

//===--------------------------------------------------------------------===//
// VARIANT statistics
//===--------------------------------------------------------------------===//
//! The value and typed_value columns of a group of a shredded VARIANT
struct VariantShreddedGroup {
	const ParquetColumnSchema &value;
	const ParquetColumnSchema &typed_value;
};

static std::optional<VariantShreddedGroup> GetShreddedGroup(const ParquetColumnSchema &group) {
	const ParquetColumnSchema *value = nullptr;
	const ParquetColumnSchema *typed_value = nullptr;
	for (auto &child : group.children) {
		if (child.name == "value") {
			value = &child;
		} else if (child.name == "typed_value") {
			typed_value = &child;
		}
	}
	if (!value || !typed_value || !value->children.empty()) {
		return std::nullopt;
	}
	return VariantShreddedGroup {*value, *typed_value};
}

//! The chunk of a leaf column, if it has statistics
static const duckdb_parquet::ColumnChunk *GetLeafChunk(const ParquetColumnSchema &leaf,
                                                       const duckdb_parquet::RowGroup &row_group) {
	if (!leaf.children.empty() || leaf.column_index >= row_group.columns.size()) {
		return nullptr;
	}
	auto &chunk = row_group.columns[leaf.column_index];
	if (!chunk.__isset.meta_data || !chunk.meta_data.__isset.statistics) {
		return nullptr;
	}
	return &chunk;
}

//! Whether no value of a group falls back to the generic layout, as the C++ reader decides it from the statistics
//! of its value column (all NULL, or only VARIANT NULLs) and of a primitive typed_value (no NULL)
static bool IsFullyShredded(const VariantShreddedGroup &group, const duckdb_parquet::RowGroup &row_group) {
	if (group.typed_value.children.empty()) {
		auto typed_chunk = GetLeafChunk(group.typed_value, row_group);
		if (typed_chunk) {
			auto typed_bounds = ParquetStatsBounds::FromStatistics(typed_chunk->meta_data.statistics);
			if (typed_bounds.null_count && *typed_bounds.null_count == 0) {
				return true;
			}
		}
	}
	auto value_chunk = GetLeafChunk(group.value, row_group);
	if (!value_chunk) {
		return false;
	}
	auto bounds = ParquetStatsBounds::FromStatistics(value_chunk->meta_data.statistics);
	if (bounds.null_count && *bounds.null_count == value_chunk->meta_data.num_values) {
		return true;
	}
	const bool use_deprecated = CanUseDeprecatedMinMax(group.value, bounds);
	auto &min = PickStringBound(bounds.min_value, bounds.min, use_deprecated, false, bounds.is_min_value_exact);
	auto &max = PickStringBound(bounds.max_value, bounds.max, use_deprecated, false, bounds.is_max_value_exact);
	auto is_variant_null = [](const std::optional<string> &bound) {
		return bound && bound->size() == 1 && (*bound)[0] == '\0';
	};
	return is_variant_null(min) && is_variant_null(max);
}

//! The renderings of a layout node in the fully and the partially shredded tree of stats()
struct ShreddedTrees {
	std::optional<Value> fully;
	std::optional<Value> partially;
};

//! Renders a group of the shredded layout as VariantStats::SetFromStruct reads it: a group is in the fully shredded
//! tree when it and the groups above it are fully shredded, otherwise in the partially shredded one. A fully shredded
//! LIST or OBJECT with partially shredded children is in both trees, where a NULL child of the fully shredded one is
//! described by the partially shredded one.
static ShreddedTrees RenderShreddedGroup(Factory &factory, const VariantShreddedGroup &group,
                                         const duckdb_parquet::RowGroup &row_group, const ParquetOptions &options,
                                         bool parent_fully = true) {
	const bool fully = parent_fully && IsFullyShredded(group, row_group);
	ShreddedTrees result;
	auto null_value = [&]() {
		return Value::CreateNull(factory, factory.CreateType(LogicalTypeId::VARCHAR));
	};
	auto &typed_value = group.typed_value;
	switch (typed_value.TypeId()) {
	case LogicalTypeId::LIST: {
		auto element = GetShreddedGroup(typed_value.children[0]);
		if (!element) {
			return result;
		}
		auto child = RenderShreddedGroup(factory, *element, row_group, options, fully);
		if (!child.fully && !child.partially) {
			return result;
		}
		auto list = [&](std::optional<Value> &child_value) {
			StatsFields fields;
			fields.emplace_back("child_stats", child_value ? std::move(*child_value) : null_value());
			return StatsStruct(factory, std::move(fields));
		};
		if (fully) {
			result.fully = list(child.fully);
		}
		if (child.partially) {
			result.partially = list(child.partially);
		}
		return result;
	}
	case LogicalTypeId::STRUCT: {
		vector<const ParquetColumnSchema *> fields;
		for (auto &field : typed_value.children) {
			fields.push_back(&field);
		}
		std::sort(fields.begin(), fields.end(),
		          [](const ParquetColumnSchema *a, const ParquetColumnSchema *b) { return a->name < b->name; });
		StatsFields fully_fields;
		StatsFields partially_fields;
		for (auto field : fields) {
			auto field_group = GetShreddedGroup(*field);
			if (!field_group) {
				continue;
			}
			auto child = RenderShreddedGroup(factory, *field_group, row_group, options, fully);
			if (child.fully) {
				fully_fields.emplace_back(field->name, std::move(*child.fully));
			} else if (fully && child.partially) {
				fully_fields.emplace_back(field->name, null_value());
			}
			if (child.partially) {
				partially_fields.emplace_back(field->name, std::move(*child.partially));
			}
		}
		if (!fully_fields.empty()) {
			result.fully = Value::CreateStruct(factory, fully_fields);
		}
		if (!partially_fields.empty()) {
			result.partially = Value::CreateStruct(factory, partially_fields);
		}
		return result;
	}
	default:
		break;
	}
	StatsFields stats;
	stats.emplace_back("type", Value::Create(factory, varchar_t(typed_value.GetType().ToText())));
	if (auto leaf = GetRowGroupColumnStats(factory, typed_value, row_group, options)) {
		stats.emplace_back("stats", std::move(leaf->value));
	} else {
		StatsFields unknown;
		unknown.emplace_back("has_null", Value::Create(factory, true));
		unknown.emplace_back("has_no_null", Value::Create(factory, true));
		stats.emplace_back("stats", StatsStruct(factory, std::move(unknown)));
	}
	(fully ? result.fully : result.partially) = StatsStruct(factory, std::move(stats));
	return result;
}

//! Checks that every group below a typed_value has its value and typed_value columns, as the C++ reader requires to
//! describe the shredding at all
static bool HasShreddedLayout(const ParquetColumnSchema &typed_value) {
	switch (typed_value.TypeId()) {
	case LogicalTypeId::LIST: {
		auto element = GetShreddedGroup(typed_value.children[0]);
		return element && HasShreddedLayout(element->typed_value);
	}
	case LogicalTypeId::STRUCT:
		for (auto &field : typed_value.children) {
			auto group = GetShreddedGroup(field);
			if (!group || !HasShreddedLayout(group->typed_value)) {
				return false;
			}
		}
		return true;
	default:
		return typed_value.children.empty();
	}
}

static std::optional<RowGroupColumnStats> GetVariantStats(Factory &factory, const ParquetColumnSchema &schema,
                                                          const duckdb_parquet::RowGroup &row_group,
                                                          const ParquetOptions &options) {
	if (schema.children.size() != 3 || schema.children[0].name != "metadata" || schema.children[1].name != "value") {
		return std::nullopt;
	}
	auto group = GetShreddedGroup(schema);
	if (!group || !HasShreddedLayout(group->typed_value)) {
		return std::nullopt;
	}
	StatsFields fields;
	fields.emplace_back("shredding_state", Value::Create(factory, varchar_t("SHREDDED")));
	auto trees = RenderShreddedGroup(factory, *group, row_group, options);
	if (trees.fully) {
		fields.emplace_back("fully_shredded", std::move(*trees.fully));
	}
	if (trees.partially) {
		fields.emplace_back("partially_shredded", std::move(*trees.partially));
	}
	return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), false};
}

std::optional<RowGroupColumnStats> GetRowGroupColumnStats(Factory &factory, const ParquetColumnSchema &schema,
                                                          const duckdb_parquet::RowGroup &row_group,
                                                          const ParquetOptions &options) {
	if (schema.schema_type == ParquetColumnSchemaType::GEOMETRY) {
		return GetGeometryStats(factory, schema, row_group);
	}
	if (schema.schema_type == ParquetColumnSchemaType::VARIANT) {
		return GetVariantStats(factory, schema, row_group, options);
	}
	auto type_id = schema.TypeId();
	if (type_id == LogicalTypeId::ARRAY || schema.schema_type != ParquetColumnSchemaType::COLUMN) {
		return std::nullopt;
	}
	if (type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::MAP) {
		StatsFields fields;
		if (auto child = GetRowGroupColumnStats(factory, schema.children[0], row_group, options)) {
			fields.emplace_back("child_stats", std::move(child->value));
		}
		return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), false};
	}
	if (type_id == LogicalTypeId::STRUCT) {
		auto &type = schema.GetType();
		StatsFields children;
		for (idx_t i = 0; i < schema.children.size(); i++) {
			if (auto child = GetRowGroupColumnStats(factory, schema.children[i], row_group, options)) {
				children.emplace_back(type.GetStructChildName(i), std::move(child->value));
			}
		}
		StatsFields fields;
		if (!children.empty()) {
			fields.emplace_back("child_stats", StatsStruct(factory, std::move(children)));
		}
		return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), false};
	}
	if (!schema.children.empty() || schema.column_index >= row_group.columns.size()) {
		return std::nullopt;
	}
	auto &column_chunk = row_group.columns[schema.column_index];
	ValidateColumnMetadata(schema, column_chunk, row_group.num_rows);
	if (!column_chunk.__isset.meta_data || !column_chunk.meta_data.__isset.statistics) {
		return std::nullopt;
	}
	ValidateNullCount(schema, column_chunk);
	auto &metadata = column_chunk.meta_data;
	auto bounds = ParquetStatsBounds::FromStatistics(metadata.statistics);
	if (bounds.null_count && *bounds.null_count == metadata.num_values) {
		// only NULLs, or no values at all
		StatsFields fields;
		fields.emplace_back("has_null", Value::Create(factory, *bounds.null_count > 0));
		fields.emplace_back("has_no_null", Value::Create(factory, false));
		return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), true};
	}
	auto fields = TransformParquetStatistics(factory, schema, bounds, options, options.can_have_nan, &column_chunk);
	if (bounds.null_count && *bounds.null_count == 0) {
		fields.emplace_back("has_null", Value::Create(factory, false));
	}
	return RowGroupColumnStats {StatsStruct(factory, std::move(fields)), false};
}

cxx::Stats ToStats(Factory &factory, const ParquetColumnSchema &schema, const RowGroupColumnStats &stats) {
	auto result = cxx::Stats::Create(factory, schema.GetType());
	result.SetValue(stats.value);
	return result;
}

const cxx::Stats *GetRowGroupStats(Factory &factory, const ParquetFile &file, const ParquetColumnSchema &schema,
                                   idx_t row_group_idx, const ParquetOptions &options,
                                   std::optional<cxx::Stats> &storage) {
	auto &row_group = file.GetFileMetadata().row_groups[row_group_idx];
	auto convert = [&]() -> std::optional<cxx::Stats> {
		if (auto stats = GetRowGroupColumnStats(factory, schema, row_group, options)) {
			return ToStats(factory, schema, *stats);
		}
		return std::nullopt;
	};
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN || !schema.children.empty()) {
		// nested and VARIANT statistics read more of the options: they are converted for each use
		storage = convert();
		return storage ? &*storage : nullptr;
	}
	// the conversion of a leaf column chunk only depends on how strings are validated and on can_have_nan
	const auto option_key =
	    static_cast<uint8_t>(static_cast<uint8_t>(options.utf8_validation) * 2 + (options.can_have_nan ? 1 : 0));
	auto &cached = file.GetRowGroupStatsCache().Get(row_group_idx, schema.column_index, option_key, convert);
	return cached ? &*cached : nullptr;
}

std::optional<FloatDomainStats> GetRowGroupFloatDomainStats(Factory &factory, const ParquetColumnSchema &schema,
                                                            const duckdb_parquet::RowGroup &row_group,
                                                            const ParquetOptions &options) {
	const auto type_id = schema.TypeId();
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN || !schema.children.empty() ||
	    (type_id != LogicalTypeId::FLOAT && type_id != LogicalTypeId::DOUBLE) ||
	    schema.column_index >= row_group.columns.size()) {
		return std::nullopt;
	}
	auto &column_chunk = row_group.columns[schema.column_index];
	if (!column_chunk.__isset.meta_data || !column_chunk.meta_data.__isset.statistics) {
		return std::nullopt;
	}
	auto &statistics = column_chunk.meta_data.statistics;
	if (!statistics.__isset.min_value || !statistics.__isset.max_value) {
		return std::nullopt;
	}
	auto bounds = ParquetStatsBounds::FromStatistics(statistics);
	const auto num_values = column_chunk.meta_data.num_values;
	if (!StatsCanHaveNaN(bounds, options.can_have_nan) || (bounds.null_count && *bounds.null_count == num_values) ||
	    (bounds.nan_count && bounds.null_count && *bounds.nan_count == num_values - *bounds.null_count)) {
		return std::nullopt;
	}
	StatsFields bound_fields;
	AddNumericBounds(factory, schema, bounds, true, bound_fields);
	if (bound_fields.size() != 2) {
		return std::nullopt;
	}
	StatsFields nan_fields;
	nan_fields.emplace_back("min", NaNValue(factory, schema));
	nan_fields.emplace_back("max", NaNValue(factory, schema));
	FloatDomainStats result {cxx::Stats::Create(factory, schema.GetType()),
	                         cxx::Stats::Create(factory, schema.GetType())};
	result.bounds.SetValue(StatsStruct(factory, std::move(bound_fields)));
	result.nan.SetValue(StatsStruct(factory, std::move(nan_fields)));
	return result;
}

//===--------------------------------------------------------------------===//
// File statistics of numeric columns
//===--------------------------------------------------------------------===//
//! How the bounds of a numeric leaf column are compared without converting them, when converting them keeps their
//! order: the value is the stored one, or a scale of it, and a bound out of the range of the column type is left to
//! the general path
enum class NumericBoundKind : uint8_t { NONE, INT32, INT64, UINT32, UINT64, FLOAT, DOUBLE };

static NumericBoundKind GetNumericBoundKind(const ParquetColumnSchema &schema) {
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN || !schema.children.empty() ||
	    schema.parquet_type == ParquetType::INT96) {
		return NumericBoundKind::NONE;
	}
	switch (schema.TypeId()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::DATE:
		return NumericBoundKind::INT32;
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		// a timestamp converts to its unit by a scale, which keeps the order of the stored values
		return NumericBoundKind::INT64;
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return NumericBoundKind::UINT32;
	case LogicalTypeId::UBIGINT:
		return NumericBoundKind::UINT64;
	case LogicalTypeId::FLOAT:
		return schema.type_info == ParquetExtraTypeInfo::FLOAT16 ? NumericBoundKind::NONE : NumericBoundKind::FLOAT;
	case LogicalTypeId::DOUBLE:
		return NumericBoundKind::DOUBLE;
	case LogicalTypeId::DECIMAL:
		if (DecimalStorageSize(schema.GetType().GetDecimalWidth()) == 0) {
			return NumericBoundKind::NONE;
		}
		if (schema.type_info == ParquetExtraTypeInfo::DECIMAL_INT32) {
			return NumericBoundKind::INT32;
		}
		return schema.type_info == ParquetExtraTypeInfo::DECIMAL_INT64 ? NumericBoundKind::INT64
		                                                               : NumericBoundKind::NONE;
	default:
		return NumericBoundKind::NONE;
	}
}

//! Whether a stored integer lies in the range of a narrower column type
static bool NumericBoundFitsType(LogicalTypeId type_id, double value) {
	switch (type_id) {
	case LogicalTypeId::TINYINT:
		return value >= std::numeric_limits<int8_t>::min() && value <= std::numeric_limits<int8_t>::max();
	case LogicalTypeId::SMALLINT:
		return value >= std::numeric_limits<int16_t>::min() && value <= std::numeric_limits<int16_t>::max();
	case LogicalTypeId::UTINYINT:
		return value <= std::numeric_limits<uint8_t>::max();
	case LogicalTypeId::USMALLINT:
		return value <= std::numeric_limits<uint16_t>::max();
	default:
		return true;
	}
}

//! A bound as the value it converts to, when the conversion keeps it: nothing when it would be dropped or would throw
template <class T>
static std::optional<T> LoadNumericBound(const ParquetColumnSchema &schema, const string &bound) {
	if (bound.size() != sizeof(T)) {
		return std::nullopt;
	}
	auto value = Load<T>(reinterpret_cast<const_data_ptr_t>(bound.data()));
	if (std::is_floating_point<T>::value && !std::isfinite(static_cast<double>(value))) {
		return std::nullopt;
	}
	if (!NumericBoundFitsType(schema.TypeId(), static_cast<double>(value))) {
		// the cast to the column type would drop the bound
		return std::nullopt;
	}
	if (schema.TypeId() == LogicalTypeId::DECIMAL) {
		auto &type = schema.GetType();
		if (!DecimalIntegerToString(static_cast<int64_t>(value), type.GetDecimalWidth(), type.GetDecimalScale())) {
			return std::nullopt;
		}
	}
	return value;
}

//! The statistics of every row group merged, from the row groups with the smallest minimum and the largest maximum: the
//! bounds of the others lie between theirs
static std::optional<std::optional<cxx::Stats>> MergeFileStatsOf(Factory &factory, const ParquetColumnSchema &schema,
                                                                 const FileMetaData &metadata,
                                                                 const ParquetOptions &options, idx_t min_group,
                                                                 idx_t max_group, bool can_have_null) {
	auto &row_groups = metadata.row_groups;
	auto convert = [&](idx_t g) {
		auto stats = GetRowGroupColumnStats(factory, schema, row_groups[g], options);
		if (!stats || stats->empty) {
			throw cxx::InternalException("Parquet statistics of a row group changed while they were merged");
		}
		return ToStats(factory, schema, *stats);
	};
	// merged in row group order, as the general path merges them
	const auto first = std::min(min_group, max_group);
	const auto second = std::max(min_group, max_group);
	auto result = convert(first);
	if (second != first) {
		result.Merge(convert(second));
	}
	if (can_have_null) {
		result.SetCanHaveNull(true);
	}
	return std::optional<cxx::Stats>(std::move(result));
}

//! What merging the statistics of every row group would give, from the row groups with the smallest minimum and the
//! largest maximum only: nothing when a row group needs the general path (a missing or dropped bound, NaN, min > max)
template <class T>
static std::optional<std::optional<cxx::Stats>>
MergeNumericFileStats(Factory &factory, const ParquetColumnSchema &schema, const FileMetaData &metadata,
                      const ParquetOptions &options) {
	std::optional<idx_t> min_group;
	std::optional<idx_t> max_group;
	T min_value {};
	T max_value {};
	bool can_have_null = false;
	bool has_empty = false;
	auto &row_groups = metadata.row_groups;
	for (idx_t g = 0; g < row_groups.size(); g++) {
		auto &row_group = row_groups[g];
		if (schema.column_index >= row_group.columns.size()) {
			return std::nullopt;
		}
		auto &column_chunk = row_group.columns[schema.column_index];
		ValidateColumnMetadata(schema, column_chunk, row_group.num_rows);
		if (!column_chunk.__isset.meta_data || !column_chunk.meta_data.__isset.statistics) {
			// as the general path: a row group without statistics leaves the file without them
			return std::optional<cxx::Stats>();
		}
		ValidateNullCount(schema, column_chunk);
		auto &chunk_metadata = column_chunk.meta_data;
		auto bounds = ParquetStatsBounds::FromStatistics(chunk_metadata.statistics);
		if (bounds.null_count && *bounds.null_count == chunk_metadata.num_values) {
			// a row group without values: left to the general path
			has_empty = true;
			break;
		}
		if (std::is_floating_point<T>::value && StatsCanHaveNaN(bounds, options.can_have_nan)) {
			return std::nullopt;
		}
		const bool use_deprecated = CanUseDeprecatedMinMax(schema, bounds);
		auto &min = PickBound(bounds.min_value, bounds.min, use_deprecated);
		auto &max = PickBound(bounds.max_value, bounds.max, use_deprecated);
		if (!min || !max) {
			return std::nullopt;
		}
		auto group_min = LoadNumericBound<T>(schema, *min);
		auto group_max = LoadNumericBound<T>(schema, *max);
		if (!group_min || !group_max || *group_max < *group_min) {
			return std::nullopt;
		}
		// a row group states it has no NULL only with a NULL count of 0
		can_have_null = can_have_null || !bounds.null_count || *bounds.null_count != 0;
		// the first row group that holds the bound wins, as the merge keeps the bound it has on a tie
		if (!min_group || *group_min < min_value) {
			min_group = g;
			min_value = *group_min;
		}
		if (!max_group || *group_max > max_value) {
			max_group = g;
			max_value = *group_max;
		}
	}
	if (!min_group || has_empty) {
		return std::nullopt;
	}
	return MergeFileStatsOf(factory, schema, metadata, options, *min_group, *max_group, can_have_null);
}

static std::optional<std::optional<cxx::Stats>> TryMergeNumericFileStats(Factory &factory,
                                                                         const ParquetColumnSchema &schema,
                                                                         const FileMetaData &metadata,
                                                                         const ParquetOptions &options) {
	switch (GetNumericBoundKind(schema)) {
	case NumericBoundKind::INT32:
		return MergeNumericFileStats<int32_t>(factory, schema, metadata, options);
	case NumericBoundKind::INT64:
		return MergeNumericFileStats<int64_t>(factory, schema, metadata, options);
	case NumericBoundKind::UINT32:
		return MergeNumericFileStats<uint32_t>(factory, schema, metadata, options);
	case NumericBoundKind::UINT64:
		return MergeNumericFileStats<uint64_t>(factory, schema, metadata, options);
	case NumericBoundKind::FLOAT:
		return MergeNumericFileStats<float>(factory, schema, metadata, options);
	case NumericBoundKind::DOUBLE:
		return MergeNumericFileStats<double>(factory, schema, metadata, options);
	default:
		return std::nullopt;
	}
}

//! Compares string upper bounds as the engine merges them: a truncated bound stands for its prefix followed by 0xFF
//! bytes without end, as it bounds every extension of the prefix, an exact one for itself. Bounds that compare equal
//! with different bytes or exactness are merged by rules this order does not describe
static int CompareStringMax(const string &bound, bool bound_exact, const string &other, bool other_exact) {
	const auto common = std::min(bound.size(), other.size());
	const auto comparison = common == 0 ? 0 : memcmp(bound.data(), other.data(), common);
	if (comparison != 0) {
		return comparison > 0 ? 1 : -1;
	}
	if (bound.size() == other.size()) {
		if (bound_exact == other_exact) {
			return 0;
		}
		return bound_exact ? -1 : 1;
	}
	const bool bound_shorter = bound.size() < other.size();
	auto &shorter = bound_shorter ? bound : other;
	auto &longer = bound_shorter ? other : bound;
	const bool shorter_exact = bound_shorter ? bound_exact : other_exact;
	const bool longer_exact = bound_shorter ? other_exact : bound_exact;
	// > 0: the shorter bound is above the longer one
	int shorter_vs_longer;
	if (shorter_exact) {
		shorter_vs_longer = -1;
	} else {
		bool rest_all_ff = true;
		for (idx_t i = shorter.size(); i < longer.size(); i++) {
			if (static_cast<uint8_t>(longer[i]) != 0xFF) {
				rest_all_ff = false;
				break;
			}
		}
		shorter_vs_longer = rest_all_ff && !longer_exact ? 0 : 1;
	}
	return bound_shorter ? shorter_vs_longer : -shorter_vs_longer;
}

//! What merging the statistics of every row group of a VARCHAR or BLOB leaf column would give, from the row groups with
//! the smallest minimum and the largest maximum only, the bounds compared as the engine merges them: nothing when a row
//! group needs the general path (a missing or unusable bound, a row group without values)
static std::optional<std::optional<cxx::Stats>> TryMergeStringFileStats(Factory &factory,
                                                                        const ParquetColumnSchema &schema,
                                                                        const FileMetaData &metadata,
                                                                        const ParquetOptions &options) {
	const auto type_id = schema.TypeId();
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN || !schema.children.empty() ||
	    (type_id != LogicalTypeId::VARCHAR && type_id != LogicalTypeId::BLOB)) {
		return std::nullopt;
	}
	const bool is_varchar = type_id == LogicalTypeId::VARCHAR;
	if (is_varchar && schema.GetType().GetName() != "JSON" &&
	    options.utf8_validation != ParquetUtf8Validation::STRICT_UTF8) {
		// the row groups have no bounds then: left to the general path
		return std::nullopt;
	}
	std::optional<idx_t> min_group;
	std::optional<idx_t> max_group;
	string min_value;
	string max_value;
	bool min_exact = false;
	bool max_exact = false;
	bool can_have_null = false;
	auto &row_groups = metadata.row_groups;
	for (idx_t g = 0; g < row_groups.size(); g++) {
		auto &row_group = row_groups[g];
		if (schema.column_index >= row_group.columns.size()) {
			return std::nullopt;
		}
		auto &column_chunk = row_group.columns[schema.column_index];
		ValidateColumnMetadata(schema, column_chunk, row_group.num_rows);
		if (!column_chunk.__isset.meta_data || !column_chunk.meta_data.__isset.statistics) {
			// as the general path: a row group without statistics leaves the file without them
			return std::optional<cxx::Stats>();
		}
		ValidateNullCount(schema, column_chunk);
		auto &chunk_metadata = column_chunk.meta_data;
		auto bounds = ParquetStatsBounds::FromStatistics(chunk_metadata.statistics);
		if (bounds.null_count && *bounds.null_count == chunk_metadata.num_values) {
			// a row group without values: left to the general path
			return std::nullopt;
		}
		const bool use_deprecated = CanUseDeprecatedMinMax(schema, bounds);
		auto &min =
		    PickStringBound(bounds.min_value, bounds.min, use_deprecated, is_varchar, bounds.is_min_value_exact);
		auto &max =
		    PickStringBound(bounds.max_value, bounds.max, use_deprecated, is_varchar, bounds.is_max_value_exact);
		if (!min || !max) {
			return std::nullopt;
		}
		// a row group states it has no NULL only with a NULL count of 0
		can_have_null = can_have_null || !bounds.null_count || *bounds.null_count != 0;
		// the first row group that holds the bound wins, as the merge keeps the bound it has on a tie; a tie of bounds
		// that differ in exactness makes the merged bound truncated: left to the general path
		const auto min_comparison = min_group ? min->compare(min_value) : -1;
		if (min_comparison == 0 && bounds.is_min_value_exact != min_exact) {
			return std::nullopt;
		}
		if (min_comparison < 0) {
			min_group = g;
			min_value = *min;
			min_exact = bounds.is_min_value_exact;
		}
		const auto max_comparison =
		    max_group ? CompareStringMax(*max, bounds.is_max_value_exact, max_value, max_exact) : 1;
		if (max_comparison == 0 && (*max != max_value || bounds.is_max_value_exact != max_exact)) {
			return std::nullopt;
		}
		if (max_comparison > 0) {
			max_group = g;
			max_value = *max;
			max_exact = bounds.is_max_value_exact;
		}
	}
	if (!min_group) {
		return std::nullopt;
	}
	return MergeFileStatsOf(factory, schema, metadata, options, *min_group, *max_group, can_have_null);
}

std::optional<cxx::Stats> GetFileColumnStats(Factory &factory, const ParquetColumnSchema &schema,
                                             const FileMetaData &metadata, const ParquetOptions &options) {
	if (auto merged = TryMergeNumericFileStats(factory, schema, metadata, options)) {
		return std::move(*merged);
	}
	if (auto merged = TryMergeStringFileStats(factory, schema, metadata, options)) {
		return std::move(*merged);
	}
	std::optional<cxx::Stats> result;
	// a row group without values only adds whether NULLs occur, its bounds are not those of any value
	std::optional<cxx::Stats> empty;
	for (auto &row_group : metadata.row_groups) {
		auto stats = GetRowGroupColumnStats(factory, schema, row_group, options);
		if (!stats) {
			return std::nullopt;
		}
		auto &target = stats->empty ? empty : result;
		auto row_group_stats = ToStats(factory, schema, *stats);
		if (!target) {
			target = std::move(row_group_stats);
		} else {
			target->Merge(row_group_stats);
		}
	}
	if (!result) {
		return empty;
	}
	if (empty && empty->CanHaveNull()) {
		result->SetCanHaveNull(true);
	}
	return result;
}

cxx::Stats GetRowNumberStats(Factory &factory, idx_t first_row, idx_t end_row) {
	auto result = cxx::Stats::Create(factory, factory.CreateType(LogicalTypeId::BIGINT));
	StatsFields fields;
	if (end_row > first_row) {
		fields.emplace_back("min", Value::Create(factory, static_cast<int64_t>(first_row)));
		fields.emplace_back("max", Value::Create(factory, static_cast<int64_t>(end_row - 1)));
	} else {
		fields.emplace_back("has_no_null", Value::Create(factory, false));
	}
	fields.emplace_back("has_null", Value::Create(factory, false));
	result.SetValue(StatsStruct(factory, std::move(fields)));
	return result;
}

cxx::Stats GetRowGroupNumberStats(Factory &factory, idx_t row_group) {
	auto result = cxx::Stats::Create(factory, factory.CreateType(LogicalTypeId::UBIGINT));
	StatsFields fields;
	fields.emplace_back("min", Value::Create(factory, static_cast<uint64_t>(row_group)));
	fields.emplace_back("max", Value::Create(factory, static_cast<uint64_t>(row_group)));
	fields.emplace_back("has_null", Value::Create(factory, false));
	result.SetValue(StatsStruct(factory, std::move(fields)));
	return result;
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

std::optional<uint64_t> TryHashNormalizedInterval(const cxx::interval_t &interval) {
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
using BloomBlock = ParquetBloomFilter::Block;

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

std::optional<ParquetBloomFilter> ReadBloomFilter(Context *context, ParquetFile &file,
                                                  const duckdb_parquet::ColumnMetaData &column_meta_data,
                                                  int16_t row_group_ordinal, int16_t column_ordinal,
                                                  const std::shared_ptr<ParquetReadHead> &head) {
	if (!column_meta_data.__isset.bloom_filter_offset || column_meta_data.bloom_filter_offset <= 0) {
		return std::nullopt;
	}
	const bool encrypted = file.GetMetadata().encrypted;
	if (encrypted && (!context || !file.GetOptions().footer_key)) {
		// the bloom filter modules cannot be decrypted
		return std::nullopt;
	}
	auto transport = file.CreateTransport();
	auto file_size = transport->GetSize();
	auto bloom_filter_start = static_cast<idx_t>(column_meta_data.bloom_filter_offset);
	if (bloom_filter_start >= file_size) {
		return std::nullopt;
	}
	idx_t bloom_filter_length = 0;
	if (column_meta_data.__isset.bloom_filter_length) {
		if (column_meta_data.bloom_filter_length <= 0) {
			return std::nullopt;
		}
		bloom_filter_length = static_cast<idx_t>(column_meta_data.bloom_filter_length);
		if (bloom_filter_length > file_size || bloom_filter_start > file_size - bloom_filter_length) {
			return std::nullopt;
		}
		bool from_head = false;
		if (head && context && !encrypted && head->Contains(bloom_filter_start, bloom_filter_length)) {
			// the bloom filters of the row groups are read together: the head is read exactly, without padding
			head->Fetch(file.GetHandle(), file_size, 0);
			auto heads = std::make_shared<ParquetReadHeads>();
			heads->heads.push_back(head);
			from_head = transport->PrefetchFromHeads(*context, heads, bloom_filter_start, bloom_filter_length);
		}
		if (!from_head) {
			transport->Prefetch(bloom_filter_start, bloom_filter_length);
		}
	}
	transport->SetLocation(bloom_filter_start);

	duckdb_parquet::BloomFilterHeader filter_header;
	// an encrypted header and bitset are modules of their own, framed by their length, nonce and tag
	auto read_module = [&](int8_t module_type, idx_t offset, vector<uint8_t> &plaintext) {
		uint8_t length_prefix[ParquetCrypto::LENGTH_BYTES];
		transport->ReadAt(length_prefix, ParquetCrypto::LENGTH_BYTES, offset);
		auto module_size = ParquetCrypto::ModuleSize(length_prefix);
		if (module_size < ParquetCrypto::FRAMING_BYTES || module_size > file_size || offset > file_size - module_size) {
			Throw<cxx::InvalidInputException>("Failed to read file \"%s\": bloom filter module lies outside the file",
			                                  file.GetPath());
		}
		vector<uint8_t> module(module_size);
		transport->ReadAt(module.data(), module_size, offset);
		plaintext.resize(module_size - ParquetCrypto::FRAMING_BYTES);
		auto aad =
		    ParquetCrypto::ModuleAAD(file.GetMetadata().file_aad, module_type, row_group_ordinal, column_ordinal);
		ParquetCrypto::DecryptModule(*context, *file.GetOptions().footer_key, aad, module.data(), plaintext.data(),
		                             plaintext.size());
		return module_size;
	};
	idx_t bloom_filter_data_start;
	if (encrypted) {
		vector<uint8_t> plaintext;
		auto module_size = read_module(ParquetCrypto::BLOOM_FILTER_HEADER, bloom_filter_start, plaintext);
		ReadDecrypted(filter_header, plaintext.data(), plaintext.size());
		bloom_filter_data_start = bloom_filter_start + module_size;
	} else {
		ThriftFileProtocol protocol(transport);
		filter_header.read(&protocol);
		bloom_filter_data_start = transport->GetLocation();
	}
	if (!filter_header.algorithm.__isset.BLOCK || !filter_header.compression.__isset.UNCOMPRESSED ||
	    !filter_header.hash.__isset.XXHASH) {
		return std::nullopt;
	}
	if (filter_header.numBytes <= 0) {
		return std::nullopt;
	}
	auto bloom_filter_data_size = static_cast<idx_t>(filter_header.numBytes);
	if (bloom_filter_data_size % sizeof(ParquetBloomFilter::Block) != 0) {
		return std::nullopt;
	}
	const idx_t on_disk_size =
	    encrypted ? bloom_filter_data_size + ParquetCrypto::FRAMING_BYTES : bloom_filter_data_size;
	if (bloom_filter_data_start < bloom_filter_start || on_disk_size > file_size ||
	    bloom_filter_data_start > file_size - on_disk_size) {
		return std::nullopt;
	}
	if (bloom_filter_length > 0) {
		auto bloom_filter_header_size = bloom_filter_data_start - bloom_filter_start;
		if (bloom_filter_header_size > bloom_filter_length ||
		    on_disk_size != bloom_filter_length - bloom_filter_header_size) {
			return std::nullopt;
		}
	}
	ParquetBloomFilter result;
	result.blocks.resize(bloom_filter_data_size / sizeof(ParquetBloomFilter::Block));
	if (encrypted) {
		vector<uint8_t> plaintext;
		read_module(ParquetCrypto::BLOOM_FILTER_BITSET, bloom_filter_data_start, plaintext);
		if (plaintext.size() != bloom_filter_data_size) {
			return std::nullopt;
		}
		std::memcpy(result.blocks.data(), plaintext.data(), bloom_filter_data_size);
	} else if (auto prefetched = transport->GetPrefetched(bloom_filter_data_start, bloom_filter_data_size)) {
		// the bitset lies in the bytes read with the header
		std::memcpy(result.blocks.data(), prefetched, bloom_filter_data_size);
	} else {
		transport->ReadAt(result.blocks.data(), bloom_filter_data_size, bloom_filter_data_start);
	}
	return result;
}

bool BloomFilterExcludes(const ParquetBloomFilter &bloom_filter, const ParquetColumnSchema &schema,
                         ParquetBloomFilterHashStrategy hash_strategy, const Value &constant) {
	if (constant.IsNull()) {
		return false;
	}
	return ConstantExcluded(constant, bloom_filter.blocks, schema, hash_strategy);
}

bool BloomFilterExcludes(ParquetFile &file, const duckdb_parquet::ColumnMetaData &column_meta_data,
                         const ParquetColumnSchema &schema, ParquetBloomFilterHashStrategy hash_strategy,
                         const Value &constant) {
	if (constant.IsNull()) {
		return false;
	}
	auto bloom_filter = ReadBloomFilter(nullptr, file, column_meta_data, -1, -1);
	return bloom_filter && BloomFilterExcludes(*bloom_filter, schema, hash_strategy, constant);
}

} // namespace parquet_v2
} // namespace duckdb
