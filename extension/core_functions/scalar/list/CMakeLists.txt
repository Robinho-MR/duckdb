add_library_unity(
  duckdb_core_functions_list
  OBJECT
  array_slice.cpp
  flatten.cpp
  list_distance.cpp
  list_has_any_or_all.cpp
  list_sort.cpp
  list_value.cpp
  range.cpp)
set(CORE_FUNCTION_FILES
    ${CORE_FUNCTION_FILES} $<TARGET_OBJECTS:duckdb_core_functions_list>
    PARENT_SCOPE)
