#include "test_capi_v2.hpp"

#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 lambda tests: scalar functions that take a lambda at a LAMBDA parameter, set the types of its parameters from a
// lambda callback, read it while binding, and run it on their own vectors, with the captures it reads from the query.
//
// Callbacks avoid Catch assertions, as a REQUIRE would throw through the C callback boundary. They latch what they
// observe into file-scope statics, which the test asserts on after the query.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

//! How a function reads the rows of its lambda's parameters and captures
enum class LxRows { IDENTITY, IN_ORDER, REVERSED };

struct LxState {
	//! The first call that failed unexpectedly
	std::string failure;
	idx_t lambda_calls = 0;
	//! Calls of the lambda callback that saw the return type of the body
	idx_t body_known_calls = 0;
	//! Calls of the lambda callback that read the return type of the body while it was unknown
	idx_t body_unknown_calls = 0;

	DUCKDB_V2_ERROR set_out_of_range_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR set_any_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR arg_out_of_range_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR bind_not_lambda_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR init_not_lambda_rc = DUCKDB_V2_ERROR_NONE;
	std::string arg_types;
	std::string parameter_types;

	bool probed = false;
	DUCKDB_V2_ERROR window_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wrong_count_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wrong_type_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR missing_captures_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR row_out_of_range_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR too_many_rows_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR zero_rows_rc = DUCKDB_V2_ERROR_API;
	//! A run on fewer rows than the vectors hold: the sizes of the vectors after it, and the last row of its result
	idx_t probe_count = 0;
	idx_t fewer_x_size = 0;
	idx_t fewer_captures_size = 0;
	idx_t fewer_result_size = 0;
	std::string fewer_last;

	void Fail(const std::string &what) {
		if (failure.empty()) {
			failure = what;
		}
	}
};

LxState lx;

//! The init data: the executor of the lambda, and how many parameters it reads
struct LxInitData {
	duckdb_v2_bound_expression_executor_handle executor = nullptr;
	idx_t parameter_count = 0;
};

void LxDestroyInitData(void *data) {
	auto init_data = static_cast<LxInitData *>(data);
	duckdb_v2_bound_expression_executor_destroy(&init_data->executor);
	delete init_data;
}

duckdb_v2_logical_type_handle LxMakeType(duckdb_v2_factory_handle factory, DUCKDB_V2_LOGICAL_TYPE_ID id,
                                         duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle type = nullptr;
	duckdb_v2_factory_create_type_from_id(factory, id, nullptr, nullptr, nullptr, 0, &type, err);
	return type;
}

std::string LxTypeText(duckdb_v2_logical_type_handle type) {
	auto text = Render(type);
	duckdb_v2_logical_type_destroy(&type);
	return text;
}

//----------------------------------------------------------------------------------------------------------------------
// lx_call(x, lambda v[, i]): the lambda applied to x, v of the type of x and i the 1-based row number
//----------------------------------------------------------------------------------------------------------------------

void LxCallLambda(duckdb_v2_scalar_function_lambda_info_handle info, duckdb_v2_context_handle context,
                  duckdb_v2_error_info_handle *err) {
	lx.lambda_calls++;
	idx_t parameter_count = 0;
	idx_t arg_count = 0;
	if (duckdb_v2_scalar_function_lambda_get_parameter_count(info, &parameter_count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_lambda_get_arg_count(info, &arg_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (parameter_count > 2) {
		SetErrorInfo(err, DUCKDB_V2_ERROR_INPUT_INVALID, "lx_call takes a lambda with one or two parameters");
		return;
	}
	std::string arg_types;
	for (idx_t i = 0; i < arg_count; i++) {
		duckdb_v2_logical_type_handle type = nullptr;
		if (duckdb_v2_scalar_function_lambda_get_arg_type(info, i, &type, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		arg_types += (i ? "," : "") + LxTypeText(type);
	}
	lx.arg_types = arg_types;

	duckdb_v2_logical_type_handle no_type = nullptr;
	lx.arg_out_of_range_rc = duckdb_v2_scalar_function_lambda_get_arg_type(info, arg_count, &no_type, nullptr);

	duckdb_v2_logical_type_handle x_type = nullptr;
	if (duckdb_v2_scalar_function_lambda_get_arg_type(info, 0, &x_type, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_scalar_function_lambda_set_parameter_type(info, 0, x_type, err);
	lx.set_out_of_range_rc =
	    duckdb_v2_scalar_function_lambda_set_parameter_type(info, parameter_count, x_type, nullptr);
	duckdb_v2_logical_type_destroy(&x_type);

	void *user_data = nullptr;
	if (duckdb_v2_scalar_function_lambda_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    user_data != &lx) {
		lx.Fail("the lambda callback did not get the user data");
	}
	if (parameter_count == 2) {
		duckdb_v2_factory_handle factory = nullptr;
		if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto bigint = LxMakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, err);
		auto any = LxMakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY, err);
		lx.set_any_rc = duckdb_v2_scalar_function_lambda_set_parameter_type(info, 1, any, nullptr);
		duckdb_v2_scalar_function_lambda_set_parameter_type(info, 1, bigint, err);
		duckdb_v2_logical_type_destroy(&bigint);
		duckdb_v2_logical_type_destroy(&any);
	}
}

// The call returns what the body returns
void LxCallResolveTypes(duckdb_v2_function_bind_info_handle info,
                        duckdb_v2_scalar_function_resolve_types_info_handle result, duckdb_v2_context_handle,
                        duckdb_v2_error_info_handle *err) {
	duckdb_v2_bound_expression_handle no_lambda = nullptr;
	lx.bind_not_lambda_rc = duckdb_v2_function_bind_get_lambda(info, 0, &no_lambda, nullptr);
	duckdb_v2_bound_expression_handle lambda = nullptr;
	if (duckdb_v2_function_bind_get_lambda(info, 1, &lambda, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	idx_t parameter_count = 0;
	duckdb_v2_bound_expression_get_parameter_count(lambda, &parameter_count, err);
	std::string parameter_types;
	for (idx_t i = 0; i < parameter_count; i++) {
		duckdb_v2_logical_type_handle type = nullptr;
		if (duckdb_v2_bound_expression_get_parameter_type(lambda, i, &type, err) != DUCKDB_V2_ERROR_NONE) {
			break;
		}
		parameter_types += (i ? "," : "") + LxTypeText(type);
	}
	lx.parameter_types = parameter_types;
	duckdb_v2_logical_type_handle return_type = nullptr;
	if (duckdb_v2_bound_expression_get_return_type(lambda, &return_type, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_scalar_function_resolve_types_set_return_type(result, return_type, err);
	}
	duckdb_v2_logical_type_destroy(&return_type);
	duckdb_v2_bound_expression_destroy(&lambda);
}

void LxInit(duckdb_v2_scalar_function_init_info_handle info, duckdb_v2_context_handle context,
            duckdb_v2_error_info_handle *err, idx_t lambda_index) {
	duckdb_v2_bound_expression_handle no_lambda = nullptr;
	lx.init_not_lambda_rc = duckdb_v2_scalar_function_init_get_lambda(info, lambda_index + 1, &no_lambda, nullptr);
	duckdb_v2_bound_expression_handle lambda = nullptr;
	if (duckdb_v2_scalar_function_init_get_lambda(info, lambda_index, &lambda, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto init_data = new LxInitData();
	duckdb_v2_bound_expression_get_parameter_count(lambda, &init_data->parameter_count, err);
	duckdb_v2_bound_expression_executor_create(lambda, context, &init_data->executor, err);
	duckdb_v2_bound_expression_destroy(&lambda);
	duckdb_v2_opaque opaque = {init_data, LxDestroyInitData, nullptr};
	duckdb_v2_scalar_function_init_set_init_data(info, &opaque, err);
}

void LxCallInit(duckdb_v2_scalar_function_init_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	LxInit(info, context, err, 1);
}

//! Runs the lambda of lx_call on the rows of the chunk, reading them in the given order
void LxCallExecRows(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                    duckdb_v2_error_info_handle *err, LxRows order) {
	void *executor_data = nullptr;
	duckdb_v2_vector_handle x = nullptr;
	duckdb_v2_vector_handle captures = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_init_data(info, &executor_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &x, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 1, &captures, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &init_data = *static_cast<LxInitData *>(executor_data);

	// the row number, from a chunk of the context's factory
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto bigint = LxMakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, err);
	duckdb_v2_data_chunk_handle index_chunk = nullptr;
	auto rc = duckdb_v2_data_chunk_create(factory, &bigint, 1, &index_chunk, err);
	duckdb_v2_logical_type_destroy(&bigint);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_handle index = nullptr;
	duckdb_v2_data_chunk_get_vector(index_chunk, 0, &index, err);
	duckdb_v2_vector_make_sequence(index, 1, 1, count, err);

	std::vector<idx_t> rows(2 * count);
	std::vector<idx_t> capture_rows(count);
	for (idx_t i = 0; i < count; i++) {
		auto row = order == LxRows::REVERSED ? count - 1 - i : i;
		rows[i] = row;
		capture_rows[i] = row;
	}
	// the row number is read in the order of the rows, the argument and the captures as `order` says
	for (idx_t i = 0; i < count; i++) {
		rows[count + i] = i;
	}
	duckdb_v2_vector_handle parameters[] = {x, index};
	// IN_ORDER passes the rows of IDENTITY explicitly
	const bool pass_rows = order != LxRows::IDENTITY;
	duckdb_v2_bound_expression_executor_execute_lambda(
	    init_data.executor, count, parameters, pass_rows ? rows.data() : nullptr, init_data.parameter_count, captures,
	    pass_rows ? capture_rows.data() : nullptr, result, err);
	duckdb_v2_data_chunk_destroy(&index_chunk);
}

void LxCallExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	LxCallExecRows(info, context, err, LxRows::IDENTITY);
}

void LxCallInOrderExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                       duckdb_v2_error_info_handle *err) {
	LxCallExecRows(info, context, err, LxRows::IN_ORDER);
}

void LxCallReversedExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                        duckdb_v2_error_info_handle *err) {
	LxCallExecRows(info, context, err, LxRows::REVERSED);
}

//! The edge cases of execute_lambda, on the vectors of the call: the lambda reads one INTEGER parameter
void LxProbeExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                 duckdb_v2_error_info_handle *err) {
	void *executor_data = nullptr;
	duckdb_v2_vector_handle x = nullptr;
	duckdb_v2_vector_handle captures = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_init_data(info, &executor_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &x, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 1, &captures, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto executor = static_cast<LxInitData *>(executor_data)->executor;
	if (!lx.probed) {
		lx.probed = true;
		duckdb_v2_vector_handle parameters[] = {x, x};
		lx.window_rc = duckdb_v2_bound_expression_executor_execute(executor, x, 0, count, result, nullptr);
		lx.wrong_count_rc = duckdb_v2_bound_expression_executor_execute_lambda(executor, count, parameters, nullptr, 2,
		                                                                       captures, nullptr, result, nullptr);
		duckdb_v2_vector_handle wrong[] = {captures};
		lx.wrong_type_rc = duckdb_v2_bound_expression_executor_execute_lambda(executor, count, wrong, nullptr, 1,
		                                                                      captures, nullptr, result, nullptr);
		lx.missing_captures_rc = duckdb_v2_bound_expression_executor_execute_lambda(
		    executor, count, parameters, nullptr, 1, nullptr, nullptr, result, nullptr);
		std::vector<idx_t> rows(count, count);
		lx.row_out_of_range_rc = duckdb_v2_bound_expression_executor_execute_lambda(
		    executor, count, parameters, rows.data(), 1, captures, nullptr, result, nullptr);
		lx.too_many_rows_rc = duckdb_v2_bound_expression_executor_execute_lambda(executor, 4096, parameters, nullptr, 1,
		                                                                         captures, nullptr, result, nullptr);
		lx.zero_rows_rc = duckdb_v2_bound_expression_executor_execute_lambda(executor, 0, parameters, nullptr, 1,
		                                                                     captures, nullptr, result, nullptr);
		// the first count - 1 rows, of vectors that keep their size
		lx.probe_count = count;
		if (count > 1 &&
		    duckdb_v2_bound_expression_executor_execute_lambda(executor, count - 1, parameters, nullptr, 1, captures,
		                                                       nullptr, result, err) == DUCKDB_V2_ERROR_NONE) {
			duckdb_v2_vector_get_size(x, &lx.fewer_x_size, err);
			duckdb_v2_vector_get_size(captures, &lx.fewer_captures_size, err);
			duckdb_v2_vector_get_size(result, &lx.fewer_result_size, err);
			duckdb_v2_value_handle last = nullptr;
			duckdb_v2_vector_get_value(result, count - 2, &last, err);
			lx.fewer_last = Render(last);
			duckdb_v2_value_destroy(&last);
		}
	}
	duckdb_v2_vector_handle parameters[] = {x};
	duckdb_v2_bound_expression_executor_execute_lambda(executor, count, parameters, nullptr, 1, captures, nullptr,
	                                                   result, err);
}

//----------------------------------------------------------------------------------------------------------------------
// lx_step(init, x, lambda acc, v): one step of a reduction, the accumulator of the common type of init and the body
//----------------------------------------------------------------------------------------------------------------------

void LxStepLambda(duckdb_v2_scalar_function_lambda_info_handle info, duckdb_v2_context_handle context,
                  duckdb_v2_error_info_handle *err) {
	lx.lambda_calls++;
	idx_t parameter_count = 0;
	if (duckdb_v2_scalar_function_lambda_get_parameter_count(info, &parameter_count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (parameter_count != 2) {
		SetErrorInfo(err, DUCKDB_V2_ERROR_INPUT_INVALID, "lx_step takes a lambda with two parameters");
		return;
	}
	duckdb_v2_logical_type_handle init_type = nullptr;
	duckdb_v2_logical_type_handle x_type = nullptr;
	duckdb_v2_logical_type_handle body_type = nullptr;
	if (duckdb_v2_scalar_function_lambda_get_arg_type(info, 0, &init_type, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_lambda_get_arg_type(info, 1, &x_type, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_lambda_get_body_return_type(info, &body_type, err) != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_logical_type_destroy(&init_type);
		duckdb_v2_logical_type_destroy(&x_type);
		return;
	}
	duckdb_v2_logical_type_handle accumulator = init_type;
	if (body_type) {
		lx.body_known_calls++;
		duckdb_v2_factory_handle factory = nullptr;
		duckdb_v2_context_get_factory(context, &factory, err);
		duckdb_v2_logical_type_handle types[] = {init_type, body_type};
		accumulator = nullptr;
		duckdb_v2_factory_create_common_type(factory, types, 2, &accumulator, err);
	} else {
		lx.body_unknown_calls++;
	}
	if (accumulator) {
		duckdb_v2_scalar_function_lambda_set_parameter_type(info, 0, accumulator, err);
	}
	duckdb_v2_scalar_function_lambda_set_parameter_type(info, 1, x_type, err);
	if (accumulator != init_type) {
		duckdb_v2_logical_type_destroy(&accumulator);
	}
	duckdb_v2_logical_type_destroy(&init_type);
	duckdb_v2_logical_type_destroy(&x_type);
	duckdb_v2_logical_type_destroy(&body_type);
}

//! The type of the accumulator: the lambda's first parameter
DUCKDB_V2_ERROR LxAccumulatorType(duckdb_v2_function_bind_info_handle info, duckdb_v2_logical_type_handle *type,
                                  duckdb_v2_error_info_handle *err) {
	duckdb_v2_bound_expression_handle lambda = nullptr;
	auto rc = duckdb_v2_function_bind_get_lambda(info, 2, &lambda, err);
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_bound_expression_get_parameter_type(lambda, 0, type, err);
	}
	duckdb_v2_bound_expression_destroy(&lambda);
	return rc;
}

void LxStepResolveTypes(duckdb_v2_function_bind_info_handle info,
                        duckdb_v2_scalar_function_resolve_types_info_handle result, duckdb_v2_context_handle,
                        duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle accumulator = nullptr;
	if (LxAccumulatorType(info, &accumulator, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_scalar_function_resolve_types_set_return_type(result, accumulator, err);
	}
	duckdb_v2_logical_type_destroy(&accumulator);
}

// The body returns the accumulator type, so that its result can be passed back as the accumulator
void LxStepBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
                duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle accumulator = nullptr;
	if (LxAccumulatorType(info, &accumulator, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_scalar_function_bind_set_lambda_return_type(result, 2, accumulator, err);
	}
	duckdb_v2_logical_type_destroy(&accumulator);
}

void LxStepInit(duckdb_v2_scalar_function_init_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	LxInit(info, context, err, 2);
}

// The body on (init cast to the accumulator, x)
void LxStepExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle *err) {
	void *executor_data = nullptr;
	duckdb_v2_vector_handle init = nullptr;
	duckdb_v2_vector_handle x = nullptr;
	duckdb_v2_vector_handle captures = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_init_data(info, &executor_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &init, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 1, &x, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 2, &captures, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_logical_type_handle accumulator = nullptr;
	if (duckdb_v2_context_get_factory(context, &factory, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_logical_type(result, &accumulator, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_data_chunk_handle chunk = nullptr;
	auto rc = duckdb_v2_data_chunk_create(factory, &accumulator, 1, &chunk, err);
	duckdb_v2_logical_type_destroy(&accumulator);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_handle cast_init = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &cast_init, err);
	duckdb_v2_vector_set_size(cast_init, count, err);
	if (duckdb_v2_vector_cast(factory, init, cast_init, DUCKDB_V2_CAST_MODE_NORMAL, nullptr, nullptr, err) ==
	    DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_vector_handle parameters[] = {cast_init, x};
		duckdb_v2_bound_expression_executor_execute_lambda(static_cast<LxInitData *>(executor_data)->executor, count,
		                                                   parameters, nullptr, 2, captures, nullptr, result, err);
	}
	duckdb_v2_data_chunk_destroy(&chunk);
}

//----------------------------------------------------------------------------------------------------------------------
// lx_call with statistics: the result has the statistics of the body for those of x
//----------------------------------------------------------------------------------------------------------------------

struct LxStatsState {
	//! The number of parameter statistics passed, or the lambda's number of parameters when unset
	idx_t parameter_count = 1;
	idx_t derived_calls = 0;
	idx_t none_calls = 0;
	std::string derived;
	DUCKDB_V2_ERROR not_lambda_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR not_struct_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_entry_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_out_rc = DUCKDB_V2_ERROR_NONE;
};

LxStatsState lx_stats;
//! Scans call the stats callback from their threads to prune row groups
std::mutex lx_stats_lock;

void LxCallStats(duckdb_v2_scalar_function_stats_info_handle info, duckdb_v2_context_handle context,
                 duckdb_v2_error_info_handle *err) {
	std::lock_guard<std::mutex> guard(lx_stats_lock);
	duckdb_v2_stats_handle x_stats = nullptr;
	duckdb_v2_stats_handle result_stats = nullptr;
	duckdb_v2_value_handle x_value = nullptr;
	if (duckdb_v2_scalar_function_stats_get_arg_stats(info, 0, &x_stats, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_stats_get_result_stats(info, &result_stats, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_stats_get_value(x_stats, &x_value, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_value_handle not_struct = nullptr;
	duckdb_v2_context_get_factory(context, &factory, err);
	duckdb_v2_value_create_int(factory, 1, &not_struct, err);
	duckdb_v2_value_handle no_stats = nullptr;
	lx_stats.not_lambda_rc = duckdb_v2_scalar_function_stats_get_lambda_stats(info, 0, &x_value, 1, &no_stats, nullptr);
	lx_stats.not_struct_rc =
	    duckdb_v2_scalar_function_stats_get_lambda_stats(info, 1, &not_struct, 1, &no_stats, nullptr);
	duckdb_v2_value_handle null_entry = nullptr;
	lx_stats.null_entry_rc =
	    duckdb_v2_scalar_function_stats_get_lambda_stats(info, 1, &null_entry, 1, &no_stats, nullptr);
	lx_stats.null_out_rc = duckdb_v2_scalar_function_stats_get_lambda_stats(info, 1, &x_value, 1, nullptr, nullptr);
	duckdb_v2_value_destroy(&not_struct);

	// with a parameter_count of 2, the count no longer matches the lambda's
	duckdb_v2_value_handle parameter_stats[] = {x_value, x_value};
	duckdb_v2_value_handle body_stats = nullptr;
	auto rc = duckdb_v2_scalar_function_stats_get_lambda_stats(info, 1, parameter_stats, lx_stats.parameter_count,
	                                                           &body_stats, err);
	duckdb_v2_value_destroy(&x_value);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!body_stats) {
		lx_stats.none_calls++;
		return;
	}
	lx_stats.derived_calls++;
	lx_stats.derived = Render(body_stats);
	duckdb_v2_stats_set_value(result_stats, body_stats, err);
	duckdb_v2_value_destroy(&body_stats);
}

//----------------------------------------------------------------------------------------------------------------------
// Registration
//----------------------------------------------------------------------------------------------------------------------

struct LxCallbacks {
	duckdb_v2_scalar_function_lambda_callback_fn lambda = nullptr;
	duckdb_v2_scalar_function_resolve_types_callback_fn resolve_types = nullptr;
	duckdb_v2_scalar_function_bind_callback_fn bind = nullptr;
	duckdb_v2_scalar_function_init_callback_fn init = nullptr;
	duckdb_v2_scalar_function_exec_callback_fn exec = nullptr;
	duckdb_v2_scalar_function_stats_callback_fn stats = nullptr;
};

//! Creates `name(<parameters>) -> ANY`; a parameter of type id LAMBDA takes a lambda
duckdb_v2_scalar_function_handle LxCreate(EnvFixture &fx, std::string_view name,
                                          const std::vector<DUCKDB_V2_LOGICAL_TYPE_ID> &parameters,
                                          const LxCallbacks &callbacks) {
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	for (idx_t i = 0; i < parameters.size(); i++) {
		auto type = MakeType(fx.factory, parameters[i]);
		auto parameter_name = "p" + std::to_string(i);
		REQUIRE(duckdb_v2_function_signature_add_parameter(sig, parameter_name.data(), parameter_name.size(), type,
		                                                   nullptr, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
		                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_logical_type_destroy(&type);
	}
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, any, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&any);
	REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
	                                               DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	if (callbacks.lambda) {
		REQUIRE(duckdb_v2_scalar_function_set_lambda_callback(function, callbacks.lambda, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	if (callbacks.resolve_types) {
		REQUIRE(duckdb_v2_scalar_function_set_resolve_types_callback(function, callbacks.resolve_types, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	if (callbacks.bind) {
		REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, callbacks.bind, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (callbacks.init) {
		REQUIRE(duckdb_v2_scalar_function_set_init_callback(function, callbacks.init, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, callbacks.exec, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (callbacks.stats) {
		REQUIRE(duckdb_v2_scalar_function_set_stats_callback(function, callbacks.stats, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_opaque user_data = {&lx, nullptr, nullptr};
	REQUIRE(duckdb_v2_scalar_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	return function;
}

void LxRegister(EnvFixture &fx, std::string_view name, const std::vector<DUCKDB_V2_LOGICAL_TYPE_ID> &parameters,
                const LxCallbacks &callbacks) {
	auto function = LxCreate(fx, name, parameters, callbacks);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
}

//! The code registering the function fails with, and the text of its error
DUCKDB_V2_ERROR LxRegisterError(EnvFixture &fx, duckdb_v2_scalar_function_handle function, std::string &message) {
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = duckdb_v2_connection_register_scalar_function(fx.conn, function, &err);
	if (err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
	}
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_scalar_function_destroy(&function);
	return rc;
}

// The message of a failing query, or the empty string when it succeeded
std::string LxQueryError(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	while (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		DUCKDB_V2_RESULT_STEP_STATUS status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		duckdb_v2_data_chunk_destroy(&chunk);
		if (rc != DUCKDB_V2_ERROR_NONE || status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED ||
		    status == DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
			break;
		}
		if (status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	duckdb_v2_result_destroy(&result);
	std::string message;
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		const char *text = nullptr;
		idx_t text_length = 0;
		duckdb_v2_error_info_get_text(err, &text, &text_length);
		message = std::string(text, text_length);
	}
	duckdb_v2_error_info_destroy(&err);
	return message;
}

// Renders the first cell of a query as text.
std::string LxQueryCell(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_vector_get_value(vec, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto out = Render(value);
	duckdb_v2_value_destroy(&value);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

// The analyzed plan of EXPLAIN ANALYZE
std::string LxAnalyzedPlan(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, "EXPLAIN ANALYZE " + std::string(sql), &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 1, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_vector_get_value(vec, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto out = Render(value);
	duckdb_v2_value_destroy(&value);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

const LxCallbacks LX_CALL = {LxCallLambda, LxCallResolveTypes, nullptr, LxCallInit, LxCallExec};

} // namespace

TEST_CASE("V2 lambda: a function runs its lambda with the captures it reads", "[capi_v2]") {
	EnvFixture fx;
	lx = LxState();
	LxRegister(fx, "lx_call", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, LX_CALL);
	auto reversed = LX_CALL;
	reversed.exec = LxCallReversedExec;
	LxRegister(fx, "lx_call_reversed", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, reversed);
	auto in_order = LX_CALL;
	in_order.exec = LxCallInOrderExec;
	LxRegister(fx, "lx_call_in_order", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, in_order);
	ExecSQL(fx.conn, "CREATE TABLE lx_t AS SELECT i::INTEGER AS i, (i * 100)::BIGINT AS k, 'v' || i AS s "
	                 "FROM range(5) t(i)");

	SECTION("the parameter has the type of the argument, the result that of the body") {
		REQUIRE(LxQueryCell(fx.conn, "SELECT lx_call(41, lambda v: v + 1)") == "42");
		REQUIRE(lx.failure.empty());
		REQUIRE(lx.arg_types == "INTEGER,LAMBDA");
		REQUIRE(lx.parameter_types == "INTEGER");
		REQUIRE(LxQueryCell(fx.conn, "SELECT typeof(lx_call('a', lambda v: v || 'b'))") == "VARCHAR");
		REQUIRE(LxQueryCell(fx.conn, "SELECT lx_call([1, 2], lambda v: len(v))") == "2");
	}
	SECTION("a prepared statement types the parameter once the argument is known") {
		ExecSQL(fx.conn, "PREPARE lx_prepared AS SELECT lx_call(?, lambda v: v + 1)");
		REQUIRE(LxQueryCell(fx.conn, "EXECUTE lx_prepared(41)") == "42");
		REQUIRE(lx.parameter_types == "INTEGER");
		REQUIRE(LxQueryCell(fx.conn, "EXECUTE lx_prepared(1.5::DOUBLE)") == "2.5");
		REQUIRE(lx.parameter_types == "DOUBLE");
	}
	SECTION("the body reads columns of the query and the parameter") {
		REQUIRE(LxQueryCell(fx.conn, "SELECT list(lx_call(i, lambda v: v + k) ORDER BY i) FROM lx_t") ==
		        "[0, 101, 202, 303, 404]");
		REQUIRE(LxQueryCell(fx.conn, "SELECT list(lx_call(s, lambda v: v || '-' || i || '-' || s) ORDER BY i) "
		                             "FROM lx_t") == "[v0-0-v0, v1-1-v1, v2-2-v2, v3-3-v3, v4-4-v4]");
		// a lambda without captures, and a capture that is a constant
		REQUIRE(LxQueryCell(fx.conn, "SELECT sum(lx_call(i, lambda v: v * 2)) FROM lx_t") == "20");
		REQUIRE(LxQueryCell(fx.conn, "SELECT sum(lx_call(i, lambda v: v * x)) FROM lx_t, (SELECT 3 AS x)") == "30");
	}
	SECTION("rows read through a selection") {
		// row i reads the parameter and the captures of row 4 - i
		REQUIRE(LxQueryCell(fx.conn, "SELECT lx_call_reversed(i, lambda v: v * 1000 + k) FROM lx_t WHERE i = 0") ==
		        "0");
		REQUIRE(LxQueryCell(fx.conn, "SELECT list(r ORDER BY i) FROM (SELECT i, lx_call_reversed(i, lambda v: v * "
		                             "1000 + k) AS r FROM (SELECT * FROM lx_t ORDER BY i LIMIT 5))") ==
		        "[4400, 3300, 2200, 1100, 0]");
	}
	SECTION("rows passed in order") {
		REQUIRE(LxQueryCell(fx.conn, "SELECT list(r ORDER BY i) FROM (SELECT i, lx_call_in_order(i, lambda v, n: "
		                             "v * 1000 + k + n) AS r FROM (SELECT * FROM lx_t ORDER BY i LIMIT 5))") ==
		        "[1, 1102, 2203, 3304, 4405]");
		// a constant argument and a dictionary of the rows of a filter
		REQUIRE(LxQueryCell(fx.conn, "SELECT lx_call_in_order(7, lambda v: v + 1)") == "8");
		REQUIRE(LxQueryCell(fx.conn, "SELECT list(lx_call_in_order(s, lambda v: v || k) ORDER BY i) FROM lx_t "
		                             "WHERE i % 2 = 1") == "[v1100, v3300]");
	}
	SECTION("a second parameter") {
		REQUIRE(LxQueryCell(fx.conn, "SELECT lx_call(10, lambda v, n: v + n)") == "11");
		REQUIRE(LxQueryCell(fx.conn,
		                    "SELECT list(r ORDER BY i) FROM (SELECT i, lx_call_reversed(i, lambda v, n: "
		                    "v * 10 + n) AS r FROM (SELECT * FROM lx_t ORDER BY i LIMIT 5))") == "[41, 32, 23, 14, 5]");
		REQUIRE(lx.parameter_types == "INTEGER,BIGINT");
		REQUIRE(lx.set_any_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(LxQueryError(fx.conn, "SELECT lx_call(10, lambda a, b, c: a)").find("one or two parameters") !=
		        std::string::npos);
	}
	SECTION("the info handles refuse what is out of range") {
		REQUIRE(LxQueryCell(fx.conn, "SELECT lx_call(1, lambda v: v)") == "1");
		REQUIRE(lx.set_out_of_range_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(lx.arg_out_of_range_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(lx.bind_not_lambda_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(lx.init_not_lambda_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("a lambda is the only argument the parameter takes") {
		REQUIRE(!LxQueryError(fx.conn, "SELECT lx_call(1, 2)").empty());
		REQUIRE(LxQueryError(fx.conn, "SELECT lx_call(1, lambda v: v)").empty());
	}
	REQUIRE(lx.failure.empty());
}

TEST_CASE("V2 lambda: execute_lambda refuses vectors that do not match the lambda", "[capi_v2]") {
	EnvFixture fx;
	lx = LxState();
	auto probe = LX_CALL;
	probe.exec = LxProbeExec;
	LxRegister(fx, "lx_probe", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, probe);
	REQUIRE(LxQueryCell(fx.conn, "SELECT sum(lx_probe(i::INTEGER, lambda v: v + k)) FROM "
	                             "(SELECT i, i AS k FROM range(10) t(i))") == "90");
	REQUIRE(lx.probed);
	// a lambda with captures does not run as a window of one vector
	REQUIRE(lx.window_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lx.wrong_count_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lx.wrong_type_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lx.missing_captures_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lx.row_out_of_range_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lx.too_many_rows_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lx.zero_rows_rc == DUCKDB_V2_ERROR_NONE);
	// without rows, fewer rows than the vectors hold leave the vectors as they are
	REQUIRE(lx.probe_count == 10);
	REQUIRE(lx.fewer_x_size == 10);
	REQUIRE(lx.fewer_captures_size == 10);
	REQUIRE(lx.fewer_result_size == 9);
	REQUIRE(lx.fewer_last == "16");
}

TEST_CASE("V2 lambda: a parameter type from the return type of the body binds the body again", "[capi_v2]") {
	EnvFixture fx;
	lx = LxState();
	LxRegister(fx, "lx_step",
	           {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA},
	           {LxStepLambda, LxStepResolveTypes, LxStepBind, LxStepInit, LxStepExec});

	// INTEGER + BIGINT is BIGINT: the accumulator widens, and the body binds again with a BIGINT accumulator
	REQUIRE(LxQueryCell(fx.conn, "SELECT typeof(lx_step(1::INTEGER, 2::BIGINT, lambda acc, v: acc + v))") == "BIGINT");
	REQUIRE(LxQueryCell(fx.conn, "SELECT lx_step(1::INTEGER, 2::BIGINT, lambda acc, v: acc + v)") == "3");
	REQUIRE(lx.body_unknown_calls > 0);
	REQUIRE(lx.body_known_calls > 0);
	REQUIRE(lx.failure.empty());

	// the body returns a narrower type than the accumulator: its result is cast to it
	REQUIRE(LxQueryCell(fx.conn, "SELECT typeof(lx_step(1::BIGINT, 2::TINYINT, lambda acc, v: v))") == "BIGINT");
	REQUIRE(LxQueryCell(fx.conn, "SELECT lx_step(1::BIGINT, 2::TINYINT, lambda acc, v: v)") == "2");
	// with columns of a table, and a capture
	ExecSQL(fx.conn, "CREATE TABLE lx_s AS SELECT i::INTEGER AS i, i::BIGINT AS b FROM range(4) t(i)");
	REQUIRE(LxQueryCell(fx.conn, "SELECT sum(lx_step(i, b, lambda acc, v: acc + v + i)) FROM lx_s") == "18");
	REQUIRE(LxQueryCell(fx.conn, "SELECT typeof(lx_step(i, b, lambda acc, v: acc + v + i)) FROM lx_s LIMIT 1") ==
	        "BIGINT");
	REQUIRE(LxQueryError(fx.conn, "SELECT lx_step(1, 2, lambda acc: acc)").find("two parameters") != std::string::npos);
}

TEST_CASE("V2 lambda: registration requires a lambda callback with exactly one LAMBDA parameter", "[capi_v2]") {
	EnvFixture fx;
	std::string message;

	// a LAMBDA parameter without a lambda callback
	auto no_callback = LX_CALL;
	no_callback.lambda = nullptr;
	REQUIRE(LxRegisterError(
	            fx,
	            LxCreate(fx, "lx_bad1", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, no_callback),
	            message) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(message.find("must set a lambda callback") != std::string::npos);
	// a lambda callback without a LAMBDA parameter
	REQUIRE(LxRegisterError(fx, LxCreate(fx, "lx_bad2", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY}, LX_CALL), message) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(message.find("must have a LAMBDA parameter") != std::string::npos);
	// two LAMBDA parameters
	REQUIRE(LxRegisterError(
	            fx,
	            LxCreate(fx, "lx_bad3", {DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, LX_CALL),
	            message) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(message.find("at most one lambda") != std::string::npos);
	// a LAMBDA return type
	auto function = LxCreate(fx, "lx_bad4", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, LX_CALL);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto lambda_type = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, lambda_type, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(LxRegisterError(fx, function, message) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// LAMBDA holds no data
	duckdb_v2_data_chunk_handle chunk = nullptr;
	REQUIRE(duckdb_v2_data_chunk_create(fx.factory, &lambda_type, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(chunk == nullptr);
	duckdb_v2_logical_type_handle alias = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_with_alias(fx.factory, lambda_type, "lx_alias", 8, &alias, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(alias == nullptr);

	// LIST(ANY) is a parameter type, built from a TYPE value of ANY, and holds no data either
	auto any_type = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	duckdb_v2_value_handle any_value = nullptr;
	REQUIRE(duckdb_v2_value_create_type(fx.factory, any_type, &any_value, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle lambda_value = nullptr;
	REQUIRE(duckdb_v2_value_create_type(fx.factory, lambda_type, &lambda_value, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(lambda_value == nullptr);
	duckdb_v2_logical_type_handle list_any = nullptr;
	const char *positional[] = {""};
	const idx_t positional_lengths[] = {0};
	REQUIRE(duckdb_v2_factory_create_type_from_id(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_LIST, positional,
	                                              positional_lengths, &any_value, 1, &list_any,
	                                              nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Render(list_any) == "ANY[]");
	duckdb_v2_value_handle null_list = nullptr;
	REQUIRE(duckdb_v2_value_create_null(fx.factory, list_any, &null_list, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_data_chunk_create(fx.factory, &list_any, 1, &chunk, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// nor is it the base of a CREATE TYPE
	duckdb_v2_custom_type_handle custom = nullptr;
	REQUIRE(duckdb_v2_custom_type_create(fx.factory, &custom, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_type_set_name(custom, "any_list", 8, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_type_set_base_type(custom, list_any, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_custom_type(fx.conn, custom, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_custom_type_destroy(&custom);
	REQUIRE(!LxQueryError(fx.conn, "SELECT NULL::any_list").empty());
	// nor an alias base or a cast target
	alias = nullptr;
	REQUIRE(duckdb_v2_factory_create_type_with_alias(fx.factory, list_any, "any_list", 8, &alias, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(alias == nullptr);
	auto one = MakeInt32Value(fx.factory, 1);
	duckdb_v2_value_handle cast = nullptr;
	REQUIRE(duckdb_v2_value_cast(fx.factory, one, list_any, &cast, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(cast == nullptr);
	duckdb_v2_value_destroy(&one);
	duckdb_v2_logical_type_destroy(&list_any);
	duckdb_v2_value_destroy(&any_value);
	duckdb_v2_logical_type_destroy(&any_type);
	duckdb_v2_logical_type_destroy(&lambda_type);

	// a lambda the function does not take is not bound as one
	LxRegister(fx, "lx_ok", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, LX_CALL);
	REQUIRE(!LxQueryError(fx.conn, "SELECT lx_ok(lambda v: v, 1)").empty());
}

TEST_CASE("V2 lambda: a stats callback derives the statistics of the body", "[capi_v2]") {
	EnvFixture fx;
	lx = LxState();
	lx_stats = LxStatsState();
	auto with_stats = LX_CALL;
	with_stats.stats = LxCallStats;
	LxRegister(fx, "lx_stats", {DUCKDB_V2_LOGICAL_TYPE_ID_ANY, DUCKDB_V2_LOGICAL_TYPE_ID_LAMBDA}, with_stats);
	// three row groups, of the values [0.5, 122879.5], [122880.5, ...] and [245760.5, ...]
	ExecSQL(fx.conn, "CREATE TABLE lx_rg AS SELECT i + 0.5 AS d, i::INTEGER AS n, i % 2 AS c FROM range(368640) t(i)");
	const std::string pruned = "SELECT count(*) FROM lx_rg WHERE lx_stats(d, lambda v: floor(v)) = 300000";

	SECTION("a table filter prunes row groups by the statistics of the body") {
		REQUIRE(LxQueryCell(fx.conn, pruned) == "1");
		REQUIRE(lx_stats.derived_calls > 0);
		REQUIRE(lx_stats.derived.find("'min': ") != std::string::npos);
		REQUIRE(lx_stats.derived.find("'has_null': false") != std::string::npos);
		REQUIRE(LxAnalyzedPlan(fx.conn, pruned).find("Row Groups Scanned: 1 / 3") != std::string::npos);
		REQUIRE(lx_stats.not_lambda_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(lx_stats.not_struct_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(lx_stats.null_entry_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(lx_stats.null_out_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("no statistics for a parameter count that is not the lambda's") {
		lx_stats.parameter_count = 2;
		REQUIRE(LxQueryCell(fx.conn, pruned) == "1");
		REQUIRE(lx_stats.derived_calls == 0);
		REQUIRE(lx_stats.none_calls > 0);
		REQUIRE(LxAnalyzedPlan(fx.conn, pruned).find("Row Groups Scanned: 1 / 3") == std::string::npos);
	}
	SECTION("no statistics for a body that reads a column, can throw, is volatile or is not monotone") {
		const char *queries[] = {
		    "SELECT count(*) FROM lx_rg WHERE lx_stats(d, lambda v: floor(v) + c) = 300000",
		    "SELECT count(*) FROM lx_rg WHERE lx_stats(n, lambda v: v + 1) = 300000",
		    "SELECT count(*) FROM lx_rg WHERE lx_stats(d, lambda v: floor(v) + random() * 0) = 300000",
		    "SELECT count(*) FROM lx_rg WHERE lx_stats(d, lambda v: v % 2) = 300000",
		};
		for (auto query : queries) {
			lx_stats = LxStatsState();
			REQUIRE(LxQueryError(fx.conn, query).empty());
			REQUIRE(lx_stats.derived_calls == 0);
		}
	}
	SECTION("no statistics for an argument that is not a scan column") {
		REQUIRE(LxQueryCell(fx.conn, "SELECT max(lx_stats(d + 1, lambda v: floor(v))) FROM lx_rg") == "368640");
		REQUIRE(lx_stats.derived_calls == 0);
	}
	REQUIRE(lx.failure.empty());
}

} // namespace test_capi_v2
