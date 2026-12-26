#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/file_compression_function.hpp"

namespace duckdb {
namespace capiv2 {

//! How a handle's calls obtain a transaction, as the context handle it was created with does: the handle outlives it.
class CV2CodecContext {
public:
	explicit CV2CodecContext(CV2Context &context) : client(context.context), locks_client(context.LocksClient()) {
	}

	//! Runs `fn` with a transaction active on the client.
	void Run(const std::function<void()> &fn) {
		if (locks_client) {
			client.RunFunctionInTransaction(fn);
		} else {
			RunInClientTransaction(client, fn);
		}
	}

	ClientContext &client;
	bool locks_client;
};

//! A decompressor of one codec, with the shared functions it runs. A codec that only decompresses blocks of a known
//! size has no stream function.
class CV2FileDecompressor {
public:
	CV2FileDecompressor(CV2Context &context_p, string codec_p, shared_ptr<const ScalarFunction> function_p,
	                    string path_p)
	    : context(context_p), codec(std::move(codec_p)), function(std::move(function_p)), path(std::move(path_p)) {
		if (function) {
			executor = make_uniq<FileDecompressionExecutor>(context.client, *function, path);
		}
	}

	void StartStream() {
		CheckStream();
		context.Run([&]() {
			if (failed) {
				// a failed decode can leave the state of the codec behind: start over with a new one
				executor = make_uniq<FileDecompressionExecutor>(context.client, *function, path);
				failed = false;
			}
			executor->StartStream();
			started = true;
		});
	}

	idx_t Decode(const_data_ptr_t &in, const_data_ptr_t in_end, data_ptr_t out, idx_t capacity, bool is_last) {
		CheckStream();
		if (!started || failed) {
			throw InvalidInputException("Call duckdb_v2_file_decompressor_start_stream before decoding a stream%s",
			                            failed ? ": decoding the last one failed" : "");
		}
		if (executor->Finished()) {
			throw InvalidInputException("The stream is finished: call duckdb_v2_file_decompressor_start_stream to "
			                            "decode the next one");
		}
		// a call decodes a prefix of its input, which a codec takes in pieces of at most 4 GiB
		const auto max_input = static_cast<idx_t>(NumericLimits<uint32_t>::Maximum());
		const auto bounded_end = NumericCast<idx_t>(in_end - in) > max_input ? in + max_input : in_end;
		const bool bounded_last = is_last && bounded_end == in_end;
		idx_t written = 0;
		try {
			context.Run([&]() { written = executor->Decode(in, bounded_end, out, capacity, bounded_last); });
		} catch (...) {
			failed = true;
			throw;
		}
		return written;
	}

	bool Finished() const {
		return executor && executor->Finished();
	}

	//! Decompresses one complete block into exactly out_size bytes
	void DecompressBlock(const_data_ptr_t in, idx_t in_size, data_ptr_t out, idx_t out_size) {
		context.Run([&]() {
			if (!block_executor && !block_checked) {
				block_checked = true;
				auto sized = FileCompressionFunction::GetSizedDecompress(context.client, codec);
				if (sized) {
					sized_function = std::move(sized);
					block_executor = make_uniq<BlockDecompressionExecutor>(context.client, *sized_function);
				}
			}
			if (block_executor) {
				block_executor->Decompress(in, in_size, out, out_size);
				return;
			}
			DecompressBlockWithStream(in, in_size, out, out_size);
		});
	}

private:
	void CheckStream() const {
		if (!function) {
			throw InvalidInputException("The compression '%s' only decompresses blocks: use "
			                            "duckdb_v2_file_decompressor_decompress_block",
			                            codec);
		}
	}

	//! Runs a stream decoder of its own over the block, so that the stream state is left alone
	void DecompressBlockWithStream(const_data_ptr_t in, idx_t in_size, data_ptr_t out, idx_t out_size) {
		D_ASSERT(function);
		FileDecompressionExecutor block_stream(context.client, *function, path);
		block_stream.StartStream();
		auto cursor = in;
		const auto end = in + in_size;
		idx_t total = 0;
		idx_t calls_without_progress = 0;
		while (!block_stream.Finished()) {
			data_t spill;
			const bool full = total >= out_size;
			auto before = cursor;
			auto written =
			    block_stream.Decode(cursor, end, full ? &spill : out + total, full ? 1 : out_size - total, true);
			if (full && written > 0) {
				throw InvalidInputException("The block decompresses to more than the %llu bytes expected", out_size);
			}
			total += written;
			calls_without_progress = written == 0 && cursor == before ? calls_without_progress + 1 : 0;
			if (calls_without_progress > 1) {
				throw InvalidInputException("The block is not a complete compressed stream");
			}
		}
		if (total != out_size) {
			throw InvalidInputException("The block decompresses to %llu bytes instead of the %llu bytes expected",
			                            total, out_size);
		}
	}

	CV2CodecContext context;
	string codec;
	shared_ptr<const ScalarFunction> function;
	string path;
	unique_ptr<FileDecompressionExecutor> executor;
	bool started = false;
	bool failed = false;
	//! Decompresses blocks with the function of the codec for blocks of a known size, if it has one
	shared_ptr<const ScalarFunction> sized_function;
	unique_ptr<BlockDecompressionExecutor> block_executor;
	bool block_checked = false;
};

//! A frame scanner of one codec, holding the frames of its last scan.
class CV2FileFrameScanner {
public:
	CV2FileFrameScanner(CV2Context &context_p, shared_ptr<const ScalarFunction> function_p)
	    : context(context_p), function(std::move(function_p)), executor(context.client, *function) {
	}

	CV2CodecContext context;
	shared_ptr<const ScalarFunction> function;
	FileFrameScanExecutor executor;
	vector<FileCompressionFrame> frames;
};

//! A compressor of one codec, holding the result of its last call. Writes the frames of a file, as the file system
//! does, so that a reader can decompress them in parallel, or single blocks
class CV2FileCompressor {
public:
	CV2FileCompressor(CV2Context &context_p, string codec_p, shared_ptr<const ScalarFunction> function_p)
	    : context(context_p), codec(std::move(codec_p)), function(std::move(function_p)),
	      executor(make_uniq<BlockCompressionExecutor>(context.client, *function, optional<int32_t>(), true)),
	      frame_size(FileCompressionFunction::GetFrameSize(*function)) {
	}

	//! Compresses the data as frames of the codec's frame size
	void Compress(const_data_ptr_t data, idx_t size) {
		output_data = nullptr;
		output_size = 0;
		if (size <= frame_size) {
			// a single frame: the result of the executor is the output
			single = executor->Compress(data, size);
			output_data = single.GetData();
			output_size = single.GetSize();
			return;
		}
		frames.clear();
		for (idx_t offset = 0; offset < size; offset += frame_size) {
			auto frame = executor->Compress(data + offset, MinValue<idx_t>(frame_size, size - offset));
			frames.append(frame.GetData(), frame.GetSize());
		}
		executor->Release();
		output_data = frames.data();
		output_size = frames.size();
	}

	//! Compresses the data as one complete stream
	void CompressBlock(const_data_ptr_t data, idx_t size) {
		output_data = nullptr;
		output_size = 0;
		if (!block_executor) {
			auto &block_function = level.has_value() ? *level_function : *function;
			block_executor = make_uniq<BlockCompressionExecutor>(context.client, block_function, level, false);
		}
		single = block_executor->Compress(data, size);
		output_data = single.GetData();
		output_size = single.GetSize();
	}

	void SetLevel(int32_t new_level) {
		if (!level_function) {
			level_function = FileCompressionFunction::GetCompress(context.client, codec, true);
			if (!level_function) {
				throw InvalidInputException("The compression '%s' takes no compression level", codec);
			}
		}
		level = new_level;
		output_data = nullptr;
		output_size = 0;
		executor = make_uniq<BlockCompressionExecutor>(context.client, *level_function, level, true);
		block_executor.reset();
	}

	CV2CodecContext context;
	string codec;
	shared_ptr<const ScalarFunction> function;
	//! The compress function that takes a level, once a level was set
	shared_ptr<const ScalarFunction> level_function;
	optional<int32_t> level;
	unique_ptr<BlockCompressionExecutor> executor;
	unique_ptr<BlockCompressionExecutor> block_executor;
	idx_t frame_size;
	//! The output of the last call: the result of an executor for a single frame or block, else the frames joined
	string_t single;
	string frames;
	const char *output_data = nullptr;
	idx_t output_size = 0;
};

//! The codec of a file, empty if the file is not compressed. Fails for a compression nothing provides, as opening
//! the file would
static duckdb::string FindCodecOrThrow(duckdb::ClientContext &client, const char *compression, idx_t compression_length,
                                       const duckdb::string &path, bool for_writing) {
	duckdb::FileCompressionType type(duckdb::string(compression, compression_length));
	return duckdb::VirtualFileSystem::FindCodec(client, type, path, for_writing);
}

//! The codec a compression names explicitly when the codec only works on blocks (e.g. snappy), which the file system
//! does not accept for files. Empty for any other compression
static duckdb::string FindBlockCodec(duckdb::ClientContext &client, const char *compression, idx_t compression_length,
                                     bool for_writing) {
	duckdb::FileCompressionType type(duckdb::string(compression, compression_length));
	if (type.IsUncompressed() || type.IsAutoDetect()) {
		return duckdb::string();
	}
	auto codec = type.ToString();
	auto block_function = for_writing ? duckdb::FileCompressionFunction::GetCompress(client, codec, false)
	                                  : duckdb::FileCompressionFunction::GetSizedDecompress(client, codec);
	if (duckdb::FileCompressionFunction::Exists(client, codec) || !block_function) {
		return duckdb::string();
	}
	return codec;
}

//! A codec takes its input in pieces of at most 4 GiB
static void CheckInputSize(idx_t size) {
	if (size > static_cast<idx_t>(duckdb::NumericLimits<uint32_t>::Maximum())) {
		throw duckdb::InvalidInputException("The input of %llu bytes is larger than the 4 GiB a call can take", size);
	}
}

static auto Convert(duckdb_v2_file_compressor_handle handle) -> CV2FileCompressor * {
	return reinterpret_cast<CV2FileCompressor *>(handle);
}
static auto Convert(CV2FileCompressor *handle) -> duckdb_v2_file_compressor_handle {
	return reinterpret_cast<duckdb_v2_file_compressor_handle>(handle);
}
static auto Convert(duckdb_v2_file_decompressor_handle handle) -> CV2FileDecompressor * {
	return reinterpret_cast<CV2FileDecompressor *>(handle);
}
static auto Convert(CV2FileDecompressor *handle) -> duckdb_v2_file_decompressor_handle {
	return reinterpret_cast<duckdb_v2_file_decompressor_handle>(handle);
}
static auto Convert(duckdb_v2_file_frame_scanner_handle handle) -> CV2FileFrameScanner * {
	return reinterpret_cast<CV2FileFrameScanner *>(handle);
}
static auto Convert(CV2FileFrameScanner *handle) -> duckdb_v2_file_frame_scanner_handle {
	return reinterpret_cast<duckdb_v2_file_frame_scanner_handle>(handle);
}

} // namespace capiv2
} // namespace duckdb

//----------------------------------------------------------------------------------------------------------------------
// Public API
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_file_decompressor_create(duckdb_v2_context_handle context, const char *compression,
                                                   idx_t compression_length, const char *path, idx_t path_length,
                                                   duckdb_v2_file_decompressor_handle *decompressor,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(decompressor);
	*decompressor = nullptr;
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_STR_ARG(compression, compression_length);
	DUCKDB_CHECK_STR_ARG(path, path_length);
	return WithErrorHandler(err, [&]() {
		auto &context_handle = *Convert(context);
		context_handle.WithContext([&](duckdb::ClientContext &client) {
			duckdb::string path_str(path, path_length);
			auto codec = FindBlockCodec(client, compression, compression_length, false);
			if (codec.empty()) {
				codec = FindCodecOrThrow(client, compression, compression_length, path_str, false);
			}
			if (codec.empty()) {
				return;
			}
			auto function = duckdb::FileCompressionFunction::GetStreamDecompress(client, codec);
			if (!function && !duckdb::FileCompressionFunction::GetSizedDecompress(client, codec)) {
				throw duckdb::InvalidInputException("The compression '%s' cannot be decompressed.", codec);
			}
			*decompressor =
			    Convert(new CV2FileDecompressor(context_handle, codec, std::move(function), std::move(path_str)));
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_decompressor_start_stream(duckdb_v2_file_decompressor_handle decompressor,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(decompressor);
	return WithErrorHandler(err, [&]() { Convert(decompressor)->StartStream(); });
}

DUCKDB_V2_ERROR duckdb_v2_file_decompressor_decode(duckdb_v2_file_decompressor_handle decompressor, const uint8_t *in,
                                                   idx_t in_size, uint8_t *out, idx_t out_capacity, bool is_last,
                                                   idx_t *consumed, idx_t *written, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(consumed);
	DUCKDB_CHECK_ARG(written);
	*consumed = 0;
	*written = 0;
	DUCKDB_CHECK_ARG(decompressor);
	if ((!in && in_size) || (!out && out_capacity)) {
		return duckdb::capiv2::NullArgumentError(err, __func__, !in && in_size ? "in" : "out");
	}
	return WithErrorHandler(err, [&]() {
		auto cursor = reinterpret_cast<duckdb::const_data_ptr_t>(in);
		auto end = cursor + in_size;
		*written = Convert(decompressor)
		               ->Decode(cursor, end, reinterpret_cast<duckdb::data_ptr_t>(out), out_capacity, is_last);
		*consumed = duckdb::NumericCast<idx_t>(cursor - reinterpret_cast<duckdb::const_data_ptr_t>(in));
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_decompressor_is_finished(duckdb_v2_file_decompressor_handle decompressor, bool *finished,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(finished);
	*finished = false;
	DUCKDB_CHECK_ARG(decompressor);
	*finished = Convert(decompressor)->Finished();
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_file_decompressor_decompress_block(duckdb_v2_file_decompressor_handle decompressor,
                                                             const uint8_t *in, idx_t in_size, uint8_t *out,
                                                             idx_t out_size, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(decompressor);
	if ((!in && in_size) || (!out && out_size)) {
		return duckdb::capiv2::NullArgumentError(err, __func__, !in && in_size ? "in" : "out");
	}
	return WithErrorHandler(err, [&]() {
		CheckInputSize(in_size);
		Convert(decompressor)
		    ->DecompressBlock(reinterpret_cast<duckdb::const_data_ptr_t>(in), in_size,
		                      reinterpret_cast<duckdb::data_ptr_t>(out), out_size);
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_decompressor_destroy(duckdb_v2_file_decompressor_handle *decompressor) {
	if (decompressor && *decompressor) {
		delete Convert(*decompressor);
		*decompressor = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_file_frame_scanner_create(duckdb_v2_context_handle context, const char *compression,
                                                    idx_t compression_length, const char *path, idx_t path_length,
                                                    duckdb_v2_file_frame_scanner_handle *scanner,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scanner);
	*scanner = nullptr;
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_STR_ARG(compression, compression_length);
	DUCKDB_CHECK_STR_ARG(path, path_length);
	return WithErrorHandler(err, [&]() {
		auto &context_handle = *Convert(context);
		context_handle.WithContext([&](duckdb::ClientContext &client) {
			auto codec =
			    FindCodecOrThrow(client, compression, compression_length, duckdb::string(path, path_length), false);
			if (codec.empty()) {
				return;
			}
			auto function = duckdb::FileCompressionFunction::GetFrames(client, codec);
			if (!function) {
				return;
			}
			*scanner = Convert(new CV2FileFrameScanner(context_handle, std::move(function)));
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_frame_scanner_scan(duckdb_v2_file_frame_scanner_handle scanner, const uint8_t *data,
                                                  idx_t size, bool *recognized, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(recognized);
	*recognized = false;
	DUCKDB_CHECK_ARG(scanner);
	if (!data && size) {
		return duckdb::capiv2::NullArgumentError(err, __func__, "data");
	}
	return WithErrorHandler(err, [&]() {
		CheckInputSize(size);
		auto &state = *Convert(scanner);
		state.frames.clear();
		state.context.Run([&]() {
			*recognized = state.executor.Scan(reinterpret_cast<duckdb::const_data_ptr_t>(data), size, state.frames);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_frame_scanner_get_frame_count(duckdb_v2_file_frame_scanner_handle scanner, idx_t *count,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(count);
	*count = 0;
	DUCKDB_CHECK_ARG(scanner);
	*count = Convert(scanner)->frames.size();
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_file_frame_scanner_get_frame(duckdb_v2_file_frame_scanner_handle scanner, idx_t index,
                                                       idx_t *compressed_end, bool *has_decompressed_size,
                                                       idx_t *decompressed_size, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(scanner);
	DUCKDB_CHECK_ARG(compressed_end);
	DUCKDB_CHECK_ARG(has_decompressed_size);
	DUCKDB_CHECK_ARG(decompressed_size);
	return WithErrorHandler(err, [&]() {
		auto &frames = Convert(scanner)->frames;
		if (index >= frames.size()) {
			throw duckdb::InvalidInputException("Frame index %llu is out of range, the last scan found %llu frames",
			                                    index, frames.size());
		}
		auto &frame = frames[index];
		*compressed_end = frame.compressed_end;
		*has_decompressed_size = frame.decompressed_size.IsValid();
		*decompressed_size = frame.decompressed_size.IsValid() ? frame.decompressed_size.GetIndex() : 0;
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_frame_scanner_destroy(duckdb_v2_file_frame_scanner_handle *scanner) {
	if (scanner && *scanner) {
		delete Convert(*scanner);
		*scanner = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_file_compressor_create(duckdb_v2_context_handle context, const char *compression,
                                                 idx_t compression_length, const char *path, idx_t path_length,
                                                 duckdb_v2_file_compressor_handle *compressor,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(compressor);
	*compressor = nullptr;
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_STR_ARG(compression, compression_length);
	DUCKDB_CHECK_STR_ARG(path, path_length);
	return WithErrorHandler(err, [&]() {
		auto &context_handle = *Convert(context);
		context_handle.WithContext([&](duckdb::ClientContext &client) {
			auto codec = FindBlockCodec(client, compression, compression_length, true);
			if (codec.empty()) {
				codec =
				    FindCodecOrThrow(client, compression, compression_length, duckdb::string(path, path_length), true);
			}
			if (codec.empty()) {
				return;
			}
			auto function = duckdb::FileCompressionFunction::GetCompress(client, codec, false);
			if (!function) {
				throw duckdb::InvalidInputException("The compression '%s' cannot compress.", codec);
			}
			*compressor = Convert(new CV2FileCompressor(context_handle, codec, std::move(function)));
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_compressor_compress(duckdb_v2_file_compressor_handle compressor, const uint8_t *data,
                                                   idx_t size, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(compressor);
	if (!data && size) {
		return duckdb::capiv2::NullArgumentError(err, __func__, "data");
	}
	return WithErrorHandler(err, [&]() {
		auto &state = *Convert(compressor);
		state.context.Run([&]() { state.Compress(reinterpret_cast<duckdb::const_data_ptr_t>(data), size); });
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_compressor_set_level(duckdb_v2_file_compressor_handle compressor, int32_t level,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(compressor);
	return WithErrorHandler(err, [&]() {
		auto &state = *Convert(compressor);
		state.context.Run([&]() { state.SetLevel(level); });
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_compressor_compress_block(duckdb_v2_file_compressor_handle compressor,
                                                         const uint8_t *data, idx_t size,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(compressor);
	if (!data && size) {
		return duckdb::capiv2::NullArgumentError(err, __func__, "data");
	}
	return WithErrorHandler(err, [&]() {
		CheckInputSize(size);
		auto &state = *Convert(compressor);
		state.context.Run([&]() { state.CompressBlock(reinterpret_cast<duckdb::const_data_ptr_t>(data), size); });
	});
}

DUCKDB_V2_ERROR duckdb_v2_file_compressor_get_output(duckdb_v2_file_compressor_handle compressor, const uint8_t **data,
                                                     idx_t *size, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(data);
	DUCKDB_CHECK_ARG(size);
	*data = nullptr;
	*size = 0;
	DUCKDB_CHECK_ARG(compressor);
	auto &state = *Convert(compressor);
	*data = reinterpret_cast<const uint8_t *>(state.output_data);
	*size = state.output_size;
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_file_compressor_destroy(duckdb_v2_file_compressor_handle *compressor) {
	if (compressor && *compressor) {
		delete Convert(*compressor);
		*compressor = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}
