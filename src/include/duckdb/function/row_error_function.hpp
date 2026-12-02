//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/row_error_function.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/execution/expression_executor_state.hpp"

namespace duckdb {

//! Scalar functions can report errors for individual rows through ExpressionState::ReportRowError instead of throwing.
//! Callers that tolerate errors (e.g. TRY) collect these rows and turn them into NULL, all other callers get the
//! exception thrown. The helpers below do this for binary functions with a fallible operator.
struct RowErrorContext {
	ExpressionState &state;
};

//! OP is a fallible operator: bool Operation(left, right, result&) returns false on error.
//! ERROR_OP provides the exception: static ErrorData Error<LEFT, RIGHT>(left, right).
template <class OP, class ERROR_OP>
struct BinaryRowErrorOperatorWrapper {
	template <class FUNC, class UNUSED_OP, class LEFT_TYPE, class RIGHT_TYPE, class RESULT_TYPE>
	static inline RESULT_TYPE Operation(FUNC &context, LEFT_TYPE left, RIGHT_TYPE right, ValidityMask &mask,
	                                    idx_t idx) {
		RESULT_TYPE result;
		if (!OP::Operation(left, right, result)) {
			context.state.ReportRowError(idx, ERROR_OP::template Error<LEFT_TYPE, RIGHT_TYPE>(left, right));
			mask.SetInvalid(idx);
			return RESULT_TYPE();
		}
		return result;
	}

	static constexpr bool AddsNulls() {
		return true;
	}
};

struct RowErrorFunction {
	template <class TA, class TB, class TR, class OP, class ERROR_OP>
	static void BinaryFunction(DataChunk &input, ExpressionState &state, Vector &result) {
		D_ASSERT(input.ColumnCount() == 2);
		BinaryExecutor::ExecuteWithWrapper<TA, TB, TR, bool, BinaryRowErrorOperatorWrapper<OP, ERROR_OP>>(
		    input.data[0], input.data[1], result, input.size(), RowErrorContext {state});
	}
};

} // namespace duckdb
