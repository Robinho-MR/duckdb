#include "duckdb/common/limits.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/function/scalar_function.hpp"

namespace duckdb {

bool VectorOperations::TryCast(CastFunctionSet &set, GetCastFunctionInput &input, Vector &source, Vector &result,
                               idx_t count, string *error_message, bool strict, const bool nullify_parent) {
	auto cast_function = set.GetCastFunction(source.GetType(), result.GetType(), input);
	CastExecutor executor(input.TryGetContext(), std::move(cast_function), source.GetType(), result.GetType());
	return executor.Cast(source, result, count, error_message, strict, nullify_parent, input.query_location);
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
