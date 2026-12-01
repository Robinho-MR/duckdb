#include "duckdb/common/limits.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {

bool VectorOperations::TryCast(CastFunctionSet &set, GetCastFunctionInput &input, Vector &source, Vector &result,
                               idx_t count, string *error_message, bool strict, const bool nullify_parent) {
	// execute the cast expression "CAST(#0 AS target)" on the source vector
	auto cast_function = set.GetCastFunction(source.GetType(), result.GetType(), input);
	auto cast_expr =
	    BoundCastExpression::Create(make_uniq<BoundReferenceExpression>(source.GetType(), static_cast<storage_t>(0)),
	                                result.GetType(), std::move(cast_function));
	ExpressionExecutor executor(input.TryGetContext(), *cast_expr);
	auto &cast_state = CastLocalState::Get(executor);
	cast_state.SetParameters(error_message, strict, nullify_parent, input.query_location);
	DataChunk chunk;
	chunk.InitializeEmpty({source.GetType()});
	chunk.data[0].Reference(source);
	chunk.SetCardinalityUnsafe(count);
	executor.ExecuteExpression(chunk, result);
	return cast_state.all_converted;
}

bool VectorOperations::DefaultTryCast(Vector &source, Vector &result, idx_t count, string *error_message, bool strict) {
	CastFunctionSet set;
	auto input = GetCastFunctionInput::Default();
	return VectorOperations::TryCast(set, input, source, result, count, error_message, strict);
}

void VectorOperations::DefaultCast(Vector &source, Vector &result, idx_t count, bool strict) {
	VectorOperations::DefaultTryCast(source, result, count, nullptr, strict);
}

bool VectorOperations::TryCast(Context &context, Vector &source, Vector &result, idx_t count, string *error_message,
                               bool strict, const bool nullify_parent) {
	GetCastFunctionInput get_input(context);
	return VectorOperations::TryCast(CastFunctionSet::Get(context), get_input, source, result, count, error_message,
	                                 strict, nullify_parent);
}

void VectorOperations::Cast(Context &context, Vector &source, Vector &result, idx_t count, bool strict) {
	VectorOperations::TryCast(context, source, result, count, nullptr, strict);
}

bool VectorOperations::TryCast(ClientContext &context, Vector &source, Vector &result, idx_t count,
                               string *error_message, bool strict, const bool nullify_parent) {
	return VectorOperations::TryCast(context.GetContext(), source, result, count, error_message, strict,
	                                 nullify_parent);
}

void VectorOperations::Cast(ClientContext &context, Vector &source, Vector &result, idx_t count, bool strict) {
	VectorOperations::TryCast(context, source, result, count, nullptr, strict);
}

} // namespace duckdb
