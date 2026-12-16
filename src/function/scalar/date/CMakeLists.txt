add_library_unity(duckdb_func_date OBJECT age.cpp current.cpp strftime.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_func_date>
    PARENT_SCOPE)
