#include "duckdb/function/scalar/variant_functions.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/variant/parquet_variant_iterator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// variant_to_parquet_variant
//===--------------------------------------------------------------------===//
//! The types a VARIANT can be shredded on in the Parquet Variant encoding
void VerifyShreddingType(const LogicalType &type) {
	if (type.id() == LogicalTypeId::VARIANT) {
		return;
	}
	if (!type.IsNested()) {
		// these have no typed_value representation, or one that would lose their alias
		if (type.HasAlias() || type.id() == LogicalTypeId::BIT || type.id() == LogicalTypeId::BIGNUM) {
			throw BinderException("VARIANT cannot be shredded on type %s in Parquet", type.ToString());
		}
		return;
	}
	switch (type.id()) {
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::LIST:
		for (auto &entry : LogicalType::GetNamedChildTypes(type)) {
			VerifyShreddingType(entry.second);
		}
		return;
	default:
		throw BinderException("VARIANT can only be shredded on LIST/STRUCT/ANY/non-nested type, not %s",
		                      type.ToString());
	}
}

unique_ptr<FunctionData> BindToParquetVariant(BindScalarFunctionInput &input) {
	auto &context = input.GetClientContext();
	auto &bound_function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	if (arguments.size() != 2) {
		bound_function.SetReturnType(ParquetVariantConversion::GetParquetVariantType());
		return nullptr;
	}
	auto type_str = input.GetNonNullConstant(1);
	// the shredding type is bound within the decimal width limit of the bind
	const auto decimal_width_limit = input.GetDecimalWidthLimit();
	auto shredded_type = TransformStringToLogicalType(type_str.GetValue<string>(), context, &decimal_width_limit);
	VerifyShreddingType(shredded_type);
	bound_function.SetReturnType(ParquetVariantConversion::GetParquetVariantType(shredded_type));
	return nullptr;
}

void ToParquetVariantFunction(DataChunk &input, ExpressionState &state, Vector &result) {
	ParquetVariantConversion::ToParquetVariant(input.data[0], input.size(), result);
}

ScalarFunction GetToParquetVariant(bool with_shredding) {
	ScalarFunction function("variant_to_parquet_variant", {}, LogicalType::ANY, ToParquetVariantFunction,
	                        BindToParquetVariant);
	function.GetSignature().AddParameter("variant", LogicalType::VARIANT());
	if (with_shredding) {
		function.GetSignature().AddParameter("shredding", LogicalType::VARCHAR);
	}
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	// throws for values that are out of range for the parquet variant encoding
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// variant_bytes_to_variant
//===--------------------------------------------------------------------===//
void BytesToVariantFunction(DataChunk &input, ExpressionState &state, Vector &result) {
	ParquetVariantConversion::ConvertBinary(input.data[0], result, input.size());
}

//===--------------------------------------------------------------------===//
// variant_from_parquet_variant
//===--------------------------------------------------------------------===//
optional_idx FindChild(const child_list_t<LogicalType> &children, const char *name) {
	for (idx_t i = 0; i < children.size(); i++) {
		if (StringUtil::CIEquals(children[i].first.GetIdentifierName(), name)) {
			return i;
		}
	}
	return optional_idx();
}

struct FromParquetVariantData : public FunctionData {
	FromParquetVariantData(idx_t metadata_idx, idx_t value_idx, optional_idx typed_value_idx)
	    : metadata_idx(metadata_idx), value_idx(value_idx), typed_value_idx(typed_value_idx) {
	}

	idx_t metadata_idx;
	idx_t value_idx;
	optional_idx typed_value_idx;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<FromParquetVariantData>(metadata_idx, value_idx, typed_value_idx);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<FromParquetVariantData>();
		return metadata_idx == other.metadata_idx && value_idx == other.value_idx &&
		       typed_value_idx == other.typed_value_idx;
	}
};

unique_ptr<FunctionData> BindFromParquetVariant(BindScalarFunctionInput &input) {
	auto &arguments = input.GetArguments();
	auto type = ExpressionBinder::GetExpressionReturnType(*arguments[0]);
	if (type.id() == LogicalTypeId::UNKNOWN) {
		throw ParameterNotResolvedException();
	}
	const char *expected = "variant_from_parquet_variant expects a STRUCT(metadata BLOB, value BLOB[, typed_value]), "
	                       "found '%s'";
	if (type.id() != LogicalTypeId::STRUCT) {
		throw BinderException(expected, type.ToString());
	}
	auto &children = StructType::GetChildTypes(type);
	auto metadata_idx = FindChild(children, "metadata");
	auto value_idx = FindChild(children, "value");
	auto typed_value_idx = FindChild(children, "typed_value");
	if (!metadata_idx.IsValid() || !value_idx.IsValid() ||
	    children[metadata_idx.GetIndex()].second.id() != LogicalTypeId::BLOB ||
	    children[value_idx.GetIndex()].second.id() != LogicalTypeId::BLOB ||
	    children.size() != (typed_value_idx.IsValid() ? 3 : 2)) {
		throw BinderException(expected, type.ToString());
	}
	return make_uniq<FromParquetVariantData>(metadata_idx.GetIndex(), value_idx.GetIndex(), typed_value_idx);
}

struct FromParquetVariantState : public FunctionLocalState {
	explicit FromParquetVariantState(ClientContext &context) : allocator(BufferAllocator::Get(context)) {
	}

	Allocator &allocator;
	//! The converted data of the last call, which its result references
	DataChunk buffer;
};

unique_ptr<FunctionLocalState> InitFromParquetVariant(ExpressionState &state, const BoundFunctionExpression &,
                                                      optional_ptr<const FunctionData>) {
	return make_uniq<FromParquetVariantState>(state.GetClientContext());
}

//! A copy of 'source' with the rows that are NULL in 'validity' set to NULL
Vector NullCopy(const Vector &source, const ValidityMask &validity, idx_t count) {
	Vector copy(source.GetType(), count);
	VectorOperations::Copy(source, copy, count, 0, 0);
	for (idx_t i = 0; i < count; i++) {
		if (!validity.RowIsValid(i)) {
			FlatVector::SetNull(copy, i, true);
		}
	}
	return copy;
}

void FromParquetVariantFunction(DataChunk &input, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &bind_data = func_expr.BindInfo()->Cast<FromParquetVariantData>();
	auto count = input.size();

	Vector parquet_variant(input.data[0].GetType());
	parquet_variant.Reference(input.data[0]);
	parquet_variant.Flatten();
	auto &entries = StructVector::GetEntries(parquet_variant);
	auto &validity = FlatVector::Validity(parquet_variant);

	child_list_t<LogicalType> group_children;
	group_children.emplace_back("value", LogicalType::BLOB);
	if (bind_data.typed_value_idx.IsValid()) {
		group_children.emplace_back("typed_value", entries[bind_data.typed_value_idx.GetIndex()].GetType());
	}
	Vector group(LogicalType::STRUCT(std::move(group_children)), count);
	auto &group_entries = StructVector::GetEntries(group);

	//! A NULL row is a SQL NULL whatever its fields hold: the conversion reads it as a missing value
	if (validity.CannotHaveNull()) {
		group_entries[0].Reference(entries[bind_data.value_idx]);
		if (bind_data.typed_value_idx.IsValid()) {
			group_entries[1].Reference(entries[bind_data.typed_value_idx.GetIndex()]);
		}
	} else {
		group_entries[0].Reference(NullCopy(entries[bind_data.value_idx], validity, count));
		if (bind_data.typed_value_idx.IsValid()) {
			group_entries[1].Reference(NullCopy(entries[bind_data.typed_value_idx.GetIndex()], validity, count));
		}
	}
	FlatVector::SetSize(group, count_t(count));

	auto &local_state = ExecuteFunctionState::GetFunctionState(state)->Cast<FromParquetVariantState>();
	ParquetVariantConversion::FromParquetVariant(entries[bind_data.metadata_idx], group, result, count,
	                                             local_state.allocator, local_state.buffer);
}

} // namespace

ScalarFunctionSet VariantToParquetVariantFun::GetFunctions() {
	ScalarFunctionSet set("variant_to_parquet_variant");
	set.AddFunction(GetToParquetVariant(false));
	set.AddFunction(GetToParquetVariant(true));
	return set;
}

ScalarFunction VariantBytesToVariantFun::GetFunction() {
	ScalarFunction function("variant_bytes_to_variant", {}, LogicalType::VARIANT(), BytesToVariantFunction);
	function.GetSignature().AddParameter("blob", LogicalType::BLOB);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetFallible();
	return function;
}

ScalarFunction VariantFromParquetVariantFun::GetFunction() {
	ScalarFunction function("variant_from_parquet_variant", {}, LogicalType::VARIANT(), FromParquetVariantFunction,
	                        BindFromParquetVariant);
	function.GetSignature().AddParameter("parquet_variant", LogicalType::ANY);
	function.SetInitStateCallback(InitFromParquetVariant);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	// throws for values that are not valid Parquet Variant data
	function.SetFallible();
	return function;
}

} // namespace duckdb
