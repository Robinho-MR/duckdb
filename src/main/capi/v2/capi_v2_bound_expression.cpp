#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb::capiv2 {

class CV2BoundExpressionExecutor {
public:
	CV2BoundExpressionExecutor(ClientContext &context, const CV2BoundExpression &source)
	    : source(source.Copy()), input_types(this->source->GetInputTypes()),
	      capture_type(LogicalType::TUPLE(this->source->capture_types)), executor(context, *this->source->expression) {
		lambda_chunk.InitializeEmpty(input_types);
		parameter_in_order.resize(this->source->parameter_types.size());
	}

	void Execute(const Vector &input, idx_t offset, idx_t count, Vector &result) {
		auto &parameter_types = source->parameter_types;
		if (parameter_types.size() != 1 || !source->capture_types.empty()) {
			throw InvalidInputException("The expression reads %llu parameters and %llu captures: run it with "
			                            "duckdb_v2_bound_expression_executor_execute_lambda",
			                            parameter_types.size(), source->capture_types.size());
		}
		if (input.GetType() != parameter_types[0]) {
			throw InvalidInputException("The input vector is of type %s, the expression reads %s",
			                            input.GetType().ToString(), parameter_types[0].ToString());
		}
		CheckResult(result);
		if (offset > input.size() || count > input.size() - offset) {
			throw InvalidInputException("The window of %llu rows at row %llu exceeds the input's %llu rows", count,
			                            offset, input.size());
		}
		CheckCount(count);
		if (count == 0) {
			return;
		}
		SelectionVector sel(offset, count);
		Vector window(input, sel, count);
		DataChunk chunk;
		chunk.InitializeEmpty(input_types);
		chunk.data[0].Reference(window);
		chunk.SetChildCardinality(count);
		Run(chunk, result);
	}

	void ExecuteLambda(idx_t count, const Vector *const *parameters, const idx_t *parameter_rows, idx_t parameter_count,
	                   optional_ptr<Vector> captures, const idx_t *capture_rows, Vector &result) {
		auto &parameter_types = source->parameter_types;
		auto &capture_types = source->capture_types;
		if (parameter_count != parameter_types.size()) {
			throw InvalidInputException("The lambda has %llu parameters, but %llu parameter vectors were passed",
			                            parameter_types.size(), parameter_count);
		}
		for (idx_t p = 0; p < parameter_count; p++) {
			if (!parameters[p]) {
				throw InvalidInputException("Parameter vector %llu is null", p);
			}
			if (parameters[p]->GetType() != parameter_types[p]) {
				throw InvalidInputException("Parameter vector %llu is of type %s, the lambda reads %s", p,
				                            parameters[p]->GetType().ToString(), parameter_types[p].ToString());
			}
		}
		if (!capture_types.empty()) {
			if (!captures) {
				throw InvalidInputException("The lambda has %llu captures, but no capture vector was passed",
				                            capture_types.size());
			}
			if (captures->GetType() != capture_type) {
				throw InvalidInputException("The capture vector is of type %s, not the argument of the lambda",
				                            captures->GetType().ToString());
			}
		}
		CheckResult(result);
		CheckCount(count);
		for (idx_t p = 0; p < parameter_count; p++) {
			auto in_order = CheckRows(parameter_rows ? parameter_rows + p * count : nullptr, count,
			                          parameters[p]->size(), "parameter");
			parameter_in_order[p] = in_order;
		}
		bool captures_in_order = true;
		if (!capture_types.empty() && captures->GetVectorType() != VectorType::CONSTANT_VECTOR) {
			captures_in_order = CheckRows(capture_rows, count, captures->size(), "capture");
		}
		if (count == 0) {
			return;
		}

		auto &chunk = lambda_chunk;
		// the vectors the chunk slices, which must outlive the execution
		vector<Vector> slices;
		slices.reserve(parameter_count + capture_types.size());
		// a vector read in order with exactly `count` rows is referenced in place; any other is sliced, as sizing the
		// chunk resizes the vectors it references, which the caller still reads
		SelectionVector identity;
		auto read_rows = [&](Vector &target, const Vector &source, const SelectionVector *rows) {
			if (!rows && source.size() == count) {
				target.Reference(source);
				return;
			}
			if (!rows) {
				if (!identity.data()) {
					identity.Initialize(count);
					for (idx_t i = 0; i < count; i++) {
						identity.set_index(i, i);
					}
				}
				rows = &identity;
			}
			slices.emplace_back(source, *rows, count);
			target.Reference(slices.back());
		};
		SelectionVector parameter_sel;
		for (idx_t p = 0; p < parameter_count; p++) {
			auto &target = chunk.data[parameter_count - p - 1];
			if (parameter_in_order[p]) {
				read_rows(target, *parameters[p], nullptr);
				continue;
			}
			parameter_sel.Initialize(count);
			for (idx_t i = 0; i < count; i++) {
				parameter_sel.set_index(i, parameter_rows[p * count + i]);
			}
			read_rows(target, *parameters[p], &parameter_sel);
		}
		// the captures are read in place, a vector of another layout is flattened into a copy
		unique_ptr<Vector> flat_captures;
		if (!capture_types.empty() && captures->GetVectorType() != VectorType::FLAT_VECTOR &&
		    captures->GetVectorType() != VectorType::CONSTANT_VECTOR) {
			flat_captures = make_uniq<Vector>(captures->GetType());
			flat_captures->Reference(*captures);
			flat_captures->Flatten();
			captures = flat_captures.get();
		}
		if (!capture_types.empty()) {
			auto &entries = StructVector::GetEntries(*captures);
			SelectionVector capture_sel;
			for (idx_t c = 0; c < capture_types.size(); c++) {
				auto &target = chunk.data[parameter_count + c];
				auto &entry = entries[c];
				if (entry.GetVectorType() == VectorType::CONSTANT_VECTOR || captures_in_order) {
					read_rows(target, entry, nullptr);
					continue;
				}
				if (!capture_sel.data()) {
					capture_sel.Initialize(count);
					for (idx_t i = 0; i < count; i++) {
						capture_sel.set_index(i, capture_rows[i]);
					}
				}
				read_rows(target, entry, &capture_sel);
			}
		}
		chunk.SetChildCardinality(count);
		Run(chunk, result);
	}

private:
	void CheckResult(const Vector &result) const {
		auto &return_type = source->expression->GetReturnType();
		if (result.GetType() != return_type) {
			throw InvalidInputException("The result vector is of type %s, the expression returns %s",
			                            result.GetType().ToString(), return_type.ToString());
		}
	}

	static void CheckCount(idx_t count) {
		if (count > STANDARD_VECTOR_SIZE) {
			throw InvalidInputException("A batch of %llu rows exceeds the vector size of %llu rows", count,
			                            idx_t(STANDARD_VECTOR_SIZE));
		}
	}

	//! Checks the rows read from a vector, and returns whether they are its first `count` rows in order
	static bool CheckRows(const idx_t *rows, idx_t count, idx_t size, const char *what) {
		if (!rows) {
			if (count > size) {
				throw InvalidInputException("The %llu rows exceed the %llu rows of a %s vector", count, size, what);
			}
			return true;
		}
		bool in_order = true;
		for (idx_t i = 0; i < count; i++) {
			if (rows[i] >= size) {
				throw InvalidInputException("Row %llu of a %s vector is out of range: it has %llu rows", rows[i], what,
				                            size);
			}
			in_order = in_order && rows[i] == i;
		}
		return in_order;
	}

	void Run(DataChunk &chunk, Vector &result) {
		// a fresh vector per call, so that a result handed out earlier is never overwritten
		Vector output(source->expression->GetReturnType());
		executor.ExecuteExpression(chunk, output);
		result.Reference(output);
	}

private:
	unique_ptr<CV2BoundExpression> source;
	vector<LogicalType> input_types;
	//! The type of the capture vector: a TUPLE of the capture types
	LogicalType capture_type;
	ExpressionExecutor executor;
	//! The chunk of the lambda's inputs, reused across calls
	DataChunk lambda_chunk;
	//! Per parameter of the last call: whether it reads its first `count` rows in order
	vector<bool> parameter_in_order;
};

static auto Convert(duckdb_v2_bound_expression_executor_handle executor) -> CV2BoundExpressionExecutor * {
	return reinterpret_cast<CV2BoundExpressionExecutor *>(executor);
}
static auto Convert(CV2BoundExpressionExecutor *executor) -> duckdb_v2_bound_expression_executor_handle {
	return reinterpret_cast<duckdb_v2_bound_expression_executor_handle>(executor);
}

static auto CreateCollationKey(ClientContext &context, const LogicalType &type) -> unique_ptr<CV2BoundExpression> {
	if (IsSignatureOnlyType(type)) {
		throw InvalidInputException("A collation key needs a concrete type, not %s", type.ToString());
	}
	CheckNoWildcardType(type, "A collation key type");
	unique_ptr<Expression> key = make_uniq<BoundReferenceExpression>(type, 0U);
	ExpressionBinder::PushCollation(context, key, type);
	return make_uniq<CV2BoundExpression>(vector<LogicalType> {type}, vector<LogicalType>(), std::move(key));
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
	return WithErrorHandler(err, [&]() { *out_expression = Convert(Convert(expression)->Copy().release()); });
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

DUCKDB_V2_ERROR duckdb_v2_bound_expression_get_parameter_count(duckdb_v2_bound_expression_handle expression,
                                                               idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(expression)->parameter_types.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_get_parameter_type(duckdb_v2_bound_expression_handle expression, idx_t index,
                                                              duckdb_v2_logical_type_handle *type,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &parameter_types = Convert(expression)->parameter_types;
		if (index >= parameter_types.size()) {
			throw duckdb::InvalidInputException("Parameter index %llu is out of range: the expression has %llu", index,
			                                    parameter_types.size());
		}
		*type = Convert(parameter_types[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_is_equal(duckdb_v2_bound_expression_handle left,
                                                    duckdb_v2_bound_expression_handle right, bool *result,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(left);
	DUCKDB_CHECK_ARG(right);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err, [&]() { *result = Convert(left)->Equals(*Convert(right)); });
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

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_execute_lambda(
    duckdb_v2_bound_expression_executor_handle executor, idx_t count, const duckdb_v2_vector_handle *parameters,
    const idx_t *parameter_rows, idx_t parameter_count, duckdb_v2_vector_handle captures, const idx_t *capture_rows,
    duckdb_v2_vector_handle result, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(result);
	if (parameter_count > 0) {
		DUCKDB_CHECK_ARG(parameters);
	}
	return WithErrorHandler(err, [&]() {
		duckdb::vector<const duckdb::Vector *> parameter_vectors;
		for (idx_t p = 0; p < parameter_count; p++) {
			parameter_vectors.push_back(parameters[p] ? Convert(parameters[p]) : nullptr);
		}
		Convert(executor)->ExecuteLambda(count, parameter_vectors.data(), parameter_rows, parameter_count,
		                                 captures ? Convert(captures) : nullptr, capture_rows, *Convert(result));
	});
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
