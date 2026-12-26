//===----------------------------------------------------------------------===//
//                         DuckDB
//
// core_functions_v2.hpp
//
// The functions of core_functions written against the stable C++ API. Their
// files include nothing of the engine.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace duckdb {
namespace core_functions_v2 {

//! A vector to read through `GetView`: the vector itself, or for a layout without a read view (compressed or shredded)
//! a FLAT copy the function owns, so that the argument it was passed stays as it is. A LIST is read through its
//! entries, so a DICTIONARY one is copied as well. Without a client context (index keys) there is no factory to copy
//! with, and the vector is flattened in place.
class ReadableVector {
public:
	ReadableVector(cxx::ScalarFunction::ExecInput &input, const cxx::Vector &source) : vector(source) {
		const auto vector_type = source.GetVectorType();
		const bool is_list = source.GetLogicalType().GetTypeId() == cxx::LogicalTypeId::LIST;
		if (vector_type != cxx::VectorType::OTHER && !(is_list && vector_type == cxx::VectorType::DICTIONARY)) {
			return;
		}
		if (!input.HasContext()) {
			source.Flatten();
			return;
		}
		std::vector<cxx::LogicalType> types;
		types.push_back(source.GetLogicalType());
		chunk.emplace(input.GetContext().GetFactory(), types);
		copy.emplace(chunk->GetVector(0));
		copy->CopyFrom(source, nullptr, source.GetSize(), 0);
		vector = *copy;
	}

	ReadableVector(const ReadableVector &) = delete;
	ReadableVector &operator=(const ReadableVector &) = delete;

	const cxx::Vector &Get() const {
		return vector.get();
	}

private:
	std::optional<cxx::DataChunk> chunk;
	std::optional<cxx::Vector> copy;
	std::reference_wrapper<const cxx::Vector> vector;
};

//! Whether a type is or holds a VARIANT, which `cxx::SortKeyEncoder` does not support
bool ContainsVariant(const cxx::LogicalType &type);

//! Appends a comparison key of `value` to `out`, for types without a sort key such as VARIANT. Equal values give equal
//! keys; the stored type of every part is in the key, so values of different types never compare equal. FLOAT and
//! DOUBLE compare as the engine's sort key does: -0.0 equals 0.0 and NaN equals NaN. A NULL is a key of its own. The
//! fields of a VARIANT object compare in key order, so objects that differ only in their field order are equal.
void AppendValueKey(const cxx::Value &value, std::string &out);

//! Appends `value` to `out` in a form `ReadExactValue` builds it back from exactly, e.g. a -0.0 or a NaN in a VARIANT.
//! The type of the value is not stored: it is given to `ReadExactValue`. Throws NotImplementedException naming
//! `function` for a UNION value whose member is a VARIANT, as no API builds a given member of a UNION.
void AppendExactValue(cxx::Factory &factory, const cxx::Value &value, const char *function, std::string &out);

//! Reads a value of `type` that `AppendExactValue` appended, from the front of `bytes`, and drops it from `bytes`
cxx::Value ReadExactValue(cxx::Factory &factory, const cxx::LogicalType &type, std::string_view &bytes);

//! Throws NotImplementedException naming `function` for the types `AppendExactValue` cannot keep exactly: a UNION
//! with repeated member types, as no API builds a given member of a UNION
void CheckExactValueType(const cxx::LogicalType &type, const char *function);

//! list_transform, list_filter and list_reduce, with their aliases
void RegisterListLambdaFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! list_aggregate, with its aliases
void RegisterListAggregateFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! list_distinct and list_unique, with their aliases
void RegisterListDistinctFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! ^@, with its alias starts_with
void RegisterStartsWithFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! histogram_exact
void RegisterHistogramExactFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! histogram(x, bins), registered by RegisterHistogramFunctions
void RegisterBinnedHistogramFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! histogram, both overloads
void RegisterHistogramFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! mode and entropy
void RegisterModeFunctions(cxx::Extension &extension, cxx::Factory &factory);

} // namespace core_functions_v2
} // namespace duckdb
