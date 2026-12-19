#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/decimal_helper.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"
#include "duckdb/common/likely.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/operator/abs.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/types/bignum.hpp"
#include "duckdb/common/types/bit.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar/math_functions.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <cmath>
#include <cstdint>
#include <type_traits>

namespace duckdb {

template <class ERROR_OP, class IEEE_OP>
static unique_ptr<FunctionData> BindIEEEFloatingUnary(BindScalarFunctionInput &input) {
	auto &bound_function = input.GetBoundFunction();
	if (Settings::Get<IeeeFloatingPointOpsSetting>(input.GetClientContext())) {
		bound_function.SetFunctionCallback(ScalarFunction::UnaryFunction<double, double, IEEE_OP>);
	} else {
		bound_function.SetFunctionCallback(ScalarFunction::UnaryFunction<double, double, ERROR_OP>);
	}
	return nullptr;
}

template <class ERROR_OP, class IEEE_OP>
static unique_ptr<FunctionData> BindIEEEFloatingBinary(BindScalarFunctionInput &input) {
	auto &bound_function = input.GetBoundFunction();
	if (Settings::Get<IeeeFloatingPointOpsSetting>(input.GetClientContext())) {
		bound_function.SetFunctionCallback(ScalarFunction::BinaryFunction<double, double, double, IEEE_OP>);
	} else {
		bound_function.SetFunctionCallback(ScalarFunction::BinaryFunction<double, double, double, ERROR_OP>);
	}
	return nullptr;
}

// Names the unary argument "x", shared by most math functions/operators in this file.
static ScalarFunction NameXArgument(ScalarFunction fun, const LogicalType &type) {
	fun.GetSignature().AddParameter("x", type);
	return fun;
}

// Names the "x,precision" pair shared by round/round_even/trunc's binary overloads.
static ScalarFunction NameXPrecisionArguments(ScalarFunction fun, const LogicalType &type) {
	fun.GetSignature().AddParameter("x", type).AddParameter("precision", LogicalType::INTEGER);
	return fun;
}

template <class TR, class OP>
static scalar_function_t GetScalarIntegerUnaryFunctionFixedReturn(const LogicalType &type) {
	scalar_function_t function;
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
		function = &ScalarFunction::UnaryFunction<int8_t, TR, OP>;
		break;
	case LogicalTypeId::SMALLINT:
		function = &ScalarFunction::UnaryFunction<int16_t, TR, OP>;
		break;
	case LogicalTypeId::INTEGER:
		function = &ScalarFunction::UnaryFunction<int32_t, TR, OP>;
		break;
	case LogicalTypeId::BIGINT:
		function = &ScalarFunction::UnaryFunction<int64_t, TR, OP>;
		break;
	case LogicalTypeId::HUGEINT:
		function = &ScalarFunction::UnaryFunction<hugeint_t, TR, OP>;
		break;
	default:
		throw NotImplementedException("Unimplemented type for GetScalarIntegerUnaryFunctionFixedReturn");
	}
	return function;
}

//===--------------------------------------------------------------------===//
// abs
//===--------------------------------------------------------------------===//
static unique_ptr<BaseStatistics> PropagateAbsStats(ClientContext &context, FunctionStatisticsInput &input) {
	auto &child_stats = input.child_stats;
	auto &expr = input.expr;
	D_ASSERT(child_stats.size() == 1);
	// can only propagate stats if the children have stats
	auto &lstats = child_stats[0];
	Value new_min, new_max;
	bool potential_overflow = true;
	if (NumericStats::HasMinMax(lstats)) {
		switch (expr.GetReturnType().InternalType()) {
		case PhysicalType::FLOAT:
		case PhysicalType::DOUBLE:
			potential_overflow = false;
			break;
		case PhysicalType::INT8:
			potential_overflow = NumericStats::Min(lstats).GetValue<int8_t>() == NumericLimits<int8_t>::Minimum();
			break;
		case PhysicalType::INT16:
			potential_overflow = NumericStats::Min(lstats).GetValue<int16_t>() == NumericLimits<int16_t>::Minimum();
			break;
		case PhysicalType::INT32:
			potential_overflow = NumericStats::Min(lstats).GetValue<int32_t>() == NumericLimits<int32_t>::Minimum();
			break;
		case PhysicalType::INT64:
			potential_overflow = NumericStats::Min(lstats).GetValue<int64_t>() == NumericLimits<int64_t>::Minimum();
			break;
		default:
			return nullptr;
		}
	}
	if (potential_overflow) {
		new_min = Value(expr.GetReturnType());
		new_max = Value(expr.GetReturnType());
	} else {
		// no potential overflow

		// compute stats
		switch (expr.GetReturnType().InternalType()) {
		case PhysicalType::FLOAT:
		case PhysicalType::DOUBLE: {
			auto current_min = NumericStats::Min(lstats).GetValue<double>();
			auto current_max = NumericStats::Max(lstats).GetValue<double>();
			if (Value::IsNan(current_min) || Value::IsNan(current_max)) {
				return nullptr;
			}

			double min_val, max_val;
			if (current_min == 0) {
				// Unlike integers, floating point abs cannot be removed for zero: abs(-0.0) clears the sign bit.
				min_val = AbsOperator::Operation<double, double>(current_min);
				max_val = AbsOperator::Operation<double, double>(current_max);
			} else if (current_min < 0 && current_max < 0) {
				min_val = AbsOperator::Operation<double, double>(current_max);
				max_val = AbsOperator::Operation<double, double>(current_min);
			} else if (current_min < 0) {
				D_ASSERT(current_max >= 0);
				min_val = 0;
				max_val = MaxValue(AbsOperator::Operation<double, double>(current_min), current_max);
			} else {
				*input.expr_ptr = std::move(input.expr.GetChildrenMutable()[0]);
				return child_stats[0].ToUnique();
			}
			new_min = expr.GetReturnType().InternalType() == PhysicalType::FLOAT
			              ? Value::FLOAT(static_cast<float>(min_val))
			              : Value::DOUBLE(min_val);
			new_max = expr.GetReturnType().InternalType() == PhysicalType::FLOAT
			              ? Value::FLOAT(static_cast<float>(max_val))
			              : Value::DOUBLE(max_val);
			break;
		}
		default: {
			auto current_min = NumericStats::Min(lstats).GetValue<int64_t>();
			auto current_max = NumericStats::Max(lstats).GetValue<int64_t>();

			int64_t min_val, max_val;
			if (current_min < 0 && current_max < 0) {
				// if both min and max are below zero, then min=abs(cur_max) and max=abs(cur_min)
				min_val = AbsValue(current_max);
				max_val = AbsValue(current_min);
			} else if (current_min < 0) {
				D_ASSERT(current_max >= 0);
				// if min is below zero and max is above 0, then min=0 and max=max(cur_max, abs(cur_min))
				min_val = 0;
				max_val = MaxValue(AbsValue(current_min), current_max);
			} else {
				// if both current_min and current_max are > 0, then the abs is a no-op and can be removed entirely
				*input.expr_ptr = std::move(input.expr.GetChildrenMutable()[0]);
				return child_stats[0].ToUnique();
			}
			new_min = Value::Numeric(expr.GetReturnType(), min_val);
			new_max = Value::Numeric(expr.GetReturnType(), max_val);
			break;
		}
		}
		expr.FunctionMutable().SetFunctionCallback(
		    ScalarFunction::GetScalarUnaryFunction<AbsOperator>(expr.GetReturnType()));
	}
	auto stats = NumericStats::CreateEmpty(expr.GetReturnType());
	NumericStats::SetMin(stats, new_min);
	NumericStats::SetMax(stats, new_max);
	stats.CopyValidity(lstats);
	return stats.ToUnique();
}

//! abs() of a wide decimal negates the BIGNUM blob of negative values
static void WideDecimalAbs(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &heap = StringVector::GetStringHeap(result);
	UnaryExecutor::Execute<bignum_t, string_t>(args.data[0], result, [&](bignum_t a) {
		const BignumIntermediate value(a);
		if (value.is_negative) {
			return value.Negate(heap);
		}
		return StringVector::AddStringOrBlob(result, a.data);
	});
}

template <class OP>
static void DecimalUnaryOpResolveTypes(ResolveScalarFunctionTypesInput &input) {
	auto &bound_function = input.GetBoundFunction();
	auto &decimal_type = input.GetArgumentType(0);
	switch (decimal_type.InternalType()) {
	case PhysicalType::INT16:
		bound_function.SetFunctionCallback(ScalarFunction::GetScalarUnaryFunction<OP>(LogicalTypeId::SMALLINT));
		break;
	case PhysicalType::INT32:
		bound_function.SetFunctionCallback(ScalarFunction::GetScalarUnaryFunction<OP>(LogicalTypeId::INTEGER));
		break;
	case PhysicalType::INT64:
		bound_function.SetFunctionCallback(ScalarFunction::GetScalarUnaryFunction<OP>(LogicalTypeId::BIGINT));
		break;
	case PhysicalType::VARCHAR:
		// the unscaled value of a wide decimal is a BIGNUM blob
		bound_function.SetFunctionCallback(WideDecimalAbs);
		break;
	default:
		bound_function.SetFunctionCallback(ScalarFunction::GetScalarUnaryFunction<OP>(LogicalTypeId::HUGEINT));
		break;
	}
	bound_function.GetArguments()[0] = decimal_type;
	bound_function.SetReturnType(decimal_type);
}

ScalarFunctionSet AbsOperatorFun::GetFunctions() {
	ScalarFunctionSet abs;
	for (auto &type : LogicalType::Numeric()) {
		switch (type.id()) {
		case LogicalTypeId::DECIMAL: {
			ScalarFunction function({}, type, nullptr);
			function.SetResolveTypesCallback(DecimalUnaryOpResolveTypes<AbsOperator>);
			abs.AddFunction(NameXArgument(std::move(function), type));
			break;
		}
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::HUGEINT: {
			auto function = NameXArgument(
			    ScalarFunction({}, type, ScalarFunction::GetScalarUnaryFunction<TryAbsOperator>(type)), type);
			function.SetStatisticsCallback(PropagateAbsStats);
			abs.AddFunction(function);
			break;
		}
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE: {
			auto function = NameXArgument(
			    ScalarFunction({}, type, ScalarFunction::GetScalarUnaryFunction<AbsOperator>(type)), type);
			function.SetStatisticsCallback(PropagateAbsStats);
			abs.AddFunction(function);
			break;
		}
		case LogicalTypeId::UTINYINT:
		case LogicalTypeId::USMALLINT:
		case LogicalTypeId::UINTEGER:
		case LogicalTypeId::UBIGINT:
			abs.AddFunction(NameXArgument(ScalarFunction({}, type, ScalarFunction::NopFunction), type));
			break;
		default:
			abs.AddFunction(NameXArgument(
			    ScalarFunction({}, type, ScalarFunction::GetScalarUnaryFunction<AbsOperator>(type)), type));
			break;
		}
	}
	abs.SetFallible();
	return abs;
}

//===--------------------------------------------------------------------===//
// ceil
//===--------------------------------------------------------------------===//
namespace {
struct CeilOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return std::ceil(left);
	}
};
} // namespace

template <class T, class OP>
static void GenericRoundFunctionDecimal(DataChunk &input, ExpressionState &state, Vector &result) {
	OP::template Operation<T>(input, state, result);
}

//! The SQL function a rounding mode belongs to, for error messages
static constexpr const char *DecimalRoundingName(DecimalRounding rounding) {
	return rounding == DecimalRounding::TRUNCATE              ? "TRUNC"
	       : rounding == DecimalRounding::FLOOR               ? "FLOOR"
	       : rounding == DecimalRounding::CEIL                ? "CEIL"
	       : rounding == DecimalRounding::HALF_AWAY_FROM_ZERO ? "ROUND"
	                                                          : "ROUND_EVEN";
}

//! Rounds the values of a decimal vector of any tier: drop_digits digits are dropped with the rounding mode and
//! restore_digits zeros appended, a value that does not fit the width of the result type overflows
template <class T, DecimalRounding ROUNDING>
static void RoundDecimalVector(Vector &source, Vector &result, idx_t count, idx_t drop_digits, idx_t restore_digits,
                               const char *name, ExpressionState &expression_state) {
	const auto width = DecimalType::GetWidth(result.GetType());
	typename DecimalHelper<T>::RoundState state(result, expression_state.GetContext());
	UnaryExecutor::Execute<T, T>(source, result, count, [&](T input) {
		T rounded;
		if (!DecimalHelper<T>::template TryRound<ROUNDING>(input, drop_digits, restore_digits, width, state, rounded)) {
			throw OutOfRangeException("Overflow in %s of DECIMAL(%d)", name, width);
		}
		return rounded;
	});
}

template <class OP>
static void GenericRoundFunctionDecimalResolveTypes(ResolveScalarFunctionTypesInput &input) {
	auto &bound_function = input.GetBoundFunction();
	// ceil essentially removes the scale
	auto &decimal_type = input.GetArgumentType(0);
	auto scale = DecimalType::GetScale(decimal_type);
	auto width = DecimalType::GetWidth(decimal_type);
	if (scale == 0) {
		bound_function.SetFunctionCallback(ScalarFunction::NopFunction);
	} else {
		switch (decimal_type.InternalType()) {
		case PhysicalType::INT16:
			bound_function.SetFunctionCallback(GenericRoundFunctionDecimal<int16_t, OP>);
			break;
		case PhysicalType::INT32:
			bound_function.SetFunctionCallback(GenericRoundFunctionDecimal<int32_t, OP>);
			break;
		case PhysicalType::INT64:
			bound_function.SetFunctionCallback(GenericRoundFunctionDecimal<int64_t, OP>);
			break;
		case PhysicalType::INT128:
			bound_function.SetFunctionCallback(GenericRoundFunctionDecimal<hugeint_t, OP>);
			break;
		default:
			bound_function.SetFunctionCallback(GenericRoundFunctionDecimal<bignum_t, OP>);
			break;
		}
	}
	bound_function.GetArguments()[0] = decimal_type;
	bound_function.SetReturnType(LogicalType::DECIMAL(width, 0));
}

namespace {
//! Removes the scale of a decimal with the rounding mode
template <DecimalRounding ROUNDING>
struct DecimalRoundOperator {
	static constexpr const char *NAME = DecimalRoundingName(ROUNDING);

	template <class T>
	static void Operation(DataChunk &input, ExpressionState &state, Vector &result) {
		auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
		auto scale = DecimalType::GetScale(func_expr.GetChildren()[0]->GetReturnType());
		RoundDecimalVector<T, ROUNDING>(input.data[0], result, input.size(), scale, 0, NAME, state);
	}
};
} // namespace

ScalarFunctionSet CeilFun::GetFunctions() {
	ScalarFunctionSet ceil;
	for (auto &type : LogicalType::Numeric()) {
		scalar_function_t func = nullptr;
		resolve_scalar_types_t resolve_func = nullptr;
		if (type.IsIntegral()) {
			// no ceil for integral numbers
			continue;
		}
		switch (type.id()) {
		case LogicalTypeId::FLOAT:
			func = ScalarFunction::UnaryFunction<float, float, CeilOperator>;
			break;
		case LogicalTypeId::DOUBLE:
			func = ScalarFunction::UnaryFunction<double, double, CeilOperator>;
			break;
		case LogicalTypeId::DECIMAL:
			resolve_func = GenericRoundFunctionDecimalResolveTypes<DecimalRoundOperator<DecimalRounding::CEIL>>;
			break;
		default:
			throw InternalException("Unimplemented numeric type for function \"ceil\"");
		}
		ScalarFunction ceil_function({}, type, func);
		ceil_function.SetResolveTypesCallback(resolve_func);
		ceil.AddFunction(NameXArgument(std::move(ceil_function), type));
	}
	ceil.SetUnaryArgProperties(ArgProperties().NonDecreasing().RoundsToInteger(IntegerRounding::CEIL));
	return ceil;
}

//===--------------------------------------------------------------------===//
// floor
//===--------------------------------------------------------------------===//
namespace {
struct FloorOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return std::floor(left);
	}
};
} // namespace

ScalarFunctionSet FloorFun::GetFunctions() {
	ScalarFunctionSet floor;
	for (auto &type : LogicalType::Numeric()) {
		scalar_function_t func = nullptr;
		resolve_scalar_types_t resolve_func = nullptr;
		if (type.IsIntegral()) {
			// no floor for integral numbers
			continue;
		}
		switch (type.id()) {
		case LogicalTypeId::FLOAT:
			func = ScalarFunction::UnaryFunction<float, float, FloorOperator>;
			break;
		case LogicalTypeId::DOUBLE:
			func = ScalarFunction::UnaryFunction<double, double, FloorOperator>;
			break;
		case LogicalTypeId::DECIMAL:
			resolve_func = GenericRoundFunctionDecimalResolveTypes<DecimalRoundOperator<DecimalRounding::FLOOR>>;
			break;
		default:
			throw InternalException("Unimplemented numeric type for function \"floor\"");
		}
		ScalarFunction floor_function({}, type, func);
		floor_function.SetResolveTypesCallback(resolve_func);
		floor.AddFunction(NameXArgument(std::move(floor_function), type));
	}
	floor.SetUnaryArgProperties(ArgProperties().NonDecreasing().RoundsToInteger(IntegerRounding::FLOOR));
	return floor;
}

//===--------------------------------------------------------------------===//
// trunc
//===--------------------------------------------------------------------===//
namespace {

struct RoundPrecisionFunctionData : public FunctionData {
	RoundPrecisionFunctionData(int32_t target_scale, uint32_t source_width)
	    : target_scale(target_scale), source_width(source_width) {
	}

	int32_t target_scale;
	uint32_t source_width;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<RoundPrecisionFunctionData>(target_scale, source_width);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<RoundPrecisionFunctionData>();
		return target_scale == other.target_scale && source_width == other.source_width;
	}
};

template <class T, class OP>
void GenericRoundPrecisionDecimal(DataChunk &input, ExpressionState &state, Vector &result) {
	OP::template Operation<T>(input, state, result);
}

//! Rounds a decimal whose result has one more digit, for the carry of the top digit, and is stored in the next physical
//! type. The argument keeps its type, so that binding the function again (when a plan is deserialized) resolves the
//! same types, and its values are widened here
template <class SOURCE, class TARGET, class OP>
void WidenedRoundPrecisionDecimal(DataChunk &input, ExpressionState &state, Vector &result) {
	Vector widened(result.GetType(), input.size());
	if constexpr (std::is_same<TARGET, bignum_t>::value) {
		auto &heap = StringVector::GetStringHeap(widened);
		UnaryExecutor::Execute<SOURCE, string_t>(input.data[0], widened, input.size(), [&](SOURCE value) {
			return HugeintCastToBignum::Operation<hugeint_t>(hugeint_t(value), heap).data;
		});
	} else {
		UnaryExecutor::Execute<SOURCE, TARGET>(input.data[0], widened, input.size(),
		                                       [&](SOURCE value) { return TARGET(value); });
	}
	OP::template RoundVector<TARGET>(widened, input.size(), state, result);
}

//! The function of a round to a negative precision, given the physical types of the argument and of the result: the
//! same type, or the next one when the digit of the carry does not fit the type of the argument
template <class OP>
scalar_function_t GetRoundNegativePrecisionFunction(PhysicalType source, PhysicalType target) {
	const bool widen = source != target;
	switch (target) {
	case PhysicalType::INT16:
		D_ASSERT(!widen);
		return GenericRoundPrecisionDecimal<int16_t, OP>;
	case PhysicalType::INT32:
		D_ASSERT(!widen || source == PhysicalType::INT16);
		return widen ? WidenedRoundPrecisionDecimal<int16_t, int32_t, OP> : GenericRoundPrecisionDecimal<int32_t, OP>;
	case PhysicalType::INT64:
		D_ASSERT(!widen || source == PhysicalType::INT32);
		return widen ? WidenedRoundPrecisionDecimal<int32_t, int64_t, OP> : GenericRoundPrecisionDecimal<int64_t, OP>;
	case PhysicalType::INT128:
		D_ASSERT(!widen || source == PhysicalType::INT64);
		return widen ? WidenedRoundPrecisionDecimal<int64_t, hugeint_t, OP>
		             : GenericRoundPrecisionDecimal<hugeint_t, OP>;
	default:
		D_ASSERT(!widen || source == PhysicalType::INT128);
		return widen ? WidenedRoundPrecisionDecimal<hugeint_t, bignum_t, OP>
		             : GenericRoundPrecisionDecimal<bignum_t, OP>;
	}
}

//! Resolves the types and the function of a decimal round with a precision, given the original decimal type
template <typename NEGOP, typename POSOP, bool CAN_CARRY>
unique_ptr<FunctionData> ResolveDecimalRoundPrecision(const DecimalWidthLimit &decimal_width_limit,
                                                      BoundScalarFunction &bound_function,
                                                      const LogicalType &decimal_type, int32_t round_value) {
	// our new precision becomes the round value
	// e.g. ROUND(DECIMAL(18,3), 1) -> DECIMAL(18,1)
	// but ONLY if the round value is positive
	// if it is negative the scale becomes zero
	// i.e. ROUND(DECIMAL(18,3), -1) -> DECIMAL(18,0)
	uint32_t target_scale;
	auto width = DecimalType::GetWidth(decimal_type);
	auto scale = DecimalType::GetScale(decimal_type);
	auto result_width = width;
	if (round_value < 0) {
		target_scale = 0;
		if (CAN_CARRY && scale == 0 && int64_t(round_value) >= -int64_t(width)) {
			// the top digit can carry into one more digit: the result is bound like the result of an addition, within
			// the widest DECIMAL the session binds - when that is a fixed-size decimal the width is clamped to it and a
			// carry out of it overflows
			idx_t required_width = idx_t(width) + 1;
			const idx_t width_limit = decimal_width_limit.ResultWidth(width);
			if (required_width > width_limit && !Decimal::IsWide(width_limit)) {
				required_width = width_limit;
			}
			result_width = decimal_width_limit.CheckedWidth(required_width, width, "Rounding");
		}
		auto result_type = LogicalType::DECIMAL(result_width, target_scale);
		bound_function.SetFunctionCallback(
		    GetRoundNegativePrecisionFunction<NEGOP>(decimal_type.InternalType(), result_type.InternalType()));
	} else {
		if (NumericCast<uint32_t>(round_value) >= scale) {
			// if round_value is bigger than or equal to scale we do nothing
			bound_function.SetFunctionCallback(ScalarFunction::NopFunction);
			target_scale = scale;
		} else {
			target_scale = NumericCast<uint32_t>(round_value);
			switch (decimal_type.InternalType()) {
			case PhysicalType::INT16:
				bound_function.SetFunctionCallback(GenericRoundPrecisionDecimal<int16_t, POSOP>);
				break;
			case PhysicalType::INT32:
				bound_function.SetFunctionCallback(GenericRoundPrecisionDecimal<int32_t, POSOP>);
				break;
			case PhysicalType::INT64:
				bound_function.SetFunctionCallback(GenericRoundPrecisionDecimal<int64_t, POSOP>);
				break;
			case PhysicalType::INT128:
				bound_function.SetFunctionCallback(GenericRoundPrecisionDecimal<hugeint_t, POSOP>);
				break;
			default:
				bound_function.SetFunctionCallback(GenericRoundPrecisionDecimal<bignum_t, POSOP>);
				break;
			}
		}
	}
	bound_function.GetArguments()[0] = decimal_type;
	bound_function.SetReturnType(LogicalType::DECIMAL(result_width, target_scale));
	return make_uniq<RoundPrecisionFunctionData>(round_value, width);
}

template <typename NEGOP, typename POSOP, bool CAN_CARRY = false>
void DecimalRoundPrecisionResolveTypes(ResolveScalarFunctionTypesInput &input) {
	auto val = input.GetNonNullConstant(1).CastAs(input.GetClientContext(), LogicalType::INTEGER);
	ResolveDecimalRoundPrecision<NEGOP, POSOP, CAN_CARRY>(input.GetDecimalWidthLimit(), input.GetBoundFunction(),
	                                                      input.GetArgumentType(0), IntegerValue::Get(val));
}

//! The bind data is derived from the type the function was called with, before it was cast
template <typename NEGOP, typename POSOP, bool CAN_CARRY = false>
unique_ptr<FunctionData> BindDecimalRoundPrecision(BindScalarFunctionInput &input) {
	auto &bound_function = input.GetBoundFunction();
	auto val = input.GetNonNullConstant(1).CastAs(input.GetClientContext(), LogicalType::INTEGER);
	return ResolveDecimalRoundPrecision<NEGOP, POSOP, CAN_CARRY>(
	    input.GetDecimalWidthLimit(), bound_function, bound_function.GetLogicalArguments()[0], IntegerValue::Get(val));
}

struct TruncOperatorPrecision {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA input, TB precision) {
		double trunc_value;
		if (precision < 0) {
			double modifier = std::pow(10, -TA(precision));
			trunc_value = (std::trunc(input / modifier)) * modifier;
			if (std::isinf(trunc_value) || std::isnan(trunc_value)) {
				return input;
			}
		} else {
			double modifier = std::pow(10, TA(precision));
			trunc_value = (std::trunc(input * modifier)) / modifier;
			if (std::isinf(trunc_value) || std::isnan(trunc_value)) {
				return input;
			}
		}
		return LossyNumericCast<TR>(trunc_value);
	}
};

struct TruncOperator {
	// Integer truncation is a NOP
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return std::trunc(left);
	}
};

//! Rounds a decimal to a negative precision: the digits below the precision are dropped with the rounding mode and
//! restored as zeros
template <DecimalRounding ROUNDING>
struct DecimalRoundNegativePrecisionOperator {
	static constexpr const char *NAME = DecimalRoundingName(ROUNDING);

	template <class T>
	static void Operation(DataChunk &input, ExpressionState &state, Vector &result) {
		RoundVector<T>(input.data[0], input.size(), state, result);
	}

	template <class T>
	static void RoundVector(Vector &source, idx_t count, ExpressionState &state, Vector &result) {
		auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
		auto &info = func_expr.BindInfo()->Cast<RoundPrecisionFunctionData>();
		auto source_scale = DecimalType::GetScale(func_expr.GetChildren()[0]->GetReturnType());
		const idx_t restore_digits = NumericCast<idx_t>(-static_cast<int64_t>(info.target_scale));
		const idx_t drop_digits = source_scale + restore_digits;
		if (drop_digits > info.source_width) {
			// more digits than the values hold are dropped, which leaves less than a tenth: every value rounds to zero
			const auto zero = DecimalHelper<T>::Store(result, DecimalHelper<T>::FromInteger(hugeint_t(0)));
			UnaryExecutor::Execute<T, T>(source, result, count, [&](T) { return zero; });
			return;
		}
		RoundDecimalVector<T, ROUNDING>(source, result, count, drop_digits, restore_digits, NAME, state);
	}
};

//! Rounds a decimal to a positive precision below its scale: the digits below the precision are dropped
template <DecimalRounding ROUNDING>
struct DecimalRoundPositivePrecisionOperator {
	static constexpr const char *NAME = DecimalRoundingName(ROUNDING);

	template <class T>
	static void Operation(DataChunk &input, ExpressionState &state, Vector &result) {
		auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
		auto &info = func_expr.BindInfo()->Cast<RoundPrecisionFunctionData>();
		auto source_scale = DecimalType::GetScale(func_expr.GetChildren()[0]->GetReturnType());
		const idx_t drop_digits = source_scale - NumericCast<idx_t>(info.target_scale);
		RoundDecimalVector<T, ROUNDING>(input.data[0], result, input.size(), drop_digits, 0, NAME, state);
	}
};

struct TruncIntegerOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA input, TB precision) {
		if (precision < 0) {
			//	Do all the arithmetic at higher precision
			using POWERS_OF_TEN_CLASS = typename DecimalCastTraits<TA>::POWERS_OF_TEN_CLASS;
			if (precision <= -POWERS_OF_TEN_CLASS::CACHED_POWERS_OF_TEN) {
				return 0;
			}
			const auto power_of_ten = POWERS_OF_TEN_CLASS::POWERS_OF_TEN[-precision];
			auto result = input;
			result /= power_of_ten;
			if (result) {
				return UnsafeNumericCast<TR>(result * power_of_ten);
			} else {
				return 0;
			}
		} else {
			//	Truncating integers to higher precision is a NOP
			return input;
		}
	}
};

} // namespace

ScalarFunctionSet TruncFun::GetFunctions() {
	ScalarFunctionSet trunc;
	for (auto &type : LogicalType::Numeric()) {
		scalar_function_t trunc_func = nullptr;
		scalar_function_t trunc_prec_func = nullptr;
		resolve_scalar_types_t resolve_func = nullptr;
		bind_scalar_function_t bind_prec_func = nullptr;
		resolve_scalar_types_t resolve_prec_func = nullptr;
		//	Truncation of integers gets generated by some tools (e.g., Tableau/JDBC:Postgres)
		switch (type.id()) {
		case LogicalTypeId::FLOAT:
			trunc_func = ScalarFunction::UnaryFunction<float, float, TruncOperator>;
			trunc_prec_func = ScalarFunction::BinaryFunction<float, int32_t, float, TruncOperatorPrecision>;
			break;
		case LogicalTypeId::DOUBLE:
			trunc_func = ScalarFunction::UnaryFunction<double, double, TruncOperator>;
			trunc_prec_func = ScalarFunction::BinaryFunction<double, int32_t, double, TruncOperatorPrecision>;
			break;
		case LogicalTypeId::DECIMAL:
			resolve_func = GenericRoundFunctionDecimalResolveTypes<DecimalRoundOperator<DecimalRounding::TRUNCATE>>;
			bind_prec_func =
			    BindDecimalRoundPrecision<DecimalRoundNegativePrecisionOperator<DecimalRounding::TRUNCATE>,
			                              DecimalRoundPositivePrecisionOperator<DecimalRounding::TRUNCATE>>;
			resolve_prec_func =
			    DecimalRoundPrecisionResolveTypes<DecimalRoundNegativePrecisionOperator<DecimalRounding::TRUNCATE>,
			                                      DecimalRoundPositivePrecisionOperator<DecimalRounding::TRUNCATE>>;
			break;
		case LogicalTypeId::TINYINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<int8_t, int32_t, int8_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::SMALLINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<int16_t, int32_t, int16_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::INTEGER:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<int32_t, int32_t, int32_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::BIGINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<int64_t, int32_t, int64_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::HUGEINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<hugeint_t, int32_t, hugeint_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::UTINYINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<uint8_t, int32_t, uint8_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::USMALLINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<uint16_t, int32_t, uint16_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::UINTEGER:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<uint32_t, int32_t, uint32_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::UBIGINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<uint64_t, int32_t, uint64_t, TruncIntegerOperator>;
			break;
		case LogicalTypeId::UHUGEINT:
			trunc_func = ScalarFunction::NopFunction;
			trunc_prec_func = ScalarFunction::BinaryFunction<uhugeint_t, int32_t, uhugeint_t, TruncIntegerOperator>;
			break;
		default:
			throw InternalException("Unimplemented numeric type for function \"trunc\"");
		}
		ScalarFunction trunc_function({}, type, trunc_func);
		trunc_function.SetResolveTypesCallback(resolve_func);
		trunc_function.SetUnaryArgProperties(
		    ArgProperties().NonDecreasing().RoundsToInteger(IntegerRounding::TRUNCATE));
		trunc.AddFunction(NameXArgument(std::move(trunc_function), type));
		ScalarFunction trunc_prec_function({}, type, trunc_prec_func, bind_prec_func);
		trunc_prec_function.SetResolveTypesCallback(resolve_prec_func);
		trunc_prec_function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
		trunc.AddFunction(NameXPrecisionArguments(std::move(trunc_prec_function), type));
	}
	return trunc;
}

//===--------------------------------------------------------------------===//
// round
//===--------------------------------------------------------------------===//
namespace {

struct RoundHalfAwayFromZero {
	static constexpr DecimalRounding ROUNDING = DecimalRounding::HALF_AWAY_FROM_ZERO;

	static double Nearest(double value) {
		return RoundToNearestAwayFromZero(value);
	}
};

struct RoundHalfToEven {
	static constexpr DecimalRounding ROUNDING = DecimalRounding::HALF_TO_EVEN;

	static double Nearest(double value) {
		return RoundToNearestEven(value);
	}
};

//! The error of the rounded product, computed with Dekker's algorithm because fma is not exact on every platform
static double ProductError(double a, double b, double product) {
	constexpr double SPLITTER = 134217729.0; // 2^27 + 1
	double a_scaled = SPLITTER * a;
	double a_high = a_scaled - (a_scaled - a);
	double a_low = a - a_high;
	double b_scaled = SPLITTER * b;
	double b_high = b_scaled - (b_scaled - b);
	double b_low = b - b_high;
	return ((a_high * b_high - product) + a_high * b_low + a_low * b_high) + a_low * b_low;
}

template <class ROUND_POLICY>
struct RoundOperatorPrecision {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA input, TB precision) {
		double rounded_value;
		if (precision < 0) {
			double modifier = std::pow(10, -TA(precision));
			if (std::isinf(modifier)) {
				// every finite value rounds to zero
				return Value::IsFinite(input) ? 0 : input;
			}
			rounded_value = ROUND_POLICY::Nearest(input / modifier) * modifier;
			if (std::isinf(rounded_value) || std::isnan(rounded_value)) {
				// the input is too large to be rounded to this precision
				return input;
			}
		} else {
			double modifier = std::pow(10, TA(precision));
			double scaled = input * modifier;
			double nearest;
			// the product can round onto a midpoint that the input itself is not on, as 2.675 * 100 becomes 267.5
			// while the stored 2.675 is below it, so the exact product decides (10^22 is the largest exact modifier)
			double error = 0;
			if (precision > 0 && precision <= 22 && std::fabs(scaled - std::trunc(scaled)) == 0.5) {
				error = ProductError(double(input), modifier, scaled);
			}
			if (error != 0) {
				nearest = error < 0 ? std::floor(scaled) : std::ceil(scaled);
			} else {
				nearest = ROUND_POLICY::Nearest(scaled);
			}
			rounded_value = nearest / modifier;
			if (std::isinf(rounded_value) || std::isnan(rounded_value)) {
				return input;
			}
		}
		return LossyNumericCast<TR>(rounded_value);
	}
};

struct RoundOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		double rounded_value = RoundToNearestAwayFromZero(static_cast<double>(input));
		if (std::isinf(rounded_value) || std::isnan(rounded_value)) {
			return input;
		}
		return LossyNumericCast<TR>(rounded_value);
	}
};

template <class ROUND_POLICY>
struct RoundIntegerOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA input, TB precision) {
		if (precision >= 0) {
			// Rounding integers to higher precision is a NOP
			return input;
		}
		if (precision <= -Hugeint::CACHED_POWERS_OF_TEN) {
			return 0;
		}
		const auto power_of_ten = Hugeint::POWERS_OF_TEN[-precision];
		hugeint_t wide_input = 0;
		if constexpr (std::is_same<TA, hugeint_t>::value) {
			wide_input = input;
		} else {
			wide_input = Hugeint::Convert(input);
		}
		auto rounded = DecimalHelper<hugeint_t>::RoundDroppedDigits<ROUND_POLICY::ROUNDING>(wide_input, power_of_ten);
		if (rounded == 0) {
			return 0;
		}
		hugeint_t rounded_value = 0;
		if (!Hugeint::TryMultiply(rounded, power_of_ten, rounded_value)) {
			throw OutOfRangeException("Overflow in %s of integer", DecimalRoundingName(ROUND_POLICY::ROUNDING));
		}
		TR result;
		if (!TryCast::Operation(rounded_value, result)) {
			throw OutOfRangeException("Overflow in %s of integer", DecimalRoundingName(ROUND_POLICY::ROUNDING));
		}
		return result;
	}
};

} // namespace

ScalarFunctionSet RoundFun::GetFunctions() {
	ScalarFunctionSet round;
	for (auto &type : LogicalType::Numeric()) {
		scalar_function_t round_prec_func = nullptr;
		scalar_function_t round_func = nullptr;
		resolve_scalar_types_t resolve_func = nullptr;
		bind_scalar_function_t bind_prec_func = nullptr;
		resolve_scalar_types_t resolve_prec_func = nullptr;
		switch (type.id()) {
		case LogicalTypeId::FLOAT:
			round_func = ScalarFunction::UnaryFunction<float, float, RoundOperator>;
			round_prec_func =
			    ScalarFunction::BinaryFunction<float, int32_t, float, RoundOperatorPrecision<RoundHalfAwayFromZero>>;
			break;
		case LogicalTypeId::DOUBLE:
			round_func = ScalarFunction::UnaryFunction<double, double, RoundOperator>;
			round_prec_func =
			    ScalarFunction::BinaryFunction<double, int32_t, double, RoundOperatorPrecision<RoundHalfAwayFromZero>>;
			break;
		case LogicalTypeId::DECIMAL:
			resolve_func =
			    GenericRoundFunctionDecimalResolveTypes<DecimalRoundOperator<DecimalRounding::HALF_AWAY_FROM_ZERO>>;
			bind_prec_func =
			    BindDecimalRoundPrecision<DecimalRoundNegativePrecisionOperator<DecimalRounding::HALF_AWAY_FROM_ZERO>,
			                              DecimalRoundPositivePrecisionOperator<DecimalRounding::HALF_AWAY_FROM_ZERO>,
			                              true>;
			resolve_prec_func = DecimalRoundPrecisionResolveTypes<
			    DecimalRoundNegativePrecisionOperator<DecimalRounding::HALF_AWAY_FROM_ZERO>,
			    DecimalRoundPositivePrecisionOperator<DecimalRounding::HALF_AWAY_FROM_ZERO>, true>;
			break;
		case LogicalTypeId::TINYINT:
			round_func = ScalarFunction::NopFunction;
			round_prec_func =
			    ScalarFunction::BinaryFunction<int8_t, int32_t, int8_t, RoundIntegerOperator<RoundHalfAwayFromZero>>;
			break;
		case LogicalTypeId::SMALLINT:
			round_func = ScalarFunction::NopFunction;
			round_prec_func =
			    ScalarFunction::BinaryFunction<int16_t, int32_t, int16_t, RoundIntegerOperator<RoundHalfAwayFromZero>>;
			break;
		case LogicalTypeId::INTEGER:
			round_func = ScalarFunction::NopFunction;
			round_prec_func =
			    ScalarFunction::BinaryFunction<int32_t, int32_t, int32_t, RoundIntegerOperator<RoundHalfAwayFromZero>>;
			break;
		case LogicalTypeId::BIGINT:
			round_func = ScalarFunction::NopFunction;
			round_prec_func =
			    ScalarFunction::BinaryFunction<int64_t, int32_t, int64_t, RoundIntegerOperator<RoundHalfAwayFromZero>>;
			break;
		case LogicalTypeId::HUGEINT:
			round_func = ScalarFunction::NopFunction;
			round_prec_func = ScalarFunction::BinaryFunction<hugeint_t, int32_t, hugeint_t,
			                                                 RoundIntegerOperator<RoundHalfAwayFromZero>>;
			break;
		default:
			if (type.IsIntegral()) {
				// no round for integral numbers
				continue;
			}
			throw InternalException("Unimplemented numeric type for function \"round\"");
		}
		ScalarFunction round_unary_function({}, type, round_func);
		round_unary_function.SetResolveTypesCallback(resolve_func);
		auto round_function = NameXArgument(std::move(round_unary_function), type);
		ScalarFunction round_binary_function({}, type, round_prec_func, bind_prec_func);
		round_binary_function.SetResolveTypesCallback(resolve_prec_func);
		auto round_prec_function = NameXPrecisionArguments(std::move(round_binary_function), type);
		if (type.id() == LogicalTypeId::DECIMAL) {
			// rounding a DECIMAL can overflow
			round_function.SetFallible();
			round_prec_function.SetFallible();
		} else if (type.IsIntegral()) {
			// rounding an integer to a negative precision can overflow
			round_prec_function.SetFallible();
		}
		round.AddFunction(std::move(round_function));
		round.AddFunction(std::move(round_prec_function));
	}
	round.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return round;
}

//===--------------------------------------------------------------------===//
// round_even
//===--------------------------------------------------------------------===//
ScalarFunctionSet RoundEvenFun::GetFunctions() {
	ScalarFunctionSet round_even;
	for (auto &type : LogicalType::Numeric()) {
		scalar_function_t round_prec_func = nullptr;
		bind_scalar_function_t bind_prec_func = nullptr;
		resolve_scalar_types_t resolve_prec_func = nullptr;
		switch (type.id()) {
		case LogicalTypeId::FLOAT:
			round_prec_func =
			    ScalarFunction::BinaryFunction<float, int32_t, float, RoundOperatorPrecision<RoundHalfToEven>>;
			break;
		case LogicalTypeId::DOUBLE:
			round_prec_func =
			    ScalarFunction::BinaryFunction<double, int32_t, double, RoundOperatorPrecision<RoundHalfToEven>>;
			break;
		case LogicalTypeId::DECIMAL:
			bind_prec_func =
			    BindDecimalRoundPrecision<DecimalRoundNegativePrecisionOperator<DecimalRounding::HALF_TO_EVEN>,
			                              DecimalRoundPositivePrecisionOperator<DecimalRounding::HALF_TO_EVEN>, true>;
			resolve_prec_func =
			    DecimalRoundPrecisionResolveTypes<DecimalRoundNegativePrecisionOperator<DecimalRounding::HALF_TO_EVEN>,
			                                      DecimalRoundPositivePrecisionOperator<DecimalRounding::HALF_TO_EVEN>,
			                                      true>;
			break;
		case LogicalTypeId::TINYINT:
			round_prec_func =
			    ScalarFunction::BinaryFunction<int8_t, int32_t, int8_t, RoundIntegerOperator<RoundHalfToEven>>;
			break;
		case LogicalTypeId::SMALLINT:
			round_prec_func =
			    ScalarFunction::BinaryFunction<int16_t, int32_t, int16_t, RoundIntegerOperator<RoundHalfToEven>>;
			break;
		case LogicalTypeId::INTEGER:
			round_prec_func =
			    ScalarFunction::BinaryFunction<int32_t, int32_t, int32_t, RoundIntegerOperator<RoundHalfToEven>>;
			break;
		case LogicalTypeId::BIGINT:
			round_prec_func =
			    ScalarFunction::BinaryFunction<int64_t, int32_t, int64_t, RoundIntegerOperator<RoundHalfToEven>>;
			break;
		case LogicalTypeId::HUGEINT:
			round_prec_func =
			    ScalarFunction::BinaryFunction<hugeint_t, int32_t, hugeint_t, RoundIntegerOperator<RoundHalfToEven>>;
			break;
		default:
			if (type.IsIntegral()) {
				// no round for integral numbers
				continue;
			}
			throw InternalException("Unimplemented numeric type for function \"round_even\"");
		}
		ScalarFunction round_even_binary_function({}, type, round_prec_func, bind_prec_func);
		round_even_binary_function.SetResolveTypesCallback(resolve_prec_func);
		auto round_even_function = NameXPrecisionArguments(std::move(round_even_binary_function), type);
		if (type.id() == LogicalTypeId::DECIMAL) {
			// rounding a DECIMAL can overflow
			round_even_function.SetFallible();
		} else if (type.IsIntegral()) {
			// rounding an integer to a negative precision can overflow
			round_even_function.SetFallible();
		}
		round_even.AddFunction(std::move(round_even_function));
	}
	round_even.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return round_even;
}

} // namespace duckdb
