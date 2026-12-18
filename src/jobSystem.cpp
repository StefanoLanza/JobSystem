#include "jobSystem.h"
#include "utils.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

namespace Typhoon::Jobs {

namespace {

constexpr size_t jobAlignment = TY_JS_JOB_ALIGNMENT;
static_assert(jobAlignment >= 128 && detail::isPowerOfTwo(jobAlignment), "Job aligment must be a power of 2");

#if TY_JS_DEBUG
constexpr size_t jobPadding =
    jobAlignment - sizeof(JobFunction) - sizeof(std::atomic_int_fast32_t) - sizeof(JobId) * 3 - sizeof(bool) - sizeof(bool) * 2;
#else
constexpr size_t jobPadding = jobAlignment - sizeof(JobFunction) - sizeof(std::atomic_int_fast32_t) - sizeof(JobId) * 3 - sizeof(bool);
#endif

struct alignas(jobAlignment) Job {
	JobFunction              func;
	std::atomic_int_fast32_t unfinished;
	JobId                    parent;
	JobId                    continuation;
	JobId                    next;
	bool                     isLambda;
#if TY_JS_DEBUG
	bool started;
	bool isContinuation;
#endif
	char data[jobPadding];
};

constexpr size_t sizeJob = sizeof(Job);

struct JobQueue {
	JobId*          jobIds;
	size_t          jobPoolOffset;
	size_t          jobPoolCapacity;
	size_t          jobPoolMask;
	size_t          jobIndex;
	int64_t         top;
	int64_t         bottom;
	std::mutex      mutex; // in case other threads steal a job from this queue
	std::thread::id threadId;
	size_t          index;
	ThreadStats     stats;
	// Written by thieves, so it cannot live in stats (merged into the copy returned by getThreadStats)
	std::atomic<size_t> numGivenJobs { 0 };

#if TY_JS_PROFILE
	std::chrono::steady_clock::time_point startTime;
#endif
};

thread_local size_t tl_threadIndex = 0; // assigned in worker() for each worker thread

} // namespace

struct JobSystem {
	JobSystemAllocator      allocator;
	std::thread*            workerThreads;
	size_t                  numWorkerThreads;
	void*                   jobPoolMemory;
	Job*                    jobPool;
	JobId*                  jobIdPool;
	size_t                  threadCount; // main + worker threads
	size_t                  jobsPerThread;
	size_t                  jobCapacity;
	JobQueue                queues[maxThreads];
	std::mutex              cv_m;
	std::condition_variable semaphore;
	std::atomic_int32_t     activeJobCount { 0 };
	std::atomic_int32_t     numSleeping { 0 };
	bool                    isRunning;
};

JobQueue& getQueue(JobId jobId, JobSystem& js) {
	assert(jobId);
	return js.queues[(jobId - 1) / js.jobsPerThread];
}

namespace {

Job& getJob(Job* jobPool, JobId jobId) {
	assert(jobId);
	return jobPool[jobId - 1];
}

JobQueue& getThisThreadQueue(JobSystem& js) {
	return js.queues[tl_threadIndex];
}

void executeJob(JobId jobId, JobSystem& js, JobQueue& queue);

// Adds a job to the private end of the queue (LIFO)
void pushJob(JobQueue& queue, JobId jobId, JobSystem& js) {
	assert(queue.threadId == std::this_thread::get_id());
	++queue.stats.numEnqueuedJobs;
	bool isFull = false;
	{
		std::lock_guard lock { queue.mutex };
		if (queue.bottom - queue.top >= static_cast<int64_t>(queue.jobPoolCapacity)) {
			isFull = true;
		}
		else {
			queue.jobIds[queue.bottom & queue.jobPoolMask] = jobId;
			++queue.bottom;
		}
	}
	if (isFull) {
		// Queue is full. Execute inline by the caller instead (done outside the lock: executing can push to this same queue).
		executeJob(jobId, js, queue);
		return;
	}
	js.activeJobCount.fetch_add(1);
	// Dekker-style handshake with the worker: the worker increments numSleeping and THEN re-reads activeJobCount;
	// we increment activeJobCount and THEN read numSleeping (all seq_cst), so one of us always sees the other.
	// Taking cv_m before notifying guarantees the sleeper is already inside wait(), not between check and wait.
	if (js.numSleeping.load() > 0) {
		{
			std::lock_guard lock { js.cv_m };
		}
		js.semaphore.notify_one(); // one job -> wake up one worker
	}
}

// Pops a job from the private end of the queue (LIFO)
JobId popJob(JobQueue& queue, JobSystem& js) {
	assert(queue.threadId == std::this_thread::get_id());
	std::lock_guard lock { queue.mutex };
	if (queue.bottom <= queue.top) {
		return nullJobId;
	}
	--queue.bottom;
	js.activeJobCount.fetch_sub(1);
	return queue.jobIds[queue.bottom & queue.jobPoolMask];
}

JobId stealJob(JobQueue& queue, JobSystem& js) {
	std::lock_guard lock { queue.mutex };
	if (queue.bottom <= queue.top) {
		return nullJobId;
	}
	const JobId job = queue.jobIds[queue.top & queue.jobPoolMask];
	++queue.top;
	js.activeJobCount.fetch_sub(1);
	return job;
}

void finishJob(JobSystem& js, JobId jobId, JobQueue& queue) {
	Job& job = getJob(js.jobPool, jobId);
	// Read continuation and parent BEFORE the decrement. Once unfinished reaches 0, a thread in
	// waitForJob sees the job as complete and may go on (and the slot can be recycled) while we were still
	// reading the job's links
	JobId         continuation = job.continuation;
	JobId         parent = job.parent;
	const int32_t unfinishedJobCount = --(job.unfinished);
	assert(unfinishedJobCount >= 0);
	if (unfinishedJobCount == 0) {
		// Push continuations
		for (JobId c = continuation; c;) {
			JobId next = getJob(js.jobPool, c).next; // read before pushJob: it can execute the job inline
			pushJob(queue, c, js);
			c = next;
		}
		// Notify parent
		if (parent) {
			finishJob(js, parent, queue);
		}
	}
}

// Cheap per-thread xorshift generator used to pick a steal victim
size_t fastRandom() {
	thread_local uint32_t state = 0x9E3779B9u * static_cast<uint32_t>(tl_threadIndex + 1);
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}

JobId getNextJob(JobQueue& queue, JobSystem& js) {
	JobId job = popJob(queue, js);
	if (! job) {
		// This worker's queue is empty. Steal from other queues
		// Start from a random victim
		const size_t numVictims = js.threadCount - 1;
		if (numVictims > 0) {
			const size_t start = fastRandom();
			for (size_t i = 0; i < numVictims; ++i) {
				const size_t otherQueueIndex = (queue.index + 1 + (start + i) % numVictims) % js.threadCount;
				assert(otherQueueIndex != queue.index);
				++queue.stats.numAttemptedStealings;
				job = stealJob(js.queues[otherQueueIndex], js);
				if (job) {
					++queue.stats.numStolenJobs;
					js.queues[otherQueueIndex].numGivenJobs.fetch_add(1, std::memory_order_relaxed); // BUGFIX #8
					return job;
				}
			}
		}
	}
	return job;
}

void executeJob(JobId jobId, JobSystem& js, JobQueue& queue) {
#if TY_JS_PROFILE
	const auto startTime = std::chrono::steady_clock::now();
#endif
	Job& job = getJob(js.jobPool, jobId);
	assert(job.unfinished > 0);
	const JobParams prm { jobId, queue.index, job.data };
	if (job.isLambda) {
		void*      ptr = detail::alignPointer(job.data, alignof(JobLambda));
		JobLambda* lambda = static_cast<JobLambda*>(ptr);
		(*lambda)(queue.index); // call
		lambda->~JobLambda();   // destruct
		job.isLambda = false;
	}
	else {
		job.func(prm);
	}
	finishJob(js, jobId, queue);
#if TY_JS_PROFILE
	queue.stats.runningTime += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime);
#endif
}

// Function run by a worker thread
void worker(JobQueue& queue, size_t threadIndex, JobSystem& js) {
	tl_threadIndex = threadIndex;
	queue.threadId = std::this_thread::get_id();
	while (true) {
		{
			std::unique_lock lk { js.cv_m };
			js.numSleeping.fetch_add(1); // BUGFIX #4: announce BEFORE the predicate reads activeJobCount (see pushJob)
			js.semaphore.wait(lk, [&js] { return ! js.isRunning || js.activeJobCount.load() > 0; });
			js.numSleeping.fetch_sub(1);
			if (! js.isRunning) {
				break;
			}
		}

		if (JobId job = getNextJob(queue, js); job) {
			executeJob(job, js, queue);
			++queue.stats.numExecutedJobs;
		}
		else {
			std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
		}
	}
}

void stopThreads(JobSystem& js) {
	{
		std::unique_lock lock { js.cv_m };
		js.isRunning = false;
	}
	js.semaphore.notify_all(); // notify working threads

	for (size_t i = 0; i < js.numWorkerThreads; ++i) {
		js.workerThreads[i].join();
		js.workerThreads[i].~thread();
	}
	js.allocator.free(js.workerThreads);
	js.workerThreads = nullptr;
	js.numWorkerThreads = 0;
}

bool isJobFinished(JobSystem& js, JobId jobId) {
	const Job& job = getJob(js.jobPool, jobId);
	return (job.unfinished == 0);
}

void nullFunction(const JobParams& /*prm*/) {
}

void* mallocWrap(size_t size) {
	return malloc(size);
}

void freeWrap(void* ptr) {
	free(ptr);
}

JobSystem* jobSystem = nullptr;

} // namespace

void initJobSystem(size_t numJobsPerThread, size_t numWorkerThreads) {
	const JobSystemAllocator allocator { mallocWrap, freeWrap }; // default allocator
	initJobSystem(numJobsPerThread, numWorkerThreads, allocator);
}

void initJobSystem(size_t numJobsPerThread, size_t numWorkerThreads, const JobSystemAllocator& allocator) {
	assert(numJobsPerThread > 0);
	assert(allocator.alloc);
	assert(allocator.free);

	if (numWorkerThreads == defaultNumWorkerThreads) {
		// hardware_concurrency() may return 0 ("not computable")
		numWorkerThreads = std::max(1u, std::thread::hardware_concurrency()) - 1; // main thread excluded
	}

	constexpr size_t maxJobs = std::numeric_limits<JobId>::max() - 1; // jobId 0 is reserved

	numJobsPerThread = detail::nextPowerOfTwo(static_cast<uint32_t>(numJobsPerThread));
	while (numJobsPerThread > maxJobs) {
		numJobsPerThread /= 2; // keep pow of 2
	}

	size_t threadCount = numWorkerThreads + 1; // + 1 for main thread
	threadCount = std::min(threadCount, maxThreads);
	threadCount = std::min(threadCount, maxJobs / numJobsPerThread);

	const size_t jobCapacity = threadCount * numJobsPerThread;
	const size_t jobPoolMemorySize = sizeof(Job) * jobCapacity + (jobAlignment - 1);
	void* const  jobPoolMemory = allocator.alloc(jobPoolMemorySize);

	Job* const jobPool = static_cast<Job*>(detail::alignPointer(jobPoolMemory, alignof(Job)));
	for (size_t i = 0; i < jobCapacity; ++i) {
		jobPool[i].unfinished = 0;
	}

	JobId* const jobIdPool = static_cast<JobId*>(allocator.alloc(jobCapacity * sizeof(JobId)));

	auto js = new (allocator.alloc(sizeof(JobSystem))) JobSystem;
	js->jobPoolMemory = jobPoolMemory;
	js->jobsPerThread = numJobsPerThread;
	js->threadCount = threadCount;
	js->jobPool = jobPool;
	js->jobIdPool = jobIdPool;
	js->jobCapacity = jobCapacity;
	js->allocator = allocator;
	js->isRunning = true;

	// Init worker threads and queues
	js->workerThreads = static_cast<std::thread*>(allocator.alloc(sizeof(std::thread) * (threadCount - 1)));
	js->numWorkerThreads = threadCount - 1;

	for (size_t i = 0; i < threadCount; ++i) {
		JobQueue& q = js->queues[i];
		q.jobIds = jobIdPool + i * numJobsPerThread;
		q.jobPoolOffset = i * numJobsPerThread;
		q.jobPoolCapacity = numJobsPerThread;
		q.jobPoolMask = numJobsPerThread - 1;
		q.top = 0;
		q.bottom = 0;
		q.jobIndex = 0;
		q.index = i;
		q.stats = {};
		if (i == 0) {
			// Main thread
			q.threadId = std::this_thread::get_id();
		}
		else {
			// Worker thread
			new (js->workerThreads + i - 1) std::thread(worker, std::ref(q), i, std::ref(*js));
		}
#if TY_JS_PROFILE
		q.startTime = std::chrono::steady_clock::now();
#endif
	}

	jobSystem = js;
}

void destroyJobSystem() {
	if (jobSystem) {
		JobSystemAllocator allocator = jobSystem->allocator;
		stopThreads(*jobSystem);
		allocator.free(jobSystem->jobPoolMemory);
		allocator.free(jobSystem->jobIdPool);
		jobSystem->~JobSystem();
		allocator.free(jobSystem);
		jobSystem = nullptr;
	}
}

size_t getWorkerThreadCount() {
	assert(jobSystem);
	return jobSystem->numWorkerThreads;
}

JobId createJob() {
	return detail::createJobImpl(nullFunction, nullptr, 0);
}

JobId createChildJob(JobId parent, JobFunction function) {
	return detail::createChildJobImpl(parent, function ? function : nullFunction, nullptr, 0);
}

void startJob(JobId jobId) {
	assert(jobSystem);
	JobSystem& js = *jobSystem;
#if TY_JS_DEBUG
	Job& job = getJob(js.jobPool, jobId);
	assert(job.started == false);
	assert(job.isContinuation == false); // cannot start manually a continuation
	job.started = true;
#endif

	JobQueue& queue = getQueue(jobId, js);
	assert(queue.threadId == std::this_thread::get_id());
	pushJob(queue, jobId, js);
}

void waitForJob(JobId jobId) {
	assert(jobId);
	assert(jobSystem);
	JobSystem& js = *jobSystem;

	JobQueue& queue = getQueue(jobId, js);
	assert(queue.threadId == std::this_thread::get_id()); // only the thread that created a job can wait for it
	while (! isJobFinished(js, jobId)) {
		if (JobId nextJob = getNextJob(queue, js); nextJob) {
			executeJob(nextJob, js, queue);
			++queue.stats.numExecutedJobs;
		}
		else {
			std::this_thread::yield();
		}
	}
}

void startAndWaitForJob(JobId jobId) {
	startJob(jobId);
	waitForJob(jobId);
}

void startFunction(JobId parentJobId, JobLambda&& lambda) {
	assert(jobSystem);

	const JobId jobId = detail::createChildJobImpl(parentJobId, nullFunction, nullptr, 0);
	Job&        job = getJob(jobSystem->jobPool, jobId);
	static_assert(sizeof job.data >= sizeof(JobLambda) + alignof(JobLambda) - 1);
	// in-place move construct lambda into Job::data
	void* const ptr = detail::alignPointer(job.data, alignof(JobLambda));
	new (ptr) JobLambda { std::move(lambda) };
	job.isLambda = true;
	startJob(jobId);
}

JobId addContinuation(JobId job, JobFunction function) {
	return detail::addContinuationImpl(job, function, nullptr, 0);
}

JobId addContinuation(JobId job, JobLambda&& lambda) {
	const JobId continuationId = detail::addContinuationImpl(job, nullFunction, nullptr, 0);
	Job&        continuation = getJob(jobSystem->jobPool, continuationId);
	static_assert(sizeof continuation.data >= sizeof(JobLambda) + alignof(JobLambda) - 1);
	// in-place move construct lambda into Job::data
	void* const ptr = detail::alignPointer(continuation.data, alignof(JobLambda));
	new (ptr) JobLambda { std::move(lambda) };
	continuation.isLambda = true;
	return continuationId;
}

ThreadStats getThreadStats(size_t threadIdx) {
	assert(threadIdx < jobSystem->numWorkerThreads);
	auto& queue = jobSystem->queues[threadIdx];
#if TY_JS_PROFILE
	const auto endTime = std::chrono::steady_clock::now();
	queue.stats.totalTime = std::chrono::duration_cast<std::chrono::microseconds>(endTime - queue.startTime);
#endif
	ThreadStats stats = queue.stats;
	stats.numGivenJobs = queue.numGivenJobs.load(std::memory_order_relaxed); // BUGFIX #8
	return stats;
}

size_t getThisThreadIndex() {
	return getThisThreadQueue(*jobSystem).index;
}

namespace detail {

JobId createJobImpl(JobFunction function, const void* data, size_t dataSize) {
	assert(function);
	assert(dataSize <= sizeof(Job::data));
	assert(data == nullptr || dataSize);

	JobSystem& js = *jobSystem;

	JobQueue& queue = getThisThreadQueue(js);
	assert(queue.threadId == std::this_thread::get_id());
	const JobId jobId = static_cast<JobId>(1 + queue.jobPoolOffset + queue.jobIndex);
	assert(jobId <= js.jobCapacity);
	Job& job = getJob(js.jobPool, jobId);
	assert(job.unfinished == 0 && "Job queue is full"); // catch full queue
	if (job.unfinished != 0) {
		return nullJobId; // full queue
	}
	queue.jobIndex = (queue.jobIndex + 1) & queue.jobPoolMask; // ring buffer
#if TY_JS_DEBUG
	job.isContinuation = false;
	job.started = false;
#endif
	job.func = function;
	job.parent = nullJobId;
	job.continuation = nullJobId;
	job.next = nullJobId;
	job.unfinished = 1;
	job.isLambda = false;
	if (data) {
		std::memcpy(job.data, data, dataSize);
	}
	else {
#if TY_JS_DEBUG
		std::memset(job.data, 0, sizeof job.data);
#endif
	}
	return jobId;
}

JobId createChildJobImpl(JobId parent, JobFunction function, const void* data, size_t dataSize) {
	JobSystem& js = *jobSystem;
	JobId      jobId = createJobImpl(function, data, dataSize);
	Job&       job = getJob(js.jobPool, jobId);
	job.parent = parent;
	if (parent) {
		Job& parentJob = getJob(js.jobPool, parent);
		assert(parentJob.unfinished > 0); // it cannot have finished already
		++parentJob.unfinished;
	}
	return jobId;
}

JobId addContinuationImpl(JobId previousJobId, JobFunction function, const void* data, size_t dataSize) {
	assert(jobSystem);
	assert(previousJobId != nullJobId);
	assert(function);

	Job& previousJob = getJob(jobSystem->jobPool, previousJobId);
	assert(previousJob.started == false);

	const JobId continuationId = createChildJobImpl(previousJob.parent, function, data, dataSize);
#if TY_JS_DEBUG
	getJob(jobSystem->jobPool, continuationId).isContinuation = true;
#endif

	// Add continuation to linked list
	if (! previousJob.continuation) {
		previousJob.continuation = continuationId;
	}
	else {
		JobId iter = previousJob.continuation;
		while (jobSystem->jobPool[iter - 1].next) {
			iter = jobSystem->jobPool[iter - 1].next;
		}
		jobSystem->jobPool[iter - 1].next = continuationId;
	}
	return continuationId;
}

void parallelForImpl(const JobParams& prm) {
	ParallelForJobData data;
	std::memcpy(&data, prm.args, sizeof data); // copy to avoid misalignment
	if (data.count > data.splitThreshold) {
		// split in two
		const uint32_t     leftCount = data.count / 2u;
		ParallelForJobData leftData { data.function, data.splitThreshold, data.offset, leftCount, {} };
		std::memcpy(leftData.functionArgs, data.functionArgs, sizeof leftData.functionArgs);
		JobId left = createChildJob(prm.job, parallelForImpl, leftData);
		startJob(left);

		const uint32_t     rightCount = data.count - leftCount;
		ParallelForJobData rightData { data.function, data.splitThreshold, data.offset + leftCount, rightCount, {} };
		std::memcpy(rightData.functionArgs, data.functionArgs, sizeof rightData.functionArgs);
		JobId right = createChildJob(prm.job, parallelForImpl, rightData);
		startJob(right);
	}
	else {
		// execute the function on the range of data
		(data.function)(data.offset, data.count, data.functionArgs, prm.threadIndex);
	}
}

} // namespace detail

} // namespace Typhoon::Jobs
