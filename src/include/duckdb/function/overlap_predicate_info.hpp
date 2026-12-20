//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/overlap_predicate_info.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/shared_ptr.hpp"

namespace duckdb {

class ScalarFunction;

//! Declares a scalar function an overlap predicate: f(a, b, ...) = TRUE implies that box(a) intersects box(b) widened
//! on every side by the value of the expand argument. A join on such a predicate is planned as an overlap join.
struct OverlapPredicateInfo {
	//! box(key) -> STRUCT(min_1, ..., min_k, max_1, ..., max_k) of FLOAT or DOUBLE. A NULL box matches nothing.
	//! Looked up by name in the schema of the predicate, unless the function itself is given.
	Identifier box_function_name;
	shared_ptr<const ScalarFunction> box_function;
	//! The argument the boxes are widened by, which must be a constant non-negative number. Invalid: none.
	optional_idx expand_argument;
	//! filter(key, box) -> BOOLEAN, true for every key whose box intersects the given box: an INNER or RIGHT join
	//! pushes it with the box around its build side into the scans of the probe side, as an optional filter. Looked up
	//! by name in the schema of the predicate, unless the function itself is given. Unset: the join pushes no filter.
	Identifier filter_function_name;
	shared_ptr<const ScalarFunction> filter_function;
};

} // namespace duckdb
