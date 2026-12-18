add_library_unity(
  duckdb_aggr_distr
  OBJECT
  approx_count.cpp
  arg_min_max.cpp
  bitagg.cpp
  bitstring_agg.cpp
  count.cpp
  decimal_avg.cpp
  first_last_any.cpp
  minmax.cpp
  string_agg.cpp
  sum.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_aggr_distr>
    PARENT_SCOPE)
