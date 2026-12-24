#include "test_capi_v2.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// V2 buffer-managed blocks (context_buffer_allocate, buffer_block_*, buffer_pin_*) and pinned file reads
// (file_read_pinned, file_get_cache_state, pinned_file_range_*). A context only exists inside a callback, so the
// blocks are allocated in the bind of a small table function that runs the scenario the test sets. Callbacks avoid
// Catch assertions: they latch what they observe into file-scope statics, which the test asserts after the query.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

// named rather than anonymous: in a unity build, the helpers of the other test files share the translation unit
namespace buffer_tests {

//! The scenario the next bind of capi_buffer() runs with its context
std::function<void(duckdb_v2_context_handle)> scenario;

void AddBigintColumn(duckdb_v2_table_function_bind_info_handle result, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	duckdb_v2_logical_type_handle bigint = nullptr;
	if (duckdb_v2_factory_create_type_from_id(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, nullptr, nullptr, nullptr, 0,
	                                          &bigint, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_table_function_bind_add_result_column(result, "i", 1, bigint, err);
	duckdb_v2_logical_type_destroy(&bigint);
}

void ScenarioBindCb(duckdb_v2_function_bind_info_handle, duckdb_v2_table_function_bind_info_handle result,
                    duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	AddBigintColumn(result, context, err);
	if (scenario) {
		scenario(context);
	}
}

void EmptyExecCb(duckdb_v2_data_source_exec_info_handle info, duckdb_v2_context_handle,
                 duckdb_v2_error_info_handle *err) {
	duckdb_v2_data_chunk_handle chunk = nullptr;
	if (duckdb_v2_data_source_exec_get_output_chunk(info, &chunk, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_handle vec = nullptr;
	if (duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_vector_set_size(vec, 0, err);
}

void RegisterScenarioFunction(duckdb_v2_connection_handle conn) {
	duckdb_v2_table_function_handle function = nullptr;
	REQUIRE(duckdb_v2_table_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_name(function, "capi_buffer", 11, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(function, ScenarioBindCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_data_source_handle source = nullptr;
	REQUIRE(duckdb_v2_data_source_create(FactoryOf(conn), &source, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_data_source_set_exec_callback(source, EmptyExecCb, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_data_source(function, source, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_data_source_destroy(&source);
	REQUIRE(duckdb_v2_connection_register_table_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_table_function_destroy(&function);
}

int64_t QueryBigint(duckdb_v2_connection_handle conn, const std::string &sql) {
	duckdb_v2_result_handle r = nullptr;
	REQUIRE(Query(conn, sql, &r) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(r);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
	duckdb_v2_vector_view view {};
	duckdb_v2_vector_get_view(vec, &view, nullptr);
	auto result = static_cast<const int64_t *>(view.data)[SelAt(view.sel, 0)];
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&r);
	return result;
}

int64_t TagUsage(duckdb_v2_connection_handle conn, const std::string &tag) {
	return QueryBigint(conn, "SELECT coalesce(sum(memory_usage_bytes), 0)::BIGINT FROM duckdb_memory() WHERE tag = '" +
	                             tag + "'");
}

uint8_t *PinData(duckdb_v2_buffer_pin_handle pin, idx_t *size = nullptr) {
	void *data = nullptr;
	idx_t pin_size = 0;
	if (duckdb_v2_buffer_pin_get_data(pin, &data, &pin_size, nullptr) != DUCKDB_V2_ERROR_NONE) {
		return nullptr;
	}
	if (size) {
		*size = pin_size;
	}
	return static_cast<uint8_t *>(data);
}

void Fill(uint8_t *data, idx_t size, uint8_t seed) {
	for (idx_t i = 0; i < size; i++) {
		data[i] = static_cast<uint8_t>(seed + i * 7);
	}
}

bool Check(const uint8_t *data, idx_t size, uint8_t seed) {
	for (idx_t i = 0; i < size; i++) {
		if (data[i] != static_cast<uint8_t>(seed + i * 7)) {
			return false;
		}
	}
	return true;
}

struct Allocation {
	DUCKDB_V2_ERROR rc = DUCKDB_V2_ERROR_NONE;
	duckdb_v2_buffer_block_handle block = nullptr;
	duckdb_v2_buffer_pin_handle pin = nullptr;
};

Allocation Allocate(duckdb_v2_context_handle context, DUCKDB_V2_MEMORY_TAG tag, idx_t size) {
	Allocation result;
	duckdb_v2_error_info_handle err = nullptr;
	result.rc = duckdb_v2_context_buffer_allocate(context, tag, size, &result.block, &result.pin, &err);
	duckdb_v2_error_info_destroy(&err);
	return result;
}

constexpr idx_t MiB = 1024 * 1024;

duckdb_v2_file_system_handle FileSystemOf(duckdb_v2_connection_handle conn) {
	duckdb_v2_file_system_handle fs = nullptr;
	REQUIRE(duckdb_v2_connection_get_file_system(conn, &fs, nullptr) == DUCKDB_V2_ERROR_NONE);
	return fs;
}

std::string WriteTestFile(duckdb_v2_connection_handle conn, const std::string &name, idx_t size) {
	auto path = duckdb::TestCreatePath(name);
	auto fs = FileSystemOf(conn);
	std::vector<DUCKDB_V2_FILE_FLAG> flags {DUCKDB_V2_FILE_FLAG_WRITE, DUCKDB_V2_FILE_FLAG_CREATE_NEW};
	duckdb_v2_file_handle file = nullptr;
	REQUIRE(duckdb_v2_file_system_open(fs, path.data(), path.size(), flags.data(), flags.size(), nullptr, &file,
	                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	std::vector<uint8_t> bytes(size);
	Fill(bytes.data(), size, 3);
	idx_t written = 0;
	REQUIRE(duckdb_v2_file_write(file, bytes.data(), size, &written, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(written == size);
	duckdb_v2_file_destroy(&file);
	return path;
}

duckdb_v2_file_handle OpenForRead(duckdb_v2_connection_handle conn, const std::string &path, bool cached,
                                  bool exact = false) {
	auto fs = FileSystemOf(conn);
	std::vector<DUCKDB_V2_FILE_FLAG> flags {DUCKDB_V2_FILE_FLAG_READ};
	if (cached) {
		flags.push_back(DUCKDB_V2_FILE_FLAG_EXTERNAL_FILE_CACHE);
	}
	if (exact) {
		flags.push_back(DUCKDB_V2_FILE_FLAG_EXACT_READS);
	}
	duckdb_v2_file_handle file = nullptr;
	REQUIRE(duckdb_v2_file_system_open(fs, path.data(), path.size(), flags.data(), flags.size(), nullptr, &file,
	                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	return file;
}

//! The bytes of the range, concatenated, checked against the test file's pattern at `location`
bool RangeMatches(duckdb_v2_pinned_file_range_handle range, idx_t location, idx_t expected_size) {
	idx_t count = 0;
	REQUIRE(duckdb_v2_pinned_file_range_get_part_count(range, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
	idx_t offset = 0;
	for (idx_t i = 0; i < count; i++) {
		const void *data = nullptr;
		idx_t size = 0;
		REQUIRE(duckdb_v2_pinned_file_range_get_part(range, i, &data, &size, nullptr) == DUCKDB_V2_ERROR_NONE);
		auto bytes = static_cast<const uint8_t *>(data);
		for (idx_t j = 0; j < size; j++) {
			if (bytes[j] != static_cast<uint8_t>(3 + (location + offset + j) * 7)) {
				return false;
			}
		}
		offset += size;
	}
	return offset == expected_size;
}

TEST_CASE("V2 buffer: allocate, write, unpin and pin again", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	RegisterScenarioFunction(fx.conn);

	Allocation held;
	idx_t pin_size = 0;
	bool data_ok = false;
	scenario = [&](duckdb_v2_context_handle context) {
		held = Allocate(context, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, MiB);
		if (held.rc != DUCKDB_V2_ERROR_NONE) {
			return;
		}
		auto data = PinData(held.pin, &pin_size);
		Fill(data, MiB, 1);
		data_ok = Check(data, MiB, 1);
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(held.rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(held.block != nullptr);
	REQUIRE(held.pin != nullptr);
	REQUIRE(pin_size >= MiB);
	REQUIRE(data_ok);

	// the block outlives the query that allocated it, and is listed under its tag
	REQUIRE(TagUsage(fx.conn, "PARQUET_READER") >= static_cast<int64_t>(MiB));

	// unpinned, the contents survive; pinned again, they are there
	REQUIRE(duckdb_v2_buffer_pin_destroy(&held.pin) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(held.pin == nullptr);
	duckdb_v2_buffer_pin_handle pin = nullptr;
	REQUIRE(duckdb_v2_buffer_block_pin(held.block, &pin, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Check(PinData(pin), MiB, 1));

	// a pin keeps its block alive after the block handle is destroyed
	REQUIRE(duckdb_v2_buffer_block_destroy(&held.block) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(held.block == nullptr);
	REQUIRE(Check(PinData(pin), MiB, 1));
	REQUIRE(duckdb_v2_buffer_pin_destroy(&pin) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TagUsage(fx.conn, "PARQUET_READER") == 0);
}

TEST_CASE("V2 buffer: a large block fills a power of two", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	RegisterScenarioFunction(fx.conn);

	constexpr idx_t KiB = 1024;
	const std::vector<idx_t> sizes {100 * KiB, 200 * KiB, 256 * KiB, 12 * MiB};
	std::vector<idx_t> pin_sizes;
	bool all_ok = true;
	scenario = [&](duckdb_v2_context_handle context) {
		for (auto size : sizes) {
			auto allocation = Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, size);
			all_ok = all_ok && allocation.rc == DUCKDB_V2_ERROR_NONE;
			idx_t pin_size = 0;
			if (allocation.rc == DUCKDB_V2_ERROR_NONE) {
				PinData(allocation.pin, &pin_size);
			}
			pin_sizes.push_back(pin_size);
			duckdb_v2_buffer_pin_destroy(&allocation.pin);
			duckdb_v2_buffer_block_destroy(&allocation.block);
		}
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	REQUIRE(all_ok);
	REQUIRE(pin_sizes.size() == sizes.size());
	// a small block keeps about the size asked for
	REQUIRE(pin_sizes[0] >= 100 * KiB);
	REQUIRE(pin_sizes[0] < 128 * KiB);
	// from 128 KiB, a block with its header fills a power of two, so it can hold more than was asked for
	REQUIRE(pin_sizes[1] > 252 * KiB);
	REQUIRE(pin_sizes[1] < 256 * KiB);
	REQUIRE(pin_sizes[2] > 508 * KiB);
	REQUIRE(pin_sizes[2] < 512 * KiB);
	REQUIRE(pin_sizes[3] > 16 * MiB - 4 * KiB);
	REQUIRE(pin_sizes[3] < 16 * MiB);

	// when the larger block does not fit, the block gets the size asked for
	ExecSQL(fx.conn, "SET memory_limit='16MB'");
	pin_sizes.clear();
	scenario = [&](duckdb_v2_context_handle context) {
		auto allocation = Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, 12 * MiB);
		all_ok = allocation.rc == DUCKDB_V2_ERROR_NONE;
		idx_t pin_size = 0;
		if (all_ok) {
			PinData(allocation.pin, &pin_size);
		}
		pin_sizes.push_back(pin_size);
		duckdb_v2_buffer_pin_destroy(&allocation.pin);
		duckdb_v2_buffer_block_destroy(&allocation.block);
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(all_ok);
	REQUIRE(pin_sizes.size() == 1);
	REQUIRE(pin_sizes[0] >= 12 * MiB);
	REQUIRE(pin_sizes[0] < 13 * MiB);
	REQUIRE(TagUsage(fx.conn, "EXTENSION") == 0);
}

TEST_CASE("V2 buffer: tags are listed in duckdb_memory", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	RegisterScenarioFunction(fx.conn);

	std::vector<Allocation> held;
	scenario = [&](duckdb_v2_context_handle context) {
		held.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_CSV_READER, 2 * MiB));
		held.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, 3 * MiB));
		held.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_ART_INDEX, 4 * MiB));
		held.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_ORDER_BY, 0));
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(held.size() == 4);
	for (auto &allocation : held) {
		REQUIRE(allocation.rc == DUCKDB_V2_ERROR_NONE);
	}
	REQUIRE(TagUsage(fx.conn, "CSV_READER") >= static_cast<int64_t>(2 * MiB));
	REQUIRE(TagUsage(fx.conn, "EXTENSION") >= static_cast<int64_t>(3 * MiB));
	REQUIRE(TagUsage(fx.conn, "ART_INDEX") >= static_cast<int64_t>(4 * MiB));
	for (auto &allocation : held) {
		duckdb_v2_buffer_pin_destroy(&allocation.pin);
		duckdb_v2_buffer_block_destroy(&allocation.block);
	}
	REQUIRE(TagUsage(fx.conn, "CSV_READER") == 0);
	REQUIRE(TagUsage(fx.conn, "EXTENSION") == 0);
	REQUIRE(TagUsage(fx.conn, "ART_INDEX") == 0);
}

TEST_CASE("V2 buffer: invalid tags and out of memory", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	ExecSQL(fx.conn, "SET memory_limit='20MB'");
	RegisterScenarioFunction(fx.conn);

	std::vector<Allocation> results;
	scenario = [&](duckdb_v2_context_handle context) {
		results.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_INVALID, 16));
		results.push_back(Allocate(context, static_cast<DUCKDB_V2_MEMORY_TAG>(17), 16));
		results.push_back(Allocate(context, static_cast<DUCKDB_V2_MEMORY_TAG>(200), 16));
		results.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, 100 * MiB));
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(results.size() == 4);
	for (idx_t i = 0; i < 3; i++) {
		REQUIRE(results[i].rc == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(results[i].block == nullptr);
		REQUIRE(results[i].pin == nullptr);
	}
	REQUIRE(results[3].rc == DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY);
	REQUIRE(results[3].block == nullptr);
	REQUIRE(results[3].pin == nullptr);
	REQUIRE(TagUsage(fx.conn, "EXTENSION") == 0);
}

TEST_CASE("V2 buffer: unpinned blocks spill to the temporary directory and read back", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	ExecSQL(fx.conn, "SET memory_limit='24MB'");
	ExecSQL(fx.conn, "SET temp_directory='" + duckdb::TestCreatePath("v2_buffer_spill") + "'");
	RegisterScenarioFunction(fx.conn);

	// 12 blocks of 4 MiB do not fit in 24 MB at once: unpinned, the earlier ones are written out to make room
	constexpr idx_t BLOCK_COUNT = 12;
	std::vector<duckdb_v2_buffer_block_handle> blocks;
	bool all_allocated = true;
	scenario = [&](duckdb_v2_context_handle context) {
		for (idx_t i = 0; i < BLOCK_COUNT; i++) {
			auto allocation = Allocate(context, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, 4 * MiB);
			if (allocation.rc != DUCKDB_V2_ERROR_NONE) {
				all_allocated = false;
				return;
			}
			Fill(PinData(allocation.pin), 4 * MiB, static_cast<uint8_t>(i));
			duckdb_v2_buffer_pin_destroy(&allocation.pin);
			blocks.push_back(allocation.block);
		}
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(all_allocated);
	REQUIRE(blocks.size() == BLOCK_COUNT);
	REQUIRE(TagUsage(fx.conn, "PARQUET_READER") < static_cast<int64_t>(BLOCK_COUNT * 4 * MiB));
	for (idx_t i = 0; i < BLOCK_COUNT; i++) {
		duckdb_v2_buffer_pin_handle pin = nullptr;
		REQUIRE(duckdb_v2_buffer_block_pin(blocks[i], &pin, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Check(PinData(pin), 4 * MiB, static_cast<uint8_t>(i)));
		duckdb_v2_buffer_pin_destroy(&pin);
	}

	// pinning more than fits at once fails with out of memory
	std::vector<duckdb_v2_buffer_pin_handle> pins;
	DUCKDB_V2_ERROR rc = DUCKDB_V2_ERROR_NONE;
	for (auto block : blocks) {
		duckdb_v2_buffer_pin_handle pin = nullptr;
		duckdb_v2_error_info_handle err = nullptr;
		rc = duckdb_v2_buffer_block_pin(block, &pin, &err);
		duckdb_v2_error_info_destroy(&err);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			REQUIRE(pin == nullptr);
			break;
		}
		pins.push_back(pin);
	}
	REQUIRE(rc == DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY);
	for (auto &pin : pins) {
		duckdb_v2_buffer_pin_destroy(&pin);
	}
	for (auto &block : blocks) {
		duckdb_v2_buffer_block_destroy(&block);
	}
	REQUIRE(TagUsage(fx.conn, "PARQUET_READER") == 0);
}

TEST_CASE("V2 buffer: blocks outlive their connection and are pinned from two threads", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");

	// the block is allocated through a second connection, which is closed while the block is held
	duckdb_v2_connection_handle conn = nullptr;
	REQUIRE(duckdb_v2_connection_create(fx.instance, &conn, nullptr) == DUCKDB_V2_ERROR_NONE);
	RegisterScenarioFunction(conn);
	Allocation held;
	scenario = [&](duckdb_v2_context_handle context) {
		held = Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, MiB);
		if (held.rc == DUCKDB_V2_ERROR_NONE) {
			Fill(PinData(held.pin), MiB, 9);
		}
	};
	ExecSQL(conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(held.rc == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_buffer_pin_destroy(&held.pin);
	duckdb_v2_connection_destroy(&conn);

	std::atomic<idx_t> good {0};
	auto pin_and_check = [&]() {
		for (idx_t i = 0; i < 50; i++) {
			duckdb_v2_buffer_pin_handle pin = nullptr;
			if (duckdb_v2_buffer_block_pin(held.block, &pin, nullptr) != DUCKDB_V2_ERROR_NONE) {
				return;
			}
			if (Check(PinData(pin), MiB, 9)) {
				good++;
			}
			duckdb_v2_buffer_pin_destroy(&pin);
		}
	};
	std::thread first(pin_and_check);
	std::thread second(pin_and_check);
	first.join();
	second.join();
	REQUIRE(good == 100);
	REQUIRE(TagUsage(fx.conn, "EXTENSION") >= static_cast<int64_t>(MiB));
	// destroyed after its connection, before the database
	REQUIRE(duckdb_v2_buffer_block_destroy(&held.block) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(TagUsage(fx.conn, "EXTENSION") == 0);
}

TEST_CASE("V2 buffer: pinned reads of a cached file", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	ExecSQL(fx.conn, "SET cache_local_files=true");
	auto path = WriteTestFile(fx.conn, "v2_buffer_cached.bin", 3 * MiB);
	auto file = OpenForRead(fx.conn, path, true);

	idx_t cached_blocks = 99;
	bool fully_cached = true;
	REQUIRE(duckdb_v2_file_get_cache_state(file, 0, MiB, &cached_blocks, &fully_cached, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(cached_blocks == 0);
	REQUIRE(!fully_cached);

	// the read is served from the cache's own blocks, which it now holds
	duckdb_v2_pinned_file_range_handle range = nullptr;
	REQUIRE(duckdb_v2_file_read_pinned(file, 100000, 1000, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, &range, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(RangeMatches(range, 1000, 100000));
	REQUIRE(QueryBigint(fx.conn, "SELECT count(*) FROM duckdb_external_file_cache() WHERE path = '" + path + "'") > 0);
	REQUIRE(TagUsage(fx.conn, "EXTERNAL_FILE_CACHE") > 0);
	REQUIRE(TagUsage(fx.conn, "PARQUET_READER") == 0);
	REQUIRE(duckdb_v2_file_get_cache_state(file, 1000, 100000, &cached_blocks, &fully_cached, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(fully_cached);
	// the cache rounds reads out to its block grid, so its blocks are all of the maximum size and none is small
	REQUIRE(cached_blocks == 0);
	duckdb_v2_pinned_file_range_handle small = nullptr;
	REQUIRE(duckdb_v2_file_read_pinned(file, 4000, 2 * MiB, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, &small, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(RangeMatches(small, 2 * MiB, 4000));
	duckdb_v2_pinned_file_range_destroy(&small);
	REQUIRE(duckdb_v2_file_get_cache_state(file, 2 * MiB, 4000, &cached_blocks, &fully_cached, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(fully_cached);
	REQUIRE(cached_blocks == 0);
	// with exact reads it keeps the range asked for, a small block
	auto exact = OpenForRead(fx.conn, path, true, true);
	REQUIRE(duckdb_v2_file_read_pinned(exact, 4000, 2 * MiB + 100000, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, &small,
	                                   nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RangeMatches(small, 2 * MiB + 100000, 4000));
	duckdb_v2_pinned_file_range_destroy(&small);
	REQUIRE(duckdb_v2_file_get_cache_state(exact, 2 * MiB + 100000, 4000, &cached_blocks, &fully_cached, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(fully_cached);
	REQUIRE(cached_blocks == 1);
	// what the cache holds is shared between the handles of the file
	REQUIRE(duckdb_v2_file_get_cache_state(file, 2 * MiB + 100000, 4000, &cached_blocks, &fully_cached, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(cached_blocks == 1);
	duckdb_v2_file_destroy(&exact);
	// a range of no bytes of a cached file is cached
	REQUIRE(duckdb_v2_file_get_cache_state(file, 0, 0, &cached_blocks, &fully_cached, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(fully_cached);

	// the range does not need the file to stay open
	duckdb_v2_file_destroy(&file);
	REQUIRE(RangeMatches(range, 1000, 100000));
	duckdb_v2_pinned_file_range_destroy(&range);
	REQUIRE(range == nullptr);

	// reading it again needs no I/O
	ExecSQL(fx.conn, "CALL enable_logging('FileSystem')");
	file = OpenForRead(fx.conn, path, true);
	REQUIRE(duckdb_v2_file_read_pinned(file, 100000, 1000, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, &range, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(RangeMatches(range, 1000, 100000));
	ExecSQL(fx.conn, "CALL disable_logging()");
	REQUIRE(
	    QueryBigint(fx.conn, "SELECT count(*) FROM duckdb_logs_parsed('FileSystem') WHERE op = 'READ' AND path = '" +
	                             path + "'") == 0);
	duckdb_v2_pinned_file_range_destroy(&range);

	// a read crossing the end of the file is clamped to it, one at or past the end reads nothing
	REQUIRE(duckdb_v2_file_read_pinned(file, MiB, 3 * MiB - 10, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, &range, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(RangeMatches(range, 3 * MiB - 10, 10));
	duckdb_v2_pinned_file_range_destroy(&range);
	REQUIRE(duckdb_v2_file_read_pinned(file, 10, 3 * MiB, DUCKDB_V2_MEMORY_TAG_PARQUET_READER, &range, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	idx_t count = 99;
	REQUIRE(duckdb_v2_pinned_file_range_get_part_count(range, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(count == 0);
	const void *data = nullptr;
	idx_t size = 0;
	REQUIRE(duckdb_v2_pinned_file_range_get_part(range, 0, &data, &size, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_pinned_file_range_destroy(&range);
	duckdb_v2_file_destroy(&file);
}

TEST_CASE("V2 buffer: pinned reads of an uncached file", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	auto path = WriteTestFile(fx.conn, "v2_buffer_uncached.bin", MiB);

	for (idx_t variant = 0; variant < 3; variant++) {
		// with the cache flag, a local file is still not cached while cache_local_files is off; exact reads without
		// the cache flag change nothing
		ExecSQL(fx.conn, "SET cache_local_files=false");
		auto file = OpenForRead(fx.conn, path, variant == 1, variant == 2);
		duckdb_v2_pinned_file_range_handle range = nullptr;
		REQUIRE(duckdb_v2_file_read_pinned(file, 200000, 500, DUCKDB_V2_MEMORY_TAG_CSV_READER, &range, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		idx_t count = 0;
		REQUIRE(duckdb_v2_pinned_file_range_get_part_count(range, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(count == 1);
		REQUIRE(RangeMatches(range, 500, 200000));
		// the bytes are read into a block of the tag
		REQUIRE(TagUsage(fx.conn, "CSV_READER") >= 200000);
		REQUIRE(QueryBigint(fx.conn, "SELECT count(*) FROM duckdb_external_file_cache()") == 0);
		idx_t cached_blocks = 99;
		bool fully_cached = true;
		REQUIRE(duckdb_v2_file_get_cache_state(file, 500, 200000, &cached_blocks, &fully_cached, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(cached_blocks == 0);
		REQUIRE(!fully_cached);
		duckdb_v2_pinned_file_range_destroy(&range);
		REQUIRE(TagUsage(fx.conn, "CSV_READER") == 0);

		// the end of the file clamps the read
		REQUIRE(duckdb_v2_file_read_pinned(file, 100, MiB - 40, DUCKDB_V2_MEMORY_TAG_CSV_READER, &range, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(RangeMatches(range, MiB - 40, 40));
		duckdb_v2_pinned_file_range_destroy(&range);
		REQUIRE(duckdb_v2_file_read_pinned(file, 100, MiB + 5, DUCKDB_V2_MEMORY_TAG_CSV_READER, &range, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_pinned_file_range_get_part_count(range, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(count == 0);
		duckdb_v2_pinned_file_range_destroy(&range);

		// a tag is required whichever way the bytes are read
		REQUIRE(duckdb_v2_file_read_pinned(file, 100, 0, DUCKDB_V2_MEMORY_TAG_INVALID, &range, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(range == nullptr);
		duckdb_v2_file_destroy(&file);
	}
}

TEST_CASE("V2 buffer: null arguments", "[capi_v2][memory]") {
	EnvFixture fx;
	duckdb_v2_buffer_block_handle block = nullptr;
	duckdb_v2_buffer_pin_handle pin = nullptr;
	void *data = nullptr;
	idx_t size = 0;
	REQUIRE(duckdb_v2_context_buffer_allocate(nullptr, DUCKDB_V2_MEMORY_TAG_EXTENSION, 1, &block, &pin, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_context_buffer_allocate(nullptr, DUCKDB_V2_MEMORY_TAG_EXTENSION, 1, nullptr, &pin, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_buffer_block_pin(nullptr, &pin, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_buffer_block_pin(nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_buffer_pin_get_data(nullptr, &data, &size, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_buffer_pin_get_data(nullptr, nullptr, &size, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_buffer_pin_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_buffer_pin_destroy(&pin) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_buffer_block_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_buffer_block_destroy(&block) == DUCKDB_V2_ERROR_NONE);

	duckdb_v2_pinned_file_range_handle range = nullptr;
	const void *part = nullptr;
	idx_t count = 0;
	bool cached = false;
	REQUIRE(duckdb_v2_file_read_pinned(nullptr, 1, 0, DUCKDB_V2_MEMORY_TAG_EXTENSION, &range, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_file_get_cache_state(nullptr, 0, 1, &count, &cached, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_pinned_file_range_get_part_count(nullptr, &count, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_pinned_file_range_get_part(nullptr, 0, &part, &size, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_pinned_file_range_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_pinned_file_range_destroy(&range) == DUCKDB_V2_ERROR_NONE);
}

//! A metric of the root of the profile of the last query, as a number
double RootMetric(duckdb_v2_connection_handle conn, const std::string &name) {
	duckdb_v2_query_metrics_handle metrics = nullptr;
	REQUIRE(duckdb_v2_connection_get_query_metrics(conn, &metrics, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_query_metrics_node_handle root = nullptr;
	REQUIRE(duckdb_v2_query_metrics_get_root(metrics, &root, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_handle value = nullptr;
	bool present = false;
	REQUIRE(duckdb_v2_query_metrics_node_get_metric(root, name.data(), name.size(), &value, &present, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(present);
	double number = -1;
	REQUIRE(duckdb_v2_value_get_double(value, &number, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&value);
	duckdb_v2_query_metrics_destroy(&metrics);
	return number;
}

TEST_CASE("V2 buffer: an allocation counts in the memory the query allocated", "[capi_v2][memory]") {
	EnvFixture fx;
	ExecSQL(fx.conn, "SET threads=1");
	ExecSQL(fx.conn, "SET memory_limit='20MB'");
	ExecSQL(fx.conn, "SET enable_profiling='no_output'");
	RegisterScenarioFunction(fx.conn);

	std::vector<Allocation> results;
	scenario = [&](duckdb_v2_context_handle context) {
		results.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, 12 * MiB));
		// the memory limit holds as before: a second block of the size does not fit
		results.push_back(Allocate(context, DUCKDB_V2_MEMORY_TAG_EXTENSION, 12 * MiB));
	};
	ExecSQL(fx.conn, "SELECT * FROM capi_buffer()");
	scenario = nullptr;
	REQUIRE(results.size() == 2);
	REQUIRE(results[0].rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(results[1].rc == DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY);
	REQUIRE(results[1].block == nullptr);
	REQUIRE(RootMetric(fx.conn, "system.total_memory_allocated") >= static_cast<double>(12 * MiB));
	duckdb_v2_buffer_pin_destroy(&results[0].pin);
	duckdb_v2_buffer_block_destroy(&results[0].block);
	REQUIRE(TagUsage(fx.conn, "EXTENSION") == 0);
}

} // namespace buffer_tests

} // namespace test_capi_v2
