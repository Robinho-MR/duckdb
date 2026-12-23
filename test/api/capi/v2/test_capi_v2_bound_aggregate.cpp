#include "test_capi_v2.hpp"

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 bound aggregate tests: `ba_aggr(list, name, extra...)` binds the catalog aggregate `name` over the elements of
// its list argument, keeps it in its bind data, creates an executor in its init callback and runs the aggregate over
// the lists of each chunk, as list_aggregate does.
//
// Callbacks avoid Catch assertions, as a REQUIRE would throw through the C callback boundary. They latch what they
// observe into file-scope statics, which the test asserts on after the query.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

void BaDestroyAggregate(void *data) {
	auto aggregate = static_cast<duckdb_v2_bound_expression_handle>(data);
	duckdb_v2_bound_expression_destroy(&aggregate);
}

bool BaAggregatesEqual(void *a, void *b) {
	bool equal = false;
	auto rc = duckdb_v2_bound_expression_is_equal(static_cast<duckdb_v2_bound_expression_handle>(a),
	                                              static_cast<duckdb_v2_bound_expression_handle>(b), &equal, nullptr);
	return rc == DUCKDB_V2_ERROR_NONE && equal;
}

void BaDestroyExecutor(void *data) {
	auto executor = static_cast<duckdb_v2_bound_expression_executor_handle>(data);
	duckdb_v2_bound_expression_executor_destroy(&executor);
}

void BaSetError(duckdb_v2_error_info_handle *err, DUCKDB_V2_ERROR code, std::string_view text) {
	duckdb_v2_error_info_set_code(*err, code);
	duckdb_v2_error_info_set_text(*err, text.data(), text.size());
}

//! What the bind callbacks observe
struct BaBindProbe {
	bool enabled = false;
	bool ran = false;
	DUCKDB_V2_ERROR empty_name_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR bad_index_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_type_rc = DUCKDB_V2_ERROR_NONE;
	idx_t parameter_count = 0;
	std::string parameter_type;
	std::string return_type;
	//! A collation key of VARCHAR, which is no aggregate; owned
	duckdb_v2_bound_expression_handle key = nullptr;
	//! The aggregate of the probed call; owned
	duckdb_v2_bound_expression_handle aggregate = nullptr;
};

BaBindProbe ba_bind_probe;

//! The element type of a list type; any other type stands for itself, e.g. that of an unresolved parameter
DUCKDB_V2_ERROR BaElementType(duckdb_v2_logical_type_handle type, duckdb_v2_logical_type_handle *element,
                              duckdb_v2_error_info_handle *err) {
	DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
	auto rc = duckdb_v2_logical_type_get_id(type, &id, err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return rc;
	}
	if (id != DUCKDB_V2_LOGICAL_TYPE_ID_LIST) {
		return duckdb_v2_logical_type_copy(type, element, err);
	}
	const char *param_name = nullptr;
	idx_t param_name_length = 0;
	duckdb_v2_value_handle param = nullptr;
	rc = duckdb_v2_logical_type_get_param(type, 0, &param_name, &param_name_length, &param, err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return rc;
	}
	rc = duckdb_v2_value_get_type(param, element, err);
	duckdb_v2_value_destroy(&param);
	return rc;
}

//! Binds the aggregate named by argument 1 over the elements of argument 0, with the arguments after them
DUCKDB_V2_ERROR BaCreateAggregate(duckdb_v2_function_bind_info_handle info,
                                  duckdb_v2_bound_expression_handle *aggregate, duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle list_type = nullptr;
	auto rc = duckdb_v2_function_bind_get_arg_type(info, 0, &list_type, err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return rc;
	}
	duckdb_v2_logical_type_handle element_type = nullptr;
	rc = BaElementType(list_type, &element_type, err);
	duckdb_v2_logical_type_destroy(&list_type);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return rc;
	}
	duckdb_v2_value_handle name_value = nullptr;
	rc = duckdb_v2_function_bind_get_arg_value(info, 1, &name_value, err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_logical_type_destroy(&element_type);
		return rc;
	}
	const char *name = nullptr;
	idx_t name_length = 0;
	rc = duckdb_v2_value_get_varchar(name_value, &name, &name_length, err);
	idx_t fixed = 0;
	idx_t variadic = 0;
	if (rc == DUCKDB_V2_ERROR_NONE) {
		rc = duckdb_v2_function_bind_get_arg_count(info, &fixed, &variadic, nullptr, nullptr, err);
	}
	if (rc == DUCKDB_V2_ERROR_NONE) {
		std::vector<idx_t> extra;
		for (idx_t i = 2; i < fixed + variadic; i++) {
			extra.push_back(i);
		}
		if (ba_bind_probe.enabled && !ba_bind_probe.ran) {
			ba_bind_probe.ran = true;
			duckdb_v2_bound_expression_handle unused = nullptr;
			ba_bind_probe.empty_name_rc =
			    duckdb_v2_function_bind_create_aggregate(info, "", 0, &element_type, 1, nullptr, 0, &unused, nullptr);
			const idx_t bad_index = fixed + variadic;
			ba_bind_probe.bad_index_rc = duckdb_v2_function_bind_create_aggregate(
			    info, name, name_length, &element_type, 1, &bad_index, 1, &unused, nullptr);
			duckdb_v2_logical_type_handle null_type = nullptr;
			ba_bind_probe.null_type_rc = duckdb_v2_function_bind_create_aggregate(info, name, name_length, &null_type,
			                                                                      1, nullptr, 0, &unused, nullptr);
			duckdb_v2_logical_type_handle varchar = nullptr;
			if (duckdb_v2_function_bind_get_arg_type(info, 1, &varchar, nullptr) == DUCKDB_V2_ERROR_NONE) {
				duckdb_v2_function_bind_create_collation_key(info, varchar, &ba_bind_probe.key, nullptr);
			}
			duckdb_v2_logical_type_destroy(&varchar);
		}
		rc = duckdb_v2_function_bind_create_aggregate(info, name, name_length, &element_type, 1, extra.data(),
		                                              extra.size(), aggregate, err);
		if (rc == DUCKDB_V2_ERROR_NONE && ba_bind_probe.enabled && !ba_bind_probe.aggregate) {
			duckdb_v2_function_bind_create_aggregate(info, name, name_length, &element_type, 1, extra.data(),
			                                         extra.size(), &ba_bind_probe.aggregate, nullptr);
		}
	}
	duckdb_v2_value_destroy(&name_value);
	duckdb_v2_logical_type_destroy(&element_type);
	return rc;
}

void BaResolveTypes(duckdb_v2_function_bind_info_handle info,
                    duckdb_v2_scalar_function_resolve_types_info_handle result, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	duckdb_v2_bound_expression_handle aggregate = nullptr;
	if (BaCreateAggregate(info, &aggregate, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_logical_type_handle return_type = nullptr;
	if (duckdb_v2_bound_expression_get_return_type(aggregate, &return_type, err) == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_scalar_function_resolve_types_set_return_type(result, return_type, err);
	}
	if (ba_bind_probe.enabled) {
		ba_bind_probe.return_type = Render(return_type);
		duckdb_v2_bound_expression_get_parameter_count(aggregate, &ba_bind_probe.parameter_count, nullptr);
		duckdb_v2_logical_type_handle parameter_type = nullptr;
		if (duckdb_v2_bound_expression_get_parameter_type(aggregate, 0, &parameter_type, nullptr) ==
		    DUCKDB_V2_ERROR_NONE) {
			ba_bind_probe.parameter_type = Render(parameter_type);
		}
		duckdb_v2_logical_type_destroy(&parameter_type);
	}
	duckdb_v2_logical_type_destroy(&return_type);
	duckdb_v2_bound_expression_destroy(&aggregate);
}

void BaBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
            duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_bound_expression_handle aggregate = nullptr;
	if (BaCreateAggregate(info, &aggregate, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque bind_data = {aggregate, BaDestroyAggregate, BaAggregatesEqual};
	duckdb_v2_scalar_function_bind_set_bind_data(result, &bind_data, err);
}

void BaInit(duckdb_v2_scalar_function_init_info_handle info, duckdb_v2_context_handle context,
            duckdb_v2_error_info_handle *err) {
	void *aggregate = nullptr;
	if (duckdb_v2_scalar_function_init_get_bind_data(info, &aggregate, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_bound_expression_executor_handle executor = nullptr;
	if (duckdb_v2_bound_expression_executor_create(static_cast<duckdb_v2_bound_expression_handle>(aggregate), context,
	                                               &executor, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque init_data = {executor, BaDestroyExecutor, nullptr};
	duckdb_v2_scalar_function_init_set_init_data(info, &init_data, err);
}

//! The edge cases of the execution, run on the first chunk when enabled
struct BaExecProbe {
	bool enabled = false;
	bool ran = false;
	DUCKDB_V2_ERROR execute_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR execute_lambda_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR no_inputs_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR null_input_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wrong_input_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR wrong_result_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR past_end_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR too_many_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR zero_rc = DUCKDB_V2_ERROR_API;
	DUCKDB_V2_ERROR not_aggregate_rc = DUCKDB_V2_ERROR_NONE;
	//! An aggregate executor created without a context, and a non-aggregate one
	DUCKDB_V2_ERROR no_context_rc = DUCKDB_V2_ERROR_API;
	std::string no_context_value;
	DUCKDB_V2_ERROR key_no_context_rc = DUCKDB_V2_ERROR_NONE;
	idx_t zero_size_before = 0;
	idx_t zero_size_after = 0;
	idx_t too_many_count = 0;
	idx_t too_many_size_before = 0;
	idx_t too_many_size_after = 0;
	//! The results of overlapping groups and groups out of order: rows [0, 3), [1, 3), [0, 0) and [2, 3) of a list
	std::vector<std::string> overlapping;
	idx_t overlapping_size = 0;
};

BaExecProbe ba_exec_probe;

void BaRunExecProbe(duckdb_v2_bound_expression_executor_handle executor, duckdb_v2_vector_handle elements,
                    const duckdb_v2_list_entry &first, duckdb_v2_vector_handle result,
                    duckdb_v2_context_handle context) {
	ba_exec_probe.ran = true;
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	idx_t element_count = 0;
	duckdb_v2_vector_get_size(elements, &element_count, nullptr);
	duckdb_v2_list_entry group = {0, element_count};

	ba_exec_probe.execute_rc =
	    duckdb_v2_bound_expression_executor_execute(executor, elements, 0, element_count, result, nullptr);
	ba_exec_probe.execute_lambda_rc = duckdb_v2_bound_expression_executor_execute_lambda(
	    executor, element_count, &elements, nullptr, 1, nullptr, nullptr, result, nullptr);
	ba_exec_probe.no_inputs_rc =
	    duckdb_v2_bound_expression_executor_execute_aggregate(executor, nullptr, 0, &group, 1, result, nullptr);
	duckdb_v2_vector_handle null_input = nullptr;
	ba_exec_probe.null_input_rc =
	    duckdb_v2_bound_expression_executor_execute_aggregate(executor, &null_input, 1, &group, 1, result, nullptr);

	// a VARCHAR input and a VARCHAR result, for an aggregate of BIGINT returning HUGEINT
	auto varchar = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	duckdb_v2_data_chunk_handle varchar_chunk = nullptr;
	duckdb_v2_data_chunk_create(factory, &varchar, 1, &varchar_chunk, nullptr);
	duckdb_v2_vector_handle varchar_vector = nullptr;
	duckdb_v2_data_chunk_get_vector(varchar_chunk, 0, &varchar_vector, nullptr);
	duckdb_v2_vector_set_size(varchar_vector, element_count, nullptr);
	ba_exec_probe.wrong_input_rc =
	    duckdb_v2_bound_expression_executor_execute_aggregate(executor, &varchar_vector, 1, &group, 1, result, nullptr);
	ba_exec_probe.wrong_result_rc = duckdb_v2_bound_expression_executor_execute_aggregate(
	    executor, &elements, 1, &group, 1, varchar_vector, nullptr);

	duckdb_v2_list_entry past_end = {1, element_count};
	ba_exec_probe.past_end_rc =
	    duckdb_v2_bound_expression_executor_execute_aggregate(executor, &elements, 1, &past_end, 1, result, nullptr);
	// more groups than a vector holds fail as a whole, without writing the groups that would fit
	ba_exec_probe.too_many_count = std::max<idx_t>(3000, STANDARD_VECTOR_SIZE + 1);
	std::vector<duckdb_v2_list_entry> too_many(ba_exec_probe.too_many_count, duckdb_v2_list_entry {0, 1});
	duckdb_v2_vector_get_size(result, &ba_exec_probe.too_many_size_before, nullptr);
	ba_exec_probe.too_many_rc = duckdb_v2_bound_expression_executor_execute_aggregate(
	    executor, &elements, 1, too_many.data(), too_many.size(), result, nullptr);
	duckdb_v2_vector_get_size(result, &ba_exec_probe.too_many_size_after, nullptr);
	duckdb_v2_vector_get_size(result, &ba_exec_probe.zero_size_before, nullptr);
	ba_exec_probe.zero_rc =
	    duckdb_v2_bound_expression_executor_execute_aggregate(executor, &elements, 1, nullptr, 0, result, nullptr);
	duckdb_v2_vector_get_size(result, &ba_exec_probe.zero_size_after, nullptr);

	// an executor of an expression that is not an aggregate refuses to run one
	duckdb_v2_bound_expression_executor_handle key_executor = nullptr;
	ba_exec_probe.not_aggregate_rc = DUCKDB_V2_ERROR_NONE;
	if (ba_bind_probe.key && duckdb_v2_bound_expression_executor_create(ba_bind_probe.key, context, &key_executor,
	                                                                    nullptr) == DUCKDB_V2_ERROR_NONE) {
		ba_exec_probe.not_aggregate_rc = duckdb_v2_bound_expression_executor_execute_aggregate(
		    key_executor, &varchar_vector, 1, &group, 1, result, nullptr);
	}
	duckdb_v2_bound_expression_executor_destroy(&key_executor);
	if (ba_bind_probe.key) {
		ba_exec_probe.key_no_context_rc =
		    duckdb_v2_bound_expression_executor_create(ba_bind_probe.key, nullptr, &key_executor, nullptr);
		duckdb_v2_bound_expression_executor_destroy(&key_executor);
	}
	if (ba_bind_probe.aggregate) {
		duckdb_v2_bound_expression_executor_handle no_context = nullptr;
		ba_exec_probe.no_context_rc =
		    duckdb_v2_bound_expression_executor_create(ba_bind_probe.aggregate, nullptr, &no_context, nullptr);
		if (ba_exec_probe.no_context_rc == DUCKDB_V2_ERROR_NONE) {
			duckdb_v2_logical_type_handle result_type = nullptr;
			duckdb_v2_vector_get_logical_type(result, &result_type, nullptr);
			duckdb_v2_data_chunk_handle out_chunk = nullptr;
			duckdb_v2_data_chunk_create(factory, &result_type, 1, &out_chunk, nullptr);
			duckdb_v2_vector_handle out = nullptr;
			duckdb_v2_data_chunk_get_vector(out_chunk, 0, &out, nullptr);
			ba_exec_probe.no_context_rc = duckdb_v2_bound_expression_executor_execute_aggregate(
			    no_context, &elements, 1, &group, 1, out, nullptr);
			if (ba_exec_probe.no_context_rc == DUCKDB_V2_ERROR_NONE) {
				duckdb_v2_value_handle value = nullptr;
				duckdb_v2_vector_get_value(out, 0, &value, nullptr);
				ba_exec_probe.no_context_value = Render(value);
				duckdb_v2_value_destroy(&value);
			}
			duckdb_v2_data_chunk_destroy(&out_chunk);
			duckdb_v2_logical_type_destroy(&result_type);
		}
		duckdb_v2_bound_expression_executor_destroy(&no_context);
	}
	duckdb_v2_data_chunk_destroy(&varchar_chunk);
	duckdb_v2_logical_type_destroy(&varchar);

	// groups may overlap, come in any order and be empty
	if (first.length >= 3) {
		const auto base = first.offset;
		duckdb_v2_list_entry groups[] = {{base, 3}, {base + 1, 2}, {base, 0}, {base + 2, 1}};
		duckdb_v2_logical_type_handle result_type = nullptr;
		duckdb_v2_vector_get_logical_type(result, &result_type, nullptr);
		duckdb_v2_data_chunk_handle out_chunk = nullptr;
		duckdb_v2_data_chunk_create(factory, &result_type, 1, &out_chunk, nullptr);
		duckdb_v2_vector_handle out = nullptr;
		duckdb_v2_data_chunk_get_vector(out_chunk, 0, &out, nullptr);
		if (duckdb_v2_bound_expression_executor_execute_aggregate(executor, &elements, 1, groups, 4, out, nullptr) ==
		    DUCKDB_V2_ERROR_NONE) {
			duckdb_v2_vector_get_size(out, &ba_exec_probe.overlapping_size, nullptr);
			for (idx_t i = 0; i < 4; i++) {
				duckdb_v2_value_handle value = nullptr;
				duckdb_v2_vector_get_value(out, i, &value, nullptr);
				ba_exec_probe.overlapping.push_back(Render(value));
				duckdb_v2_value_destroy(&value);
			}
		}
		duckdb_v2_data_chunk_destroy(&out_chunk);
		duckdb_v2_logical_type_destroy(&result_type);
	}
}

void BaExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
            duckdb_v2_error_info_handle *err) {
	void *executor_data = nullptr;
	duckdb_v2_vector_handle lists = nullptr;
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	if (duckdb_v2_scalar_function_exec_get_init_data(info, &executor_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_arg(info, 0, &lists, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_scalar_function_exec_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto executor = static_cast<duckdb_v2_bound_expression_executor_handle>(executor_data);
	DUCKDB_V2_VECTOR_TYPE vector_type = DUCKDB_V2_VECTOR_TYPE_OTHER;
	if (duckdb_v2_vector_get_vector_type(lists, &vector_type, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (vector_type != DUCKDB_V2_VECTOR_TYPE_FLAT && vector_type != DUCKDB_V2_VECTOR_TYPE_CONSTANT &&
	    duckdb_v2_vector_flatten(lists, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_handle elements = nullptr;
	if (duckdb_v2_vector_get_view(lists, &view, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_child(lists, 0, &elements, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto *entries = static_cast<const duckdb_v2_list_entry *>(view.data);
	std::vector<duckdb_v2_list_entry> groups(count, duckdb_v2_list_entry {0, 0});
	std::vector<idx_t> null_rows;
	for (idx_t row = 0; row < count; row++) {
		auto index = SelAt(view.sel, row);
		if (!RowValid(view, index)) {
			null_rows.push_back(row);
			continue;
		}
		groups[row] = entries[index];
	}
	if (ba_exec_probe.enabled && !ba_exec_probe.ran && count > 0) {
		BaRunExecProbe(executor, elements, groups[0], result, context);
	}
	if (duckdb_v2_bound_expression_executor_execute_aggregate(executor, &elements, 1, groups.data(), count, result,
	                                                          err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (auto row : null_rows) {
		if (duckdb_v2_vector_set_null(result, row, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

// Registers `ba_aggr(list ANY, name VARCHAR, extra ANY...) -> ANY`.
void RegisterBaAggr(EnvFixture &fx) {
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "ba_aggr";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "list", 4, any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "name", 4, varchar, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "extra", 5, any, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_VARIADIC,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, any, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
	                                               DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_resolve_types_callback(function, BaResolveTypes, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_bind_callback(function, BaBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_init_callback(function, BaInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, BaExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&varchar);
	duckdb_v2_logical_type_destroy(&any);
}

//----------------------------------------------------------------------------------------------------------------------
// ba_counted(BIGINT) -> BIGINT: a sum that counts its state inits and destroys, and fails on the value -1
//----------------------------------------------------------------------------------------------------------------------

//! Updated from every thread running the query
struct BaCounts {
	std::atomic<idx_t> inits {0};
	std::atomic<idx_t> destroys {0};
	std::atomic<idx_t> updates {0};

	void Reset() {
		inits = 0;
		destroys = 0;
		updates = 0;
	}
};

BaCounts ba_counts;

void BaCountedSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int64_t), err);
}

void BaCountedInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
	ba_counts.inits += count;
}

void BaCountedUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle arg = nullptr;
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_update_get_arg(info, 0, &arg, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view view {};
	if (duckdb_v2_vector_get_view(arg, &view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	ba_counts.updates++;
	const auto *data = static_cast<const int64_t *>(view.data);
	for (idx_t i = 0; i < count; i++) {
		auto index = SelAt(view.sel, i);
		if (!RowValid(view, index)) {
			continue;
		}
		if (data[index] == -1) {
			BaSetError(err, DUCKDB_V2_ERROR_INPUT_INVALID, "ba_counted met the marker value");
			return;
		}
		*static_cast<int64_t *>(states[i]) += data[index];
	}
}

void BaCountedCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	void **sources = nullptr;
	void **targets = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_combine_get_sources(info, &sources, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_targets(info, &targets, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void BaCountedFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	idx_t offset = 0;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_aggregate_function_finalize_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result_offset(info, &offset, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	void *raw = nullptr;
	if (duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int64_t *>(raw)[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

void BaCountedDestroy(duckdb_v2_aggregate_function_destroy_info_handle info, duckdb_v2_error_info_handle *err) {
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_destroy_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	ba_counts.destroys += count;
}

void RegisterBaCounted(EnvFixture &fx) {
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "ba_counted";
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, "x", 1, bigint, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, BaCountedSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, BaCountedInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, BaCountedUpdate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, BaCountedCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, BaCountedFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_destroy_callback(function, BaCountedDestroy, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&bigint);
}

//----------------------------------------------------------------------------------------------------------------------
// Query helpers
//----------------------------------------------------------------------------------------------------------------------

// Renders the first cell of a query as text.
std::string BaQueryCell(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	duckdb_v2_data_chunk_handle chunk = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	while (rc == DUCKDB_V2_ERROR_NONE && !chunk) {
		DUCKDB_V2_RESULT_STEP_STATUS status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		if (rc != DUCKDB_V2_ERROR_NONE || chunk || status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED ||
		    status == DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
			break;
		}
		if (status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	if (rc != DUCKDB_V2_ERROR_NONE || !chunk) {
		std::string message;
		if (err) {
			const char *text = nullptr;
			idx_t text_length = 0;
			duckdb_v2_error_info_get_text(err, &text, &text_length);
			message = std::string(text, text_length);
		}
		duckdb_v2_error_info_destroy(&err);
		duckdb_v2_data_chunk_destroy(&chunk);
		duckdb_v2_result_destroy(&result);
		FAIL(sql << " failed with " << static_cast<int>(rc) << ": " << message);
	}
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

// The message of a failing query, or the empty string when it succeeded
std::string BaQueryError(duckdb_v2_connection_handle conn, std::string_view sql) {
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

bool BaContains(const std::string &text, std::string_view part) {
	return text.find(part) != std::string::npos;
}

} // namespace

//----------------------------------------------------------------------------------------------------------------------
// Tests
//----------------------------------------------------------------------------------------------------------------------

TEST_CASE("V2 bound aggregate runs a catalog aggregate over each list", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([1, 2, 3], 'sum')") == "6");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(['b', 'c', 'a'], 'min')") == "a");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([1, NULL, 3], 'count')") == "2");
	// an input is cast to the overload's parameter within the aggregate
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([1.5, 2.5]::FLOAT[], 'avg')") == "2.0");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([1, 2]::TINYINT[], 'sum')") == "3");

	// an empty group gives the aggregate's result for no rows, a NULL list gives NULL
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([]::INTEGER[], 'sum')") == "NULL");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([]::INTEGER[], 'count')") == "0");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(NULL::INTEGER[], 'count')") == "NULL");
	REQUIRE(BaQueryCell(fx.conn, "SELECT string_agg(coalesce(ba_aggr(l, 'count')::VARCHAR, 'N'), ',' ORDER BY i) "
	                             "FROM (VALUES (1, [1, 2]), (2, NULL), (3, []), (4, [5])) t(i, l)") == "2,N,0,1");

	// the arguments after the inputs are passed to the aggregate as constants
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([5, 1, 4, 2, 3], 'quantile_disc', 0.5)") == "3");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(['a', 'b', 'c'], 'string_agg', '|')") == "a|b|c");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([3, 1, 2], 'min', 2)") == "[1, 2]");

	// many lists of a chunk, and lists longer than a vector
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(list(i), 'sum') FROM range(10000) t(i)") == "49995000");
	REQUIRE(BaQueryCell(fx.conn, "SELECT sum(ba_aggr(l, 'count')) FROM (SELECT list(i) l FROM range(100000) t(i) "
	                             "GROUP BY i % 3000)") == "100000");
	REQUIRE(BaQueryCell(fx.conn, "SELECT bool_and(ba_aggr(l, 'sum') = s) FROM (SELECT list(i) l, sum(i) s FROM "
	                             "range(50000) t(i) GROUP BY i % 7)") == "true");
	// a constant list
	REQUIRE(BaQueryCell(fx.conn, "SELECT sum(ba_aggr([1, 2, 3], 'sum')) FROM range(5000)") == "30000");
	// a holistic aggregate
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(list(i), 'median') FROM range(5001) t(i)") == "2500.0");
}

TEST_CASE("V2 bound aggregate passes the rows of a group in order", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(['c', 'a', 'b'], 'string_agg', ',')") == "c,a,b");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([3, 1, 2], 'first')") == "3");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([3, 1, 2], 'last')") == "2");
	// one list longer than a vector, updated in several batches
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(list(i::VARCHAR ORDER BY i DESC), 'string_agg', ',') = "
	                             "string_agg(i::VARCHAR, ',' ORDER BY i DESC) FROM range(5000) t(i)") == "true");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(list(i ORDER BY i DESC), 'first') FROM range(5000) t(i)") == "4999");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(list(i ORDER BY i DESC), 'last') FROM range(5000) t(i)") == "0");
	// several long lists in a chunk, whose batches span list boundaries
	REQUIRE(BaQueryCell(fx.conn,
	                    "SELECT bool_and(ba_aggr(l, 'string_agg', ',') = array_to_string(l, ',')) FROM "
	                    "(SELECT list(i::VARCHAR ORDER BY i DESC) l FROM range(20000) t(i) GROUP BY i % 7)") == "true");
}

TEST_CASE("V2 bound aggregate reports the errors of the aggregate's bind", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([1], 'nosuch_aggregate')"), "does not exist"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([1], 'abs')"), "abs is not an aggregate function"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([1], 'corr')"), "No matching aggregate function"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([1, 2], 'quantile')"), "requires a range argument"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([1, 2], 'quantile', i) FROM range(3) t(i)"),
	                   "must be a constant expression"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([0, 1, 2], 'arg_min', i) FROM range(3) t(i)"),
	                   "extra arguments must be constant"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr([1], 'count_star')"), "No matching aggregate function"));
}

TEST_CASE("V2 bound aggregate looks the aggregate up before a parameter is resolved", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	REQUIRE(BaContains(BaQueryError(fx.conn, "PREPARE ba_nosuch AS SELECT ba_aggr(?, 'nosuch_aggregate')"),
	                   "does not exist"));
	REQUIRE(BaContains(BaQueryError(fx.conn, "PREPARE ba_abs AS SELECT ba_aggr(?, 'abs')"),
	                   "abs is not an aggregate function"));
	REQUIRE(BaQueryError(fx.conn, "PREPARE ba_min AS SELECT ba_aggr(?, 'min')").empty());
	REQUIRE(BaQueryCell(fx.conn, "EXECUTE ba_min([3, 1, 2])") == "1");
	REQUIRE(BaQueryCell(fx.conn, "EXECUTE ba_min(['b', 'a'])") == "a");
}

TEST_CASE("V2 bound aggregate refuses invalid calls", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	duckdb_v2_bound_expression_destroy(&ba_bind_probe.key);
	duckdb_v2_bound_expression_destroy(&ba_bind_probe.aggregate);
	ba_bind_probe = BaBindProbe();
	ba_bind_probe.enabled = true;
	ba_exec_probe = BaExecProbe();
	ba_exec_probe.enabled = true;
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr([1, 2, 3]::BIGINT[], 'sum')") == "6");
	ba_bind_probe.enabled = false;
	ba_exec_probe.enabled = false;

	REQUIRE(ba_bind_probe.ran);
	REQUIRE(ba_bind_probe.empty_name_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_bind_probe.bad_index_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_bind_probe.null_type_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_bind_probe.parameter_count == 1);
	REQUIRE(ba_bind_probe.parameter_type == "BIGINT");
	REQUIRE(ba_bind_probe.return_type == "HUGEINT");

	REQUIRE(ba_exec_probe.ran);
	REQUIRE(ba_exec_probe.execute_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.execute_lambda_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.no_inputs_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.null_input_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.wrong_input_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.wrong_result_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.past_end_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.too_many_count > STANDARD_VECTOR_SIZE);
	REQUIRE(ba_exec_probe.too_many_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.too_many_size_after == ba_exec_probe.too_many_size_before);
	REQUIRE(ba_exec_probe.zero_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(ba_exec_probe.zero_size_after == ba_exec_probe.zero_size_before);
	REQUIRE(ba_bind_probe.key != nullptr);
	REQUIRE(ba_exec_probe.not_aggregate_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.key_no_context_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(ba_exec_probe.no_context_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(ba_exec_probe.no_context_value == "6");
	duckdb_v2_bound_expression_destroy(&ba_bind_probe.key);
	duckdb_v2_bound_expression_destroy(&ba_bind_probe.aggregate);
	REQUIRE(ba_exec_probe.overlapping_size == 4);
	REQUIRE(ba_exec_probe.overlapping == std::vector<std::string> {"6", "5", "NULL", "3"});
}

TEST_CASE("V2 bound aggregate reads its inputs as passed", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	// string_agg's bind replaces its input by NULL for a NULL separator; the input is read as passed regardless
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(['a', 'b'], 'string_agg', NULL)") == "a,b");
	REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(['a', 'b'], 'string_agg', NULL::VARCHAR)") == "a,b");
	REQUIRE(BaQueryCell(fx.conn, "SELECT string_agg(x, NULL) FROM (VALUES ('a'), ('b')) t(x)") == "NULL");
}

TEST_CASE("V2 bound aggregate maintains the keys of an index without a client context", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);

	REQUIRE(BaQueryError(fx.conn, "CREATE TABLE ba_keys (a BIGINT)").empty());
	REQUIRE(BaQueryError(fx.conn, "INSERT INTO ba_keys VALUES (1), (2)").empty());
	REQUIRE(BaQueryError(fx.conn, "CREATE UNIQUE INDEX ba_keys_sum ON ba_keys ((ba_aggr([a, a], 'sum')))").empty());
	REQUIRE(BaQueryError(fx.conn, "INSERT INTO ba_keys VALUES (3)").empty());
	REQUIRE(BaContains(BaQueryError(fx.conn, "INSERT INTO ba_keys VALUES (2)"), "Duplicate key"));
	REQUIRE(BaQueryCell(fx.conn, "SELECT count(*) FROM ba_keys") == "3");
}

TEST_CASE("V2 bound aggregate destroys every state it creates", "[capi_v2]") {
	EnvFixture fx;
	RegisterBaAggr(fx);
	RegisterBaCounted(fx);

	SECTION("success") {
		ba_counts.Reset();
		REQUIRE(BaQueryCell(fx.conn,
		                    "SELECT string_agg(coalesce(ba_aggr(l, 'ba_counted')::VARCHAR, 'N'), ',' ORDER "
		                    "BY i) FROM (VALUES (1, [1, 2]::BIGINT[]), (2, NULL), (3, []), (4, [5])) t(i, l)") ==
		        "3,N,0,5");
		REQUIRE(ba_counts.inits.load() == 4);
		REQUIRE(ba_counts.destroys.load() == ba_counts.inits.load());
	}
	SECTION("a group longer than a vector") {
		ba_counts.Reset();
		REQUIRE(BaQueryCell(fx.conn, "SELECT ba_aggr(list(i), 'ba_counted') FROM range(50000) t(i)") == "1249975000");
		REQUIRE(ba_counts.inits.load() == 1);
		REQUIRE(ba_counts.updates.load() > 1);
		REQUIRE(ba_counts.destroys.load() == ba_counts.inits.load());
	}
	SECTION("many groups spanning batches") {
		ba_counts.Reset();
		REQUIRE(BaQueryCell(fx.conn, "SELECT sum(ba_aggr(l, 'ba_counted')) FROM (SELECT list(i) l FROM "
		                             "range(100000) t(i) GROUP BY i % 3000)") == "4999950000");
		REQUIRE(ba_counts.inits.load() == 3000);
		REQUIRE(ba_counts.destroys.load() == ba_counts.inits.load());
	}
	SECTION("a failure in the middle of a batch") {
		ba_counts.Reset();
		REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr(l, 'ba_counted') FROM (SELECT list(CASE WHEN i = "
		                                         "3000 THEN -1 ELSE i END ORDER BY i) l FROM range(5000) t(i) GROUP "
		                                         "BY i % 4)"),
		                   "marker value"));
		REQUIRE(ba_counts.inits.load() > 0);
		REQUIRE(ba_counts.destroys.load() == ba_counts.inits.load());
	}
	SECTION("a failure in a later group") {
		ba_counts.Reset();
		REQUIRE(BaContains(BaQueryError(fx.conn, "SELECT ba_aggr(l, 'ba_counted') FROM (VALUES (1, [1, 2]::BIGINT[]), "
		                                         "(2, [3]), (3, [4, -1, 5]), (4, [6])) t(i, l)"),
		                   "marker value"));
		REQUIRE(ba_counts.inits.load() > 0);
		REQUIRE(ba_counts.destroys.load() == ba_counts.inits.load());
	}
}

} // namespace test_capi_v2
