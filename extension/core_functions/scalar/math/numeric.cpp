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
#include "core_functions/scalar/math_functions.hpp"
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
// nextafter
//===--------------------------------------------------------------------===//

namespace {

struct NextAfterOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA base, TB exponent) {
		throw NotImplementedException("Unimplemented type for NextAfter Function");
	}

	template <class TA, class TB, class TR>
	static inline double Operation(double input, double approximate_to) {
		return nextafter(input, approximate_to);
	}
	template <class TA, class TB, class TR>
	static inline float Operation(float input, float approximate_to) {
		return nextafterf(input, approximate_to);
	}
};

} // namespace

ScalarFunctionSet NextAfterFun::GetFunctions() {
	ScalarFunctionSet next_after_fun;
	ScalarFunction double_fun({}, LogicalType::DOUBLE,
	                          ScalarFunction::BinaryFunction<double, double, double, NextAfterOperator>);
	double_fun.GetSignature().AddParameter("x", LogicalType::DOUBLE).AddParameter("y", LogicalType::DOUBLE);
	next_after_fun.AddFunction(double_fun);
	ScalarFunction float_fun({}, LogicalType::FLOAT,
	                         ScalarFunction::BinaryFunction<float, float, float, NextAfterOperator>);
	float_fun.GetSignature().AddParameter("x", LogicalType::FLOAT).AddParameter("y", LogicalType::FLOAT);
	next_after_fun.AddFunction(float_fun);
	return next_after_fun;
}

//===--------------------------------------------------------------------===//
// bit_count
//===--------------------------------------------------------------------===//

namespace {

struct BitCntOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		using TU = typename std::make_unsigned<TA>::type;
		TR count = 0;
		for (auto value = TU(input); value; ++count) {
			value &= (value - 1);
		}
		return count;
	}
};

struct HugeIntBitCntOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		using TU = typename std::make_unsigned<int64_t>::type;
		TR count = 0;

		for (auto value = TU(input.upper); value; ++count) {
			value &= (value - 1);
		}
		for (auto value = TU(input.lower); value; ++count) {
			value &= (value - 1);
		}
		return count;
	}
};

struct BitStringBitCntOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		TR count = Bit::BitCount(input);
		return UnsafeNumericCast<TR>(count);
	}
};

} // namespace
ScalarFunctionSet BitCountFun::GetFunctions() {
	ScalarFunctionSet functions;
	functions.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::TINYINT, ScalarFunction::UnaryFunction<int8_t, int8_t, BitCntOperator>),
	    LogicalType::TINYINT));
	functions.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::TINYINT, ScalarFunction::UnaryFunction<int16_t, int8_t, BitCntOperator>),
	    LogicalType::SMALLINT));
	functions.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::TINYINT, ScalarFunction::UnaryFunction<int32_t, int8_t, BitCntOperator>),
	    LogicalType::INTEGER));
	functions.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::TINYINT, ScalarFunction::UnaryFunction<int64_t, int8_t, BitCntOperator>),
	    LogicalType::BIGINT));
	functions.AddFunction(
	    NameXArgument(ScalarFunction({}, LogicalType::SMALLINT,
	                                 ScalarFunction::UnaryFunction<hugeint_t, int16_t, HugeIntBitCntOperator>),
	                  LogicalType::HUGEINT));
	functions.AddFunction(
	    NameXArgument(ScalarFunction({}, LogicalType::BIGINT,
	                                 ScalarFunction::UnaryFunction<string_t, int64_t, BitStringBitCntOperator>),
	                  LogicalType::BIT));
	return functions;
}

//===--------------------------------------------------------------------===//
// sign
//===--------------------------------------------------------------------===//
namespace {

struct SignOperator {
	template <class TA, class TR>
	static TR Operation(TA input) {
		if (input == TA(0)) {
			return 0;
		} else if (input > TA(0)) {
			return 1;
		} else {
			return -1;
		}
	}
};

template <>
int8_t SignOperator::Operation(float input) {
	if (input == 0 || Value::IsNan(input)) {
		return 0;
	} else if (input > 0) {
		return 1;
	} else {
		return -1;
	}
}

template <>
int8_t SignOperator::Operation(double input) {
	if (input == 0 || Value::IsNan(input)) {
		return 0;
	} else if (input > 0) {
		return 1;
	} else {
		return -1;
	}
}

// Returns whether we could safely produce output bounds.
template <class T>
bool SignStatsBounds(const BaseStatistics &input_stats, int8_t &min_sign, int8_t &max_sign) {
	auto min = NumericStats::GetMin<T>(input_stats);
	auto max = NumericStats::GetMax<T>(input_stats);
	if constexpr (std::is_floating_point<T>::value) {
		if (Value::IsNan(min) || Value::IsNan(max)) {
			return false;
		}
	}
	min_sign = SignOperator::Operation<T, int8_t>(min);
	max_sign = SignOperator::Operation<T, int8_t>(max);
	return true;
}

unique_ptr<BaseStatistics> PropagateSignStats(ClientContext &context, FunctionStatisticsInput &input) {
	(void)context;
	auto &child_stats = input.child_stats;
	D_ASSERT(child_stats.size() == 1);
	auto &input_stats = child_stats[0];
	auto result = NumericStats::CreateEmpty(LogicalType::TINYINT);
	result.CopyValidity(input_stats);
	if (!input_stats.CanHaveNoNull()) {
		return result.ToUnique();
	}
	if (!NumericStats::HasMinMax(input_stats)) {
		return nullptr;
	}

	int8_t min_sign = 0;
	int8_t max_sign = 0;
	bool success = false;
	switch (input.expr.GetChildren()[0]->GetReturnType().InternalType()) {
	case PhysicalType::INT8:
		success = SignStatsBounds<int8_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::INT16:
		success = SignStatsBounds<int16_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::INT32:
		success = SignStatsBounds<int32_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::INT64:
		success = SignStatsBounds<int64_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::INT128:
		success = SignStatsBounds<hugeint_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::UINT8:
		success = SignStatsBounds<uint8_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::UINT16:
		success = SignStatsBounds<uint16_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::UINT32:
		success = SignStatsBounds<uint32_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::UINT64:
		success = SignStatsBounds<uint64_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::UINT128:
		success = SignStatsBounds<uhugeint_t>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::FLOAT:
		success = SignStatsBounds<float>(input_stats, min_sign, max_sign);
		break;
	case PhysicalType::DOUBLE:
		success = SignStatsBounds<double>(input_stats, min_sign, max_sign);
		break;
	default:
		return nullptr;
	}
	if (!success) {
		return nullptr;
	}

	NumericStats::SetMin(result, min_sign);
	NumericStats::SetMax(result, max_sign);
	return result.ToUnique();
}

} // namespace
ScalarFunctionSet SignFun::GetFunctions() {
	ScalarFunctionSet sign;
	for (auto &type : LogicalType::Numeric()) {
		if (type.id() == LogicalTypeId::DECIMAL) {
			continue;
		}
		auto function =
		    NameXArgument(ScalarFunction({}, LogicalType::TINYINT,
		                                 ScalarFunction::GetScalarUnaryFunctionFixedReturn<int8_t, SignOperator>(type)),
		                  type);
		function.SetStatisticsCallback(PropagateSignStats);
		sign.AddFunction(function);
	}
	return sign;
}

//===--------------------------------------------------------------------===//
// exp
//===--------------------------------------------------------------------===//
namespace {

struct ExpOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return std::exp(left);
	}
};

} // namespace

ScalarFunction ExpFun::GetFunction() {
	// not annotated monotone: libm exp is not monotone on every platform (Apple libm inverts adjacent doubles)
	return NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, ExpOperator>),
	    LogicalType::DOUBLE);
}

//===--------------------------------------------------------------------===//
// pow
//===--------------------------------------------------------------------===//
namespace {

struct PowOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA base, TB exponent) {
		if (base == 0.0 && exponent < 0.0) {
			throw OutOfRangeException("zero raised to a negative power is undefined");
		}
		return std::pow(base, exponent);
	}
};

struct IEEEPowOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA base, TB exponent) {
		return std::pow(base, exponent);
	}
};

unique_ptr<BaseStatistics> PropagatePowStats(ClientContext &context, FunctionStatisticsInput &input) {
	D_ASSERT(input.child_stats.size() == 2);
	auto &base_stats = input.child_stats[0];
	auto &exponent_stats = input.child_stats[1];
	if (!NumericStats::HasMinMax(exponent_stats)) {
		return nullptr;
	}

	auto exponent_min = NumericStats::Min(exponent_stats).GetValue<double>();
	auto exponent_max = NumericStats::Max(exponent_stats).GetValue<double>();
	double result_min;
	double result_max;
	if (exponent_min == 0 && exponent_max == 0) {
		result_min = 1;
		result_max = 1;
	} else {
		if (!Value::IsFinite(exponent_min) || exponent_min != exponent_max || exponent_min < 0 ||
		    std::trunc(exponent_min) != exponent_min) {
			return nullptr;
		}
		if (!NumericStats::HasMinMax(base_stats)) {
			return nullptr;
		}
		auto base_min = NumericStats::Min(base_stats).GetValue<double>();
		auto base_max = NumericStats::Max(base_stats).GetValue<double>();
		// Positive integer exponents have safe bounds across the complete finite base domain
		if (!Value::IsFinite(base_min) || !Value::IsFinite(base_max)) {
			return nullptr;
		}
		auto power_min = std::pow(base_min, exponent_min);
		auto power_max = std::pow(base_max, exponent_min);
		if (!Value::IsFinite(power_min) || !Value::IsFinite(power_max)) {
			return nullptr;
		}
		// Odd powers preserve order; even powers decrease toward zero and increase away from zero
		if (std::fmod(exponent_min, 2) != 0) {
			result_min = power_min;
			result_max = power_max;
		} else if (base_min <= 0 && base_max >= 0) {
			result_min = 0;
			result_max = MaxValue(power_min, power_max);
		} else if (base_max < 0) {
			result_min = power_max;
			result_max = power_min;
		} else {
			result_min = power_min;
			result_max = power_max;
		}
	}

	auto result = NumericStats::CreateEmpty(input.expr.GetReturnType());
	NumericStats::SetMin(result, Value::DOUBLE(result_min));
	NumericStats::SetMax(result, Value::DOUBLE(result_max));
	result.CombineValidity(base_stats, exponent_stats);
	return result.ToUnique();
}

} // namespace
ScalarFunction PowOperatorFun::GetFunction() {
	ScalarFunction function({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingBinary<PowOperator, IEEEPowOperator>);
	function.GetSignature().AddParameter("x", LogicalType::DOUBLE).AddParameter("y", LogicalType::DOUBLE);
	function.SetStatisticsCallback(PropagatePowStats);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// sqrt
//===--------------------------------------------------------------------===//
namespace {
struct SqrtOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < 0) {
			throw OutOfRangeException("cannot take square root of a negative number");
		}
		return std::sqrt(input);
	}
};

struct IEEESqrtOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::sqrt(input);
	}
};
} // namespace

ScalarFunction SqrtFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<SqrtOperator, IEEESqrtOperator>),
	    LogicalType::DOUBLE);
	function.SetFallible();
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// cbrt
//===--------------------------------------------------------------------===//
namespace {

struct CbRtOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return std::cbrt(left);
	}
};

} // namespace

ScalarFunction CbrtFun::GetFunction() {
	auto func = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, CbRtOperator>),
	    LogicalType::DOUBLE);
	func.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return func;
}

//===--------------------------------------------------------------------===//
// ln
//===--------------------------------------------------------------------===//
namespace {

struct LnOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < 0) {
			throw OutOfRangeException("cannot take logarithm of a negative number");
		}
		if (input == 0) {
			throw OutOfRangeException("cannot take logarithm of zero");
		}
		return std::log(input);
	}
};

struct IEEELnOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::log(input);
	}
};

} // namespace
ScalarFunction LnFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<LnOperator, IEEELnOperator>),
	    LogicalType::DOUBLE);
	function.SetFallible();
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// log
//===--------------------------------------------------------------------===//
namespace {

struct Log10Operator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < 0) {
			throw OutOfRangeException("cannot take logarithm of a negative number");
		}
		if (input == 0) {
			throw OutOfRangeException("cannot take logarithm of zero");
		}
		return std::log10(input);
	}
};

struct IEEELog10Operator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::log10(input);
	}
};

} // namespace

ScalarFunction Log10Fun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<Log10Operator, IEEELog10Operator>),
	    LogicalType::DOUBLE);
	function.SetFallible();
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// log with base
//===--------------------------------------------------------------------===//
namespace {

struct LogBaseOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA b, TB x) {
		auto divisor = Log10Operator::Operation<TA, TR>(b);
		if (divisor == 0) {
			throw OutOfRangeException("division by zero in based logarithm");
		}
		return Log10Operator::Operation<TB, TR>(x) / divisor;
	}
};

struct IEEELogBaseOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA b, TB x) {
		return IEEELog10Operator::Operation<TB, TR>(x) / IEEELog10Operator::Operation<TA, TR>(b);
	}
};

} // namespace

ScalarFunctionSet LogFun::GetFunctions() {
	ScalarFunctionSet funcs;
	auto log10 = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<Log10Operator, IEEELog10Operator>),
	    LogicalType::DOUBLE);
	// single-argument log is base-10: non-decreasing. the two-arg log(base, x) is only
	// monotone in x for a fixed base, and decreasing for base < 1, so it is left unannotated.
	log10.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	funcs.AddFunction(std::move(log10));
	ScalarFunction log_base({}, LogicalType::DOUBLE, nullptr,
	                        BindIEEEFloatingBinary<LogBaseOperator, IEEELogBaseOperator>);
	log_base.GetSignature().AddParameter("b", LogicalType::DOUBLE).AddParameter("x", LogicalType::DOUBLE);
	funcs.AddFunction(log_base);
	funcs.SetFallible();
	return funcs;
}

//===--------------------------------------------------------------------===//
// log2
//===--------------------------------------------------------------------===//
namespace {
struct Log2Operator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < 0) {
			throw OutOfRangeException("cannot take logarithm of a negative number");
		}
		if (input == 0) {
			throw OutOfRangeException("cannot take logarithm of zero");
		}
		return std::log2(input);
	}
};

struct IEEELog2Operator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::log2(input);
	}
};
} // namespace

ScalarFunction Log2Fun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<Log2Operator, IEEELog2Operator>),
	    LogicalType::DOUBLE);
	function.SetFallible();
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// pi
//===--------------------------------------------------------------------===//
static void PiFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	D_ASSERT(args.ColumnCount() == 0);
	Value pi_value = Value::DOUBLE(PI);
	result.Reference(pi_value, count_t(args.size()));
}

ScalarFunction PiFun::GetFunction() {
	return ScalarFunction({}, LogicalType::DOUBLE, PiFunction);
}

//===--------------------------------------------------------------------===//
// degrees
//===--------------------------------------------------------------------===//
namespace {
struct DegreesOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return left * (180 / PI);
	}
};
} // namespace

ScalarFunction DegreesFun::GetFunction() {
	auto func = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, DegreesOperator>),
	    LogicalType::DOUBLE);
	func.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return func;
}

//===--------------------------------------------------------------------===//
// radians
//===--------------------------------------------------------------------===//
namespace {
struct RadiansOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		return left * (PI / 180);
	}
};
} // namespace

ScalarFunction RadiansFun::GetFunction() {
	auto func = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, RadiansOperator>),
	    LogicalType::DOUBLE);
	func.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return func;
}

//===--------------------------------------------------------------------===//
// isnan
//===--------------------------------------------------------------------===//
namespace {
struct IsNanOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return Value::IsNan(input);
	}
};

static unique_ptr<BaseStatistics> PropagateIsNanStats(ClientContext &, FunctionStatisticsInput &input) {
	D_ASSERT(input.child_stats.size() == 1);
	auto &child_stats = input.child_stats[0];
	if (!NumericStats::HasMinMax(child_stats)) {
		return nullptr;
	}

	// NaN sorts above every other floating-point value, so a non-NaN maximum proves there is no NaN.
	bool max_is_nan;
	switch (input.expr.GetChildren()[0]->GetReturnType().id()) {
	case LogicalTypeId::FLOAT:
		max_is_nan = Value::IsNan(NumericStats::GetMax<float>(child_stats));
		break;
	case LogicalTypeId::DOUBLE:
		max_is_nan = Value::IsNan(NumericStats::GetMax<double>(child_stats));
		break;
	default:
		throw InternalException("Unsupported type for isnan statistics propagation");
	}
	if (max_is_nan) {
		return nullptr;
	}

	auto result = NumericStats::CreateEmpty(LogicalType::BOOLEAN);
	NumericStats::SetMin(result, false);
	NumericStats::SetMax(result, false);
	result.CopyValidity(child_stats);
	if (!child_stats.CanHaveNull()) {
		*input.expr_ptr = make_uniq<BoundConstantExpression>(Value::BOOLEAN(false));
	}
	return result.ToUnique();
}
} // namespace

ScalarFunctionSet IsNanFun::GetFunctions() {
	ScalarFunctionSet funcs;
	auto float_function = NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<float, bool, IsNanOperator>),
	    LogicalType::FLOAT);
	float_function.SetStatisticsCallback(PropagateIsNanStats);
	funcs.AddFunction(float_function);
	auto double_function = NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<double, bool, IsNanOperator>),
	    LogicalType::DOUBLE);
	double_function.SetStatisticsCallback(PropagateIsNanStats);
	funcs.AddFunction(double_function);
	return funcs;
}

//===--------------------------------------------------------------------===//
// signbit
//===--------------------------------------------------------------------===//
namespace {
struct SignBitOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::signbit(input);
	}
};
} // namespace

ScalarFunctionSet SignBitFun::GetFunctions() {
	ScalarFunctionSet funcs;
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<float, bool, SignBitOperator>),
	    LogicalType::FLOAT));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<double, bool, SignBitOperator>),
	    LogicalType::DOUBLE));
	return funcs;
}

//===--------------------------------------------------------------------===//
// isinf
//===--------------------------------------------------------------------===//
namespace {
struct IsInfiniteOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return !Value::IsNan(input) && !Value::IsFinite(input);
	}
};

template <>
bool IsInfiniteOperator::Operation(date_t input) {
	return !Value::IsFinite(input);
}

template <>
bool IsInfiniteOperator::Operation(timestamp_t input) {
	return !Value::IsFinite(input);
}

} // namespace

ScalarFunctionSet IsInfiniteFun::GetFunctions() {
	ScalarFunctionSet funcs("isinf");
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<float, bool, IsInfiniteOperator>),
	    LogicalType::FLOAT));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<double, bool, IsInfiniteOperator>),
	    LogicalType::DOUBLE));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<date_t, bool, IsInfiniteOperator>),
	    LogicalType::DATE));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<timestamp_t, bool, IsInfiniteOperator>),
	    LogicalType::TIMESTAMP));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<timestamp_t, bool, IsInfiniteOperator>),
	    LogicalType::TIMESTAMP_TZ));
	return funcs;
}

//===--------------------------------------------------------------------===//
// isfinite
//===--------------------------------------------------------------------===//
namespace {

struct IsFiniteOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return Value::IsFinite(input);
	}
};

} // namespace

ScalarFunctionSet IsFiniteFun::GetFunctions() {
	ScalarFunctionSet funcs;
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<float, bool, IsFiniteOperator>),
	    LogicalType::FLOAT));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<double, bool, IsFiniteOperator>),
	    LogicalType::DOUBLE));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<date_t, bool, IsFiniteOperator>),
	    LogicalType::DATE));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<timestamp_t, bool, IsFiniteOperator>),
	    LogicalType::TIMESTAMP));
	funcs.AddFunction(NameXArgument(
	    ScalarFunction({}, LogicalType::BOOLEAN, ScalarFunction::UnaryFunction<timestamp_t, bool, IsFiniteOperator>),
	    LogicalType::TIMESTAMP_TZ));
	return funcs;
}

//===--------------------------------------------------------------------===//
// sin
//===--------------------------------------------------------------------===//
namespace {
template <class OP>
struct NoInfiniteDoubleWrapper {
	template <class INPUT_TYPE, class RESULT_TYPE>
	static RESULT_TYPE Operation(INPUT_TYPE input) {
		if (DUCKDB_UNLIKELY(!Value::IsFinite(input))) {
			if (Value::IsNan(input)) {
				return input;
			}
			throw OutOfRangeException("input value %lf is out of range for numeric function", input);
		}
		return OP::template Operation<INPUT_TYPE, RESULT_TYPE>(input);
	}
};

struct SinOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::sin(input);
	}
};

} // namespace

ScalarFunction SinFun::GetFunction() {
	auto function =
	    NameXArgument(ScalarFunction({}, LogicalType::DOUBLE, nullptr,
	                                 BindIEEEFloatingUnary<NoInfiniteDoubleWrapper<SinOperator>, SinOperator>),
	                  LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// cos
//===--------------------------------------------------------------------===//
namespace {
struct CosOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::cos(input);
	}
};
} // namespace

ScalarFunction CosFun::GetFunction() {
	auto function =
	    NameXArgument(ScalarFunction({}, LogicalType::DOUBLE, nullptr,
	                                 BindIEEEFloatingUnary<NoInfiniteDoubleWrapper<CosOperator>, CosOperator>),
	                  LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// tan
//===--------------------------------------------------------------------===//
namespace {
struct TanOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::tan(input);
	}
};
} // namespace

ScalarFunction TanFun::GetFunction() {
	auto function =
	    NameXArgument(ScalarFunction({}, LogicalType::DOUBLE, nullptr,
	                                 BindIEEEFloatingUnary<NoInfiniteDoubleWrapper<TanOperator>, TanOperator>),
	                  LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// asin
//===--------------------------------------------------------------------===//
namespace {
struct ASinOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < -1 || input > 1) {
			throw InvalidInputException("ASIN is undefined outside [-1,1]");
		}
		return (double)std::asin(input);
	}
};

struct IEEEASinOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::asin(input);
	}
};
} // namespace

ScalarFunction AsinFun::GetFunction() {
	auto function =
	    NameXArgument(ScalarFunction({}, LogicalType::DOUBLE, nullptr,
	                                 BindIEEEFloatingUnary<NoInfiniteDoubleWrapper<ASinOperator>, IEEEASinOperator>),
	                  LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// atan
//===--------------------------------------------------------------------===//
namespace {
struct ATanOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::atan(input);
	}
};
} // namespace

ScalarFunction AtanFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, ATanOperator>),
	    LogicalType::DOUBLE);
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// atan2
//===--------------------------------------------------------------------===//
namespace {
struct ATan2 {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA left, TB right) {
		return (double)std::atan2(left, right);
	}
};
} // namespace

ScalarFunction Atan2Fun::GetFunction() {
	ScalarFunction function({}, LogicalType::DOUBLE, ScalarFunction::BinaryFunction<double, double, double, ATan2>);
	function.GetSignature().AddParameter("y", LogicalType::DOUBLE).AddParameter("x", LogicalType::DOUBLE);
	return function;
}

//===--------------------------------------------------------------------===//
// acos
//===--------------------------------------------------------------------===//
namespace {
struct ACos {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < -1 || input > 1) {
			throw InvalidInputException("ACOS is undefined outside [-1,1]");
		}
		return (double)std::acos(input);
	}
};

struct IEEEACos {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::acos(input);
	}
};
} // namespace

ScalarFunction AcosFun::GetFunction() {
	auto function = NameXArgument(ScalarFunction({}, LogicalType::DOUBLE, nullptr,
	                                             BindIEEEFloatingUnary<NoInfiniteDoubleWrapper<ACos>, IEEEACos>),
	                              LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// cosh
//===--------------------------------------------------------------------===//
namespace {
struct CoshOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::cosh(input);
	}
};
} // namespace

ScalarFunction CoshFun::GetFunction() {
	return NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, CoshOperator>),
	    LogicalType::DOUBLE);
}

//===--------------------------------------------------------------------===//
// acosh
//===--------------------------------------------------------------------===//
namespace {
struct AcoshOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::acosh(input);
	}
};
} // namespace

ScalarFunction AcoshFun::GetFunction() {
	return NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, AcoshOperator>),
	    LogicalType::DOUBLE);
}

//===--------------------------------------------------------------------===//
// sinh
//===--------------------------------------------------------------------===//
namespace {
struct SinhOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::sinh(input);
	}
};
} // namespace

ScalarFunction SinhFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, SinhOperator>),
	    LogicalType::DOUBLE);
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// asinh
//===--------------------------------------------------------------------===//
namespace {
struct AsinhOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::asinh(input);
	}
};
} // namespace

ScalarFunction AsinhFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, AsinhOperator>),
	    LogicalType::DOUBLE);
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// tanh
//===--------------------------------------------------------------------===//
namespace {
struct TanhOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::tanh(input);
	}
};
} // namespace

ScalarFunction TanhFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, TanhOperator>),
	    LogicalType::DOUBLE);
	function.SetUnaryArgProperties(ArgProperties().NonDecreasing());
	return function;
}

//===--------------------------------------------------------------------===//
// atanh
//===--------------------------------------------------------------------===//
namespace {
struct AtanhOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input < -1 || input > 1) {
			throw InvalidInputException("ATANH is undefined outside [-1,1]");
		}
		if (input == 1) {
			return INFINITY;
		}
		if (input == -1) {
			return -INFINITY;
		}
		return (double)std::atanh(input);
	}
};

struct IEEEAtanhOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return (double)std::atanh(input);
	}
};
} // namespace

ScalarFunction AtanhFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<AtanhOperator, IEEEAtanhOperator>),
	    LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// cot
//===--------------------------------------------------------------------===//
namespace {
template <class OP>
struct NoInfiniteNoZeroDoubleWrapper {
	template <class INPUT_TYPE, class RESULT_TYPE>
	static RESULT_TYPE Operation(INPUT_TYPE input) {
		if (DUCKDB_UNLIKELY(!Value::IsFinite(input))) {
			if (Value::IsNan(input)) {
				return input;
			}
			throw OutOfRangeException("input value %lf is out of range for numeric function", input);
		}
		if (DUCKDB_UNLIKELY((double)input == 0.0 || (double)input == -0.0)) {
			throw OutOfRangeException("input value %lf is out of range for numeric function cotangent", input);
		}
		return OP::template Operation<INPUT_TYPE, RESULT_TYPE>(input);
	}
};

struct CotOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return 1.0 / (double)std::tan(input);
	}
};
} // namespace
ScalarFunction CotFun::GetFunction() {
	auto function =
	    NameXArgument(ScalarFunction({}, LogicalType::DOUBLE, nullptr,
	                                 BindIEEEFloatingUnary<NoInfiniteNoZeroDoubleWrapper<CotOperator>, CotOperator>),
	                  LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// gamma
//===--------------------------------------------------------------------===//
namespace {
struct GammaOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input == 0) {
			throw OutOfRangeException("cannot take gamma of zero");
		}
		return std::tgamma(input);
	}
};

struct IEEEGammaOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::tgamma(input);
	}
};
} // namespace

ScalarFunction GammaFun::GetFunction() {
	auto func = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<GammaOperator, IEEEGammaOperator>),
	    LogicalType::DOUBLE);
	func.SetFallible();
	return func;
}

//===--------------------------------------------------------------------===//
// gamma
//===--------------------------------------------------------------------===//
namespace {
struct LogGammaOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		if (input == 0) {
			throw OutOfRangeException("cannot take log gamma of zero");
		}
		return std::lgamma(input);
	}
};

struct IEEELogGammaOperator {
	template <class TA, class TR>
	static inline TR Operation(TA input) {
		return std::lgamma(input);
	}
};
} // namespace

ScalarFunction LogGammaFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, nullptr, BindIEEEFloatingUnary<LogGammaOperator, IEEELogGammaOperator>),
	    LogicalType::DOUBLE);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// factorial(), !
//===--------------------------------------------------------------------===//
namespace {
struct FactorialOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		if (left < 0) {
			throw OutOfRangeException("factorial of a negative number is undefined");
		}
		TR ret = 1;
		for (TA i = 2; i <= left; i++) {
			if (!TryMultiplyOperator::Operation(ret, TR(i), ret)) {
				throw OutOfRangeException("Value out of range");
			}
		}
		return ret;
	}
};
} // namespace

ScalarFunction FactorialOperatorFun::GetFunction() {
	auto function = NameXArgument(
	    ScalarFunction({}, LogicalType::HUGEINT, ScalarFunction::UnaryFunction<int32_t, hugeint_t, FactorialOperator>),
	    LogicalType::INTEGER);
	function.SetFallible();
	return function;
}

//===--------------------------------------------------------------------===//
// even
//===--------------------------------------------------------------------===//
namespace {
struct EvenOperator {
	template <class TA, class TR>
	static inline TR Operation(TA left) {
		double value;
		if (left >= 0) {
			value = std::ceil(left);
		} else {
			value = std::ceil(-left);
			value = -value;
		}
		if (std::floor(value / 2) * 2 != value) {
			if (left >= 0) {
				return value += 1;
			}
			return value -= 1;
		}
		return value;
	}
};
} // namespace

ScalarFunction EvenFun::GetFunction() {
	return NameXArgument(
	    ScalarFunction({}, LogicalType::DOUBLE, ScalarFunction::UnaryFunction<double, double, EvenOperator>),
	    LogicalType::DOUBLE);
}

//===--------------------------------------------------------------------===//
// gcd
//===--------------------------------------------------------------------===//

// should be replaced with std::gcd in a newer C++ standard
namespace {
template <class TA>
TA GreatestCommonDivisor(TA left, TA right) {
	TA a = left;
	TA b = right;

	// This protects the following modulo operations from a corner case,
	// where we would get a runtime error due to an integer overflow.
	if ((left == NumericLimits<TA>::Minimum() && right == -1) ||
	    (left == -1 && right == NumericLimits<TA>::Minimum())) {
		return 1;
	}

	while (true) {
		if (a == 0) {
			return TryAbsOperator::Operation<TA, TA>(b);
		}
		b %= a;

		if (b == 0) {
			return TryAbsOperator::Operation<TA, TA>(a);
		}
		a %= b;
	}
}

struct GreatestCommonDivisorOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA left, TB right) {
		return GreatestCommonDivisor(left, right);
	}
};

} // namespace

ScalarFunctionSet GreatestCommonDivisorFun::GetFunctions() {
	ScalarFunctionSet funcs;
	ScalarFunction bigint_fun({}, LogicalType::BIGINT,
	                          ScalarFunction::BinaryFunction<int64_t, int64_t, int64_t, GreatestCommonDivisorOperator>);
	bigint_fun.GetSignature().AddParameter("x", LogicalType::BIGINT).AddParameter("y", LogicalType::BIGINT);
	funcs.AddFunction(bigint_fun);
	ScalarFunction hugeint_fun(
	    {}, LogicalType::HUGEINT,
	    ScalarFunction::BinaryFunction<hugeint_t, hugeint_t, hugeint_t, GreatestCommonDivisorOperator>);
	hugeint_fun.GetSignature().AddParameter("x", LogicalType::HUGEINT).AddParameter("y", LogicalType::HUGEINT);
	funcs.AddFunction(hugeint_fun);
	// negating the minimum value overflows, so the failure must be reportable
	funcs.SetFallible();
	return funcs;
}

//===--------------------------------------------------------------------===//
// lcm
//===--------------------------------------------------------------------===//
namespace {
// should be replaced with std::lcm in a newer C++ standard
struct LeastCommonMultipleOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA left, TB right) {
		if (left == 0 || right == 0) {
			return 0;
		}
		TR result;
		if (!TryMultiplyOperator::Operation<TA, TB, TR>(left, right / GreatestCommonDivisor(left, right), result)) {
			throw OutOfRangeException("lcm value is out of range");
		}
		return TryAbsOperator::Operation<TR, TR>(result);
	}
};

} // namespace

ScalarFunctionSet LeastCommonMultipleFun::GetFunctions() {
	ScalarFunctionSet funcs;

	ScalarFunction bigint_fun({}, LogicalType::BIGINT,
	                          ScalarFunction::BinaryFunction<int64_t, int64_t, int64_t, LeastCommonMultipleOperator>);
	bigint_fun.GetSignature().AddParameter("x", LogicalType::BIGINT).AddParameter("y", LogicalType::BIGINT);
	funcs.AddFunction(bigint_fun);
	ScalarFunction hugeint_fun(
	    {}, LogicalType::HUGEINT,
	    ScalarFunction::BinaryFunction<hugeint_t, hugeint_t, hugeint_t, LeastCommonMultipleOperator>);
	hugeint_fun.GetSignature().AddParameter("x", LogicalType::HUGEINT).AddParameter("y", LogicalType::HUGEINT);
	funcs.AddFunction(hugeint_fun);
	funcs.SetFallible();
	return funcs;
}

//===--------------------------------------------------------------------===//
// binom(), C()
//===--------------------------------------------------------------------===//
namespace {
struct BinomOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA left, TB right) {
		if (left < 0 || right < 0) {
			throw OutOfRangeException("binom with negative input is undefined");
		}
		if (left < right) {
			return 0;
		}
		TR ret = 1;
		TA n = left;
		TA k = std::min(right, left - right);
		for (TA i = 1; i <= k; i++) {
			TR numerator = TR(n - k + i);
			TR denominator = TR(i);

			auto divisor = GreatestCommonDivisor(numerator, denominator);
			numerator /= divisor;
			denominator /= divisor;

			divisor = GreatestCommonDivisor(ret, denominator);
			ret /= divisor;
			denominator /= divisor;

			// After canceling common factors, the denominator should equal 1.
			D_ASSERT(denominator == 1);

			if (!TryMultiplyOperator::Operation(ret, numerator, ret)) {
				throw OutOfRangeException("Value out of range");
			}
		}
		return ret;
	}
};
} // namespace

ScalarFunction BinomFun::GetFunction() {
	ScalarFunction function({}, LogicalType::HUGEINT,
	                        ScalarFunction::BinaryFunction<int32_t, int32_t, hugeint_t, BinomOperator>);
	function.GetSignature().AddParameter("n", LogicalType::INTEGER).AddParameter("k", LogicalType::INTEGER);
	function.SetFallible();
	return function;
}

} // namespace duckdb
