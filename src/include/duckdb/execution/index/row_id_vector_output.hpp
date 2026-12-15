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

//! Stores Row IDs in an unsafe_vector, deduplicating them when the capacity is reached.
class RowIdVectorOutput {
public:
	explicit RowIdVectorOutput(idx_t capacity);

	bool TryAdd(row_t row_id);
	template <class KEY>
	void SetKey(const KEY &, const idx_t) {
		// No-op: we don't need keys for row ID output.
	}

	//! Set whether incoming row IDs may contain duplicates; stays enabled once rows have been collected.
	void SetMayHaveDuplicates(bool may_have_duplicates_p) {
		may_have_duplicates = may_have_duplicates_p || !row_ids.empty();
	}

	//! The Row IDs collected so far, unordered and possibly repeated.
	const unsafe_vector<row_t> &Rows() const {
		return row_ids;
	}

private:
	void Normalize();

private:
	unsafe_vector<row_t> row_ids;
	const idx_t capacity;
	bool strictly_increasing = true;
	bool may_have_duplicates = true;
};

} // namespace duckdb
