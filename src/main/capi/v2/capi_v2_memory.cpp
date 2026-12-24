#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/buffer/buffer_handle.hpp"
#include "duckdb/storage/storage_info.hpp"

namespace duckdb {
namespace capiv2 {

//! Memory reserved in the buffer manager of a database, released when the reservation is destroyed.
class CV2MemoryReservation {
public:
	CV2MemoryReservation(BufferManager &buffer_manager, idx_t size) : buffer_manager(buffer_manager), size(size) {
	}
	CV2MemoryReservation(const CV2MemoryReservation &) = delete;
	CV2MemoryReservation &operator=(const CV2MemoryReservation &) = delete;
	~CV2MemoryReservation() {
		buffer_manager.FreeReservedMemory(size);
	}

	void Resize(idx_t new_size) {
		if (new_size > static_cast<idx_t>(NumericLimits<int64_t>::Maximum())) {
			throw OutOfMemoryException(
			    "failed to reserve memory data of size %llu bytes: more than can be accounted for", new_size);
		}
		if (new_size > size) {
			buffer_manager.ReserveMemory(new_size - size);
		} else {
			buffer_manager.FreeReservedMemory(size - new_size);
		}
		size = new_size;
	}

	idx_t GetSize() const {
		return size;
	}

private:
	BufferManager &buffer_manager;
	idx_t size;
};

static auto Convert(duckdb_v2_memory_reservation_handle reservation) -> CV2MemoryReservation * {
	return reinterpret_cast<CV2MemoryReservation *>(reservation);
}
static auto Convert(CV2MemoryReservation *reservation) -> duckdb_v2_memory_reservation_handle {
	return reinterpret_cast<duckdb_v2_memory_reservation_handle>(reservation);
}

//! Mapped by name: the V2 values are fixed, while the engine's may be reordered.
MemoryTag ConvertMemoryTag(DUCKDB_V2_MEMORY_TAG tag) {
	switch (tag) {
	case DUCKDB_V2_MEMORY_TAG_BASE_TABLE:
		return MemoryTag::BASE_TABLE;
	case DUCKDB_V2_MEMORY_TAG_HASH_TABLE:
		return MemoryTag::HASH_TABLE;
	case DUCKDB_V2_MEMORY_TAG_PARQUET_READER:
		return MemoryTag::PARQUET_READER;
	case DUCKDB_V2_MEMORY_TAG_CSV_READER:
		return MemoryTag::CSV_READER;
	case DUCKDB_V2_MEMORY_TAG_ORDER_BY:
		return MemoryTag::ORDER_BY;
	case DUCKDB_V2_MEMORY_TAG_ART_INDEX:
		return MemoryTag::ART_INDEX;
	case DUCKDB_V2_MEMORY_TAG_COLUMN_DATA:
		return MemoryTag::COLUMN_DATA;
	case DUCKDB_V2_MEMORY_TAG_METADATA:
		return MemoryTag::METADATA;
	case DUCKDB_V2_MEMORY_TAG_OVERFLOW_STRINGS:
		return MemoryTag::OVERFLOW_STRINGS;
	case DUCKDB_V2_MEMORY_TAG_IN_MEMORY_TABLE:
		return MemoryTag::IN_MEMORY_TABLE;
	case DUCKDB_V2_MEMORY_TAG_ALLOCATOR:
		return MemoryTag::ALLOCATOR;
	case DUCKDB_V2_MEMORY_TAG_EXTENSION:
		return MemoryTag::EXTENSION;
	case DUCKDB_V2_MEMORY_TAG_TRANSACTION:
		return MemoryTag::TRANSACTION;
	case DUCKDB_V2_MEMORY_TAG_EXTERNAL_FILE_CACHE:
		return MemoryTag::EXTERNAL_FILE_CACHE;
	case DUCKDB_V2_MEMORY_TAG_WINDOW:
		return MemoryTag::WINDOW;
	case DUCKDB_V2_MEMORY_TAG_OBJECT_CACHE:
		return MemoryTag::OBJECT_CACHE;
	default:
		// Includes MEMORY_TAG_INVALID, which names no tag.
		throw InvalidInputException("'%d' is not a memory tag.", static_cast<int>(tag));
	}
}

//! A block of the buffer manager of a database, freed once neither the handle nor a pin holds it.
struct CV2BufferBlock {
	CV2BufferBlock(BufferManager &buffer_manager, shared_ptr<BlockHandle> block)
	    : buffer_manager(buffer_manager), block(std::move(block)) {
	}

	BufferManager &buffer_manager;
	shared_ptr<BlockHandle> block;
};

//! A pin of a block: its BufferHandle keeps the block in memory and alive.
struct CV2BufferPin {
	explicit CV2BufferPin(BufferHandle handle) : handle(std::move(handle)) {
	}

	BufferHandle handle;
};

static auto Convert(duckdb_v2_buffer_block_handle block) -> CV2BufferBlock * {
	return reinterpret_cast<CV2BufferBlock *>(block);
}
static auto Convert(CV2BufferBlock *block) -> duckdb_v2_buffer_block_handle {
	return reinterpret_cast<duckdb_v2_buffer_block_handle>(block);
}
static auto Convert(duckdb_v2_buffer_pin_handle pin) -> CV2BufferPin * {
	return reinterpret_cast<CV2BufferPin *>(pin);
}
static auto Convert(CV2BufferPin *pin) -> duckdb_v2_buffer_pin_handle {
	return reinterpret_cast<duckdb_v2_buffer_pin_handle>(pin);
}

//! From this size, header and payload of a block fill a power of two, as the built-in readers' buffers do: the memory
//! of a freed block is then reused as it is rather than trimmed to the next size.
static constexpr idx_t ROUNDED_BLOCK_THRESHOLD = 131072;
static constexpr idx_t ROUNDED_BLOCK_LIMIT = idx_t(1) << 62;

static BufferHandle AllocateBlock(BufferManager &buffer_manager, Context &context, MemoryTag tag, idx_t size) {
	if (size >= ROUNDED_BLOCK_THRESHOLD && size <= ROUNDED_BLOCK_LIMIT) {
		const auto header_size = Storage::DEFAULT_BLOCK_HEADER_SIZE;
		try {
			return buffer_manager.Allocate(context, tag, NextPowerOfTwo(size + header_size) - header_size, false);
		} catch (const OutOfMemoryException &) {
			// the size asked for may still fit
		}
	}
	return buffer_manager.Allocate(context, tag, size, false);
}

} // namespace capiv2
} // namespace duckdb

//----------------------------------------------------------------------------------------------------------------------
// Public API
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_context_reserve_memory(duckdb_v2_context_handle context, idx_t size,
                                                 duckdb_v2_memory_reservation_handle *reservation,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(reservation);
	*reservation = nullptr;
	DUCKDB_CHECK_ARG(context);
	return WithErrorHandler(err, [&]() {
		auto &buffer_manager = duckdb::BufferManager::GetBufferManager(Convert(context)->factory.GetDatabase());
		// the handle owns the memory from the moment it is reserved
		auto result = duckdb::make_uniq<CV2MemoryReservation>(buffer_manager, 0);
		result->Resize(size);
		*reservation = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_memory_reservation_resize(duckdb_v2_memory_reservation_handle reservation, idx_t size,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(reservation);
	return WithErrorHandler(err, [&]() { Convert(reservation)->Resize(size); });
}

DUCKDB_V2_ERROR duckdb_v2_memory_reservation_get_size(duckdb_v2_memory_reservation_handle reservation, idx_t *size,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(size);
	*size = 0;
	DUCKDB_CHECK_ARG(reservation);
	return WithErrorHandler(err, [&]() { *size = Convert(reservation)->GetSize(); });
}

DUCKDB_V2_ERROR duckdb_v2_memory_reservation_destroy(duckdb_v2_memory_reservation_handle *reservation) {
	if (reservation && *reservation) {
		delete Convert(*reservation);
		*reservation = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_context_buffer_allocate(duckdb_v2_context_handle context, DUCKDB_V2_MEMORY_TAG tag,
                                                  idx_t size, duckdb_v2_buffer_block_handle *block,
                                                  duckdb_v2_buffer_pin_handle *pin, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(block);
	DUCKDB_CHECK_ARG(pin);
	*block = nullptr;
	*pin = nullptr;
	DUCKDB_CHECK_ARG(context);
	return WithErrorHandler(err, [&]() {
		auto engine_tag = ConvertMemoryTag(tag);
		auto &ctx = *Convert(context);
		auto &buffer_manager = duckdb::BufferManager::GetBufferManager(ctx.factory.GetDatabase());
		// allocated through the buffer manager of the client, which counts it in the query's profile; spilled to the
		// temporary directory rather than dropped, so the contents survive being unpinned
		auto &client = ctx.context.GetContext();
		auto handle = AllocateBlock(client.GetBufferManager(), client, engine_tag, size);
		auto result_block = duckdb::make_uniq<CV2BufferBlock>(buffer_manager, handle.GetBlockHandle());
		auto result_pin = duckdb::make_uniq<CV2BufferPin>(std::move(handle));
		*block = Convert(result_block.release());
		*pin = Convert(result_pin.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_buffer_block_pin(duckdb_v2_buffer_block_handle block, duckdb_v2_buffer_pin_handle *pin,
                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(pin);
	*pin = nullptr;
	DUCKDB_CHECK_ARG(block);
	return WithErrorHandler(err, [&]() {
		auto &b = *Convert(block);
		auto block_handle = b.block;
		auto result = duckdb::make_uniq<CV2BufferPin>(b.buffer_manager.Pin(block_handle));
		*pin = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_buffer_pin_get_data(duckdb_v2_buffer_pin_handle pin, void **data, idx_t *size,
                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(data);
	DUCKDB_CHECK_ARG(size);
	*data = nullptr;
	*size = 0;
	DUCKDB_CHECK_ARG(pin);
	return WithErrorHandler(err, [&]() {
		auto &handle = Convert(pin)->handle;
		*data = handle.GetDataMutable();
		*size = handle.GetFileBuffer().Size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_buffer_pin_destroy(duckdb_v2_buffer_pin_handle *pin) {
	if (pin && *pin) {
		delete Convert(*pin);
		*pin = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_buffer_block_destroy(duckdb_v2_buffer_block_handle *block) {
	if (block && *block) {
		delete Convert(*block);
		*block = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}
