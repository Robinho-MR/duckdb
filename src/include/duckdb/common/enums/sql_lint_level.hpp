//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/enums/sql_lint_level.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>

namespace duckdb {

enum class SQLLintLevel : uint8_t { OFF = 0, ON = 1 };

} // namespace duckdb
