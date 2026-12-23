add_library_unity(duckdb_core_functions_algebraic OBJECT avg.cpp corr.cpp stddev.cpp
                  favg.cpp covar.cpp)
set(CORE_FUNCTION_FILES
    ${CORE_FUNCTION_FILES} $<TARGET_OBJECTS:duckdb_core_functions_algebraic>
    PARENT_SCOPE)
