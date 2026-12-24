//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_v2_common.hpp
//
// What every part of the parquet extension shares: the vocabulary types, error formatting and the small engine-free
// helpers. The extension depends on nothing but the stable C++ API (duckdb_cpp.hpp), Thrift, the codecs in
// third_party and the standard library.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef D_ASSERT
#define D_ASSERT(condition) assert(condition)
#endif

namespace duckdb {
namespace parquet_v2 {

//===--------------------------------------------------------------------===//
// Vocabulary
//===--------------------------------------------------------------------===//
using cxx::idx_t;
using std::string;
using std::string_view;
using std::unique_ptr;
using std::vector;

using cxx::blob_t;
using cxx::Context;
using cxx::Extension;
using cxx::Factory;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::Value;
using cxx::varchar_t;

using data_t = uint8_t;
using data_ptr_t = data_t *;
using const_data_ptr_t = const data_t *;

constexpr idx_t STANDARD_VECTOR_SIZE = 2048;

template <class T, class... ARGS>
unique_ptr<T> make_uniq(ARGS &&...args) { // NOLINT: match the engine's naming
	return unique_ptr<T>(new T(std::forward<ARGS>(args)...));
}

//! Reads a T from unaligned memory
template <class T>
T Load(const_data_ptr_t ptr) {
	T result;
	std::memcpy(&result, ptr, sizeof(T));
	return result;
}

//===--------------------------------------------------------------------===//
// Formatting
//===--------------------------------------------------------------------===//
//! printf-style formatting that also accepts std::string arguments, for the engine's error messages
inline const char *FormatArgument(const std::string &value) {
	return value.c_str();
}
template <class T>
inline T FormatArgument(const T &value) {
	return value;
}

template <class... ARGS>
string Format(const char *format, const ARGS &...args) {
	if constexpr (sizeof...(ARGS) == 0) {
		return format;
	} else {
		const auto size = std::snprintf(nullptr, 0, format, FormatArgument(args)...);
		if (size <= 0) {
			return format;
		}
		string result(static_cast<size_t>(size) + 1, '\0');
		std::snprintf(&result[0], result.size(), format, FormatArgument(args)...);
		result.resize(static_cast<size_t>(size));
		return result;
	}
}

//! Throws an exception of type EXCEPTION with a formatted message
template <class EXCEPTION, class... ARGS>
[[noreturn]] void Throw(const char *format, const ARGS &...args) {
	throw EXCEPTION(Format(format, args...));
}

//! The error codes of the C API (duckdb_v2.h) for kinds of errors the C++ API has no exception class for
enum class ErrorCode : int {
	QUERY_PARSER = 5001,
	DATABASE_SERIALIZATION = 6007,
};

//! A "Parser Error: ..."
class ParserException : public cxx::Exception {
public:
	explicit ParserException(const string &message)
	    : cxx::Exception(static_cast<int>(ErrorCode::QUERY_PARSER), message, message) {
	}
};

//! A "Serialization Error: ..."
class SerializationException : public cxx::Exception {
public:
	explicit SerializationException(const string &message)
	    : cxx::Exception(static_cast<int>(ErrorCode::DATABASE_SERIALIZATION), message, message) {
	}
};

//===--------------------------------------------------------------------===//
// Strings
//===--------------------------------------------------------------------===//
struct StringUtil {
	static string Lower(string str) {
		for (auto &c : str) {
			if (c >= 'A' && c <= 'Z') {
				c = static_cast<char>(c - 'A' + 'a');
			}
		}
		return str;
	}

	static bool EndsWith(const string &str, const string &suffix) {
		return str.size() >= suffix.size() && str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
	}

	static bool StartsWith(const string &str, const string &prefix) {
		return str.size() >= prefix.size() && str.compare(0, prefix.size(), prefix) == 0;
	}

	static bool Contains(const string &str, const string &needle) {
		return str.find(needle) != string::npos;
	}

	static bool CIEquals(const string &a, const string &b) {
		return Lower(a) == Lower(b);
	}

	template <class LIST, class F>
	static string Join(const LIST &list, const string &separator, F &&to_string) {
		string result;
		bool first = true;
		for (auto &entry : list) {
			if (!first) {
				result += separator;
			}
			first = false;
			result += to_string(entry);
		}
		return result;
	}

	static string Join(const vector<string> &list, const string &separator) {
		return Join(list, separator, [](const string &entry) { return entry; });
	}
};

//! Whether none of the bytes has the high bit set, so that any string made of them is valid UTF-8
bool BytesAreASCII(const uint8_t *data, idx_t length);
//! Whether a string is valid UTF-8, as the engine checks VARCHAR values
bool StringIsValidUTF8(const char *str, idx_t length);
inline bool StringIsValidUTF8(const string &str) {
	return StringIsValidUTF8(str.data(), str.size());
}

//! A name from the file as text: a corrupt file can hold any bytes, so the ones that are not ASCII are masked when
//! the name is not valid UTF-8
inline string MaskInvalidUTF8(string name) {
	if (!StringIsValidUTF8(name)) {
		for (auto &c : name) {
			if (static_cast<uint8_t>(c) >= 0x80) {
				c = '?';
			}
		}
	}
	return name;
}

//! A blob rendered as text the way the engine casts a BLOB to VARCHAR: printable ASCII as-is, other bytes as \xAB
string BlobToString(const string &blob);

//! Whether a path has glob characters
inline bool HasGlob(const string &str) {
	return str.find_first_of("*?[") != string::npos;
}

} // namespace parquet_v2
} // namespace duckdb
