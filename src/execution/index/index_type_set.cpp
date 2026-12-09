#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/execution/index/art/art.hpp"

namespace duckdb {

IndexTypeSet::IndexTypeSet() {
	// Register the ART index type by default
	auto art = ART::GetARTIndexType();
	art.internal = true;
	RegisterIndexType(art);
}

optional_ptr<IndexType> IndexTypeSet::FindByName(const string &name) {
	lock_guard<mutex> g(lock);
	auto entry = functions.find(Identifier(name));
	if (entry == functions.end()) {
		return nullptr;
	}
	return &entry->second;
}

void IndexTypeSet::RegisterIndexType(const IndexType &index_type) {
	lock_guard<mutex> g(lock);
	if (functions.find(Identifier(index_type.name)) != functions.end()) {
		throw CatalogException("Index type with name \"%s\" already exists!", index_type.name.c_str());
	}
	if (index_type.create_constraint_instance && constraint_index_type) {
		throw CatalogException("Cannot register index type \"%s\": index type \"%s\" already backs constraints",
		                       index_type.name, constraint_index_type->name);
	}
	auto &entry = functions[Identifier(index_type.name)];
	entry = index_type;
	if (entry.create_constraint_instance) {
		constraint_index_type = &entry;
	}
}

optional_ptr<IndexType> IndexTypeSet::GetConstraintIndexType() {
	lock_guard<mutex> g(lock);
	return constraint_index_type;
}

IndexType &IndexTypeSet::GetConstraintIndexTypeOrThrow() {
	auto result = GetConstraintIndexType();
	if (!result) {
		throw CatalogException("PRIMARY KEY, UNIQUE and FOREIGN KEY constraints require an index type that "
		                       "supports constraints, but none is registered");
	}
	return *result;
}

vector<RegisteredIndexType> IndexTypeSet::GetIndexTypes() {
	lock_guard<mutex> g(lock);
	vector<RegisteredIndexType> result;
	for (auto &entry : functions) {
		result.push_back(RegisteredIndexType {entry.second.name, entry.second.extension_name, entry.second.internal});
	}
	return result;
}

} // namespace duckdb
