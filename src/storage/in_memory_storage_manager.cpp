#include "duckdb/storage/in_memory_storage_manager.hpp"

#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/in_memory_block_manager.hpp"
#include "duckdb/storage/table/in_memory_checkpoint.hpp"

namespace duckdb {

InMemoryStorageManager::InMemoryStorageManager(AttachedDatabase &db, string path, AttachOptions &options)
    : DuckStorageManager(db, std::move(path), options) {
	D_ASSERT(InMemory());
}

void InMemoryStorageManager::LoadDatabase(Context &) {
	block_manager = make_uniq<InMemoryBlockManager>(BufferManager::GetBufferManager(db), DEFAULT_BLOCK_ALLOC_SIZE,
	                                                DEFAULT_BLOCK_HEADER_STORAGE_SIZE);
	InitializeTableIOManager(DEFAULT_ROW_GROUP_SIZE);
	// in-memory databases can always use the latest storage version
	storage_version = GetLatestStorageVersion();
	load_complete = true;
}

unique_ptr<StorageCommitState> InMemoryStorageManager::GenStorageCommitState(WriteAheadLog &) {
	throw InternalException("In-memory databases have no write-ahead log to commit to");
}

DatabaseSize InMemoryStorageManager::GetDatabaseSize() {
	// All members default to zero
	return DatabaseSize();
}

unique_ptr<CheckpointWriter>
InMemoryStorageManager::CreateCheckpointWriter(Context &context, CheckpointOptions options,
                                               optional_ptr<ClientContext> checkpoint_context) {
	return make_uniq<InMemoryCheckpointer>(context, db, *block_manager, *this, options, checkpoint_context);
}

} // namespace duckdb
