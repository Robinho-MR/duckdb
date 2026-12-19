#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_window_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/function/window/window_boundaries_state.hpp"
#include "duckdb/function/window/window_collection.hpp"
#include "duckdb/function/window/window_executor.hpp"
#include "duckdb/function/window/window_shared_expressions.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/function/window_function_input.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_window_function_info.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"

namespace duckdb::capiv2 {

class CV2WindowFunctionInfo final : public WindowFunctionInfo {
public:
	auto GetUserData() const -> void * {
		return user_data ? user_data->GetData() : nullptr;
	}

public:
	duckdb_v2_window_function_bind_callback_fn bind_cb = nullptr;
	duckdb_v2_window_function_global_init_callback_fn global_init_cb = nullptr;
	duckdb_v2_window_function_local_init_callback_fn local_init_cb = nullptr;
	duckdb_v2_window_function_finalize_callback_fn finalize_cb = nullptr;
	duckdb_v2_window_function_evaluate_callback_fn evaluate_cb = nullptr;
	shared_ptr<CV2UserData> user_data;
};

class CV2WindowFunctionData final : public FunctionData {
public:
	//! The function this call binds to: every V2 window function shares the same C++ callbacks
	const WindowFunctionInfo *function = nullptr;
	//! The bind data set by the user
	shared_ptr<CV2UserData> handle;

	auto Copy() const -> unique_ptr<FunctionData> override {
		auto copy = make_uniq<CV2WindowFunctionData>();
		copy->function = function;
		copy->handle = handle;
		return std::move(copy);
	}

	auto Equals(const FunctionData &other) const -> bool override {
		const auto &other_data = other.Cast<CV2WindowFunctionData>();
		if (function != other_data.function) {
			return false;
		}
		if (!handle && !other_data.handle) {
			return true;
		}
		return handle && other_data.handle && handle->Equals(*other_data.handle);
	}
};

static auto GetWindowUserBindData(const FunctionData *bind_data) -> void * {
	if (!bind_data) {
		return nullptr;
	}
	const auto &handle = bind_data->Cast<CV2WindowFunctionData>().handle;
	return handle ? handle->GetData() : nullptr;
}

static auto GetWindowFunctionInfo(const WindowExecutor &executor) -> const CV2WindowFunctionInfo & {
	return executor.wexpr.WindowFunction()->GetExtraFunctionInfo().Cast<CV2WindowFunctionInfo>();
}

//! The state of a hash group: the user's global state, and what the callbacks need to describe the hash group
class CV2WindowGlobalState final : public WindowExecutorGlobalState {
public:
	CV2WindowGlobalState(ClientContext &client, const WindowExecutor &executor, const idx_t payload_count,
	                     const ValidityMask &partition_mask, const ValidityMask &order_mask)
	    : WindowExecutorGlobalState(client, executor, payload_count, partition_mask, order_mask),
	      info(GetWindowFunctionInfo(executor)), bind_data(GetWindowUserBindData(executor.wexpr.BindInfo().get())) {
		column_ids = executor.child_idx;
		column_ids.insert(column_ids.end(), executor.arg_order_idx.begin(), executor.arg_order_idx.end());
	}

	auto GetState() const -> void * {
		return state ? state->GetData() : nullptr;
	}

	//! The [begin, end) rows of the partitions, computed on the first call
	auto GetPartitions() -> const vector<pair<idx_t, idx_t>> & {
		if (!partitions_computed) {
			for (idx_t begin = 0; begin < payload_count;) {
				idx_t n = 1;
				const auto end = WindowBoundariesState::FindNextStart(partition_mask, begin + 1, payload_count, n);
				partitions.emplace_back(begin, end);
				begin = end;
			}
			partitions_computed = true;
		}
		return partitions;
	}

public:
	const CV2WindowFunctionInfo &info;
	void *bind_data;
	//! The collection columns of the arguments, then those of the argument ORDER BY
	vector<column_t> column_ids;
	unique_ptr<CV2UserData> state;
	//! How many local states, one per worker, the hash group has made
	mutable atomic<idx_t> worker_count {0};

private:
	bool partitions_computed = false;
	vector<pair<idx_t, idx_t>> partitions;
};

class CV2WindowLocalState final : public WindowExecutorLocalState {
public:
	CV2WindowLocalState(ExecutionContext &context, const CV2WindowGlobalState &gstate)
	    : WindowExecutorLocalState(context, gstate), worker_index(gstate.worker_count++) {
	}

	auto GetState() const -> void * {
		return state ? state->GetData() : nullptr;
	}

	const idx_t worker_index;
	unique_ptr<CV2UserData> state;
};

class CV2WindowGlobalInitInfo {
public:
	CV2WindowGlobalState &gstate;
};

class CV2WindowLocalInitInfo {
public:
	const CV2WindowGlobalState &gstate;
	CV2WindowLocalState &lstate;
};

class CV2WindowFinalizeInfo {
public:
	const CV2WindowGlobalState &gstate;
	const CV2WindowLocalState &lstate;
	CV2WindowPartition &partition;
};

class CV2WindowEvaluateInfo {
public:
	const CV2WindowGlobalState &gstate;
	const CV2WindowLocalState &lstate;
	idx_t first_row;
	idx_t row_count;
	Vector &result;
};

static auto Convert(duckdb_v2_window_function_global_init_info_handle info) -> CV2WindowGlobalInitInfo * {
	return reinterpret_cast<CV2WindowGlobalInitInfo *>(info);
}
static auto Convert(CV2WindowGlobalInitInfo *info) -> duckdb_v2_window_function_global_init_info_handle {
	return reinterpret_cast<duckdb_v2_window_function_global_init_info_handle>(info);
}
static auto Convert(duckdb_v2_window_function_local_init_info_handle info) -> CV2WindowLocalInitInfo * {
	return reinterpret_cast<CV2WindowLocalInitInfo *>(info);
}
static auto Convert(CV2WindowLocalInitInfo *info) -> duckdb_v2_window_function_local_init_info_handle {
	return reinterpret_cast<duckdb_v2_window_function_local_init_info_handle>(info);
}
static auto Convert(duckdb_v2_window_function_finalize_info_handle info) -> CV2WindowFinalizeInfo * {
	return reinterpret_cast<CV2WindowFinalizeInfo *>(info);
}
static auto Convert(CV2WindowFinalizeInfo *info) -> duckdb_v2_window_function_finalize_info_handle {
	return reinterpret_cast<duckdb_v2_window_function_finalize_info_handle>(info);
}
static auto Convert(duckdb_v2_window_function_evaluate_info_handle info) -> CV2WindowEvaluateInfo * {
	return reinterpret_cast<CV2WindowEvaluateInfo *>(info);
}
static auto Convert(CV2WindowEvaluateInfo *info) -> duckdb_v2_window_function_evaluate_info_handle {
	return reinterpret_cast<duckdb_v2_window_function_evaluate_info_handle>(info);
}

//! Runs a callback, and throws the error it reported
template <class CALLBACK, class INFO>
static void InvokeWindowCallback(CALLBACK callback, INFO *info, ClientContext &client) {
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(client);
	callback(Convert(info), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static auto CV2WindowBind(BindWindowFunctionInput &input) -> unique_ptr<FunctionData> {
	auto &bound_function = input.GetBoundFunction();
	const auto &info = bound_function.GetExtraFunctionInfo().Cast<CV2WindowFunctionInfo>();

	auto result = make_uniq<CV2WindowFunctionData>();
	result->function = &info;
	if (!info.bind_cb) {
		return std::move(result);
	}

	CV2ExpressionBindInfo bind_info(bound_function, info.GetUserData(), input);
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(input.GetClientContext());
	info.bind_cb(Convert(&bind_info), Convert(&callback_context), &err_ptr);

	if (bind_info.out_bind_data) {
		result->handle = std::move(bind_info.out_bind_data);
	}
	if (err.HasError()) {
		err.ThrowAsException();
	}
	return std::move(result);
}

static void CV2WindowSharing(WindowExecutor &executor, WindowSharedExpressions &shared) {
	// The arguments, and the argument ORDER BY, are read from the collection in finalize
	const auto &wexpr = executor.wexpr;
	for (auto &child : wexpr.GetChildren()) {
		executor.child_idx.emplace_back(shared.RegisterCollection(child, false));
	}
	for (auto &order : wexpr.ArgOrders()) {
		executor.arg_order_idx.emplace_back(shared.RegisterCollection(order.expression, false));
	}
}

static auto CV2WindowGlobalInit(ClientContext &client, const WindowExecutor &executor, const idx_t payload_count,
                                const ValidityMask &partition_mask, const ValidityMask &order_mask)
    -> unique_ptr<GlobalSinkState> {
	auto gstate = make_uniq<CV2WindowGlobalState>(client, executor, payload_count, partition_mask, order_mask);
	if (gstate->info.global_init_cb) {
		CV2WindowGlobalInitInfo args {*gstate};
		InvokeWindowCallback(gstate->info.global_init_cb, &args, client);
	}
	return std::move(gstate);
}

static auto CV2WindowLocalInit(ExecutionContext &context, const GlobalSinkState &gstate_p)
    -> unique_ptr<LocalSinkState> {
	auto &gstate = gstate_p.Cast<CV2WindowGlobalState>();
	auto lstate = make_uniq<CV2WindowLocalState>(context, gstate);
	if (gstate.info.local_init_cb) {
		CV2WindowLocalInitInfo args {gstate, *lstate};
		InvokeWindowCallback(gstate.info.local_init_cb, &args, context.client);
	}
	return std::move(lstate);
}

static void CV2WindowFinalize(ExecutionContext &context, optional_ptr<WindowCollection> collection,
                              OperatorSinkInput &sink) {
	auto &gstate = sink.global_state.Cast<CV2WindowGlobalState>();
	auto &lstate = sink.local_state.Cast<CV2WindowLocalState>();
	if (!gstate.info.finalize_cb) {
		return;
	}

	// The hash group as a window partition without FILTER or frames, read through cursors of this worker
	const vector<bool> all_valid;
	const ValidityMask filter_mask;
	const FrameStats stats;
	const ColumnDataCollection *inputs = collection ? collection->inputs.get() : nullptr;
	WindowPartitionInput input(context, inputs, gstate.payload_count, gstate.column_ids, all_valid, filter_mask, stats,
	                           sink.interrupt_state);
	// Destroyed when the callback returns, which unpins the pages the cursors read
	CV2WindowState cursors;
	CV2WindowPartition partition(input, cursors);

	CV2WindowFinalizeInfo args {gstate, lstate, partition};
	InvokeWindowCallback(gstate.info.finalize_cb, &args, context.client);
}

static void CV2WindowEvaluate(ExecutionContext &context, DataChunk &eval_chunk, DataChunk &bounds, Vector &result,
                              idx_t row_idx, OperatorSinkInput &sink) {
	auto &gstate = sink.global_state.Cast<CV2WindowGlobalState>();
	auto &lstate = sink.local_state.Cast<CV2WindowLocalState>();
	const auto count = eval_chunk.size();

	// The window executor sizes the result only after the callback, which writes rows [0, count) through functions
	// that check them against the vector's size
	if (result.GetVectorType() == VectorType::FLAT_VECTOR && result.size() < count &&
	    FlatVector::GetCapacity(result) >= count) {
		FlatVector::SetSize(result, count);
	}

	CV2WindowEvaluateInfo args {gstate, lstate, row_idx, count, result};
	InvokeWindowCallback(gstate.info.evaluate_cb, &args, context.client);
}

class CV2WindowFunction {
public:
	explicit CV2WindowFunction(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and builds the window function to register on `target`.
	auto Build(DatabaseInstance &target) -> WindowFunction {
		CheckRegistrationTarget(db, target, "window function");
		if (name.empty()) {
			throw InvalidInputException("Function name cannot be empty.");
		}
		if (!info.evaluate_cb) {
			throw InvalidInputException("Evaluate callback must be set for the function.");
		}
		const auto &return_type = signature.GetReturnType();
		if (return_type.id() == LogicalTypeId::INVALID) {
			throw InvalidInputException("Return type must be set for the function.");
		}
		if (!return_type.IsComplete()) {
			throw InvalidInputException("Return type must be a fully defined concrete type");
		}
		signature.Verify();

		// Always bound, even without a user bind callback: the bind data identifies the function
		WindowFunction function(name, {}, return_type, ExpressionType::WINDOW_FUNCTION, CV2WindowBind, nullptr,
		                        CV2WindowSharing, CV2WindowGlobalInit, CV2WindowLocalInit, nullptr, CV2WindowFinalize,
		                        CV2WindowEvaluate);
		function.GetSignature() = signature;
		// The callbacks' error slots make failure part of the API contract
		function.SetFallible();
		function.SetCanOrderBy(allow_order_by);
		function.SetCanIgnoreNulls(allow_ignore_nulls);
		function.SetCanDistinct(false);
		function.SetCanFilter(false);
		function.SetCanExclude(false);
		function.SetExtraFunctionInfo<CV2WindowFunctionInfo>(info);
		return function;
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	FunctionSignature signature;
	CV2FunctionDocs docs;
	CV2WindowFunctionInfo info;
	Identifier name;
	bool allow_order_by = false;
	bool allow_ignore_nulls = false;
};

static auto Convert(duckdb_v2_window_function_handle func) -> CV2WindowFunction * {
	return reinterpret_cast<CV2WindowFunction *>(func);
}
static auto Convert(CV2WindowFunction *func) -> duckdb_v2_window_function_handle {
	return reinterpret_cast<duckdb_v2_window_function_handle>(func);
}

static auto ConvertState(duckdb_v2_opaque *state) -> unique_ptr<CV2UserData> {
	return make_uniq<CV2UserData>(state->ptr, state->destroy, state->equals);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_window_function_create(duckdb_v2_factory_handle factory,
                                                 duckdb_v2_window_function_handle *function,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(function);
	*function = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2WindowFunction>(Convert(factory)->GetDatabase());
		*function = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_function_set_name(duckdb_v2_window_function_handle function, const char *name,
                                                   idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(function)->name = duckdb::Identifier(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_get_docs(duckdb_v2_window_function_handle function,
                                                   duckdb_v2_function_docs_handle *docs,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(docs);
	return WithErrorHandler(err, [&]() { *docs = Convert(&Convert(function)->docs); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_get_signature(duckdb_v2_window_function_handle function,
                                                        duckdb_v2_function_signature_handle *sig,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(sig);
	return WithErrorHandler(err, [&]() { *sig = Convert(&Convert(function)->signature); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_set_user_data(duckdb_v2_window_function_handle function,
                                                        duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(function)->info.user_data =
		    duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_function_set_option(duckdb_v2_window_function_handle function,
                                                     DUCKDB_V2_WINDOW_FUNCTION_OPTION option, bool enable,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		switch (option) {
		case DUCKDB_V2_WINDOW_FUNCTION_OPTION_ALLOW_ORDER_BY:
			self.allow_order_by = enable;
			break;
		case DUCKDB_V2_WINDOW_FUNCTION_OPTION_ALLOW_IGNORE_NULLS:
			self.allow_ignore_nulls = enable;
			break;
		default:
			throw duckdb::InvalidInputException("Unknown window function option %d", static_cast<int>(option));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_function_set_bind_callback(duckdb_v2_window_function_handle function,
                                                            duckdb_v2_window_function_bind_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.bind_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_set_global_init_callback(duckdb_v2_window_function_handle function,
                                                   duckdb_v2_window_function_global_init_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.global_init_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_set_local_init_callback(duckdb_v2_window_function_handle function,
                                                  duckdb_v2_window_function_local_init_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.local_init_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_set_finalize_callback(duckdb_v2_window_function_handle function,
                                                                duckdb_v2_window_function_finalize_callback_fn callback,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.finalize_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_set_evaluate_callback(duckdb_v2_window_function_handle function,
                                                                duckdb_v2_window_function_evaluate_callback_fn callback,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.evaluate_cb = callback; });
}

// Global init

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_user_data(duckdb_v2_window_function_global_init_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.info.GetUserData(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_bind_data(duckdb_v2_window_function_global_init_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_row_count(duckdb_v2_window_function_global_init_info_handle info,
                                                    idx_t *row_count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(row_count);
	return WithErrorHandler(err, [&]() { *row_count = Convert(info)->gstate.payload_count; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_partition_count(duckdb_v2_window_function_global_init_info_handle info,
                                                          idx_t *partition_count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(partition_count);
	return WithErrorHandler(err, [&]() { *partition_count = Convert(info)->gstate.GetPartitions().size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_partition(duckdb_v2_window_function_global_init_info_handle info, idx_t index,
                                                    idx_t *begin, idx_t *end, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(begin);
	DUCKDB_CHECK_ARG(end);
	return WithErrorHandler(err, [&]() {
		const auto &partitions = Convert(info)->gstate.GetPartitions();
		if (index >= partitions.size()) {
			throw duckdb::InvalidInputException("Partition %llu is out of range: the hash group has %llu partitions",
			                                    index, partitions.size());
		}
		*begin = partitions[index].first;
		*end = partitions[index].second;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_ignore_nulls(duckdb_v2_window_function_global_init_info_handle info,
                                                       bool *ignore_nulls, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(ignore_nulls);
	return WithErrorHandler(err, [&]() { *ignore_nulls = Convert(info)->gstate.executor.wexpr.IgnoreNulls(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_argument_order_count(duckdb_v2_window_function_global_init_info_handle info,
                                                               idx_t *order_count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(order_count);
	return WithErrorHandler(err, [&]() { *order_count = Convert(info)->gstate.executor.wexpr.ArgOrders().size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_global_init_get_argument_order(duckdb_v2_window_function_global_init_info_handle info,
                                                         idx_t index, bool *descending, bool *nulls_first,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		const auto &orders = Convert(info)->gstate.executor.wexpr.ArgOrders();
		if (index >= orders.size()) {
			throw duckdb::InvalidInputException("Order %llu is out of range: the call orders by %llu expressions",
			                                    index, orders.size());
		}
		if (descending) {
			*descending = orders[index].type == duckdb::OrderType::DESCENDING;
		}
		if (nulls_first) {
			*nulls_first = orders[index].null_order == duckdb::OrderByNullType::NULLS_FIRST;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_function_global_init_set_state(duckdb_v2_window_function_global_init_info_handle info,
                                                                duckdb_v2_opaque *state,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { Convert(info)->gstate.state = ConvertState(state); });
}

// Local init

DUCKDB_V2_ERROR
duckdb_v2_window_function_local_init_get_user_data(duckdb_v2_window_function_local_init_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.info.GetUserData(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_local_init_get_bind_data(duckdb_v2_window_function_local_init_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_local_init_get_global_state(duckdb_v2_window_function_local_init_info_handle info,
                                                      void **state, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(info)->gstate.GetState(); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_local_init_set_state(duckdb_v2_window_function_local_init_info_handle info,
                                                               duckdb_v2_opaque *state,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { Convert(info)->lstate.state = ConvertState(state); });
}

// Finalize

DUCKDB_V2_ERROR duckdb_v2_window_function_finalize_get_user_data(duckdb_v2_window_function_finalize_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.info.GetUserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_finalize_get_bind_data(duckdb_v2_window_function_finalize_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_finalize_get_global_state(duckdb_v2_window_function_finalize_info_handle info, void **state,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(info)->gstate.GetState(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_finalize_get_local_state(duckdb_v2_window_function_finalize_info_handle info, void **state,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(info)->lstate.GetState(); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_finalize_get_partition(duckdb_v2_window_function_finalize_info_handle info,
                                                                 duckdb_v2_window_partition_handle *partition,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(partition);
	*partition = nullptr;
	return WithErrorHandler(err, [&]() { *partition = Convert(&Convert(info)->partition); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_finalize_get_worker_index(duckdb_v2_window_function_finalize_info_handle info,
                                                    idx_t *worker_index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(worker_index);
	return WithErrorHandler(err, [&]() { *worker_index = Convert(info)->lstate.worker_index; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_finalize_get_worker_count(duckdb_v2_window_function_finalize_info_handle info,
                                                    idx_t *worker_count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(worker_count);
	// Every local state is made before the first finalize of the hash group
	return WithErrorHandler(err, [&]() { *worker_count = Convert(info)->gstate.worker_count.load(); });
}

// Evaluate

DUCKDB_V2_ERROR duckdb_v2_window_function_evaluate_get_user_data(duckdb_v2_window_function_evaluate_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.info.GetUserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_evaluate_get_bind_data(duckdb_v2_window_function_evaluate_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->gstate.bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_evaluate_get_global_state(duckdb_v2_window_function_evaluate_info_handle info, void **state,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(info)->gstate.GetState(); });
}

DUCKDB_V2_ERROR
duckdb_v2_window_function_evaluate_get_local_state(duckdb_v2_window_function_evaluate_info_handle info, void **state,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(info)->lstate.GetState(); });
}

DUCKDB_V2_ERROR duckdb_v2_window_function_evaluate_get_rows(duckdb_v2_window_function_evaluate_info_handle info,
                                                            idx_t *first_row, idx_t *row_count,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		if (first_row) {
			*first_row = Convert(info)->first_row;
		}
		if (row_count) {
			*row_count = Convert(info)->row_count;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_function_evaluate_get_result(duckdb_v2_window_function_evaluate_info_handle info,
                                                              duckdb_v2_vector_handle *vector,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);
	*vector = nullptr;
	return WithErrorHandler(err, [&]() { *vector = Convert(&Convert(info)->result); });
}

// Register

DUCKDB_V2_ERROR duckdb_v2_connection_register_window_function(duckdb_v2_connection_handle conn,
                                                              duckdb_v2_window_function_handle function,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &context = *Convert(conn)->context;
		context.RunFunctionInTransaction([&]() {
			auto &self = *Convert(function);
			duckdb::CreateWindowFunctionInfo info(self.Build(*context.db));
			self.docs.AddTo(self.signature, info);
			info.on_conflict = duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
			auto &catalog = duckdb::Catalog::GetSystemCatalog(context);
			catalog.CreateFunction(context, info);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_window_function(duckdb_v2_extension_handle extension,
                                                             duckdb_v2_window_function_handle function,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &loader = GetExtensionLoader(extension);
		duckdb::CreateWindowFunctionInfo info(self.Build(loader.GetDatabaseInstance()));
		self.docs.AddTo(self.signature, info);
		info.on_conflict = duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
		loader.RegisterFunction(std::move(info));
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_function_destroy(duckdb_v2_window_function_handle *function) {
	return WithErrorHandler(nullptr, [&]() {
		if (!function) {
			return;
		}
		if (*function) {
			delete Convert(*function);
			*function = nullptr;
		}
	});
}
