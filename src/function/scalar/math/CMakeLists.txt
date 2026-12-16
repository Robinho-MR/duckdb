add_library_unity(duckdb_func_scalar_math OBJECT numeric_rounding.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_scalar_math>
    PARENT_SCOPE)
