#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: MemoryReservation (Context::ReserveMemory), and the table function metrics callback. Both are
// only reachable from inside a callback, so the tests drive them through small table functions.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// What the reserve functions observed, latched for the test to assert on.
struct Observed {
	std::vector<idx_t> sizes;
	std::optional<int64_t> extension_usage_while_held;
};
Observed observed;
// A second connection to the database the scan runs in, to look at its memory while the scan holds a reservation.
Connection *probe_connection = nullptr;

int64_t ExtensionUsage(Connection &conn) {
	auto result = conn.Execute("SELECT coalesce(sum(memory_usage_bytes), 0)::BIGINT FROM duckdb_memory() "
	                           "WHERE tag = 'EXTENSION'");
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto view = chunk.GetVector(0).GetView();
	return view.Data<int64_t>()[view.SelAt(0)];
}

// cpp_reserve(n): reserves n bytes in its global init, grows the reservation by n in its exec, and produces no rows.
struct ReserveBind {
	int64_t bytes = 0;
	bool operator==(const ReserveBind &other) const {
		return bytes == other.bytes;
	}
};
struct ReserveGlobal {
	explicit ReserveGlobal(MemoryReservation reservation) : reservation(std::move(reservation)) {
	}
	MemoryReservation reservation;
	bool done = false;
};

void ReserveBind_(TableFunction::BindInput &input) {
	input.AddResultColumn("i", input.GetContext().GetFactory().ParseType("BIGINT"));
	input.SetBindData<ReserveBind>(ReserveBind {input.GetConstantArgument(0).Get<int64_t>()});
}

void ReserveInitGlobal(TableFunction::InitGlobalInput &input) {
	const auto bytes = input.GetBindData<ReserveBind>().bytes;
	input.SetGlobalState<ReserveGlobal>(input.GetContext().ReserveMemory(static_cast<idx_t>(bytes)));
}

void ReserveExec(TableFunction::ExecInput &input) {
	auto &global = input.GetGlobalState<ReserveGlobal>();
	const auto bytes = static_cast<idx_t>(input.GetBindData<ReserveBind>().bytes);
	if (!global.done) {
		global.done = true;
		observed.sizes.push_back(global.reservation.GetSize());
		if (probe_connection) {
			observed.extension_usage_while_held = ExtensionUsage(*probe_connection);
		}
		global.reservation.Resize(bytes * 2);
		observed.sizes.push_back(global.reservation.GetSize());
		global.reservation.Resize(bytes / 2);
		observed.sizes.push_back(global.reservation.GetSize());
	}
	input.GetOutputChunk().GetVector(0).SetSize(0);
}

void RegisterReserve(Connection &conn) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName("cpp_reserve");
	function.GetSignature().AddParameter("n", conn.GetFactory().ParseType("BIGINT"));
	function.SetBindCallback(ReserveBind_).SetInitGlobalCallback(ReserveInitGlobal).SetExecCallback(ReserveExec);
	conn.Register(function);
}

// cpp_metrics(): produces no rows and reports 123 bytes scanned. A bad metric name is refused.
bool bad_metric_refused = false;

void MetricsBind(TableFunction::BindInput &input) {
	input.AddResultColumn("i", input.GetContext().GetFactory().ParseType("BIGINT"));
}

void MetricsExec(TableFunction::ExecInput &input) {
	input.GetOutputChunk().GetVector(0).SetSize(0);
}

void MetricsCb(TableFunction::MetricsInput &input) {
	try {
		input.SetMetric("operator.no_such_metric", 1);
	} catch (InvalidInputException &) {
		bad_metric_refused = true;
	}
	input.SetMetric("operator.bytes_scanned", 123);
}

// cpp_buffer(): runs `buffer_scenario` with the context of its bind, and produces no rows.
std::function<void(const Context &)> buffer_scenario;

void BufferBind(TableFunction::BindInput &input) {
	input.AddResultColumn("i", input.GetContext().GetFactory().ParseType("BIGINT"));
	if (buffer_scenario) {
		buffer_scenario(input.GetContext());
	}
}

void RegisterBuffer(Connection &conn) {
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName("cpp_buffer");
	function.SetBindCallback(BufferBind).SetExecCallback(MetricsExec);
	conn.Register(function);
}

int64_t TagUsage(Connection &conn, const std::string &tag) {
	auto result = conn.Execute("SELECT coalesce(sum(memory_usage_bytes), 0)::BIGINT FROM duckdb_memory() "
	                           "WHERE tag = '" +
	                           tag + "'");
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto view = chunk.GetVector(0).GetView();
	return view.Data<int64_t>()[view.SelAt(0)];
}

bool Matches(const uint8_t *data, idx_t size, idx_t location) {
	for (idx_t i = 0; i < size; i++) {
		if (data[i] != static_cast<uint8_t>((location + i) * 13)) {
			return false;
		}
	}
	return true;
}

} // namespace

TEST_CASE("Stable C++API: buffer blocks and ManagedBuffer", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 1").Drain();
	RegisterBuffer(conn);

	std::unique_ptr<BufferBlock> kept;
	std::vector<idx_t> capacities;
	bool contents_kept = false;
	bool rejected_tag = false;
	std::vector<bool> checks;
	buffer_scenario = [&](const Context &context) {
		auto allocation = context.AllocateBuffer(MemoryTag::PARQUET_READER, 1000);
		std::memset(allocation.pin.Data(), 7, 1000);
		kept = std::unique_ptr<BufferBlock>(new BufferBlock(std::move(allocation.block)));

		ManagedBuffer buffer(MemoryTag::PARQUET_READER);
		checks.push_back(buffer.Data() == nullptr);
		auto data = buffer.Resize(context, 1000);
		capacities.push_back(buffer.Capacity());
		std::memset(data, 5, 1000);
		buffer.Unpin();
		checks.push_back(buffer.Data() == nullptr);
		buffer.Pin();
		contents_kept = buffer.Data()[999] == 5;
		// within the capacity of a pinned buffer, nothing is reallocated
		checks.push_back(buffer.Resize(context, 10) == buffer.Data());
		buffer.Resize(context, 5000);
		capacities.push_back(buffer.Capacity());
		buffer.Unpin();
		buffer.Resize(context, 100);
		capacities.push_back(buffer.Capacity());
		// a large buffer takes the whole power of two its block fills, so growing it stays in the next power of two
		buffer.Resize(context, 200000);
		capacities.push_back(buffer.Capacity());
		buffer.Resize(context, 300000);
		capacities.push_back(buffer.Capacity());
		buffer.Reset();
		checks.push_back(buffer.Capacity() == 0);
		try {
			context.AllocateBuffer(MemoryTag::INVALID, 10);
		} catch (InvalidInputException &) {
			rejected_tag = true;
		}
	};
	conn.Execute("SELECT * FROM cpp_buffer()").Drain();
	buffer_scenario = nullptr;
	REQUIRE(capacities.size() == 5);
	REQUIRE(capacities[0] >= 1000);
	// a pinned buffer at least doubles when it grows
	REQUIRE(capacities[1] >= 2 * capacities[0]);
	// an unpinned one is allocated fresh at the size asked for
	REQUIRE(capacities[2] >= 100);
	REQUIRE(capacities[2] < capacities[1]);
	REQUIRE(capacities[3] > 252 * 1024);
	REQUIRE(capacities[3] < 256 * 1024);
	REQUIRE(capacities[4] > 508 * 1024);
	REQUIRE(capacities[4] < 512 * 1024);
	REQUIRE(contents_kept);
	REQUIRE(rejected_tag);
	REQUIRE(checks == std::vector<bool> {true, true, true, true});

	// the block outlives its query; unpinned, it is still listed until it is destroyed
	REQUIRE(kept);
	{
		auto pin = kept->Pin();
		REQUIRE(pin.Size() >= 1000);
		REQUIRE(pin.Data()[0] == 7);
		REQUIRE(pin.Data()[999] == 7);
		REQUIRE(TagUsage(conn, "PARQUET_READER") >= 1000);
	}
	kept.reset();
	REQUIRE(TagUsage(conn, "PARQUET_READER") == 0);

	// a block that does not fit fails with out of memory
	conn.Execute("SET memory_limit = '20MB'").Drain();
	buffer_scenario = [&](const Context &context) {
		context.AllocateBuffer(MemoryTag::EXTENSION, 100000000);
	};
	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT * FROM cpp_buffer()").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY));
	buffer_scenario = nullptr;
}

TEST_CASE("Stable C++API: a buffer block counts in the memory the query allocated", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	conn.Execute("SET threads = 1").Drain();
	RegisterBuffer(conn);
	conn.EnableProfiling();

	std::unique_ptr<BufferBlock> kept;
	buffer_scenario = [&](const Context &context) {
		auto allocation = context.AllocateBuffer(MemoryTag::EXTENSION, 3000000);
		kept = std::unique_ptr<BufferBlock>(new BufferBlock(std::move(allocation.block)));
	};
	conn.Execute("SELECT * FROM cpp_buffer()").Drain();
	buffer_scenario = nullptr;
	auto metrics = conn.GetQueryMetrics();
	auto allocated = metrics.GetRoot().GetMetric("system.total_memory_allocated");
	REQUIRE(allocated.has_value());
	REQUIRE(allocated->Get<uint64_t>() >= 3000000);
	kept.reset();
	REQUIRE(TagUsage(conn, "EXTENSION") == 0);
}

TEST_CASE("Stable C++API: pinned file reads", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto fs = conn.GetFileSystem();
	auto path = duckdb::TestCreatePath("cpp_pinned_read.bin");
	constexpr idx_t FILE_SIZE = 1 << 20;
	{
		std::vector<uint8_t> bytes(FILE_SIZE);
		for (idx_t i = 0; i < FILE_SIZE; i++) {
			bytes[i] = static_cast<uint8_t>(i * 13);
		}
		auto file = fs.OpenFile(path, {FileFlags::WRITE, FileFlags::FILE_CREATE_NEW});
		REQUIRE(file.Write(bytes.data(), bytes.size()) == bytes.size());
	}

	// cached with exact reads, cached on the cache's block grid, and not cached
	for (idx_t variant = 0; variant < 3; variant++) {
		const bool cached = variant < 2;
		const bool exact = variant == 0;
		std::vector<FileFlags> flags {FileFlags::READ};
		if (cached) {
			flags.push_back(FileFlags::EXTERNAL_FILE_CACHE);
		}
		if (exact) {
			flags.push_back(FileFlags::EXACT_READS);
		}
		// a new database each time, so that nothing is cached yet
		auto variant_db = Instance(":memory:");
		auto variant_conn = variant_db.Connect();
		variant_conn.Execute("SET threads = 1").Drain();
		variant_conn.Execute("SET cache_local_files = true").Drain();
		RegisterBuffer(variant_conn);
		auto file = variant_conn.GetFileSystem().OpenFile(path, flags);
		REQUIRE(!file.GetCacheState(0, 4096).fully_cached);

		// two separate reads, then one across both: from the cache that may come back in several parts
		auto first = file.ReadPinned(4096, 0, MemoryTag::PARQUET_READER);
		auto second = file.ReadPinned(4096, 4096, MemoryTag::PARQUET_READER);
		REQUIRE(first.Size() == 4096);
		REQUIRE(second.Size() == 4096);
		auto state = file.GetCacheState(0, 8192);
		REQUIRE(state.fully_cached == cached);
		// only reads kept as asked for leave blocks smaller than the cache's maximum
		REQUIRE((state.cached_block_count > 0) == exact);
		auto both = file.ReadPinned(8192, 0, MemoryTag::PARQUET_READER);
		REQUIRE(both.Size() == 8192);
		REQUIRE(both.PartCount() >= 1);
		if (!cached) {
			REQUIRE(both.PartCount() == 1);
		}
		bool contiguous_ok = false;
		buffer_scenario = [&](const Context &context) {
			ManagedBuffer scratch(MemoryTag::PARQUET_READER);
			contiguous_ok = Matches(both.Contiguous(context, scratch), 8192, 0);
		};
		variant_conn.Execute("SELECT * FROM cpp_buffer()").Drain();
		buffer_scenario = nullptr;
		REQUIRE(contiguous_ok);
		for (idx_t i = 0; i < both.PartCount(); i++) {
			REQUIRE(both.GetPart(i).data != nullptr);
		}
		REQUIRE((TagUsage(variant_conn, "PARQUET_READER") > 0) == !cached);

		// the end of the file clamps the read
		REQUIRE(file.ReadPinned(100, FILE_SIZE - 10, MemoryTag::PARQUET_READER).Size() == 10);
		REQUIRE(file.ReadPinned(100, FILE_SIZE, MemoryTag::PARQUET_READER).PartCount() == 0);
		REQUIRE_THROWS_MATCHES(both.GetPart(both.PartCount()), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
}

TEST_CASE("Stable C++API: reserve memory", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto probe = db.Connect();
	probe_connection = &probe;
	observed = Observed {};
	conn.Execute("SET threads = 1").Drain();
	RegisterReserve(conn);

	REQUIRE(ExtensionUsage(conn) == 0);
	conn.Execute("SELECT * FROM cpp_reserve(10000000)").Drain();
	REQUIRE(observed.sizes == std::vector<idx_t> {10000000, 20000000, 5000000});
	// the reservation counts as EXTENSION memory while it is held, and not any more once the query is gone
	REQUIRE(observed.extension_usage_while_held.has_value());
	REQUIRE(*observed.extension_usage_while_held >= 10000000);
	REQUIRE(ExtensionUsage(conn) == 0);

	// a reservation that does not fit fails the query with an out of memory error, and holds nothing back
	conn.Execute("SET memory_limit = '50MB'").Drain();
	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT * FROM cpp_reserve(1000000000)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY));
	REQUIRE(ExtensionUsage(conn) == 0);

	// growing past the limit fails and leaves the reservation as it was
	observed = Observed {};
	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT * FROM cpp_reserve(40000000)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY));
	REQUIRE(observed.sizes == std::vector<idx_t> {40000000});
	REQUIRE(ExtensionUsage(conn) == 0);

	// a size the memory accounting cannot hold is refused: here UINT64_MAX and 2^63 + 2^62, as BIGINT
	for (auto bytes : {"-1", "-4611686018427387904"}) {
		REQUIRE_THROWS_MATCHES(conn.Execute(std::string("SELECT * FROM cpp_reserve(") + bytes + ")").Drain(), Exception,
		                       HasErrorCode(DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY));
		REQUIRE(ExtensionUsage(conn) == 0);
	}

	// sizes at and just below the largest accountable one must not wrap the counters and defeat the limit
	for (auto bytes : {"9223372036854775807", "9223372036854775806", "9223372036854775000"}) {
		REQUIRE_THROWS_MATCHES(conn.Execute(std::string("SELECT * FROM cpp_reserve(") + bytes + ")").Drain(), Exception,
		                       HasErrorCode(DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY));
		REQUIRE(ExtensionUsage(conn) == 0);
	}
	// the limit still holds afterwards
	REQUIRE_THROWS_MATCHES(conn.Execute("SELECT * FROM cpp_reserve(1000000000)").Drain(), Exception,
	                       HasErrorCode(DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY));

	// a zero reservation is fine
	conn.Execute("SELECT * FROM cpp_reserve(0)").Drain();
	probe_connection = nullptr;
}

TEST_CASE("Stable C++API: table function metrics callback", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto function = TableFunction::Create(conn.GetFactory());
	function.SetName("cpp_metrics");
	function.SetBindCallback(MetricsBind).SetExecCallback(MetricsExec).SetMetricsCallback(MetricsCb);
	conn.Register(function);

	bad_metric_refused = false;
	conn.EnableProfiling();
	conn.Execute("SELECT * FROM cpp_metrics()").Drain();
	REQUIRE(bad_metric_refused);

	auto metrics = conn.GetQueryMetrics();
	auto root = metrics.GetRoot();
	auto total = root.GetMetric("query.total_bytes_scanned");
	REQUIRE(total.has_value());
	REQUIRE(total->Get<uint64_t>() == 123);
}
