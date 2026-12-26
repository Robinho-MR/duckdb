add_library_unity(duckdb_func_scalar_blob OBJECT encode.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_scalar_blob>
    PARENT_SCOPE)
