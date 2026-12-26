add_library_unity(duckdb_func_scalar_debug OBJECT index_key.cpp vector_type.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_scalar_debug>
    PARENT_SCOPE)
