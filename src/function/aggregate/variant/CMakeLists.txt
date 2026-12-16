add_library_unity(duckdb_func_aggr_variant OBJECT variant_group_object.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_aggr_variant>
    PARENT_SCOPE)
