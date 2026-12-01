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

enum class SQLLintLevel : uint8_t { DEFAULT = 0, OFF = 1, ON = 2 };

} // namespace duckdb
