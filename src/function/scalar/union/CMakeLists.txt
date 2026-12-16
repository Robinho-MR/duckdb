add_library_unity(duckdb_func_scalar_union OBJECT union_extract.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_scalar_union>
    PARENT_SCOPE)
