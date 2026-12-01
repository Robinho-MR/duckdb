#include "duckdb/common/decompression_pipeline.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/serializer/async_memory_governor.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

#include <algorithm>

namespace duckdb {

//! Compressed bytes per read of a local file
static constexpr idx_t LOCAL_CHUNK_SIZE = 1ULL << 18;
//! Compressed bytes per read of a remote file, so it takes few requests
static constexpr idx_t REMOTE_CHUNK_SIZE = 1ULL << 23;
static constexpr idx_t DECODED_BLOCK_SIZE = 1ULL << 20;
//! Decompressed bytes per block when memory is too tight to decode ahead
static constexpr idx_t SMALL_DECODED_BLOCK_SIZE = 1ULL << 18;
static constexpr idx_t MAX_READ_AHEAD = 1ULL << 26;
//! Decompressed bytes each worker may decode ahead when frames are decoded in parallel
static constexpr idx_t WORKER_DECODE_AHEAD = 1ULL << 22;
static constexpr idx_t MIN_JOB_SIZE = 1ULL << 18;
//! Upper bound on the decode tasks of one pipeline
static constexpr idx_t MAX_PIPELINE_WORKERS = 16;
static constexpr idx_t MAX_PARALLEL_READS = 4;
//! Blocks the job the reader consumes from may always hold, so it progresses when later jobs hold the budget
static constexpr idx_t HEAD_JOB_BLOCKS = 2;

DecompressionPipelineConfig DecompressionPipelineConfig::Create(Context &context, FileHandle &child_handle) {
	DecompressionPipelineConfig config;
	auto &scheduler = context.GetTaskScheduler();
	config.chunk_size = FileSystem::IsRemoteFile(child_handle.path) ? REMOTE_CHUNK_SIZE : LOCAL_CHUNK_SIZE;
	config.block_size = DECODED_BLOCK_SIZE;
	config.sequential_read_ahead = MaxValue<idx_t>(16 * LOCAL_CHUNK_SIZE, 2 * config.chunk_size);
	config.max_read_ahead = MAX_READ_AHEAD;
	config.min_job_size = MIN_JOB_SIZE;
	config.max_workers = MinValue<idx_t>(MaxValue<idx_t>(scheduler.NumberOfThreads(), 1), MAX_PIPELINE_WORKERS);
	const bool parallel_reads =
	    child_handle.CanSeek() && (child_handle.OnDiskFile() || child_handle.GetFlags().RequireParallelAccess());
	config.max_reads = parallel_reads ? MAX_PARALLEL_READS : 1;
	config.background = scheduler.NumberOfAsyncThreads() > 0;
	return config;
}

//! Reads (on the async I/O pool) or decodes (on the regular pool) for a pipeline, until there is no work of its type
//! left. Its follow-up tasks perform the work it made possible
class DecompressionTask : public AsyncTask {
public:
	DecompressionTask(weak_ptr<DecompressionPipeline> pipeline_p, DecompressionPipeline::WorkType type_p,
	                  idx_t io_size_p)
	    : pipeline(std::move(pipeline_p)), type(type_p), io_size(io_size_p) {
	}
	~DecompressionTask() override {
		if (executed) {
			return;
		}
		auto target = pipeline.lock();
		if (target) {
			target->DropTask(type);
		}
	}

	void Execute() override {
		executed = true;
		// the task does nothing once the pipeline is gone
		auto target = pipeline.lock();
		if (target) {
			follow_up_tasks = target->RunTask(type);
		}
	}
	idx_t GetIOSize() const override {
		return io_size;
	}
	TaskSchedulerType GetPool(TaskSchedulerType scheduled_pool) const override {
		return type == DecompressionPipeline::WorkType::READ ? TaskSchedulerType::ASYNC : TaskSchedulerType::REGULAR;
	}
	vector<unique_ptr<AsyncTask>> TakeFollowUpTasks() override {
		return std::move(follow_up_tasks);
	}

private:
	weak_ptr<DecompressionPipeline> pipeline;
	DecompressionPipeline::WorkType type;
	idx_t io_size;
	bool executed = false;
	vector<unique_ptr<AsyncTask>> follow_up_tasks;
};

DecompressionPipeline::DecompressionPipeline(Context &context_p, CompressedFileSystem &fs_p, FileHandle &child_handle_p,
                                             const string &path_p, unique_ptr<StreamDecoder> initial_decoder_p,
                                             DecompressionPipelineConfig config_p)
    : context(context_p), fs(fs_p), child_handle(child_handle_p), path(path_p), seekable(child_handle_p.CanSeek()),
      config(config_p), allocator(BufferAllocator::Get(context_p)), initial_decoder(std::move(initial_decoder_p)) {
	D_ASSERT(config.chunk_size > 0 && config.block_size > 0 && config.max_reads > 0);
	if (seekable) {
		stream_size = child_handle.GetFileSize();
	}
	scanner = fs.CreateFrameScanner();
	if (config.background) {
		memory_governor = make_uniq<ManagedAsyncMemoryGovernor>(context);
	}
	lock_guard<mutex> guard(lock);
	// the stream is decoded sequentially, until frames are found to decode in parallel
	jobs.push_back(make_uniq<DecodeJob>());
	ScanChunks();
}

DecompressionPipeline::~DecompressionPipeline() {
	Shutdown();
}

void DecompressionPipeline::Shutdown() {
	unique_lock<mutex> guard(lock);
	shutdown = true;
	task_cv.wait(guard, [&]() { return running_tasks == 0; });
}

idx_t &DecompressionPipeline::PendingTasks(WorkType type) {
	return type == WorkType::READ ? pending_read_tasks : pending_decode_tasks;
}

bool DecompressionPipeline::ReaderDecodes() const {
	for (auto &job : jobs) {
		if (job->claimed_by_reader) {
			return true;
		}
	}
	return false;
}

idx_t DecompressionPipeline::CountTaskWork(WorkType type) const {
	if (type == WorkType::READ) {
		return CanRead() ? config.max_reads - reads_in_flight : 0;
	}
	// a stream without independent frames is decoded by one task at a time
	const idx_t max_tasks = frame_count > 0 ? config.max_workers : 1;
	idx_t count = running_decode_tasks;
	shared_ptr<CompressedChunk> input;
	for (idx_t job_idx = 0; job_idx < jobs.size() && count < max_tasks; job_idx++) {
		if (CanDecode(*jobs[job_idx], job_idx == 0, input)) {
			count++;
		}
	}
	return count - running_decode_tasks;
}

DecompressionPipeline::TaskCounts DecompressionPipeline::ReserveTasks(bool decode_tasks) {
	TaskCounts counts;
	if (!config.background || shutdown || has_error) {
		return counts;
	}
	UpdateReservation();
	auto read_work = CountTaskWork(WorkType::READ);
	auto decode_work = CountTaskWork(WorkType::DECODE);
	if (decode_tasks) {
		counts.decodes = decode_work > pending_decode_tasks ? decode_work - pending_decode_tasks : 0;
	} else if (decode_work > 0) {
		// a read task hands out the decode tasks when it finishes, even if there is nothing to read
		read_work = MaxValue<idx_t>(read_work, 1);
	}
	counts.reads = read_work > pending_read_tasks ? read_work - pending_read_tasks : 0;
	pending_read_tasks += counts.reads;
	pending_decode_tasks += counts.decodes;
	return counts;
}

vector<unique_ptr<AsyncTask>> DecompressionPipeline::MakeTasks(TaskCounts counts) {
	vector<unique_ptr<AsyncTask>> tasks;
	const auto total = counts.reads + counts.decodes;
	if (total == 0) {
		return tasks;
	}
	// a task that is destroyed without running releases its reservation, so only the ones not created are released
	weak_ptr<DecompressionPipeline> self = shared_from_this();
	for (idx_t task_idx = 0; task_idx < total; task_idx++) {
		auto type = task_idx < counts.reads ? WorkType::READ : WorkType::DECODE;
		try {
			tasks.push_back(make_uniq<DecompressionTask>(self, type, type == WorkType::READ ? config.chunk_size : 0));
		} catch (...) {
			lock_guard<mutex> guard(lock);
			for (idx_t remaining_idx = task_idx; remaining_idx < total; remaining_idx++) {
				PendingTasks(remaining_idx < counts.reads ? WorkType::READ : WorkType::DECODE)--;
			}
			reader_cv.notify_all();
			throw;
		}
	}
	return tasks;
}

vector<unique_ptr<AsyncTask>> DecompressionPipeline::CreateTasks() {
	// only read tasks: the caller may wait for these, and only the async I/O pool is sure to run them. The decode
	// tasks on the regular pool are follow-up tasks, nothing waits for them
	TaskCounts counts;
	{
		lock_guard<mutex> guard(lock);
		counts = ReserveTasks(false);
	}
	return MakeTasks(counts);
}

void DecompressionPipeline::DropTask(WorkType type) {
	lock_guard<mutex> guard(lock);
	D_ASSERT(PendingTasks(type) > 0);
	PendingTasks(type)--;
	// a reader waiting for this task decodes itself instead
	reader_cv.notify_all();
}

vector<unique_ptr<AsyncTask>> DecompressionPipeline::RunTask(WorkType type) {
	unique_lock<mutex> guard(lock);
	D_ASSERT(PendingTasks(type) > 0);
	PendingTasks(type)--;
	if (shutdown || has_error) {
		reader_cv.notify_all();
		return vector<unique_ptr<AsyncTask>>();
	}
	running_tasks++;
	if (type == WorkType::DECODE) {
		running_decode_tasks++;
	}
	// keep decoding the same job, so its decoder state stays in the cache of this thread
	optional_ptr<DecodeJob> last_job;
	while (true) {
		auto item = ClaimWork(type, last_job);
		if (item.type != WorkType::NONE) {
			last_job = item.job;
			RunWork(guard, item);
			continue;
		}
		if (type == WorkType::DECODE && !shutdown && !has_error && ReaderDecodes()) {
			// the reader decodes as no decode task was running: take over once it finished its step, as the reader
			// leaves the decoding to running decode tasks
			reader_cv.wait(guard);
			continue;
		}
		break;
	}
	running_tasks--;
	if (type == WorkType::DECODE) {
		running_decode_tasks--;
	}
	// the work this task made possible, e.g. decoding the input it read, is done by its follow-up tasks
	auto counts = ReserveTasks(true);
	reader_cv.notify_all();
	task_cv.notify_all();
	guard.unlock();
	return MakeTasks(counts);
}

idx_t DecompressionPipeline::GetProgress() const {
	return progress.load(std::memory_order_relaxed);
}

idx_t DecompressionPipeline::Read(data_ptr_t buffer, idx_t nr_bytes) {
	idx_t total_read = 0;
	while (total_read < nr_bytes) {
		if (reader_block_offset < reader_block.size) {
			auto count = MinValue<idx_t>(nr_bytes - total_read, reader_block.size - reader_block_offset);
			memcpy(buffer + total_read, reader_block.data.get() + reader_block_offset, count);
			reader_block_offset += count;
			total_read += count;
			continue;
		}
		if (request_size != nr_bytes) {
			lock_guard<mutex> guard(lock);
			request_size = nr_bytes;
		}
		if (!NextBlock()) {
			break;
		}
	}
	return total_read;
}

bool DecompressionPipeline::NextBlock() {
	reader_block = DecodedBlock();
	reader_block_offset = 0;
	unique_lock<mutex> guard(lock);
	while (true) {
		ThrowIfError();
		if (jobs.empty()) {
			progress.store(stream_size.IsValid() ? stream_size.GetIndex() : next_read_offset,
			               std::memory_order_relaxed);
			return false;
		}
		auto &head = *jobs.front();
		if (!head.blocks.empty()) {
			reader_block = std::move(head.blocks.front());
			head.blocks.pop_front();
			outstanding_blocks--;
			progress.store(reader_block.compressed_end, std::memory_order_relaxed);
			return true;
		}
		if (head.finished) {
			jobs.pop_front();
			continue;
		}
		// nothing to hand out yet: help out, or wait for the tasks. On the async I/O pool, the reader leaves the
		// decoding to the decode tasks running on the regular pool. A decode task that did not start may not run
		// before this reader made progress (the regular threads can all be busy, or wait for this reader)
		UpdateReservation();
		const bool may_decode = running_decode_tasks == 0 || !TaskScheduler::IsAsyncWorkerThread();
		auto item = ClaimWork(may_decode ? WorkType::NONE : WorkType::READ, nullptr);
		if (item.type == WorkType::DECODE) {
			item.job->claimed_by_reader = true;
		}
		if (item.type != WorkType::NONE) {
			RunWork(guard, item);
			continue;
		}
		reader_cv.wait(guard);
	}
}

void DecompressionPipeline::ThrowIfError() {
	if (has_error) {
		error.Throw();
	}
}

void DecompressionPipeline::RunWork(unique_lock<mutex> &guard, WorkItem &item) {
	guard.unlock();
	ErrorData work_error;
	bool failed = false;
	try {
		if (item.type == WorkType::READ) {
			ReadChunk(item);
		} else {
			DecodeInput(item);
		}
	} catch (std::exception &ex) {
		work_error = ErrorData(ex);
		failed = true;
	} catch (...) { // LCOV_EXCL_START
		work_error = ErrorData("Unknown exception while decompressing \"" + path + "\"");
		failed = true;
	} // LCOV_EXCL_STOP
	guard.lock();
	if (!failed) {
		try {
			if (item.type == WorkType::READ) {
				CompleteRead(item);
			} else {
				CompleteDecode(item);
			}
		} catch (std::exception &ex) {
			work_error = ErrorData(ex);
			failed = true;
		}
	}
	if (failed && !has_error) {
		has_error = true;
		error = std::move(work_error);
	}
	reader_cv.notify_all();
}

DecompressionPipeline::WorkItem DecompressionPipeline::ClaimWork(WorkType type, optional_ptr<DecodeJob> preferred_job) {
	WorkItem item;
	if (shutdown || has_error) {
		return item;
	}
	if (type == WorkType::READ) {
		TryClaimRead(item);
		return item;
	}
	if (preferred_job) {
		for (idx_t job_idx = 0; job_idx < jobs.size(); job_idx++) {
			if (jobs[job_idx].get() == preferred_job.get()) {
				if (TryClaimDecode(*jobs[job_idx], job_idx == 0, item)) {
					return item;
				}
				break;
			}
		}
	}
	for (idx_t job_idx = 0; job_idx < jobs.size(); job_idx++) {
		if (TryClaimDecode(*jobs[job_idx], job_idx == 0, item)) {
			return item;
		}
	}
	if (type == WorkType::NONE) {
		TryClaimRead(item);
	}
	return item;
}

idx_t DecompressionPipeline::DecodePosition() const {
	for (auto &job : jobs) {
		if (!job->finished) {
			return job->position;
		}
	}
	return next_read_offset;
}

idx_t DecompressionPipeline::DesiredReadAhead() const {
	if (frame_count == 0) {
		return config.sequential_read_ahead;
	}
	// read enough frames for every worker to decode a job
	auto frame_size = MaxValue<idx_t>(last_frame_end / frame_count, config.min_job_size);
	auto read_ahead = config.max_workers * frame_size + 2 * config.chunk_size;
	return MaxValue<idx_t>(config.sequential_read_ahead, MinValue<idx_t>(read_ahead, config.max_read_ahead));
}

idx_t DecompressionPipeline::DesiredDecodeAhead() const {
	// decode one read of the reader ahead, so it overlaps with the reader processing its last read
	idx_t decode_ahead = request_size;
	if (frame_count > 0) {
		decode_ahead = MaxValue<idx_t>(decode_ahead, config.max_workers * WORKER_DECODE_AHEAD);
	}
	return MinValue<idx_t>(decode_ahead, config.max_read_ahead);
}

idx_t DecompressionPipeline::MemoryBudget() const {
	return memory_governor ? memory_governor->BackpressureBudget() : NumericLimits<idx_t>::Maximum();
}

void DecompressionPipeline::UpdateReservation() {
	if (!memory_governor) {
		return;
	}
	auto desired = DesiredReadAhead() + DesiredDecodeAhead();
	if (desired > reserved_bytes) {
		memory_governor->UpdateReservation(desired);
		reserved_bytes = desired;
	}
}

idx_t DecompressionPipeline::ReadAhead() const {
	// at least one chunk is read, so the reader can always progress
	return MaxValue<idx_t>(MinValue<idx_t>(DesiredReadAhead(), MemoryBudget() / 4), config.chunk_size);
}

idx_t DecompressionPipeline::MaxBlocks() const {
	auto budget = MemoryBudget();
	auto decode_ahead = MinValue<idx_t>(DesiredDecodeAhead(), budget - MinValue<idx_t>(budget, ReadAhead()));
	return MaxValue<idx_t>(decode_ahead / config.block_size, 1);
}

bool DecompressionPipeline::CanRead() const {
	if (reads_in_flight >= config.max_reads) {
		return false;
	}
	if (stream_size.IsValid() && next_read_offset >= stream_size.GetIndex()) {
		return false;
	}
	return next_read_offset < DecodePosition() + ReadAhead();
}

bool DecompressionPipeline::TryClaimRead(WorkItem &item) {
	if (!CanRead()) {
		return false;
	}
	auto chunk = make_shared_ptr<CompressedChunk>();
	chunk->offset = next_read_offset;
	if (seekable) {
		chunk->size = MinValue<idx_t>(config.chunk_size, stream_size.GetIndex() - next_read_offset);
		next_read_offset += chunk->size;
		item.input_size = chunk->size;
	}
	chunks.push_back(chunk);
	reads_in_flight++;
	item.type = WorkType::READ;
	item.chunk = std::move(chunk);
	return true;
}

void DecompressionPipeline::ReadChunk(WorkItem &item) {
	auto &chunk = *item.chunk;
	chunk.data = allocator.Allocate(config.chunk_size);
	if (seekable) {
		child_handle.Read(context, chunk.data.get(), item.input_size, chunk.offset);
		return;
	}
	// read sequentially until the chunk is full or the stream ends
	idx_t total_read = 0;
	while (total_read < config.chunk_size) {
		auto read_count = child_handle.Read(context, chunk.data.get() + total_read, config.chunk_size - total_read);
		if (read_count <= 0) {
			item.last_input = true;
			break;
		}
		total_read += UnsafeNumericCast<idx_t>(read_count);
	}
	item.input_size = total_read;
}

void DecompressionPipeline::CompleteRead(WorkItem &item) {
	D_ASSERT(reads_in_flight > 0);
	reads_in_flight--;
	auto &chunk = *item.chunk;
	if (!seekable) {
		chunk.size = item.input_size;
		next_read_offset += chunk.size;
		if (item.last_input) {
			stream_size = next_read_offset;
		}
	}
	chunk.ready = true;
	if (chunk.size == 0) {
		// the read only found the end of the stream
		D_ASSERT(!chunks.empty() && chunks.back().get() == &chunk);
		chunks.pop_back();
	}
	ScanChunks();
}

bool DecompressionPipeline::FindReadyChunk(idx_t offset, shared_ptr<CompressedChunk> &result) const {
	// the chunks are sorted by offset: find the last one starting at or before the offset
	auto entry =
	    std::upper_bound(chunks.begin(), chunks.end(), offset,
	                     [](idx_t value, const shared_ptr<CompressedChunk> &chunk) { return value < chunk->offset; });
	if (entry == chunks.begin()) {
		return false;
	}
	auto &chunk = *std::prev(entry);
	if (offset >= chunk->End() || !chunk->ready) {
		return false;
	}
	result = chunk;
	return true;
}

bool DecompressionPipeline::ReachedEndOfInput(const DecodeJob &job) const {
	if (job.end.IsValid()) {
		return job.position >= job.end.GetIndex();
	}
	return stream_size.IsValid() && job.position >= stream_size.GetIndex();
}

bool DecompressionPipeline::CanDecode(const DecodeJob &job, bool is_head, shared_ptr<CompressedChunk> &input) const {
	if (job.claimed || job.finished) {
		return false;
	}
	if (outstanding_blocks >= MaxBlocks() && !(is_head && job.blocks.size() < HEAD_JOB_BLOCKS)) {
		return false;
	}
	if (ReachedEndOfInput(job)) {
		return true;
	}
	return FindReadyChunk(job.position, input);
}

bool DecompressionPipeline::TryClaimDecode(DecodeJob &job, bool is_head, WorkItem &item) {
	shared_ptr<CompressedChunk> input;
	if (!CanDecode(job, is_head, input)) {
		return false;
	}
	if (input) {
		auto input_end = input->End();
		if (job.end.IsValid()) {
			input_end = MinValue<idx_t>(input_end, job.end.GetIndex());
		}
		item.input_offset = job.position - input->offset;
		item.input_size = input_end - job.position;
		item.last_input = job.end.IsValid() ? input_end == job.end.GetIndex()
		                                    : stream_size.IsValid() && input_end == stream_size.GetIndex();
		item.chunk = std::move(input);
	} else {
		item.last_input = true;
	}
	if (!job.decoder && initial_decoder) {
		job.decoder = std::move(initial_decoder);
	}
	job.claimed = true;
	job.claimed_size = item.input_size;
	item.block_capacity =
	    MemoryBudget() == 0 ? MinValue<idx_t>(config.block_size, SMALL_DECODED_BLOCK_SIZE) : config.block_size;
	item.type = WorkType::DECODE;
	item.job = &job;
	return true;
}

void DecompressionPipeline::DecodeInput(WorkItem &item) {
	auto &job = *item.job;
	if (!job.decoder) {
		job.decoder = fs.CreateDecoder(path);
		if (!job.decoder) {
			throw InternalException("CompressedFileSystem::CreateDecoder returned no decoder for \"%s\"", path);
		}
	}
	StreamDecodeBuffers buffers;
	buffers.in = item.chunk ? item.chunk->data.get() + item.input_offset : nullptr;
	buffers.in_end = buffers.in + item.input_size;
	const auto input_start = buffers.in;

	auto &block = item.block;
	block.data = allocator.Allocate(item.block_capacity);
	const auto block_end = block.data.get() + item.block_capacity;
	while (true) {
		buffers.out = block.data.get() + block.size;
		buffers.out_end = block_end;
		const auto in_before = buffers.in;
		const auto out_before = buffers.out;
		job.decoder->Decode(buffers);
		block.size += UnsafeNumericCast<idx_t>(buffers.out - out_before);
		if (block.size == item.block_capacity) {
			break;
		}
		if (buffers.in != in_before || buffers.out != out_before) {
			continue;
		}
		// the decoder needs more input
		if (buffers.in != buffers.in_end) {
			throw IOException("Failed to decompress \"%s\": the decoder made no progress", path);
		}
		if (item.last_input) {
			job.decoder->Finish();
			item.finished = true;
		}
		break;
	}
	item.consumed = UnsafeNumericCast<idx_t>(buffers.in - input_start);
}

void DecompressionPipeline::CompleteDecode(WorkItem &item) {
	auto &job = *item.job;
	job.position += item.consumed;
	job.claimed = false;
	job.claimed_size = 0;
	job.claimed_by_reader = false;
	if (item.block.size > 0) {
		item.block.compressed_end = job.position;
		job.blocks.push_back(std::move(item.block));
		outstanding_blocks++;
	}
	if (item.finished) {
		job.finished = true;
		job.decoder.reset();
	}
	ReleaseChunks();
}

void DecompressionPipeline::ReleaseChunks() {
	auto needed = DecodePosition();
	if (scanner) {
		needed = MinValue<idx_t>(needed, scanned_end);
	}
	while (!chunks.empty() && chunks.front()->ready && chunks.front()->End() <= needed) {
		chunks.pop_front();
	}
}

void DecompressionPipeline::ScanChunks() {
	if (scanner) {
		shared_ptr<CompressedChunk> chunk;
		vector<idx_t> frame_ends;
		while (FindReadyChunk(scanned_end, chunk)) {
			auto offset = scanned_end - chunk->offset;
			auto splittable = scanner->Scan(chunk->data.get() + offset, chunk->size - offset, frame_ends);
			scanned_end = chunk->End();
			for (auto frame_end : frame_ends) {
				pending_frame_ends.push_back(frame_end);
				frame_count++;
				last_frame_end = frame_end;
			}
			if (!frame_ends.empty()) {
				UpdateReservation();
			}
			frame_ends.clear();
			if (!splittable) {
				// the rest of the stream is decoded sequentially by the last job
				scanner.reset();
				pending_frame_ends.clear();
				break;
			}
		}
		SplitLastJob();
	}
	if (stream_size.IsValid() && !jobs.empty()) {
		auto &last_job = *jobs.back();
		if (last_job.start > 0 && last_job.start >= stream_size.GetIndex() && !last_job.claimed) {
			// the stream ends with the frame before this job
			last_job.finished = true;
		}
	}
	ReleaseChunks();
}

void DecompressionPipeline::SplitLastJob() {
	while (!pending_frame_ends.empty()) {
		auto &last_job = *jobs.back();
		D_ASSERT(!last_job.end.IsValid());
		// the job can end at a frame end it has not decoded past, once it covers enough input
		const idx_t decoded_end = last_job.position + last_job.claimed_size;
		while (!pending_frame_ends.empty() && (pending_frame_ends.front() < decoded_end ||
		                                       pending_frame_ends.front() - last_job.start < config.min_job_size)) {
			pending_frame_ends.pop_front();
		}
		if (pending_frame_ends.empty()) {
			break;
		}
		auto frame_end = pending_frame_ends.front();
		pending_frame_ends.pop_front();
		last_job.end = frame_end;
		auto next_job = make_uniq<DecodeJob>();
		next_job->start = frame_end;
		next_job->position = frame_end;
		jobs.push_back(std::move(next_job));
	}
}

} // namespace duckdb
