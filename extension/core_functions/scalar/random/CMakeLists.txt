add_library_unity(duckdb_core_functions_random OBJECT uuid_extract.cpp)
set(CORE_FUNCTION_FILES
    ${CORE_FUNCTION_FILES} $<TARGET_OBJECTS:duckdb_core_functions_random>
    PARENT_SCOPE)
