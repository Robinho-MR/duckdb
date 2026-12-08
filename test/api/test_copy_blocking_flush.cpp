#include "catch.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <condition_variable>
#include <thread>

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS
namespace {

//! Calls back the interrupt states of blocked flushes on a thread of its own
class BlockingCopyWaker {
public:
	BlockingCopyWaker() : thread([this]() { Run(); }) {
	}
	~BlockingCopyWaker() {
		{
			lock_guard<mutex> guard(lock);
			stopped = true;
		}
		cv.notify_all();
		thread.join();
	}

	void Wake(const InterruptState &interrupt_state) {
		{
			lock_guard<mutex> guard(lock);
			pending.push_back(interrupt_state);
		}
		cv.notify_all();
	}

private:
	void Run() {
		unique_lock<mutex> guard(lock);
		while (true) {
			cv.wait(guard, [&]() { return stopped || !pending.empty(); });
			if (pending.empty()) {
				return;
			}
			auto interrupt_state = pending.front();
			pending.erase(pending.begin());
			guard.unlock();
			interrupt_state.Callback();
			guard.lock();
		}
	}

	mutex lock;
	std::condition_variable cv;
	vector<InterruptState> pending;
	bool stopped = false;
	std::thread thread;
};

struct BlockingCopyInfo : CopyFunctionInfo {
	BlockingCopyWaker waker;
	mutex lock;
	vector<int64_t> rows;
	idx_t flushes = 0;
	idx_t blocked_flushes = 0;
};

struct BlockingCopyBindData : FunctionData {
	explicit BlockingCopyBindData(shared_ptr<CopyFunctionInfo> info_p) : info(std::move(info_p)) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<BlockingCopyBindData>(info);
	}
	bool Equals(const FunctionData &other) const override {
		return info == other.Cast<BlockingCopyBindData>().info;
	}
	BlockingCopyInfo &GetInfo() const {
		return info->Cast<BlockingCopyInfo>();
	}

	shared_ptr<CopyFunctionInfo> info;
};

struct BlockingCopyGlobalData : GlobalFunctionData {};
struct BlockingCopyLocalData : LocalFunctionData {};
struct BlockingCopyBatch : PreparedBatchData {
	vector<int64_t> rows;
};

unique_ptr<FunctionData> BlockingCopyBind(ClientContext &, CopyFunctionBindInput &input, const vector<Identifier> &,
                                          const vector<LogicalType> &) {
	return make_uniq<BlockingCopyBindData>(input.function_info);
}

unique_ptr<LocalFunctionData> BlockingCopyInitializeLocal(ExecutionContext &, const FunctionData &) {
	return make_uniq<BlockingCopyLocalData>();
}

unique_ptr<GlobalFunctionData> BlockingCopyInitializeGlobal(ClientContext &, const FunctionData &, const string &) {
	return make_uniq<BlockingCopyGlobalData>();
}

CopyToResultType BlockingCopySink(ExecutionContext &, CopyToSinkInput &input) {
	throw InternalException("the blocking copy function writes batches");
}

void BlockingCopyCombine(ExecutionContext &, const FunctionData &, GlobalFunctionData &, LocalFunctionData &) {
}

void BlockingCopyFinalize(ClientContext &, const FunctionData &, GlobalFunctionData &) {
}

unique_ptr<PreparedBatchData> BlockingCopyPrepare(ClientContext &, const FunctionData &, GlobalFunctionData &,
                                                  unique_ptr<ColumnDataCollection> collection) {
	auto result = make_uniq<BlockingCopyBatch>();
	for (auto &chunk : collection->Chunks()) {
		for (auto row : chunk.data[0].Values<int64_t>()) {
			result->rows.push_back(row.GetValue());
		}
	}
	return std::move(result);
}

//! Blocks every other flush that can block: the flush is called again with the same batch once it is called back
CopyToResultType BlockingCopyFlush(ClientContext &, CopyToFlushBatchInput &input) {
	auto &info = input.bind_data.Cast<BlockingCopyBindData>().GetInfo();
	auto &batch = input.batch.Cast<BlockingCopyBatch>();
	lock_guard<mutex> guard(info.lock);
	info.flushes++;
	if (input.interrupt_state.CanCallback() && info.flushes % 2 == 1) {
		info.blocked_flushes++;
		info.waker.Wake(input.interrupt_state);
		return CopyToResultType::BLOCKED;
	}
	info.rows.insert(info.rows.end(), batch.rows.begin(), batch.rows.end());
	return CopyToResultType::FINISHED;
}

CopyFunctionExecutionMode BlockingCopyExecutionMode(bool preserve_insertion_order, bool supports_batch_index) {
	if (!preserve_insertion_order) {
		return CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
	}
	if (supports_batch_index) {
		return CopyFunctionExecutionMode::BATCH_COPY_TO_FILE;
	}
	return CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
}

shared_ptr<BlockingCopyInfo> RegisterBlockingCopy(DuckDB &db) {
	auto info = make_shared_ptr<BlockingCopyInfo>();
	CopyFunction function {Identifier("copy_blocking")};
	function.copy_to_bind = BlockingCopyBind;
	function.copy_to_initialize_local = BlockingCopyInitializeLocal;
	function.copy_to_initialize_global = BlockingCopyInitializeGlobal;
	function.copy_to_sink = BlockingCopySink;
	function.copy_to_combine = BlockingCopyCombine;
	function.copy_to_finalize = BlockingCopyFinalize;
	function.execution_mode = BlockingCopyExecutionMode;
	function.prepare_batch = BlockingCopyPrepare;
	function.flush_batch = BlockingCopyFlush;
	function.extension = "test";
	function.function_info = info;

	ExtensionInfo extension_info {};
	ExtensionActiveLoad load_info {*db.instance, extension_info, "copy_blocking_test", ""};
	ExtensionLoader loader {load_info};
	loader.RegisterFunction(function);
	return info;
}

} // namespace

TEST_CASE("COPY flushes a batch again after the copy function blocked it", "[api][copy]") {
	constexpr idx_t ROW_COUNT = 1000000;
	DuckDB db(nullptr);
	Connection connection(db);
	auto info = RegisterBlockingCopy(db);
	REQUIRE_NO_FAIL(connection.Query("SET threads=4"));
	auto path = TestCreatePath("blocking_copy.out");

	for (auto preserve_order : {true, false}) {
		{
			lock_guard<mutex> guard(info->lock);
			info->rows.clear();
			info->flushes = 0;
			info->blocked_flushes = 0;
		}
		REQUIRE_NO_FAIL(
		    connection.Query(StringUtil::Format("SET preserve_insertion_order=%s", preserve_order ? "true" : "false")));
		auto result = connection.Query(StringUtil::Format(
		    "COPY (SELECT i FROM range(%llu) t(i)) TO '%s' (FORMAT copy_blocking)", ROW_COUNT, path));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(ROW_COUNT)}));

		lock_guard<mutex> guard(info->lock);
		REQUIRE(info->blocked_flushes > 0);
		REQUIRE(info->rows.size() == ROW_COUNT);
		auto rows = info->rows;
		if (!preserve_order) {
			std::sort(rows.begin(), rows.end());
		}
		bool all_rows = true;
		for (idx_t i = 0; i < ROW_COUNT; i++) {
			if (rows[i] != NumericCast<int64_t>(i)) {
				all_rows = false;
				break;
			}
		}
		REQUIRE(all_rows);
	}
}
#endif
