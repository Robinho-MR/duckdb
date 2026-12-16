#include "core_functions/scalar/generic_functions.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {

namespace {

void VersionFunction(DataChunk &input, ExpressionState &state, Vector &result) {
	auto val = Value(DuckDB::LibraryVersion());
	result.Reference(val, count_t(input.size()));
}
} // namespace

ScalarFunction VersionFun::GetFunction() {
	return ScalarFunction({}, LogicalType::VARCHAR, VersionFunction);
}

} // namespace duckdb
