//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/capi_v2/capi_v2_window_internal.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/function/aggregate_function.hpp"

namespace duckdb::capiv2 {

//! The cursors one state reads a window partition through, and the states of an aggregate's window callbacks. The
//! engine creates one more per partition, which holds the shared state the window init callback sets.
class CV2WindowState final : public FunctionLocalState {
public:
	//! One cursor per argument: a scan over the partition and the chunk it last read
	struct Cursor {
		ColumnDataScanState scan;
		DataChunk page;
		bool loaded = false;
	};

	//! Set by the window callbacks, or by the window init callback for the partition's state
	unique_ptr<CV2UserData> local;
	unique_ptr<CV2UserData> shared;
	//! The frames of the current window call, `frames_per_row` per row
	vector<duckdb_v2_window_frame> frames;

	auto GetCursor(const WindowPartitionInput &partition, idx_t arg_index) -> Cursor & {
		D_ASSERT(partition.inputs);
		if (partition.inputs != collection.get()) {
			cursors.clear();
			collection = partition.inputs;
		}
		if (cursors.size() <= arg_index) {
			cursors.resize(partition.column_ids.size());
		}
		auto &cursor = cursors[arg_index];
		if (!cursor) {
			cursor = make_uniq<Cursor>();
			collection->InitializeScan(cursor->scan, {partition.column_ids[arg_index]});
			collection->InitializeScanChunk(cursor->scan, cursor->page);
		}
		return *cursor;
	}

private:
	optional_ptr<const ColumnDataCollection> collection;
	vector<unique_ptr<Cursor>> cursors;
};

//! A partition as the window callbacks see it: the engine's input, read through the cursors of one state
class CV2WindowPartition {
public:
	CV2WindowPartition(const WindowPartitionInput &input, CV2WindowState &state) : input(input), state(state) {
	}

	const WindowPartitionInput &input;
	CV2WindowState &state;
};

inline auto Convert(duckdb_v2_window_partition_handle partition) -> CV2WindowPartition * {
	return reinterpret_cast<CV2WindowPartition *>(partition);
}
inline auto Convert(CV2WindowPartition *partition) -> duckdb_v2_window_partition_handle {
	return reinterpret_cast<duckdb_v2_window_partition_handle>(partition);
}

} // namespace duckdb::capiv2
