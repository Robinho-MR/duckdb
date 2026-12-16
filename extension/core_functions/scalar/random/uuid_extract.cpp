#include "core_functions/scalar/random_functions.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/types/timestamp.hpp"

namespace duckdb {

namespace {

uint8_t ExtractUuidVersion(const hugeint_t &input) {
	// The version is stored in the high nibble of the 7th byte.
	return static_cast<uint8_t>((input.upper >> 12) & 0xf);
}

struct ExtractVersionUuidOperator {
	template <typename INPUT_TYPE, typename RESULT_TYPE>
	static RESULT_TYPE Operation(INPUT_TYPE input) {
		return ExtractUuidVersion(input);
	}
};

struct ExtractTimestampUuidOperator {
	template <typename INPUT_TYPE, typename RESULT_TYPE>
	static RESULT_TYPE Operation(INPUT_TYPE input) {
		// Validate whether the given UUID is v7.
		const uint8_t version = ExtractUuidVersion(input);
		if (version != 7) {
			throw InvalidInputException("Given UUID is with version %u, not version 7.", version);
		}

		// UUID v7 begins with a 48 bit big-endian Unix Epoch timestamp with millisecond granularity.
		int64_t upper = input.upper;
		// flip the top byte
		upper ^= NumericLimits<int64_t>::Minimum();
		int64_t unix_ts_milli = upper;
		unix_ts_milli = unix_ts_milli >> 16;

		static constexpr int64_t kMilliToMicro = 1000;
		const int64_t unix_ts_ms = kMilliToMicro * unix_ts_milli;
		return timestamp_t {unix_ts_ms};
	}
};

template <typename INPUT, typename OP>
void ExtractVersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	D_ASSERT(args.ColumnCount() == 1);
	const auto &input = args.data[0];
	UnaryExecutor::Execute<INPUT, uint32_t, OP>(input, result);
}

template <typename INPUT, typename OP>
void ExtractTimestampFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	D_ASSERT(args.ColumnCount() == 1);
	const auto &input = args.data[0];
	UnaryExecutor::Execute<INPUT, timestamp_t, OP>(input, result);
}

} // namespace

ScalarFunction UUIDExtractVersionFun::GetFunction() {
	ScalarFunction function({}, LogicalType::UINTEGER, ExtractVersionFunction<hugeint_t, ExtractVersionUuidOperator>);
	function.GetSignature().AddParameter("uuid", LogicalType::UUID);
	return function;
}

ScalarFunction UUIDExtractTimestampFun::GetFunction() {
	ScalarFunction function({}, LogicalType::TIMESTAMP_TZ,
	                        ExtractTimestampFunction<hugeint_t, ExtractTimestampUuidOperator>);
	function.GetSignature().AddParameter("uuid", LogicalType::UUID);
	// throws if the UUID is not a version 7 UUID
	function.SetFallible();
	return function;
}

} // namespace duckdb
