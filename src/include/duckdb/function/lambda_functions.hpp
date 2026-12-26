//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/lambda_functions.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/execution/expression_executor.hpp"

#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"

namespace duckdb {

struct LambdaFunctionData : public FunctionData {
	DUCKDB_API virtual optional_ptr<const Expression> GetLambdaExpression() const = 0;
	//! Rebuilds the BoundLambdaExpression child from the bind data. Plans serialized before the lambda was
	//! kept in the children do not contain it, so it has to be recovered when they are deserialized.
	//! Returns nullptr if this bind data carries no lambda (e.g. a NULL list argument).
	DUCKDB_API virtual unique_ptr<Expression> RecoverLambdaChild() const = 0;
};

class LambdaFunctions {
public:
	//! The argument index of the lambda in the list functions that take one
	static constexpr idx_t LIST_LAMBDA_INDEX = 1;

	//! Returns the captures of a lambda: the entries of the TUPLE that its argument slot holds
	static vector<Vector> &GetCaptures(Vector &lambda_slot) {
		D_ASSERT(lambda_slot.GetType().id() == LogicalTypeId::TUPLE);
		if (lambda_slot.GetVectorType() != VectorType::FLAT_VECTOR &&
		    lambda_slot.GetVectorType() != VectorType::CONSTANT_VECTOR) {
			lambda_slot.Flatten();
		}
		return StructVector::GetEntries(lambda_slot);
	}
};

} // namespace duckdb
