add_library_unity(
  duckdb_func_aggr_holistic
  OBJECT
  approx_top_k.cpp
  approximate_quantile.cpp
  lttb.cpp
  mad.cpp
  mode.cpp
  quantile.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_holistic>
    PARENT_SCOPE)
