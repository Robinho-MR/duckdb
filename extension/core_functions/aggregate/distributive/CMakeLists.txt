add_library_unity(
  duckdb_core_functions_distributive
  OBJECT
  approx_count.cpp
  arg_min_max.cpp
  bitagg.cpp
  bitstring_agg.cpp
  bool.cpp
  kahan_sum.cpp
  kurtosis.cpp
  product.cpp
  skew.cpp
  string_agg.cpp)
set(CORE_FUNCTION_FILES
    ${CORE_FUNCTION_FILES} $<TARGET_OBJECTS:duckdb_core_functions_distributive>
    PARENT_SCOPE)
