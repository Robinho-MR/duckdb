//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/index/row_id_vector_output.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

//! Stores Row IDs in an unsafe_vector with sorting and deduplication.
class RowIdVectorOutput {
public:
	explicit RowIdVectorOutput(idx_t capacity);

	bool TryAdd(row_t row_id);
	template <class KEY>
	void SetKey(const KEY &, const idx_t) {
		// No-op: we don't need keys for row ID output.
	}

	//! Clear all collection state while retaining reusable vector storage.
	void Reset();
	//! Normalize and transfer ownership of the contiguous Row IDs.
	unsafe_vector<row_t> TakeRows();

private:
	void Normalize();

private:
	unsafe_vector<row_t> row_ids;
	const idx_t capacity;
};

} // namespace duckdb
