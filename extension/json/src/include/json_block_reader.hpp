//===----------------------------------------------------------------------===//
//                         DuckDB
//
// json_block_reader.hpp
//
// Reading a compressed file at any offset of its decompressed contents, so that a compressed NDJSON file is scanned in
// parallel like an uncompressed one. Built on the decompressor and frame scanner of the stable API: a file made of
// frames that store their decompressed size (e.g. written in blocks) is decompressed frame by frame on every thread;
// any other file is decompressed in order, and the blocks that threads ask for are kept until they were read.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "json_functions.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace duckdb {
namespace json {

using cxx::FileDecompressor;
using cxx::FileFrameScanner;
using cxx::FileHandle;
using cxx::MemoryReservation;

class JSONBlockReader {
public:
	//! The reader of a compressed file, or nothing if the file is not compressed or cannot be read at an offset.
	//! `compression` is the name of the compression as the file system takes it, `block_size` the size of the blocks
	//! that are decompressed in order
	static std::unique_ptr<JSONBlockReader> TryCreate(Context &context, const Value &file, const string &path,
	                                                  const string &compression, idx_t block_size);

	~JSONBlockReader();

	//! Reads up to `size` bytes of the decompressed file at `position`: fewer than `size` only at the end of the file
	idx_t ReadAt(Context &context, char *pointer, idx_t size, idx_t position);

	//! The decompressed size, once the end of the file was reached
	std::optional<idx_t> KnownSize() const;
	//! The size of the compressed file, 0 if it is read front to back
	idx_t CompressedSize() const {
		return compressed_size;
	}
	//! Whether the file cannot be read at an offset (a pipe): it is decompressed front to back, once
	bool FrontToBack() const {
		return compressed_size == 0;
	}
	//! The compressed bytes read so far
	idx_t CompressedProgress() const {
		return std::min<idx_t>(progress.load(), compressed_size);
	}

private:
	struct Frame {
		idx_t compressed_start;
		idx_t compressed_end;
		idx_t decompressed_start;
		idx_t decompressed_end;
	};

	struct Block {
		std::shared_ptr<std::vector<char>> data;
		std::optional<MemoryReservation> reservation;
	};

	JSONBlockReader(FileHandle raw, idx_t compressed_size, string compression, string path, idx_t block_size);

	//! Scans the frames of the file until it is indexed up to the end of the range, and returns the frames that
	//! overlap it. False if the file is not made of frames with a known size: it is then decompressed in order
	bool IndexTo(Context &context, idx_t position, idx_t size, std::vector<Frame> &overlapping, idx_t &indexed_end);
	idx_t ReadFrames(Context &context, char *pointer, idx_t size, idx_t position, const std::vector<Frame> &frames);
	void DecodeFrame(Context &context, const Frame &frame, idx_t skip, char *out, idx_t capacity);
	std::unique_ptr<FileDecompressor> AcquireDecompressor(Context &context);
	void ReleaseDecompressor(std::unique_ptr<FileDecompressor> decompressor);

	idx_t ReadInOrder(Context &context, char *pointer, idx_t size, idx_t position);
	std::shared_ptr<std::vector<char>> GetBlock(Context &context, idx_t block_index);
	void RestartInOrder();
	std::shared_ptr<std::vector<char>> DecodeNextBlock(Context &context);
	//! Reads the next compressed bytes of the stream that is decompressed in order into the input buffer
	void FillInput();

private:
	FileHandle raw;
	idx_t compressed_size;
	string compression;
	string path;
	idx_t block_size;
	std::atomic<idx_t> progress {0};

	//! Decompressing frames independently
	std::mutex index_lock;
	std::optional<FileFrameScanner> scanner;
	std::atomic<bool> in_order {false};
	std::vector<Frame> frames;
	idx_t scanned_to = 0;
	bool index_complete = false;
	std::atomic<bool> known_size_set {false};
	std::atomic<idx_t> known_size {0};
	std::mutex pool_lock;
	std::vector<std::unique_ptr<FileDecompressor>> pool;

	//! Decompressing in order
	std::mutex order_lock;
	std::unique_ptr<FileDecompressor> stream;
	std::vector<uint8_t> input;
	idx_t input_offset = 0;
	idx_t input_size = 0;
	idx_t raw_position = 0;
	//! Whether the end of a file that is read front to back was reached
	bool input_ended = false;
	idx_t next_block = 0;
	bool stream_finished = false;
	idx_t max_cached_blocks;
	std::map<idx_t, Block> cache;
};

} // namespace json
} // namespace duckdb
