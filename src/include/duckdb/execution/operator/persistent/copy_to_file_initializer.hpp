//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/persistent/copy_to_file_initializer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/cow_ptr.hpp"
#include "duckdb/function/function.hpp"

namespace duckdb {
class ClientContext;

//! Where one execution of a copy writes: the file or directory, as COPY TO takes it, and the bind data of the function
struct CopyToFileTarget {
	string file_path;
	cow_ptr<FunctionData> bind_data;
};

//! Chooses the target of each execution of a copy. Set by an operator that plans a copy below itself and learns where
//! the copy writes only once the statement runs, e.g. a CREATE TABLE AS whose table location the catalog chooses.
class CopyToFileInitializer {
public:
	virtual ~CopyToFileInitializer() = default;

	//! Runs first in GetGlobalSinkState of every execution, before the copy reads its target. Receives the target the
	//! copy was planned with, and may change it. A directory must stay a directory, and a file a file.
	virtual void InitializeCopy(ClientContext &context, CopyToFileTarget &target) = 0;
};

//! The initializer of a copy, with the target the copy was planned with
class CopyToFileInitialization {
public:
	CopyToFileInitialization(CopyToFileInitializer &initializer, const string &planned_path, bool use_tmp_file,
	                         cow_ptr<FunctionData> planned_bind_data);

	//! Runs the initializer, and sets the path (with the prefix of a temporary file) and bind data of this execution
	void Initialize(ClientContext &context, string &file_path, cow_ptr<FunctionData> &bind_data) const;

private:
	CopyToFileInitializer &initializer;
	//! The path as COPY TO takes it, without the prefix of a temporary file
	string planned_path;
	bool use_tmp_file;
	cow_ptr<FunctionData> planned_bind_data;
};

} // namespace duckdb
