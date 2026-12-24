#pragma once

// The vector the Thrift code is built with: DuckDB's own, or std::vector for code that is built without the engine's
// headers (DUCKDB_PARQUET_THRIFT_STANDALONE, the parquet extension on the stable C++ API)
#ifdef DUCKDB_PARQUET_THRIFT_STANDALONE
#include <vector>
#else
#include "duckdb/common/vector.hpp"
#endif
