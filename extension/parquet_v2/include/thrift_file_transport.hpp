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
			std::memcpy(buf, prefetch_buffer.get() + (location - prefetch_start), len);
		} else {
			ReadAt(buf, len, location);
		}
		location += len;
		return len;
	}

	//! The zeroed bytes past the end of a prefetched range, so that its data can be decoded in place
	static constexpr idx_t PREFETCH_PADDING = 16;

	//! Reads [pos, pos + len) into memory, so reads inside it need no I/O
	void Prefetch(idx_t pos, idx_t len) {
		prefetch_len = 0;
		prefetch_start = pos;
		// the buffer is kept across column chunks: only the padding is zeroed, the rest is overwritten by the read
		if (prefetch_capacity < len + PREFETCH_PADDING) {
			prefetch_buffer.reset();
			prefetch_capacity = len + PREFETCH_PADDING;
			prefetch_buffer.reset(new uint8_t[prefetch_capacity]);
		}
		std::memset(prefetch_buffer.get() + len, 0, PREFETCH_PADDING);
		ReadAt(prefetch_buffer.get(), len, pos);
		prefetch_len = len;
	}

	void ClearPrefetch() {
		prefetch_start = 0;
		prefetch_len = 0;
	}

	//! The prefetched bytes at pos, or nullptr if [pos, pos + len) was not prefetched. PREFETCH_PADDING zeroed bytes
	//! follow the prefetched range
	const_data_ptr_t GetPrefetched(idx_t pos, idx_t len) const {
		if (pos >= prefetch_start && pos + len <= prefetch_start + prefetch_len) {
			return prefetch_buffer.get() + (pos - prefetch_start);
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
	std::unique_ptr<uint8_t[]> prefetch_buffer;
	idx_t prefetch_capacity = 0;
	idx_t prefetch_start = 0;
	idx_t prefetch_len = 0;
};

using ThriftFileProtocol = duckdb_apache::thrift::protocol::TCompactProtocolT<ThriftFileTransport>;

} // namespace parquet_v2
} // namespace duckdb
