//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/parquet_field_id.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/parquet_write_common.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

struct FieldID;

//! The field ids of the columns or of the fields of a nested column, by case-insensitive name
struct ChildFieldIDs {
	ChildFieldIDs();
	ChildFieldIDs(const ChildFieldIDs &other);
	ChildFieldIDs &operator=(const ChildFieldIDs &other);

	std::map<string, FieldID> ids;

	optional_ptr<const FieldID> Find(const string &name) const;
};

struct FieldID {
public:
	static constexpr const char *DUCKDB_FIELD_ID = "__duckdb_field_id";
	FieldID();
	explicit FieldID(int32_t field_id);
	bool set;
	int32_t field_id;
	ChildFieldIDs child_field_ids;

public:
	static void GenerateFieldIDs(Factory &factory, ChildFieldIDs &field_ids, idx_t &field_id,
	                             const vector<string> &names, const vector<LogicalType> &sql_types);
	static void GetFieldIDs(Context &context, const Value &field_ids_value, ChildFieldIDs &field_ids,
	                        unordered_set<uint32_t> &unique_field_ids,
	                        const vector<pair<string, LogicalType>> &name_to_type);
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
