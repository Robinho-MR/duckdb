#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

namespace duckdb::capiv2 {

class CV2FunctionData final : public FunctionData {
public:
	// The bind data set by the user
	shared_ptr<CV2UserData> handle;

	auto Copy() const -> unique_ptr<FunctionData> override {
		auto copy = make_uniq<CV2FunctionData>();
		copy->handle = handle;
		return std::move(copy);
	}

	auto Equals(const FunctionData &other) const -> bool override {
		const auto &other_data = other.Cast<CV2FunctionData>();
		return handle && other_data.handle && handle->Equals(*other_data.handle);
	}
};

//! The bind data of a call of a function with a lambda: the bind data set by the user, and the lambda the engine
//! keeps with the call, so that its rewrites of the lambda reach the expression that runs
class CV2LambdaFunctionData final : public LambdaFunctionData {
public:
	CV2LambdaFunctionData(shared_ptr<CV2UserData> handle_p, idx_t lambda_index_p,
	                      unique_ptr<CV2BoundExpression> lambda_p)
	    : handle(std::move(handle_p)), lambda_index(lambda_index_p), lambda(std::move(lambda_p)) {
	}

	shared_ptr<CV2UserData> handle;
	//! The argument the lambda is passed at
	idx_t lambda_index;
	unique_ptr<CV2BoundExpression> lambda;

	auto Copy() const -> unique_ptr<FunctionData> override {
		return make_uniq<CV2LambdaFunctionData>(handle, lambda_index, lambda->Copy());
	}

	auto Equals(const FunctionData &other_p) const -> bool override {
		const auto &other = other_p.Cast<CV2LambdaFunctionData>();
		const bool handles_equal = handle == other.handle || (handle && other.handle && handle->Equals(*other.handle));
		return handles_equal && lambda_index == other.lambda_index && lambda->Equals(*other.lambda);
	}

	auto GetLambdaExpression() const -> optional_ptr<const Expression> override {
		return lambda->expression.get();
	}

	//! The lambda is always one of the children: the call binds again when a plan is read back
	auto RecoverLambdaChild() const -> unique_ptr<Expression> override {
		return nullptr;
	}
};

//! The bind data set by the user, of either kind of bind data
static auto UserBindData(const BoundScalarFunction &function, optional_ptr<const FunctionData> bind_data)
    -> optional_ptr<const shared_ptr<CV2UserData>> {
	if (!bind_data) {
		return nullptr;
	}
	if (function.HasBindLambdaCallback()) {
		return &bind_data->Cast<CV2LambdaFunctionData>().handle;
	}
	return &bind_data->Cast<CV2FunctionData>().handle;
}

//! The bind data of a call replaced by another call: the bound replacement, which bind_expression emits instead
class CV2ReplacementData final : public FunctionData {
public:
	explicit CV2ReplacementData(unique_ptr<Expression> expression_p) : expression(std::move(expression_p)) {
	}

	unique_ptr<Expression> expression;

	auto Copy() const -> unique_ptr<FunctionData> override {
		return make_uniq<CV2ReplacementData>(expression->Copy());
	}

	auto Equals(const FunctionData &other) const -> bool override {
		return expression->Equals(*other.Cast<CV2ReplacementData>().expression);
	}
};

class CV2FunctionLocalState final : public FunctionLocalState {
public:
	CV2UserData handle;
};

//! How deep replacement calls may nest, so that a function replacing its call with itself fails to bind
static constexpr idx_t MAX_REPLACEMENT_DEPTH = 32;
//! The replacement calls being bound on this thread
static thread_local idx_t replacement_depth = 0;

class CV2ReplacementDepthGuard {
public:
	CV2ReplacementDepthGuard() {
		if (replacement_depth >= MAX_REPLACEMENT_DEPTH) {
			throw BinderException(
			    "Scalar function replacements nest more than %llu calls deep: a function replaces its "
			    "call with itself, directly or through other functions",
			    MAX_REPLACEMENT_DEPTH);
		}
		replacement_depth++;
	}
	~CV2ReplacementDepthGuard() {
		replacement_depth--;
	}
	CV2ReplacementDepthGuard(const CV2ReplacementDepthGuard &) = delete;
	CV2ReplacementDepthGuard &operator=(const CV2ReplacementDepthGuard &) = delete;
};

static constexpr const char *SCALAR_BIND_DATA_ERROR =
    "Scalar functions set the bind data through duckdb_v2_scalar_function_bind_set_bind_data";

//! The arguments of a scalar call before they are cast to the parameter types - the bind data cannot be set
class CV2ResolveTypesBindInfo final : public CV2FunctionBindInfo {
public:
	CV2ResolveTypesBindInfo(const BoundScalarFunction &function, void *user_data,
	                        const ResolveScalarFunctionTypesInput &input, vector<bool> converted_p)
	    : CV2FunctionBindInfo(function, user_data), input(input), converted(std::move(converted_p)) {
		D_ASSERT(GetArgCount() == input.GetArgumentCount());
		bind_data_error = SCALAR_BIND_DATA_ERROR;
	}

	LogicalType GetArgType(idx_t index) const override {
		if (index < converted.size() && converted[index]) {
			// the argument of a wildcard parameter that the binder casts to the type the wildcard resolved to
			return input.GetBoundFunction().GetArguments()[index];
		}
		return input.GetArgumentType(index);
	}
	Value GetArgValue(idx_t index) const override {
		return input.GetConstant(index);
	}
	unique_ptr<Expression> GetArgExpression(idx_t index) const override {
		return input.GetArguments()[index]->Copy();
	}
	ClientContext &GetClientContext() const override {
		return input.GetClientContext();
	}
	DecimalWidthLimit GetDecimalWidthLimit() const override {
		return input.GetDecimalWidthLimit();
	}

private:
	const ResolveScalarFunctionTypesInput &input;
	//! Per argument, whether its wildcard parameter resolved to another type than the argument's
	vector<bool> converted;
};

class CV2BindInfo {
public:
	explicit CV2BindInfo(idx_t arg_count) : arg_count(arg_count) {
	}

	//! The number of arguments of the call
	idx_t arg_count;
	//! The bind data the callback set, or nullptr
	shared_ptr<CV2UserData> out_bind_data;
	//! The stability the callback set for this call, if any
	optional<FunctionStability> stability;
	//! The fallibility the callback set for this call, if any
	optional<FunctionErrors> error_mode;
	//! The monotonicity the callback set for this call, per argument
	vector<pair<idx_t, Monotonicity>> monotonicity;
	//! The function the callback replaced the call with, if any
	optional<string> replacement_name;
	vector<idx_t> replacement_args;
	//! The constant the callback replaced the call with, if any
	optional<Value> replacement_constant;
	//! The argument, and the type to cast it to, the callback replaced the call with, if any
	optional<pair<idx_t, LogicalType>> replacement_cast;

	//! A call is replaced at most once
	void CheckNotReplaced() const {
		if (replacement_name || replacement_constant || replacement_cast) {
			throw InvalidInputException("The scalar function call being bound was already replaced: a bind callback "
			                            "replaces its call at most once");
		}
	}

	//! The argument the lambda is passed at, for a function with a lambda
	optional_idx lambda_index;
	//! The type the callback cast the result of the lambda's body to, if any
	optional<LogicalType> lambda_return_type;
};

static auto Convert(duckdb_v2_scalar_function_bind_info_handle info) -> CV2BindInfo * {
	return reinterpret_cast<CV2BindInfo *>(info);
}
static auto Convert(CV2BindInfo *info) -> duckdb_v2_scalar_function_bind_info_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_bind_info_handle>(info);
}

class CV2ResolveTypesInfo {
public:
	explicit CV2ResolveTypesInfo(BoundScalarFunction &bound_function) : bound_function(bound_function) {
	}

	BoundScalarFunction &bound_function;
};

static auto Convert(duckdb_v2_scalar_function_resolve_types_info_handle info) -> CV2ResolveTypesInfo * {
	return reinterpret_cast<CV2ResolveTypesInfo *>(info);
}
static auto Convert(CV2ResolveTypesInfo *info) -> duckdb_v2_scalar_function_resolve_types_info_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_resolve_types_info_handle>(info);
}

class CV2InitInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	//! The bind data of a function with a lambda, which holds the lambda
	optional_ptr<const CV2LambdaFunctionData> lambda_data;

	duckdb_v2_opaque out_init_data = {};
};

static auto Convert(duckdb_v2_scalar_function_init_info_handle info) -> CV2InitInfo * {
	return reinterpret_cast<CV2InitInfo *>(info);
}
static auto Convert(CV2InitInfo *info) -> duckdb_v2_scalar_function_init_info_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_init_info_handle>(info);
}

class CV2ExecInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	void *in_init_data = nullptr;

	DataChunk *input;
	//! Tells the four parts of the argument list apart
	const BoundScalarFunction *function = nullptr;
	Vector *result;
};

static auto Convert(duckdb_v2_scalar_function_exec_info_handle info) -> CV2ExecInfo * {
	return reinterpret_cast<CV2ExecInfo *>(info);
}
static auto Convert(CV2ExecInfo *info) -> duckdb_v2_scalar_function_exec_info_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_exec_info_handle>(info);
}

class CV2ScalarStatsInfo {
public:
	CV2ScalarStatsInfo(const BoundScalarFunction &function, BaseStatistics &result)
	    : function(function), result_stats(CV2Stats::Writable(result)) {
	}

	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	//! Tells the four parts of the argument list apart
	const BoundScalarFunction &function;
	vector<CV2Stats> arg_stats;
	CV2Stats result_stats;
	//! What the engine's own propagation reads
	optional_ptr<ClientContext> context;
	optional_ptr<FunctionStatisticsInput> input;
	//! The argument that takes the place of the call
	optional_idx replacement_argument;
};

static auto Convert(duckdb_v2_scalar_function_stats_info_handle info) -> CV2ScalarStatsInfo * {
	return reinterpret_cast<CV2ScalarStatsInfo *>(info);
}
static auto Convert(CV2ScalarStatsInfo *info) -> duckdb_v2_scalar_function_stats_info_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_stats_info_handle>(info);
}

class CV2ScalarFunctionInfo : public ScalarFunctionInfo {
public:
	duckdb_v2_scalar_function_resolve_types_callback_fn resolve_types_cb = nullptr;
	duckdb_v2_scalar_function_bind_callback_fn bind_cb = nullptr;
	duckdb_v2_scalar_function_init_callback_fn init_cb = nullptr;
	duckdb_v2_scalar_function_exec_callback_fn exec_cb = nullptr;
	duckdb_v2_scalar_function_stats_callback_fn stats_cb = nullptr;
	duckdb_v2_scalar_function_lambda_callback_fn lambda_cb = nullptr;
	shared_ptr<CV2UserData> user_data = nullptr;
	//! The schema the function is registered in, where a replacement call is looked up
	Identifier schema = Identifier::DefaultSchema();
};

//! What the lambda callback reads, and the parameter types it sets
class CV2LambdaInfo {
public:
	CV2LambdaInfo(void *user_data, const vector<LogicalType> &arg_types, idx_t parameter_count,
	              LogicalType body_return_type)
	    : in_user_data(user_data), arg_types(arg_types), parameter_count(parameter_count),
	      body_return_type(std::move(body_return_type)), out_parameter_types(parameter_count) {
	}

	void *in_user_data;
	const vector<LogicalType> &arg_types;
	idx_t parameter_count;
	//! INVALID while the body is not bound
	LogicalType body_return_type;
	//! Whether the callback read the return type of the body before it was known
	bool read_unknown_body_return_type = false;
	//! INVALID for a parameter the callback did not set
	vector<LogicalType> out_parameter_types;
};

static auto Convert(duckdb_v2_scalar_function_lambda_info_handle info) -> CV2LambdaInfo * {
	return reinterpret_cast<CV2LambdaInfo *>(info);
}
static auto Convert(CV2LambdaInfo *info) -> duckdb_v2_scalar_function_lambda_info_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_lambda_info_handle>(info);
}

//! Calls the lambda callback, returning the parameter types it set
static auto ResolveLambdaParameterTypes(const CV2ScalarFunctionInfo &info, ClientContext &context,
                                        const vector<LogicalType> &arg_types, idx_t parameter_count,
                                        const LogicalType &body_return_type, bool &read_unknown_body_return_type)
    -> vector<LogicalType> {
	// a literal argument is reported as the type its value takes
	vector<LogicalType> normalized_types;
	for (auto &type : arg_types) {
		if (TypeVisitor::Contains(type, LogicalTypeId::UNKNOWN)) {
			// a prepared statement binds the call again once its parameters are known
			throw ParameterNotResolvedException();
		}
		const bool is_literal =
		    type.id() == LogicalTypeId::STRING_LITERAL || type.id() == LogicalTypeId::INTEGER_LITERAL;
		normalized_types.push_back(is_literal ? LogicalType::NormalizeType(type) : type);
	}
	CV2LambdaInfo lambda_info(info.user_data ? info.user_data->GetData() : nullptr, normalized_types, parameter_count,
	                          body_return_type);
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.lambda_cb(Convert(&lambda_info), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	for (idx_t i = 0; i < parameter_count; i++) {
		if (lambda_info.out_parameter_types[i].id() == LogicalTypeId::INVALID) {
			throw BinderException("The lambda callback did not set the type of lambda parameter %llu", i);
		}
	}
	read_unknown_body_return_type = lambda_info.read_unknown_body_return_type;
	return std::move(lambda_info.out_parameter_types);
}

//! The lambda callback of the engine: asks the function's callback for the type of one parameter
static auto CV2ScalarBindLambda(ClientContext &context, const vector<LogicalType> &function_child_types,
                                idx_t parameter_idx, optional_ptr<BindLambdaContext> bind_lambda_context)
    -> LogicalType {
	if (!bind_lambda_context) {
		throw InternalException("A stable API lambda function is bound without the context of its call");
	}
	auto &lambda_context = bind_lambda_context->Cast<FunctionBindLambdaContext>();
	const auto &info = lambda_context.function.GetExtraFunctionInfo().Cast<CV2ScalarFunctionInfo>();
	bool read_unknown_body_return_type = false;
	auto types = ResolveLambdaParameterTypes(info, context, function_child_types, lambda_context.parameter_count,
	                                         lambda_context.body_return_type, read_unknown_body_return_type);
	if (read_unknown_body_return_type) {
		lambda_context.reads_body_return_type = true;
	}
	D_ASSERT(parameter_idx < types.size());
	return types[parameter_idx];
}

//! Records the types the body of a lambda reads its own parameters as, not counting the lambdas nested in it
static void CollectParameterReads(const Expression &expr, idx_t parameter_count, vector<LogicalType> &types) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		auto &ref = expr.Cast<BoundReferenceExpression>();
		if (ref.Index() < parameter_count) {
			types[parameter_count - ref.Index() - 1] = ref.GetReturnType();
		}
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA) {
		for (auto &capture : expr.Cast<BoundLambdaExpression>().Captures()) {
			CollectParameterReads(*capture, parameter_count, types);
		}
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { CollectParameterReads(child, parameter_count, types); });
}

//! The lambda of a call, as the function's expressions see it
static auto CreateLambda(const CV2ScalarFunctionInfo &info, ClientContext &context,
                         const vector<LogicalType> &arg_types, const Expression &argument)
    -> unique_ptr<CV2BoundExpression> {
	if (argument.GetExpressionClass() != ExpressionClass::BOUND_LAMBDA) {
		throw BinderException("Invalid lambda expression!");
	}
	auto &lambda = argument.Cast<BoundLambdaExpression>();
	auto &body = *lambda.LambdaExpr();
	bool read_unknown_body_return_type = false;
	auto parameter_types = ResolveLambdaParameterTypes(info, context, arg_types, lambda.ParameterCount(),
	                                                   body.GetReturnType(), read_unknown_body_return_type);
	// the body was bound with the types it reads, which are the types it must be run with
	CollectParameterReads(body, parameter_types.size(), parameter_types);
	vector<LogicalType> capture_types;
	for (auto &capture : lambda.Captures()) {
		capture_types.push_back(capture->GetReturnType());
	}
	return make_uniq<CV2BoundExpression>(std::move(parameter_types), std::move(capture_types), body.Copy());
}

//! Throws unless the argument at `index` is the lambda of a function with a lambda callback
static void CheckLambdaIndex(const CV2ScalarFunctionInfo &info, const BoundScalarFunction &function, idx_t index) {
	if (!info.lambda_cb) {
		throw InvalidInputException("The function takes no lambda");
	}
	auto &arguments = function.GetArguments();
	if (index >= arguments.size() || arguments[index].id() != LogicalTypeId::LAMBDA) {
		throw InvalidInputException("Argument %llu is not the lambda of the call", index);
	}
}

static auto CV2ScalarResolveTypes(ResolveScalarFunctionTypesInput &input) -> void {
	auto &bound_function = input.GetBoundFunction();
	const auto &info = bound_function.GetExtraFunctionInfo().Cast<CV2ScalarFunctionInfo>();

	auto converted =
	    ResolveWildcardParameters(bound_function.GetName(), bound_function.GetArguments(), input.GetArguments());
	if (!info.resolve_types_cb) {
		return;
	}

	CV2ResolveTypesBindInfo bind_info(bound_function, info.user_data ? info.user_data->GetData() : nullptr, input,
	                                  std::move(converted));
	CV2ResolveTypesInfo result_info(bound_function);
	bind_info.schema = info.schema;
	if (info.lambda_cb) {
		bind_info.get_lambda = [&](idx_t index) {
			CheckLambdaIndex(info, bound_function, index);
			vector<LogicalType> arg_types;
			for (idx_t i = 0; i < input.GetArgumentCount(); i++) {
				arg_types.push_back(input.GetArgumentType(i));
			}
			return CreateLambda(info, input.GetClientContext(), arg_types, *input.GetArguments()[index]);
		};
	}

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(input.GetClientContext());
	info.resolve_types_cb(Convert(&bind_info), Convert(&result_info), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (IsWildcardType(bound_function.GetReturnType())) {
		throw InvalidInputException("The resolve types callback of %s must set a concrete return type in place of its "
		                            "wildcard return type %s",
		                            bound_function.GetName(), bound_function.GetReturnType().ToString());
	}
}

//! Emits the bound replacement of a replaced call
static auto CV2ScalarEmitReplacement(FunctionBindExpressionInput &input) -> unique_ptr<Expression> {
	return input.bind_data->Cast<CV2ReplacementData>().expression->Copy();
}

//! How much a stability restricts reuse of the result: VOLATILE restricts most
static auto StabilityRank(FunctionStability stability) -> idx_t {
	switch (stability) {
	case FunctionStability::CONSISTENT:
		return 0;
	case FunctionStability::CONSISTENT_WITHIN_QUERY:
		return 1;
	case FunctionStability::VOLATILE:
		return 2;
	default:
		throw InternalException("Unknown function stability");
	}
}

//! Makes bind_expression emit the bound replacement in place of the call being bound
static auto CV2ScalarUseReplacement(BindScalarFunctionInput &input, unique_ptr<Expression> expression,
                                    const optional<FunctionStability> &bind_stability) -> unique_ptr<FunctionData> {
	// the call is as stable as the expression it is replaced with, which binding it already accounted for
	auto stability = FunctionStability::CONSISTENT;
	if (expression->IsVolatile()) {
		stability = FunctionStability::VOLATILE;
	} else if (expression->RequiresRebind()) {
		stability = FunctionStability::CONSISTENT_WITHIN_QUERY;
	}
	// unless the bind callback set a stricter one for the call, e.g. because it picked the replacement from state
	// outside the query - the stability the function was registered with does not count
	if (bind_stability && StabilityRank(*bind_stability) > StabilityRank(stability)) {
		stability = *bind_stability;
		// the emitted replacement carries the declaration, as folding and index validation read it from there
		if (expression->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			expression->Cast<BoundFunctionExpression>().FunctionMutable().SetStability(stability);
		} else if (stability == FunctionStability::VOLATILE) {
			throw BinderException("A scalar function call declared volatile at bind time cannot be replaced with an "
			                      "expression that is not a function call");
		}
	}
	// a choice that depends on state outside the query is made again for every execution
	if (bind_stability && *bind_stability != FunctionStability::CONSISTENT && input.HasBinder()) {
		input.GetBinder().SetAlwaysRequireRebind();
	}
	input.GetBoundFunction().SetStability(stability);
	input.GetBoundFunction().SetBindExpressionCallback(CV2ScalarEmitReplacement);
	return make_uniq<CV2ReplacementData>(std::move(expression));
}

//! The binder of the query the call is bound in, if any: a replacement that depends on the query rebinds it
static auto QueryBinder(BindScalarFunctionInput &input) -> optional_ptr<Binder> {
	return input.HasBinder() ? &input.GetBinder() : nullptr;
}

//! Binds the replacement call, which bind_expression then emits in place of the call being bound
static auto CV2ScalarReplaceCall(BindScalarFunctionInput &input, const Identifier &schema, const string &name,
                                 const vector<idx_t> &arg_indices, const optional<FunctionStability> &bind_stability)
    -> unique_ptr<FunctionData> {
	auto &context = input.GetClientContext();
	auto &arguments = input.GetArguments();
	vector<unique_ptr<Expression>> children;
	for (auto index : arg_indices) {
		if (index >= arguments.size()) {
			throw InvalidInputException("Argument index %llu of the replacement call is out of range", index);
		}
		children.push_back(arguments[index]->Copy());
	}
	CV2ReplacementDepthGuard depth_guard;
	auto &catalog = Catalog::GetSystemCatalog(context);
	QualifiedName qualified_name(catalog.GetName(), schema, Identifier(name));
	auto &entry = catalog.GetEntry<ScalarFunctionCatalogEntry>(context, qualified_name);
	auto binder = input.NestedFunctionBinder();
	ErrorData error;
	auto expression = binder.BindScalarFunction(entry, std::move(children), error, false, QueryBinder(input));
	if (!expression) {
		error.Throw();
	}
	return CV2ScalarUseReplacement(input, std::move(expression), bind_stability);
}

static auto CV2ScalarBind(BindScalarFunctionInput &input) -> unique_ptr<FunctionData> {
	const auto &info = input.GetBoundFunction().GetExtraFunctionInfo().Cast<CV2ScalarFunctionInfo>();

	auto &bound_function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	CV2ExpressionBindInfo bind_info(bound_function, info.user_data ? info.user_data->GetData() : nullptr, input);
	bind_info.bind_data_error = SCALAR_BIND_DATA_ERROR;
	bind_info.schema = info.schema;
	CV2BindInfo result_info(arguments.size());
	auto argument_types = [&]() {
		vector<LogicalType> arg_types;
		for (auto &argument : arguments) {
			arg_types.push_back(argument->GetReturnType());
		}
		return arg_types;
	};
	if (info.lambda_cb) {
		// the lambda is passed at the function's LAMBDA parameter
		auto &parameters = bound_function.GetArguments();
		for (idx_t i = 0; i < parameters.size(); i++) {
			if (parameters[i].id() == LogicalTypeId::LAMBDA) {
				result_info.lambda_index = i;
				break;
			}
		}
		if (!result_info.lambda_index.IsValid() || result_info.lambda_index.GetIndex() >= arguments.size() ||
		    arguments[result_info.lambda_index.GetIndex()]->GetExpressionClass() != ExpressionClass::BOUND_LAMBDA) {
			throw BinderException("Invalid lambda expression!");
		}
		bind_info.get_lambda = [&](idx_t index) {
			CheckLambdaIndex(info, bound_function, index);
			return CreateLambda(info, input.GetClientContext(), argument_types(), *arguments[index]);
		};
	}

	unique_ptr<FunctionData> result = nullptr;
	if (info.bind_cb) {
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		CV2CallbackContext callback_context(input.GetClientContext());
		info.bind_cb(Convert(&bind_info), Convert(&result_info), Convert(&callback_context), &err_ptr);

		if (result_info.out_bind_data && !info.lambda_cb) {
			auto set_result = make_uniq<CV2FunctionData>();
			set_result->handle = result_info.out_bind_data;
			result = std::move(set_result);
		}

		if (err.HasError()) {
			err.ThrowAsException();
		}
	}

	if (info.lambda_cb) {
		if (result_info.replacement_name || result_info.replacement_constant || result_info.replacement_cast) {
			throw BinderException("A scalar function with a lambda cannot replace its call");
		}
		const auto lambda_index = result_info.lambda_index.GetIndex();
		auto &lambda = arguments[lambda_index]->Cast<BoundLambdaExpression>();
		if (result_info.lambda_return_type) {
			auto &body = lambda.LambdaExprMutable();
			auto body_type = body->GetReturnType();
			auto cast = BoundCastExpression::AddCastToType(input.GetClientContext(), std::move(body),
			                                               *result_info.lambda_return_type);
			if (!cast) {
				throw BinderException("Could not cast lambda return type %s to %s", body_type.ToString(),
				                      result_info.lambda_return_type->ToString());
			}
			// cast in place, so that the lambda stays intact as a child of the function
			body = std::move(cast);
		}
		auto lambda_expression = CreateLambda(info, input.GetClientContext(), argument_types(), lambda);
		if (lambda_expression->expression->IsVolatile()) {
			bound_function.SetVolatile();
		}
		result = make_uniq<CV2LambdaFunctionData>(std::move(result_info.out_bind_data), lambda_index,
		                                          std::move(lambda_expression));
	}

	if (result_info.stability) {
		bound_function.SetStability(*result_info.stability);
	}
	if (result_info.error_mode) {
		bound_function.SetErrorMode(*result_info.error_mode);
	}
	for (auto &entry : result_info.monotonicity) {
		auto props = bound_function.GetArgProperties(entry.first);
		props.monotonicity = entry.second;
		bound_function.SetArgProperties(entry.first, props);
	}
	if (result_info.replacement_name) {
		return CV2ScalarReplaceCall(input, info.schema, *result_info.replacement_name, result_info.replacement_args,
		                            result_info.stability);
	}
	if (result_info.replacement_constant) {
		return CV2ScalarUseReplacement(input, make_uniq<BoundConstantExpression>(*result_info.replacement_constant),
		                               result_info.stability);
	}
	if (result_info.replacement_cast) {
		auto &arguments = input.GetArguments();
		auto index = result_info.replacement_cast->first;
		auto &type = result_info.replacement_cast->second;
		if (index >= arguments.size()) {
			throw InvalidInputException("Argument index %llu of the replacement cast is out of range", index);
		}
		auto cast = BoundCastExpression::AddCastToType(input.GetClientContext(), arguments[index]->Copy(), type);
		return CV2ScalarUseReplacement(input, Expression::PreserveReturnType(type, std::move(cast)),
		                               result_info.stability);
	}

	return result;
}

static auto CV2BindDataPointer(const BoundScalarFunction &function, optional_ptr<const FunctionData> bind_data)
    -> void * {
	auto handle = UserBindData(function, bind_data);
	return handle && *handle ? (*handle)->GetData() : nullptr;
}

unique_ptr<FunctionLocalState> CV2ScalarInitState(const BoundScalarFunction &function,
                                                  optional_ptr<const FunctionData> bind_data,
                                                  optional_ptr<ClientContext> context) {
	const auto &info = function.GetExtraFunctionInfo().Cast<CV2ScalarFunctionInfo>();
	if (!info.init_cb) {
		return nullptr;
	}

	CV2InitInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = CV2BindDataPointer(function, bind_data);
	if (info.lambda_cb && bind_data) {
		args.lambda_data = bind_data->Cast<CV2LambdaFunctionData>();
	}

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	// an index maintains its keys without a client context
	optional<CV2CallbackContext> callback_context;
	if (context) {
		callback_context.emplace(*context);
	}
	info.init_cb(Convert(&args), callback_context ? Convert(&*callback_context) : nullptr, &err_ptr);

	unique_ptr<FunctionLocalState> result = nullptr;
	if (args.out_init_data.ptr) {
		auto set_result = make_uniq<CV2FunctionLocalState>();
		set_result->handle = CV2UserData(args.out_init_data.ptr, args.out_init_data.destroy, args.out_init_data.equals);
		result = std::move(set_result);
	}

	// Throw after setting the state, so that it is destroyed even if we error.
	if (err.HasError()) {
		err.ThrowAsException();
	}
	return result;
}

void CV2ScalarInvoke(const BoundScalarFunction &function, optional_ptr<const FunctionData> bind_data,
                     optional_ptr<FunctionLocalState> local_state, optional_ptr<ClientContext> context,
                     DataChunk &input, Vector &result, CV2ErrorInfo &err) {
	const auto &info = function.GetExtraFunctionInfo().Cast<CV2ScalarFunctionInfo>();

	CV2ExecInfo args;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = CV2BindDataPointer(function, bind_data);
	if (local_state) {
		args.in_init_data = local_state->Cast<CV2FunctionLocalState>().handle.GetData();
	}
	args.input = &input;
	args.function = &function;
	args.result = &result;

	auto err_ptr = Convert(&err);
	// an index maintains its keys without a client context
	optional<CV2CallbackContext> callback_context;
	if (context) {
		callback_context.emplace(*context);
	}
	info.exec_cb(Convert(&args), callback_context ? Convert(&*callback_context) : nullptr, &err_ptr);
}

static auto CV2ScalarInit(ExpressionState &state, const BoundFunctionExpression &expr,
                          optional_ptr<const FunctionData> bind_data) -> unique_ptr<FunctionLocalState> {
	return CV2ScalarInitState(expr.Function(), bind_data,
	                          state.HasClientContext() ? &state.GetClientContext() : nullptr);
}

static auto CV2ScalarExec(DataChunk &input, ExpressionState &state, Vector &result) -> void {
	auto &expr = state.expr.Cast<BoundFunctionExpression>();
	CV2ErrorInfo err = {};
	CV2ScalarInvoke(expr.Function(), expr.BindInfo().get(), ExecuteFunctionState::GetFunctionState(state),
	                state.HasClientContext() ? &state.GetClientContext() : nullptr, input, result, err);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	FlatVector::DropAllValidMasks(result);
}

static auto CV2ScalarStats(ClientContext &context, FunctionStatisticsInput &input) -> unique_ptr<BaseStatistics> {
	const auto &function = input.expr.Function();
	const auto &info = function.GetExtraFunctionInfo().Cast<CV2ScalarFunctionInfo>();

	auto result = BaseStatistics::CreateUnknown(input.expr.GetReturnType());
	CV2ScalarStatsInfo args(function, result);
	args.context = &context;
	args.input = &input;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = CV2BindDataPointer(function, input.bind_data);
	args.arg_stats.reserve(input.child_stats.size());
	for (const auto &child_stats : input.child_stats) {
		args.arg_stats.emplace_back(child_stats);
	}

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.stats_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	if (args.replacement_argument.IsValid()) {
		const auto index = args.replacement_argument.GetIndex();
		auto argument_stats = input.child_stats[index].ToUnique();
		if (input.expr_ptr) {
			*input.expr_ptr = std::move(input.expr.GetChildrenMutable()[index]);
		}
		return argument_stats;
	}
	return result.ToUnique();
}

//! What BOOLEAN result statistics prove about a filter: a definite answer needs a known non-NULL value
static auto CV2FilterResultFromStats(const BaseStatistics &stats) -> FilterPropagateResult {
	if (stats.GetType().id() != LogicalTypeId::BOOLEAN) {
		return FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}
	if (!stats.CanHaveNoNull()) {
		// only NULLs pass no row; statistics that admit no value at all prove nothing
		return stats.CanHaveNull() ? FilterPropagateResult::FILTER_FALSE_OR_NULL
		                           : FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}
	if (!NumericStats::HasMinMax(stats)) {
		return FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}
	const auto min_value = NumericStats::Min(stats).GetValue<bool>();
	const auto max_value = NumericStats::Max(stats).GetValue<bool>();
	if (min_value != max_value) {
		return FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}
	if (min_value) {
		return stats.CanHaveNull() ? FilterPropagateResult::FILTER_TRUE_OR_NULL
		                           : FilterPropagateResult::FILTER_ALWAYS_TRUE;
	}
	return stats.CanHaveNull() ? FilterPropagateResult::FILTER_FALSE_OR_NULL
	                           : FilterPropagateResult::FILTER_ALWAYS_FALSE;
}

//! A BOOLEAN function prunes a filter on itself with the statistics its stats callback gives its result
static auto CV2ScalarFilterPrune(const FunctionStatisticsPruneInput &input) -> FilterPropagateResult {
	optional_ptr<ClientContext> context = input.context;
	// a single-column zonemap check does not ask whether the filter can fail, so ask here
	if (!context || input.function.CanThrow()) {
		return FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}
	vector<BaseStatistics> child_stats;
	child_stats.reserve(input.child_stats.size());
	for (auto &stats : input.child_stats) {
		if (!stats) {
			return FilterPropagateResult::NO_PRUNING_POSSIBLE;
		}
		child_stats.push_back(stats->Copy());
	}
	// the callback runs on a copy, so that a replacement it asks for leaves the filter intact
	auto expr_copy = input.function.Copy();
	auto &function_copy = expr_copy->Cast<BoundFunctionExpression>();
	FunctionStatisticsInput stats_input(function_copy, function_copy.BindInfoMutable(), child_stats, nullptr);
	auto result = CV2ScalarStats(*context, stats_input);
	if (!result) {
		return FilterPropagateResult::NO_PRUNING_POSSIBLE;
	}
	return CV2FilterResultFromStats(*result);
}

class CV2ScalarFunction {
public:
	explicit CV2ScalarFunction(DatabaseInstance &db) : db(db) {
		// The exec callback's error slot makes failure part of the API contract, so the function defaults to fallible:
		// a non-fallible function turns any execution error reported through the slot into an internal error.
		properties.SetFallible();
	}

	//! Validates the configuration and builds the scalar function to register on `target`. The function takes over
	//! the callbacks and user data.
	ScalarFunction Build(DatabaseInstance &target) {
		Validate(target);
		return Assemble(std::move(info));
	}

	//! Builds the function a cast is registered from: one concrete parameter, converting to the concrete return type.
	//! The handle keeps its configuration: the function gets a copy, sharing the user data.
	ScalarFunction BuildForCast(DatabaseInstance &target) {
		ValidateForCast(target);
		return Assemble(info);
	}

	//! Throws unless the function can be registered as a cast on `target`
	void ValidateForCast(DatabaseInstance &target) {
		if (signature.GetParameterCount() != 1 || signature.IsVariadic() ||
		    !signature.GetParameter(0).AcceptsPosition()) {
			throw InvalidInputException("A cast function must take exactly one standard parameter: the value to cast.");
		}
		if (!IsDataType(signature.GetParameter(0).GetType())) {
			throw InvalidInputException("The parameter of a cast function must be a fully defined concrete type");
		}
		if (info.resolve_types_cb) {
			throw InvalidInputException("A cast function cannot have a resolve types callback: its types are fixed.");
		}
		if (info.lambda_cb) {
			throw InvalidInputException("A cast function cannot take a lambda.");
		}
		// a cast converts its input as it is: there is no call whose arguments a collation could be pushed into
		if (properties.GetCollationHandling() != FunctionCollationHandling::PROPAGATE_COLLATIONS) {
			throw InvalidInputException("A cast function cannot declare a collation handling other than the default.");
		}
		Validate(target);
	}

private:
	//! Throws unless the configuration can be registered on `target`
	void Validate(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "scalar function");
		if (name.empty()) {
			throw InvalidInputException("Function name cannot be empty.");
		}
		if (!info.exec_cb) {
			throw InvalidInputException("Exec callback must be set for the function.");
		}

		const auto &return_type = signature.GetReturnType();

		// ANY and the wildcards are allowed as a placeholder return type only when a resolve types callback is present
		// to resolve the actual type.
		if (return_type.id() == LogicalTypeId::ANY) {
			if (info.resolve_types_cb == nullptr) {
				throw InvalidInputException(
				    "An ANY return type requires a resolve types callback to set the concrete return type.");
			}
		} else if (IsWildcardType(return_type)) {
			if (info.resolve_types_cb == nullptr) {
				throw InvalidInputException("A wildcard return type requires a resolve types callback to set the "
				                            "concrete return type.");
			}
		} else {
			if (return_type.id() == LogicalTypeId::INVALID) {
				throw InvalidInputException("Return type must be set for the function.");
			}
			// a template is concrete once a call binds it: the parameters it occurs in determine it
			if (!IsConcreteExceptTemplates(return_type)) {
				throw InvalidInputException("Return type must be a fully defined concrete type");
			}
		}

		signature.Verify();
		ValidateLambda();
		CheckTemplateSignature(signature);
		if (!signature.IsVariadic() && arg_properties.size() > signature.GetParameterCount()) {
			throw InvalidInputException(
			    "Argument monotonicity or integer rounding was set for argument %llu, but the function has %llu "
			    "parameters",
			    arg_properties.size() - 1, signature.GetParameterCount());
		}
		for (idx_t i = 0; i < arg_properties.size(); i++) {
			if (arg_properties[i].integer_rounding != IntegerRounding::UNKNOWN &&
			    arg_properties[i].monotonicity != Monotonicity::NON_DECREASING) {
				throw InvalidInputException("An integer rounding was declared for argument %llu, which is not declared "
				                            "non-decreasing",
				                            i);
			}
		}
	}

	//! Throws unless the function has a lambda callback exactly when it has a LAMBDA parameter, and only one
	void ValidateLambda() const {
		optional_idx lambda_index;
		for (idx_t i = 0; i < signature.GetParameterCount(); i++) {
			auto &parameter = signature.GetParameter(i);
			if (!TypeVisitor::Contains(parameter.GetType(), LogicalTypeId::LAMBDA)) {
				continue;
			}
			if (parameter.GetType().id() != LogicalTypeId::LAMBDA || parameter.IsVariadic() ||
			    !parameter.AcceptsPosition() || parameter.HasDefaultValue()) {
				throw InvalidInputException(
				    "A LAMBDA parameter takes its argument by position, without a default value, "
				    "and is the type of the parameter itself");
			}
			if (lambda_index.IsValid()) {
				throw InvalidInputException("A scalar function takes at most one lambda");
			}
			lambda_index = i;
		}
		if (lambda_index.IsValid() && !info.lambda_cb) {
			throw InvalidInputException("A function with a LAMBDA parameter must set a lambda callback");
		}
		if (!lambda_index.IsValid() && info.lambda_cb) {
			throw InvalidInputException("A function with a lambda callback must have a LAMBDA parameter");
		}
	}

	//! The scalar function made of the validated configuration and `function_info`
	ScalarFunction Assemble(CV2ScalarFunctionInfo function_info) {
		const auto &return_type = signature.GetReturnType();
		ScalarFunction function(name, {}, return_type, CV2ScalarExec);
		function.SetProperties(properties);
		function.GetSignature() = signature;
		if (!arg_properties.empty()) {
			function.SetArgProperties(arg_properties);
		}

		if (function_info.resolve_types_cb || HasWildcardParameter(signature)) {
			function.SetResolveTypesCallback(CV2ScalarResolveTypes);
		}
		if (function_info.bind_cb || function_info.lambda_cb) {
			function.SetBindCallback(CV2ScalarBind);
		}
		if (function_info.lambda_cb) {
			function.SetBindLambdaCallback(CV2ScalarBindLambda);
		}
		if (function_info.init_cb) {
			function.SetInitStateCallback(CV2ScalarInit);
		}
		if (function_info.stats_cb) {
			function.SetStatisticsCallback(CV2ScalarStats);
			if (return_type.id() == LogicalTypeId::BOOLEAN) {
				function.SetFilterPruneCallback(CV2ScalarFilterPrune);
			}
		}
		function_info.schema = schema;
		function.SetExtraFunctionInfo<CV2ScalarFunctionInfo>(std::move(function_info));

		return function;
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	FunctionSignature signature;
	CV2FunctionDocs docs;
	CV2ScalarFunctionInfo info;
	Identifier name;
	//! The function this one is an alias of, empty if none
	Identifier alias_of;
	//! The schema of the system catalog the function is registered in
	Identifier schema = Identifier::DefaultSchema();
	FunctionProperties properties;
	vector<ArgProperties> arg_properties;
};

static auto ConvertMonotonicity(DUCKDB_V2_FUNCTION_MONOTONICITY monotonicity) -> Monotonicity {
	switch (monotonicity) {
	case DUCKDB_V2_FUNCTION_MONOTONICITY_UNKNOWN:
		return Monotonicity::UNKNOWN;
	case DUCKDB_V2_FUNCTION_MONOTONICITY_CONSTANT:
		return Monotonicity::CONSTANT;
	case DUCKDB_V2_FUNCTION_MONOTONICITY_NON_DECREASING:
		return Monotonicity::NON_DECREASING;
	case DUCKDB_V2_FUNCTION_MONOTONICITY_STRICTLY_INCREASING:
		return Monotonicity::STRICTLY_INCREASING;
	case DUCKDB_V2_FUNCTION_MONOTONICITY_NON_INCREASING:
		return Monotonicity::NON_INCREASING;
	case DUCKDB_V2_FUNCTION_MONOTONICITY_STRICTLY_DECREASING:
		return Monotonicity::STRICTLY_DECREASING;
	default:
		throw InvalidInputException("Unknown function monotonicity %d", static_cast<int>(monotonicity));
	}
}

static auto ConvertIntegerRounding(DUCKDB_V2_FUNCTION_INTEGER_ROUNDING rounding) -> IntegerRounding {
	switch (rounding) {
	case DUCKDB_V2_FUNCTION_INTEGER_ROUNDING_UNKNOWN:
		return IntegerRounding::UNKNOWN;
	case DUCKDB_V2_FUNCTION_INTEGER_ROUNDING_FLOOR:
		return IntegerRounding::FLOOR;
	case DUCKDB_V2_FUNCTION_INTEGER_ROUNDING_CEIL:
		return IntegerRounding::CEIL;
	case DUCKDB_V2_FUNCTION_INTEGER_ROUNDING_TRUNCATE:
		return IntegerRounding::TRUNCATE;
	default:
		throw InvalidInputException("Unknown function integer rounding %d", static_cast<int>(rounding));
	}
}

static auto Convert(duckdb_v2_scalar_function_handle func) -> CV2ScalarFunction * {
	return reinterpret_cast<CV2ScalarFunction *>(func);
}
static auto Convert(CV2ScalarFunction *func) -> duckdb_v2_scalar_function_handle {
	return reinterpret_cast<duckdb_v2_scalar_function_handle>(func);
}

ScalarFunction BuildScalarFunctionForCast(duckdb_v2_scalar_function_handle function, DatabaseInstance &target) {
	return Convert(function)->BuildForCast(target);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_scalar_function_create(duckdb_v2_factory_handle factory,
                                                 duckdb_v2_scalar_function_handle *function,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(function);
	*function = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2ScalarFunction>(Convert(factory)->GetDatabase());
		*function = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_schema(duckdb_v2_scalar_function_handle function, const char *schema,
                                                     idx_t schema_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(schema, schema_length);
	return WithErrorHandler(err, [&]() {
		auto name = ConvertIdentifierName(schema, schema_length);
		if (name.empty()) {
			throw duckdb::InvalidInputException("Schema name cannot be empty.");
		}
		Convert(function)->schema = duckdb::Identifier(name);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_name(duckdb_v2_scalar_function_handle function, const char *name,
                                                   idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(function)->name = duckdb::Identifier(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_alias_of(duckdb_v2_scalar_function_handle function, const char *name,
                                                       idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() {
		auto alias_of = ConvertIdentifierName(name, name_length);
		Convert(function)->alias_of = alias_of.empty() ? duckdb::Identifier() : duckdb::Identifier(alias_of);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_get_docs(duckdb_v2_scalar_function_handle function,
                                                   duckdb_v2_function_docs_handle *docs,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(docs);
	return WithErrorHandler(err, [&]() { *docs = Convert(&Convert(function)->docs); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_get_signature(duckdb_v2_scalar_function_handle function,
                                                        duckdb_v2_function_signature_handle *sig,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(sig);
	return WithErrorHandler(err, [&]() { *sig = Convert(&Convert(function)->signature); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_user_data(duckdb_v2_scalar_function_handle function,
                                                        duckdb_v2_opaque *user_data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(user_data);
	return WithErrorHandler(err, [&]() {
		Convert(function)->info.user_data =
		    duckdb::make_shared_ptr<CV2UserData>(user_data->ptr, user_data->destroy, user_data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_property(duckdb_v2_scalar_function_handle function,
                                                       DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                                       DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { SetScalarFunctionProperty(Convert(function)->properties, key, value); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_generic_property(duckdb_v2_scalar_function_handle function,
                                                               const char *name, idx_t name_length,
                                                               duckdb_v2_value_handle value,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(
	    err, [&]() { SetGenericFunctionProperty(Convert(function)->properties, name, name_length, *Convert(value)); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_get_generic_property(duckdb_v2_scalar_function_handle function,
                                                               const char *name, idx_t name_length,
                                                               duckdb_v2_value_handle *out_value,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(out_value);
	*out_value = nullptr;
	return WithErrorHandler(
	    err, [&]() { *out_value = GetGenericFunctionProperty(Convert(function)->properties, name, name_length); });
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_set_resolve_types_callback(duckdb_v2_scalar_function_handle function,
                                                     duckdb_v2_scalar_function_resolve_types_callback_fn callback,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.resolve_types_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_bind_callback(duckdb_v2_scalar_function_handle function,
                                                            duckdb_v2_scalar_function_bind_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.bind_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_init_callback(duckdb_v2_scalar_function_handle function,
                                                            duckdb_v2_scalar_function_init_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.init_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_exec_callback(duckdb_v2_scalar_function_handle function,
                                                            duckdb_v2_scalar_function_exec_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.exec_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_stats_callback(duckdb_v2_scalar_function_handle function,
                                                             duckdb_v2_scalar_function_stats_callback_fn callback,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.stats_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_lambda_callback(duckdb_v2_scalar_function_handle function,
                                                              duckdb_v2_scalar_function_lambda_callback_fn callback,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.lambda_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_lambda_get_user_data(duckdb_v2_scalar_function_lambda_info_handle info,
                                                               void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_lambda_get_arg_count(duckdb_v2_scalar_function_lambda_info_handle info,
                                                               idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->arg_types.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_lambda_get_arg_type(duckdb_v2_scalar_function_lambda_info_handle info,
                                                              idx_t index, duckdb_v2_logical_type_handle *type,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &arg_types = Convert(info)->arg_types;
		if (index >= arg_types.size()) {
			throw duckdb::InvalidInputException("Argument index %llu is out of range: the call has %llu arguments",
			                                    index, arg_types.size());
		}
		*type = Convert(arg_types[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_lambda_get_parameter_count(duckdb_v2_scalar_function_lambda_info_handle info, idx_t *count,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->parameter_count; });
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_lambda_get_body_return_type(duckdb_v2_scalar_function_lambda_info_handle info,
                                                      duckdb_v2_logical_type_handle *type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &lambda_info = *Convert(info);
		if (lambda_info.body_return_type.id() == duckdb::LogicalTypeId::INVALID) {
			lambda_info.read_unknown_body_return_type = true;
			return;
		}
		*type = Convert(lambda_info.body_return_type);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_lambda_set_parameter_type(duckdb_v2_scalar_function_lambda_info_handle info, idx_t index,
                                                    duckdb_v2_logical_type_handle type,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &lambda_info = *Convert(info);
		if (index >= lambda_info.parameter_count) {
			throw duckdb::InvalidInputException("Parameter index %llu is out of range: the lambda has %llu parameters",
			                                    index, lambda_info.parameter_count);
		}
		auto type_ref = Convert(type);
		if (!IsDataType(*type_ref)) {
			throw duckdb::InvalidInputException("The type of a lambda parameter must hold data, not %s",
			                                    type_ref->ToString());
		}
		lambda_info.out_parameter_types[index] = *type_ref;
	});
}

DUCKDB_V2_ERROR duckdb_v2_function_bind_get_lambda(duckdb_v2_function_bind_info_handle info, idx_t index,
                                                   duckdb_v2_bound_expression_handle *out_expression,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() { *out_expression = Convert(Convert(info)->GetLambda(index).release()); });
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_resolve_types_set_return_type(duckdb_v2_scalar_function_resolve_types_info_handle info,
                                                        duckdb_v2_logical_type_handle return_type,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(return_type);
	return WithErrorHandler(err, [&]() {
		auto type = Convert(return_type);
		CheckNoWildcardType(*type, "the return type of a call");
		Convert(info)->bound_function.SetReturnType(*type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_bind_set_bind_data(duckdb_v2_scalar_function_bind_info_handle info,
                                                             duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(info)->out_bind_data =
		    data->ptr ? duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals) : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_argument_monotonicity(duckdb_v2_scalar_function_handle function,
                                                                    idx_t index,
                                                                    DUCKDB_V2_FUNCTION_MONOTONICITY monotonicity,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		if (index == duckdb::NumericLimits<idx_t>::Maximum()) {
			throw duckdb::InvalidInputException("Argument index %llu of the monotonicity is out of range", index);
		}
		auto value = ConvertMonotonicity(monotonicity);
		auto &props = Convert(function)->arg_properties;
		if (props.size() <= index) {
			props.resize(index + 1);
		}
		props[index].monotonicity = value;
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_set_argument_integer_rounding(duckdb_v2_scalar_function_handle function,
                                                                        idx_t index,
                                                                        DUCKDB_V2_FUNCTION_INTEGER_ROUNDING rounding,
                                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		if (index == duckdb::NumericLimits<idx_t>::Maximum()) {
			throw duckdb::InvalidInputException("Argument index %llu of the integer rounding is out of range", index);
		}
		auto value = ConvertIntegerRounding(rounding);
		auto &props = Convert(function)->arg_properties;
		if (props.size() <= index) {
			props.resize(index + 1);
		}
		props[index].integer_rounding = value;
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_bind_set_property(duckdb_v2_scalar_function_bind_info_handle info,
                                                            DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                                            DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		if (key != DUCKDB_V2_FUNCTION_PROPERTY_STABILITY && key != DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY) {
			throw duckdb::InvalidInputException(
			    "Only the stability and the fallibility of a scalar function call can be set at bind time");
		}
		duckdb::FunctionProperties props;
		SetScalarFunctionProperty(props, key, value);
		if (key == DUCKDB_V2_FUNCTION_PROPERTY_STABILITY) {
			Convert(info)->stability = props.GetStability();
		} else {
			Convert(info)->error_mode = props.GetErrorMode();
		}
	});
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_bind_set_argument_monotonicity(duckdb_v2_scalar_function_bind_info_handle info, idx_t index,
                                                         DUCKDB_V2_FUNCTION_MONOTONICITY monotonicity,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		if (index >= bind_info.arg_count) {
			throw duckdb::InvalidInputException("Argument index %llu of the monotonicity is out of range for a call "
			                                    "with %llu arguments",
			                                    index, bind_info.arg_count);
		}
		bind_info.monotonicity.emplace_back(index, ConvertMonotonicity(monotonicity));
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_bind_replace_call(duckdb_v2_scalar_function_bind_info_handle info,
                                                            const char *name, idx_t name_length,
                                                            const idx_t *arg_indices, idx_t arg_count,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	if (arg_count > 0) {
		DUCKDB_CHECK_ARG(arg_indices);
	}
	return WithErrorHandler(err, [&]() {
		auto function_name = ConvertIdentifierName(name, name_length);
		if (function_name.empty()) {
			throw duckdb::InvalidInputException("The name of the replacement function cannot be empty");
		}
		auto &bind_info = *Convert(info);
		bind_info.CheckNotReplaced();
		bind_info.replacement_name = duckdb::string(function_name);
		bind_info.replacement_args.assign(arg_indices, arg_indices + arg_count);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_bind_replace_with_constant(duckdb_v2_scalar_function_bind_info_handle info,
                                                                     duckdb_v2_value_handle value,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		bind_info.CheckNotReplaced();
		bind_info.replacement_constant = *Convert(value);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_bind_replace_with_cast(duckdb_v2_scalar_function_bind_info_handle info,
                                                                 idx_t index, duckdb_v2_logical_type_handle type,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		if (index >= bind_info.arg_count) {
			throw duckdb::InvalidInputException("Argument index %llu of the replacement cast is out of range for a "
			                                    "call with %llu arguments",
			                                    index, bind_info.arg_count);
		}
		auto type_ref = Convert(type);
		auto &target = *type_ref;
		if (target.id() == duckdb::LogicalTypeId::ANY || target.id() == duckdb::LogicalTypeId::INVALID) {
			throw duckdb::InvalidInputException("A call cannot be replaced with a cast to %s", target.ToString());
		}
		duckdb::capiv2::CheckNoWildcardType(target, "the target of a replacement cast");
		bind_info.CheckNotReplaced();
		bind_info.replacement_cast = duckdb::make_pair(index, target);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_bind_set_lambda_return_type(duckdb_v2_scalar_function_bind_info_handle info, idx_t index,
                                                      duckdb_v2_logical_type_handle type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		auto type_ref = Convert(type);
		if (!IsDataType(*type_ref)) {
			throw duckdb::InvalidInputException("The return type of a lambda must hold data, not %s",
			                                    type_ref->ToString());
		}
		if (!bind_info.lambda_index.IsValid() || bind_info.lambda_index.GetIndex() != index) {
			throw duckdb::InvalidInputException("Argument %llu is not the lambda of the call", index);
		}
		bind_info.lambda_return_type = *type_ref;
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_init_get_user_data(duckdb_v2_scalar_function_init_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_init_get_bind_data(duckdb_v2_scalar_function_init_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_init_get_lambda(duckdb_v2_scalar_function_init_info_handle info, idx_t index,
                                                          duckdb_v2_bound_expression_handle *out_expression,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &lambda_data = Convert(info)->lambda_data;
		if (!lambda_data || lambda_data->lambda_index != index) {
			throw duckdb::InvalidInputException("Argument %llu is not the lambda of the call", index);
		}
		*out_expression = Convert(lambda_data->lambda->Copy().release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_init_set_init_data(duckdb_v2_scalar_function_init_info_handle info,
                                                             duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);

	return WithErrorHandler(err, [&]() { Convert(info)->out_init_data = *data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_user_data(duckdb_v2_scalar_function_exec_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);

	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_bind_data(duckdb_v2_scalar_function_exec_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);

	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_init_data(duckdb_v2_scalar_function_exec_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);

	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_init_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_row_count(duckdb_v2_scalar_function_exec_info_handle info,
                                                             idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);

	return WithErrorHandler(err, [&]() { *count = Convert(info)->input->size(); });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_arg_count(duckdb_v2_scalar_function_exec_info_handle info,
                                                             idx_t *positional_fixed, idx_t *positional_variadic,
                                                             idx_t *named_fixed, idx_t *named_variadic,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &function = *Convert(info)->function;
		if (positional_fixed) {
			*positional_fixed = function.GetStandardArgumentCount();
		}
		if (positional_variadic) {
			*positional_variadic = function.GetVarArgsCount();
		}
		if (named_fixed) {
			*named_fixed = function.GetKeywordOnlyArgumentCount();
		}
		if (named_variadic) {
			*named_variadic = function.GetKwargsCount();
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_arg(duckdb_v2_scalar_function_exec_info_handle info, idx_t index,
                                                       duckdb_v2_vector_handle *vector,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);
	return WithErrorHandler(err, [&]() {
		auto &exec_info = *Convert(info);
		if (index >= exec_info.input->ColumnCount()) {
			throw duckdb::InvalidInputException("Index out of bounds in duckdb_v2_scalar_function_exec_get_arg");
		}
		*vector = Convert(&exec_info.input->data[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_exec_get_result(duckdb_v2_scalar_function_exec_info_handle info,
                                                          duckdb_v2_vector_handle *vector,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);

	return WithErrorHandler(err, [&]() {
		auto &exec_info = *Convert(info);
		*vector = Convert(exec_info.result);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_get_user_data(duckdb_v2_scalar_function_stats_info_handle info,
                                                              void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_get_bind_data(duckdb_v2_scalar_function_stats_info_handle info,
                                                              void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_get_arg_count(duckdb_v2_scalar_function_stats_info_handle info,
                                                              idx_t *positional_fixed, idx_t *positional_variadic,
                                                              idx_t *named_fixed, idx_t *named_variadic,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &function = Convert(info)->function;
		if (positional_fixed) {
			*positional_fixed = function.GetStandardArgumentCount();
		}
		if (positional_variadic) {
			*positional_variadic = function.GetVarArgsCount();
		}
		if (named_fixed) {
			*named_fixed = function.GetKeywordOnlyArgumentCount();
		}
		if (named_variadic) {
			*named_variadic = function.GetKwargsCount();
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_get_arg_stats(duckdb_v2_scalar_function_stats_info_handle info,
                                                              idx_t index, duckdb_v2_stats_handle *stats,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stats);
	return WithErrorHandler(err, [&]() {
		auto &stats_info = *Convert(info);
		if (index >= stats_info.arg_stats.size()) {
			throw duckdb::InvalidInputException("Index out of bounds in duckdb_v2_scalar_function_stats_get_arg_stats");
		}
		*stats = Convert(&stats_info.arg_stats[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_set_bind_data(duckdb_v2_scalar_function_stats_info_handle info,
                                                              duckdb_v2_opaque *data,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		auto &stats_info = *Convert(info);
		auto handle =
		    data->ptr ? duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals) : nullptr;
		auto &bind_data = stats_info.input->bind_data;
		if (bind_data) {
			bind_data.write().Cast<CV2FunctionData>().handle = std::move(handle);
		} else {
			// A function without a bind callback has no bind data yet
			auto fresh = duckdb::make_uniq<CV2FunctionData>();
			fresh->handle = std::move(handle);
			bind_data = duckdb::unique_ptr<duckdb::FunctionData>(std::move(fresh));
		}
		stats_info.in_bind_data = data->ptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_get_result_stats(duckdb_v2_scalar_function_stats_info_handle info,
                                                                 duckdb_v2_stats_handle *stats,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stats);
	return WithErrorHandler(err, [&]() { *stats = Convert(&Convert(info)->result_stats); });
}

DUCKDB_V2_ERROR
duckdb_v2_scalar_function_stats_propagate_monotone_bounds(duckdb_v2_scalar_function_stats_info_handle info,
                                                          bool *propagated, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(propagated);
	return WithErrorHandler(err, [&]() {
		auto &stats_info = *Convert(info);
		auto bounds = duckdb::StatisticsPropagator::PropagateMonotoneBounds(*stats_info.context, stats_info.input->expr,
		                                                                    stats_info.input->child_stats);
		*propagated = bounds != nullptr;
		if (bounds) {
			stats_info.result_stats.GetMutableStats("duckdb_v2_scalar_function_stats_propagate_monotone_bounds") =
			    std::move(*bounds);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_replace_with_argument(duckdb_v2_scalar_function_stats_info_handle info,
                                                                      idx_t index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &stats_info = *Convert(info);
		const auto &call = stats_info.input->expr;
		if (index >= call.GetChildren().size()) {
			throw duckdb::InvalidInputException("Argument index %llu is out of range for a call with %llu arguments",
			                                    index, call.GetChildren().size());
		}
		const auto &argument_type = call.GetChildren()[index]->GetReturnType();
		if (argument_type != call.GetReturnType()) {
			throw duckdb::InvalidInputException("Argument %llu has type %s, but the call returns %s: it cannot replace "
			                                    "the call",
			                                    index, argument_type.ToString(), call.GetReturnType().ToString());
		}
		stats_info.replacement_argument = index;
	});
}

namespace duckdb::capiv2 {

//! Whether the expression is a parameter, or a chain of monotone single-argument functions of one: then its bounds
//! follow from those of the parameter alone
static bool IsMonotoneInParameter(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		return true;
	}
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &func = expr.Cast<BoundFunctionExpression>();
	auto &children = func.GetChildren();
	if (children.size() != 1 || func.Function().HasStatisticsCallback()) {
		return false;
	}
	auto monotonicity = func.Function().GetArgProperties(0).monotonicity;
	if (!IsMonotonicIncreasing(monotonicity) && !IsMonotonicDecreasing(monotonicity)) {
		return false;
	}
	return IsMonotoneInParameter(*children[0]);
}

//! The statistics of the body of the lambda for the statistics of its parameters, or none when they do not follow
//! from the parameters alone or the call could then be folded away despite side effects
static unique_ptr<BaseStatistics> GetLambdaStats(CV2ScalarStatsInfo &stats_info, idx_t lambda_index,
                                                 const vector<Value> &parameter_stats) {
	auto &expr = stats_info.input->expr;
	auto &children = expr.GetChildren();
	auto bind_data = stats_info.input->bind_data;
	if (lambda_index >= children.size() || !bind_data ||
	    !dynamic_cast<const CV2LambdaFunctionData *>(bind_data.get()) ||
	    bind_data->Cast<CV2LambdaFunctionData>().lambda_index != lambda_index) {
		throw InvalidInputException("Argument %llu is not the lambda argument of the call", lambda_index);
	}
	auto &lambda = *bind_data->Cast<CV2LambdaFunctionData>().lambda;
	auto &lambda_child = *children[lambda_index];
	if (lambda_child.GetExpressionClass() != ExpressionClass::BOUND_LAMBDA ||
	    !lambda_child.Cast<BoundLambdaExpression>().Captures().empty() || !lambda.capture_types.empty()) {
		return nullptr;
	}
	if (parameter_stats.size() != lambda.parameter_types.size()) {
		return nullptr;
	}
	auto &body = *lambda.expression;
	if (body.IsVolatile() || body.CanThrow() || !IsMonotoneInParameter(body)) {
		return nullptr;
	}
	// only plain column references of a table filter: other arguments can stem from side effects folded away
	for (idx_t i = 0; i < children.size(); i++) {
		if (i == lambda_index) {
			continue;
		}
		auto &child = *children[i];
		if (child.GetExpressionClass() != ExpressionClass::BOUND_REF || child.IsVolatile() || child.CanThrow()) {
			return nullptr;
		}
	}
	// the body reads the parameters in reverse order
	vector<BaseStatistics> input_stats;
	input_stats.reserve(parameter_stats.size());
	for (idx_t i = parameter_stats.size(); i > 0; i--) {
		auto &type = lambda.parameter_types[i - 1];
		auto stats = BaseStatistics::CreateUnknown(type);
		auto &value = parameter_stats[i - 1];
		if (!value.IsNull()) {
			stats.SetFromStruct(value);
		}
		input_stats.push_back(std::move(stats));
	}
	return ExpressionFilter::TryGetExpressionStatistics(
	    *stats_info.context, body, array_ptr<const BaseStatistics>(input_stats.data(), input_stats.size()));
}

} // namespace duckdb::capiv2

DUCKDB_V2_ERROR duckdb_v2_scalar_function_stats_get_lambda_stats(duckdb_v2_scalar_function_stats_info_handle info,
                                                                 idx_t lambda_index,
                                                                 const duckdb_v2_value_handle *parameter_stats,
                                                                 idx_t parameter_count, duckdb_v2_value_handle *stats,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stats);
	*stats = nullptr;
	if (parameter_count > 0) {
		DUCKDB_CHECK_ARG(parameter_stats);
	}
	return WithErrorHandler(err, [&]() {
		duckdb::vector<duckdb::Value> values;
		values.reserve(parameter_count);
		for (idx_t i = 0; i < parameter_count; i++) {
			if (!parameter_stats[i]) {
				throw duckdb::InvalidInputException("The statistics of parameter %llu are null", i);
			}
			auto &value = *Convert(parameter_stats[i]);
			if (!value.IsNull() && value.type().id() != duckdb::LogicalTypeId::STRUCT) {
				throw duckdb::InvalidInputException("The statistics of parameter %llu are not a STRUCT value", i);
			}
			values.push_back(value);
		}
		auto result = GetLambdaStats(*Convert(info), lambda_index, values);
		if (result) {
			*stats = Convert(new duckdb::Value(result->ToStruct(true)));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_register_scalar_function(duckdb_v2_connection_handle conn,
                                                              duckdb_v2_scalar_function_handle function,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &context = *Convert(conn)->context;
		context.RunFunctionInTransaction([&]() {
			auto &self = *Convert(function);
			auto info = duckdb::CreateScalarFunctionInfo(self.Build(*context.db));
			info.SetQualifiedName(
			    duckdb::QualifiedName(info.GetQualifiedName().Catalog(), self.schema, info.GetFunctionName()));
			self.docs.AddTo(self.signature, info);
			info.alias_of = self.alias_of;
			info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
			auto &catalog = duckdb::Catalog::GetSystemCatalog(context);
			catalog.CreateFunction(context, info);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_scalar_function(duckdb_v2_extension_handle extension,
                                                             duckdb_v2_scalar_function_handle function,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &loader = GetExtensionLoader(extension);
		duckdb::CreateScalarFunctionInfo info(self.Build(loader.GetDatabaseInstance()));
		info.SetQualifiedName(
		    duckdb::QualifiedName(info.GetQualifiedName().Catalog(), self.schema, info.GetFunctionName()));
		self.docs.AddTo(self.signature, info);
		info.alias_of = self.alias_of;
		info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
		loader.RegisterFunction(std::move(info));
	});
}

DUCKDB_V2_ERROR duckdb_v2_scalar_function_destroy(duckdb_v2_scalar_function_handle *function) {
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
