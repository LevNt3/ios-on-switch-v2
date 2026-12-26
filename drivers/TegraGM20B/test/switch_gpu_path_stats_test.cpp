// SPDX-License-Identifier: MIT
// SwitchGpuPathStats.cpp in a debug kernel: a SubmitJob's path counts (runJobUses' switch_gpu_path_job and four
// switch_gpu_path_taken) cost no lock and no atomic read-modify-write once the process has its slot: each CPU stores its
// own cells with preemption off. Each process still reads its own counts, summed over the CPUs it counted on.
#include <gtest/gtest.h>
#include <cstdio>
#include <string>
#include "switch_gpu_path_stats_stubs.h"
#include "drivers/TegraGM20B/SwitchGpuPathStats.h"
#include "drivers/TegraGM20B/TegraGM20BGpu.h"
#include "drivers/TegraGM20B/TegraGM20BPathsABI.h"
extern "C" {
#include "drivers/TegraGM20B/TegraGM20BSched.h"
}

namespace
{
int pid = 100;
int charged = 0;
}

extern "C" int proc_selfpid(void)
{
	return pid;
}

extern "C" int switch_gpu_events_charged(void)
{
	return charged;
}

#define GM20B_STUB_PATH_STATS_NOOP 1
#include "gm20b_test_stubs.h"

namespace
{
void submit_job(uint32_t shared)
{
	switch_gpu_path_job(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, 0, 0, shared);
	switch_gpu_path_taken(SWITCH_GPU_PATH_NATIVE_READ, 0);
	switch_gpu_path_taken(SWITCH_GPU_PATH_SUBMIT_JOB, 1);
	switch_gpu_path_taken(SWITCH_GPU_PATH_SET_JOB, 1);
	switch_gpu_path_taken(SWITCH_GPU_PATH_SHARED_USE, shared);
	switch_gpu_path_taken(SWITCH_GPU_PATH_QUIET_JOB, 1);
}

std::string line()
{
	char text[1024];
	switch_gpu_path_line(text, sizeof(text));
	return text;
}

uint64_t takes_of(uint32_t jobs)
{
	const uint64_t before = ioLockTakes().load();
	for (uint32_t i = 0; i < jobs; ++i)
		submit_job(60);
	return ioLockTakes().load() - before;
}
}  // namespace

TEST(PathStats, AProcessWithItsSlotCountsAJobWithoutALock)
{
	pid = 4242;
	const uint64_t first = takes_of(1), next = takes_of(100);
	std::printf(
		"path counts: %llu IOLock takes for a process's first job, %llu for its next 100\n",
		static_cast<unsigned long long>(first), static_cast<unsigned long long>(next));
	EXPECT_LE(first, 1u);
	EXPECT_EQ(next, 0u);
	EXPECT_EQ(preemptionOff(), 0);
	const std::string counts = line();
	EXPECT_NE(counts.find("pid=4242 "), std::string::npos) << counts;
	EXPECT_NE(counts.find(" submit_jobs=101 "), std::string::npos) << counts;
	EXPECT_NE(counts.find(" shared_uses=6060 "), std::string::npos) << counts;
	EXPECT_NE(counts.find(" ranged_uses=6060 "), std::string::npos) << counts;
	EXPECT_NE(counts.find(" internal_jobs=101 "), std::string::npos) << counts;
}

TEST(PathStats, AProcessCountsOnEveryCpuItRunsOnAndTheWindowSumsThem)
{
	pid = 777;
	char text[1024];
	switch_gpu_path_window(text, sizeof(text));
	for (int cpu = 0; cpu < 4; ++cpu) {
		hostCpu() = cpu;
		submit_job(10);
	}
	hostCpu() = 0;
	EXPECT_NE(line().find(" submit_jobs=4 "), std::string::npos) << line();
	EXPECT_NE(line().find(" shared_uses=40 "), std::string::npos) << line();
	switch_gpu_path_window(text, sizeof(text));
	EXPECT_NE(std::string(text).find("submit_jobs=4 "), std::string::npos) << text;
	switch_gpu_path_window(text, sizeof(text));
	EXPECT_NE(std::string(text).find("submit_jobs=0 "), std::string::npos) << text;
}

TEST(PathStats, EachProcessReadsItsOwnAndTheLeastRecentGivesUpItsSlot)
{
	for (int p = 1; p <= 17; ++p) {
		pid = p;
		switch_gpu_path_taken(SWITCH_GPU_PATH_SUBMIT_JOB, uint32_t(p));
	}
	pid = 17;
	EXPECT_NE(line().find(" submit_jobs=17 "), std::string::npos) << line();
	pid = 2;
	EXPECT_NE(line().find(" submit_jobs=2 "), std::string::npos) << line();
	pid = 4242;
	EXPECT_NE(line().find(" submit_jobs=0 "), std::string::npos) << line();
}

// VIC's engine thread waits on a writer promise for the process whose job it runs, charged to it
// (switch_gpu_events_charge): that process reads the wait, not pid 0
TEST(PathStats, AKernelThreadCountsForTheProcessItIsChargedTo)
{
	pid = 0;
	charged = 4604;
	switch_gpu_path_taken(SWITCH_GPU_PATH_PROMISE_WAIT, 1);
	charged = 0;
	pid = 4604;
	EXPECT_NE(line().find(" promise_waits=1 "), std::string::npos) << line();
}

TEST(PathStats, AbiReplyLineHoldsEveryCounterWithoutTruncation)
{
	pid = 9090;
	for (uint32_t i = 0; i < SWITCH_GPU_PATH_COUNT; ++i)
		switch_gpu_path_taken(static_cast<switch_gpu_path>(i), 1000000u + i);
	TegraGM20BAbiPathsReply reply = {};
	switch_gpu_path_line(reply.line, sizeof(reply.line));
	const std::string text(reply.line);
	EXPECT_LT(text.size(), sizeof(reply.line) - 1);
	EXPECT_NE(text.find(" internal_jobs="), std::string::npos) << text;
	EXPECT_NE(text.find(" external_jobs="), std::string::npos) << text;
	EXPECT_NE(text.find(" volatile_jobs="), std::string::npos) << text;
	EXPECT_NE(text.find(" ranged_uses="), std::string::npos) << text;
	EXPECT_NE(text.find(" promise_waits="), std::string::npos) << text;
	EXPECT_NE(text.find(" preempt_ge4000_us="), std::string::npos) << text;
}

// HW Test's gpu.path.job_visibility reads a Shared buffer back through a Volatile job and a no-copy one through an
// External job: each kind of job has its own count
TEST(PathStats, EachJobCountsUnderItsVisibility)
{
	pid = 5151;
	switch_gpu_path_job(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, 0, 0, 0);
	switch_gpu_path_job(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
				    SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY,
			    0, 0, 0);
	switch_gpu_path_job(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
				    SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY,
			    0, 0, 0);
	switch_gpu_path_job(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
				    SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY |
				    SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY,
			    0, 0, 0);
	const std::string counts = line();
	EXPECT_NE(counts.find(" internal_jobs=1 "), std::string::npos) << counts;
	EXPECT_NE(counts.find(" volatile_jobs=2"), std::string::npos) << counts;
	EXPECT_NE(counts.find(" external_jobs=1 "), std::string::npos) << counts;
}
