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

//! list_transform, list_filter and list_reduce, with their aliases
void RegisterListLambdaFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! list_aggregate, with its aliases
void RegisterListAggregateFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! list_distinct and list_unique, with their aliases
void RegisterListDistinctFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! ^@, with its alias starts_with
void RegisterStartsWithFunctions(cxx::Extension &extension, cxx::Factory &factory);

} // namespace core_functions_v2
} // namespace duckdb
