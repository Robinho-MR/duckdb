add_library_unity(duckdb_func_aggr_algebraic OBJECT avg.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_algebraic>
    PARENT_SCOPE)
