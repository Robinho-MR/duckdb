//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/parquet_write_time.hpp
//
// The conversions of temporal values the writer stores: timestamps to microseconds and to Impala's INT96, TIME WITH
// TIME ZONE to UTC microseconds, and intervals to Parquet's 12-byte INTERVAL.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/parquet_write_common.hpp"

namespace duckdb {
namespace parquet_v2 {

//! The hash DuckDB adds to the bloom filters of intervals (normalized-v1), see parquet_statistics.cpp
std::optional<uint64_t> TryHashNormalizedInterval(const cxx::interval_t &interval);

namespace writer {

//! Impala's timestamp: nanoseconds since midnight, then the Julian day
struct Int96 {
	uint32_t value[3];
};

struct ParquetWriteTime {
	static constexpr int64_t MICROS_PER_MSEC = 1000;
	static constexpr int64_t MICROS_PER_SEC = 1000000;
	static constexpr int64_t MICROS_PER_DAY = 86400000000LL;
	static constexpr int64_t NANOS_PER_MICRO = 1000;
	static constexpr int64_t JULIAN_TO_UNIX_EPOCH_DAYS = 2440588LL;
	//! The engine's infinite timestamps
	static constexpr int64_t TIMESTAMP_INFINITY = std::numeric_limits<int64_t>::max();
	static constexpr int64_t TIMESTAMP_NINFINITY = -std::numeric_limits<int64_t>::max();
	static constexpr int32_t DATE_INFINITY = std::numeric_limits<int32_t>::max();

	static bool IsFinite(int64_t value) {
		return value != TIMESTAMP_INFINITY && value != TIMESTAMP_NINFINITY;
	}

	static timestamp_t FromEpochSeconds(int64_t seconds) {
		if (!IsFinite(seconds)) {
			return timestamp_t {seconds};
		}
		int64_t result;
		if (__builtin_mul_overflow(seconds, MICROS_PER_SEC, &result)) {
			throw ConversionException("Could not convert Timestamp(S) to Timestamp(US)");
		}
		return timestamp_t {result};
	}

	static timestamp_t FromEpochMs(int64_t millis) {
		int64_t result;
		if (__builtin_mul_overflow(millis, MICROS_PER_MSEC, &result)) {
			throw ConversionException("Could not convert Timestamp(MS) to Timestamp(US)");
		}
		return timestamp_t {result};
	}

	static timestamp_t FromEpochNanos(int64_t nanos) {
		return timestamp_t {nanos / NANOS_PER_MICRO};
	}

	static Int96 TimestampToImpala(timestamp_t ts) {
		int64_t days;
		int64_t micros_of_day;
		if (ts.micros == TIMESTAMP_INFINITY) {
			days = DATE_INFINITY;
			micros_of_day = 0;
		} else if (ts.micros == TIMESTAMP_NINFINITY) {
			days = -DATE_INFINITY;
			micros_of_day = 0;
		} else {
			days = ts.micros / MICROS_PER_DAY;
			micros_of_day = ts.micros - days * MICROS_PER_DAY;
			if (micros_of_day < 0) {
				days--;
				micros_of_day += MICROS_PER_DAY;
			}
		}
		Int96 result;
		Store<uint64_t>(static_cast<uint64_t>(micros_of_day) * NANOS_PER_MICRO, data_ptr_cast(result.value));
		result.value[2] = static_cast<uint32_t>(days + JULIAN_TO_UNIX_EPOCH_DAYS);
		return result;
	}

	//! The time in UTC, wrapped into the day
	static int64_t NormalizeTimeTZ(const dtime_tz_t &input) {
		int64_t micros = input.GetMicros();
		const int64_t shift = -static_cast<int64_t>(input.GetOffset()) * MICROS_PER_SEC;
		micros += shift - (shift / MICROS_PER_DAY) * MICROS_PER_DAY;
		if (micros >= MICROS_PER_DAY) {
			micros -= MICROS_PER_DAY;
		} else if (micros < 0) {
			micros += MICROS_PER_DAY;
		}
		return micros;
	}

	static void EncodeInterval(const interval_t &interval, data_ptr_t target) {
		auto days = int64_t(interval.days);
		auto micros = interval.micros;
		if (micros / MICROS_PER_MSEC > std::numeric_limits<uint32_t>::max()) {
			// the milliseconds do not fit in 32 bits: move the whole days into the days field
			days += micros / MICROS_PER_DAY;
			micros %= MICROS_PER_DAY;
		}
		Store<uint32_t>(static_cast<uint32_t>(interval.months), target);
		Store<uint32_t>(NumericCast<uint32_t>(days), target + sizeof(uint32_t));
		Store<uint32_t>(NumericCast<uint32_t>(micros / MICROS_PER_MSEC), target + sizeof(uint32_t) * 2);
	}

	static string IntervalToString(const interval_t &interval) {
		auto context = WriterCallbackScope::Current();
		if (!context) {
			return Format("%d months %d days %lld micros", interval.months, interval.days,
			              static_cast<long long>(interval.micros));
		}
		return Value::Create(context->GetFactory(), interval).ToText();
	}
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
