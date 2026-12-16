add_subdirectory(variant)
add_subdirectory(regression)
add_subdirectory(nested)
add_subdirectory(holistic)
add_subdirectory(algebraic)
add_subdirectory(distributive)

add_library_unity(duckdb_func_aggr OBJECT bignum_aggregates.cpp
                  sorted_aggregate_function.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr>
    PARENT_SCOPE)
