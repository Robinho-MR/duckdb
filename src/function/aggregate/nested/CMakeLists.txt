add_library_unity(duckdb_func_aggr_nested OBJECT binned_histogram.cpp
                  histogram.cpp list.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_nested>
    PARENT_SCOPE)
