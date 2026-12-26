#include "duckdb/catalog/catalog.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/window_function_catalog_entry.hpp"
#include "duckdb/common/assert.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/main/settings.hpp"

#include <functional>

namespace duckdb {

BindResult ExpressionBinder::TryBindLambdaOrJson(const FunctionExpression &function, idx_t depth, CatalogEntry &func,
                                                 const LambdaSyntaxType syntax_type) {
	if (syntax_type == LambdaSyntaxType::LAMBDA_KEYWORD) {
		// lambda x: x + 1 syntax.
		return BindLambdaFunction(function, func.Cast<ScalarFunctionCatalogEntry>(), depth);
	}

	auto setting = Settings::Get<LambdaSyntaxSetting>(context);
	bool invalid_syntax = setting != LambdaSyntax::ENABLE_SINGLE_ARROW && syntax_type == LambdaSyntaxType::SINGLE_ARROW;
	// only arrow lambdas reach this point
	bool warn_deprecated_syntax = setting == LambdaSyntax::DEFAULT;
	const string msg = "Deprecated lambda arrow (->) detected. Please transition to the new lambda syntax, "
	                   "i.e.., lambda x, i: x + i, before DuckDB's next release.\n"
	                   "Use SET lambda_syntax='ENABLE_SINGLE_ARROW' to revert to the deprecated behavior.\n"
	                   "For more information, see https://duckdb.org/docs/current/sql/functions/lambda.html.";

	BindResult lambda_bind_result;
	ErrorData error;
	try {
		lambda_bind_result = BindLambdaFunction(function, func.Cast<ScalarFunctionCatalogEntry>(), depth);
	} catch (const std::exception &ex) {
		error = ErrorData(ex);
	}

	if (error.HasError() && error.Type() == ExceptionType::PARAMETER_NOT_RESOLVED && invalid_syntax) {
		ErrorData deprecation_error(ExceptionType::BINDER, msg);
		deprecation_error.Throw();
	} else if (error.HasError()) {
		error.Throw();
	}

	if (!lambda_bind_result.HasError()) {
		if (!invalid_syntax) {
			if (warn_deprecated_syntax) {
				DUCKDB_LOG_WARNING(context, msg);
			}
			return lambda_bind_result;
		}
		throw BinderException(msg);
	}

	// The lambda reading failed - the JSON reading binds the same nodes from scratch. Any child the
	// lambda attempt already bound is therefore bound twice, which repeats that bind's side effects
	// (correlated-column registration, subquery planning). Only the deprecated arrow syntax is
	// ambiguous enough to reach here, so this goes away with it rather than being worked around.
	auto json_bind_result = BindFunction(function, func.Cast<ScalarFunctionCatalogEntry>(), depth);
	if (!json_bind_result.HasError()) {
		return json_bind_result;
	}

	return BindResult("failed to bind function, either: " + lambda_bind_result.error.RawMessage() +
	                  "\n"
	                  " or: " +
	                  json_bind_result.error.RawMessage());
}

CatalogEntry &ExpressionBinder::BindFunction(const FunctionExpression &function_p,
                                             unique_ptr<FunctionExpression> &qualified) {
	QueryErrorContext error_context(function_p.GetQueryLocation());

	ColumnQualifier qualifier(binder, lambda_bindings);
	auto func = qualifier.QualifyFunction(function_p, qualified);
	auto &function = qualified ? *qualified : function_p;
	if (!func) {
		auto bound_name = Binder::BindTableName(binder.EntryRetriever(), function.GetQualifiedName());
		// function was not found - check if we this is a table function (to throw a more helpful error message)
		EntryLookupInfo table_function_lookup(CatalogType::TABLE_FUNCTION_ENTRY, bound_name, error_context);
		auto table_func = GetCatalogEntry(table_function_lookup, OnEntryNotFound::RETURN_NULL);
		if (table_func) {
			throw BinderException(function,
			                      "Function %s is a table function but it was used as a scalar function. This "
			                      "function has to be called in a FROM clause (similar to a table).",
			                      function.FunctionName());
		}
		// not a table function - rebind to throw an error
		EntryLookupInfo function_lookup(CatalogType::SCALAR_FUNCTION_ENTRY, bound_name, error_context);
		func = GetCatalogEntry(function_lookup, OnEntryNotFound::THROW_EXCEPTION);
	}
	return *func;
}

//! Bind a call that resolved to the built-in has_error as the HAS_ERROR operator over its argument.
//! The operator binds its argument itself (per-row error capture, TRY transport for nested subqueries),
//! so this must happen before the children are bound.
BindResult ExpressionBinder::BindHasErrorFunction(const FunctionExpression &function, idx_t depth) {
	if (function.GetArguments().size() != 1) {
		throw BinderException(function, "Wrong number of arguments provided to HAS_ERROR expression");
	}
	auto &argument = function.GetArguments()[0];
	if (argument.HasName()) {
		throw BinderException(function, "Named arguments are not supported in HAS_ERROR expression");
	}
	vector<const_reference<ParsedExpression>> children {argument.GetExpression()};
	return BindOperator(function, ExpressionType::OPERATOR_HAS_ERROR, children, depth);
}

namespace {

//! Hides the WITH clause macros from a binder while it binds a call that is owned by the catalog
struct CatalogOwnedBindingGuard {
	explicit CatalogOwnedBindingGuard(Binder &binder_p, bool active_p) : binder(binder_p), active(active_p) {
		if (active) {
			binder.BeginCatalogOwnedBinding();
		}
	}
	~CatalogOwnedBindingGuard() {
		if (active) {
			binder.EndCatalogOwnedBinding();
		}
	}
	CatalogOwnedBindingGuard(const CatalogOwnedBindingGuard &) = delete;
	CatalogOwnedBindingGuard &operator=(const CatalogOwnedBindingGuard &) = delete;

	Binder &binder;
	bool active;
};

} // namespace

BindResult ExpressionBinder::BindExpression(const FunctionExpression &function_p, idx_t depth) {
	// the call, its arguments and the macro it may expand to are bound without the WITH clause macros
	CatalogOwnedBindingGuard catalog_owned_guard(binder, function_p.IsCatalogOwned());
	// the call is bound in the form it resolves to, e.g. the dot-call "x.lower()" as "lower(x)"
	unique_ptr<FunctionExpression> qualified;
	auto &func = BindFunction(function_p, qualified);
	auto &function = qualified ? *qualified : function_p;

	switch (func.type) {
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
	case CatalogType::WINDOW_FUNCTION_ENTRY:
		break;
	default:
		if (function.Distinct() || function.Filter() || !function.OrderBy()->orders.empty()) {
			throw InvalidInputException("Function %s is a %s. \"DISTINCT\", \"FILTER\", and \"ORDER BY\" are only "
			                            "applicable to window and aggregate functions.",
			                            function.FunctionName(), CatalogTypeToString(func.type));
		}
		break;
	}

	switch (func.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY: {
		if (func.internal && func.name == "has_error" && func.ParentCatalog().IsSystemCatalog()) {
			// the built-in has_error binds as the HAS_ERROR operator, whose executor captures errors
			// raised while evaluating the argument; a user function of the same name resolves normally
			return BindHasErrorFunction(function, depth);
		}
		auto child = function.IsLambdaFunction();
		if (child) {
			auto syntax_type = child->Cast<LambdaExpression>().GetLambdaSyntaxType();
			return TryBindLambdaOrJson(function, depth, func, syntax_type);
		}
		return BindFunction(function, func.Cast<ScalarFunctionCatalogEntry>(), depth);
	}
	case CatalogType::MACRO_ENTRY:
		// macro function - a prepared statement must be re-bound when the macro changes
		if (!func.ParentCatalog().IsSystemCatalog()) {
			binder.GetStatementProperties().RegisterDBRead(func.ParentCatalog(), context);
		}
		return BindMacro(function, func.Cast<ScalarMacroCatalogEntry>(), depth);
	case CatalogType::AGGREGATE_FUNCTION_ENTRY: {
		// an aggregate belongs to the innermost query level in which one of its arguments resolves a
		// column of that level, so that the level collecting it is the one the arguments refer to
		if (!binder.GetEnclosingScopes().empty()) {
			auto owner = ResolveAggregateOwner(function, 0);
			if (owner.IsValid() && owner.GetIndex() != 0) {
				return BindAggregateInEnclosingScope(function, owner.GetIndex(), depth);
			}
		}
		return BindAggregate(function, func.Cast<AggregateFunctionCatalogEntry>(), depth);
	}
	case CatalogType::WINDOW_FUNCTION_ENTRY:
		// window function
		return BindWindow(function, func.Cast<WindowFunctionCatalogEntry>(), depth);
	default:
		throw InvalidInputException("Unsupported catalog type when binding function");
	}
}

BindResult ExpressionBinder::BindAggregateInEnclosingScope(const FunctionExpression &aggregate, idx_t owner,
                                                           idx_t depth) {
	// a scope that owns the aggregate but fails to bind it is passed over, and the next owner out is tried
	ErrorData bind_error;
	for (optional_idx scope = owner; scope.IsValid(); scope = ResolveAggregateOwner(aggregate, scope.GetIndex() + 1)) {
		auto result = DispatchToScope(scope.GetIndex(), aggregate, depth);
		if (!result.HasError()) {
			return result;
		}
		if (!bind_error.HasError()) {
			// report the innermost owner's error: that is the level the arguments actually name
			bind_error = std::move(result.error);
		}
	}
	return BindResult(std::move(bind_error));
}

BindResult ExpressionBinder::BindFunction(const FunctionExpression &function, ScalarFunctionCatalogEntry &func,
                                          idx_t depth) {
	// a legacy call that does not bind positionally is bound again with its names
	bool named_fallback = false;
	if (function.IsLegacyFunctionCall()) {
		for (auto &arg : function.GetArguments()) {
			if (arg.HasName()) {
				named_fallback = true;
				break;
			}
		}
	}
	// bind the children of the function expression
	ErrorData error;

	// bind each child
	auto bound_children = vector<unique_ptr<Expression>>::WithCapacity(function.GetArguments().size());
	for (idx_t i = 0; i < function.GetArguments().size(); i++) {
		// legacy function calls cannot have named arguments, so we ignore the names of the arguments during binding
		// and pass them all positionally. We do alias them by their name though, so that alias-capturing functions
		// (e.g. struct_pack) still work and so that re-serializing to the old format can match arguments by name.
		auto &arg = function.GetArguments()[i];
		bound_children.push_back(BindChild(arg.GetExpression(), depth, error, arg.GetName()));
	}

	if (error.HasError()) {
		return BindResult(std::move(error));
	}
	if (binder.GetBindingMode() == BindingMode::EXTRACT_NAMES ||
	    binder.GetBindingMode() == BindingMode::EXTRACT_QUALIFIED_NAMES) {
		return BindResult(make_uniq<BoundConstantExpression>(Value(LogicalType::SQLNULL)));
	}

	// all children bound successfully - collect them (with their explicit names, if any) into the full argument list.
	// The positional/named split (and, for capturing functions, the alias capture) is resolved later per candidate
	// overload.
	vector<pair<Identifier, unique_ptr<Expression>>> arguments;
	arguments.reserve(function.GetArguments().size());
	for (idx_t i = 0; i < function.GetArguments().size(); i++) {
		auto &arg = function.GetArguments()[i];
		auto bound_arg = std::move(bound_children[i]);
		if (function.IsLegacyFunctionCall()) {
			arguments.emplace_back(Identifier(), std::move(bound_arg));
		} else {
			arguments.emplace_back(arg.GetName(), std::move(bound_arg));
		}
	}

	FunctionBinder function_binder(binder);
	auto result = function_binder.BindScalarFunction(func, std::move(arguments), error, function.IsOperator(), &binder);
	if (!result && named_fallback) {
		// a legacy call that does not bind positionally may use names the function declares (e.g. **kwargs)
		ErrorData named_error;
		auto named_arguments =
		    vector<pair<Identifier, unique_ptr<Expression>>>::WithCapacity(function.GetArguments().size());
		for (auto &arg : function.GetArguments()) {
			auto bound_arg = BindChild(arg.GetExpression(), depth, named_error, arg.GetName());
			if (named_error.HasError()) {
				break;
			}
			named_arguments.emplace_back(arg.GetName(), std::move(bound_arg));
		}
		if (!named_error.HasError()) {
			result = function_binder.BindScalarFunction(func, std::move(named_arguments), named_error,
			                                            function.IsOperator(), &binder);
		}
	}
	if (!result) {
		error.AddQueryLocation(function);
		error.Throw();
	}
	if (result->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &bound_function = result->Cast<BoundFunctionExpression>();
		if (bound_function.Function().GetStability() == FunctionStability::CONSISTENT_WITHIN_QUERY) {
			binder.SetAlwaysRequireRebind();
		}
	}
	return BindResult(std::move(result));
}

BindResult ExpressionBinder::BindLambdaFunction(const FunctionExpression &function, ScalarFunctionCatalogEntry &func,
                                                idx_t depth) {
	// get the callback function for the lambda parameter types
	auto &scalar_function = *func.functions.functions.front();
	auto bind_lambda_function = scalar_function.GetBindLambdaCallback();
	if (!bind_lambda_function) {
		return BindResult("This scalar function does not support lambdas!");
	}

	auto &args = function.GetArguments();

	// the lambda is passed at the position of the function's LAMBDA parameter
	auto &signature = scalar_function.GetSignature();
	optional_idx lambda_param_idx;
	for (idx_t i = 0; i < signature.GetParameterCount(); i++) {
		if (signature.GetParameter(i).GetType().id() == LogicalTypeId::LAMBDA) {
			lambda_param_idx = i;
			break;
		}
	}
	if (!lambda_param_idx.IsValid()) {
		return BindResult("This scalar function does not support lambdas!");
	}
	const idx_t lambda_expr_idx = lambda_param_idx.GetIndex();
	if (args.size() <= lambda_expr_idx ||
	    args[lambda_expr_idx].GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
		return BindResult("This scalar function requires a lambda expression!");
	}

	auto function_child_types = vector<LogicalType>::WithCapacity(function.GetArguments().size());
	vector<unique_ptr<Expression>> bound_children(function.GetArguments().size());
	ErrorData error;

	for (idx_t i = 0; i < function.GetArguments().size(); i++) {
		if (i == lambda_expr_idx) {
			function_child_types.push_back(LogicalType::LAMBDA);
			continue;
		}

		if (args[i].GetExpression().GetExpressionClass() == ExpressionClass::LAMBDA) {
			return BindResult("No function matches the given name and argument types: '" + function.ToString() +
			                  "'. You might need to add explicit type casts.");
		}

		bound_children[i] = BindChild(function.GetArguments()[i].GetExpression(), depth, error);
		if (error.HasError()) {
			return BindResult(std::move(error));
		}

		function_child_types.push_back(bound_children[i]->GetReturnType());
	}

	if (lambda_expr_idx == 1 && signature.GetParameter(0).GetType().id() == LogicalTypeId::LIST) {
		// get the logical type of the children of the list
		auto &list_child = *bound_children[0];
		if (list_child.GetReturnType().id() != LogicalTypeId::LIST &&
		    list_child.GetReturnType().id() != LogicalTypeId::ARRAY &&
		    list_child.GetReturnType().id() != LogicalTypeId::SQLNULL &&
		    list_child.GetReturnType().id() != LogicalTypeId::UNKNOWN) {
			return BindResult("Invalid LIST argument during lambda function binding!");
		}
	}

	// bind the lambda parameter
	auto &lambda_expr = args[lambda_expr_idx].GetExpression().Cast<LambdaExpression>();

	FunctionBindLambdaContext lambda_context(scalar_function);
	BindResult bind_lambda_result =
	    BindExpression(lambda_expr, depth, function_child_types, &bind_lambda_function, &lambda_context);
	if (bind_lambda_result.HasError()) {
		return BindResult(bind_lambda_result.error);
	}
	if (lambda_context.reads_body_return_type) {
		// the parameter types depend on the return type of the body: ask again now that it is known, and bind the
		// body once more if they changed
		vector<LogicalType> parameter_types;
		for (idx_t i = 0; i < lambda_context.parameter_count; i++) {
			parameter_types.push_back(bind_lambda_function(context, function_child_types, i, &lambda_context));
		}
		auto &bound_lambda = bind_lambda_result.expression->Cast<BoundLambdaExpression>();
		lambda_context.body_return_type = bound_lambda.LambdaExpr()->GetReturnType();
		bool changed = false;
		for (idx_t i = 0; i < parameter_types.size(); i++) {
			changed = changed ||
			          bind_lambda_function(context, function_child_types, i, &lambda_context) != parameter_types[i];
		}
		if (changed) {
			bind_lambda_result =
			    BindExpression(lambda_expr, depth, function_child_types, &bind_lambda_function, &lambda_context);
			if (bind_lambda_result.HasError()) {
				return BindResult(bind_lambda_result.error);
			}
		}
	}

	// successfully bound: keep the bound lambda alongside the other bound children
	auto alias = args[lambda_expr_idx].GetExpression().GetAlias();
	bind_lambda_result.expression->SetAlias(std::move(alias));

	bound_children[lambda_expr_idx] = std::move(bind_lambda_result.expression);

	if (binder.GetBindingMode() == BindingMode::EXTRACT_NAMES) {
		return BindResult(make_uniq<BoundConstantExpression>(Value(LogicalType::SQLNULL)));
	}

	// all children bound successfully
	// extract the children and types
	auto children = std::move(bound_children);

	// capture the (lambda) columns: they stay on the lambda expression, so that the children of the function
	// are the arguments that it was called with
	auto &bound_lambda_expr = children[lambda_expr_idx]->Cast<BoundLambdaExpression>();
	CaptureLambdaColumns(bound_lambda_expr, bound_lambda_expr.LambdaExprMutable(), &bind_lambda_function,
	                     &lambda_context, function_child_types);

	FunctionBinder function_binder(binder);
	unique_ptr<Expression> result =
	    function_binder.BindScalarFunction(func, std::move(children), error, function.IsOperator(), &binder);
	if (!result) {
		error.AddQueryLocation(function);
		error.Throw();
	}

	return BindResult(std::move(result));
}

BindResult ExpressionBinder::BindAggregate(const FunctionExpression &expr, AggregateFunctionCatalogEntry &function,
                                           idx_t depth) {
	return BindUnsupportedExpression(expr, depth, UnsupportedAggregateMessage());
}

BindResult ExpressionBinder::BindWindow(const FunctionExpression &expr, WindowFunctionCatalogEntry &function,
                                        idx_t depth) {
	return BindUnsupportedExpression(expr, depth, UnsupportedWindowMessage());
}

BindResult ExpressionBinder::BindUnnest(const FunctionExpression &expr, idx_t depth, bool root_expression) {
	return BindUnsupportedExpression(expr, depth, UnsupportedUnnestMessage());
}

void ExpressionBinder::ThrowIfUnnestInLambda(const ColumnBinding &column_binding) {
}

string ExpressionBinder::UnsupportedAggregateMessage() {
	return "Aggregate functions are not supported here";
}

string ExpressionBinder::UnsupportedWindowMessage() {
	return "Window functions are not supported here";
}

string ExpressionBinder::UnsupportedUnnestMessage() {
	return "UNNEST not supported here";
}

optional_ptr<CatalogEntry> ExpressionBinder::GetCatalogEntry(const Identifier &catalog, const Identifier &schema,
                                                             const EntryLookupInfo &lookup_info,
                                                             OnEntryNotFound on_entry_not_found) {
	return binder.GetCatalogEntry(catalog, schema, lookup_info, on_entry_not_found);
}

optional_ptr<CatalogEntry> ExpressionBinder::GetCatalogEntry(const EntryLookupInfo &lookup_info,
                                                             OnEntryNotFound on_entry_not_found) {
	return binder.GetCatalogEntry(lookup_info, on_entry_not_found);
}

} // namespace duckdb
