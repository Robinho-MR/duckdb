add_library_unity(
  duckdb_func_aggr_regression
  OBJECT
  regr_avg.cpp
  regr_count.cpp
  regr_intercept.cpp
  regr_r2.cpp
  regr_slope.cpp
  regr_sxx_syy.cpp
  regr_sxy.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_regression>
    PARENT_SCOPE)
