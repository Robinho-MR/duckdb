#include "json_block_reader.hpp"

#include <algorithm>
#include <cstring>
#include <thread>

namespace duckdb {
namespace json {

//! The compressed bytes handed to the decoder and the frame scanner at once
static constexpr idx_t INPUT_PIECE_SIZE = 1024 * 1024;
//! The output of the decoder that is skipped is written here
static constexpr idx_t SCRATCH_SIZE = 256 * 1024;

JSONBlockReader::JSONBlockReader(FileHandle raw_p, idx_t compressed_size_p, string compression_p, string path_p,
                                 idx_t block_size_p)
    : raw(std::move(raw_p)), compressed_size(compressed_size_p), compression(std::move(compression_p)),
      path(std::move(path_p)), block_size(block_size_p),
      max_cached_blocks(std::max<idx_t>(8, std::thread::hardware_concurrency() + 4)) {
}

JSONBlockReader::~JSONBlockReader() {
}

std::unique_ptr<JSONBlockReader> JSONBlockReader::TryCreate(Context &context, const Value &file, const string &path,
                                                            const string &compression, idx_t block_size) {
	auto decompressor = context.CreateFileDecompressor(compression, path);
	if (!decompressor) {
		return nullptr;
	}
	auto fs = context.GetFileSystem();
	auto open_options = fs.CreateOpenOptions();
	open_options.SetFlag(cxx::FileFlags::READ).SetFlag(cxx::FileFlags::PARALLEL_ACCESS).SetValues(file);
	auto raw = fs.OpenFile(path, open_options);
	idx_t size = 0;
	try {
		size = raw.Size();
	} catch (std::exception &) {
		// not a file that can be read at an offset, e.g. a pipe
		return nullptr;
	}
	if (size == 0) {
		return nullptr;
	}
	std::unique_ptr<JSONBlockReader> reader(new JSONBlockReader(std::move(raw), size, compression, path, block_size));
	reader->stream = std::make_unique<FileDecompressor>(std::move(*decompressor));
	reader->stream->StartStream();
	reader->input.resize(INPUT_PIECE_SIZE);
	auto scanner = size == 0 ? std::nullopt : context.CreateFileFrameScanner(compression, path);
	if (scanner) {
		reader->scanner.emplace(std::move(*scanner));
	} else {
		reader->in_order = true;
	}
	return reader;
}

std::optional<idx_t> JSONBlockReader::KnownSize() const {
	if (!known_size_set.load()) {
		return std::nullopt;
	}
	return known_size.load();
}

idx_t JSONBlockReader::ReadAt(Context &context, char *pointer, idx_t size, idx_t position) {
	if (size == 0) {
		return 0;
	}
	if (!in_order.load()) {
		std::vector<Frame> overlapping;
		idx_t indexed_end = 0;
		if (IndexTo(context, position, size, overlapping, indexed_end)) {
			if (position >= indexed_end) {
				return 0;
			}
			const idx_t read_size = std::min(size, indexed_end - position);
			ReadFrames(context, pointer, read_size, position, overlapping);
			return read_size;
		}
	}
	return ReadInOrder(context, pointer, size, position);
}

//===--------------------------------------------------------------------===//
// Frames
//===--------------------------------------------------------------------===//
bool JSONBlockReader::IndexTo(Context &context, idx_t position, idx_t size, std::vector<Frame> &overlapping,
                              idx_t &indexed_end) {
	(void)context;
	std::lock_guard<std::mutex> guard(index_lock);
	if (in_order.load()) {
		return false;
	}
	const idx_t wanted_end = position + size;
	std::vector<uint8_t> piece;
	std::vector<cxx::CompressionFrame> found;
	while (!index_complete && (frames.empty() ? 0 : frames.back().decompressed_end) < wanted_end) {
		const idx_t n = std::min<idx_t>(INPUT_PIECE_SIZE, compressed_size - scanned_to);
		if (n == 0) {
			index_complete = true;
			break;
		}
		piece.resize(n);
		raw.ReadAt(piece.data(), n, scanned_to);
		found.clear();
		const bool recognized = scanner->Scan(piece.data(), n, found);
		scanned_to += n;
		progress += n;
		if (!recognized) {
			in_order = true;
			return false;
		}
		for (auto &frame : found) {
			if (!frame.decompressed_size) {
				// the format does not store the size: the decompressed offsets are only known by decompressing
				in_order = true;
				return false;
			}
			const idx_t compressed_start = frames.empty() ? 0 : frames.back().compressed_end;
			const idx_t decompressed_start = frames.empty() ? 0 : frames.back().decompressed_end;
			frames.push_back(Frame {compressed_start, frame.compressed_end, decompressed_start,
			                        decompressed_start + *frame.decompressed_size});
		}
		if (scanned_to == compressed_size) {
			index_complete = true;
		}
	}
	if (index_complete) {
		if (frames.empty() || frames.back().compressed_end != compressed_size) {
			// data after the last frame: decompressing the stream tells what is wrong with it
			in_order = true;
			return false;
		}
		if (!known_size_set.load()) {
			known_size = frames.empty() ? 0 : frames.back().decompressed_end;
			known_size_set = true;
		}
	}
	indexed_end = frames.empty() ? 0 : frames.back().decompressed_end;
	// the frames that overlap [position, wanted_end)
	auto first = std::upper_bound(frames.begin(), frames.end(), position,
	                              [](idx_t value, const Frame &frame) { return value < frame.decompressed_end; });
	for (auto it = first; it != frames.end() && it->decompressed_start < wanted_end; ++it) {
		overlapping.push_back(*it);
	}
	return true;
}

idx_t JSONBlockReader::ReadFrames(Context &context, char *pointer, idx_t size, idx_t position,
                                  const std::vector<Frame> &overlapping) {
	const idx_t end = position + size;
	for (auto &frame : overlapping) {
		const idx_t from = std::max(position, frame.decompressed_start);
		const idx_t to = std::min(end, frame.decompressed_end);
		if (from >= to) {
			continue;
		}
		DecodeFrame(context, frame, from - frame.decompressed_start, pointer + (from - position), to - from);
	}
	return size;
}

std::unique_ptr<FileDecompressor> JSONBlockReader::AcquireDecompressor(Context &context) {
	{
		std::lock_guard<std::mutex> guard(pool_lock);
		if (!pool.empty()) {
			auto result = std::move(pool.back());
			pool.pop_back();
			return result;
		}
	}
	auto decompressor = context.CreateFileDecompressor(compression, path);
	if (!decompressor) {
		throw InvalidInputException("The compression of \"%s\" is not available", path);
	}
	return std::make_unique<FileDecompressor>(std::move(*decompressor));
}

void JSONBlockReader::ReleaseDecompressor(std::unique_ptr<FileDecompressor> decompressor) {
	std::lock_guard<std::mutex> guard(pool_lock);
	pool.push_back(std::move(decompressor));
}

void JSONBlockReader::DecodeFrame(Context &context, const Frame &frame, idx_t skip, char *out, idx_t capacity) {
	auto decompressor = AcquireDecompressor(context);
	decompressor->StartStream();
	std::vector<uint8_t> in(std::min<idx_t>(INPUT_PIECE_SIZE, frame.compressed_end - frame.compressed_start));
	std::vector<uint8_t> scratch;
	idx_t in_offset = 0;
	idx_t in_size = 0;
	idx_t raw_offset = frame.compressed_start;
	idx_t written_total = 0;
	while (written_total < capacity) {
		if (in_offset == in_size && raw_offset < frame.compressed_end) {
			in_size = std::min<idx_t>(in.size(), frame.compressed_end - raw_offset);
			raw.ReadAt(in.data(), in_size, raw_offset);
			raw_offset += in_size;
			in_offset = 0;
		}
		const bool is_last = raw_offset >= frame.compressed_end;
		uint8_t *target;
		idx_t target_capacity;
		if (skip != 0) {
			scratch.resize(SCRATCH_SIZE);
			target = scratch.data();
			target_capacity = std::min<idx_t>(skip, scratch.size());
		} else {
			target = reinterpret_cast<uint8_t *>(out) + written_total;
			target_capacity = capacity - written_total;
		}
		auto step = decompressor->Decode(in.data() + in_offset, in_size - in_offset, target, target_capacity, is_last);
		in_offset += step.consumed;
		if (skip != 0) {
			skip -= step.written;
		} else {
			written_total += step.written;
		}
		if (written_total >= capacity) {
			break;
		}
		if (decompressor->IsFinished() || (step.consumed == 0 && step.written == 0)) {
			throw InvalidInputException("Corrupt compressed file \"%s\": a frame is smaller than it claims", path);
		}
	}
	ReleaseDecompressor(std::move(decompressor));
}

//===--------------------------------------------------------------------===//
// In order
//===--------------------------------------------------------------------===//
idx_t JSONBlockReader::ReadInOrder(Context &context, char *pointer, idx_t size, idx_t position) {
	idx_t total = 0;
	while (total < size) {
		const idx_t current = position + total;
		const idx_t block_index = current / block_size;
		auto block = GetBlock(context, block_index);
		const idx_t offset = current - block_index * block_size;
		if (!block || offset >= block->size()) {
			break;
		}
		const idx_t n = std::min<idx_t>(size - total, block->size() - offset);
		memcpy(pointer + total, block->data() + offset, n);
		total += n;
	}
	return total;
}

void JSONBlockReader::RestartInOrder() {
	if (compressed_size == 0) {
		throw InternalException("A compressed file that is read front to back cannot be read again");
	}
	stream->StartStream();
	input_offset = 0;
	input_size = 0;
	raw_position = 0;
	next_block = 0;
	stream_finished = false;
	input_ended = false;
}

void JSONBlockReader::FillInput() {
	if (compressed_size == 0) {
		const idx_t n = raw.Read(input.data(), input.size());
		input_ended = n == 0;
		input_offset = 0;
		input_size = n;
		progress += n;
		return;
	}
	const idx_t n = std::min<idx_t>(input.size(), compressed_size - raw_position);
	raw.ReadAt(input.data(), n, raw_position);
	raw_position += n;
	input_offset = 0;
	input_size = n;
	progress += n;
}

std::shared_ptr<std::vector<char>> JSONBlockReader::DecodeNextBlock(Context &context) {
	(void)context;
	auto block = std::make_shared<std::vector<char>>();
	if (stream_finished) {
		return block;
	}
	block->resize(block_size);
	idx_t filled = 0;
	while (filled < block_size && !stream_finished) {
		const bool front_to_back = compressed_size == 0;
		if (input_offset == input_size && (front_to_back ? !input_ended : raw_position < compressed_size)) {
			FillInput();
		}
		const bool is_last = front_to_back ? input_ended : raw_position >= compressed_size;
		auto step = stream->Decode(input.data() + input_offset, input_size - input_offset,
		                           reinterpret_cast<uint8_t *>(block->data()) + filled, block_size - filled, is_last);
		input_offset += step.consumed;
		filled += step.written;
		if (stream->IsFinished()) {
			stream_finished = true;
		} else if (step.consumed == 0 && step.written == 0) {
			throw InvalidInputException("Unexpected end of the compressed file \"%s\"", path);
		}
	}
	block->resize(filled);
	return block;
}

std::shared_ptr<std::vector<char>> JSONBlockReader::GetBlock(Context &context, idx_t block_index) {
	std::lock_guard<std::mutex> guard(order_lock);
	auto it = cache.find(block_index);
	if (it != cache.end()) {
		return it->second.data;
	}
	if (block_index < next_block) {
		// the block was dropped before it was asked for: decompress from the start again
		RestartInOrder();
	}
	while (next_block <= block_index) {
		auto data = DecodeNextBlock(context);
		const idx_t index = next_block++;
		if (data->size() < block_size && !known_size_set.load()) {
			known_size = index * block_size + data->size();
			known_size_set = true;
		}
		if (data->empty()) {
			return nullptr;
		}
		Block entry;
		entry.data = data;
		entry.reservation.emplace(context.ReserveMemory(data->size()));
		cache.emplace(index, std::move(entry));
		while (cache.size() > max_cached_blocks) {
			cache.erase(cache.begin());
		}
	}
	it = cache.find(block_index);
	return it == cache.end() ? nullptr : it->second.data;
}

} // namespace json
} // namespace duckdb
