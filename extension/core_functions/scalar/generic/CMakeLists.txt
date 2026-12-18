add_library_unity(
  duckdb_core_functions_generic
  OBJECT
  binning.cpp
  least.cpp
  make_type.cpp
  replace_type.cpp
  stats.cpp
  version.cpp)
set(CORE_FUNCTION_FILES
    ${CORE_FUNCTION_FILES} $<TARGET_OBJECTS:duckdb_core_functions_generic>
    PARENT_SCOPE)
