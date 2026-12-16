//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/table_column.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/unordered_map.hpp"

namespace duckdb {

//! The role a column of a scan plays. Every column a scan can produce is part of the same list - the kind annotates
//! the ones that are not regular columns of the data source.
enum class ColumnKind : uint8_t {
	//! A column of the data source: part of the schema, and expanded by SELECT *
	REGULAR,
	//! A column that is not part of the schema: it can only be referenced by name, and is not expanded by SELECT *
	VIRTUAL,
	//! The row identifier of a row, used by UPDATE/DELETE/MERGE (a virtual column that is referenced by name)
	ROW_ID,
	//! The dense row number of a row in the scan. Not referenced by users: it is introduced by the optimizer
	ROW_NUMBER,
	//! A placeholder for a column that is not read. Scanned when only the number of rows is of interest (e.g. COUNT(*))
	EMPTY
};

//! Whether a column of this kind is not part of the schema of the data source
inline bool IsVirtualColumnKind(ColumnKind kind) {
	return kind != ColumnKind::REGULAR;
}

//! Whether a user can reference a column of this kind in a query
inline bool IsUserVisibleColumnKind(ColumnKind kind) {
	return kind == ColumnKind::REGULAR || kind == ColumnKind::VIRTUAL || kind == ColumnKind::ROW_ID;
}

struct TableColumn {
	TableColumn() = default;
	TableColumn(Identifier name_p, LogicalType type_p, ColumnKind kind_p = ColumnKind::REGULAR)
	    : name(std::move(name_p)), type(std::move(type_p)), kind(kind_p) {
	}

	Identifier name;
	LogicalType type;
	ColumnKind kind = ColumnKind::REGULAR;

	void Serialize(Serializer &serializer) const;
	static TableColumn Deserialize(Deserializer &deserializer);
};

//! The virtual columns of a multi-file reader, keyed by reader-defined virtual column id (not by column position)
using virtual_column_map_t = unordered_map<column_t, TableColumn>;

} // namespace duckdb
