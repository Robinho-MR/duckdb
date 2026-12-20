#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_index_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/fixed_size_allocator.hpp"
#include "duckdb/execution/index/index_lock.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/storage/checkpoint/table_index_writer.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/index_storage_info.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/storage/table_io_manager.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/storage/table/table_index_list.hpp"

namespace duckdb::capiv2 {

//! The callbacks and the user data of a registered index type
class CV2IndexTypeInfo : public IndexTypeInfo {
public:
	void *GetUserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}

public:
	string name;
	duckdb_v2_index_type_create_callback_fn create_cb = nullptr;
	duckdb_v2_index_type_destroy_callback_fn destroy_cb = nullptr;
	duckdb_v2_index_type_append_callback_fn append_cb = nullptr;
	duckdb_v2_index_type_delete_callback_fn delete_cb = nullptr;
	duckdb_v2_index_type_clear_callback_fn clear_cb = nullptr;
	duckdb_v2_index_type_size_callback_fn size_cb = nullptr;
	duckdb_v2_index_type_vacuum_callback_fn vacuum_cb = nullptr;
	duckdb_v2_index_type_build_local_init_callback_fn build_local_init_cb = nullptr;
	duckdb_v2_index_type_build_sink_callback_fn build_sink_cb = nullptr;
	duckdb_v2_index_type_build_combine_callback_fn build_combine_cb = nullptr;
	duckdb_v2_index_type_build_finalize_callback_fn build_finalize_cb = nullptr;
	duckdb_v2_index_type_serialize_callback_fn serialize_cb = nullptr;
	duckdb_v2_index_type_scan_init_callback_fn scan_init_cb = nullptr;
	duckdb_v2_index_type_scan_callback_fn scan_cb = nullptr;
	shared_ptr<CV2UserData> user_data;
};

//! A strategy of an index type being built
struct CV2IndexStrategy {
	DUCKDB_V2_INDEX_STRATEGY_KIND kind;
	IndexFilterStrategy filter;
	//! For an order strategy
	bool descending = false;
	bool approximate = false;
};

using CV2IndexOptions = vector<std::pair<string, Value>>;

//! The table of a visited index
struct CV2IndexTableNames {
	Identifier catalog;
	Identifier schema;
	Identifier table;
};

//! The bulk build of an index as its callbacks see it
struct CV2IndexBuildInfo {
	CV2IndexBuildInfo(idx_t max_workers, idx_t table_rows) : max_workers(max_workers), table_rows(table_rows) {
	}

	idx_t max_workers;
	idx_t table_rows;
	//! The worker the callback runs for, unset in the create and finalize callbacks
	optional_idx worker_index;
	//! The local state of the worker, if any
	optional_ptr<CV2UserData> local_state;
	//! Only the local init callback sets the local state
	bool can_set_local_state = false;
};

static auto Convert(duckdb_v2_index_build_info_handle build) -> CV2IndexBuildInfo * {
	return reinterpret_cast<CV2IndexBuildInfo *>(build);
}
static auto Convert(CV2IndexBuildInfo *build) -> duckdb_v2_index_build_info_handle {
	return reinterpret_cast<duckdb_v2_index_build_info_handle>(build);
}

//! The option of the storage information that holds the length of the stream of an index
static constexpr const char *STREAM_SIZE_OPTION = "capi_v2_stream_size";

//! An index is stored as a stream of bytes in a chain of fixed-size segments, each starting with the pointer to the
//! next one
static idx_t StreamSegmentDataSize(const FixedSizeAllocator &allocator) {
	return allocator.GetSegmentSize() - sizeof(idx_t);
}

//! Appends a stream to a new chain of segments
class CV2IndexStreamWriter {
public:
	explicit CV2IndexStreamWriter(FixedSizeAllocator &allocator_p)
	    : allocator(allocator_p), data_size(StreamSegmentDataSize(allocator_p)) {
		root = NewSegment();
		current = root;
	}

	void Write(const_data_ptr_t data, idx_t size) {
		while (size > 0) {
			if (position == data_size) {
				auto next = NewSegment();
				Store<idx_t>(next.Get(), allocator.Get(current, true));
				current = next;
				position = 0;
			}
			auto count = MinValue(size, data_size - position);
			memcpy(allocator.Get(current, true) + sizeof(idx_t) + position, data, count);
			data += count;
			size -= count;
			position += count;
			total_size += count;
		}
	}

	IndexPointer GetRoot() const {
		return root;
	}
	idx_t GetSize() const {
		return total_size;
	}

private:
	IndexPointer NewSegment() {
		auto segment = allocator.New();
		Store<idx_t>(0, allocator.Get(segment, true));
		return segment;
	}

private:
	FixedSizeAllocator &allocator;
	const idx_t data_size;
	IndexPointer root;
	IndexPointer current;
	idx_t position = 0;
	idx_t total_size = 0;
};

//! Reads a stream from its chain of segments
class CV2IndexStreamReader {
public:
	//! Without a size, the stream runs to the end of the chain
	CV2IndexStreamReader(FixedSizeAllocator &allocator_p, IndexPointer root, optional_idx size_p)
	    : allocator(allocator_p), data_size(StreamSegmentDataSize(allocator_p)), current(root), size(size_p) {
	}

	idx_t Read(data_ptr_t buffer, idx_t count) {
		idx_t read = 0;
		while (read < count) {
			if (size.IsValid() && offset == size.GetIndex()) {
				break;
			}
			if (position == data_size) {
				auto next = Load<idx_t>(allocator.Get(current, false));
				if (next == 0) {
					if (size.IsValid()) {
						throw IOException("The stored stream of an index ends before its recorded size");
					}
					break;
				}
				current.Set(next);
				position = 0;
			}
			auto available = data_size - position;
			if (size.IsValid()) {
				available = MinValue(available, size.GetIndex() - offset);
			}
			auto chunk = MinValue(count - read, available);
			memcpy(buffer + read, allocator.Get(current, false) + sizeof(idx_t) + position, chunk);
			read += chunk;
			position += chunk;
			offset += chunk;
		}
		return read;
	}

private:
	FixedSizeAllocator &allocator;
	const idx_t data_size;
	IndexPointer current;
	optional_idx size;
	idx_t position = 0;
	idx_t offset = 0;
};

//! An index a C++ index type stored in several allocators, read by following the pointers it stored
class CV2IndexLegacyStorage {
public:
	CV2IndexLegacyStorage(const vector<unsafe_unique_ptr<FixedSizeAllocator>> &allocators_p, idx_t root_p)
	    : allocators(allocators_p), root(root_p) {
	}

	idx_t GetRoot() const {
		return root;
	}
	idx_t GetAllocatorCount() const {
		return allocators.size();
	}
	const_data_ptr_t GetSegment(idx_t allocator_index, idx_t pointer, idx_t &size) const {
		if (allocator_index >= allocators.size()) {
			throw InvalidInputException("Allocator %llu of a stored index is out of range: it has %llu",
			                            allocator_index, allocators.size());
		}
		auto &allocator = *allocators[allocator_index];
		IndexPointer segment;
		segment.Set(pointer);
		segment.SetMetadata(0);
		data_ptr_t data;
		try {
			data = allocator.Get(segment, false);
		} catch (std::exception &ex) {
			ErrorData error(ex);
			throw IOException("Cannot read a stored index: %s", error.RawMessage());
		}
		size = allocator.GetSegmentSize();
		return data;
	}

	//! Whether the create callback asked for the storage
	bool retrieved = false;

private:
	const vector<unsafe_unique_ptr<FixedSizeAllocator>> &allocators;
	const idx_t root;
};

static auto Convert(duckdb_v2_index_legacy_storage_handle storage) -> CV2IndexLegacyStorage * {
	return reinterpret_cast<CV2IndexLegacyStorage *>(storage);
}
static auto Convert(CV2IndexLegacyStorage *storage) -> duckdb_v2_index_legacy_storage_handle {
	return reinterpret_cast<duckdb_v2_index_legacy_storage_handle>(storage);
}

static auto Convert(duckdb_v2_index_writer_handle writer) -> CV2IndexStreamWriter * {
	return reinterpret_cast<CV2IndexStreamWriter *>(writer);
}
static auto Convert(CV2IndexStreamWriter *writer) -> duckdb_v2_index_writer_handle {
	return reinterpret_cast<duckdb_v2_index_writer_handle>(writer);
}
static auto Convert(duckdb_v2_index_reader_handle reader) -> CV2IndexStreamReader * {
	return reinterpret_cast<CV2IndexStreamReader *>(reader);
}
static auto Convert(CV2IndexStreamReader *reader) -> duckdb_v2_index_reader_handle {
	return reinterpret_cast<duckdb_v2_index_reader_handle>(reader);
}

//! One index as its callbacks see it
struct CV2IndexInfo {
	CV2IndexInfo(const CV2IndexTypeInfo &type_info, const Identifier &name, const vector<LogicalType> &key_types,
	             const CV2IndexOptions &options, void *state, bool read_only, bool stored)
	    : user_data(type_info.GetUserData()), name(name), key_types(key_types), options(options), state(state),
	      read_only(read_only), stored(stored) {
	}

	void *user_data;
	const Identifier &name;
	const vector<LogicalType> &key_types;
	//! The WITH options, ordered by name
	const CV2IndexOptions &options;
	void *state;
	bool read_only;
	bool stored;
	//! Only known while the index is visited
	optional_ptr<const CV2IndexTableNames> table_names;
	//! The build the create callback creates the index for, if any
	optional_ptr<CV2IndexBuildInfo> build_info;
	//! Only the create callback sets the state
	bool can_set_state = false;
	//! The stream the create callback restores a stored index from
	optional_ptr<CV2IndexStreamReader> reader;
	//! The storage of an index a C++ index type stored in several allocators, which the create callback restores from
	optional_ptr<CV2IndexLegacyStorage> legacy_storage;
	//! The context of the statement that creates or loads the index, in the create callback
	optional_ptr<CV2CallbackContext> context;
	//! Whether the create callback set the state
	bool state_was_set = false;
};

static auto Convert(duckdb_v2_index_info_handle info) -> CV2IndexInfo * {
	return reinterpret_cast<CV2IndexInfo *>(info);
}
static auto Convert(CV2IndexInfo *info) -> duckdb_v2_index_info_handle {
	return reinterpret_cast<duckdb_v2_index_info_handle>(info);
}

static const CV2IndexOptions::value_type &GetIndexOption(const CV2IndexInfo &info, idx_t index,
                                                         const char *function_name) {
	if (index >= info.options.size()) {
		throw InvalidInputException("Index out of bounds in %s", function_name);
	}
	return info.options[index];
}

//! An index whose contents live behind the callbacks of an index type
class CV2BoundIndex : public BoundIndex {
public:
	CV2BoundIndex(CreateIndexInput &input, shared_ptr<IndexTypeInfo> info_p, CV2IndexOptions options_p)
	    : BoundIndex(input.name, info_p->Cast<CV2IndexTypeInfo>().name, input.constraint_type, input.column_ids,
	                 input.table_io_manager, input.unbound_expressions, input.db),
	      info_holder(std::move(info_p)), info(info_holder->Cast<CV2IndexTypeInfo>()), options(std::move(options_p)) {
	}

	~CV2BoundIndex() override {
		// An index whose create callback failed without setting a state never existed
		if (!info.destroy_cb || (!created && !has_state)) {
			return;
		}
		auto index_info = GetInfo();
		info.destroy_cb(Convert(&index_info));
	}

	//! Runs the create callback. The state it set is destroyed with the index, also when the callback fails.
	void Create(ClientContext &context, optional_ptr<CV2IndexStreamReader> reader = nullptr,
	            optional_ptr<CV2IndexBuildInfo> build_info = nullptr,
	            optional_ptr<CV2IndexLegacyStorage> legacy_storage = nullptr) {
		auto index_info = GetInfo();
		index_info.can_set_state = true;
		index_info.build_info = build_info;
		index_info.reader = reader;
		index_info.legacy_storage = legacy_storage;
		CV2CallbackContext callback_context(context);
		index_info.context = &callback_context;
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		info.create_cb(Convert(&index_info), &err_ptr);
		state = index_info.state;
		has_state = index_info.state_was_set;
		if (err.HasError()) {
			err.ThrowAsException();
		}
		created = true;
	}

	//! Restores an index a C++ index type stored in several allocators. It keeps their blocks until it is written anew
	//! in a stream.
	void RestoreLegacy(ClientContext &context, const IndexStorageInfo &storage_info) {
		auto &block_manager = table_io_manager.GetIndexBlockManager();
		for (auto &allocator_info : storage_info.allocator_infos) {
			if (allocator_info.segment_size == 0 ||
			    allocator_info.segment_size > block_manager.GetBlockSize() - sizeof(validity_t)) {
				throw IOException("Cannot load index \"%s\": an allocator it was stored in has an invalid segment size",
				                  name);
			}
		}
		auto version_entry = storage_info.options.find("storage_version");
		if (version_entry != storage_info.options.end()) {
			storage_version = static_cast<StorageVersion>(version_entry->second.GetValue<uint64_t>());
		}
		// As for a stream, the blocks are read through allocators of their own, which are disowned afterwards
		auto read_allocators = MakeLegacyAllocators(storage_info);
		auto disown = [&]() {
			for (auto &allocator : read_allocators) {
				allocator->DisownBuffers();
			}
		};
		CV2IndexLegacyStorage legacy(read_allocators, storage_info.root);
		try {
			Create(context, nullptr, nullptr, legacy);
		} catch (...) {
			disown();
			throw;
		}
		disown();
		if (!legacy.retrieved) {
			throw IOException("Cannot load index \"%s\": it was stored in a layout of an earlier version of index type "
			                  "\"%s\" that it cannot read. Drop the index and create it again",
			                  name, index_type);
		}
		legacy_allocators = MakeLegacyAllocators(storage_info);
		dirty = true;
	}

	//! Creates a new index, which is written when it is first stored
	void CreateNew(ClientContext &context, optional_ptr<CV2IndexBuildInfo> build_info = nullptr) {
		storage_version = db.GetStorageManager().GetStorageVersion();
		Create(context, nullptr, build_info);
	}

	//! Restores a stored index through the create callback, taking over the blocks of its storage
	void Restore(ClientContext &context, const IndexStorageInfo &storage_info) {
		if (storage_info.allocator_infos.empty() || storage_info.root_block_ptr.IsValid()) {
			throw IOException("Cannot load index \"%s\": it was not stored by index type \"%s\"", name, index_type);
		}
		if (storage_info.allocator_infos.size() > 1) {
			RestoreLegacy(context, storage_info);
			return;
		}
		auto &allocator_info = storage_info.allocator_infos[0];
		auto &block_manager = table_io_manager.GetIndexBlockManager();
		if (allocator_info.segment_size <= sizeof(idx_t) ||
		    allocator_info.segment_size > block_manager.GetBlockSize() - sizeof(validity_t)) {
			throw IOException("Cannot load index \"%s\": its stored stream has an invalid segment size", name);
		}
		optional_idx size;
		auto size_entry = storage_info.options.find(STREAM_SIZE_OPTION);
		if (size_entry != storage_info.options.end()) {
			size = size_entry->second.GetValue<uint64_t>();
		}
		auto version_entry = storage_info.options.find("storage_version");
		if (version_entry != storage_info.options.end()) {
			storage_version = static_cast<StorageVersion>(version_entry->second.GetValue<uint64_t>());
		}
		IndexPointer root;
		root.Set(storage_info.root);

		// The stream is read through an allocator of its own, which is disowned afterwards: until the bind
		// completes, the blocks belong to the unbound index, and reading pins every segment.
		auto read_allocator = MakeStreamAllocator(allocator_info.segment_size);
		try {
			read_allocator->Init(allocator_info);
			CV2IndexStreamReader reader(*read_allocator, root, size);
			Create(context, reader);
		} catch (...) {
			read_allocator->DisownBuffers();
			throw;
		}
		read_allocator->DisownBuffers();

		stream = MakeStreamAllocator(allocator_info.segment_size);
		stream->Init(allocator_info);
		stream_root = root;
		stream_size = size;
		dirty = false;
	}

public:
	ErrorData Append(IndexLock &l, DataChunk &chunk, Vector &row_ids) override {
		l.AssertHeld(*this);
		DataChunk keys;
		InitializeExpressionChunk(keys, chunk.size());
		try {
			ExecuteExpressions(chunk, keys);
		} catch (std::exception &ex) {
			return ErrorData(ex);
		}
		return Insert(l, keys, row_ids);
	}

	ErrorData Insert(IndexLock &l, DataChunk &keys, Vector &row_ids) override {
		l.AssertHeld(*this);
		dirty = true;
		try {
			InvokeWithRows(info.append_cb, keys, row_ids);
		} catch (std::exception &ex) {
			return ErrorData(ex);
		}
		return ErrorData();
	}

	ErrorData Insert(IndexLock &l, DataChunk &keys, Vector &row_ids, IndexAppendInfo &) override {
		return Insert(l, keys, row_ids);
	}

	idx_t TryDelete(IndexLock &l, DataChunk &entries, Vector &row_ids, optional_ptr<SelectionVector> deleted_sel,
	                optional_ptr<SelectionVector>) override {
		l.AssertHeld(*this);
		dirty = true;
		DataChunk keys;
		InitializeExpressionChunk(keys, entries.size());
		ExecuteExpressions(entries, keys);
		InvokeWithRows(info.delete_cb, keys, row_ids);
		// The index type reports no rows it did not hold
		if (deleted_sel) {
			for (idx_t i = 0; i < entries.size(); i++) {
				deleted_sel->set_index(i, i);
			}
		}
		return entries.size();
	}

	void ResetStorage(IndexLock &l) override {
		l.AssertHeld(*this);
		// The stored stream no longer describes the index: its blocks are freed
		stream.reset();
		legacy_allocators.clear();
		dirty = true;
		auto index_info = GetInfo();
		// Clearing runs where nothing can fail, so a reported error is dropped
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		info.clear_cb(Convert(&index_info), &err_ptr);
	}

	idx_t GetInMemorySize(IndexLock &l) const override {
		l.AssertHeld(*this);
		if (!info.size_cb) {
			return 0;
		}
		auto index_info = GetInfo();
		idx_t size = 0;
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		info.size_cb(Convert(&index_info), &size, &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
		return size;
	}

	bool MergeIndexes(IndexLock &l, BoundIndex &) override {
		l.AssertHeld(*this);
		throw NotImplementedException("Index type \"%s\" does not support merging indexes", index_type);
	}

	string GetConstraintViolationMessage(VerifyExistenceType, idx_t, DataChunk &) const override {
		throw NotImplementedException("Index type \"%s\" does not support constraints", index_type);
	}

	void Vacuum(IndexLock &l) override {
		l.AssertHeld(*this);
		if (!info.vacuum_cb) {
			return;
		}
		dirty = true;
		auto index_info = GetInfo();
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		info.vacuum_cb(Convert(&index_info), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
	}

	void DisownStorage(IndexLock &l) override {
		l.AssertHeld(*this);
		if (stream) {
			stream->DisownBuffers();
			stream.reset();
		}
		for (auto &allocator : legacy_allocators) {
			allocator->DisownBuffers();
		}
		legacy_allocators.clear();
		dirty = true;
	}

	IndexCheckpointResult Checkpoint(PartialBlockManager &partial_block_manager, const StorageVersion) override {
		IndexLock l(*this);
		if (dirty || !stream) {
			WriteStream();
		}
		stream = stream->Persist(partial_block_manager);
		auto storage_info = GetStorageInfo();
		storage_info.allocator_infos.push_back(stream->GetInfo());
		return {make_shared_ptr<IndexStorageInfo>(std::move(storage_info)), nullptr};
	}

	IndexStorageInfo SerializeToWAL(const StorageVersion) override {
		IndexLock l(*this);
		if (dirty || !stream) {
			WriteStream();
		}
		auto storage_info = GetStorageInfo();
		storage_info.buffers.push_back(stream->InitSerializationToWAL());
		storage_info.allocator_infos.push_back(stream->GetInfo());
		return storage_info;
	}

	// Nothing of the index lives in DuckDB: there is nothing to verify
	void Verify(IndexLock &l) override {
		l.AssertHeld(*this);
	}
	void VerifyAllocations(IndexLock &l) override {
		l.AssertHeld(*this);
	}
	void VerifyBuffers(IndexLock &l) override {
		l.AssertHeld(*this);
	}
	string ToString(IndexLock &l, bool) override {
		l.AssertHeld(*this);
		return string();
	}

	CV2IndexInfo GetInfo() const {
		return CV2IndexInfo(info, name, logical_types, options, state, db.IsReadOnly(),
		                    !db.GetStorageManager().InMemory());
	}

private:
	unsafe_unique_ptr<FixedSizeAllocator> MakeStreamAllocator(idx_t segment_size) {
		return make_unsafe_uniq<FixedSizeAllocator>(segment_size, table_io_manager.GetIndexBlockManager(),
		                                            MemoryTag::EXTENSION);
	}

	vector<unsafe_unique_ptr<FixedSizeAllocator>> MakeLegacyAllocators(const IndexStorageInfo &storage_info) {
		vector<unsafe_unique_ptr<FixedSizeAllocator>> allocators;
		for (auto &allocator_info : storage_info.allocator_infos) {
			allocators.push_back(MakeStreamAllocator(allocator_info.segment_size));
			allocators.back()->Init(allocator_info);
		}
		return allocators;
	}

	//! Writes the index anew through the serialize callback
	void WriteStream() {
		if (!info.serialize_cb) {
			throw InternalException("Index type \"%s\" stores an index without a serialize callback", index_type);
		}
		auto &block_manager = table_io_manager.GetIndexBlockManager();
		auto new_stream = MakeStreamAllocator(block_manager.GetBlockSize() - sizeof(validity_t));
		CV2IndexStreamWriter writer(*new_stream);
		auto index_info = GetInfo();
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		info.serialize_cb(Convert(&index_info), Convert(&writer), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
		stream = std::move(new_stream);
		stream_root = writer.GetRoot();
		stream_size = writer.GetSize();
		// The index no longer lives in the layout it was restored from: those blocks are freed
		legacy_allocators.clear();
		dirty = false;
	}

	//! The storage information of the stream, without its allocator
	IndexStorageInfo GetStorageInfo() const {
		IndexStorageInfo storage_info(name);
		storage_info.root = stream_root.Get();
		if (stream_size.IsValid()) {
			storage_info.options[STREAM_SIZE_OPTION] = Value::UBIGINT(stream_size.GetIndex());
		}
		if (storage_version == StorageVersion::INVALID) {
			return storage_info;
		}
		// As for an ART: the version the keys are bound in, and from wide decimals on the types of the keys
		storage_info.options["storage_version"] = Value::UBIGINT(static_cast<uint64_t>(storage_version));
		if (!StorageManager::IsPriorToVersion(Decimal::WIDE_VERSION_ADDED, storage_version)) {
			vector<Value> key_types;
			for (auto &type : logical_types) {
				key_types.push_back(Value::TYPE(type));
			}
			storage_info.options["key_types"] = Value::LIST(LogicalType::TYPE(), std::move(key_types));
		}
		return storage_info;
	}

	//! Passes the rows that have no NULL key to an append or delete callback
	template <class FUN>
	void InvokeWithRows(FUN callback, DataChunk &keys, Vector &row_ids) {
		const auto count = keys.size();
		SelectionVector sel(count);
		const auto valid_count = SelectRowsWithoutNull(keys, sel);
		if (valid_count == 0) {
			return;
		}
		DataChunk valid_keys;
		valid_keys.InitializeEmpty(keys.GetTypes());
		Vector valid_row_ids(row_ids.GetType());
		if (valid_count == count) {
			valid_keys.Reference(keys);
			valid_row_ids.Reference(row_ids);
		} else {
			valid_keys.Slice(keys, sel, valid_count);
			valid_row_ids.Slice(row_ids, sel, valid_count);
		}
		// An index type gets plain vectors: no sequence or dictionary to decode
		valid_keys.Flatten();
		valid_row_ids.Flatten();

		auto index_info = GetInfo();
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		callback(Convert(&index_info), Convert(&valid_keys), Convert(&valid_row_ids), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
	}

	//! Selects the rows in which every key is valid, returning how many there are
	static idx_t SelectRowsWithoutNull(DataChunk &keys, SelectionVector &sel) {
		const auto count = keys.size();
		vector<UnifiedVectorFormat> formats(keys.ColumnCount());
		bool can_have_null = false;
		for (idx_t col_idx = 0; col_idx < keys.ColumnCount(); col_idx++) {
			keys.data[col_idx].ToUnifiedFormat(formats[col_idx]);
			can_have_null = can_have_null || formats[col_idx].validity.CanHaveNull();
		}
		if (!can_have_null) {
			return count;
		}
		idx_t valid_count = 0;
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			bool valid = true;
			for (auto &format : formats) {
				valid = valid && format.validity.RowIsValid(format.sel->get_index(row_idx));
			}
			if (valid) {
				sel.set_index(valid_count++, row_idx);
			}
		}
		return valid_count;
	}

private:
	shared_ptr<IndexTypeInfo> info_holder;
	const CV2IndexTypeInfo &info;
	CV2IndexOptions options;
	//! The state the create callback set, released by the destroy callback
	void *state = nullptr;
	bool has_state = false;
	//! Whether the create callback succeeded
	bool created = false;
	//! The stream the index was last stored as, if any
	unsafe_unique_ptr<FixedSizeAllocator> stream;
	//! The allocators a C++ index type stored the index in, until it is written as a stream
	vector<unsafe_unique_ptr<FixedSizeAllocator>> legacy_allocators;
	IndexPointer stream_root;
	//! The length of the stream; unknown for a stream that runs to the end of its chain
	optional_idx stream_size;
	//! Whether the index changed since it was last stored
	bool dirty = true;
	StorageVersion storage_version = StorageVersion::INVALID;
};

static unique_ptr<CV2BoundIndex> CV2CreateBoundIndex(CreateIndexInput &input,
                                                     optional_ptr<CV2IndexBuildInfo> build_info) {
	if (!input.index_info) {
		throw InternalException("an index type of the C API is created without its index type info");
	}
	auto &info = input.index_info->Cast<CV2IndexTypeInfo>();
	if (input.constraint_type != IndexConstraintType::NONE) {
		throw NotImplementedException(
		    "Index type \"%s\" cannot enforce a constraint: create the index without UNIQUE or PRIMARY KEY", info.name);
	}
	if (!info.serialize_cb && !input.db.GetStorageManager().InMemory()) {
		throw NotImplementedException("Index type \"%s\" cannot be stored: create the index on a table of an "
		                              "in-memory database or on a temporary table",
		                              info.name);
	}

	CV2IndexOptions options;
	for (auto &option : input.options) {
		options.emplace_back(option.first, option.second);
	}
	std::sort(options.begin(), options.end(),
	          [](const CV2IndexOptions::value_type &a, const CV2IndexOptions::value_type &b) {
		          return StringUtil::CILessThan(a.first, b.first);
	          });
	auto index = make_uniq<CV2BoundIndex>(input, input.index_info, std::move(options));
	if (input.storage_info.IsValid()) {
		index->Restore(input.context, input.storage_info);
	} else {
		index->CreateNew(input.context, build_info);
	}
	return index;
}

static unique_ptr<BoundIndex> CV2CreateIndex(CreateIndexInput &input) {
	return CV2CreateBoundIndex(input, nullptr);
}

//----------------------------------------------------------------------------------------------------------------------
// Bulk build
//----------------------------------------------------------------------------------------------------------------------

struct CV2IndexBuildBindData : public IndexBuildBindData {
	explicit CV2IndexBuildBindData(shared_ptr<IndexTypeInfo> index_info_p) : index_info(std::move(index_info_p)) {
	}

	shared_ptr<IndexTypeInfo> index_info;
	//! The next worker index, reset by every execution of the build
	atomic<idx_t> next_worker {0};
	idx_t max_workers = 0;
	idx_t table_rows = 0;
	//! The index being built, which local init finds here as it is not given the global state
	optional_ptr<CV2BoundIndex> building_index;
};

struct CV2IndexBuildGlobalState : public IndexBuildGlobalState {
	unique_ptr<CV2BoundIndex> index;
	//! Finalize is not given the bind data: find it here
	optional_ptr<IndexBuildBindData> bind_data;
	//! Serializes the combine callbacks
	mutex combine_lock;
};

struct CV2IndexBuildLocalState : public IndexBuildLocalState {
	explicit CV2IndexBuildLocalState(idx_t worker_index) : worker_index(worker_index) {
	}

	idx_t worker_index;
	CV2UserData local_state;
};

static unique_ptr<IndexBuildBindData> CV2BuildBind(IndexBuildBindInput &input) {
	// The bound index keeps the index type info alive, so take the registered one rather than the borrowed pointer
	auto index_type = DBConfig::GetConfig(input.context).GetIndexTypes().FindByName(input.info.index_type);
	if (!index_type || index_type->index_info.get() != input.index_info.get()) {
		throw InternalException("the index type of the C API being built is not registered");
	}
	return make_uniq<CV2IndexBuildBindData>(index_type->index_info);
}

static CV2IndexBuildInfo GetBuildInfo(optional_ptr<IndexBuildBindData> bind_data) {
	auto &data = bind_data->Cast<CV2IndexBuildBindData>();
	return CV2IndexBuildInfo(data.max_workers, data.table_rows);
}

static unique_ptr<IndexBuildGlobalState> CV2BuildGlobalInit(IndexBuildInitGlobalStateInput &input) {
	auto &bind_data = input.bind_data->Cast<CV2IndexBuildBindData>();
	auto &storage = input.table.GetStorage();
	bind_data.next_worker = 0;
	bind_data.max_workers = MaxValue<idx_t>(TaskScheduler::GetScheduler(input.context).NumberOfThreads(), 1);
	bind_data.table_rows = storage.GetTotalRows();

	IndexStorageInfo storage_info;
	CreateIndexInput create_input(input.context, TableIOManager::Get(storage), storage.db, input.info.constraint_type,
	                              input.info.GetIndexName(), input.storage_ids, input.expressions, storage_info,
	                              input.info.options, bind_data.index_info);
	auto build_info = GetBuildInfo(input.bind_data);
	auto state = make_uniq<CV2IndexBuildGlobalState>();
	state->index = CV2CreateBoundIndex(create_input, &build_info);
	state->bind_data = input.bind_data;
	bind_data.building_index = state->index.get();
	return std::move(state);
}

//! Runs a build callback of a worker, or of no worker when `local` is null
template <class FUN>
static void InvokeBuildCallback(CV2BoundIndex &index, optional_ptr<IndexBuildBindData> bind_data,
                                optional_ptr<CV2IndexBuildLocalState> local, FUN &&invoke) {
	auto build_info = GetBuildInfo(bind_data);
	if (local) {
		build_info.worker_index = local->worker_index;
		build_info.local_state = &local->local_state;
	}
	auto index_info = index.GetInfo();
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	invoke(Convert(&index_info), Convert(&build_info), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static unique_ptr<IndexBuildLocalState> CV2BuildLocalInit(IndexBuildInitLocalStateInput &input) {
	auto &bind_data = input.bind_data->Cast<CV2IndexBuildBindData>();
	auto &type_info = input.index_info->Cast<CV2IndexTypeInfo>();
	auto worker_index = bind_data.next_worker++;
	if (worker_index >= bind_data.max_workers) {
		throw InternalException("the build of index type \"%s\" has more workers than it announced", type_info.name);
	}
	auto local = make_uniq<CV2IndexBuildLocalState>(worker_index);
	// The global state is not passed to local init: find the index through the bind data
	auto &index = *bind_data.building_index;
	auto build_info = GetBuildInfo(input.bind_data);
	build_info.worker_index = worker_index;
	build_info.local_state = &local->local_state;
	build_info.can_set_local_state = true;
	auto index_info = index.GetInfo();
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	type_info.build_local_init_cb(Convert(&index_info), Convert(&build_info), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	return std::move(local);
}

static void CV2BuildSink(IndexBuildSinkInput &input, DataChunk &key_chunk, DataChunk &row_chunk) {
	auto &type_info = input.index_info->Cast<CV2IndexTypeInfo>();
	auto &index = *input.global_state.Cast<CV2IndexBuildGlobalState>().index;
	auto &local = input.local_state.Cast<CV2IndexBuildLocalState>();
	auto &row_ids = row_chunk.data[0];
	InvokeBuildCallback(index, input.bind_data, &local,
	                    [&](duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
	                        duckdb_v2_error_info_handle *err) {
		                    type_info.build_sink_cb(info, build, Convert(&key_chunk), Convert(&row_ids), err);
	                    });
}

static void CV2BuildCombine(IndexBuildCombineInput &input) {
	auto &type_info = input.index_info->Cast<CV2IndexTypeInfo>();
	auto &global = input.global_state.Cast<CV2IndexBuildGlobalState>();
	auto &local = input.local_state.Cast<CV2IndexBuildLocalState>();
	{
		lock_guard<mutex> guard(global.combine_lock);
		InvokeBuildCallback(*global.index, input.bind_data, &local,
		                    [&](duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
		                        duckdb_v2_error_info_handle *err) { type_info.build_combine_cb(info, build, err); });
	}
	// The local state of a worker is destroyed after its combine callback
	local.local_state = CV2UserData();
}

static unique_ptr<BoundIndex> CV2BuildFinalize(IndexBuildFinalizeInput &input) {
	auto &type_info = input.index_info->Cast<CV2IndexTypeInfo>();
	auto &global = input.global_state.Cast<CV2IndexBuildGlobalState>();
	InvokeBuildCallback(*global.index, global.bind_data, nullptr,
	                    [&](duckdb_v2_index_info_handle info, duckdb_v2_index_build_info_handle build,
	                        duckdb_v2_error_info_handle *err) { type_info.build_finalize_cb(info, build, err); });
	return std::move(global.index);
}

//! The scan state the scan init callback set
struct CV2IndexScanState : public IndexScanState {
	explicit CV2IndexScanState(CV2UserData state_p) : state(std::move(state_p)) {
	}

	CV2UserData state;
};

//! The scan keys of a scan as the callbacks see them
struct CV2IndexScanKeys {
	explicit CV2IndexScanKeys(const vector<IndexScanKey> &scan_keys) : scan_keys(scan_keys) {
	}

	const vector<IndexScanKey> &scan_keys;
};

static auto Convert(duckdb_v2_index_scan_keys_handle keys) -> CV2IndexScanKeys * {
	return reinterpret_cast<CV2IndexScanKeys *>(keys);
}
static auto Convert(CV2IndexScanKeys *keys) -> duckdb_v2_index_scan_keys_handle {
	return reinterpret_cast<duckdb_v2_index_scan_keys_handle>(keys);
}

static const IndexScanKey &GetScanKey(duckdb_v2_index_scan_keys_handle keys, idx_t index, const char *function_name) {
	auto &scan_keys = Convert(keys)->scan_keys;
	if (index >= scan_keys.size()) {
		throw InvalidInputException("Index out of bounds in %s", function_name);
	}
	return scan_keys[index];
}

//! The scan the scan init callback starts and the scan state it sets
struct CV2IndexScanInitInfo {
	explicit CV2IndexScanInitInfo(const IndexScanInitInput &input)
	    : scan_keys(input.scan_keys), table_rows(input.table_rows), limit(input.limit), order(order_keys) {
		if (input.order) {
			order_keys.push_back(*input.order);
		}
	}

	CV2IndexScanKeys scan_keys;
	idx_t table_rows;
	//! The number of rows an ordered scan should find
	optional_idx limit;
	//! The order of an ordered scan as one scan key, else empty
	vector<IndexScanKey> order_keys;
	CV2IndexScanKeys order;
	//! Set when the callback sets a row limit
	optional_idx row_limit;
	//! Set when the callback sets a scan state
	unique_ptr<CV2IndexScanState> scan_state;
	//! Whether the callback declined the scan
	bool declined = false;
	//! Whether the callback requested the row filter
	bool request_row_filter = false;
};

static auto Convert(duckdb_v2_index_scan_init_info_handle init) -> CV2IndexScanInitInfo * {
	return reinterpret_cast<CV2IndexScanInitInfo *>(init);
}
static auto Convert(CV2IndexScanInitInfo *init) -> duckdb_v2_index_scan_init_info_handle {
	return reinterpret_cast<duckdb_v2_index_scan_init_info_handle>(init);
}

//! One step of a scan as the scan callback sees it
struct CV2IndexScanInfo {
	CV2IndexScanInfo(const IndexScanInput &input, Vector &row_ids)
	    : scan_state(input.state.Cast<CV2IndexScanState>().state.GetData()), row_ids(row_ids),
	      row_filter(input.row_filter) {
	}

	void *scan_state;
	Vector &row_ids;
	//! The row filter the scan init requested, if any
	optional_ptr<const unsafe_vector<row_t>> row_filter;
	//! The number of row ids the callback reported
	idx_t count = 0;
};

static auto Convert(duckdb_v2_index_scan_info_handle scan) -> CV2IndexScanInfo * {
	return reinterpret_cast<CV2IndexScanInfo *>(scan);
}
static auto Convert(CV2IndexScanInfo *scan) -> duckdb_v2_index_scan_info_handle {
	return reinterpret_cast<duckdb_v2_index_scan_info_handle>(scan);
}

static unique_ptr<IndexScanState> CV2IndexScanInit(IndexScanInitInput &input) {
	auto &type_info = input.index_info->Cast<CV2IndexTypeInfo>();
	auto index_info = input.index.Cast<CV2BoundIndex>().GetInfo();
	CV2IndexScanInitInfo init(input);
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(input.context);
	type_info.scan_init_cb(Convert(&index_info), Convert(&init), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (init.declined) {
		return nullptr;
	}
	input.row_limit = init.row_limit;
	input.request_row_filter = init.request_row_filter && input.order;
	if (!init.scan_state) {
		return make_uniq<CV2IndexScanState>(CV2UserData());
	}
	return std::move(init.scan_state);
}

static idx_t CV2IndexScan(IndexScanInput &input, Vector &row_ids) {
	auto &type_info = input.index_info->Cast<CV2IndexTypeInfo>();
	auto index_info = input.index.Cast<CV2BoundIndex>().GetInfo();
	CV2IndexScanInfo scan(input, row_ids);
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(input.context);
	type_info.scan_cb(Convert(&index_info), Convert(&scan), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (scan.count > STANDARD_VECTOR_SIZE) {
		throw InvalidInputException("The scan callback of index type \"%s\" reported %llu row ids, more than the "
		                            "%llu the vector has room for",
		                            type_info.name, scan.count, idx_t(STANDARD_VECTOR_SIZE));
	}
	if (row_ids.GetVectorType() != VectorType::FLAT_VECTOR) {
		throw InvalidInputException("The scan callback of index type \"%s\" must leave the row id vector flat",
		                            type_info.name);
	}
	return scan.count;
}

class CV2IndexType {
public:
	explicit CV2IndexType(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and returns the index type to install on `target`.
	IndexType Build(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "index type");
		if (info.name.empty()) {
			throw InvalidInputException("Index type name cannot be empty.");
		}
		IndexType result;
		result.name = info.name;
		const bool has_scan_cbs = info.scan_init_cb && info.scan_cb;
		const bool any_scan_cb = info.scan_init_cb || info.scan_cb;
		if (any_scan_cb && !has_scan_cbs) {
			throw InvalidInputException(
			    "The scan init and scan callbacks of an index type must be set both or not at all.");
		}
		const bool has_build_cbs =
		    info.build_local_init_cb && info.build_sink_cb && info.build_combine_cb && info.build_finalize_cb;
		const bool any_build_cb =
		    info.build_local_init_cb || info.build_sink_cb || info.build_combine_cb || info.build_finalize_cb;
		if (any_build_cb && !has_build_cbs) {
			throw InvalidInputException("The build local init, sink, combine and finalize callbacks of an index type "
			                            "must be set all or not at all.");
		}
		if (!has_scan_cbs && !strategies.empty()) {
			throw InvalidInputException("Filter strategies require the scan init and scan callbacks of an index type.");
		}
		for (auto &strategy : strategies) {
			if (strategy->filter.function_name.empty()) {
				throw InvalidInputException("A function name must be set for every strategy of an index type.");
			}
			if (strategy->kind == DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER) {
				IndexOrderStrategy order;
				static_cast<IndexFilterStrategy &>(order) = strategy->filter;
				order.descending = strategy->descending;
				order.approximate = strategy->approximate;
				result.AddOrderStrategy(std::move(order));
				continue;
			}
			result.AddFilterStrategy(strategy->filter);
		}
		if (!info.create_cb) {
			if (info.destroy_cb || info.append_cb || info.delete_cb || info.clear_cb || info.size_cb ||
			    info.vacuum_cb || info.serialize_cb || any_scan_cb || any_build_cb) {
				throw InvalidInputException(
				    "A create callback must be set for an index type that has other callbacks.");
			}
		}
		// The registered index type keeps the configuration of this moment
		result.index_info = make_shared_ptr<CV2IndexTypeInfo>(info);
		if (!info.create_cb) {
			return result;
		}
		if (!info.append_cb || !info.delete_cb || !info.clear_cb) {
			throw InvalidInputException(
			    "The append, delete and clear callbacks must be set for an index type that has a create callback.");
		}
		result.create_instance = CV2CreateIndex;
		// An index of the C API keeps no deltas, so CREATE INDEX needs no template instance
		result.may_support_delta_indexes = false;
		if (has_build_cbs) {
			result.build_bind = CV2BuildBind;
			result.build_global_init = CV2BuildGlobalInit;
			result.build_local_init = CV2BuildLocalInit;
			result.build_sink = CV2BuildSink;
			result.build_combine = CV2BuildCombine;
			result.build_finalize = CV2BuildFinalize;
		}
		if (has_scan_cbs) {
			result.scan_init = CV2IndexScanInit;
			result.scan = CV2IndexScan;
		}
		return result;
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	CV2IndexTypeInfo info;
	//! Each strategy keeps its address, as handles to them are handed out
	vector<unique_ptr<CV2IndexStrategy>> strategies;
};

static auto Convert(duckdb_v2_index_type_handle type) -> CV2IndexType * {
	return reinterpret_cast<CV2IndexType *>(type);
}
static auto Convert(CV2IndexType *type) -> duckdb_v2_index_type_handle {
	return reinterpret_cast<duckdb_v2_index_type_handle>(type);
}

static auto Convert(duckdb_v2_index_strategy_handle strategy) -> CV2IndexStrategy * {
	return reinterpret_cast<CV2IndexStrategy *>(strategy);
}
static auto Convert(CV2IndexStrategy *strategy) -> duckdb_v2_index_strategy_handle {
	return reinterpret_cast<duckdb_v2_index_strategy_handle>(strategy);
}

static void VisitIndexes(ClientContext &context, const string &type_name, const Identifier &catalog_name,
                         const Identifier &schema_name, const Identifier &index_name,
                         duckdb_v2_index_visit_callback_fn callback, void *user_data) {
	auto index_type = DBConfig::GetConfig(context).GetIndexTypes().FindByName(type_name);
	if (!index_type) {
		return;
	}
	if (!index_type->index_info || !dynamic_cast<CV2IndexTypeInfo *>(index_type->index_info.get())) {
		throw InvalidInputException("Index type \"%s\" was not registered through the C API", index_type->name);
	}
	// Collect the catalog entries first: the callback runs outside the catalog scan
	vector<reference<DuckIndexEntry>> entries;
	for (auto &schema_ref : Catalog::GetAllSchemas(context)) {
		auto &schema = schema_ref.get();
		auto &catalog = schema.ParentCatalog();
		if (!catalog.IsDuckCatalog()) {
			continue;
		}
		if (!catalog_name.empty() && !(catalog.GetName() == catalog_name)) {
			continue;
		}
		if (!schema_name.empty() && !(schema.name == schema_name)) {
			continue;
		}
		schema.Scan(context, CatalogType::INDEX_ENTRY, [&](CatalogEntry &entry) {
			auto &index_entry = entry.Cast<DuckIndexEntry>();
			if (!StringUtil::CIEquals(index_entry.index_type, index_type->name)) {
				return;
			}
			if (!index_name.empty() && !(index_entry.name == index_name)) {
				return;
			}
			entries.push_back(index_entry);
		});
	}

	for (auto &entry_ref : entries) {
		auto &index_entry = entry_ref.get();
		auto &table_info = index_entry.GetDataTableInfo();
		table_info.BindIndexes(context, index_type->name);
		shared_ptr<IndexEntry> found;
		for (auto entry : table_info.GetIndexes().IndexEntries()) {
			if (entry->IsBuilding() || entry->GetBindState() != IndexBindState::BOUND) {
				continue;
			}
			if (entry->GetName() == index_entry.name && StringUtil::CIEquals(entry->GetIndexType(), index_type->name)) {
				found = entry;
				break;
			}
		}
		if (!found) {
			continue;
		}
		auto handle = found->GetReadHandle<BoundIndex>();
		if (found->GetBindState() != IndexBindState::BOUND) {
			continue;
		}
		CV2IndexTableNames table_names {index_entry.ParentCatalog().GetName(), index_entry.GetSchemaName(),
		                                index_entry.GetTableName()};
		auto index_info = handle->Cast<CV2BoundIndex>().GetInfo();
		index_info.table_names = &table_names;
		bool stop = false;
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		callback(Convert(&index_info), user_data, &stop, &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
		if (stop) {
			return;
		}
	}
}

static const CV2IndexTableNames &GetTableNames(duckdb_v2_index_info_handle info, const char *function_name) {
	auto &table_names = Convert(info)->table_names;
	if (!table_names) {
		throw InvalidInputException("%s is only valid in the visit callback of duckdb_v2_context_visit_indexes",
		                            function_name);
	}
	return *table_names;
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_index_type_create(duckdb_v2_factory_handle factory, duckdb_v2_index_type_handle *type,
                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2IndexType>(Convert(factory)->GetDatabase());
		*type = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_name(duckdb_v2_index_type_handle type, const char *name, idx_t name_length,
                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(type)->info.name = duckdb::string(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_user_data(duckdb_v2_index_type_handle type, duckdb_v2_opaque *data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(type)->info.user_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_create_callback(duckdb_v2_index_type_handle type,
                                                         duckdb_v2_index_type_create_callback_fn callback,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.create_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_destroy_callback(duckdb_v2_index_type_handle type,
                                                          duckdb_v2_index_type_destroy_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.destroy_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_append_callback(duckdb_v2_index_type_handle type,
                                                         duckdb_v2_index_type_append_callback_fn callback,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.append_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_delete_callback(duckdb_v2_index_type_handle type,
                                                         duckdb_v2_index_type_delete_callback_fn callback,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.delete_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_clear_callback(duckdb_v2_index_type_handle type,
                                                        duckdb_v2_index_type_clear_callback_fn callback,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.clear_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_size_callback(duckdb_v2_index_type_handle type,
                                                       duckdb_v2_index_type_size_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.size_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_index_type_set_build_local_init_callback(duckdb_v2_index_type_handle type,
                                                   duckdb_v2_index_type_build_local_init_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.build_local_init_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_build_sink_callback(duckdb_v2_index_type_handle type,
                                                             duckdb_v2_index_type_build_sink_callback_fn callback,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.build_sink_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_build_combine_callback(duckdb_v2_index_type_handle type,
                                                                duckdb_v2_index_type_build_combine_callback_fn callback,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.build_combine_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_index_type_set_build_finalize_callback(duckdb_v2_index_type_handle type,
                                                 duckdb_v2_index_type_build_finalize_callback_fn callback,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.build_finalize_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_vacuum_callback(duckdb_v2_index_type_handle type,
                                                         duckdb_v2_index_type_vacuum_callback_fn callback,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.vacuum_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_serialize_callback(duckdb_v2_index_type_handle type,
                                                            duckdb_v2_index_type_serialize_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.serialize_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_add_strategy(duckdb_v2_index_type_handle type, DUCKDB_V2_INDEX_STRATEGY_KIND kind,
                                                  idx_t strategy_id, duckdb_v2_index_strategy_handle *out_strategy,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(out_strategy);
	*out_strategy = nullptr;
	return WithErrorHandler(err, [&]() {
		if (kind != DUCKDB_V2_INDEX_STRATEGY_KIND_FILTER && kind != DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER) {
			throw duckdb::InvalidInputException("Unknown index strategy kind.");
		}
		auto strategy = duckdb::make_uniq<CV2IndexStrategy>();
		strategy->kind = kind;
		strategy->filter.strategy_id = strategy_id;
		*out_strategy = Convert(strategy.get());
		Convert(type)->strategies.push_back(std::move(strategy));
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_strategy_set_function_schema(duckdb_v2_index_strategy_handle strategy,
                                                             const char *schema, idx_t schema_length,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(strategy);
	DUCKDB_CHECK_STR_ARG(schema, schema_length);
	return WithErrorHandler(err, [&]() {
		auto name = ConvertIdentifierName(schema, schema_length);
		if (name.empty()) {
			throw duckdb::InvalidInputException("The function schema of a strategy cannot be empty.");
		}
		Convert(strategy)->filter.function_schema = duckdb::string(name);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_strategy_set_function_name(duckdb_v2_index_strategy_handle strategy, const char *name,
                                                           idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(strategy);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() {
		auto function_name = ConvertIdentifierName(name, name_length);
		if (function_name.empty()) {
			throw duckdb::InvalidInputException("The function name of a strategy cannot be empty.");
		}
		Convert(strategy)->filter.function_name = duckdb::string(function_name);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_strategy_set_key_argument(duckdb_v2_index_strategy_handle strategy, idx_t position,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(strategy);
	return WithErrorHandler(err, [&]() { Convert(strategy)->filter.key_argument = position; });
}

DUCKDB_V2_ERROR duckdb_v2_index_strategy_add_argument_type(duckdb_v2_index_strategy_handle strategy,
                                                           duckdb_v2_logical_type_handle type,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(strategy);
	return WithErrorHandler(err, [&]() {
		auto &argument_types = Convert(strategy)->filter.argument_types;
		if (!type) {
			// ANY stands for an argument of any type
			argument_types.push_back(duckdb::LogicalType::ANY);
			return;
		}
		auto argument_type = Convert(type);
		argument_types.push_back(*argument_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_strategy_set_descending(duckdb_v2_index_strategy_handle strategy, bool descending,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(strategy);
	return WithErrorHandler(err, [&]() {
		auto &order = *Convert(strategy);
		if (order.kind != DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER) {
			throw duckdb::InvalidInputException("Only an order strategy has a direction.");
		}
		order.descending = descending;
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_strategy_set_approximate(duckdb_v2_index_strategy_handle strategy, bool approximate,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(strategy);
	return WithErrorHandler(err, [&]() {
		auto &order = *Convert(strategy);
		if (order.kind != DUCKDB_V2_INDEX_STRATEGY_KIND_ORDER) {
			throw duckdb::InvalidInputException("Only an order strategy can be approximate.");
		}
		order.approximate = approximate;
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_scan_init_callback(duckdb_v2_index_type_handle type,
                                                            duckdb_v2_index_type_scan_init_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.scan_init_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_index_type_set_scan_callback(duckdb_v2_index_type_handle type,
                                                       duckdb_v2_index_type_scan_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->info.scan_cb = callback; });
}

//----------------------------------------------------------------------------------------------------------------------
// Index info
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_index_info_get_user_data(duckdb_v2_index_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_set_state(duckdb_v2_index_info_handle info, void *state,
                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &index_info = *Convert(info);
		if (!index_info.can_set_state) {
			throw duckdb::InvalidInputException("The state of an index can only be set by the create callback");
		}
		index_info.state = state;
		index_info.state_was_set = true;
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_state(duckdb_v2_index_info_handle info, void **state,
                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(info)->state; });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_index_name(duckdb_v2_index_info_handle info, const char **name,
                                                    idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() { SetStringOut(name, name_length, Convert(info)->name); });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_key_count(duckdb_v2_index_info_handle info, idx_t *count,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->key_types.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_key_type(duckdb_v2_index_info_handle info, idx_t index,
                                                  duckdb_v2_logical_type_handle *type,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &key_types = Convert(info)->key_types;
		if (index >= key_types.size()) {
			throw duckdb::InvalidInputException("Index out of bounds in duckdb_v2_index_info_get_key_type");
		}
		*type = Convert(duckdb::LogicalType(key_types[index]));
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_option_count(duckdb_v2_index_info_handle info, idx_t *count,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->options.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_option_name(duckdb_v2_index_info_handle info, idx_t index, const char **name,
                                                     idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &option = GetIndexOption(*Convert(info), index, "duckdb_v2_index_info_get_option_name");
		SetStringOut(name, name_length, std::string_view(option.first));
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_option_value(duckdb_v2_index_info_handle info, idx_t index,
                                                      duckdb_v2_value_handle *value, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(value);
	*value = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &option = GetIndexOption(*Convert(info), index, "duckdb_v2_index_info_get_option_value");
		*value = Convert(new duckdb::Value(option.second));
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_table_name(duckdb_v2_index_info_handle info, const char **name,
                                                    idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		SetStringOut(name, name_length, GetTableNames(info, "duckdb_v2_index_info_get_table_name").table);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_schema_name(duckdb_v2_index_info_handle info, const char **name,
                                                     idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		SetStringOut(name, name_length, GetTableNames(info, "duckdb_v2_index_info_get_schema_name").schema);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_catalog_name(duckdb_v2_index_info_handle info, const char **name,
                                                      idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		SetStringOut(name, name_length, GetTableNames(info, "duckdb_v2_index_info_get_catalog_name").catalog);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_build_info(duckdb_v2_index_info_handle info,
                                                    duckdb_v2_index_build_info_handle *build,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(build);
	*build = nullptr;
	return WithErrorHandler(err, [&]() {
		auto build_info = Convert(info)->build_info;
		*build = build_info ? Convert(build_info.get()) : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_is_read_only(duckdb_v2_index_info_handle info, bool *read_only,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(read_only);
	return WithErrorHandler(err, [&]() { *read_only = Convert(info)->read_only; });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_is_stored(duckdb_v2_index_info_handle info, bool *stored,
                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stored);
	return WithErrorHandler(err, [&]() { *stored = Convert(info)->stored; });
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_reader(duckdb_v2_index_info_handle info, duckdb_v2_index_reader_handle *reader,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(reader);
	*reader = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &index_info = *Convert(info);
		if (!index_info.can_set_state) {
			throw duckdb::InvalidInputException("The stream of a stored index can only be read by the create callback");
		}
		if (index_info.reader) {
			*reader = Convert(index_info.reader.get());
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_legacy_storage(duckdb_v2_index_info_handle info,
                                                        duckdb_v2_index_legacy_storage_handle *storage,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(storage);
	*storage = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &index_info = *Convert(info);
		if (!index_info.can_set_state) {
			throw duckdb::InvalidInputException(
			    "The storage of a stored index can only be read by the create callback");
		}
		if (index_info.legacy_storage) {
			index_info.legacy_storage->retrieved = true;
			*storage = Convert(index_info.legacy_storage.get());
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_info_get_context(duckdb_v2_index_info_handle info, duckdb_v2_context_handle *context,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(context);
	*context = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &index_info = *Convert(info);
		if (!index_info.context) {
			throw duckdb::InvalidInputException("The context of an index is only known in its create callback");
		}
		*context = Convert(static_cast<CV2Context *>(index_info.context.get()));
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Streams
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_index_writer_write(duckdb_v2_index_writer_handle writer, const void *data, idx_t size,
                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(writer);
	if (size > 0) {
		DUCKDB_CHECK_ARG(data);
	}
	return WithErrorHandler(err, [&]() { Convert(writer)->Write(static_cast<duckdb::const_data_ptr_t>(data), size); });
}

DUCKDB_V2_ERROR duckdb_v2_index_reader_read(duckdb_v2_index_reader_handle reader, void *buffer, idx_t buffer_size,
                                            idx_t *bytes_read, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(reader);
	DUCKDB_CHECK_ARG(bytes_read);
	if (buffer_size > 0) {
		DUCKDB_CHECK_ARG(buffer);
	}
	return WithErrorHandler(err, [&]() {
		*bytes_read = 0;
		*bytes_read = Convert(reader)->Read(static_cast<duckdb::data_ptr_t>(buffer), buffer_size);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_legacy_storage_get_root(duckdb_v2_index_legacy_storage_handle storage, uint64_t *root,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	DUCKDB_CHECK_ARG(root);
	return WithErrorHandler(err, [&]() { *root = Convert(storage)->GetRoot(); });
}

DUCKDB_V2_ERROR duckdb_v2_index_legacy_storage_get_allocator_count(duckdb_v2_index_legacy_storage_handle storage,
                                                                   idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(storage)->GetAllocatorCount(); });
}

DUCKDB_V2_ERROR duckdb_v2_index_legacy_storage_get_segment(duckdb_v2_index_legacy_storage_handle storage,
                                                           idx_t allocator_index, uint64_t pointer, const void **data,
                                                           idx_t *size, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	DUCKDB_CHECK_ARG(data);
	DUCKDB_CHECK_ARG(size);
	return WithErrorHandler(err, [&]() {
		idx_t segment_size = 0;
		auto segment = Convert(storage)->GetSegment(allocator_index, pointer, segment_size);
		*data = segment;
		*size = segment_size;
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Build info
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_index_build_info_set_local_state(duckdb_v2_index_build_info_handle build,
                                                           duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(build);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		auto &build_info = *Convert(build);
		if (!build_info.can_set_local_state) {
			throw duckdb::InvalidInputException(
			    "The local state of a build can only be set by the build local init callback");
		}
		*build_info.local_state = CV2UserData(data->ptr, data->destroy);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_build_info_get_local_state(duckdb_v2_index_build_info_handle build, void **state,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(build);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		auto &local_state = Convert(build)->local_state;
		*state = local_state ? local_state->GetData() : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_build_info_get_worker_index(duckdb_v2_index_build_info_handle build,
                                                            idx_t *worker_index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(build);
	DUCKDB_CHECK_ARG(worker_index);
	return WithErrorHandler(err, [&]() {
		auto &worker = Convert(build)->worker_index;
		if (!worker.IsValid()) {
			throw duckdb::InvalidInputException("The create and build finalize callbacks run for no worker");
		}
		*worker_index = worker.GetIndex();
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_build_info_get_max_workers(duckdb_v2_index_build_info_handle build, idx_t *count,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(build);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(build)->max_workers; });
}

DUCKDB_V2_ERROR duckdb_v2_index_build_info_get_table_row_count(duckdb_v2_index_build_info_handle build, idx_t *count,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(build);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(build)->table_rows; });
}

//----------------------------------------------------------------------------------------------------------------------
// Scan keys
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_index_scan_keys_get_count(duckdb_v2_index_scan_keys_handle keys, idx_t *count,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(keys);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(keys)->scan_keys.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_keys_get_strategy(duckdb_v2_index_scan_keys_handle keys, idx_t index,
                                                       idx_t *strategy_id, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(keys);
	DUCKDB_CHECK_ARG(strategy_id);
	return WithErrorHandler(
	    err, [&]() { *strategy_id = GetScanKey(keys, index, "duckdb_v2_index_scan_keys_get_strategy").strategy_id; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_keys_get_key_index(duckdb_v2_index_scan_keys_handle keys, idx_t index,
                                                        idx_t *key_index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(keys);
	DUCKDB_CHECK_ARG(key_index);
	return WithErrorHandler(
	    err, [&]() { *key_index = GetScanKey(keys, index, "duckdb_v2_index_scan_keys_get_key_index").key_index; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_keys_is_optional(duckdb_v2_index_scan_keys_handle keys, idx_t index,
                                                      bool *optional, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(keys);
	DUCKDB_CHECK_ARG(optional);
	return WithErrorHandler(
	    err, [&]() { *optional = GetScanKey(keys, index, "duckdb_v2_index_scan_keys_is_optional").optional; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_keys_get_argument_count(duckdb_v2_index_scan_keys_handle keys, idx_t index,
                                                             idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(keys);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() {
		*count = GetScanKey(keys, index, "duckdb_v2_index_scan_keys_get_argument_count").arguments.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_keys_get_argument(duckdb_v2_index_scan_keys_handle keys, idx_t index,
                                                       idx_t argument_index, duckdb_v2_value_handle *value,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(keys);
	DUCKDB_CHECK_ARG(value);
	*value = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &arguments = GetScanKey(keys, index, "duckdb_v2_index_scan_keys_get_argument").arguments;
		if (argument_index >= arguments.size()) {
			throw duckdb::InvalidInputException(
			    "Argument index out of bounds in duckdb_v2_index_scan_keys_get_argument");
		}
		*value = Convert(new duckdb::Value(arguments[argument_index]));
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Scan init
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_get_scan_keys(duckdb_v2_index_scan_init_info_handle init,
                                                             duckdb_v2_index_scan_keys_handle *keys,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	DUCKDB_CHECK_ARG(keys);
	*keys = nullptr;
	return WithErrorHandler(err, [&]() { *keys = Convert(&Convert(init)->scan_keys); });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_get_order(duckdb_v2_index_scan_init_info_handle init,
                                                         duckdb_v2_index_scan_keys_handle *order,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	DUCKDB_CHECK_ARG(order);
	*order = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &info = *Convert(init);
		if (!info.order_keys.empty()) {
			*order = Convert(&info.order);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_get_limit(duckdb_v2_index_scan_init_info_handle init, idx_t *limit,
                                                         bool *has_limit, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	DUCKDB_CHECK_ARG(limit);
	DUCKDB_CHECK_ARG(has_limit);
	return WithErrorHandler(err, [&]() {
		auto &info = *Convert(init);
		*has_limit = info.limit.IsValid();
		*limit = info.limit.IsValid() ? info.limit.GetIndex() : 0;
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_request_row_filter(duckdb_v2_index_scan_init_info_handle init,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	return WithErrorHandler(err, [&]() { Convert(init)->request_row_filter = true; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_decline(duckdb_v2_index_scan_init_info_handle init,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	return WithErrorHandler(err, [&]() { Convert(init)->declined = true; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_get_table_row_count(duckdb_v2_index_scan_init_info_handle init,
                                                                   idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(init)->table_rows; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_set_row_limit(duckdb_v2_index_scan_init_info_handle init, idx_t limit,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	return WithErrorHandler(err, [&]() { Convert(init)->row_limit = limit; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_init_info_set_scan_state(duckdb_v2_index_scan_init_info_handle init,
                                                              duckdb_v2_opaque *data,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(init);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(init)->scan_state = duckdb::make_uniq<CV2IndexScanState>(CV2UserData(data->ptr, data->destroy));
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Scan
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_index_scan_info_get_scan_state(duckdb_v2_index_scan_info_handle scan, void **state,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scan);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { *state = Convert(scan)->scan_state; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_info_get_row_ids(duckdb_v2_index_scan_info_handle scan,
                                                      duckdb_v2_vector_handle *row_ids,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scan);
	DUCKDB_CHECK_ARG(row_ids);
	*row_ids = nullptr;
	return WithErrorHandler(err, [&]() { *row_ids = Convert(&Convert(scan)->row_ids); });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_info_get_capacity(duckdb_v2_index_scan_info_handle scan, idx_t *capacity,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scan);
	DUCKDB_CHECK_ARG(capacity);
	return WithErrorHandler(err, [&]() { *capacity = STANDARD_VECTOR_SIZE; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_info_set_count(duckdb_v2_index_scan_info_handle scan, idx_t count,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scan);
	return WithErrorHandler(err, [&]() { Convert(scan)->count = count; });
}

DUCKDB_V2_ERROR duckdb_v2_index_scan_info_get_row_filter(duckdb_v2_index_scan_info_handle scan, const int64_t **row_ids,
                                                         idx_t *count, bool *present,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scan);
	DUCKDB_CHECK_ARG(row_ids);
	DUCKDB_CHECK_ARG(count);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &row_filter = Convert(scan)->row_filter;
		*present = row_filter ? true : false;
		*row_ids = row_filter ? row_filter->data() : nullptr;
		*count = row_filter ? row_filter->size() : 0;
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Visit
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_context_visit_indexes(duckdb_v2_context_handle ctx, const char *type_name,
                                                idx_t type_name_length, const char *catalog, idx_t catalog_length,
                                                const char *schema, idx_t schema_length, const char *index_name,
                                                idx_t index_name_length, duckdb_v2_index_visit_callback_fn callback,
                                                void *user_data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ctx);
	DUCKDB_CHECK_STR_ARG(type_name, type_name_length);
	DUCKDB_CHECK_STR_ARG(catalog, catalog_length);
	DUCKDB_CHECK_STR_ARG(schema, schema_length);
	DUCKDB_CHECK_STR_ARG(index_name, index_name_length);
	DUCKDB_CHECK_ARG(callback);
	return WithErrorHandler(err, [&]() {
		auto type = duckdb::string(ConvertIdentifierName(type_name, type_name_length));
		if (type.empty()) {
			throw duckdb::InvalidInputException("The index type name to visit cannot be empty.");
		}
		duckdb::Identifier catalog_name(duckdb::string(ConvertIdentifierName(catalog, catalog_length)));
		duckdb::Identifier schema_name(duckdb::string(ConvertIdentifierName(schema, schema_length)));
		duckdb::Identifier name(duckdb::string(ConvertIdentifierName(index_name, index_name_length)));
		Convert(ctx)->WithContext([&](duckdb::ClientContext &context) {
			VisitIndexes(context, type, catalog_name, schema_name, name, callback, user_data);
		});
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Register
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_instance_register_index_type(duckdb_v2_instance_handle instance,
                                                       duckdb_v2_index_type_handle type,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &db = *Convert(instance)->GetDatabase().instance;
		auto index_type = Convert(type)->Build(db);
		duckdb::DBConfig::GetConfig(db).GetIndexTypes().RegisterIndexType(index_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_index_type(duckdb_v2_extension_handle extension,
                                                        duckdb_v2_index_type_handle type,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		auto index_type = Convert(type)->Build(loader.GetDatabaseInstance());
		loader.RegisterIndexType(index_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_index_type_destroy(duckdb_v2_index_type_handle *type) {
	return WithErrorHandler(nullptr, [&]() {
		if (!type) {
			return;
		}
		if (*type) {
			delete Convert(*type);
			*type = nullptr;
		}
	});
}
