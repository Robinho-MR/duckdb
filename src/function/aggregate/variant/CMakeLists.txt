add_library_unity(duckdb_aggr_variant OBJECT variant_shredding_type.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_aggr_variant>
    PARENT_SCOPE)
