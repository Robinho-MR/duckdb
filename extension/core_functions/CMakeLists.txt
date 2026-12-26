cmake_minimum_required(VERSION 3.5...3.29)

project(CoreFunctionsExtension)

# Before any subdirectory or target, which would otherwise inherit the
# directory-wide definition
set_extension_version_sources(core_functions core_functions_extension.cpp)

include_directories(include)
add_subdirectory(aggregate)
add_subdirectory(scalar)

# The functions written against the stable C++ API (tools/cpp/duckdb_cpp.hpp),
# which include nothing of the engine. Both flavors bind DuckDB's symbols at
# link time, as the rest of the extension does, so they link the static flavor
# of the C++ API.
add_library(
  core_functions_v2 OBJECT
  core_functions_v2.cpp
  value_key.cpp
  aggregate/holistic/mode.cpp
  aggregate/nested/histogram.cpp
  aggregate/nested/histogram_exact.cpp
  scalar/list/list_aggregate.cpp
  scalar/list/list_distinct.cpp
  scalar/list/list_lambdas.cpp
  scalar/string/starts_with.cpp)
target_include_directories(core_functions_v2
                           PRIVATE ${DUCKDB_MODULE_BASE_DIR}/tools/cpp)

set(CORE_FUNCTION_FILES ${CORE_FUNCTION_FILES} core_functions_extension.cpp
                        function_list.cpp $<TARGET_OBJECTS:core_functions_v2>)

build_extension_library(core_functions ${CORE_FUNCTION_FILES})
target_link_libraries(core_functions_extension duckdb_cpp_api)
target_link_libraries(core_functions_loadable_extension duckdb_skiplistlib
                      duckdb_cpp_api)

install(
  TARGETS core_functions_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
