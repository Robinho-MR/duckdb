add_library_unity(duckdb_func_aggr_algebraic OBJECT avg.cpp corr.cpp covar.cpp
                  stddev.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_algebraic>
    PARENT_SCOPE)
