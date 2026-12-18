add_library_unity(
  duckdb_func_aggr_holistic
  OBJECT
  approx_top_k.cpp
  mode.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_holistic>
    PARENT_SCOPE)
