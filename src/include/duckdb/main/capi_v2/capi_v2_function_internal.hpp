//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/capi_v2/capi_v2_function_internal.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/common/enums/operator_result_type.hpp"
#include "duckdb/common/named_parameter_map.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/parsed_data/create_function_info.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb::capiv2 {

//! An example of calling a function, with an optional title.
struct CV2FunctionExample {
	string title;
	string example;
};

//! The documentation of one overload, as `duckdb_functions()` reports it.
class CV2FunctionDocs {
public:
	//! Adds this overload's description to `info`, matched to the overload by its parameter types; the parameter names
	//! come from the signature itself. Adds nothing when no documentation was set.
	void AddTo(const FunctionSignature &signature, CreateFunctionInfo &info) const {
		vector<LogicalType> parameter_types;
		for (idx_t i = 0; i < signature.GetParameterCount(); i++) {
			auto &parameter = signature.GetParameter(i);
			if (parameter.IsVariadic()) {
				continue;
			}
			parameter_types.push_back(parameter.GetType());
		}
		AddTo(std::move(parameter_types), info);
	}
	//! As above, matched to the overload by the given parameter types
	void AddTo(vector<LogicalType> parameter_types, CreateFunctionInfo &info) const {
		if (description.empty() && examples.empty() && categories.empty()) {
			return;
		}
		FunctionDescription result;
		result.parameter_types = std::move(parameter_types);
		result.description = description;
		for (auto &entry : examples) {
			result.examples.push_back(entry.example);
		}
		result.categories = categories;
		info.descriptions.push_back(std::move(result));
	}

public:
	string description;
	vector<CV2FunctionExample> examples;
	vector<string> categories;
};

//! An immutable expression the engine bound for a function. Its input chunk holds the parameters in reverse order,
//! as the engine binds a lambda's parameters, and then the captures: the columns of the query a lambda body reads.
//! An aggregate is a BoundAggregateExpression whose children read its inputs, the parameters, in order
class CV2BoundExpression {
public:
	CV2BoundExpression(vector<LogicalType> parameter_types_p, vector<LogicalType> capture_types_p,
	                   unique_ptr<Expression> expression_p)
	    : parameter_types(std::move(parameter_types_p)), capture_types(std::move(capture_types_p)),
	      expression(std::move(expression_p)) {
	}

	//! The types of the input chunk of the expression
	vector<LogicalType> GetInputTypes() const {
		vector<LogicalType> result(parameter_types.rbegin(), parameter_types.rend());
		result.insert(result.end(), capture_types.begin(), capture_types.end());
		return result;
	}
	unique_ptr<CV2BoundExpression> Copy() const {
		auto result = make_uniq<CV2BoundExpression>(parameter_types, capture_types, expression->Copy());
		result->db = db;
		return result;
	}
	bool Equals(const CV2BoundExpression &other) const {
		return parameter_types == other.parameter_types && capture_types == other.capture_types &&
		       expression->Equals(*other.expression);
	}
	bool IsAggregate() const {
		return expression->GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE;
	}

	//! The parameter types, in the order a lambda declares them
	vector<LogicalType> parameter_types;
	vector<LogicalType> capture_types;
	unique_ptr<Expression> expression;
	//! The database an aggregate was bound in, which runs it when no client context is at hand
	weak_ptr<DatabaseInstance> db;
};

inline auto Convert(duckdb_v2_bound_expression_handle expression) -> CV2BoundExpression * {
	return reinterpret_cast<CV2BoundExpression *>(expression);
}
inline auto Convert(CV2BoundExpression *expression) -> duckdb_v2_bound_expression_handle {
	return reinterpret_cast<duckdb_v2_bound_expression_handle>(expression);
}

//! Throws when a signature has a LAMBDA parameter, which only a scalar function with a lambda callback takes
inline void RejectLambdaParameters(const FunctionSignature &signature, const char *function_kind) {
	for (idx_t i = 0; i < signature.GetParameterCount(); i++) {
		if (TypeVisitor::Contains(signature.GetParameter(i).GetType(), LogicalTypeId::LAMBDA)) {
			throw InvalidInputException("A %s cannot take a lambda: only a scalar function with a lambda callback can",
			                            function_kind);
		}
	}
}

//! Runs the init callback of a stable API scalar function, if it has one
unique_ptr<FunctionLocalState> CV2ScalarInitState(const BoundScalarFunction &function,
                                                  optional_ptr<const FunctionData> bind_data,
                                                  optional_ptr<ClientContext> context);
//! Runs the exec callback of a stable API scalar function, reporting its error through `err` instead of throwing
void CV2ScalarInvoke(const BoundScalarFunction &function, optional_ptr<const FunctionData> bind_data,
                     optional_ptr<FunctionLocalState> local_state, optional_ptr<ClientContext> context,
                     DataChunk &input, Vector &result, CV2ErrorInfo &err);

//! Builds the scalar function a cast is registered from, validating that it can convert between two types.
ScalarFunction BuildScalarFunctionForCast(duckdb_v2_scalar_function_handle function, DatabaseInstance &target);

inline auto Convert(duckdb_v2_function_docs_handle docs) -> CV2FunctionDocs * {
	return reinterpret_cast<CV2FunctionDocs *>(docs);
}

inline auto Convert(CV2FunctionDocs *docs) -> duckdb_v2_function_docs_handle {
	return reinterpret_cast<duckdb_v2_function_docs_handle>(docs);
}

//! The part of a bind callback every function family shares: the arguments of the call site, the user data and the
//! bind data. The arguments are one list: the positional arguments, then the named arguments
class CV2FunctionBindInfo {
public:
	template <class FUNC>
	CV2FunctionBindInfo(const FUNC &function, void *user_data)
	    : CV2FunctionBindInfo(function, function.GetDefinition()->GetSignature(), user_data) {
	}
	CV2FunctionBindInfo(const BoundSimpleFunction &function, const FunctionSignature &signature, void *user_data)
	    : in_user_data(user_data), function(function), signature(signature) {
	}
	virtual ~CV2FunctionBindInfo() = default;

	virtual LogicalType GetArgType(idx_t index) const = 0;
	virtual Value GetArgValue(idx_t index) const = 0;
	//! A copy of the argument as an expression: a constant for the arguments of a table or pragma function
	virtual unique_ptr<Expression> GetArgExpression(idx_t index) const = 0;
	//! The client binding the call
	virtual ClientContext &GetClientContext() const = 0;
	//! The widest DECIMAL the call may construct: the setting, unless the engine binds the call within a fixed limit
	virtual DecimalWidthLimit GetDecimalWidthLimit() const {
		return DecimalWidthLimit::FromSetting(&GetClientContext());
	}
	//! The lambda of the call at the given argument, for a scalar function with a lambda callback
	unique_ptr<CV2BoundExpression> GetLambda(idx_t index) const {
		if (!get_lambda) {
			throw InvalidInputException("The function takes no lambda");
		}
		return get_lambda(index);
	}

	idx_t GetArgCount() const {
		return function.GetPositionalArgumentCount() + function.GetNamedArguments().size();
	}
	//! The parameter name for a declared parameter, the name the caller passed for "**kwargs", empty for "*args"
	const Identifier &GetArgName(idx_t index) const;
	//! Looks up an argument by a name a caller can pass it by, so positional-only parameters are skipped
	optional_idx FindArg(const Identifier &name) const;

public:
	void *in_user_data;
	//! Why the bind data cannot be set through this handle, empty when it can
	string bind_data_error;
	//! The bind data the callback set, or nullptr
	shared_ptr<CV2UserData> out_bind_data;
	//! Creates the lambda of the call, set for a scalar function with a lambda callback
	std::function<unique_ptr<CV2BoundExpression>(idx_t)> get_lambda;
	//! The schema of the system catalog the function is registered in, where functions it binds by name are looked up
	Identifier schema = Identifier::DefaultSchema();

	const BoundSimpleFunction &function;
	const FunctionSignature &signature;
};

//! The arguments of a scalar or aggregate call: the bound expressions
class CV2ExpressionBindInfo final : public CV2FunctionBindInfo {
public:
	template <class FUNC>
	CV2ExpressionBindInfo(const FUNC &function, void *user_data, const BindFunctionInput &input)
	    : CV2FunctionBindInfo(function, user_data), input(input) {
		D_ASSERT(GetArgCount() == input.GetArguments().size());
	}

	LogicalType GetArgType(idx_t index) const override;
	Value GetArgValue(idx_t index) const override;
	unique_ptr<Expression> GetArgExpression(idx_t index) const override;
	ClientContext &GetClientContext() const override {
		return input.GetClientContext();
	}
	DecimalWidthLimit GetDecimalWidthLimit() const override {
		return input.GetDecimalWidthLimit();
	}

private:
	const BindFunctionInput &input;
};

//! The arguments of a table or pragma function call: constants, the positional arguments and the named ones held apart
class CV2ConstantBindInfo final : public CV2FunctionBindInfo {
public:
	CV2ConstantBindInfo(ClientContext &context, const BoundSimpleFunction &function, const FunctionSignature &signature,
	                    void *user_data, const vector<Value> &positional, const named_argument_map_t &named);

	LogicalType GetArgType(idx_t index) const override;
	Value GetArgValue(idx_t index) const override;
	unique_ptr<Expression> GetArgExpression(idx_t index) const override;
	ClientContext &GetClientContext() const override {
		return context;
	}

private:
	const Value &GetArg(idx_t index) const;

	ClientContext &context;
	const vector<Value> &positional;
	const named_argument_map_t &named;
};

//! The statistics a stats callback reads or narrows, or statistics a function builds itself with
//! duckdb_v2_stats_create. Argument statistics are read-only: they have no mutable view. Created statistics own their
//! BaseStatistics.
class CV2Stats {
public:
	explicit CV2Stats(const BaseStatistics &stats) : stats(stats) {
	}
	static CV2Stats Writable(BaseStatistics &stats) {
		CV2Stats result(stats);
		result.mutable_stats = &stats;
		return result;
	}
	//! Heap-allocated owning statistics, freed by duckdb_v2_stats_destroy
	static unique_ptr<CV2Stats> Owned(BaseStatistics &&stats) {
		auto owned = make_uniq<BaseStatistics>(std::move(stats));
		auto result = make_uniq<CV2Stats>(Writable(*owned));
		result->owned = std::move(owned);
		return result;
	}

	const BaseStatistics &GetStats() const {
		return stats;
	}
	//! Throws when the statistics are read-only
	BaseStatistics &GetMutableStats(const char *function_name);
	bool IsOwned() const {
		return owned != nullptr;
	}

private:
	const BaseStatistics &stats;
	optional_ptr<BaseStatistics> mutable_stats;
	unique_ptr<BaseStatistics> owned;
};

inline auto Convert(duckdb_v2_stats_handle stats) -> CV2Stats * {
	return reinterpret_cast<CV2Stats *>(stats);
}
inline auto Convert(CV2Stats *stats) -> duckdb_v2_stats_handle {
	return reinterpret_cast<duckdb_v2_stats_handle>(stats);
}

inline auto Convert(duckdb_v2_function_bind_info_handle info) -> CV2FunctionBindInfo * {
	return reinterpret_cast<CV2FunctionBindInfo *>(info);
}
inline auto Convert(CV2FunctionBindInfo *info) -> duckdb_v2_function_bind_info_handle {
	return reinterpret_cast<duckdb_v2_function_bind_info_handle>(info);
}

auto CV2ConvertOrderPreservation(DUCKDB_V2_ORDER_PRESERVATION value) -> OrderPreservationType;

//! What a scan of a catalog table is bound with, in place of what the bind callback of a table function reports
struct CV2TableScanBindResult {
	shared_ptr<CV2UserData> bind_data;
	idx_t cardinality = 0;
	bool cardinality_is_exact = false;
	bool cardinality_set = false;
	OrderPreservationType order_preservation = OrderPreservationType::INSERTION_ORDER;
};

//! Builds the function tables of `target` are scanned with: `function` without its bind callback, which the table
//! stands in for. Named `default_name` unless `function` has a name.
auto CV2BuildTableScanFunction(duckdb_v2_table_function_handle function, DatabaseInstance &target,
                               const Identifier &default_name) -> TableFunction;
//! Binds a scan of `table` with a function built by CV2BuildTableScanFunction
auto CV2BindTableScan(TableFunction &function, TableCatalogEntry &table, CV2TableScanBindResult result)
    -> unique_ptr<FunctionData>;
//----------------------------------------------------------------------------------------------------------------------
// Operators
//----------------------------------------------------------------------------------------------------------------------
//! The callbacks and user data of a custom streaming operator. Copied into what runs it, which shares the user data.
class CV2OperatorInfo {
public:
	void *GetUserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}

public:
	duckdb_v2_operator_init_global_callback_fn init_global_cb = nullptr;
	duckdb_v2_operator_init_local_callback_fn init_local_cb = nullptr;
	duckdb_v2_operator_execute_callback_fn execute_cb = nullptr;
	duckdb_v2_operator_finalize_callback_fn finalize_cb = nullptr;
	shared_ptr<CV2UserData> user_data;
};

//! An operator being built through the C API
class CV2Operator {
public:
	explicit CV2Operator(DatabaseInstance &db) : db(db) {
	}

public:
	//! The database it was created for: the only one whose objects can run it.
	DatabaseInstance &db;
	CV2OperatorInfo info;
};

inline auto Convert(duckdb_v2_operator_handle op) -> CV2Operator * {
	return reinterpret_cast<CV2Operator *>(op);
}
inline auto Convert(CV2Operator *op) -> duckdb_v2_operator_handle {
	return reinterpret_cast<duckdb_v2_operator_handle>(op);
}

class CV2OperatorInitGlobalInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	duckdb_v2_opaque out_global_state = {};
	optional_idx out_max_threads;
};

inline auto Convert(duckdb_v2_operator_init_global_info_handle info) -> CV2OperatorInitGlobalInfo * {
	return reinterpret_cast<CV2OperatorInitGlobalInfo *>(info);
}
inline auto Convert(CV2OperatorInitGlobalInfo *info) -> duckdb_v2_operator_init_global_info_handle {
	return reinterpret_cast<duckdb_v2_operator_init_global_info_handle>(info);
}

class CV2OperatorInitLocalInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	void *in_global_state = nullptr;

	duckdb_v2_opaque out_local_state = {};
};

inline auto Convert(duckdb_v2_operator_init_local_info_handle info) -> CV2OperatorInitLocalInfo * {
	return reinterpret_cast<CV2OperatorInitLocalInfo *>(info);
}
inline auto Convert(CV2OperatorInitLocalInfo *info) -> duckdb_v2_operator_init_local_info_handle {
	return reinterpret_cast<duckdb_v2_operator_init_local_info_handle>(info);
}

class CV2OperatorExecuteInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	void *in_global_state = nullptr;
	void *in_local_state = nullptr;
	optional_ptr<DataChunk> input;
	optional_ptr<DataChunk> output;

	OperatorResultType out_result = OperatorResultType::NEED_MORE_INPUT;
};

inline auto Convert(duckdb_v2_operator_execute_info_handle info) -> CV2OperatorExecuteInfo * {
	return reinterpret_cast<CV2OperatorExecuteInfo *>(info);
}
inline auto Convert(CV2OperatorExecuteInfo *info) -> duckdb_v2_operator_execute_info_handle {
	return reinterpret_cast<duckdb_v2_operator_execute_info_handle>(info);
}

class CV2OperatorFinalizeInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	void *in_global_state = nullptr;
	void *in_local_state = nullptr;
	optional_ptr<DataChunk> output;

	bool out_have_more_output = false;
};

inline auto Convert(duckdb_v2_operator_finalize_info_handle info) -> CV2OperatorFinalizeInfo * {
	return reinterpret_cast<CV2OperatorFinalizeInfo *>(info);
}
inline auto Convert(CV2OperatorFinalizeInfo *info) -> duckdb_v2_operator_finalize_info_handle {
	return reinterpret_cast<duckdb_v2_operator_finalize_info_handle>(info);
}

} // namespace duckdb::capiv2
