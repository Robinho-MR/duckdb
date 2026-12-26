#include "core_functions_v2.hpp"

#include "duckdb_v2.h"

namespace duckdb {

namespace {

void LoadFunctions(cxx::Extension &extension, cxx::Context &context) {
	core_functions_v2::RegisterListLambdaFunctions(extension, context.GetFactory());
	core_functions_v2::RegisterListAggregateFunctions(extension, context.GetFactory());
	core_functions_v2::RegisterListDistinctFunctions(extension, context.GetFactory());
	core_functions_v2::RegisterStartsWithFunctions(extension, context.GetFactory());
	core_functions_v2::RegisterHistogramExactFunctions(extension, context.GetFactory());
	core_functions_v2::RegisterHistogramFunctions(extension, context.GetFactory());
	core_functions_v2::RegisterModeFunctions(extension, context.GetFactory());
}

} // namespace

//! The entrypoint of the functions written against the stable C++ API, which the extension's Load runs as a
//! statically linked V2 extension
void CoreFunctionsV2Entry(::duckdb_v2_extension_input *input) {
	cxx::detail::RunExtensionEntry(LoadFunctions, input->extension, input->context, input->err);
}

} // namespace duckdb
