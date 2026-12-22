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

#include <limits>

#include "thrift/protocol/TCompactProtocol.h"
#include "thrift/transport/TBufferTransports.h"

namespace duckdb {
namespace parquet_v2 {

//! A coalesced range of a file that the scan of a row group reads at once, possibly ahead of decoding it on the I/O
//! pool (see ParquetReadHeads). The bytes stay pinned while the head lives
class ParquetReadHead {
public:
	ParquetReadHead(idx_t offset_p, idx_t size_p) : offset(offset_p), size(size_p) {
	}

	//! Reads the bytes unless they are read already: on an I/O thread, or by the first reader that needs them. The
	//! padding the transport decodes in place with is read along where the file has it
	void Fetch(cxx::FileHandle &handle, idx_t file_size, idx_t padding) {
		std::lock_guard<std::mutex> guard(lock);
		if (range) {
			return;
		}
		const auto padded = offset < file_size ? std::min<idx_t>(size + padding, file_size - offset) : 0;
		range = std::unique_ptr<cxx::PinnedFileRange>(
		    new cxx::PinnedFileRange(handle.ReadPinned(padded, offset, cxx::MemoryTag::PARQUET_READER)));
	}

	//! The bytes [pos, pos + len) of the head when one part of it holds them and `padding` bytes behind them, else
	//! nullptr. Only valid after Fetch
	const_data_ptr_t Find(idx_t pos, idx_t len, idx_t padding) const {
		idx_t part_offset = offset;
		for (idx_t i = 0; i < range->PartCount(); i++) {
			auto part = range->GetPart(i);
			if (pos >= part_offset && pos + len + padding <= part_offset + part.size) {
				return part.data + (pos - part_offset);
			}
			part_offset += part.size;
		}
		return nullptr;
	}

	//! Like Find without padding, also returning where in the file the part that holds the bytes ends
	const_data_ptr_t FindInPart(idx_t pos, idx_t len, idx_t &part_end) const {
		idx_t part_offset = offset;
		for (idx_t i = 0; i < range->PartCount(); i++) {
			auto part = range->GetPart(i);
			if (pos >= part_offset && pos + len <= part_offset + part.size) {
				part_end = part_offset + part.size;
				return part.data + (pos - part_offset);
			}
			part_offset += part.size;
		}
		return nullptr;
	}

	//! Copies [pos, pos + len) of the head into target. Only valid after Fetch
	idx_t CopyTo(idx_t pos, idx_t len, data_ptr_t target) const {
		idx_t part_offset = offset;
		idx_t copied = 0;
		for (idx_t i = 0; i < range->PartCount() && copied < len; i++) {
			auto part = range->GetPart(i);
			const auto want = pos + copied;
			if (want < part_offset + part.size && want >= part_offset) {
				auto take = std::min<idx_t>(part.size - (want - part_offset), len - copied);
				std::memcpy(target + copied, part.data + (want - part_offset), take);
				copied += take;
			}
			part_offset += part.size;
		}
		return copied;
	}

	bool Contains(idx_t pos, idx_t len) const {
		return pos >= offset && pos + len <= offset + size;
	}

	bool IsFetched() {
		std::lock_guard<std::mutex> guard(lock);
		return range != nullptr;
	}

	const idx_t offset;
	const idx_t size;

private:
	std::mutex lock;
	std::unique_ptr<cxx::PinnedFileRange> range;
};

//! The read heads of the row group a scanning thread claimed, in the order they were planned. The heads of the columns
//! of the predicates and those of the other columns may overlap
struct ParquetReadHeads {
	vector<std::shared_ptr<ParquetReadHead>> heads;

	//! The head that holds [pos, pos + len), nullptr when none does: one that is read already, else the newest
	std::shared_ptr<ParquetReadHead> Find(idx_t pos, idx_t len) const {
		std::shared_ptr<ParquetReadHead> unfetched;
		for (idx_t h = heads.size(); h > 0; h--) {
			auto &head = heads[h - 1];
			if (!head->Contains(pos, len)) {
				continue;
			}
			if (head->IsFetched()) {
				return head;
			}
			if (!unfetched) {
				unfetched = head;
			}
		}
		return unfetched;
	}
};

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

	//! Serves [pos, pos + len) from the read head of `heads` that holds it, reading the head first if needed. Returns
	//! false when no head holds the range
	bool PrefetchFromHeads(const Context &context, const std::shared_ptr<const ParquetReadHeads> &heads, idx_t pos,
	                       idx_t len) {
		auto head = heads ? heads->Find(pos, len) : nullptr;
		if (!head) {
			return false;
		}
		ClearPrefetch();
		// a head reads exactly its bytes, as the C++ reader's do: what lies at its end is copied when used
		head->Fetch(handle, file_size, 0);
		idx_t part_end = 0;
		auto data = head->FindInPart(pos, len, part_end);
		if (data) {
			padded_end = part_end - std::min<idx_t>(part_end, PREFETCH_PADDING);
		} else {
			// the range spans parts of the head: copied, zero-padded
			auto target = scratch.Resize(context, len + PREFETCH_PADDING);
			if (head->CopyTo(pos, len, target) != len) {
				throw cxx::IOException(Format(
				    "Could not read enough bytes from file \"%s\": attempted to read %llu bytes from location %llu",
				    path, static_cast<unsigned long long>(len), static_cast<unsigned long long>(pos)));
			}
			std::memset(target + len, 0, PREFETCH_PADDING);
			data = target;
			padded_end = pos + len;
		}
		head_set = heads;
		prefetch_data = data;
		prefetch_start = pos;
		prefetch_len = len;
		return true;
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
		padded_end = std::numeric_limits<idx_t>::max();
		prefetch_data = nullptr;
		pinned.reset();
		head_set.reset();
	}

	//! The prefetched bytes at pos, or nullptr if [pos, pos + len) was not prefetched. PREFETCH_PADDING readable bytes
	//! follow them: bytes too close to the end of a read head are copied for that, valid until the next copy
	const_data_ptr_t GetPrefetched(idx_t pos, idx_t len) {
		if (pos < prefetch_start || pos + len > prefetch_start + prefetch_len) {
			return nullptr;
		}
		auto data = prefetch_data + (pos - prefetch_start);
		if (pos + len <= padded_end) {
			return data;
		}
		if (tail_capacity < len + PREFETCH_PADDING) {
			tail.reset();
			tail_capacity = len + PREFETCH_PADDING;
			tail.reset(new uint8_t[tail_capacity]);
		}
		std::memcpy(tail.get(), data, len);
		std::memset(tail.get() + len, 0, PREFETCH_PADDING);
		return tail.get();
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
	//! The read heads the prefetched bytes are in, kept alive while they are used
	std::shared_ptr<const ParquetReadHeads> head_set;
	cxx::ManagedBuffer scratch {cxx::MemoryTag::PARQUET_READER};
	std::unique_ptr<uint8_t[]> heap;
	idx_t heap_capacity = 0;
	idx_t prefetch_start = 0;
	idx_t prefetch_len = 0;
	//! Where the bytes that PREFETCH_PADDING readable bytes follow in place end
	idx_t padded_end = std::numeric_limits<idx_t>::max();
	//! The copy of prefetched bytes too close to the end of a read head, zero-padded
	std::unique_ptr<uint8_t[]> tail;
	idx_t tail_capacity = 0;
};

using ThriftFileProtocol = duckdb_apache::thrift::protocol::TCompactProtocolT<ThriftFileTransport>;

} // namespace parquet_v2
} // namespace duckdb
