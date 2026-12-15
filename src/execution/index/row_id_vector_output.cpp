#include "duckdb/execution/index/row_id_vector_output.hpp"

#include <algorithm>

namespace duckdb {

RowIdVectorOutput::RowIdVectorOutput(const idx_t capacity_p) : capacity(capacity_p) {
}

bool RowIdVectorOutput::TryAdd(const row_t row_id) {
	D_ASSERT(row_ids.size() <= capacity);
	if (row_ids.size() >= capacity) {
		if (!may_have_duplicates || strictly_increasing) {
			return false;
		}
		Normalize();
		if (row_ids.size() >= capacity) {
			return false;
		}
	}
	if (strictly_increasing && !row_ids.empty() && row_id <= row_ids.back()) {
		strictly_increasing = false;
	}
	row_ids.push_back(row_id);
	return true;
}

void RowIdVectorOutput::Normalize() {
	if (strictly_increasing) {
		return;
	}
	if (row_ids.size() > 1) {
		std::sort(row_ids.begin(), row_ids.end());
		if (may_have_duplicates) {
			row_ids.erase(std::unique(row_ids.begin(), row_ids.end()), row_ids.end());
		} else {
			D_ASSERT(std::adjacent_find(row_ids.begin(), row_ids.end()) == row_ids.end());
		}
	}
	strictly_increasing = true;
}

} // namespace duckdb
