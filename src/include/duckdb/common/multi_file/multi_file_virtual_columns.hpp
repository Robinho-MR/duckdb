//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/multi_file/multi_file_virtual_columns.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/map.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/table_column.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

//! The virtual columns a file reader can produce. Readers and extensions define further virtual columns from
//! CUSTOM_START on. This identifies what a virtual column means to the readers - the columns of a scan, virtual
//! columns included, are identified by their position
enum class MultiFileVirtualColumn : idx_t {
	FILENAME,
	FILE_ROW_NUMBER,
	FILE_INDEX,
	ROW_ID,
	ROW_NUMBER,
	EMPTY,
	CUSTOM_START
};

//! A custom virtual column of a reader, by its number
constexpr MultiFileVirtualColumn CustomVirtualColumn(idx_t index) {
	return static_cast<MultiFileVirtualColumn>(static_cast<idx_t>(MultiFileVirtualColumn::CUSTOM_START) + index);
}

//! The virtual columns a reader can produce, in the order they are emitted
using virtual_column_map_t = map<MultiFileVirtualColumn, TableColumn>;

//! The virtual columns of a multi-file scan: the columns that follow the regular columns of the scan
struct MultiFileVirtualColumns {
public:
	//! The position of the first virtual column in the columns of the scan
	idx_t first_position = DConstants::INVALID_INDEX;
	//! The virtual columns, in the order of their positions
	vector<MultiFileVirtualColumn> ids;
	vector<TableColumn> columns;

public:
	void Set(idx_t first_position_p, const virtual_column_map_t &map) {
		first_position = first_position_p;
		ids.clear();
		columns.clear();
		for (auto &entry : map) {
			ids.push_back(entry.first);
			columns.push_back(entry.second);
		}
	}
	bool IsVirtual(idx_t position) const {
		return position >= first_position && position - first_position < ids.size();
	}
	MultiFileVirtualColumn GetId(idx_t position) const {
		D_ASSERT(IsVirtual(position));
		return ids[position - first_position];
	}
	const TableColumn &GetColumn(idx_t position) const {
		D_ASSERT(IsVirtual(position));
		return columns[position - first_position];
	}
	optional_idx FindPosition(MultiFileVirtualColumn id) const {
		for (idx_t i = 0; i < ids.size(); i++) {
			if (ids[i] == id) {
				return first_position + i;
			}
		}
		return optional_idx();
	}
	idx_t GetPosition(MultiFileVirtualColumn id) const {
		auto position = FindPosition(id);
		if (!position.IsValid()) {
			throw InternalException("The virtual column is not a column of this scan");
		}
		return position.GetIndex();
	}
	bool Contains(MultiFileVirtualColumn id) const {
		return FindPosition(id).IsValid();
	}
};

} // namespace duckdb
