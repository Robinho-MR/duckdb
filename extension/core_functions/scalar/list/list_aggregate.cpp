#include "core_functions_v2.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <optional>
#include <string>
#include <vector>

// list_aggregate, written against the stable C++ API. The engine binds the catalog aggregate the call names over the
// elements of the list, and runs it over the lists of each chunk: one state per list, updated in vectorized batches.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::BoundExpression;
using cxx::BoundExpressionExecutor;
using cxx::Factory;
using cxx::FunctionBindInput;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::ScalarFunction;
using cxx::Value;
using cxx::Vector;

constexpr idx_t LIST_ARGUMENT = 0;
constexpr idx_t NAME_ARGUMENT = 1;
//! The arguments after the name are passed to the aggregate after the elements
constexpr idx_t FIRST_EXTRA_ARGUMENT = 2;

bool IsNullList(const LogicalType &type) {
	return type.GetTypeId() == LogicalTypeId::SQLNULL;
}

//! The type of the elements of a list or array argument; any other type, e.g. that of an unresolved parameter, stands
//! for its elements
LogicalType ElementType(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		return type.GetListChildType();
	case LogicalTypeId::ARRAY:
		return type.GetArrayChildType();
	default:
		return type.Copy();
	}
}

//! Binds the aggregate the call names over the elements of its list, with the arguments after the name
BoundExpression CreateListAggregate(const FunctionBindInput &input) {
	auto name_value = input.GetConstantArgument(NAME_ARGUMENT);
	const auto name = name_value.IsNull() ? std::string("NULL") : std::string(name_value.Get<cxx::varchar_t>().view());
	std::vector<idx_t> extra_arguments;
	for (idx_t i = FIRST_EXTRA_ARGUMENT; i < input.GetArgCount(); i++) {
		extra_arguments.push_back(i);
	}
	std::vector<LogicalType> input_types;
	input_types.push_back(ElementType(input.GetArgType(LIST_ARGUMENT)));
	return input.CreateAggregate(name, input_types, extra_arguments);
}

struct ListAggregateData {
	//! The aggregate, unless the list is an untyped NULL
	std::optional<BoundExpression> aggregate;

	bool operator==(const ListAggregateData &other) const {
		if (!aggregate || !other.aggregate) {
			return !aggregate && !other.aggregate;
		}
		return *aggregate == *other.aggregate;
	}
};

void ListAggregateResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	auto list_type = input.GetArgType(LIST_ARGUMENT);
	if (IsNullList(list_type)) {
		input.SetReturnType(list_type);
		return;
	}
	input.SetReturnType(CreateListAggregate(input).GetReturnType());
}

void ListAggregateBind(ScalarFunction::BindInput &input) {
	ListAggregateData data;
	if (!IsNullList(input.GetArgType(LIST_ARGUMENT))) {
		data.aggregate.emplace(CreateListAggregate(input));
	}
	input.SetBindData<ListAggregateData>(std::move(data));
}

void ListAggregateInit(ScalarFunction::InitInput &input) {
	auto &data = input.GetBindData<ListAggregateData>();
	if (!data.aggregate) {
		return;
	}
	// an index maintains its keys without a client context
	if (input.HasContext()) {
		input.SetInitData<BoundExpressionExecutor>(*data.aggregate, input.GetContext());
	} else {
		input.SetInitData<BoundExpressionExecutor>(*data.aggregate);
	}
}

void ListAggregateExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto result = input.GetResult();
	auto lists = input.GetArg(LIST_ARGUMENT);
	if (IsNullList(lists.GetLogicalType())) {
		result.SetSize(row_count);
		for (idx_t row = 0; row < row_count; row++) {
			result.SetNull(row);
		}
		return;
	}
	input.GetInitData<BoundExpressionExecutor>().ExecuteAggregateOverLists(lists, row_count, result);
}

LogicalType ListOfAny(Factory &factory) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, factory.CreateType(LogicalTypeId::ANY)));
	return factory.CreateType(LogicalTypeId::LIST, params);
}

} // namespace

void RegisterListAggregateFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	const char *name = "list_aggregate";
	std::vector<const char *> names {name, "array_aggregate", "list_aggr", "array_aggr", "aggregate"};
	for (auto function_name : names) {
		auto function = ScalarFunction::Create(factory);
		function.SetName(function_name);
		if (std::string(function_name) != name) {
			function.SetAliasOf(name);
		}
		function.SetNullHandling(cxx::FunctionNullHandling::SPECIAL);
		function.GetSignature()
		    .AddParameter("list", ListOfAny(factory))
		    .AddParameter("function_name", factory.CreateType(LogicalTypeId::VARCHAR))
		    .AddParameter("args", factory.CreateType(LogicalTypeId::ANY),
		                  cxx::FunctionParameterKind::POSITIONAL_VARIADIC)
		    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
		function.GetDocs()
		    .SetDescription("Executes the aggregate function `function_name` on the elements of `list`.")
		    .AddExample("", "list_aggregate([1, 2, NULL], 'min')")
		    .AddCategory("list");
		function.SetResolveTypesCallback(ListAggregateResolveTypes)
		    .SetBindCallback(ListAggregateBind)
		    .SetInitCallback(ListAggregateInit)
		    .SetExecCallback(ListAggregateExec);
		extension.Register(function);
	}
}

} // namespace core_functions_v2
} // namespace duckdb
