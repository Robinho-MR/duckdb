#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/alter_aggregate_function_info.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"

namespace duckdb {

AggregateFunctionCatalogEntry::AggregateFunctionCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema,
                                                             CreateAggregateFunctionInfo &info)
    : FunctionEntry(CatalogType::AGGREGATE_FUNCTION_ENTRY, catalog, schema, info), functions(info.functions) {
	functions.ApplyToFunctions(
	    [&](AggregateFunction &function) { function.SetQualifiedName(schema.GetQualifiedName(name)); });
}

unique_ptr<CatalogEntry> AggregateFunctionCatalogEntry::AlterEntry(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_AGGREGATE_FUNCTION) {
		throw InternalException("Attempting to alter AggregateFunctionCatalogEntry with unsupported alter type");
	}
	auto &function_info = info.Cast<AlterAggregateFunctionInfo>();
	if (function_info.alter_aggregate_function_type != AlterAggregateFunctionType::ADD_FUNCTION_OVERLOADS) {
		throw InternalException(
		    "Attempting to alter AggregateFunctionCatalogEntry with unsupported alter aggregate function type");
	}
	auto &add_overloads = function_info.Cast<AddAggregateFunctionOverloadInfo>();

	AggregateFunctionSet new_set = functions;
	if (!new_set.MergeFunctionSet(add_overloads.new_overloads->functions)) {
		throw BinderException("Failed to add new function overloads to function %s: function overload already exists",
		                      name);
	}
	CreateAggregateFunctionInfo new_info(std::move(new_set));
	new_info.internal = internal;
	new_info.descriptions = descriptions;
	new_info.descriptions.insert(new_info.descriptions.end(), add_overloads.new_overloads->descriptions.begin(),
	                             add_overloads.new_overloads->descriptions.end());
	return make_uniq<AggregateFunctionCatalogEntry>(catalog, schema, new_info);
}

} // namespace duckdb
