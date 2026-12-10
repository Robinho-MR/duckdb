//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/index/index_type_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/optional_ptr.hpp"

namespace duckdb {

struct RegisteredIndexType {
	string name;
	//! Extension that registered the index type through its loader, else empty
	string extension_name;
	//! True for the index types DuckDB provides (ART)
	bool internal;
};

class IndexTypeSet {
	mutex lock;
	identifier_tree_t<IndexType> functions;
	//! The index type backing PRIMARY KEY, UNIQUE and FOREIGN KEY constraints
	optional_ptr<IndexType> constraint_index_type;

public:
	IndexTypeSet();
	DUCKDB_API optional_ptr<IndexType> FindByName(const string &name);
	//! Registers an index type (CREATE INDEX ... USING name). ExtensionLoader::RegisterIndexType sets the type's
	//! extension_name before calling this, attributing the type to that extension.
	DUCKDB_API void RegisterIndexType(const IndexType &index_type);
	//! All registered index types (CREATE INDEX ... USING name) with the extension that registered them
	DUCKDB_API vector<RegisteredIndexType> GetIndexTypes();
	//! The index type backing PRIMARY KEY, UNIQUE and FOREIGN KEY constraints, if one is registered
	DUCKDB_API optional_ptr<IndexType> GetConstraintIndexType();
	//! Like GetConstraintIndexType, but throws if no index type supports constraints
	DUCKDB_API IndexType &GetConstraintIndexTypeOrThrow();
};

} // namespace duckdb
