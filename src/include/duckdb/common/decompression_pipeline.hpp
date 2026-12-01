//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/decompression_pipeline.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/deque.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/condition_variable.hpp"
#include "duckdb/common/compressed_file_system.hpp"

namespace duckdb {
class AsyncTask;
class Context;
class ManagedAsyncMemoryGovernor;

//! Sizes and limits of a decompression pipeline
struct DecompressionPipelineConfig {
	//! Bytes of compressed data read per I/O request
	idx_t chunk_size = 0;
	//! Bytes of decompressed data per output block
	idx_t block_size = 0;
	//! Compressed bytes read ahead of the reader while the stream is decoded sequentially
	idx_t sequential_read_ahead = 0;
	//! Upper bound on the compressed bytes read ahead, and on the decompressed bytes decoded ahead
	idx_t max_read_ahead = 0;
	//! Compressed bytes of independent frames decoded per job
	idx_t min_job_size = 0;
	//! Maximum number of decode tasks
	idx_t max_workers = 0;
	//! Maximum number of concurrent reads
	idx_t max_reads = 0;
	//! Whether tasks can run on the async I/O pool, the reader does all the work itself otherwise
	bool background = false;

	static DecompressionPipelineConfig Create(Context &context, FileHandle &child_handle);
};

//! Reads a compressed file by decoupling I/O, decompression and the consumer of the decompressed data.
//! Compressed chunks are read ahead and decoded into blocks, while Read hands out the decoded blocks in order. The
//! stream is decoded by jobs: the last job decodes the stream sequentially until its end. When the format has
//! independently decodable frames, a frame scanner finds the frame ends in the chunks that were read, and the last job
//! is cut at a frame end so the frames after it are decoded in parallel by new jobs.
//! The pipeline runs no threads of its own: CreateTasks hands out read and decode tasks for the reader to schedule on
//! the async I/O pool, and Read performs work itself while it waits, so progress never depends on these tasks.
class DecompressionPipeline : public enable_shared_from_this<DecompressionPipeline> {
	friend class DecompressionTask;

public:
	DecompressionPipeline(Context &context, CompressedFileSystem &fs, FileHandle &child_handle, const string &path,
	                      unique_ptr<StreamDecoder> initial_decoder, DecompressionPipelineConfig config);
	~DecompressionPipeline();

public:
	//! Read up to nr_bytes of decompressed data, returns fewer bytes only at the end of the stream
	idx_t Read(data_ptr_t buffer, idx_t nr_bytes);
	//! The compressed bytes consumed by the decompressed data handed out so far
	idx_t GetProgress() const;
	//! Tasks for the reads that can be done ahead of the reader, on the async I/O pool. The decoding is done by their
	//! follow-up tasks, on the regular pool
	vector<unique_ptr<AsyncTask>> CreateTasks();
	//! Stop handing out work and wait for the running tasks, after which the child handle is no longer used
	void Shutdown();

private:
	struct CompressedChunk {
		//! Offset of the chunk in the compressed stream
		idx_t offset = 0;
		idx_t size = 0;
		bool ready = false;
		AllocatedData data;

		idx_t End() const {
			return offset + size;
		}
	};
	struct DecodedBlock {
		AllocatedData data;
		idx_t size = 0;
		//! The compressed stream offset the decoder reached when this block was completed
		idx_t compressed_end = 0;
	};
	struct DecodeJob {
		//! Range of the compressed stream this job decodes, the end is invalid while it runs until the end of the
		//! stream. The end is always the end of a frame
		idx_t start = 0;
		optional_idx end;
		//! Position up to which the input was decoded
		idx_t position = 0;
		unique_ptr<StreamDecoder> decoder;
		//! Whether a thread is decoding this job, the input size it claimed, and whether that thread is the reader
		bool claimed = false;
		idx_t claimed_size = 0;
		bool claimed_by_reader = false;
		bool finished = false;
		//! Decoded blocks waiting for the reader
		deque<DecodedBlock> blocks;
	};
	enum class WorkType : uint8_t { NONE, READ, DECODE };
	struct WorkItem {
		WorkType type = WorkType::NONE;
		shared_ptr<CompressedChunk> chunk;
		optional_ptr<DecodeJob> job;
		//! The bytes to read, or the part of the chunk to decode
		idx_t input_offset = 0;
		idx_t input_size = 0;
		//! Whether the input reaches the end of the job's input (for reads: the end of the stream was reached)
		bool last_input = false;
		//! Results of decode work: the decoded block and its capacity, the input bytes consumed, whether the job
		//! finished
		DecodedBlock block;
		idx_t block_capacity = 0;
		idx_t consumed = 0;
		bool finished = false;
	};

private:
	//! Fetch the next decoded block for the reader, returns false at the end of the stream
	bool NextBlock();

	//! Claim work of the given type (any type for NONE), preferring to decode preferred_job.
	//! Returns a NONE item if there is no work
	WorkItem ClaimWork(WorkType type, optional_ptr<DecodeJob> preferred_job);
	bool CanRead() const;
	bool TryClaimRead(WorkItem &item);
	bool CanDecode(const DecodeJob &job, bool is_head, shared_ptr<CompressedChunk> &input) const;
	bool TryClaimDecode(DecodeJob &job, bool is_head, WorkItem &item);
	//! Perform claimed work outside of the lock and publish its result, recording any error it throws
	void RunWork(unique_lock<mutex> &guard, WorkItem &item);
	//! The parts of work done without holding the lock
	void ReadChunk(WorkItem &item);
	void DecodeInput(WorkItem &item);
	//! Publish the result of work, with the lock held
	void CompleteRead(WorkItem &item);
	void CompleteDecode(WorkItem &item);

	//! Feed the chunks that became ready to the frame scanner, and split the last job at the frames it found
	void ScanChunks();
	void SplitLastJob();
	//! Free the chunks no job needs anymore
	void ReleaseChunks();
	bool FindReadyChunk(idx_t offset, shared_ptr<CompressedChunk> &result) const;
	bool ReachedEndOfInput(const DecodeJob &job) const;
	//! The position of the first job that is still decoding, the chunks before it are no longer needed
	idx_t DecodePosition() const;
	//! The compressed bytes to read ahead of the decode position, and the decompressed bytes to decode ahead of the
	//! reader, if memory allows
	idx_t DesiredReadAhead() const;
	idx_t DesiredDecodeAhead() const;
	//! The memory the read and decoded data held ahead of the reader may take
	idx_t MemoryBudget() const;
	void UpdateReservation();
	//! The compressed bytes to read ahead of the decode position
	idx_t ReadAhead() const;
	//! The decoded blocks the jobs may hold
	idx_t MaxBlocks() const;
	struct TaskCounts {
		idx_t reads = 0;
		idx_t decodes = 0;
	};
	//! The number of tasks of the given type that have work to do
	idx_t CountTaskWork(WorkType type) const;
	//! Whether the reader decodes a job, which a decode task takes over once the reader finished its step
	bool ReaderDecodes() const;
	//! Reserve the tasks for the work that can be done, with the lock held, and create them without it. Without
	//! decode tasks, a read task is reserved for decode work, to hand out the decode tasks once it finished
	TaskCounts ReserveTasks(bool decode_tasks);
	vector<unique_ptr<AsyncTask>> MakeTasks(TaskCounts counts);
	//! Body of a task: performs work of its type until there is none left, returns the follow-up tasks
	vector<unique_ptr<AsyncTask>> RunTask(WorkType type);
	//! Called for a task that is destroyed without running
	void DropTask(WorkType type);
	idx_t &PendingTasks(WorkType type);
	void ThrowIfError();

private:
	Context &context;
	CompressedFileSystem &fs;
	FileHandle &child_handle;
	string path;
	//! Whether chunks are read at their offset, rather than in sequence from the current position
	bool seekable;
	DecompressionPipelineConfig config;
	Allocator &allocator;
	unique_ptr<StreamFrameScanner> scanner;
	unique_ptr<StreamDecoder> initial_decoder;

	mutex lock;
	//! Signalled when a block, error or end of stream becomes available to the reader
	condition_variable reader_cv;
	//! Compressed chunks in stream order, freed from the front
	deque<shared_ptr<CompressedChunk>> chunks;
	//! Offset of the next chunk to read
	idx_t next_read_offset = 0;
	idx_t reads_in_flight = 0;
	//! The size of the compressed stream, known up front for files that can seek, or once the end was read
	optional_idx stream_size;
	//! Decode jobs in stream order, the reader consumes the blocks of the front job. The stream is at its end once
	//! the last job finished and all jobs were consumed
	deque<unique_ptr<DecodeJob>> jobs;
	//! Offset up to which chunks were fed to the scanner
	idx_t scanned_end = 0;
	//! Ends of frames found by the scanner within the last job
	deque<idx_t> pending_frame_ends;
	//! Number of frame ends found, and the offset of the last one
	idx_t frame_count = 0;
	idx_t last_frame_end = 0;
	//! Decoded blocks waiting for the reader, over all jobs
	idx_t outstanding_blocks = 0;
	//! The bytes the reader requested in its last read
	idx_t request_size = 0;
	//! Tasks handed out that did not start yet, by type
	idx_t pending_read_tasks = 0;
	idx_t pending_decode_tasks = 0;
	//! Tasks performing work, Shutdown waits for them
	idx_t running_tasks = 0;
	idx_t running_decode_tasks = 0;
	condition_variable task_cv;
	bool shutdown = false;
	bool has_error = false;
	ErrorData error;
	//! The block the reader is copying from, owned by the reader
	DecodedBlock reader_block;
	idx_t reader_block_offset = 0;
	atomic<idx_t> progress {0};
	//! Reserves the memory for the data held ahead of the reader
	unique_ptr<ManagedAsyncMemoryGovernor> memory_governor;
	idx_t reserved_bytes = 0;
};

} // namespace duckdb
