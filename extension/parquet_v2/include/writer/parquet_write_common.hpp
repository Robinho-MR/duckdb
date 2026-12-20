//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/parquet_write_common.hpp
//
// What the Parquet writer shares: the engine's vocabulary the writer of the C++ extension is written in (string_t,
// hugeint_t, NumericCast, MemoryStream, ...) rebuilt on the stable C++ API, the memory the writer allocates through,
// and the rows a column writer is handed.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"
#include "parquet_types.h"
#include "xxhash64.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <unordered_set>

namespace duckdb {
namespace parquet_v2 {
namespace writer {

using std::lock_guard;
using std::map;
using std::mutex;
using std::nullopt;
using std::optional;
using std::pair;
using std::unique_lock;
using std::unordered_map;
using std::unordered_set;

template <class T>
using unsafe_vector = std::vector<T>;
template <class T>
using reference = std::reference_wrapper<T>;
using hash_t = uint64_t;

using cxx::date_t;
using cxx::dtime_ns_t;
using cxx::dtime_t;
using cxx::dtime_tz_t;
using cxx::interval_t;
using cxx::list_entry_t;
using cxx::timestamp_t;

//===--------------------------------------------------------------------===//
// Exceptions
//===--------------------------------------------------------------------===//
#define PARQUET_WRITER_EXCEPTION(NAME)                                                                                 \
	class NAME : public cxx::NAME {                                                                                    \
	public:                                                                                                            \
		explicit NAME(const string &message) : cxx::NAME(message) {                                                    \
		}                                                                                                              \
		template <class... ARGS>                                                                                       \
		explicit NAME(const char *format, const ARGS &...args) : cxx::NAME(Format(format, args...)) {                  \
		}                                                                                                              \
	}

PARQUET_WRITER_EXCEPTION(InternalException);
PARQUET_WRITER_EXCEPTION(InvalidInputException);
PARQUET_WRITER_EXCEPTION(IOException);
PARQUET_WRITER_EXCEPTION(NotImplementedException);
PARQUET_WRITER_EXCEPTION(BinderException);
PARQUET_WRITER_EXCEPTION(OutOfRangeException);
PARQUET_WRITER_EXCEPTION(ConversionException);

#undef PARQUET_WRITER_EXCEPTION

//===--------------------------------------------------------------------===//
// Numbers and pointers
//===--------------------------------------------------------------------===//
template <class SRC>
data_ptr_t data_ptr_cast(SRC *src) { // NOLINT: match the engine's naming
	return reinterpret_cast<data_ptr_t>(src);
}
template <class SRC>
const_data_ptr_t const_data_ptr_cast(const SRC *src) { // NOLINT
	return reinterpret_cast<const_data_ptr_t>(src);
}
template <class SRC>
char *char_ptr_cast(SRC *src) { // NOLINT
	return reinterpret_cast<char *>(src);
}
template <class SRC>
const char *const_char_ptr_cast(const SRC *src) { // NOLINT
	return reinterpret_cast<const char *>(src);
}

template <class T>
void Store(const T &value, data_ptr_t ptr) {
	std::memcpy(ptr, &value, sizeof(T));
}

template <class T>
T MinValue(T a, T b) {
	return a < b ? a : b;
}
template <class T>
T MaxValue(T a, T b) {
	return a > b ? a : b;
}

inline idx_t NextPowerOfTwo(idx_t v) {
	idx_t result = 1;
	while (result < v) {
		result <<= 1;
	}
	return result;
}
inline bool IsPowerOfTwo(idx_t v) {
	return v != 0 && (v & (v - 1)) == 0;
}

template <class TO, class FROM>
bool CanCastNumeric(FROM value) {
	if constexpr (std::is_integral<TO>::value && std::is_integral<FROM>::value) {
		if constexpr (std::is_signed<FROM>::value) {
			if (value < 0) {
				return std::is_signed<TO>::value &&
				       static_cast<int64_t>(value) >= static_cast<int64_t>(std::numeric_limits<TO>::min());
			}
		}
		return static_cast<uint64_t>(value) <= static_cast<uint64_t>(std::numeric_limits<TO>::max());
	} else {
		return true;
	}
}

//! A cast that fails on loss of information, as the engine's NumericCast
template <class TO, class FROM>
TO NumericCast(FROM value) {
	if (!CanCastNumeric<TO>(value)) {
		throw InternalException("Information loss on integer cast");
	}
	return static_cast<TO>(value);
}
template <class TO, class FROM>
TO UnsafeNumericCast(FROM value) {
	return static_cast<TO>(value);
}
template <class TO, class FROM>
TO LossyNumericCast(FROM value) {
	return static_cast<TO>(value);
}

//! A value that is either set or not
class optional_idx { // NOLINT: match the engine's naming
	static constexpr idx_t INVALID_INDEX = static_cast<idx_t>(-1);

public:
	optional_idx() = default;
	optional_idx(idx_t index) : index(index) { // NOLINT: allow implicit conversion
	}
	bool IsValid() const {
		return index != INVALID_INDEX;
	}
	idx_t GetIndex() const {
		D_ASSERT(IsValid());
		return index;
	}

private:
	idx_t index = INVALID_INDEX;
};

//! A nullable pointer
template <class T>
class optional_ptr { // NOLINT: match the engine's naming
public:
	optional_ptr() = default;
	optional_ptr(T *ptr) : ptr(ptr) { // NOLINT: allow implicit conversion
	}
	optional_ptr(T &ref) : ptr(&ref) { // NOLINT: allow implicit conversion
	}
	template <class U, typename std::enable_if<std::is_convertible<U *, T *>::value, int>::type = 0>
	optional_ptr(const optional_ptr<U> &other) : ptr(other.get()) { // NOLINT: allow implicit conversion
	}
	explicit operator bool() const {
		return ptr != nullptr;
	}
	T &operator*() const {
		D_ASSERT(ptr);
		return *ptr;
	}
	T *operator->() const {
		D_ASSERT(ptr);
		return ptr;
	}
	T *get() const { // NOLINT: match the engine's naming
		return ptr;
	}

private:
	T *ptr = nullptr;
};

//! The engine's float_na_equal/double_na_equal: a floating point value for which NaN equals NaN
template <class T>
struct na_equal { // NOLINT: match the engine's naming
	na_equal() : val(0) {
	}
	na_equal(T val) : val(val) { // NOLINT: allow implicit conversion
	}
	operator T() const { // NOLINT: allow implicit conversion
		return val;
	}
	bool operator==(const na_equal &other) const {
		return val == other.val || (std::isnan(val) && std::isnan(other.val));
	}
	bool operator!=(const na_equal &other) const {
		return !(*this == other);
	}
	T val;
};
using float_na_equal = na_equal<float>;
using double_na_equal = na_equal<double>;

template <class T>
struct NumericLimits {
	static constexpr T Minimum() {
		return std::numeric_limits<T>::lowest();
	}
	static constexpr T Maximum() {
		return std::numeric_limits<T>::max();
	}
	static constexpr bool IsSigned() {
		return std::is_signed<T>::value;
	}
};
template <class T>
struct NumericLimits<na_equal<T>> : public NumericLimits<T> {};

//! A 128-bit integer, with the layout of the engine's
struct hugeint_t { // NOLINT: match the engine's naming
	uint64_t lower;
	int64_t upper;
};
struct uhugeint_t { // NOLINT: match the engine's naming
	uint64_t lower;
	uint64_t upper;
};

template <class T, typename std::enable_if<std::is_same<T, hugeint_t>::value || std::is_same<T, uhugeint_t>::value,
                                           int>::type = 0>
inline bool operator==(const T &a, const T &b) {
	return a.lower == b.lower && a.upper == b.upper;
}
template <class T, typename std::enable_if<std::is_same<T, hugeint_t>::value || std::is_same<T, uhugeint_t>::value,
                                           int>::type = 0>
inline bool operator!=(const T &a, const T &b) {
	return !(a == b);
}
template <class T, typename std::enable_if<std::is_same<T, hugeint_t>::value || std::is_same<T, uhugeint_t>::value,
                                           int>::type = 0>
inline bool operator<(const T &a, const T &b) {
	return a.upper < b.upper || (a.upper == b.upper && a.lower < b.lower);
}
template <class T, typename std::enable_if<std::is_same<T, hugeint_t>::value || std::is_same<T, uhugeint_t>::value,
                                           int>::type = 0>
inline bool operator>(const T &a, const T &b) {
	return b < a;
}

//! A string as the engine's string_t: a view of bytes, inlined up to 12 bytes, with the layout of the vectors'
struct string_t : public cxx::blob_t { // NOLINT: match the engine's naming
	string_t() = default;
	string_t(const cxx::blob_t &blob) : cxx::blob_t(blob) { // NOLINT: allow implicit conversion
	}
	string_t(const char *data, uint32_t size) : cxx::blob_t(data, size) {
	}
	string_t(const char *data) // NOLINT: allow implicit conversion
	    : cxx::blob_t(data, static_cast<uint32_t>(std::strlen(data))) {
	}
	explicit string_t(const string &str) : cxx::blob_t(str.data(), static_cast<uint32_t>(str.size())) {
	}

	const char *GetData() const {
		return data();
	}
	idx_t GetSize() const {
		return size();
	}
	bool IsInlined() const {
		return is_inlined();
	}
	string GetString() const {
		return string(data(), size());
	}
	const char *GetPointer() const {
		return value.pointer.ptr;
	}
	void SetPointer(char *ptr) {
		value.pointer.ptr = ptr;
	}
};
static_assert(sizeof(string_t) == sizeof(cxx::blob_t), "string_t has the layout of the vectors' strings");

inline bool operator==(const string_t &a, const string_t &b) {
	return a.GetSize() == b.GetSize() && std::memcmp(a.GetData(), b.GetData(), a.GetSize()) == 0;
}
inline bool operator!=(const string_t &a, const string_t &b) {
	return !(a == b);
}
inline bool operator<(const string_t &a, const string_t &b) {
	const auto common = MinValue<idx_t>(a.GetSize(), b.GetSize());
	const auto cmp = std::memcmp(a.GetData(), b.GetData(), common);
	return cmp < 0 || (cmp == 0 && a.GetSize() < b.GetSize());
}
inline bool operator>(const string_t &a, const string_t &b) {
	return b < a;
}

struct LessThan {
	template <class T>
	static bool Operation(const T &left, const T &right) {
		return left < right;
	}
};
struct GreaterThan {
	template <class T>
	static bool Operation(const T &left, const T &right) {
		return right < left;
	}
};

//! Hashes for the dictionaries: only placement in memory depends on them
inline hash_t MixHash(uint64_t x) {
	x ^= x >> 32;
	x *= 0xd6e8feb86659fd93ULL;
	x ^= x >> 32;
	x *= 0xd6e8feb86659fd93ULL;
	x ^= x >> 32;
	return x;
}
inline hash_t HashBytes(const void *data, idx_t size) {
	return XXHash64::Hash(data, size, 0);
}
template <class T>
hash_t Hash(const T &value) {
	if constexpr (std::is_arithmetic<T>::value && sizeof(T) <= sizeof(uint64_t)) {
		uint64_t bits = 0;
		std::memcpy(&bits, &value, sizeof(T));
		return MixHash(bits);
	} else {
		return HashBytes(&value, sizeof(T));
	}
}
template <class T>
hash_t Hash(const na_equal<T> &value) {
	return std::isnan(value.val) ? Hash<T>(std::numeric_limits<T>::quiet_NaN()) : Hash<T>(value.val);
}
inline hash_t Hash(const string_t &value) {
	return HashBytes(value.GetData(), value.GetSize());
}

//! An interval with its days and micros carried into months and days, as the engine compares intervals
inline void NormalizeInterval(const interval_t &input, int64_t &months, int64_t &days, int64_t &micros) {
	constexpr int64_t MICROS_PER_DAY = 86400000000LL;
	constexpr int64_t DAYS_PER_MONTH = 30;
	micros = input.micros;
	int64_t carry_days = micros / MICROS_PER_DAY;
	micros -= carry_days * MICROS_PER_DAY;
	if (micros < 0) {
		--carry_days;
		micros += MICROS_PER_DAY;
	}
	days = input.days;
	days += carry_days;
	int64_t carry_months = days / DAYS_PER_MONTH;
	days -= carry_months * DAYS_PER_MONTH;
	if (days < 0) {
		--carry_months;
		days += DAYS_PER_MONTH;
	}
	months = input.months;
	months += carry_months;
}
//! Intervals are equal when they are after normalizing, as INTERVAL 1 MONTH and INTERVAL 30 DAY are
inline bool operator==(const interval_t &a, const interval_t &b) {
	if (a.months == b.months && a.days == b.days && a.micros == b.micros) {
		return true;
	}
	int64_t a_months, a_days, a_micros, b_months, b_days, b_micros;
	NormalizeInterval(a, a_months, a_days, a_micros);
	NormalizeInterval(b, b_months, b_days, b_micros);
	return a_months == b_months && a_days == b_days && a_micros == b_micros;
}
inline bool operator!=(const interval_t &a, const interval_t &b) {
	return !(a == b);
}
inline hash_t Hash(const interval_t &value) {
	int64_t normalized[3];
	NormalizeInterval(value, normalized[0], normalized[1], normalized[2]);
	return HashBytes(normalized, sizeof(normalized));
}
inline bool operator==(const dtime_tz_t &a, const dtime_tz_t &b) {
	return a.GetBits() == b.GetBits();
}
inline bool operator!=(const dtime_tz_t &a, const dtime_tz_t &b) {
	return a.GetBits() != b.GetBits();
}

//===--------------------------------------------------------------------===//
// Memory
//===--------------------------------------------------------------------===//
//! The context of the callback running on this thread, which the writer allocates and compresses with. Set for the
//! duration of every copy callback
class WriterCallbackScope {
public:
	explicit WriterCallbackScope(Context &context);
	~WriterCallbackScope();
	WriterCallbackScope(const WriterCallbackScope &) = delete;
	WriterCallbackScope &operator=(const WriterCallbackScope &) = delete;

	//! The context of the current callback, or nullptr outside of one
	static Context *Current();

private:
	Context *previous;
};

//! The plain allocations of the writer, reserved against memory_limit with one reservation
class ReservationAccount {
public:
	void Grow(idx_t bytes);
	void Shrink(idx_t bytes);

private:
	mutex lock;
	idx_t total = 0;
	unique_ptr<cxx::MemoryReservation> reservation;
};

//! An allocation of the writer: below MANAGED_SIZE_THRESHOLD a plain allocation reserved through an account, from
//! there a buffer-managed block. Either counts against memory_limit
class AllocatedData {
public:
	AllocatedData() = default;
	AllocatedData(AllocatedData &&other) noexcept;
	AllocatedData &operator=(AllocatedData &&other) noexcept;
	AllocatedData(const AllocatedData &) = delete;
	AllocatedData &operator=(const AllocatedData &) = delete;
	~AllocatedData();

	data_ptr_t get() const { // NOLINT: match the engine's naming
		return pointer;
	}
	idx_t GetSize() const {
		return size;
	}
	bool IsSet() const {
		return pointer != nullptr;
	}
	void Reset();

private:
	friend class Allocator;
	data_ptr_t pointer = nullptr;
	idx_t size = 0;
	unique_ptr<uint8_t[]> heap;
	std::shared_ptr<ReservationAccount> account;
	unique_ptr<cxx::BufferBlock> block;
	unique_ptr<cxx::BufferPin> pin;
};

//! What the writer allocates its buffers with
class Allocator {
public:
	//! Below this size a block costs more than its accounting is worth: such buffers are reserved allocations
	static constexpr idx_t MANAGED_SIZE_THRESHOLD = 131072;

	Allocator() : account(std::make_shared<ReservationAccount>()) {
	}

	AllocatedData Allocate(idx_t size);

private:
	std::shared_ptr<ReservationAccount> account;
};

//===--------------------------------------------------------------------===//
// Streams
//===--------------------------------------------------------------------===//
class WriteStream {
public:
	virtual ~WriteStream() = default;
	virtual void WriteData(const_data_ptr_t buffer, idx_t write_size) = 0;

	template <class T>
	void Write(T element) {
		WriteData(const_data_ptr_cast(&element), sizeof(T));
	}
};

//! A stream into memory: owned and growing, or over a fixed buffer it does not own
class MemoryStream : public WriteStream {
public:
	static constexpr idx_t DEFAULT_INITIAL_CAPACITY = 512;

	explicit MemoryStream(Allocator &allocator, idx_t capacity = DEFAULT_INITIAL_CAPACITY);
	MemoryStream(data_ptr_t buffer, idx_t capacity);
	MemoryStream(MemoryStream &&other) noexcept;
	MemoryStream &operator=(MemoryStream &&other) noexcept;

	void WriteData(const_data_ptr_t buffer, idx_t write_size) override;

	data_ptr_t GetData() const {
		return data;
	}
	idx_t GetPosition() const {
		return position;
	}
	idx_t GetCapacity() const {
		return capacity;
	}
	void SetPosition(idx_t new_position) {
		D_ASSERT(new_position <= capacity);
		position = new_position;
	}
	void Rewind() {
		position = 0;
	}

private:
	optional_ptr<Allocator> allocator;
	AllocatedData owned;
	data_ptr_t data = nullptr;
	idx_t position = 0;
	idx_t capacity = 0;
};

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
//! The physical layout of a DECIMAL
enum class PhysicalType : uint8_t { INT16, INT32, INT64, INT128, VARCHAR, OTHER };

//! A copyable LogicalType, as the engine's
class LogicalType {
public:
	LogicalType() = default;
	LogicalType(const cxx::LogicalType &type) // NOLINT: allow implicit conversion
	    : type(std::make_shared<cxx::LogicalType>(type.Copy())) {
	}
	LogicalTypeId id() const { // NOLINT: match the engine's naming
		return type->GetTypeId();
	}
	//! The physical type of a DECIMAL
	PhysicalType InternalType() const;
	string ToString() const {
		return type->ToText();
	}
	const cxx::LogicalType &Get() const {
		return *type;
	}

private:
	std::shared_ptr<cxx::LogicalType> type;
};

//! The children of a nested type, named as the Parquet schema names them
vector<pair<string, LogicalType>> GetNamedChildTypes(Factory &factory, const LogicalType &type);

//===--------------------------------------------------------------------===//
// Column input
//===--------------------------------------------------------------------===//
//! The rows a column writer is handed: `count` rows of a vector, row i at row `rows[i]` of the vector (or row i when
//! there are no rows). Nested vectors are flat; the rows of their children are derived from theirs
class ColumnInput {
public:
	ColumnInput(const cxx::Vector &vector, idx_t count, const idx_t *rows = nullptr);

	const cxx::Vector &vector;
	cxx::VectorView view;
	const idx_t *rows;
	idx_t count;

	//! The element of the vector's data row i reads
	idx_t Element(idx_t i) const {
		return view.SelAt(rows ? rows[i] : i);
	}
	bool RowIsValid(idx_t i) const {
		return view.RowIsValid(Element(i));
	}
	bool CannotHaveNull() const {
		return view.validity == nullptr;
	}
	template <class T>
	const T &Value(idx_t i) const {
		return reinterpret_cast<const T *>(view.data)[Element(i)];
	}
	//! The data, when row i reads element i
	template <class T>
	const T *ContiguousData() const {
		return rows || view.sel ? nullptr : reinterpret_cast<const T *>(view.data);
	}
};

//! Makes a nested vector flat, so that its rows are its children's rows
void FlattenNested(const cxx::Vector &vector);

//! The input of a child of a nested input, which owns the child vector and the rows of the child it reads
class ChildColumnInput {
public:
	ChildColumnInput(cxx::Vector child, idx_t count, std::vector<idx_t> rows, bool has_rows);
	ChildColumnInput(const ChildColumnInput &) = delete;
	ChildColumnInput &operator=(const ChildColumnInput &) = delete;

	const ColumnInput &Get() const {
		return *input;
	}

	//! A member of a STRUCT (or TUPLE or UNION): the rows of the struct
	static unique_ptr<ChildColumnInput> StructChild(const ColumnInput &input, idx_t child_idx);
	//! The elements of a LIST (or MAP): the elements of its valid rows, in order
	static unique_ptr<ChildColumnInput> ListChild(const ColumnInput &input);
	//! The elements of an ARRAY: every row has array_size of them, NULL rows included
	static unique_ptr<ChildColumnInput> ArrayChild(const ColumnInput &input, idx_t array_size);

private:
	cxx::Vector vector;
	std::vector<idx_t> rows;
	unique_ptr<ColumnInput> input;
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
