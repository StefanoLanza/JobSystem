#pragma once

#include <cstring>
#include <cassert>

namespace Typhoon::Jobs {

namespace detail {

JobId createJobImpl(JobFunction function, const void* data = nullptr, size_t dataSize = 0);
JobId createChildJobImpl(JobId parent, JobFunction function, const void* data = nullptr, size_t dataSize = 0);
JobId addContinuationImpl(JobId job, JobFunction function, const void* data, size_t dataSize);

struct ParallelForJobData {
	ParallelForFunction function;
	uint32_t            splitThreshold;
	uint32_t            offset;
	uint32_t            count;
	char                functionArgs[24];
};

void parallelForImpl(const JobParams& prm);

template <typename... ArgType>
inline constexpr size_t packedArgsSize = (sizeof(ArgType) + ... + 0);

template <typename... ArgType>
void packJobArgs(void* out, const ArgType&... args) {
	char* dst = static_cast<char*>(out);
	((std::memcpy(dst, &args, sizeof args), dst += sizeof args), ...);
	(void)dst;
}

template <typename ArgType>
ArgType readPackedArg(const char*& src) {
	ArgType arg;
	std::memcpy(&arg, src, sizeof arg);
	src += sizeof arg;
	return arg;
}

} // namespace detail

template <typename... ArgType>
JobId createJob(JobFunction function, ArgType... args) {
	static_assert((std::is_trivially_copyable_v<ArgType> && ... && true));

	char buffer[detail::packedArgsSize<ArgType...> + 1];
	detail::packJobArgs(buffer, args...);
	return detail::createJobImpl(function, buffer, detail::packedArgsSize<ArgType...>);
}

template <typename... ArgType>
JobId createChildJob(JobId parentJobId, JobFunction function, ArgType... args) {
	static_assert((std::is_trivially_copyable_v<ArgType> && ... && true));

	char buffer[detail::packedArgsSize<ArgType...> + 1];
	detail::packJobArgs(buffer, args...);
	return detail::createChildJobImpl(parentJobId, function, buffer, detail::packedArgsSize<ArgType...>);
}

template <typename... ArgType>
void startChildJob(JobId parentJobId, JobFunction function, ArgType... args) {
	JobId job = createChildJob(parentJobId, function, args...);
	startJob(job);
}

template <typename... ArgType>
JobId addContinuation(JobId job, JobFunction function, ArgType... args) {
	static_assert((std::is_trivially_copyable_v<ArgType> && ... && true));

	char buffer[detail::packedArgsSize<ArgType...> + 1];
	detail::packJobArgs(buffer, args...);
	return detail::addContinuationImpl(job, function, buffer, detail::packedArgsSize<ArgType...>);
}

template <typename... ArgType>
JobId parallelFor(JobId parent, size_t splitThreshold, ParallelForFunction function, size_t elementCount, const ArgType&... args) {
	static_assert((std::is_trivially_copyable_v<ArgType> && ... && true));
	assert(elementCount <= std::numeric_limits<uint32_t>::max());
	assert(splitThreshold <= std::numeric_limits<uint32_t>::max());
	assert(splitThreshold > 0);

	detail::ParallelForJobData jobData { function, (uint32_t)splitThreshold, 0, (uint32_t)elementCount, {} };
	// Store extra arguments in the job data
	static_assert(detail::packedArgsSize<ArgType...> <= sizeof jobData.functionArgs);
	detail::packJobArgs(jobData.functionArgs, args...);
	return detail::createChildJobImpl(parent, detail::parallelForImpl, &jobData, sizeof jobData);
}

template <typename ArgType>
ArgType unpackJobArg(const void* args) {
	static_assert((std::is_trivially_copyable_v<ArgType>));

	ArgType arg;
	std::memcpy(&arg, args, sizeof arg);
	return arg;
}

template <typename... ArgType>
std::tuple<ArgType...> unpackJobArgs(const void* args) {
	static_assert((std::is_trivially_copyable_v<ArgType> && ... && true));

	const char* src = static_cast<const char*>(args);
	(void)src;
	return std::tuple<ArgType...> { detail::readPackedArg<ArgType>(src)... };
}

} // namespace Typhoon::Jobs
