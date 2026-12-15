//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/single_file_storage_manager.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

//! Stores the database in a single file, with a write-ahead log next to it.
class SingleFileStorageManager : public DuckStorageManager {
public:
	SingleFileStorageManager() = delete;
	SingleFileStorageManager(AttachedDatabase &db, string path, AttachOptions &options);

	//! Creates the storage manager of a DuckDB database file.
	static unique_ptr<StorageManager> Create(AttachedDatabase &db, string path, AttachOptions &options);

public:
	unique_ptr<StorageCommitState> GenStorageCommitState(WriteAheadLog &wal) override;
	DatabaseSize GetDatabaseSize() override;

	//! Write that we started a checkpoint to the WAL if there is one - returns whether or not there is a WAL
	bool WALStartCheckpoint(MetaBlockPointer meta_block, CheckpointOptions &options,
	                        ActiveCheckpointWrapper &active_checkpoint);
	//! Finishes a checkpoint
	void WALFinishCheckpoint(unique_lock<mutex> &commit_lock);

protected:
	void LoadDatabase(Context &context) override;
	unique_ptr<CheckpointWriter> CreateCheckpointWriter(Context &context, CheckpointOptions options,
	                                                    optional_ptr<ClientContext> checkpoint_context) override;
};

} // namespace duckdb
