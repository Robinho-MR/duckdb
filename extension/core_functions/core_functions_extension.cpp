#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/capi_v2/extension_load_v2.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "core_functions_extension.hpp"
#include "core_functions/function_list.hpp"

namespace duckdb {

//! Defined in core_functions_v2.cpp, which includes nothing of the engine
void CoreFunctionsV2Entry(::duckdb_v2_extension_input *input);

static void LoadInternal(ExtensionLoader &loader) {
	FunctionList::RegisterExtensionFunctions(loader, CoreFunctionList::GetFunctionList());
	// the functions written against the stable C++ API load as a statically linked V2 extension of the same name
	ExtensionInitResult init_result;
	init_result.filename = "core_functions";
	init_result.filebase = "core_functions";
	init_result.abi_type = ExtensionABIType::C_STRUCT_UNSTABLE;
	init_result.lib_hdl = nullptr;
	loader.GetDatabaseInstance().InvokeExtensionEntrypointV2(init_result, "core_functions", CoreFunctionsV2Entry,
	                                                         nullptr, /* statically_linked */ true);
}

// LCOV_EXCL_START
void CoreFunctionsExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string CoreFunctionsExtension::Name() {
	return "core_functions";
}

std::string CoreFunctionsExtension::Version() const {
#ifdef EXT_VERSION_CORE_FUNCTIONS
	return EXT_VERSION_CORE_FUNCTIONS;
#else
	return "";
#endif
}
// LCOV_EXCL_STOP

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(core_functions, loader) {
	duckdb::LoadInternal(loader);
}
}
