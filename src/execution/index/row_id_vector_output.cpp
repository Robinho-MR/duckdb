#include "duckdb/execution/index/row_id_vector_output.hpp"

#include <algorithm>

namespace duckdb {

RowIdVectorOutput::RowIdVectorOutput(const idx_t capacity_p) : capacity(capacity_p) {
}

bool RowIdVectorOutput::TryAdd(const row_t row_id) {
	D_ASSERT(row_ids.size() <= capacity);
	if (row_ids.size() >= capacity) {
		Normalize();
		if (row_ids.size() >= capacity) {
			return false;
		}
	}
	row_ids.push_back(row_id);
	return true;
}

void RowIdVectorOutput::Reset() {
	row_ids.clear();
}

void RowIdVectorOutput::Normalize() {
	if (row_ids.size() <= 1) {
		return;
	}
	std::sort(row_ids.begin(), row_ids.end());
	row_ids.erase(std::unique(row_ids.begin(), row_ids.end()), row_ids.end());
}

unsafe_vector<row_t> RowIdVectorOutput::TakeRows() {
	Normalize();
	return std::move(row_ids);
}

} // namespace duckdb
