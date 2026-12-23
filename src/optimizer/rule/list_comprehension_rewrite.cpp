#include "duckdb/optimizer/rule/list_comprehension_rewrite.hpp"

#include "duckdb/planner/expression/bound_lambda_expression.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/assert.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

namespace {

bool IsTargetListFunction(ClientContext &context, const BoundFunctionExpression &expr, const string &target_name) {
	if (expr.Function().GetName() == target_name) {
		// a function that takes ANY instead of LIST(ANY) receives an array as it is
		D_ASSERT(!expr.GetChildren().empty() && (expr.GetChildren()[0]->GetReturnType().id() == LogicalTypeId::LIST ||
		                                         expr.GetChildren()[0]->GetReturnType().id() == LogicalTypeId::ARRAY));
		return true;
	}

	// Compare function name with catalog to recognize aliases
	auto &catalog = Catalog::GetSystemCatalog(context);
	auto entry = catalog.GetEntry<ScalarFunctionCatalogEntry>(
	    context, QualifiedName(catalog.GetName(), Identifier::DefaultSchema(), expr.Function().GetName()),
	    OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return false;
	}
	if (!entry->alias_of.empty()) {
		return entry->alias_of == target_name;
	}
	return entry->name == target_name;
}

bool IsStructPack(const BoundFunctionExpression &expr) {
	return expr.Function().GetName() == "struct_pack";
}

optional_ptr<const Expression> FindStructPackChildByName(const BoundFunctionExpression &struct_pack,
                                                         const string &name) {
	D_ASSERT(struct_pack.GetReturnType().id() == LogicalTypeId::STRUCT);
	for (auto &child : struct_pack.GetChildren()) {
		if (child->GetAlias() == name) {
			return child.get();
		}
	}
	return nullptr;
}

bool UsesIndexParameter(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		auto &ref = expr.Cast<BoundReferenceExpression>();
		if (ref.Index() == 0) {
			return true;
		}
	}
	bool uses_index = false;
	ExpressionIterator::EnumerateChildren(
	    expr, [&uses_index](const Expression &child) { uses_index = uses_index || UsesIndexParameter(child); });
	return uses_index;
}

void RemoveIndexInputSlot(unique_ptr<Expression> &expr) {
	expr = ExpressionIterator::PreorderReplace<BoundReferenceExpression>(std::move(expr),
	                                                                     [&](const BoundReferenceExpression &ref) {
		                                                                     D_ASSERT(ref.Index() > 0);
		                                                                     return ref.WithIndex(ref.Index() - 1);
	                                                                     });
}

bool MatchesStructFieldProjection(const Expression &expr, const string &field_name, bool allow_boolean_cast = false) {
	optional_ptr<const Expression> base = expr;
	if (allow_boolean_cast && BoundCastExpression::IsCast(*base) && base->GetReturnType() == LogicalType::BOOLEAN) {
		auto &cast_expr = base->Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsTryCast(cast_expr)) {
			return false;
		}
		// The rewritten filter recreates this single BOOLEAN cast.
		base = BoundCastExpression::Child(cast_expr);
	}
	if (base->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &extract_expr = base->Cast<BoundFunctionExpression>();
	if (extract_expr.Function().GetName() != "struct_extract" || extract_expr.GetChildren().size() != 2) {
		return false;
	}

	auto &struct_arg = extract_expr.GetChildren()[0];
	if (struct_arg->GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return false;
	}
	auto &struct_ref = struct_arg->Cast<BoundReferenceExpression>();
	if (struct_ref.Index() != 0) {
		return false;
	}

	auto &field_arg = extract_expr.GetChildren()[1];
	if (field_arg->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &field_constant = field_arg->Cast<BoundConstantExpression>();
	if (field_constant.GetValue().IsNull() || field_constant.GetValue().type() != LogicalTypeId::VARCHAR) {
		return false;
	}

	return StringValue::Get(field_constant.GetValue()) == field_name;
}

struct ListComprehensionMatch {
	optional_ptr<BoundFunctionExpression> root;
	optional_ptr<BoundFunctionExpression> list_filter_expr;
	optional_ptr<BoundFunctionExpression> inner_apply;
	bool inner_has_index = false;
	optional_ptr<const Expression> filter_expr;
	optional_ptr<const Expression> result_expr;
};

//! Returns the lambda of a bound list function, if it has one
optional_ptr<const BoundLambdaExpression> GetLambdaChild(const BoundFunctionExpression &expr) {
	auto &children = expr.GetChildren();
	if (children.size() <= LambdaFunctions::LIST_LAMBDA_INDEX) {
		return nullptr;
	}
	auto &lambda_child = *children[LambdaFunctions::LIST_LAMBDA_INDEX];
	if (lambda_child.GetExpressionClass() != ExpressionClass::BOUND_LAMBDA) {
		return nullptr;
	}
	return lambda_child.Cast<BoundLambdaExpression>();
}

//! Returns the body a bound list function executes, if it has one
optional_ptr<const Expression> GetLambdaBody(const BoundFunctionExpression &expr) {
	if (!expr.Function().HasBindLambdaCallback() || !expr.BindInfo()) {
		return nullptr;
	}
	return expr.BindInfo()->Cast<LambdaFunctionData>().GetLambdaExpression();
}

//! Builds the lambda child that accompanies a rewritten list function. The bind data keeps its own copy
//! of the body, this is the copy that stays in the expression tree
unique_ptr<Expression> MakeLambdaChild(const Expression &lambda_body, const bool has_index,
                                       const BoundLambdaExpression &source) {
	const idx_t parameter_count = has_index ? 2 : 1;
	auto lambda = make_uniq<BoundLambdaExpression>(ExpressionType::LAMBDA, LogicalType::LAMBDA, lambda_body.Copy(),
	                                               parameter_count);
	// carry the original names over, so that the rewritten lambda still prints like the one the user wrote
	auto parameter_names = source.ParameterNames();
	if (parameter_names.size() > parameter_count) {
		parameter_names.resize(parameter_count);
	}
	lambda->SetParameterNames(std::move(parameter_names));
	// the body is a part of the source lambda's body, so it refers to the same captures
	for (auto &capture : source.Captures()) {
		lambda->CapturesMutable().push_back(capture->Copy());
	}
	return std::move(lambda);
}

unique_ptr<ListComprehensionMatch> MatchListComprehensionRewrite(ClientContext &context,
                                                                 BoundFunctionExpression &root) {
	// Check if expression has a list_transform -> list_filter -> list_transform pattern from list comprehension
	if (!IsTargetListFunction(context, root, "list_transform")) {
		return nullptr;
	}
	if (root.GetChildren().empty()) {
		return nullptr;
	}
	if (root.GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &list_filter_expr = root.GetChildren()[0]->Cast<BoundFunctionExpression>();
	if (!IsTargetListFunction(context, list_filter_expr, "list_filter")) {
		return nullptr;
	}
	auto list_filter_body = GetLambdaBody(list_filter_expr);
	auto root_body = GetLambdaBody(root);
	if (!list_filter_body || !root_body) {
		return nullptr;
	}
	if (!MatchesStructFieldProjection(*list_filter_body, "filter", true) ||
	    !MatchesStructFieldProjection(*root_body, "result")) {
		return nullptr;
	}
	if (list_filter_expr.GetChildren().empty()) {
		return nullptr;
	}
	if (list_filter_expr.GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &inner_apply = list_filter_expr.GetChildren()[0]->Cast<BoundFunctionExpression>();
	if (!IsTargetListFunction(context, inner_apply, "list_transform")) {
		return nullptr;
	}
	auto inner_lambda = GetLambdaChild(inner_apply);
	if (inner_apply.GetChildren().size() != 2 || !inner_lambda) {
		return nullptr;
	}
	auto inner_base = GetLambdaBody(inner_apply);
	if (!inner_base) {
		return nullptr;
	}
	const bool inner_has_index = inner_lambda->ParameterCount() == 2;
	if (inner_base->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &struct_pack = inner_base->Cast<BoundFunctionExpression>();
	if (!IsStructPack(struct_pack)) {
		return nullptr;
	}
	auto filter_expr = FindStructPackChildByName(struct_pack, "filter");
	auto result_expr = FindStructPackChildByName(struct_pack, "result");
	if (!filter_expr || !result_expr) {
		return nullptr;
	}
	if (inner_has_index && UsesIndexParameter(*result_expr)) {
		return nullptr;
	}
	if (result_expr->IsVolatile()) {
		return nullptr;
	}

	auto match = make_uniq<ListComprehensionMatch>();
	match->root = root;
	match->list_filter_expr = list_filter_expr;
	match->inner_apply = inner_apply;
	match->inner_has_index = inner_has_index;
	match->filter_expr = filter_expr;
	match->result_expr = result_expr;
	return match;
}

unique_ptr<Expression> BuildListComprehensionRewrite(ClientContext &context, ListComprehensionMatch &match) {
	auto &inner_apply = *match.inner_apply;
	auto &list_filter_expr = *match.list_filter_expr;
	auto &root = *match.root;
	const auto inner_has_index = match.inner_has_index;
	auto &filter_expr = *match.filter_expr;
	auto &result_expr = *match.result_expr;

	auto &inner_lambda = *GetLambdaChild(inner_apply);

	// the rewritten calls are bound like the calls they replace, so that each function builds its own bind data
	FunctionBinder function_binder(context);

	// Build list_filter(list, lambda filter_expr)
	auto filter_lambda = filter_expr.Copy();
	if (filter_lambda->GetReturnType() != LogicalType::BOOLEAN) {
		filter_lambda = BoundCastExpression::AddCastToType(context, std::move(filter_lambda), LogicalType::BOOLEAN);
	}
	vector<unique_ptr<Expression>> filter_children;
	filter_children.push_back(std::move(inner_apply.GetChildrenMutable()[0]));
	filter_children.push_back(MakeLambdaChild(*filter_lambda, inner_has_index, inner_lambda));
	auto new_filter = function_binder.BindScalarFunction(list_filter_expr.Function().GetDefinition(),
	                                                     std::move(filter_children), list_filter_expr.IsOperator());

	// Build list_apply(list_filter(...), lambda result_expr)
	auto apply_lambda = result_expr.Copy();
	if (inner_has_index) {
		// The apply function included an index but it was not used. Adapt references to exclude index
		RemoveIndexInputSlot(apply_lambda);
	}

	vector<unique_ptr<Expression>> apply_children;
	apply_children.push_back(std::move(new_filter));
	apply_children.push_back(MakeLambdaChild(*apply_lambda, false, inner_lambda));

	return function_binder.BindScalarFunction(root.Function().GetDefinition(), std::move(apply_children),
	                                          root.IsOperator());
}

} // namespace

ListComprehensionRewriteRule::ListComprehensionRewriteRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	root = make_uniq<ExpressionMatcher>(ExpressionClass::BOUND_FUNCTION);
}

unique_ptr<Expression> ListComprehensionRewriteRule::Apply(LogicalOperator &, vector<reference<Expression>> &bindings,
                                                           bool &, bool) {
	auto &root = bindings[0].get().Cast<BoundFunctionExpression>();
	auto match = MatchListComprehensionRewrite(GetContext(), root);
	if (!match) {
		return nullptr;
	}
	return BuildListComprehensionRewrite(GetContext(), *match);
}

} // namespace duckdb
