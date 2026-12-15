#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/base_file_system.hpp"
#include "duckdb/common/compression/compressed_file_handle.hpp"
#include "duckdb/common/compression/compressed_file_writer.hpp"
#include "duckdb/common/gzip/gzip_stream.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/function/file_compression_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "test_helpers.hpp"

#include <chrono>
#include <thread>

using namespace duckdb;

namespace {

class ShortReadFileHandle : public FileHandle {
public:
	ShortReadFileHandle(BaseFileSystem &file_system, const string &path)
	    : FileHandle(file_system, path, FileFlags::FILE_FLAGS_READ) {
	}

	void Close() override {
	}

	idx_t position = 0;
};

//! Reads at most max_read_size bytes at a time, and stops a read at read_boundary
class ShortReadFileSystem : public BaseFileSystem {
public:
	ShortReadFileSystem(const vector<data_t> &data_p, idx_t max_read_size_p, optional_idx read_boundary_p)
	    : data(data_p), max_read_size(max_read_size_p), read_boundary(read_boundary_p) {
	}

	string GetName() const override {
		return "ShortReadFileSystem";
	}

	int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		auto &short_handle = handle.Cast<ShortReadFileHandle>();
		if (short_handle.position >= data.size()) {
			return 0;
		}
		auto read_size = MinValue<idx_t>(NumericCast<idx_t>(nr_bytes), max_read_size);
		read_size = MinValue<idx_t>(read_size, data.size() - short_handle.position);
		if (read_boundary.IsValid() && short_handle.position < read_boundary.GetIndex()) {
			read_size = MinValue<idx_t>(read_size, read_boundary.GetIndex() - short_handle.position);
		}
		memcpy(buffer, data.data() + short_handle.position, read_size);
		short_handle.position += read_size;
		return NumericCast<int64_t>(read_size);
	}

	void Reset(FileHandle &handle) override {
		handle.Cast<ShortReadFileHandle>().position = 0;
	}

	int64_t GetFileSize(FileHandle &handle) override {
		return NumericCast<int64_t>(data.size());
	}

private:
	const vector<data_t> &data;
	idx_t max_read_size;
	optional_idx read_boundary;
};

vector<data_t> ReadGZipTestFile(const string &name) {
	auto &file_system = TestLocalFileSystem();
	auto path = TestJoinPath(TestGetCurrentDirectory(), "data/csv/test/" + name);
	auto handle = file_system.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto file_size = NumericCast<idx_t>(handle->GetFileSize());
	vector<data_t> result(file_size);
	handle->Read(result.data(), file_size, 0);
	return result;
}

unique_ptr<FileHandle> OpenShortReadGZip(ClientContext &context, ShortReadFileSystem &file_system,
                                         CompressedStreamFileSystem &compressed_fs) {
	auto child_handle = make_uniq<ShortReadFileHandle>(file_system, "short-read.gz");
	return compressed_fs.OpenCompressedFile(context, context, nullptr, std::move(child_handle), "gzip", false);
}

string ReadCompressedData(ClientContext &context, const vector<data_t> &compressed_data, idx_t max_read_size,
                          optional_idx read_boundary = optional_idx()) {
	ShortReadFileSystem file_system(compressed_data, max_read_size, read_boundary);
	CompressedStreamFileSystem compressed_fs;
	auto handle = OpenShortReadGZip(context, file_system, compressed_fs);
	string result;
	data_t buffer[37];
	while (true) {
		auto read_count = handle->Read(context, buffer, sizeof(buffer));
		if (read_count == 0) {
			break;
		}
		result.append(char_ptr_cast(buffer), NumericCast<idx_t>(read_count));
	}
	return result;
}

idx_t FindNextGZipHeader(const vector<data_t> &data) {
	for (idx_t i = GZipStream::GZIP_HEADER_MINSIZE; i + 2 < data.size(); i++) {
		if (data[i] == 0x1F && data[i + 1] == 0x8B && data[i + 2] == GZipStream::GZIP_COMPRESSION_DEFLATE) {
			return i;
		}
	}
	throw InternalException("Could not find the second GZIP member in the test file");
}

idx_t FindGZipHeaderEnd(const vector<data_t> &data, idx_t header_start) {
	auto position = header_start + GZipStream::GZIP_HEADER_MINSIZE;
	if (data[header_start + 3] & GZipStream::GZIP_FLAG_EXTRA) {
		auto xlen = NumericCast<idx_t>(data[position] | data[position + 1] << 8);
		position += 2 + xlen;
	}
	if (data[header_start + 3] & GZipStream::GZIP_FLAG_NAME) {
		while (position < data.size() && data[position++] != '\0') {
		}
	}
	if (position >= data.size()) {
		throw InternalException("Invalid GZIP header in test file");
	}
	return position;
}

string DecompressAll(const vector<data_t> &data) {
	return GZipStream::DecompressString(const_char_ptr_cast(data.data()), data.size());
}

} // namespace

TEST_CASE("GZIP progress counts every compressed byte, the header included", "[gzip]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	for (auto &file_name : {"concat.gz", "bgzf.gz", "test_comp.csv.gz"}) {
		auto compressed_data = ReadGZipTestFile(file_name);
		for (idx_t read_size : {idx_t(1), idx_t(64), NumericCast<idx_t>(compressed_data.size())}) {
			CAPTURE(file_name, read_size);
			ShortReadFileSystem file_system(compressed_data, read_size, optional_idx());
			CompressedStreamFileSystem compressed_fs;
			auto handle = OpenShortReadGZip(context, file_system, compressed_fs);
			data_t buffer[37];
			idx_t previous_progress = 0;
			while (handle->Read(context, buffer, sizeof(buffer)) != 0) {
				auto progress = handle->GetProgress();
				REQUIRE(progress >= previous_progress);
				REQUIRE(progress <= compressed_data.size());
				previous_progress = progress;
			}
			REQUIRE(handle->GetProgress() == compressed_data.size());
		}
	}
}

TEST_CASE("GZIP reads tolerate short input reads", "[gzip]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	for (auto &file_name : {"concat.gz", "bgzf.gz"}) {
		auto compressed_data = ReadGZipTestFile(file_name);
		auto expected = DecompressAll(compressed_data);
		REQUIRE(ReadCompressedData(context, compressed_data, compressed_data.size()) == expected);
		for (idx_t read_size = 1; read_size <= GZipStream::GZIP_FOOTER_SIZE + GZipStream::GZIP_HEADER_MINSIZE;
		     read_size++) {
			CAPTURE(file_name, read_size);
			REQUIRE(ReadCompressedData(context, compressed_data, read_size) == expected);
		}
	}
}

TEST_CASE("GZIP reads tolerate short reads at member boundaries", "[gzip]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	for (auto &file_name : {"concat.gz", "bgzf.gz"}) {
		auto compressed_data = ReadGZipTestFile(file_name);
		auto expected = DecompressAll(compressed_data);
		auto next_header = FindNextGZipHeader(compressed_data);
		auto header_end = FindGZipHeaderEnd(compressed_data, next_header);
		for (idx_t read_boundary = next_header + 1; read_boundary < header_end; read_boundary++) {
			CAPTURE(file_name, read_boundary);
			REQUIRE(ReadCompressedData(context, compressed_data, compressed_data.size(), read_boundary) == expected);
		}
	}
}

TEST_CASE("GZIP rejects truncated member boundaries", "[gzip]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	auto compressed_data = ReadGZipTestFile("concat.gz");
	auto next_header = FindNextGZipHeader(compressed_data);
	auto next_header_end = FindGZipHeaderEnd(compressed_data, next_header);
	auto first_header_end = FindGZipHeaderEnd(compressed_data, 0);
	auto compressed_size = NumericCast<idx_t>(compressed_data.size());

	vector<idx_t> ends;
	for (idx_t footer_bytes = 1; footer_bytes < GZipStream::GZIP_FOOTER_SIZE; footer_bytes++) {
		ends.push_back(next_header - GZipStream::GZIP_FOOTER_SIZE + footer_bytes);
	}
	for (idx_t header_bytes = 1; header_bytes < GZipStream::GZIP_HEADER_MINSIZE; header_bytes++) {
		ends.push_back(next_header + header_bytes);
	}
	// after a complete header of the next member, inside the next member, and inside the first member
	for (auto end : {next_header_end, next_header_end + 1, compressed_size - GZipStream::GZIP_FOOTER_SIZE,
	                 compressed_size - 1, first_header_end, next_header - GZipStream::GZIP_FOOTER_SIZE - 1,
	                 next_header - GZipStream::GZIP_FOOTER_SIZE}) {
		ends.push_back(end);
	}
	for (auto end : ends) {
		CAPTURE(end);
		vector<data_t> truncated(compressed_data.begin(), compressed_data.begin() + NumericCast<int64_t>(end));
		REQUIRE_THROWS_WITH(ReadCompressedData(context, truncated, truncated.size()),
		                    Catch::Contains("unexpected end", Catch::CaseSensitive::No));
		REQUIRE_THROWS_WITH(DecompressAll(truncated), Catch::Contains("Unexpected end of GZIP stream"));
		// the one-shot decompression, with room for the complete output
		string output(DecompressAll(compressed_data).size(), '\0');
		GZipStream stream;
		REQUIRE_THROWS_WITH(
		    stream.Decompress(const_char_ptr_cast(truncated.data()), truncated.size(), &output[0], output.size()),
		    Catch::Contains("Failed to decompress GZIP block"));
	}

	// a stream that ends between members is complete
	vector<data_t> first_member(compressed_data.begin(), compressed_data.begin() + NumericCast<int64_t>(next_header));
	REQUIRE_NOTHROW(ReadCompressedData(context, first_member, first_member.size()));
	REQUIRE_NOTHROW(DecompressAll(first_member));
}

TEST_CASE("GZIP string decompression rejects a header-only stream with FNAME", "[gzip]") {
	const char header[] = {'\x1f', '\x8b', '\x08', '\x08', '\x00', '\x00', '\x00', '\x00', '\x00', '\x00'};
	REQUIRE_THROWS_WITH(GZipStream::DecompressString(header, sizeof(header)),
	                    Catch::Contains("Unexpected end of GZIP stream"));
}

TEST_CASE("GZIP decompressors accept the same member headers", "[gzip]") {
	const string payload = "hello gzip members";
	GZipStream stream;
	idx_t compressed_size = GZipStream::MaxCompressedLength(payload.size());
	string plain(compressed_size, '\0');
	stream.Compress(payload.data(), payload.size(), &plain[0], &compressed_size);
	plain.resize(compressed_size);
	REQUIRE(static_cast<uint8_t>(plain[3]) == 0);

	// the same member with an extra field (as in BGZF) and with a file name
	const char bgzf_extra[] = {6, 0, 'B', 'C', 2, 0, 0, 0};
	string extra = plain.substr(0, GZipStream::GZIP_HEADER_MINSIZE) + string(bgzf_extra, sizeof(bgzf_extra)) +
	               plain.substr(GZipStream::GZIP_HEADER_MINSIZE);
	extra[3] = GZipStream::GZIP_FLAG_EXTRA;
	string named = plain.substr(0, GZipStream::GZIP_HEADER_MINSIZE) + string("name.txt\0", 9) +
	               plain.substr(GZipStream::GZIP_HEADER_MINSIZE);
	named[3] = GZipStream::GZIP_FLAG_NAME;

	for (auto &member : {plain, extra, named, plain + extra + named}) {
		CAPTURE(member.size());
		auto expected_size = payload.size() * (member.size() > named.size() ? 3 : 1);
		auto decompressed = GZipStream::DecompressString(member);
		REQUIRE(decompressed.size() == expected_size);
		string output(expected_size, '\0');
		REQUIRE(stream.Decompress(member.data(), member.size(), &output[0], output.size()) == 0);
		REQUIRE(output == decompressed);
		REQUIRE(output.substr(0, payload.size()) == payload);
	}
}

namespace {

void RegisterTestCodec(DuckDB &db, FileCompressionCodecFunctions &codec) {
	for (auto &set : codec.CreateFunctions()) {
		CreateScalarFunctionInfo info(std::move(set));
		FileCompressionFunction::SetSchema(info);
		info.internal = true;
		auto transaction = CatalogTransaction::GetSystemTransaction(*db.instance);
		Catalog::GetSystemCatalog(*db.instance).CreateFunction(transaction, info);
	}
}

void ThrowingCompress(const_data_ptr_t, idx_t, int32_t, string &) {
	throw 42; // NOLINT: a compress function that throws something other than an exception
}

void CopyCompress(const_data_ptr_t input, idx_t input_size, int32_t, string &output) {
	// slow, so that frames wait to be compressed
	std::this_thread::sleep_for(std::chrono::microseconds(200));
	output.append(const_char_ptr_cast(input), input_size);
}

void CopyDecompress(const_data_ptr_t input, idx_t input_size, data_ptr_t output, idx_t output_size) {
	if (input_size != output_size) {
		throw InvalidInputException("size mismatch");
	}
	memcpy(output, input, input_size);
}

} // namespace

TEST_CASE("A compress function that throws fails the CompressedFileWriter", "[gzip]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	FileCompressionCodecFunctions codec;
	codec.name = "throwing";
	codec.compress = ThrowingCompress;
	codec.compress_has_level = false;
	codec.frame_size = 1;
	codec.decompress_sized = CopyDecompress;
	RegisterTestCodec(db, codec);

	for (idx_t i = 0; i < 20; i++) {
		MemoryStream target;
		CompressedFileWriter writer(*con.context, "throwing", target, "probe");
		auto write_all = [&]() {
			string data(64, 'x');
			writer.WriteData(const_data_ptr_cast(data.data()), data.size());
			if (i % 2 == 0) {
				// let the tasks claim and fail the frames
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			writer.Finish();
		};
		REQUIRE_THROWS_WITH(write_all(), Catch::Contains("Failed to compress"));
	}
}

TEST_CASE("The CompressedFileWriters of a client share a budget of buffered frames", "[gzip]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	const idx_t threads = 4;
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	FileCompressionCodecFunctions codec;
	codec.name = "slow_copy";
	codec.compress = CopyCompress;
	codec.compress_has_level = false;
	codec.frame_size = 64;
	codec.decompress_sized = CopyDecompress;
	RegisterTestCodec(db, codec);

	const idx_t writer_count = 16;
	const idx_t rounds = 50;
	idx_t peak = 0;
	{
		vector<unique_ptr<MemoryStream>> targets;
		vector<unique_ptr<CompressedFileWriter>> writers;
		for (idx_t i = 0; i < writer_count; i++) {
			targets.push_back(make_uniq<MemoryStream>());
			writers.push_back(make_uniq<CompressedFileWriter>(context, "slow_copy", *targets.back(), "budget"));
		}
		for (idx_t round = 0; round < rounds; round++) {
			for (idx_t i = 0; i < writer_count; i++) {
				string data(codec.frame_size, static_cast<char>('a' + (round + i) % 26));
				writers[i]->WriteData(const_data_ptr_cast(data.data()), data.size());
				peak = MaxValue<idx_t>(peak, CompressedFileWriter::BufferedBytes(context));
			}
		}
		for (idx_t i = 0; i < writer_count; i++) {
			writers[i]->Finish();
			REQUIRE(targets[i]->GetPosition() == rounds * codec.frame_size);
			for (idx_t round = 0; round < rounds; round++) {
				auto expected = static_cast<data_t>('a' + (round + i) % 26);
				REQUIRE(targets[i]->GetData()[round * codec.frame_size] == expected);
			}
		}
	}
	// one writer that uses all threads holds 2 * threads + 3 frames, every other writer at most about three
	const idx_t budget_frames = 2 * threads + 3;
	REQUIRE(peak <= (budget_frames + 3 * writer_count) * codec.frame_size);
	REQUIRE(CompressedFileWriter::BufferedBytes(context) == 0);
}
