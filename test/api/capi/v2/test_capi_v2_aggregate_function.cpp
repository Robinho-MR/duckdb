#include "test_capi_v2.hpp"

#include <atomic>
#include <cstring>

// ---------------------------------------------------------------------------
// V2 aggregate function tests: build a function on a connection, configure
// its signature, register it, and call it through SQL.
//
// Callbacks avoid Catch assertions: a REQUIRE would throw through the C
// callback boundary into the engine. On failure they populate the provided
// error slot and return; the failure then surfaces as a query error that the
// test asserts on. Cross-callback observations are latched into file-scope
// statics and asserted after the query.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// Create an aggregate function on the connection with the given name.
duckdb_v2_aggregate_function_handle MakeAggregate(duckdb_v2_connection_handle conn, std::string_view name) {
	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	return function;
}

// The function's borrowed signature.
duckdb_v2_function_signature_handle AggSigOf(duckdb_v2_aggregate_function_handle function) {
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(sig != nullptr);
	return sig;
}

void AggSigParam(duckdb_v2_function_signature_handle sig, std::string_view name, duckdb_v2_logical_type_handle type) {
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, name.data(), name.size(), type, nullptr,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
}

// Run a query and read the BIGINT cell of the first row in column `col`.
int64_t AggQueryI64(duckdb_v2_connection_handle conn, std::string_view sql, idx_t col = 0) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, col, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	auto out = static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

// ---------------------------------------------------------------------------
// my_sum(INTEGER) -> BIGINT: an int64 running sum kept in each state.
// ---------------------------------------------------------------------------

void SumSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int64_t), err);
}

void SumInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void SumUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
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
	const auto *data = static_cast<const int32_t *>(view.data);
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(states[i]) += data[SelAt(view.sel, i)];
	}
	// The count is the exclusive bound: index `count` of the argument vectors
	// is refused.
	idx_t arg_count = 0;
	if (duckdb_v2_aggregate_function_update_get_arg_count(info, &arg_count, nullptr, nullptr, nullptr, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_handle past_the_end = nullptr;
	if (duckdb_v2_aggregate_function_update_get_arg(info, arg_count, &past_the_end, nullptr) !=
	    DUCKDB_V2_ERROR_INPUT_INVALID) {
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_API);
		std::string_view text_str = "past-the-end argument vector index was not refused";
		duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
	}
}

void SumCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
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

void SumFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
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
	auto *out_data = static_cast<int64_t *>(raw);
	for (idx_t i = 0; i < count; i++) {
		out_data[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

// Like SumFinalize, plus one: an aggregate that differs from my_sum only in its finalize callback.
void SumPlusOneFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	SumFinalize(info, err);
	duckdb_v2_vector_handle result = nullptr;
	idx_t count = 0;
	idx_t offset = 0;
	void *raw = nullptr;
	if (duckdb_v2_aggregate_function_finalize_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result_offset(info, &offset, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(result, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		static_cast<int64_t *>(raw)[offset + i] += 1;
	}
}

// The factories the update and combine callbacks were handed, and whether every call got the same one.
struct AggFactoryProbe {
	duckdb_v2_factory_handle update = nullptr;
	duckdb_v2_factory_handle combine = nullptr;
	bool consistent = true;
};
AggFactoryProbe agg_factory_probe;

void LatchFactory(duckdb_v2_factory_handle factory, duckdb_v2_factory_handle &latched) {
	if (!factory || (latched && latched != factory)) {
		agg_factory_probe.consistent = false;
	}
	latched = factory;
}

// SumUpdate, after taking the factory and creating a value with it.
void FactoryProbeUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_aggregate_function_update_get_factory(info, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	LatchFactory(factory, agg_factory_probe.update);
	duckdb_v2_value_handle value = nullptr;
	if (duckdb_v2_value_create_bigint(factory, 1, &value, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_value_destroy(&value);
	SumUpdate(info, err);
}

// SumCombine, after taking the factory.
void FactoryProbeCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_aggregate_function_combine_get_factory(info, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	LatchFactory(factory, agg_factory_probe.combine);
	SumCombine(info, err);
}

// Like SumFinalize, but writes every row as a value built with the finalize callback's factory.
void SumThroughFactoryFinalize(duckdb_v2_aggregate_function_finalize_info_handle info,
                               duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	idx_t offset = 0;
	duckdb_v2_vector_handle result = nullptr;
	duckdb_v2_factory_handle factory = nullptr;
	if (duckdb_v2_aggregate_function_finalize_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result_offset(info, &offset, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_factory(info, &factory, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		duckdb_v2_value_handle value = nullptr;
		if (duckdb_v2_value_create_bigint(factory, *static_cast<const int64_t *>(states[i]), &value, err) !=
		    DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto rc = duckdb_v2_vector_set_value(result, offset + i, value, err);
		duckdb_v2_value_destroy(&value);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

// Registers a sum aggregate `name`(INTEGER) -> BIGINT with the given finalize callback, and destroys the builder
// handle.
void RegisterSumAggregate(EnvFixture &fx, std::string_view name,
                          duckdb_v2_aggregate_function_finalize_callback_fn finalize = SumFinalize,
                          std::string_view alias_of = std::string_view(),
                          duckdb_v2_aggregate_function_update_callback_fn update = SumUpdate,
                          duckdb_v2_aggregate_function_combine_callback_fn combine = SumCombine) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);

	auto function = MakeAggregate(fx.conn, name);
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, update, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, combine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, finalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (!alias_of.empty()) {
		REQUIRE(duckdb_v2_aggregate_function_set_alias_of(function, alias_of.data(), alias_of.size(), nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}

	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(function == nullptr);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&bigint);
}

// Registers my_sum on the connection.
void RegisterMySum(EnvFixture &fx) {
	RegisterSumAggregate(fx, "my_sum");
}

// Noop callbacks for registration-refusal tests.
void AggNoopSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int64_t), err);
}
void AggNoopInit(duckdb_v2_aggregate_function_init_info_handle, duckdb_v2_error_info_handle *) {
}
void AggNoopUpdate(duckdb_v2_aggregate_function_update_info_handle, duckdb_v2_error_info_handle *) {
}
void AggNoopCombine(duckdb_v2_aggregate_function_combine_info_handle, duckdb_v2_error_info_handle *) {
}
void AggNoopFinalize(duckdb_v2_aggregate_function_finalize_info_handle, duckdb_v2_error_info_handle *) {
}

// Fails the query through the update callback's error slot.
void FailingUpdate(duckdb_v2_aggregate_function_update_info_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_IO_GENERAL);
	std::string_view text_str = "aggregate update failed on purpose";
	duckdb_v2_error_info_set_text(*err, text_str.data(), text_str.size());
}

// ---------------------------------------------------------------------------
// Bind / execution data-flow probes. The bind callback resolves an ANY
// return type to INTEGER and plants bind data; every later callback latches
// the bind data pointer it saw. The aggregate keeps the last int32 it saw and
// finalizes to double that value.
// ---------------------------------------------------------------------------

int agg_bind_marker = 0;
struct {
	void *user_data_in_bind = &agg_bind_marker; // expected to arrive as nullptr
	void *bind_data_in_size = nullptr;
	void *bind_data_in_init = nullptr;
	void *bind_data_in_update = nullptr;
	void *bind_data_in_combine = nullptr;
	void *bind_data_in_finalize = nullptr;
	int combine_runs = 0;
	int bind_data_destroys = 0;
} agg_flow;

void AggFlowDestroyBindData(void *) {
	agg_flow.bind_data_destroys++;
}

void AggFlowBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle result,
                 duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	if (duckdb_v2_function_bind_get_user_data(info, &agg_flow.user_data_in_bind, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_opaque bind_data = {&agg_bind_marker, AggFlowDestroyBindData, nullptr};
	if (duckdb_v2_function_bind_set_bind_data(info, &bind_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	// Resolve the declared ANY return type to a concrete INTEGER.
	duckdb_v2_logical_type_handle integer = nullptr;
	if (duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, nullptr, nullptr, nullptr, 0,
	                                          &integer, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_aggregate_function_bind_set_return_type(result, integer, err);
	duckdb_v2_logical_type_destroy(&integer);
}

void AggFlowSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	if (duckdb_v2_aggregate_function_size_get_bind_data(info, &agg_flow.bind_data_in_size, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int32_t), err);
}

void AggFlowInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	if (duckdb_v2_aggregate_function_init_get_bind_data(info, &agg_flow.bind_data_in_init, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int32_t *>(states[i]) = 0;
	}
}

void AggFlowUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	if (duckdb_v2_aggregate_function_update_get_bind_data(info, &agg_flow.bind_data_in_update, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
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
	const auto *data = static_cast<const int32_t *>(view.data);
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int32_t *>(states[i]) = data[SelAt(view.sel, i)];
	}
}

void AggFlowCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	agg_flow.combine_runs++;
	if (duckdb_v2_aggregate_function_combine_get_bind_data(info, &agg_flow.bind_data_in_combine, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	void **sources = nullptr;
	void **targets = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_combine_get_sources(info, &sources, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_targets(info, &targets, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		const auto source = *static_cast<const int32_t *>(sources[i]);
		if (source != 0) {
			*static_cast<int32_t *>(targets[i]) = source;
		}
	}
}

void AggFlowFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	if (duckdb_v2_aggregate_function_finalize_get_bind_data(info, &agg_flow.bind_data_in_finalize, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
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
	auto *out_data = static_cast<int32_t *>(raw);
	for (idx_t i = 0; i < count; i++) {
		out_data[offset + i] = *static_cast<const int32_t *>(states[i]) * 2;
	}
}

// ---------------------------------------------------------------------------
// Bind-time argument introspection. The bind callback reads the argument
// count, the resolved argument types and the constant folded out of the second
// argument, then resolves the ANY return type to INTEGER. The aggregate itself
// finalizes to that constant.
// ---------------------------------------------------------------------------

struct {
	idx_t arg_count = 0;
	DUCKDB_V2_LOGICAL_TYPE_ID arg_types[2] = {DUCKDB_V2_LOGICAL_TYPE_ID_INVALID, DUCKDB_V2_LOGICAL_TYPE_ID_INVALID};
	int32_t constant = 0;
	// Out-of-range probes, latched with their own (null) error slot.
	DUCKDB_V2_ERROR oob_type_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR oob_value_rc = DUCKDB_V2_ERROR_NONE;
} agg_arg_probe;

void AggArgProbeBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle result,
                     duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	if (duckdb_v2_function_bind_get_arg_count(info, &agg_arg_probe.arg_count, nullptr, nullptr, nullptr, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < agg_arg_probe.arg_count && i < 2; i++) {
		duckdb_v2_logical_type_handle type = nullptr;
		if (duckdb_v2_function_bind_get_arg_type(info, i, &type, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto rc = duckdb_v2_logical_type_get_id(type, &agg_arg_probe.arg_types[i], err);
		duckdb_v2_logical_type_destroy(&type);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
	// An index past the last argument is an input error.
	duckdb_v2_logical_type_handle oob_type = nullptr;
	duckdb_v2_value_handle oob_value = nullptr;
	agg_arg_probe.oob_type_rc = duckdb_v2_function_bind_get_arg_type(info, 5, &oob_type, nullptr);
	agg_arg_probe.oob_value_rc = duckdb_v2_function_bind_get_arg_value(info, 5, &oob_value, nullptr);

	// Fold the second argument to a constant. A non-constant argument fails here.
	duckdb_v2_value_handle value = nullptr;
	if (duckdb_v2_function_bind_get_arg_value(info, 1, &value, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto rc = duckdb_v2_value_get_int(value, &agg_arg_probe.constant, err);
	duckdb_v2_value_destroy(&value);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return;
	}

	duckdb_v2_logical_type_handle integer = nullptr;
	if (duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, nullptr, nullptr, nullptr, 0,
	                                          &integer, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_aggregate_function_bind_set_return_type(result, integer, err);
	duckdb_v2_logical_type_destroy(&integer);
}

// The state is unused: the aggregate finalizes to the constant bind folded.
void AggArgProbeSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(int32_t), err);
}

void AggArgProbeFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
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
	auto *out_data = static_cast<int32_t *>(raw);
	for (idx_t i = 0; i < count; i++) {
		out_data[offset + i] = agg_arg_probe.constant;
	}
}

} // namespace

// ===========================================================================
// Register on a connection and call through SQL.
// ===========================================================================

TEST_CASE("V2 aggregate: register on connection and execute", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterMySum(fx);

	// Ungrouped, more rows than one chunk, so the callbacks see full vectors.
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum(r::INTEGER) FROM range(5000) t(r)") == 5000LL * 4999 / 2);
	// A constant argument vector.
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum(5) FROM range(10)") == 50);
	// Grouped: every row lands in its group's state; result offsets are
	// exercised by finalizing many groups.
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT my_sum(r::INTEGER) AS s "
	                             "FROM range(5000) t(r) GROUP BY r % 3000)") == 5000LL * 4999 / 2);
	// Window and ordered aggregates update a single constant state with many rows.
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum(r::INTEGER) OVER () FROM range(5000) t(r) LIMIT 1") ==
	        5000LL * 4999 / 2);
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum(r::INTEGER ORDER BY r DESC) FROM range(5000) t(r)") ==
	        5000LL * 4999 / 2);
}

// ===========================================================================
// Different aggregates with the same signature stay separate in one query.
// ===========================================================================

TEST_CASE("V2 aggregate: an alias reports the function it is an alias of", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterSumAggregate(fx, "alias_sum");
	RegisterSumAggregate(fx, "alias_sum_alias", SumFinalize, "alias_sum");
	REQUIRE(AggQueryI64(fx.conn, "SELECT alias_sum_alias(r::INTEGER) FROM range(10) t(r)") == 45);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'alias_sum_alias' AND "
	                             "alias_of = 'alias_sum' AND function_type = 'aggregate'") == 1);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'alias_sum' AND "
	                             "alias_of IS NULL") == 1);
	REQUIRE(duckdb_v2_aggregate_function_set_alias_of(nullptr, "x", 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 aggregate: different aggregates over the same arguments are not merged",
          "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterMySum(fx);
	RegisterSumAggregate(fx, "my_sum_plus_one", SumPlusOneFinalize);

	// Each on its own.
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum(r::INTEGER) FROM range(10) t(r)") == 45);
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum_plus_one(r::INTEGER) FROM range(10) t(r)") == 46);
	// Together over the same column: both are computed, in either order.
	const char *both = "SELECT my_sum(r::INTEGER), my_sum_plus_one(r::INTEGER) FROM range(10) t(r)";
	REQUIRE(AggQueryI64(fx.conn, both, 0) == 45);
	REQUIRE(AggQueryI64(fx.conn, both, 1) == 46);
	const char *swapped = "SELECT my_sum_plus_one(r::INTEGER), my_sum(r::INTEGER) FROM range(10) t(r)";
	REQUIRE(AggQueryI64(fx.conn, swapped, 0) == 46);
	REQUIRE(AggQueryI64(fx.conn, swapped, 1) == 45);
	// The same aggregate twice is still the same.
	REQUIRE(AggQueryI64(fx.conn, "SELECT my_sum(r::INTEGER) - my_sum(r::INTEGER) FROM range(10) t(r)") == 0);
}

// ===========================================================================
// Registering under an existing name adds an overload.
// ===========================================================================

TEST_CASE("V2 aggregate: registering under an existing name adds an overload", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	// ovl_sum(x INTEGER [, y INTEGER]) sums x; the two-argument overload adds one
	auto register_overload = [&](idx_t parameter_count, duckdb_v2_aggregate_function_finalize_callback_fn finalize,
	                             std::string *error) {
		auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
		auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
		auto function = MakeAggregate(fx.conn, "ovl_sum");
		auto sig = AggSigOf(function);
		AggSigParam(sig, "x", integer);
		if (parameter_count == 2) {
			AggSigParam(sig, "y", integer);
		}
		REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr);
		duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr);
		duckdb_v2_aggregate_function_set_update_callback(function, SumUpdate, nullptr);
		duckdb_v2_aggregate_function_set_combine_callback(function, SumCombine, nullptr);
		duckdb_v2_aggregate_function_set_finalize_callback(function, finalize, nullptr);
		duckdb_v2_error_info_handle err = nullptr;
		auto rc = duckdb_v2_connection_register_aggregate_function(fx.conn, function, &err);
		if (err) {
			const char *text = nullptr;
			idx_t text_length = 0;
			REQUIRE(duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE);
			*error = std::string(text, text_length);
			duckdb_v2_error_info_destroy(&err);
		}
		duckdb_v2_aggregate_function_destroy(&function);
		duckdb_v2_logical_type_destroy(&integer);
		duckdb_v2_logical_type_destroy(&bigint);
		return rc;
	};

	std::string error;
	REQUIRE(register_overload(1, SumFinalize, &error) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(register_overload(2, SumPlusOneFinalize, &error) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(error.empty());

	REQUIRE(AggQueryI64(fx.conn, "SELECT ovl_sum(r::INTEGER) FROM range(10) t(r)") == 45);
	REQUIRE(AggQueryI64(fx.conn, "SELECT ovl_sum(r::INTEGER, 0) FROM range(10) t(r)") == 46);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'ovl_sum' AND "
	                             "function_type = 'aggregate'") == 2);

	// a signature that is already registered is refused, and both overloads stay
	REQUIRE(register_overload(1, SumPlusOneFinalize, &error) != DUCKDB_V2_ERROR_NONE);
	INFO(error);
	REQUIRE(error.find("ovl_sum") != std::string::npos);
	REQUIRE(error.find("already exists") != std::string::npos);
	REQUIRE(AggQueryI64(fx.conn, "SELECT ovl_sum(r::INTEGER) FROM range(10) t(r)") == 45);

	// both overloads bind again from a serialized plan
	ExecSQL(fx.conn, "SET debug_verify_serializer = true");
	const char *both = "SELECT ovl_sum(r::INTEGER), ovl_sum(r::INTEGER, 1) FROM range(10) t(r)";
	REQUIRE(AggQueryI64(fx.conn, both, 0) == 45);
	REQUIRE(AggQueryI64(fx.conn, both, 1) == 46);
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT ovl_sum(r::INTEGER, 1) AS s FROM range(10) t(r) "
	                             "GROUP BY r % 3)") == 48);
}

// ===========================================================================
// Bind resolves an ANY return type; bind data reaches every later callback.
// ===========================================================================

TEST_CASE("V2 aggregate: bind callback resolves ANY return and bind data flows", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);

	auto function = MakeAggregate(fx.conn, "any_double");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, any, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, AggFlowBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, AggFlowSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, AggFlowInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, AggFlowUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, AggFlowCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, AggFlowFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&any);

	agg_flow = {};
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT any_double(21) AS d", &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	// The bind callback resolved the ANY return type to INTEGER.
	RequireColumn(result, 0, "d", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	REQUIRE(static_cast<const int32_t *>(view.data)[SelAt(view.sel, 0)] == 42);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);

	// No user data was set, so bind saw nullptr; the planted bind data reached
	// every later callback.
	REQUIRE(agg_flow.user_data_in_bind == nullptr);
	REQUIRE(agg_flow.bind_data_in_size == &agg_bind_marker);
	REQUIRE(agg_flow.bind_data_in_init == &agg_bind_marker);
	REQUIRE(agg_flow.bind_data_in_update == &agg_bind_marker);
	REQUIRE(agg_flow.bind_data_in_finalize == &agg_bind_marker);
	if (agg_flow.combine_runs > 0) {
		REQUIRE(agg_flow.bind_data_in_combine == &agg_bind_marker);
	}
}

// ===========================================================================
// Bind-time argument introspection: count, types, constant folding.
// ===========================================================================

TEST_CASE("V2 aggregate: bind reads argument count, types and constants", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);

	// agg_arg_probe(x ANY, y INTEGER) -> ANY
	auto function = MakeAggregate(fx.conn, "agg_arg_probe");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", any);
	AggSigParam(sig, "y", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, any, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, AggArgProbeBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, AggArgProbeSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, AggNoopInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, AggNoopUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, AggNoopCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, AggArgProbeFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&any);

	agg_arg_probe = {};
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT agg_arg_probe('hello', 21) AS d", &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	RequireColumn(result, 0, "d", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	REQUIRE(static_cast<const int32_t *>(view.data)[SelAt(view.sel, 0)] == 21);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);

	REQUIRE(agg_arg_probe.arg_count == 2);
	// The ANY parameter reports the type the call resolved it to.
	REQUIRE(agg_arg_probe.arg_types[0] == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	REQUIRE(agg_arg_probe.arg_types[1] == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	REQUIRE(agg_arg_probe.constant == 21);
	REQUIRE(agg_arg_probe.oob_type_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(agg_arg_probe.oob_value_rc == DUCKDB_V2_ERROR_INPUT_INVALID);

	// A column reference is not a constant: the binder error surfaces from the bind callback.
	agg_arg_probe = {};
	duckdb_v2_result_handle failed = nullptr;
	REQUIRE(Query(fx.conn, "SELECT agg_arg_probe('hello', i) FROM (VALUES (21)) t(i)", &failed) ==
	        DUCKDB_V2_ERROR_QUERY_BINDER);
	duckdb_v2_result_destroy(&failed);
}

// ===========================================================================
// Errors
// ===========================================================================

// An error set in the update callback's slot fails the query with its code.
TEST_CASE("V2 aggregate: update error propagates to the result", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);

	auto function = MakeAggregate(fx.conn, "agg_always_fails");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, AggNoopSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, AggNoopInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, FailingUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, AggNoopCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, AggNoopFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);

	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT agg_always_fails(1)", &result) == DUCKDB_V2_ERROR_NONE);
	// Execution is lazy: the failure surfaces while stepping.
	auto rc = DUCKDB_V2_ERROR_NONE;
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	for (int i = 0; i < 100000 && rc == DUCKDB_V2_ERROR_NONE && status != DUCKDB_V2_RESULT_STEP_STATUS_FINISHED; i++) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, nullptr);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, nullptr);
		}
	}
	duckdb_v2_result_destroy(&result);
	// The callback's code round-trips through the engine's exception machinery.
	REQUIRE(rc == DUCKDB_V2_ERROR_IO_GENERAL);
}

TEST_CASE("V2 aggregate: registration refusals", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);

	// Sets every required callback except one, controlled by the arguments.
	auto configure = [&](duckdb_v2_aggregate_function_handle function, bool with_size, bool with_init, bool with_update,
	                     bool with_combine, bool with_finalize) {
		if (with_size) {
			duckdb_v2_aggregate_function_set_size_callback(function, AggNoopSize, nullptr);
		}
		if (with_init) {
			duckdb_v2_aggregate_function_set_init_callback(function, AggNoopInit, nullptr);
		}
		if (with_update) {
			duckdb_v2_aggregate_function_set_update_callback(function, AggNoopUpdate, nullptr);
		}
		if (with_combine) {
			duckdb_v2_aggregate_function_set_combine_callback(function, AggNoopCombine, nullptr);
		}
		if (with_finalize) {
			duckdb_v2_aggregate_function_set_finalize_callback(function, AggNoopFinalize, nullptr);
		}
	};

	// No name.
	{
		duckdb_v2_aggregate_function_handle function = nullptr;
		REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
		auto sig = AggSigOf(function);
		REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
		configure(function, true, true, true, true, true);
		REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_aggregate_function_destroy(&function);
	}

	// Each required callback missing in turn.
	for (int missing = 0; missing < 5; missing++) {
		auto function = MakeAggregate(fx.conn, "missing_callback");
		auto sig = AggSigOf(function);
		REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
		configure(function, missing != 0, missing != 1, missing != 2, missing != 3, missing != 4);
		REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_aggregate_function_destroy(&function);
	}

	// No return type set at all.
	{
		auto function = MakeAggregate(fx.conn, "no_return");
		configure(function, true, true, true, true, true);
		REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_aggregate_function_destroy(&function);
	}

	// An ANY return type without a bind callback to resolve it.
	{
		auto function = MakeAggregate(fx.conn, "any_no_bind");
		auto sig = AggSigOf(function);
		REQUIRE(duckdb_v2_function_signature_set_return_type(sig, any, nullptr) == DUCKDB_V2_ERROR_NONE);
		configure(function, true, true, true, true, true);
		REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_aggregate_function_destroy(&function);
	}

	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&any);
}

TEST_CASE("V2 aggregate: null arguments and destroy null-safety", "[capi_v2][aggregate_function]") {
	EnvFixture fx;

	duckdb_v2_aggregate_function_handle function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_create(nullptr, &function, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(function == nullptr);
	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	REQUIRE(duckdb_v2_aggregate_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_name(function, nullptr, 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_signature(nullptr, &sig, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	duckdb_v2_aggregate_function_destroy(&function);

	REQUIRE(duckdb_v2_aggregate_function_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_handle null_function = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_destroy(&null_function) == DUCKDB_V2_ERROR_NONE);
}

// ===========================================================================
// Function properties.
// ===========================================================================

TEST_CASE("V2 aggregate: function properties", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);

	// Both COMMON and AGGREGATE group keys are accepted.
	auto function = MakeAggregate(fx.conn, "prop_sum");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, SumUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, SumCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, SumFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
	                                                  DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT,
	                                                  nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_AGG_ORDER_DEPENDENT,
	                                                  DUCKDB_V2_FUNCTION_PROPERTY_AGG_ORDER_DEPENDENT_NO,
	                                                  nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT,
	                                                  DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT_NO,
	                                                  nullptr) == DUCKDB_V2_ERROR_NONE);

	// A value that does not belong to the key is rejected.
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_AGG_ORDER_DEPENDENT,
	                                                  DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT_YES,
	                                                  nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// A key from an unknown group is rejected.
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, static_cast<DUCKDB_V2_FUNCTION_PROPERTY_KEY>(0x7F0000),
	                                                  static_cast<DUCKDB_V2_FUNCTION_PROPERTY_VALUE>(0x7F0000),
	                                                  nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&bigint);

	REQUIRE(AggQueryI64(fx.conn, "SELECT prop_sum(r::INTEGER) FROM range(100) t(r)") == 100LL * 99 / 2);
}

TEST_CASE("V2 aggregate: generic function properties", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto function = MakeAggregate(fx.conn, "generic_props");
	std::string_view name = "my_extension.flag";

	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_get_generic_property(function, name.data(), name.size(), &value, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(value == nullptr);

	REQUIRE(duckdb_v2_value_create_bool(fx.factory, true, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_generic_property(function, name.data(), name.size(), value, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&value);

	REQUIRE(duckdb_v2_aggregate_function_get_generic_property(function, name.data(), name.size(), &value, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(value != nullptr);
	bool result = false;
	REQUIRE(duckdb_v2_value_get_bool(value, &result, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(result);

	REQUIRE(duckdb_v2_aggregate_function_set_generic_property(function, "", 0, value, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_generic_property(nullptr, name.data(), name.size(), value, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_get_generic_property(function, name.data(), name.size(), nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_value_destroy(&value);
	duckdb_v2_aggregate_function_destroy(&function);
}

namespace {

// ---------------------------------------------------------------------------
// weighted_sum(x, *, weight := 1) -> BIGINT: the sum of x * weight. The named-only weight reaches update after
// the positional arguments.
// ---------------------------------------------------------------------------

struct WeightedProbe {
	idx_t counts[4] = {};
	bool oob_arg_refused = false;
};
WeightedProbe weighted_probe;

void WeightedUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle x = nullptr;
	duckdb_v2_vector_handle weight = nullptr;
	void **states = nullptr;
	idx_t count = 0;
	auto &counts = weighted_probe.counts;
	if (duckdb_v2_aggregate_function_update_get_arg_count(info, &counts[0], &counts[1], &counts[2], &counts[3], err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_arg(info, 0, &x, err) != DUCKDB_V2_ERROR_NONE ||
	    // the first named argument follows the positional ones
	    duckdb_v2_aggregate_function_update_get_arg(info, counts[0] + counts[1], &weight, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view x_view {};
	duckdb_v2_vector_view weight_view {};
	if (duckdb_v2_vector_get_view(x, &x_view, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_view(weight, &weight_view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto *x_data = static_cast<const int32_t *>(x_view.data);
	const auto *weight_data = static_cast<const int32_t *>(weight_view.data);
	for (idx_t i = 0; i < count; i++) {
		*static_cast<int64_t *>(states[i]) +=
		    int64_t(x_data[SelAt(x_view.sel, i)]) * weight_data[SelAt(weight_view.sel, i)];
	}
	// An update may repoint an argument at an equal one, which leaves its values unchanged
	if (count == 1) {
		const auto x_idx = SelAt(x_view.sel, 0);
		const auto weight_idx = SelAt(weight_view.sel, 0);
		if (RowValid(x_view, x_idx) && RowValid(weight_view, weight_idx) && x_data[x_idx] == weight_data[weight_idx]) {
			duckdb_v2_vector_reference(x, weight, err);
		}
	}
	duckdb_v2_vector_handle past_the_end = nullptr;
	const auto arg_count = counts[0] + counts[1] + counts[2] + counts[3];
	weighted_probe.oob_arg_refused = duckdb_v2_aggregate_function_update_get_arg(
	                                     info, arg_count, &past_the_end, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID;
}

} // namespace

// ===========================================================================
// A named-only parameter reaches update after the positional arguments.
// ===========================================================================

TEST_CASE("V2 aggregate: named-only arguments reach update", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto one = MakeInt32Value(fx.factory, 1);

	auto function = MakeAggregate(fx.conn, "weighted_sum");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	std::string_view weight_ident = "weight";
	REQUIRE(duckdb_v2_function_signature_add_parameter(sig, weight_ident.data(), weight_ident.size(), integer, one,
	                                                   DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY,
	                                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, WeightedUpdate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, SumCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, SumFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_value_destroy(&one);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_logical_type_destroy(&integer);

	// The omitted weight carries its default.
	REQUIRE(AggQueryI64(fx.conn, "SELECT weighted_sum(r::INTEGER) FROM range(10) t(r)") == 45);
	REQUIRE(weighted_probe.counts[0] == 1);
	REQUIRE(weighted_probe.counts[1] == 0);
	REQUIRE(weighted_probe.counts[2] == 1);
	REQUIRE(weighted_probe.counts[3] == 0);
	REQUIRE(weighted_probe.oob_arg_refused);
	// A constant weight, and a column.
	REQUIRE(AggQueryI64(fx.conn, "SELECT weighted_sum(r::INTEGER, weight := 3) FROM range(10) t(r)") == 135);
	REQUIRE(AggQueryI64(fx.conn, "SELECT weighted_sum(r::INTEGER, weight := r::INTEGER) FROM range(10) t(r)") == 285);
	// A streaming window must not keep reading an argument that an update repointed
	REQUIRE(AggQueryI64(fx.conn, "SELECT weighted_sum(i::INTEGER, weight := 1) OVER (ROWS UNBOUNDED PRECEDING) "
	                             "FROM range(1, 4) t(i) QUALIFY i = 3") == 6);
	// The weight can only be passed by name.
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT weighted_sum(1, 2)", &result) != DUCKDB_V2_ERROR_NONE);
	duckdb_v2_result_destroy(&result);
}

// ===========================================================================
// State types: EXPORT_STATE, finalize, combine and combine_aggr.
// ===========================================================================

namespace {

// What the import callback saw, latched for the test to assert on.
struct AggImportProbe {
	idx_t calls = 0;
	idx_t rows = 0;
	void *user_data = &agg_bind_marker;
	void *bind_data = &agg_bind_marker;
} agg_import_probe;

// Reads exported BIGINT sums back into my_sum's int64 states, which the engine initialized.
void SumImport(duckdb_v2_aggregate_function_import_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	duckdb_v2_vector_handle input = nullptr;
	if (duckdb_v2_aggregate_function_import_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_import_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_import_get_input(info, &input, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_import_get_user_data(info, &agg_import_probe.user_data, err) !=
	        DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_import_get_bind_data(info, &agg_import_probe.bind_data, err) !=
	        DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_view view {};
	if (duckdb_v2_vector_get_view(input, &view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	agg_import_probe.calls++;
	agg_import_probe.rows += count;
	for (idx_t i = 0; i < count; i++) {
		const auto idx = SelAt(view.sel, i);
		if (!RowValid(view, idx)) {
			continue;
		}
		*static_cast<int64_t *>(states[i]) += static_cast<const int64_t *>(view.data)[idx];
	}
}

// Removes the state type of every call site.
void ClearStateTypeBind(duckdb_v2_function_bind_info_handle, duckdb_v2_aggregate_function_bind_info_handle result,
                        duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_bind_set_state_type(result, nullptr, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE, err);
}

// The error code an export callback got when it asked for a factory.
DUCKDB_V2_ERROR agg_export_factory_code = DUCKDB_V2_ERROR_NONE;

// Exports like SumFinalize, after recording whether a factory was handed out.
void FactoryProbeExport(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_error_info_handle probe_err = nullptr;
	agg_export_factory_code = duckdb_v2_aggregate_function_finalize_get_factory(info, &factory, &probe_err);
	duckdb_v2_error_info_destroy(&probe_err);
	SumFinalize(info, err);
}

// Registers a sum over INTEGER whose BIGINT states have the given state layout.
void RegisterStateSum(EnvFixture &fx, std::string_view name, DUCKDB_V2_AGGREGATE_STATE_LAYOUT layout,
                      duckdb_v2_aggregate_function_bind_callback_fn bind = nullptr,
                      duckdb_v2_aggregate_function_finalize_callback_fn export_callback = SumFinalize) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);

	auto function = MakeAggregate(fx.conn, name);
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, SumUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, SumCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, SumFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (bind) {
		REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, bind, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	if (layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM) {
		// the export writes the state as the BIGINT it finalizes to
		REQUIRE(duckdb_v2_aggregate_function_set_state_export_callback(function, export_callback, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_aggregate_function_set_state_import_callback(function, SumImport, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, bigint, layout, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&bigint);
}

void RequireExportableSum(EnvFixture &fx, const std::string &name) {
	const int64_t total = 5000LL * 4999 / 2;
	REQUIRE(AggQueryI64(fx.conn, "SELECT (" + name + "(r::INTEGER) EXPORT_STATE)::BIGINT FROM range(5000) t(r)") ==
	        total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(" + name + "(r::INTEGER) EXPORT_STATE) FROM range(5000) t(r)") ==
	        total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(combine_aggr(s)) FROM (SELECT " + name +
	                                 "(r::INTEGER) EXPORT_STATE s FROM range(5000) t(r) GROUP BY r % 7)") == total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(combine(a, b)) FROM (SELECT " + name + "(1) EXPORT_STATE a, " + name +
	                                 "(2) EXPORT_STATE b FROM range(10))") == 30);
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT g, " + name +
	                                 "(r::INTEGER) s FROM (SELECT r % 10 g, r FROM range(5000) t(r)) GROUP BY "
	                                 "GROUPING SETS ((g), ()))") == 2 * total);
}

} // namespace

TEST_CASE("V2 aggregate: a VALUE state type makes the states exportable", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterStateSum(fx, "value_sum", DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE);
	RequireExportableSum(fx, "value_sum");
}

TEST_CASE("V2 aggregate: a CUSTOM state type exports through the callbacks", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterStateSum(fx, "custom_sum", DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM);
	agg_import_probe = {};
	RequireExportableSum(fx, "custom_sum");
	REQUIRE(agg_import_probe.calls > 0);
	REQUIRE(agg_import_probe.rows > 0);
	REQUIRE(agg_import_probe.user_data == nullptr);
	REQUIRE(agg_import_probe.bind_data == nullptr);
}

TEST_CASE("V2 aggregate: update, combine and finalize callbacks get a factory, export does not",
          "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	agg_factory_probe = {};
	RegisterSumAggregate(fx, "factory_sum", SumThroughFactoryFinalize, std::string_view(), FactoryProbeUpdate,
	                     FactoryProbeCombine);
	REQUIRE(AggQueryI64(fx.conn, "SELECT factory_sum(r::INTEGER) FROM range(5000) t(r)") == 5000LL * 4999 / 2);
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT factory_sum(r::INTEGER) AS s "
	                             "FROM range(5000) t(r) GROUP BY r % 3000)") == 5000LL * 4999 / 2);
	// the segment tree of a window combines states
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT factory_sum(r::INTEGER) OVER (ORDER BY r ROWS "
	                             "BETWEEN 100 PRECEDING AND CURRENT ROW) AS s FROM range(5000) t(r))") > 0);
	REQUIRE(agg_factory_probe.consistent);
	REQUIRE(agg_factory_probe.update != nullptr);
	REQUIRE(agg_factory_probe.combine == agg_factory_probe.update);

	RegisterStateSum(fx, "probe_export_sum", DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM, nullptr, FactoryProbeExport);
	agg_export_factory_code = DUCKDB_V2_ERROR_NONE;
	REQUIRE(AggQueryI64(fx.conn, "SELECT (probe_export_sum(r::INTEGER) EXPORT_STATE)::BIGINT FROM range(10) t(r)") ==
	        45);
	REQUIRE(agg_export_factory_code == DUCKDB_V2_ERROR_INPUT_INVALID);

	duckdb_v2_factory_handle factory = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_finalize_get_factory(nullptr, &factory, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_update_get_factory(nullptr, &factory, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_combine_get_factory(nullptr, &factory, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 aggregate: the bind callback can remove the state type", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterStateSum(fx, "unexportable_sum", DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE, ClearStateTypeBind);
	REQUIRE(AggQueryI64(fx.conn, "SELECT unexportable_sum(r::INTEGER) FROM range(10) t(r)") == 45);
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT unexportable_sum(1) EXPORT_STATE", &result) != DUCKDB_V2_ERROR_NONE);
	duckdb_v2_result_destroy(&result);
}

TEST_CASE("V2 aggregate: state type refusals", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	auto function = MakeAggregate(fx.conn, "refused_state");

	REQUIRE(duckdb_v2_aggregate_function_set_state_type(nullptr, bigint, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
	                                                    nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// Only NONE goes without a type.
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, nullptr, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE,
	                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, nullptr, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
	                                                    nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, bigint,
	                                                    static_cast<DUCKDB_V2_AGGREGATE_STATE_LAYOUT>(7),
	                                                    nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	// The engine reads VALUE states itself: no variable-size types, and no placeholders.
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, varchar, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
	                                                    nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, any, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM,
	                                                    nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, varchar, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM,
	                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_state_export_callback(nullptr, SumFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_state_import_callback(nullptr, SumImport, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_bind_set_state_type(nullptr, bigint, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
	                                                         nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	void *data = nullptr;
	idx_t count = 0;
	void **states = nullptr;
	duckdb_v2_vector_handle vector = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_import_get_user_data(nullptr, &data, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_import_get_bind_data(nullptr, &data, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_import_get_state_count(nullptr, &count, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_import_get_states(nullptr, &states, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_import_get_input(nullptr, &vector, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// A CUSTOM state type without its callbacks cannot be registered.
	auto sig = AggSigOf(function);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_set_size_callback(function, AggNoopSize, nullptr);
	duckdb_v2_aggregate_function_set_init_callback(function, AggNoopInit, nullptr);
	duckdb_v2_aggregate_function_set_update_callback(function, AggNoopUpdate, nullptr);
	duckdb_v2_aggregate_function_set_combine_callback(function, AggNoopCombine, nullptr);
	duckdb_v2_aggregate_function_set_finalize_callback(function, AggNoopFinalize, nullptr);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	// Nor with only one of them.
	REQUIRE(duckdb_v2_aggregate_function_set_state_export_callback(function, SumFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_state_import_callback(function, SumImport, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);

	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&bigint);
	duckdb_v2_logical_type_destroy(&varchar);
	duckdb_v2_logical_type_destroy(&any);
}

// ===========================================================================
// A finalize writing NULL: every caller lets it address its result rows.
// ===========================================================================

namespace {

// Finalizes every state to NULL through duckdb_v2_vector_set_null.
void NullFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
	idx_t count = 0;
	idx_t offset = 0;
	duckdb_v2_vector_handle result = nullptr;
	if (duckdb_v2_aggregate_function_finalize_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result(info, &result, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_finalize_get_result_offset(info, &offset, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		if (duckdb_v2_vector_set_null(result, offset + i, err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

} // namespace

TEST_CASE("V2 aggregate: finalize can write NULL in every kind of aggregate", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterSumAggregate(fx, "null_sum", NullFinalize);

	// Ungrouped, over no rows and over rows.
	REQUIRE(AggQueryI64(fx.conn, "SELECT (null_sum(r::INTEGER) IS NULL)::BIGINT FROM range(0) t(r)") == 1);
	REQUIRE(AggQueryI64(fx.conn, "SELECT (null_sum(r::INTEGER) IS NULL)::BIGINT FROM range(5000) t(r)") == 1);
	// Grouped.
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FILTER (v IS NULL) FROM (SELECT null_sum(r::INTEGER) v FROM "
	                             "range(5000) t(r) GROUP BY r % 3000)") == 3000);
	// Windows: whole partition, streaming, framed and ordered.
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FILTER (v IS NULL) FROM (SELECT null_sum(r::INTEGER) OVER () v "
	                             "FROM range(5000) t(r))") == 5000);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FILTER (v IS NULL) FROM (SELECT null_sum(r::INTEGER) OVER (ROWS "
	                             "UNBOUNDED PRECEDING) v FROM range(5000) t(r))") == 5000);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FILTER (v IS NULL) FROM (SELECT null_sum(r::INTEGER) OVER (ORDER BY "
	                             "r ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) v FROM range(5000) t(r))") == 5000);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FILTER (v IS NULL) FROM (SELECT null_sum(r::INTEGER) OVER "
	                             "(PARTITION BY r % 10 ORDER BY r) v FROM range(5000) t(r))") == 5000);
	// Ordered aggregate.
	REQUIRE(AggQueryI64(fx.conn, "SELECT (null_sum(r::INTEGER ORDER BY r DESC) IS NULL)::BIGINT FROM range(5000) "
	                             "t(r)") == 1);
}

// ===========================================================================
// arena_max(VARCHAR) -> VARCHAR: the greatest string, its bytes copied into the
// state arena. The state keeps nothing else, so there is no destroy callback.
// ===========================================================================

namespace {

struct ArenaMaxState {
	duckdb_v2_bytes value;
	bool is_set;
};

struct {
	bool update_arena_missing = false;
	bool combine_arena_missing = false;
} arena_probe;

// Whether `a` sorts after `b`, as VARCHAR comparison does: by bytes, then by length.
bool ArenaGreater(std::string_view a, std::string_view b) {
	return a.compare(b) > 0;
}

// Copies `value` into the state, its bytes into `arena`.
bool ArenaMaxAssign(ArenaMaxState &state, std::string_view value, duckdb_v2_arena_handle arena,
                    duckdb_v2_error_info_handle *err) {
	DUCKDB_V2_ERROR rc = DUCKDB_V2_ERROR_NONE;
	state.value = MakeString(arena, value.data(), value.size(), rc, err);
	state.is_set = true;
	return rc == DUCKDB_V2_ERROR_NONE;
}

void ArenaMaxSize(duckdb_v2_aggregate_function_size_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_aggregate_function_size_set_state_size(info, sizeof(ArenaMaxState), err);
}

void ArenaMaxInit(duckdb_v2_aggregate_function_init_info_handle info, duckdb_v2_error_info_handle *err) {
	void **states = nullptr;
	idx_t count = 0;
	if (duckdb_v2_aggregate_function_init_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_init_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		*static_cast<ArenaMaxState *>(states[i]) = ArenaMaxState {};
	}
}

void ArenaMaxUpdate(duckdb_v2_aggregate_function_update_info_handle info, duckdb_v2_error_info_handle *err) {
	duckdb_v2_vector_handle arg = nullptr;
	void **states = nullptr;
	idx_t count = 0;
	duckdb_v2_arena_handle arena = nullptr;
	if (duckdb_v2_aggregate_function_update_get_arg(info, 0, &arg, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_states(info, &states, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_row_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_update_get_arena(info, &arena, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!arena) {
		arena_probe.update_arena_missing = true;
		return;
	}
	duckdb_v2_vector_view view {};
	if (duckdb_v2_vector_get_view(arg, &view, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	const auto *data = static_cast<const duckdb_v2_bytes *>(view.data);
	for (idx_t i = 0; i < count; i++) {
		const auto idx = SelAt(view.sel, i);
		if (!RowValid(view, idx)) {
			continue;
		}
		auto &state = *static_cast<ArenaMaxState *>(states[i]);
		const auto input = Convert(data[idx]);
		if (!state.is_set || ArenaGreater(input, Convert(state.value))) {
			if (!ArenaMaxAssign(state, input, arena, err)) {
				return;
			}
		}
	}
}

void ArenaMaxCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	void **sources = nullptr;
	void **targets = nullptr;
	idx_t count = 0;
	duckdb_v2_arena_handle arena = nullptr;
	if (duckdb_v2_aggregate_function_combine_get_sources(info, &sources, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_targets(info, &targets, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_state_count(info, &count, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_aggregate_function_combine_get_arena(info, &arena, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	if (!arena) {
		arena_probe.combine_arena_missing = true;
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		const auto &source = *static_cast<const ArenaMaxState *>(sources[i]);
		auto &target = *static_cast<ArenaMaxState *>(targets[i]);
		if (!source.is_set) {
			continue;
		}
		// the source's memory may be freed after the call: copy its bytes into the target's arena
		const auto value = Convert(source.value);
		if (!target.is_set || ArenaGreater(value, Convert(target.value))) {
			if (!ArenaMaxAssign(target, value, arena, err)) {
				return;
			}
		}
	}
}

void ArenaMaxFinalize(duckdb_v2_aggregate_function_finalize_info_handle info, duckdb_v2_error_info_handle *err) {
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
	for (idx_t i = 0; i < count; i++) {
		// the queries below only finalize states that saw a value
		const auto value = Convert(static_cast<const ArenaMaxState *>(states[i])->value);
		if (V2VectorAssignString(result, offset + i, value.data(), value.size(), err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

} // namespace

TEST_CASE("V2 aggregate: states keep their strings in the state arena", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	arena_probe = {};
	auto varchar = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);
	auto function = MakeAggregate(fx.conn, "arena_max");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", varchar);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, varchar, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, ArenaMaxSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, ArenaMaxInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, ArenaMaxUpdate, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, ArenaMaxCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, ArenaMaxFinalize, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&varchar);

	// Strings longer than the inline length, so a state must own a copy of the bytes.
	REQUIRE(RunSql(fx.conn, "CREATE TABLE strs AS SELECT r, r % 1000 AS g, "
	                        "repeat('x', (r % 37)::INTEGER) || ((r * 7919) % 10007)::VARCHAR AS s "
	                        "FROM range(100000) t(r)") == DUCKDB_V2_ERROR_NONE);
	// Ungrouped, grouped over many states (combined across threads), and window frames, which combine states of a
	// segment tree, each checked against the built-in max.
	REQUIRE(AggQueryI64(fx.conn, "SELECT (arena_max(s) = max(s))::BIGINT FROM strs") == 1);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM (SELECT g, arena_max(s) AS a, max(s) AS m FROM strs "
	                             "GROUP BY g) WHERE a IS DISTINCT FROM m") == 0);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM (SELECT g, arena_max(s) AS a, max(s) AS m FROM strs "
	                             "GROUP BY GROUPING SETS ((g), (g % 7), ())) WHERE a IS DISTINCT FROM m") == 0);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM (SELECT arena_max(s) OVER w AS a, max(s) OVER w AS m "
	                             "FROM strs WINDOW w AS (PARTITION BY g ORDER BY r ROWS BETWEEN 5 PRECEDING AND "
	                             "CURRENT ROW)) WHERE a IS DISTINCT FROM m") == 0);
	REQUIRE(AggQueryI64(fx.conn, "SELECT count(*) FROM (SELECT arena_max(s) OVER w AS a, max(s) OVER w AS m "
	                             "FROM strs WINDOW w AS (ORDER BY r ROWS UNBOUNDED PRECEDING)) "
	                             "WHERE a IS DISTINCT FROM m") == 0);
	REQUIRE_FALSE(arena_probe.update_arena_missing);
	REQUIRE_FALSE(arena_probe.combine_arena_missing);

	// A null info or out parameter is refused.
	duckdb_v2_arena_handle arena = nullptr;
	REQUIRE(duckdb_v2_aggregate_function_update_get_arena(nullptr, &arena, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_combine_get_arena(nullptr, &arena, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_import_get_arena(nullptr, &arena, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

// ===========================================================================
// ANY parameters record the type of their argument in exported states.
// ===========================================================================

namespace {

// Accepts INTEGER arguments only, as a bind that dispatches on the argument type does.
void IntegerOnlyBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle,
                     duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	duckdb_v2_logical_type_handle type = nullptr;
	if (duckdb_v2_function_bind_get_arg_type(info, 0, &type, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
	auto rc = duckdb_v2_logical_type_get_id(type, &id, err);
	duckdb_v2_logical_type_destroy(&type);
	if (rc == DUCKDB_V2_ERROR_NONE && id != DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER) {
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
		std::string_view text = "any_int_sum takes INTEGER";
		duckdb_v2_error_info_set_text(*err, text.data(), text.size());
	}
}

} // namespace

TEST_CASE("V2 aggregate: ANY parameters record the argument type of an exported state",
          "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	auto any = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto function = MakeAggregate(fx.conn, "any_int_sum");
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", any);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, IntegerOnlyBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, SumUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, SumCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, SumFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, bigint, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
	                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&any);
	duckdb_v2_logical_type_destroy(&bigint);

	// finalize, combine_aggr and combine rebind with a NULL of the recorded INTEGER type, which the bind accepts:
	// a NULL::ANY would be refused
	const int64_t total = 5000LL * 4999 / 2;
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(any_int_sum(r::INTEGER) EXPORT_STATE) FROM range(5000) t(r)") ==
	        total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(combine_aggr(s)) FROM (SELECT any_int_sum(r::INTEGER) EXPORT_STATE "
	                             "s FROM range(5000) t(r) GROUP BY r % 7)") == total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(combine(a, b)) FROM (SELECT any_int_sum(1::INTEGER) EXPORT_STATE a, "
	                             "any_int_sum(2::INTEGER) EXPORT_STATE b FROM range(10))") == 30);
	// Other types are still refused by the bind
	REQUIRE(RunSql(fx.conn, "SELECT any_int_sum(1::BIGINT)") == DUCKDB_V2_ERROR_INPUT_INVALID);
}

// ===========================================================================
// State constants: a constant argument of the call site is rebound as itself.
// ===========================================================================

namespace {

DUCKDB_V2_ERROR const_sum_out_of_range_rc = DUCKDB_V2_ERROR_NONE;

// const_sum(x, k) needs a non-NULL constant k, and records it as a state constant at `index`.
void ConstSumBindAt(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle agg_info,
                    idx_t index, duckdb_v2_error_info_handle *err) {
	duckdb_v2_value_handle k = nullptr;
	if (duckdb_v2_function_bind_get_arg_value(info, 1, &k, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	bool is_null = true;
	duckdb_v2_value_is_null(k, &is_null, nullptr);
	if (is_null) {
		duckdb_v2_value_destroy(&k);
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
		std::string_view text = "const_sum needs a constant k";
		duckdb_v2_error_info_set_text(*err, text.data(), text.size());
		return;
	}
	if (index == 1) {
		duckdb_v2_aggregate_function_bind_set_state_constant(agg_info, index, k, err);
	} else {
		const_sum_out_of_range_rc = duckdb_v2_aggregate_function_bind_set_state_constant(agg_info, index, k, nullptr);
	}
	duckdb_v2_value_destroy(&k);
}

void ConstSumBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_aggregate_function_bind_info_handle agg_info,
                  duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	ConstSumBindAt(info, agg_info, 1, err);
}

void ConstSumOutOfRangeBind(duckdb_v2_function_bind_info_handle info,
                            duckdb_v2_aggregate_function_bind_info_handle agg_info, duckdb_v2_context_handle,
                            duckdb_v2_error_info_handle *err) {
	ConstSumBindAt(info, agg_info, 2, err);
}

void RegisterConstSum(EnvFixture &fx, std::string_view name, duckdb_v2_aggregate_function_bind_callback_fn bind,
                      bool with_state_type) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto function = MakeAggregate(fx.conn, name);
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	AggSigParam(sig, "k", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_bind_callback(function, bind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, SumUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, SumCombine, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, SumFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	if (with_state_type) {
		REQUIRE(duckdb_v2_aggregate_function_set_state_type(function, bigint, DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE,
		                                                    nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&bigint);
}

} // namespace

TEST_CASE("V2 aggregate: state constants are rebound for exported states", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterConstSum(fx, "const_sum", ConstSumBind, true);
	RegisterConstSum(fx, "const_sum_oob", ConstSumOutOfRangeBind, true);
	RegisterConstSum(fx, "const_sum_no_state_type", ConstSumBind, false);

	// Without the state constant, finalize would rebind with a NULL k, which the bind refuses
	const int64_t total = 5000LL * 4999 / 2;
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(const_sum(r::INTEGER, 3) EXPORT_STATE) FROM range(5000) t(r)") ==
	        total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(combine_aggr(s)) FROM (SELECT const_sum(r::INTEGER, 3) "
	                             "EXPORT_STATE s FROM range(5000) t(r) GROUP BY r % 7)") == total);
	REQUIRE(AggQueryI64(fx.conn, "SELECT finalize(combine(a, b)) FROM (SELECT const_sum(1::INTEGER, 3) EXPORT_STATE "
	                             "a, const_sum(2::INTEGER, 3) EXPORT_STATE b FROM range(10))") == 30);
	REQUIRE(RunSql(fx.conn, "SELECT const_sum(1, NULL::INTEGER)") == DUCKDB_V2_ERROR_INPUT_INVALID);

	// An index past the last argument is refused, and the bind goes on without the constant
	REQUIRE(AggQueryI64(fx.conn, "SELECT const_sum_oob(r::INTEGER, 3) FROM range(10) t(r)") == 45);
	REQUIRE(const_sum_out_of_range_rc != DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT finalize(const_sum_oob(1::INTEGER, 3) EXPORT_STATE)") != DUCKDB_V2_ERROR_NONE);

	// A state constant without a state type is refused
	REQUIRE(RunSql(fx.conn, "SELECT const_sum_no_state_type(1::INTEGER, 3)") != DUCKDB_V2_ERROR_NONE);
}

// ===========================================================================
// Holistic aggregates: framed windows do not build segment trees for them.
// ===========================================================================

namespace {

std::atomic<int> holistic_combine_runs {0};

void CountingSumCombine(duckdb_v2_aggregate_function_combine_info_handle info, duckdb_v2_error_info_handle *err) {
	holistic_combine_runs++;
	SumCombine(info, err);
}

// Registers a sum `name`(INTEGER) -> BIGINT that counts its combines, with the given holistic property value.
void RegisterHolisticSum(EnvFixture &fx, std::string_view name, DUCKDB_V2_FUNCTION_PROPERTY_VALUE holistic) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	auto bigint = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto function = MakeAggregate(fx.conn, name);
	auto sig = AggSigOf(function);
	AggSigParam(sig, "x", integer);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, bigint, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_size_callback(function, SumSize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_init_callback(function, SumInit, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_update_callback(function, SumUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_combine_callback(function, CountingSumCombine, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_finalize_callback(function, SumFinalize, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC, holistic,
	                                                  nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_aggregate_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_aggregate_function_destroy(&function);
	duckdb_v2_logical_type_destroy(&integer);
	duckdb_v2_logical_type_destroy(&bigint);
}

// Runs a framed window sum over 3000 rows and returns how often combine ran.
int FramedWindowCombines(duckdb_v2_connection_handle conn, std::string_view name) {
	holistic_combine_runs = 0;
	auto sql = "SELECT sum(s)::BIGINT FROM (SELECT " + std::string(name) +
	           "(r::INTEGER) OVER (ORDER BY r ROWS BETWEEN 100 PRECEDING AND CURRENT ROW) AS s FROM range(3000) t(r))";
	// sum over rows of the sum of the (up to) 101 preceding values
	int64_t expected = 0;
	for (int64_t r = 0; r < 3000; r++) {
		for (int64_t p = r < 100 ? 0 : r - 100; p <= r; p++) {
			expected += p;
		}
	}
	REQUIRE(AggQueryI64(conn, sql) == expected);
	return holistic_combine_runs.load();
}

} // namespace

TEST_CASE("V2 aggregate: holistic property", "[capi_v2][aggregate_function]") {
	EnvFixture fx;
	RegisterHolisticSum(fx, "sum_default", DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC_NO);
	RegisterHolisticSum(fx, "sum_holistic", DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC_YES);
	RegisterHolisticSum(fx, "sum_holistic_trees", DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC_YES_WINDOW_TREES);

	// The segment tree combines its nodes; a holistic aggregate aggregates each frame from its rows instead.
	REQUIRE(FramedWindowCombines(fx.conn, "sum_default") > 0);
	REQUIRE(FramedWindowCombines(fx.conn, "sum_holistic") == 0);
	REQUIRE(FramedWindowCombines(fx.conn, "sum_holistic_trees") > 0);

	// Grouped and ungrouped aggregation is unchanged.
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum_holistic(r::INTEGER) FROM range(5000) t(r)") == 5000LL * 4999 / 2);
	REQUIRE(AggQueryI64(fx.conn, "SELECT sum(s)::BIGINT FROM (SELECT sum_holistic(r::INTEGER) AS s "
	                             "FROM range(5000) t(r) GROUP BY ROLLUP (r % 7, r % 3))") == 3 * 5000LL * 4999 / 2);

	// A value of another key is refused.
	auto function = MakeAggregate(fx.conn, "sum_refused");
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC,
	                                                  DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT_NO,
	                                                  nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_aggregate_function_set_property(function, DUCKDB_V2_FUNCTION_PROPERTY_AGG_HOLISTIC,
	                                                  static_cast<DUCKDB_V2_FUNCTION_PROPERTY_VALUE>(0x030203),
	                                                  nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_aggregate_function_destroy(&function);
}

} // namespace test_capi_v2
