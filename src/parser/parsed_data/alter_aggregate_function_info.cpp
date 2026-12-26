#include "duckdb/parser/parsed_data/alter_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// AlterAggregateFunctionInfo
//===--------------------------------------------------------------------===//
AlterAggregateFunctionInfo::AlterAggregateFunctionInfo(AlterAggregateFunctionType type, const AlterEntryData &data)
    : AlterInfo(AlterType::ALTER_AGGREGATE_FUNCTION, data.GetQualifiedName(), data.if_not_found),
      alter_aggregate_function_type(type) {
}
AlterAggregateFunctionInfo::~AlterAggregateFunctionInfo() {
}

CatalogType AlterAggregateFunctionInfo::GetCatalogType() const {
	return CatalogType::AGGREGATE_FUNCTION_ENTRY;
}

//===--------------------------------------------------------------------===//
// AddAggregateFunctionOverloadInfo
//===--------------------------------------------------------------------===//
AddAggregateFunctionOverloadInfo::AddAggregateFunctionOverloadInfo(
    const AlterEntryData &data, unique_ptr<CreateAggregateFunctionInfo> new_overloads_p)
    : AlterAggregateFunctionInfo(AlterAggregateFunctionType::ADD_FUNCTION_OVERLOADS, data),
      new_overloads(std::move(new_overloads_p)) {
	this->allow_internal = true;
}

AddAggregateFunctionOverloadInfo::~AddAggregateFunctionOverloadInfo() {
}

unique_ptr<AlterInfo> AddAggregateFunctionOverloadInfo::Copy() const {
	return make_uniq_base<AlterInfo, AddAggregateFunctionOverloadInfo>(
	    GetAlterEntryData(), unique_ptr_cast<CreateInfo, CreateAggregateFunctionInfo>(new_overloads->Copy()));
}

string AddAggregateFunctionOverloadInfo::ToString() const {
	throw NotImplementedException("NOT PARSABLE CURRENTLY");
}

} // namespace duckdb
