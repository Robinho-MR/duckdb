#include "duckdb/storage/single_file_storage_manager.hpp"

#include "duckdb/common/enums/checkpoint_abort.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/checkpoint_manager.hpp"
#include "duckdb/storage/single_file_block_manager.hpp"
#include "duckdb/storage/table/column_data.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

namespace duckdb {

SingleFileStorageManager::SingleFileStorageManager(AttachedDatabase &db, string path, AttachOptions &options)
    : DuckStorageManager(db, std::move(path), options) {
	D_ASSERT(!InMemory());
}

void SingleFileStorageManager::LoadDatabase(Context &context) {
	if (storage_options.compress_in_memory != CompressInMemory::AUTOMATIC) {
		throw InvalidInputException("COMPRESS can only be set for in-memory databases");
	}

	auto &fs = FileSystem::Get(db);
	auto &config = DBConfig::Get(db);

	StorageManagerOptions options;
	options.read_only = read_only;
	// MMAP + encryption would corrupt the file (in-place decryption); demote to BUFFERED_IO.
	auto resolved_io_mode = storage_options.io_mode ? *storage_options.io_mode : FileIOMode::BUFFERED_IO;
	if (storage_options.encryption && resolved_io_mode == FileIOMode::MMAP) {
		DUCKDB_LOG_WARNING(db.GetDatabase(),
		                   "MMAP IO_MODE is incompatible with encryption; falling back to BUFFERED_IO for \"%s\"",
		                   path);
		resolved_io_mode = FileIOMode::BUFFERED_IO;
	}
	options.io_mode = resolved_io_mode;
	options.mmap_reserve_size = storage_options.mmap_reserve_size;
	options.debug_initialize = Settings::Get<DebugInitializeSetting>(config);
	options.storage_version = storage_options.storage_version;

	if (storage_options.encryption) {
		// key is given upon ATTACH
		D_ASSERT(storage_options.block_header_size == DEFAULT_ENCRYPTION_BLOCK_HEADER_SIZE);
		options.encryption_options.encryption_enabled = true;
		options.encryption_options.user_key = std::move(storage_options.user_key);
		options.encryption_options.encryption_version = storage_options.encryption_version;
	}

	idx_t row_group_size = DEFAULT_ROW_GROUP_SIZE;
	if (storage_options.row_group_size.IsValid()) {
		row_group_size = storage_options.row_group_size.GetIndex();
		if (row_group_size == 0) {
			throw NotImplementedException("Invalid row group size: %llu - row group size must be bigger than 0",
			                              row_group_size);
		}
		if (row_group_size % STANDARD_VECTOR_SIZE != 0) {
			throw NotImplementedException(
			    "Invalid row group size: %llu - row group size must be divisible by the vector size (%llu)",
			    row_group_size, STANDARD_VECTOR_SIZE);
		}
	}
	// Check if the database file already exists.
	// Note: a file can also exist if there was a ROLLBACK on a previous transaction creating that file.
	if (!read_only && !fs.FileExists(path)) {
		// file does not exist and we are in read-write mode
		// create a new file

		wal_path = GetWALPath();
		// try to remove the WAL file if it exists
		fs.TryRemoveFile(wal_path);

		// Set the block allocation size for the new database file.
		if (storage_options.block_alloc_size.IsValid()) {
			// Use the option provided by the user.
			Storage::VerifyBlockAllocSize(storage_options.block_alloc_size.GetIndex());
			options.block_alloc_size = storage_options.block_alloc_size;
		} else {
			// No explicit option provided: use the default option.
			options.block_alloc_size = Settings::Get<DefaultBlockSizeSetting>(config);
		}
		//! set the block header size for the encrypted database files
		//! set the database to encrypted
		//! update the storage version to 1.4.0
		if (storage_options.block_header_size.IsValid()) {
			// Use the header size for the corresponding encryption algorithm.
			Storage::VerifyBlockHeaderSize(storage_options.block_header_size.GetIndex());
			options.block_header_size = storage_options.block_header_size;
			options.storage_version = storage_options.storage_version;
		} else {
			// No encryption; use the default option.
			options.block_header_size = config.options.default_block_header_size;
		}

		if (options.storage_version == StorageVersion::INVALID) {
			// when creating a new database we default to the serialization version specified in the config
			options.storage_version = config.options.storage_compatibility.storage_version;
			if (storage_options.encryption &&
			    StorageManager::IsPriorToVersion(StorageVersion::V1_5_0, options.storage_version)) {
				// the default encryption format needs at least v1.5.0
				options.storage_version = StorageVersion::V1_5_0;
			}
		}

		// Initialize the block manager before creating a new database.
		auto sf_block_manager = make_uniq<SingleFileBlockManager>(db, path, options);
		sf_block_manager->CreateNewDatabase(context);
		block_manager = std::move(sf_block_manager);
		InitializeTableIOManager(row_group_size);
		wal = make_uniq<WriteAheadLog>(*this, wal_path);

	} else {
		// Either the file exists, or we are in read-only mode, so we
		// try to read the existing file on disk.

		// set the block header size for the encrypted database files
		// (also if they already exist)
		if (storage_options.encryption) {
			options.encryption_options.encryption_enabled = true;
			D_ASSERT(storage_options.block_header_size == DEFAULT_ENCRYPTION_BLOCK_HEADER_SIZE);
		}
		if (storage_options.block_header_size.IsValid()) {
			Storage::VerifyBlockHeaderSize(storage_options.block_header_size.GetIndex());
			options.block_header_size = storage_options.block_header_size;
			options.storage_version = storage_options.storage_version;
		} else {
			// No explicit option provided: use the default option.
			options.block_header_size = config.options.default_block_header_size;
		}

		// Carry the prefetched header into the block manager options so the initial header reads hit memory.
		options.prefetched = std::move(prefetched_file);

		// Initialize the block manager while loading the database file.
		// We'll construct the SingleFileBlockManager with the default block allocation size,
		// and later adjust it when reading the file header.
		auto sf_block_manager = make_uniq<SingleFileBlockManager>(db, path, options);
		sf_block_manager->LoadExistingDatabase(context);
		block_manager = std::move(sf_block_manager);
		InitializeTableIOManager(row_group_size);

		if (storage_options.block_alloc_size.IsValid()) {
			// user-provided block alloc size
			idx_t block_alloc_size = storage_options.block_alloc_size.GetIndex();
			if (block_alloc_size != block_manager->GetBlockAllocSize()) {
				throw InvalidInputException(
				    "block size parameter does not match the file's block size, got %llu, expected %llu",
				    storage_options.block_alloc_size.GetIndex(), block_manager->GetBlockAllocSize());
			}
		}

		if (storage_options.block_header_size.IsValid()) {
			// block header size for encrypted database files
			idx_t block_header_size = storage_options.block_header_size.GetIndex();
			if (block_header_size != block_manager->GetBlockHeaderSize()) {
				throw InvalidInputException(
				    "block header size does not match the file's block header size, got %llu, expected %llu",
				    storage_options.block_header_size.GetIndex(), block_manager->GetBlockHeaderSize());
			}
		}

		unique_ptr<MetricsTimer> timer = nullptr;

		// Start timing the storage load step.
		auto profiler = context.TryGetQueryProfiler();
		if (profiler) {
			timer = make_uniq<MetricsTimer>(profiler->StartTimer<MetricStorageAttachLoadStorageLatency>());
		}

		// Load the checkpoint from storage.
		auto checkpoint_reader = SingleFileCheckpointReader(*this);
		checkpoint_reader.LoadFromStorage();

		// Reset the timer (also ends it).
		if (timer) {
			timer = nullptr;
		}

		// Start timing the WAL replay step.
		if (profiler) {
			timer = make_uniq<MetricsTimer>(profiler->StartTimer<MetricStorageAttachReplayWALLatency>());
		}

		// Replay the WAL.
		wal_path = GetWALPath();
		wal = WriteAheadLog::Replay(context, *this, wal_path);

		// Timer will go out of scope here, if set.
	}

	//
	if (row_group_size > 122880ULL && IsPriorToVersion(StorageVersion::V1_2_0, GetStorageVersion())) {
		throw InvalidInputException("Unsupported row group size %llu - row group sizes >= 122_880 are only supported "
		                            "with STORAGE_VERSION '1.2.0' or above.\nExplicitly specify a newer storage "
		                            "version when creating the database to enable larger row groups",
		                            row_group_size);
	}

	load_complete = true;
}

enum class WALCommitState { IN_PROGRESS, FLUSHED, TRUNCATED };

struct OptimisticallyWrittenRowGroupData {
	OptimisticallyWrittenRowGroupData(idx_t start, idx_t count, unique_ptr<PersistentCollectionData> row_group_data_p)
	    : start(start), count(count), row_group_data(std::move(row_group_data_p)) {
	}

	idx_t start;
	idx_t count;
	unique_ptr<PersistentCollectionData> row_group_data;
};

class SingleFileStorageCommitState : public StorageCommitState {
public:
	SingleFileStorageCommitState(StorageManager &storage, WriteAheadLog &log);
	~SingleFileStorageCommitState() override;

	//! Revert the commit
	void RevertCommit() override;
	// Make the commit persistent
	idx_t FlushCommit(transaction_t commit_id, bool sync_now) override;

	void AddRowGroupData(DataTable &table, idx_t start_index, idx_t count,
	                     unique_ptr<PersistentCollectionData> row_group_data) override;
	optional_ptr<PersistentCollectionData> GetRowGroupData(DataTable &table, idx_t start_index, idx_t &count) override;
	bool HasRowGroupData() override;

private:
	StorageManager &storage;
	idx_t initial_wal_size = 0;
	idx_t initial_written = 0;
	WriteAheadLog &wal;
	WALCommitState state;
	reference_map_t<DataTable, unordered_map<idx_t, OptimisticallyWrittenRowGroupData>> optimistically_written_data;
};

SingleFileStorageCommitState::SingleFileStorageCommitState(StorageManager &storage, WriteAheadLog &wal)
    : storage(storage), wal(wal), state(WALCommitState::IN_PROGRESS) {
	auto initial_size = storage.GetWALSize();
	initial_written = wal.GetTotalWritten();
	initial_wal_size = initial_size;
}

SingleFileStorageCommitState::~SingleFileStorageCommitState() {
	if (state != WALCommitState::IN_PROGRESS) {
		return;
	}
	try {
		// Truncate the WAL in case of a destructor.
		RevertCommit();
	} catch (std::exception &ex) {
		ErrorData data(ex);
		try {
			DUCKDB_LOG_ERROR(wal.GetDatabase().GetDatabase(),
			                 "SingleFileStorageCommitState::~SingleFileStorageCommitState()\t\t" + data.Message());
		} catch (...) { // NOLINT
		}
	} catch (...) { // NOLINT
	}
}

void SingleFileStorageCommitState::RevertCommit() {
	if (state != WALCommitState::IN_PROGRESS) {
		return;
	}
	if (wal.GetTotalWritten() > initial_written) {
		// remove any entries written into the WAL by truncating it
		wal.Truncate(initial_wal_size);
	}
	auto &block_manager = storage.GetBlockManager();
	for (auto &entry : optimistically_written_data) {
		for (auto &rg_entry : entry.second) {
			if (rg_entry.second.row_group_data) {
				for (auto &block_id : rg_entry.second.row_group_data->GetBlockIds()) {
					block_manager.MarkBlockAsModified(block_id);
				}
			}
		}
	}
	state = WALCommitState::TRUNCATED;
}

idx_t SingleFileStorageCommitState::FlushCommit(transaction_t commit_id, bool sync_now) {
	if (state != WALCommitState::IN_PROGRESS) {
		return 0;
	}

	idx_t wal_sync_offset = 0;
	if (wal.GetTotalWritten() > initial_written) {
		auto abort_mode = Settings::Get<DebugCheckpointAbortSetting>(storage.GetDatabase());
		if (abort_mode == CheckpointAbort::DEBUG_ABORT_BEFORE_WAL_FLUSH) {
			auto &writer = wal.Initialize();
			writer.Sync();
			storage.SetWALSize(writer.GetFileSize());
			storage.GetAttached().Invalidate("of a simulated crash", "Simulated crash before WAL_FLUSH write");
			// Prevent `RevertCommit` from truncating the WAL so the torn records are kept for crash recovery
			state = WALCommitState::FLUSHED;
			throw FatalException("Simulated crash before WAL_FLUSH write");
		}

		if (sync_now) {
			wal.Flush();
		} else {
			// only the marker is written here: the sync happens once the locks are released
			wal_sync_offset = wal.FlushMarker();
		}
	}
	state = WALCommitState::FLUSHED;
	// checkpoints whose bound is past the commit include the blocks of its optimistically written row groups
	auto &block_manager = storage.GetBlockManager();
	for (auto &entry : optimistically_written_data) {
		for (auto &rg_entry : entry.second) {
			if (rg_entry.second.row_group_data) {
				for (auto &block_id : rg_entry.second.row_group_data->GetBlockIds()) {
					block_manager.MarkBlockAsCommitted(block_id, commit_id);
				}
			}
		}
	}
	return wal_sync_offset;
}

void SingleFileStorageCommitState::AddRowGroupData(DataTable &table, idx_t start_index, idx_t count,
                                                   unique_ptr<PersistentCollectionData> row_group_data) {
	if (row_group_data->HasUpdates()) {
		// cannot serialize optimistic block pointers if in-memory updates exist
		return;
	}
	auto &entries = optimistically_written_data[table];
	auto entry = entries.find(start_index);
	if (entry != entries.end()) {
		throw InternalException("FIXME: AddOptimisticallyWrittenRowGroup is writing a duplicate row group");
	}
	entries.insert(
	    make_pair(start_index, OptimisticallyWrittenRowGroupData(start_index, count, std::move(row_group_data))));
}

optional_ptr<PersistentCollectionData> SingleFileStorageCommitState::GetRowGroupData(DataTable &table,
                                                                                     idx_t start_index, idx_t &count) {
	auto entry = optimistically_written_data.find(table);
	if (entry == optimistically_written_data.end()) {
		// no data for this table
		return nullptr;
	}
	auto &row_groups = entry->second;
	auto start_entry = row_groups.find(start_index);
	if (start_entry == row_groups.end()) {
		// this row group was not optimistically written
		return nullptr;
	}
	count = start_entry->second.count;
	return start_entry->second.row_group_data.get();
}

bool SingleFileStorageCommitState::HasRowGroupData() {
	return !optimistically_written_data.empty();
}

unique_ptr<StorageCommitState> SingleFileStorageManager::GenStorageCommitState(WriteAheadLog &wal) {
	return make_uniq<SingleFileStorageCommitState>(*this, wal);
}

bool SingleFileStorageManager::WALStartCheckpoint(MetaBlockPointer meta_block, CheckpointOptions &options,
                                                  ActiveCheckpointWrapper &active_checkpoint) {
	unique_lock<mutex> guard;
	// Lock ordering: commit lock -> transaction lock (in ActiveCheckpointWrapper::Begin)
	if (!options.commit_lock) {
		// not holding the commit lock yet - grab it
		guard = GetCommitLock();
	}
	// a commit that failed while we waited for the commit lock may have invalidated the database
	auto invalidation_error = db.InvalidationError("checkpoint");
	if (invalidation_error.HasError()) {
		invalidation_error.Throw();
	}
	// drain under the commit lock before the checkpoint transaction starts: its snapshot would
	// otherwise be bounded below commits whose WAL this checkpoint deletes
	auto &transaction_manager = DuckTransactionManager::Get(db);
	transaction_manager.WaitForDurability();
	if (options.type == CheckpointType::FULL_CHECKPOINT &&
	    transaction_manager.GetLastCommit() >= transaction_manager.LowestVisibilityBound()) {
		// an active bounded snapshot still needs state a full checkpoint would vacuum away
		options.type = CheckpointType::CONCURRENT_CHECKPOINT;
	}

	// While holding the commit lock: any new commits are written to the next WAL
	active_checkpoint.Begin(options);

	D_ASSERT(options.checkpoint_id.IsValid());
	DUCKDB_LOG(db.GetDatabase(), TransactionLogType, db, "Start Checkpoint", options.checkpoint_id.GetIndex());
	if (!wal) {
		return false;
	}
	// start the checkpoint process around the WAL
	// verify the main WAL is the active WAL currently
	if (wal->GetPath() != wal_path) {
		throw InternalException("Current WAL path \"%s\" does not match base WAL path \"%s\" in WALStartCheckpoint",
		                        wal->GetPath(), wal_path);
	}
	// write to the main WAL that we have initiated a checkpoint
	wal->WriteCheckpoint(meta_block);
	wal->Flush();

	// close the main WAL
	wal.reset();

	// replace the WAL with a new WAL (.checkpoint.wal) that transactions can write to while the checkpoint is happening
	// we don't eagerly write to this WAL - we just instantiate it here so it can be written to
	// if a checkpoint WAL already exists - delete it before proceeding
	auto checkpoint_wal_path = GetCheckpointWALPath();
	auto &fs = FileSystem::Get(db);
	fs.TryRemoveFile(checkpoint_wal_path);

	// the checkpoint WAL belongs to the NEXT checkpoint - when we are done we will overwrite the current WAL with it
	// as such override the checkpoint iteration number to the next one
	auto &single_file_block_manager = block_manager->Cast<SingleFileBlockManager>();
	auto next_checkpoint_iteration = single_file_block_manager.GetCheckpointIteration() + 1;
	wal = make_uniq<WriteAheadLog>(*this, checkpoint_wal_path, 0ULL, WALInitState::NO_WAL, next_checkpoint_iteration);
	return true;
}

void SingleFileStorageManager::WALFinishCheckpoint(unique_lock<mutex> &) {
	D_ASSERT(wal.get());

	// "wal" points to the checkpoint WAL
	// first check if the checkpoint WAL has been written to
	auto &fs = FileSystem::Get(db);
	if (!wal->Initialized()) {
		// the checkpoint WAL has not been written to
		// this is the common scenario if there are no concurrent writes happening while checkpointing
		// in this case we can just remove the main WAL and re-instantiate it to empty
		fs.TryRemoveFile(wal_path);
		ResetWALEntriesCount();
		// commits that do not write to the WAL (NO_WAL_WRITES) add their estimated size instead, so keep the size of
		// the commits that happened while the checkpoint was running, as they are not part of this checkpoint
		auto concurrent_commit_size = GetWALSize();
		wal = make_uniq<WriteAheadLog>(*this, wal_path, concurrent_commit_size);
		return;
	}

	// we have had writes to the checkpoint WAL - we need to override our WAL with the checkpoint WAL
	// commits to the checkpoint WAL may still be syncing: drain before destroying the WAL object
	DuckTransactionManager::Get(db).WaitForDurability();
	// first close the WAL writer
	auto checkpoint_wal_path = wal->GetPath();
	wal.reset();

	// move the secondary WAL over the main WAL
	fs.MoveFile(checkpoint_wal_path, wal_path);

	// open what is now the main WAL again
	wal = make_uniq<WriteAheadLog>(*this, wal_path);
	wal->Initialize();

	DUCKDB_LOG(db.GetDatabase(), TransactionLogType, db, "Finish Checkpoint");
}

unique_ptr<CheckpointWriter>
SingleFileStorageManager::CreateCheckpointWriter(Context &context, CheckpointOptions options,
                                                 optional_ptr<ClientContext> checkpoint_context) {
	return make_uniq<SingleFileCheckpointWriter>(context, db, *block_manager, options, checkpoint_context);
}

DatabaseSize SingleFileStorageManager::GetDatabaseSize() {
	DatabaseSize ds;
	ds.total_blocks = block_manager->TotalBlocks();
	ds.block_size = block_manager->GetBlockAllocSize();
	ds.free_blocks = block_manager->FreeBlocks();
	ds.used_blocks = ds.total_blocks - ds.free_blocks;
	ds.bytes = (ds.total_blocks * ds.block_size);
	ds.wal_size = NumericCast<idx_t>(GetWALSize());
	return ds;
}

unique_ptr<StorageManager> SingleFileStorageManager::Create(AttachedDatabase &db, string path, AttachOptions &options) {
	return make_uniq<SingleFileStorageManager>(db, std::move(path), options);
}

} // namespace duckdb
