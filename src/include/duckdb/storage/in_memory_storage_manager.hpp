//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/in_memory_storage_manager.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

//! Stores the database in memory.
class InMemoryStorageManager : public DuckStorageManager {
public:
	InMemoryStorageManager(AttachedDatabase &db, string path, AttachOptions &options);

public:
	unique_ptr<StorageCommitState> GenStorageCommitState(WriteAheadLog &wal) override;
	DatabaseSize GetDatabaseSize() override;

protected:
	void LoadDatabase(Context &context) override;
	unique_ptr<CheckpointWriter> CreateCheckpointWriter(Context &context, CheckpointOptions options,
	                                                    optional_ptr<ClientContext> checkpoint_context) override;
};

} // namespace duckdb
