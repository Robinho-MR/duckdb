add_library_unity(
  duckdb_core_functions_date
  OBJECT
  date_diff.cpp
  date_part.cpp
  date_sub.cpp
  date_trunc.cpp
  epoch.cpp
  make_date.cpp
  time_bucket.cpp
  to_interval.cpp)
set(CORE_FUNCTION_FILES
    ${CORE_FUNCTION_FILES} $<TARGET_OBJECTS:duckdb_core_functions_date>
    PARENT_SCOPE)
