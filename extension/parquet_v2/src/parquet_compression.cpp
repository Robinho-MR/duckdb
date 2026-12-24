#include "parquet_compression.hpp"

#include "brotli/decode.h"
#include "brotli/encode.h"
#include "lz4.hpp"
#include "snappy.h"

namespace duckdb {
namespace parquet_v2 {

using cxx::ScalarFunction;

namespace {

using decompress_sized_t = void (*)(const_data_ptr_t input, idx_t input_size, data_ptr_t output, idx_t output_size);
using compress_t = void (*)(const_data_ptr_t input, idx_t input_size, int32_t level, string &output);

void SnappyDecompressSized(const_data_ptr_t input, idx_t input_size, data_ptr_t output, idx_t output_size) {
	size_t uncompressed_size = 0;
	auto in = reinterpret_cast<const char *>(input);
	if (!duckdb_snappy::GetUncompressedLength(in, input_size, &uncompressed_size)) {
		throw cxx::InvalidInputException("Snappy decompression failure");
	}
	if (uncompressed_size != output_size) {
		throw cxx::InvalidInputException("Snappy decompression failure: Uncompressed data size mismatch");
	}
	if (!duckdb_snappy::RawUncompress(in, input_size, reinterpret_cast<char *>(output))) {
		throw cxx::InvalidInputException("Snappy decompression failure");
	}
}

void SnappyCompress(const_data_ptr_t input, idx_t input_size, int32_t, string &output) {
	const auto start = output.size();
	output.resize(start + duckdb_snappy::MaxCompressedLength(input_size));
	size_t compressed_size = 0;
	duckdb_snappy::RawCompress(reinterpret_cast<const char *>(input), input_size, &output[start], &compressed_size);
	output.resize(start + compressed_size);
}

int32_t LZ4Size(idx_t size) {
	constexpr auto MAX = std::numeric_limits<int32_t>::max();
	if (size > static_cast<idx_t>(MAX)) {
		Throw<cxx::InvalidInputException>("LZ4 blocks are at most %d bytes", MAX);
	}
	return static_cast<int32_t>(size);
}

void LZ4RawDecompressSized(const_data_ptr_t input, idx_t input_size, data_ptr_t output, idx_t output_size) {
	auto res = duckdb_lz4::LZ4_decompress_safe(reinterpret_cast<const char *>(input), reinterpret_cast<char *>(output),
	                                           LZ4Size(input_size), LZ4Size(output_size));
	if (res < 0 || static_cast<idx_t>(res) != output_size) {
		throw cxx::InvalidInputException("LZ4 decompression failure");
	}
}

void LZ4RawCompress(const_data_ptr_t input, idx_t input_size, int32_t, string &output) {
	const auto start = output.size();
	const auto input_size_int = LZ4Size(input_size);
	output.resize(start + static_cast<idx_t>(duckdb_lz4::LZ4_compressBound(input_size_int)));
	auto res = duckdb_lz4::LZ4_compress_default(reinterpret_cast<const char *>(input), &output[start], input_size_int,
	                                            LZ4Size(output.size() - start));
	if (res <= 0 && input_size > 0) {
		throw cxx::IOException("LZ4 compression failure");
	}
	output.resize(start + static_cast<idx_t>(res < 0 ? 0 : res));
}

uint32_t LoadBigEndian32(const_data_ptr_t ptr) {
	return (uint32_t(ptr[0]) << 24) | (uint32_t(ptr[1]) << 16) | (uint32_t(ptr[2]) << 8) | uint32_t(ptr[3]);
}

bool TryLZ4HadoopDecompress(const_data_ptr_t src, idx_t src_size, data_ptr_t dst, idx_t dst_size) {
	// Hadoop framing stores a big-endian uncompressed block size, followed by one or more chunks, each prefixed by
	// its big-endian compressed size
	constexpr auto MAX = static_cast<idx_t>(std::numeric_limits<int32_t>::max());
	while (src_size > 0) {
		if (src_size < sizeof(uint32_t)) {
			return false;
		}
		idx_t block_size = LoadBigEndian32(src);
		src += sizeof(uint32_t);
		src_size -= sizeof(uint32_t);
		if (block_size > dst_size || block_size > MAX) {
			return false;
		}
		if (block_size == 0) {
			// Hadoop uses a zero-sized block to terminate an empty stream
			return src_size == 0 && dst_size == 0;
		}
		idx_t remaining = block_size;
		while (remaining > 0) {
			if (src_size < sizeof(uint32_t)) {
				return false;
			}
			idx_t compressed_size = LoadBigEndian32(src);
			src += sizeof(uint32_t);
			src_size -= sizeof(uint32_t);
			if (compressed_size == 0 || compressed_size > src_size || compressed_size > MAX) {
				return false;
			}
			auto decompressed_size =
			    duckdb_lz4::LZ4_decompress_safe(reinterpret_cast<const char *>(src), reinterpret_cast<char *>(dst),
			                                    static_cast<int>(compressed_size), static_cast<int>(remaining));
			if (decompressed_size <= 0) {
				return false;
			}
			src += compressed_size;
			src_size -= compressed_size;
			dst += decompressed_size;
			dst_size -= static_cast<idx_t>(decompressed_size);
			remaining -= static_cast<idx_t>(decompressed_size);
		}
	}
	return dst_size == 0;
}

void LZ4HadoopDecompressSized(const_data_ptr_t input, idx_t input_size, data_ptr_t output, idx_t output_size) {
	if (!TryLZ4HadoopDecompress(input, input_size, output, output_size)) {
		throw cxx::InvalidInputException("LZ4 decompression failure");
	}
}

void BrotliDecompressSized(const_data_ptr_t input, idx_t input_size, data_ptr_t output, idx_t output_size) {
	auto state = duckdb_brotli::BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
	if (!state) {
		throw cxx::InternalException("Failed to create brotli decoder");
	}
	size_t total_out = 0;
	auto available_in = static_cast<size_t>(input_size);
	auto available_out = static_cast<size_t>(output_size);
	auto res =
	    duckdb_brotli::BrotliDecoderDecompressStream(state, &available_in, &input, &available_out, &output, &total_out);
	duckdb_brotli::BrotliDecoderDestroyInstance(state);
	if (res != duckdb_brotli::BROTLI_DECODER_RESULT_SUCCESS) {
		throw cxx::InvalidInputException("Brotli Decompression failure");
	}
	if (total_out != output_size) {
		Throw<cxx::DataCorruptionException>("Brotli uncompressed data size mismatch (expected %llu, actual: %llu)",
		                                    static_cast<unsigned long long>(output_size),
		                                    static_cast<unsigned long long>(total_out));
	}
}

void BrotliCompress(const_data_ptr_t input, idx_t input_size, int32_t level, string &output) {
	if (level < BROTLI_MIN_QUALITY || level > BROTLI_MAX_QUALITY) {
		Throw<cxx::InvalidInputException>("brotli_compress: the level must be between %d and %d, not %d",
		                                  BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY, level);
	}
	const auto start = output.size();
	output.resize(start + duckdb_brotli::BrotliEncoderMaxCompressedSize(input_size));
	size_t compressed_size = output.size() - start;
	if (!duckdb_brotli::BrotliEncoderCompress(level, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE, input_size, input,
	                                          &compressed_size, reinterpret_cast<uint8_t *>(&output[start]))) {
		throw cxx::IOException("Brotli compression failure");
	}
	output.resize(start + compressed_size);
}

//! What the functions of a codec run
struct CodecInfo {
	decompress_sized_t decompress_sized = nullptr;
	compress_t compress = nullptr;
	int32_t default_level = 0;
};

//! <codec>_decompress(data BLOB, decompressed_size UBIGINT) -> BLOB
void DecompressSizedExec(ScalarFunction::ExecInput &input) {
	auto &info = input.GetUserData<CodecInfo>();
	auto data = input.GetArg(0).GetView();
	auto sizes = input.GetArg(1).GetView();
	auto result = input.GetResult();
	// the result holds no rows until it is sized, and row writes are bounds-checked
	result.SetSize(input.GetRowCount());
	auto inputs = data.Data<blob_t>();
	auto size_values = sizes.Data<uint64_t>();
	auto heap = result.GetHeap();
	auto out = result.GetDataMutable<cxx::blob_t>();
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		if (!data.IsValid(row) || !sizes.IsValid(row)) {
			result.SetNull(row);
			continue;
		}
		auto in = static_cast<std::string_view>(inputs[data.SelAt(row)]);
		const idx_t size = size_values[sizes.SelAt(row)];
		if (size > std::numeric_limits<uint32_t>::max()) {
			Throw<cxx::InvalidInputException>(
			    "Failed to decompress: the decompressed size %llu exceeds the maximum BLOB size",
			    static_cast<unsigned long long>(size));
		}
		// decompress straight into the result: its pages are only touched as the codec writes them
		auto target = size == 0 ? nullptr : heap.Allocate(size);
		info.decompress_sized(reinterpret_cast<const_data_ptr_t>(in.data()), in.size(), target, size);
		out[row] = cxx::blob_t(reinterpret_cast<const char *>(target), static_cast<uint32_t>(size));
	}
}

//! <codec>_compress(data BLOB [, level INTEGER]) -> BLOB
void CompressExec(ScalarFunction::ExecInput &input) {
	auto &info = input.GetUserData<CodecInfo>();
	auto data = input.GetArg(0).GetView();
	const bool has_level = input.GetArgCount() > 1;
	std::optional<cxx::VectorView> levels;
	if (has_level) {
		levels = input.GetArg(1).GetView();
	}
	auto result = input.GetResult();
	// the result holds no rows until it is sized, and row writes are bounds-checked
	result.SetSize(input.GetRowCount());
	auto inputs = data.Data<blob_t>();
	string output;
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		int32_t level = info.default_level;
		if (levels) {
			if (!levels->IsValid(row)) {
				result.SetNull(row);
				continue;
			}
			level = levels->Data<int32_t>()[levels->SelAt(row)];
		}
		if (!data.IsValid(row)) {
			result.SetNull(row);
			continue;
		}
		auto in = static_cast<std::string_view>(inputs[data.SelAt(row)]);
		output.clear();
		info.compress(reinterpret_cast<const_data_ptr_t>(in.data()), in.size(), level, output);
		result.AssignString(row, output);
	}
}

constexpr const char *COMPRESSION_SCHEMA = "compression";
constexpr const char *CODEC_PROPERTY = "duckdb.compression.codec";
constexpr const char *FILE_EXTENSIONS_PROPERTY = "duckdb.compression.file_extensions";
constexpr const char *COMPRESS_PROPERTY = "duckdb.compression.compress";
constexpr const char *FRAME_SIZE_PROPERTY = "duckdb.compression.frame_size";
constexpr uint64_t DEFAULT_FRAME_SIZE = 1ULL << 20ULL;

ScalarFunction CreateCodecFunction(Factory &factory, const string &codec, const char *suffix, const CodecInfo &info,
                                   ScalarFunction::ExecCallback exec) {
	auto function = ScalarFunction::Create(factory);
	function.SetName(codec + suffix).SetSchema(COMPRESSION_SCHEMA).SetExecCallback(exec);
	function.SetFallibility(cxx::FunctionFallibility::FALLIBLE);
	function.SetUserData<CodecInfo>(info);
	function.SetGenericProperty(CODEC_PROPERTY, Value::Create(factory, varchar_t(StringUtil::Lower(codec))));
	return function;
}

//! The functions of a codec, as the engine's FileCompressionCodecFunctions creates them for C++ codecs
void RegisterCodec(Extension &extension, Factory &factory, const string &name, const CodecInfo &info,
                   bool compress_has_level) {
	auto blob = factory.CreateType(LogicalTypeId::BLOB);
	auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
	{
		auto decompress = CreateCodecFunction(factory, name, "_decompress", info, DecompressSizedExec);
		decompress.GetSignature()
		    .AddParameter("data", blob)
		    .AddParameter("decompressed_size", factory.CreateType(LogicalTypeId::UBIGINT))
		    .SetReturnType(blob);
		decompress.SetGenericProperty(FILE_EXTENSIONS_PROPERTY, Value::CreateList(factory, varchar));
		extension.Register(decompress);
	}
	if (!info.compress) {
		return;
	}
	for (idx_t with_level = 0; with_level < (compress_has_level ? 2 : 1); with_level++) {
		auto compress = CreateCodecFunction(factory, name, "_compress", info, CompressExec);
		auto signature = compress.GetSignature();
		signature.AddParameter("data", blob);
		if (with_level) {
			signature.AddParameter("level", factory.CreateType(LogicalTypeId::INTEGER));
		}
		signature.SetReturnType(blob);
		compress.SetGenericProperty(COMPRESS_PROPERTY, Value::Create(factory, true));
		compress.SetGenericProperty(FRAME_SIZE_PROPERTY, Value::Create(factory, DEFAULT_FRAME_SIZE));
		extension.Register(compress);
	}
}

} // namespace

void DecompressPageBlock(const char *codec, const_data_ptr_t input, idx_t input_size, data_ptr_t output,
                         idx_t output_size) {
	const string name(codec);
	if (name == "snappy") {
		SnappyDecompressSized(input, input_size, output, output_size);
	} else if (name == "lz4_raw") {
		LZ4RawDecompressSized(input, input_size, output, output_size);
	} else if (name == "lz4_hadoop") {
		LZ4HadoopDecompressSized(input, input_size, output, output_size);
	} else if (name == "brotli") {
		BrotliDecompressSized(input, input_size, output, output_size);
	} else {
		Throw<cxx::InternalException>("Unknown page codec %s", name);
	}
}

void CompressPageBlock(const char *codec, const_data_ptr_t input, idx_t input_size, string &output) {
	const string name(codec);
	output.clear();
	if (name == "snappy") {
		SnappyCompress(input, input_size, 0, output);
	} else if (name == "lz4_raw") {
		LZ4RawCompress(input, input_size, 0, output);
	} else if (name == "brotli") {
		BrotliCompress(input, input_size, BROTLI_DEFAULT_QUALITY, output);
	} else {
		Throw<cxx::InternalException>("Unknown page codec %s", name);
	}
}

void RegisterCompressionFunctions(Extension &extension, Factory &factory) {
	RegisterCodec(extension, factory, "snappy", CodecInfo {SnappyDecompressSized, SnappyCompress, 0}, false);
	RegisterCodec(extension, factory, "lz4_raw", CodecInfo {LZ4RawDecompressSized, LZ4RawCompress, 0}, false);
	RegisterCodec(extension, factory, "lz4_hadoop", CodecInfo {LZ4HadoopDecompressSized, nullptr, 0}, false);
	RegisterCodec(extension, factory, "brotli",
	              CodecInfo {BrotliDecompressSized, BrotliCompress, BROTLI_DEFAULT_QUALITY}, true);
}

} // namespace parquet_v2
} // namespace duckdb
