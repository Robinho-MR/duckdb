#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb::capiv2 {

//! An immutable expression over one input column, BoundReference 0
class CV2BoundExpression {
public:
	CV2BoundExpression(LogicalType input_type_p, unique_ptr<Expression> expression_p)
	    : input_type(std::move(input_type_p)), expression(std::move(expression_p)) {
	}

	LogicalType input_type;
	unique_ptr<Expression> expression;
};

class CV2BoundExpressionExecutor {
public:
	CV2BoundExpressionExecutor(ClientContext &context, const CV2BoundExpression &source)
	    : input_type(source.input_type), expression(source.expression->Copy()), executor(context, *expression) {
	}

	void Execute(const Vector &input, idx_t offset, idx_t count, Vector &result) {
		if (input.GetType() != input_type) {
			throw InvalidInputException("The input vector is of type %s, the expression reads %s",
			                            input.GetType().ToString(), input_type.ToString());
		}
		auto &return_type = expression->GetReturnType();
		if (result.GetType() != return_type) {
			throw InvalidInputException("The result vector is of type %s, the expression returns %s",
			                            result.GetType().ToString(), return_type.ToString());
		}
		if (offset > input.size() || count > input.size() - offset) {
			throw InvalidInputException("The window of %llu rows at row %llu exceeds the input's %llu rows", count,
			                            offset, input.size());
		}
		if (count > STANDARD_VECTOR_SIZE) {
			throw InvalidInputException("The window of %llu rows exceeds the vector size of %llu rows", count,
			                            idx_t(STANDARD_VECTOR_SIZE));
		}
		if (count == 0) {
			return;
		}
		SelectionVector sel(offset, count);
		Vector window(input, sel, count);
		DataChunk chunk;
		chunk.InitializeEmpty({input_type});
		chunk.data[0].Reference(window);
		chunk.SetChildCardinality(count);

		// a fresh vector per call, so that a result handed out earlier is never overwritten
		Vector key(return_type);
		executor.ExecuteExpression(chunk, key);
		result.Reference(key);
	}

private:
	LogicalType input_type;
	unique_ptr<Expression> expression;
	ExpressionExecutor executor;
};

static auto Convert(duckdb_v2_bound_expression_handle expression) -> CV2BoundExpression * {
	return reinterpret_cast<CV2BoundExpression *>(expression);
}
static auto Convert(CV2BoundExpression *expression) -> duckdb_v2_bound_expression_handle {
	return reinterpret_cast<duckdb_v2_bound_expression_handle>(expression);
}
static auto Convert(duckdb_v2_bound_expression_executor_handle executor) -> CV2BoundExpressionExecutor * {
	return reinterpret_cast<CV2BoundExpressionExecutor *>(executor);
}
static auto Convert(CV2BoundExpressionExecutor *executor) -> duckdb_v2_bound_expression_executor_handle {
	return reinterpret_cast<duckdb_v2_bound_expression_executor_handle>(executor);
}

static auto CreateCollationKey(ClientContext &context, const LogicalType &type) -> unique_ptr<CV2BoundExpression> {
	if (TypeVisitor::Contains(type, LogicalTypeId::ANY)) {
		throw InvalidInputException("A collation key needs a concrete type, not %s", type.ToString());
	}
	CheckNoWildcardType(type, "A collation key type");
	unique_ptr<Expression> key = make_uniq<BoundReferenceExpression>(type, 0U);
	ExpressionBinder::PushCollation(context, key, type);
	return make_uniq<CV2BoundExpression>(type, std::move(key));
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_function_bind_create_collation_key(duckdb_v2_function_bind_info_handle info,
                                                             duckdb_v2_logical_type_handle type,
                                                             duckdb_v2_bound_expression_handle *out_expression,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() {
		auto type_ref = Convert(type);
		const auto &key_type = *type_ref;
		auto key = CreateCollationKey(Convert(info)->GetClientContext(), key_type);
		*out_expression = Convert(key.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_copy(duckdb_v2_bound_expression_handle expression,
                                                duckdb_v2_bound_expression_handle *out_expression,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &source = *Convert(expression);
		auto copy = duckdb::make_uniq<CV2BoundExpression>(source.input_type, source.expression->Copy());
		*out_expression = Convert(copy.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_destroy(duckdb_v2_bound_expression_handle *expression) {
	return WithErrorHandler(nullptr, [&]() {
		if (!expression) {
			return;
		}
		if (*expression) {
			delete Convert(*expression);
			*expression = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_get_return_type(duckdb_v2_bound_expression_handle expression,
                                                           duckdb_v2_logical_type_handle *type,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(expression)->expression->GetReturnType()); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_is_equal(duckdb_v2_bound_expression_handle left,
                                                    duckdb_v2_bound_expression_handle right, bool *result,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(left);
	DUCKDB_CHECK_ARG(right);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err, [&]() {
		auto &lhs = *Convert(left);
		auto &rhs = *Convert(right);
		*result = lhs.input_type == rhs.input_type && lhs.expression->Equals(*rhs.expression);
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_create(duckdb_v2_bound_expression_handle expression,
                                                           duckdb_v2_context_handle context,
                                                           duckdb_v2_bound_expression_executor_handle *out_executor,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(out_executor);
	*out_executor = nullptr;
	return WithErrorHandler(err, [&]() {
		auto executor = duckdb::make_uniq<CV2BoundExpressionExecutor>(Convert(context)->context, *Convert(expression));
		*out_executor = Convert(executor.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_execute(duckdb_v2_bound_expression_executor_handle executor,
                                                            duckdb_v2_vector_handle input, idx_t offset, idx_t count,
                                                            duckdb_v2_vector_handle result,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(input);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err,
	                        [&]() { Convert(executor)->Execute(*Convert(input), offset, count, *Convert(result)); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_destroy(duckdb_v2_bound_expression_executor_handle *executor) {
	return WithErrorHandler(nullptr, [&]() {
		if (!executor) {
			return;
		}
		if (*executor) {
			delete Convert(*executor);
			*executor = nullptr;
		}
	});
}
