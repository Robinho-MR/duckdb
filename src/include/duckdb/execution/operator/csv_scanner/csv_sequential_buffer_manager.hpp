//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/csv_sequential_buffer_manager.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/condition_variable.hpp"

#include "duckdb/execution/operator/csv_scanner/csv_buffer_manager.hpp"

namespace duckdb {

//! Buffer manager for sequential sources (pipes, compressed or non-utf-8 files)
class CSVSequentialBufferManager : public CSVBufferManager {
public:
	CSVSequentialBufferManager(ClientContext &context, const CSVReaderOptions &options, const OpenFileInfo &file,
	                           bool per_file_single_threaded, unique_ptr<CSVFileHandle> file_handle);

	shared_ptr<CSVBufferHandle> GetBuffer(const idx_t buffer_idx) override;
	CSVBufferResidency GetBufferResidency(const idx_t buffer_idx, shared_ptr<CSVBufferHandle> &handle) override;
	CSVBufferExtent GetBufferExtent(const idx_t buffer_idx) override;
	bool TryScheduleLoad(const idx_t buffer_idx) override;
	void ResetBuffer(const idx_t buffer_idx) override;
	bool Done() const override;
	void ResetBufferManager() override;

private:
	void Initialize();
	//! Reads next buffer in reference to cached_buffers.front()
	//! Releases the chain's own pin on the predecessor of an accessed buffer
	void UnpinPrevious(const idx_t pos);

	//! The last buffer it was accessed
	shared_ptr<CSVBuffer> last_buffer;
	idx_t global_csv_pos = 0;
	//! If this buffer manager is done (i.e., no more buffers to read beyond the ones that were cached
	bool done = false;
	//! Whether a thread reads the next buffer, which happens without holding the main mutex
	bool loading = false;
	//! Signalled when a thread finished reading a buffer
	condition_variable load_cv;
	//! Buffers before this index are loaded by a load that was scheduled, as buffers are loaded in order
	idx_t scheduled_load_end = 0;
	unordered_set<idx_t> reset_when_possible;
	bool is_pipe;
};

} // namespace duckdb
