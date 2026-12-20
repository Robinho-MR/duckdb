//===----------------------------------------------------------------------===//
//                         DuckDB
//
// thrift_file_transport.hpp
//
// A Thrift transport that reads a file through the stable API's file handle. A range can be prefetched in one read;
// reads inside it are then served from memory.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "parquet_v2_common.hpp"

#include "thrift/protocol/TCompactProtocol.h"
#include "thrift/transport/TBufferTransports.h"

namespace duckdb {
namespace parquet_v2 {

class ThriftFileTransport : public duckdb_apache::thrift::transport::TVirtualTransport<ThriftFileTransport> {
public:
	ThriftFileTransport(cxx::FileHandle &handle_p, string path_p, idx_t file_size_p)
	    : handle(handle_p), path(std::move(path_p)), file_size(file_size_p) {
	}

	uint32_t read(uint8_t *buf, uint32_t len) {
		if (len > 0 && location >= prefetch_start && location + len <= prefetch_start + prefetch_len) {
			std::memcpy(buf, prefetch_data + (location - prefetch_start), len);
		} else {
			ReadAt(buf, len, location);
		}
		location += len;
		return len;
	}

	//! The readable bytes past the end of a prefetched range, so that its data can be decoded in place
	static constexpr idx_t PREFETCH_PADDING = 16;

	//! Reads [pos, pos + len) into memory, so reads inside it need no I/O. The bytes are pinned in buffer-managed
	//! memory: the external file cache's own blocks when it serves the file, else a block tagged PARQUET_READER
	void Prefetch(const Context &context, idx_t pos, idx_t len) {
		ClearPrefetch();
		// the padding is read along, so that the bytes can be used in place without a copy
		const auto padded = pos < file_size ? std::min<idx_t>(len + PREFETCH_PADDING, file_size - pos) : 0;
		auto range = handle.ReadPinned(padded, pos, cxx::MemoryTag::PARQUET_READER);
		const auto count = range.PartCount();
		const auto first = count > 0 ? range.GetPart(0) : cxx::PinnedFilePart();
		if (count == 1 && first.size >= len + PREFETCH_PADDING) {
			prefetch_data = first.data;
			pinned = std::unique_ptr<cxx::PinnedFileRange>(new cxx::PinnedFileRange(std::move(range)));
		} else {
			// several parts, or the file ends within the padding: copied into one buffer, zero-padded
			idx_t total = 0;
			auto target = scratch.Resize(context, len + PREFETCH_PADDING);
			for (idx_t i = 0; i < count && total < len; i++) {
				auto part = range.GetPart(i);
				auto take = std::min<idx_t>(part.size, len - total);
				std::memcpy(target + total, part.data, take);
				total += take;
			}
			if (total != len) {
				throw cxx::IOException(Format(
				    "Could not read enough bytes from file \"%s\": attempted to read %llu bytes from location %llu",
				    path, static_cast<unsigned long long>(len), static_cast<unsigned long long>(pos)));
			}
			std::memset(target + len, 0, PREFETCH_PADDING);
			prefetch_data = target;
		}
		prefetch_start = pos;
		prefetch_len = len;
	}

	//! Reads [pos, pos + len) into a plain allocation, for reads outside a scan (metadata, page indexes) that have no
	//! context to allocate a block with
	void Prefetch(idx_t pos, idx_t len) {
		ClearPrefetch();
		if (heap_capacity < len + PREFETCH_PADDING) {
			heap.reset();
			heap_capacity = len + PREFETCH_PADDING;
			heap.reset(new uint8_t[heap_capacity]);
		}
		std::memset(heap.get() + len, 0, PREFETCH_PADDING);
		ReadAt(heap.get(), len, pos);
		prefetch_data = heap.get();
		prefetch_start = pos;
		prefetch_len = len;
	}

	//! How much of [pos, pos + len) the external file cache holds; advisory
	cxx::FileCacheState GetCacheState(idx_t pos, idx_t len) const {
		return handle.GetCacheState(pos, len);
	}

	void ClearPrefetch() {
		prefetch_start = 0;
		prefetch_len = 0;
		prefetch_data = nullptr;
		pinned.reset();
	}

	//! The prefetched bytes at pos, or nullptr if [pos, pos + len) was not prefetched. PREFETCH_PADDING readable bytes
	//! follow the prefetched range
	const_data_ptr_t GetPrefetched(idx_t pos, idx_t len) const {
		if (pos >= prefetch_start && pos + len <= prefetch_start + prefetch_len) {
			return prefetch_data + (pos - prefetch_start);
		}
		return nullptr;
	}

	void SetLocation(idx_t location_p) {
		location = location_p;
	}

	idx_t GetLocation() const {
		return location;
	}

	idx_t GetSize() const {
		return file_size;
	}

	const string &GetPath() const {
		return path;
	}

	//! Reads exactly len bytes at pos, throwing like the engine's file system when the file ends before
	void ReadAt(void *buf, idx_t len, idx_t pos) {
		auto read = len == 0 ? 0 : handle.ReadAt(buf, len, pos);
		if (read != len) {
			throw cxx::IOException(
			    Format("Could not read enough bytes from file \"%s\": attempted to read %llu bytes from location %llu",
			           path, static_cast<unsigned long long>(len), static_cast<unsigned long long>(pos)));
		}
	}

private:
	cxx::FileHandle &handle;
	string path;
	idx_t file_size;
	idx_t location = 0;
	//! The prefetched bytes: in the pinned range, or in scratch
	const uint8_t *prefetch_data = nullptr;
	std::unique_ptr<cxx::PinnedFileRange> pinned;
	cxx::ManagedBuffer scratch {cxx::MemoryTag::PARQUET_READER};
	std::unique_ptr<uint8_t[]> heap;
	idx_t heap_capacity = 0;
	idx_t prefetch_start = 0;
	idx_t prefetch_len = 0;
};

using ThriftFileProtocol = duckdb_apache::thrift::protocol::TCompactProtocolT<ThriftFileTransport>;

} // namespace parquet_v2
} // namespace duckdb
