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

namespace duckdb {
namespace core_functions_v2 {

//! list_transform, list_filter and list_reduce, with their aliases
void RegisterListLambdaFunctions(cxx::Extension &extension, cxx::Factory &factory);
//! list_aggregate, with its aliases
void RegisterListAggregateFunctions(cxx::Extension &extension, cxx::Factory &factory);

} // namespace core_functions_v2
} // namespace duckdb
