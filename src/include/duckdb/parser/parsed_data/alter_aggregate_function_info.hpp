//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/parsed_data/alter_aggregate_function_info.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/parsed_data/alter_info.hpp"

namespace duckdb {
struct CreateAggregateFunctionInfo;

//===--------------------------------------------------------------------===//
// Alter Aggregate Function
//===--------------------------------------------------------------------===//
enum class AlterAggregateFunctionType : uint8_t { INVALID = 0, ADD_FUNCTION_OVERLOADS = 1 };

struct AlterAggregateFunctionInfo : public AlterInfo {
	AlterAggregateFunctionInfo(AlterAggregateFunctionType type, const AlterEntryData &data);
	~AlterAggregateFunctionInfo() override;

	AlterAggregateFunctionType alter_aggregate_function_type;

public:
	CatalogType GetCatalogType() const override;
};

//===--------------------------------------------------------------------===//
// AddAggregateFunctionOverloadInfo
//===--------------------------------------------------------------------===//
struct AddAggregateFunctionOverloadInfo : public AlterAggregateFunctionInfo {
	AddAggregateFunctionOverloadInfo(const AlterEntryData &data, unique_ptr<CreateAggregateFunctionInfo> new_overloads);
	~AddAggregateFunctionOverloadInfo() override;

	unique_ptr<CreateAggregateFunctionInfo> new_overloads;

public:
	unique_ptr<AlterInfo> Copy() const override;
	string ToString() const override;
};

} // namespace duckdb
