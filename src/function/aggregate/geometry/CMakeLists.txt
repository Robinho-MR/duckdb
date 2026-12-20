add_library_unity(duckdb_aggr_geometry OBJECT geometry_stats.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_aggr_geometry>
    PARENT_SCOPE)
