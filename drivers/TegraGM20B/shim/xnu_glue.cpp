// SPDX-License-Identifier: MIT
// XNU side of the nvkm shim (see shim/include/nvxnu.h): logs and errors, GPU interrupts, the GPU memory pool, cache
// maintenance and embedded firmware; kits/SwitchLinux has the kernel services. No Linux names in here.
#include <os/log.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/sched_prim.h>
#include <kern/counter.h>
#include <kern/host_statistics.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <stdarg.h>
#include <string.h>
#include <sys/kdebug.h>
#include "include/nvxnu.h"
#include "../SwitchGpuBacking.h"
#include "../SwitchGpuNonstall.h"
#include "../SwitchGpuOrdered.h"
#include "../SwitchGpuWakeWord.h"
#include "../TegraGM20BGpu.h"
#include "../../../kits/SwitchDMA/SwitchDcache.h"
#include "../../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "../../../kits/SwitchDMA/SwitchHwPage.h"
#include "../../../kits/SwitchIdle/switch_idle.h"
#include "../../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../../kits/SwitchTime/SwitchTime.h"
#include "../../ArmGIC/SwitchInterrupts.h"
#include "../../SwitchSuspend/SwitchWake.h"
#include "../../TegraDisplayFlip/SwitchFrameTimeline.h"

extern "C" {
vm_offset_t phystokv(uint64_t pa);  // physical aperture (osfmk/arm64/arm_vm_init.c)
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
boolean_t ml_get_interrupts_enabled(void);
boolean_t switch_ram_gpu_pool(uint64_t *start, uint64_t *end);
void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
void IOLogv(const char *format, va_list ap);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
int vsnprintf(char *, size_t, const char *, va_list);
void tgm_present_pass(void);         // gpu_present.c
unsigned tgm_chans_completed(void);  // gpu_chan.c
void tgm_present_filter(void);       // SwitchGpuPresentFilter.cpp
void tgm_promise_pass(void);         // gpu_promise_giveup.c
}

#if DEVELOPMENT || DEBUG
extern "C" void nvxnu_stats(const char *fmt, ...)
{
	char line[1024];
	va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	os_log(OS_LOG_DEFAULT, "%s", line);
}
#endif

// nvkm's interrupt handler runs under spin_lock_irqsave, as in a Linux hard IRQ, and IOLog asserts with interrupts off.
// With interrupts off os_log is not safe, so XNU only formats the line into the message buffer with the kernel's
// printf, which replays it to the unified log later: that printf has no privacy annotations ("%{public}s" prints
// "{public}s" and drops the string), so the format is plain "%s".
static void nvxnu_report(const char *line)
{
	if (ml_get_interrupts_enabled()) {
		IOLog("%s", line);
	} else {
		os_log_error(OS_LOG_DEFAULT, "%s", line);
	}
}

extern "C" void nvxnu_log(const char *fmt, ...)
{
	va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
	va_start(ap, fmt);
	switch_linux_vlog(fmt, ap);
	va_end(ap);
}

// Bring-up step trace (M1/M2/CLK steps): only with kTracePaced, set in source for a bring-up test, which also gives the
// console time to draw each line before the next step. Without it nothing is printed: the stage results (M1..M4 ok) are TegraGM20B.cpp's own
// lines, and every GPU failure panics with one line.
#if DEVELOPMENT || DEBUG
extern "C" void nvxnu_step_impl(const char *fmt, ...)
{
	if (!nvxnu_trace_paced())
		return;
	va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
	va_start(ap, fmt);
	IOLogv(fmt, ap);
	va_end(ap);
	IOSleep(400);
}

constexpr bool kTracePaced = false;

extern "C" int nvxnu_trace_paced(void)
{
	return static_cast<int>(kTracePaced);
}
#endif

extern "C" int nvxnu_vsnprintf(char *buf, unsigned long size, const char *fmt, va_list ap)
{
	return vsnprintf(buf, size, fmt, ap);
}

#if TGM_DEBUG_PROBES
extern "C" int tgm_sc7_waking;

static void flushSc7WakePanic(const char *line)
{
	if (!__atomic_load_n(&tgm_sc7_waking, __ATOMIC_ACQUIRE) || !ml_get_interrupts_enabled())
		return;
	const size_t total = strnlen(line, 1024);
	for (size_t at = 0; at < total; at += 140) {
		const int chunk = static_cast<int>(total - at > 140 ? 140 : total - at);
		switch_power_journal("%s%.*s", at ? "SC7 wake panic+: " : "SC7 wake panic: ", chunk,
				     line + at);
	}
	switch_power_journal_flush(true);
}
#endif

extern "C" void nvxnu_panic(const char *fmt, ...)
{
	char line[1024];
	va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
#if TGM_DEBUG_PROBES
	flushSc7WakePanic(line);
#endif
	panic("%s", line);
}

// nvkm's error reports. The ones nvkm's interrupt handler makes (only ever on the GPU interrupt work loop's thread, see
// gpuInterrupt) are joined into one line for that pass; nvkm reports a fault or exception, then starts its recovery, in
// the same pass, so the line names the cause before anything is torn down.
namespace
{
thread_t gIrqThread;
char gIrqErrors[480];
size_t gIrqErrorsLen;
volatile int gErrorsFatal;
int (*gErrorsContained)(const char *errors);
}

static SwitchGpuOrdered gGpuOrdered;

extern "C" unsigned nvxnu_gpu_ordered_begin(void)
{
	return gGpuOrdered.enter(reinterpret_cast<uintptr_t>(current_thread()));
}

extern "C" void nvxnu_gpu_ordered_end(unsigned scope)
{
	gGpuOrdered.leave(scope);
}

extern "C" int nvxnu_gpu_ordered(void)
{
	return static_cast<int>(gGpuOrdered.active(reinterpret_cast<uintptr_t>(current_thread())));
}

extern "C" nvxnu_u64 nvxnu_current_thread(void)
{
	return static_cast<nvxnu_u64>(reinterpret_cast<uintptr_t>(current_thread()));
}

extern "C" void nvxnu_error(const char *dev, const char *fmt, ...)
{
	char line[256];
	va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	char report[sizeof(line) + 64];
	snprintf(report, sizeof(report), "tegra-gm20b %s: %s", dev, line);
	nvxnu_report(report);
	if (current_thread() != __atomic_load_n(&gIrqThread, __ATOMIC_RELAXED))
		return;
	size_t n = strnlen(line, sizeof(line));
	while (n && (line[n - 1] == '\n' || line[n - 1] == ' '))
		line[--n] = 0;
	if (gIrqErrorsLen) {
		gIrqErrorsLen += strlcpy(gIrqErrors + gIrqErrorsLen, " | ",
					 sizeof(gIrqErrors) - gIrqErrorsLen);
	}
	if (gIrqErrorsLen < sizeof(gIrqErrors)) {
		gIrqErrorsLen += strlcpy(gIrqErrors + gIrqErrorsLen, line,
					 sizeof(gIrqErrors) - gIrqErrorsLen);
	}
	if (gIrqErrorsLen > sizeof(gIrqErrors) - 1)
		gIrqErrorsLen = sizeof(gIrqErrors) - 1;
}

// From the end of the GPU self-test (M3) on, any such report panics (bring-up keeps its own FAIL lines before that),
// unless `contained` (gpu_hang.c client fault isolation) takes it as one client's.
extern "C" void nvxnu_errors_fatal(int (*contained)(const char *errors))
{
	gErrorsContained = contained;
	__atomic_store_n(&gErrorsFatal, 1, __ATOMIC_RELEASE);
}

extern "C" const char *nvxnu_gpu_errors(void)
{
	return gIrqErrors;
}

// No polled mode: both GPU lines are claimed at the end of M1 (panic if they cannot be), every wait sleeps until a
// wake, and a GPU interrupt that stays pending without reaching us panics with the PMC and GIC state.
extern "C" int
nvxnu_poll_irqs(void);  // shim/linux.c: the nvkm handler's irqreturn_t, -1 if none ran

namespace
{
// GPU_STALL and GPU_NONSTALL: global interrupts 157 and 158 (Tegra X1 TRM table 11; Linux tegra210.dtsi:427-428)
constexpr uint32_t kGpuIntids[2] = {32 + 157, 32 + 158};
constexpr const char *kLines[2] = {"stall", "nonstall"};
constexpr int kJobLine = 1;  // the job interrupts' (SwitchGpuNonstall.h)
constexpr uint64_t kGpuBar0 = 0x57000000;
constexpr uint32_t PMC_INTR_0 = 0x100, PMC_INTR_1 = 0x104, PMC_INTR_EN_0 = 0x140,
		   PMC_INTR_EN_1 = 0x144;
constexpr uint64_t kCheckNs = 1000000000;  // a quiet wait looks at PMC this often
constexpr uint64_t kGraceNs = 50000000;    // for a wake already under way
constexpr uint32_t kStorm = 1000;          // consecutive interrupts nvkm did not handle
volatile uint32_t gIrqRuns[2];
switch_gpu_wake_word gWake;
void wakeAfterPass();
#if TGM_STATS
uint64_t gIrqPasses[2];  // by line: stall, nonstall
uint64_t gJobPasses
	[2];  // by line, the passes that found a channel's fence moved: the work loop thread's alone
// passes and filters by the CPU that ran them: each written by its work loop thread, or by the filter on the
// frame CPU the lines are routed to, alone
uint64_t gIrqCpus[2][4], gFilterCpus[4];
uint64_t gGlobalWakeups;  // threads woken on the global word
#endif
volatile int gIrqActive, gGpuOff;
uint32_t gUnhandled[2];
volatile uint8_t *gPmc;
IOWorkLoop *gStallLoop;
IOWorkLoop *gIrqLoop;
IOInterruptEventSource *gIrqSources[2];
IOCommandGate *gPassGate;  // nvxnu_pass_try's way to try the nonstall work loop's gate

uint32_t pmc(uint32_t offset)
{
	return switch_mmio_read32(gPmc, offset);
}

// An enabled PMC tree with something pending drives its GIC line. A powered-down GPU has none (and no PMC to read).
bool pmcPending()
{
	if (__atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE) || tgm_railed() || tgm_shutting_down())
		return false;
	return ((pmc(PMC_INTR_0) != 0u) && ((pmc(PMC_INTR_EN_0) & 1) != 0u)) ||
	       ((pmc(PMC_INTR_1) != 0u) && ((pmc(PMC_INTR_EN_1) & 1) != 0u));
}

[[noreturn]] void gpuPanic(const char *why, const char *what, uint32_t value)
{
	char stall[192];
	char nonstall[192];
	char msg[768];
	switch_interrupt_describe(kGpuIntids[0], stall, sizeof(stall));
	switch_interrupt_describe(kGpuIntids[1], nonstall, sizeof(nonstall));
	if (__atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE)) {
		snprintf(msg, sizeof(msg),
			 "tegra-gm20b: GPU interrupt %s (%s %u, INTID %u/%u) while the GPU is "
			 "powered down for system sleep: %s | %s",
			 why, what, value, kGpuIntids[0], kGpuIntids[1], stall, nonstall);
	} else {
		snprintf(msg, sizeof(msg),
			 "tegra-gm20b: GPU interrupt %s (%s %u; job interrupts on the %s line, "
			 "INTID %u; stall/nonstall INTID %u/%u): PMC INTR %#x/%#x EN %#x/%#x MASK "
			 "%#x/%#x, PFIFO INTR %#x EN %#x/%#x, %s | %s",
			 why, what, value, kLines[kJobLine], kGpuIntids[kJobLine], kGpuIntids[0],
			 kGpuIntids[1], pmc(PMC_INTR_0), pmc(PMC_INTR_1), pmc(PMC_INTR_EN_0),
			 pmc(PMC_INTR_EN_1), pmc(SWITCH_GPU_PMC_INTR_MASK_0),
			 pmc(SWITCH_GPU_PMC_INTR_MASK_1), pmc(SWITCH_GPU_PFIFO_INTR_0),
			 pmc(SWITCH_GPU_PFIFO_INTR_EN_0), pmc(SWITCH_GPU_PFIFO_INTR_EN_1), stall,
			 nonstall);
	}
#if TGM_DEBUG_PROBES
	flushSc7WakePanic(msg);
#endif
	panic("%s", msg);
}

// Work loop action for either GPU line (level; the GIC masks it while this runs). On the stall line nvkm_intr unarms
// the GPU's top-level interrupt enables, runs the subdev handlers and rearms; on the nonstall line the channel bit is
// acknowledged (SwitchGpuNonstall.h); either way the line is quiet on return and the channels are scanned. A line that
// keeps finding nothing is stuck: panic rather than spin. Errors nvkm reported in the pass panic (nvxnu_error).
// NOLINTNEXTLINE(misc-const-correctness): IOInterruptEventSource::Action's signature
void gpuInterrupt(OSObject *, IOInterruptEventSource *source, int)
{
	// a line taken before nvxnu_irq_suspend() whose pass runs after it: the GPU is off now
	if (__atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE))
		return;
	const int line = source == gIrqSources[1] ? 1 : 0;
	// each line runs on its own work loop (stall on gStallLoop, nonstall on gIrqLoop): its own counts are a load and a store
	__atomic_store_n(&gIrqRuns[line], __atomic_load_n(&gIrqRuns[line], __ATOMIC_RELAXED) + 1,
			 __ATOMIC_RELAXED);
#if TGM_STATS
	uint64_t &passes = gIrqPasses[line];
	__atomic_store_n(&passes, __atomic_load_n(&passes, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
	const unsigned cpu = static_cast<unsigned>(cpu_number()) % 4;
	__atomic_store_n(&gIrqCpus[line][cpu],
			 __atomic_load_n(&gIrqCpus[line][cpu], __ATOMIC_RELAXED) + 1,
			 __ATOMIC_RELAXED);
#endif
	if (!line) {
		gIrqErrorsLen = 0;
		gIrqErrors[0] = 0;
		__atomic_store_n(&gIrqThread, current_thread(), __ATOMIC_RELAXED);
	}
	// the nonstall line carries the job interrupts alone: no nvkm pass, its lock or its tree reads
	const int handled = line ? switch_gpu_nonstall_ack(gPmc) : nvxnu_poll_irqs();
	if (!line)
		__atomic_store_n(&gIrqThread, static_cast<thread_t>(nullptr), __ATOMIC_RELAXED);
	if (!line && gIrqErrorsLen && __atomic_load_n(&gErrorsFatal, __ATOMIC_ACQUIRE) &&
	    !(gErrorsContained && gErrorsContained(gIrqErrors))) {
#if TGM_DEBUG_PROBES
		flushSc7WakePanic(gIrqErrors);
#endif
		panic("tegra-gm20b: GPU error: %s", gIrqErrors);
	}
	if (handled == 1) {
		gUnhandled[line] = 0;
	} else if (++gUnhandled[line] >= kStorm) {
		gpuPanic("storm",
			 line ? "channel bit still set after its acknowledgement" : "unhandled",
			 gUnhandled[line]);
	}
	auto finishPass = [&] {
		const unsigned moved = tgm_chans_completed();
#if TGM_STATS
		if (moved)
			__atomic_store_n(&gJobPasses[line],
					 __atomic_load_n(&gJobPasses[line], __ATOMIC_RELAXED) + 1,
					 __ATOMIC_RELAXED);
#else
		(void)moved;
#endif
		tgm_present_pass();
		tgm_promise_pass();
		wakeAfterPass();
		switch_gpu_backing_completed();
	};
	if (line) {
		finishPass();
	} else {
		gIrqLoop->runAction(
			[](OSObject *, void *ctx, void *, void *, void *) -> IOReturn {
				(*static_cast<decltype(finishPass) *>(ctx))();
				return kIOReturnSuccess;
			},
			nullptr, static_cast<void *>(&finishPass));
	}
}

// Both lines' primary filter: the present watch's producer, read from memory alone (the GPU may be powered down); true,
// as the plain event source on a level line does, masks the line until the work loop's pass has quieted it. The job
// interrupts come on the nonstall line (SwitchGpuNonstall.h); a stall pass also completes jobs whose channel bit it
// found pending on both trees (gpu_nonstall.c), so the stall line keeps the filter too.
// NOLINTNEXTLINE(misc-const-correctness): IOFilterInterruptEventSource::Filter's signature
bool gpuFilter(OSObject *, IOFilterInterruptEventSource *)
{
#if TGM_STATS
	const unsigned cpu = static_cast<unsigned>(cpu_number()) % 4;
	__atomic_store_n(&gFilterCpus[cpu],
			 __atomic_load_n(&gFilterCpus[cpu], __ATOMIC_RELAXED) + 1,
			 __ATOMIC_RELAXED);
#endif
	tgm_present_filter();
	return true;
}

// Mach's assert-then-check: a wake between the caller's condition test and this sleep moves the sequence `current`
// reads, and one after assert_wait_deadline() clears the wait, so neither is lost. Returns true if woken, false at
// `until`.
template <typename Current>
bool sleepUntil(event_t event, Current current, nvxnu_u32 seq, uint64_t until_ns)
{
	const uint64_t now = nvxnu_nanotime();
	if (until_ns <= now)
		return false;
	const uint64_t interval = switch_abs_from_ns(until_ns - now);
	assert_wait_deadline(event, THREAD_UNINT, mach_absolute_time() + interval);
	if (current() != seq) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return true;
	}
	return thread_block(THREAD_CONTINUE_NULL) != THREAD_TIMED_OUT;
}

// Sleeps until woken or the deadline. Every quiet second it looks at PMC: a GPU interrupt pending and enabled at two
// checks in a row with no interrupt taken in between never reached the CPU.
template <typename Current>
int idleOn(event_t event, Current current, nvxnu_u32 seq, nvxnu_u64 deadline_ns)
{
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE)) {
		panic("tegra-gm20b: GPU wait before its interrupts are attached (INTID %u/%u)",
		      kGpuIntids[0], kGpuIntids[1]);
	}
	bool pendingSeen = false;
	uint32_t runsAtPending = 0;
	for (;;) {
		const uint64_t now = nvxnu_nanotime();
		if (now >= deadline_ns)
			return 0;
		if (sleepUntil(event, current, seq,
			       deadline_ns - now < kCheckNs ? deadline_ns : now + kCheckNs))
			return 1;
		const uint32_t runs = __atomic_load_n(&gIrqRuns[0], __ATOMIC_RELAXED) +
				      __atomic_load_n(&gIrqRuns[1], __ATOMIC_RELAXED);
		const bool pending = pmcPending();
		if (pending && pendingSeen && runs == runsAtPending)
			gpuPanic("lost", "wait", seq);
		pendingSeen = pending;
		runsAtPending = runs;
	}
}

template <typename Current>
void wakeDueOn(event_t event, Current current, nvxnu_u32 seq, const char *what, nvxnu_u32 value)
{
	if (__atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE) || tgm_railed() || tgm_shutting_down())
		return;
	if (current() != seq || sleepUntil(event, current, seq, nvxnu_nanotime() + kGraceNs))
		return;
	if (__atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE) || tgm_railed() || tgm_shutting_down())
		return;
	gpuPanic("lost", what, value);
}

event_t wordEvent(const volatile nvxnu_u32 *word)
{
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the wait event is the word's address
	return reinterpret_cast<event_t>(const_cast<uint32_t *>(word));
}

uint32_t globalSeq()
{
	return switch_gpu_wake_seq(&gWake);
}

void wakeGlobal()
{
#if TGM_STATS
	__atomic_fetch_add(&gGlobalWakeups, 1, __ATOMIC_RELAXED);
#endif
	thread_wakeup(reinterpret_cast<event_t>(&gWake.pass));
}

// The pass's end: its own sequence, which no other thread writes
void wakeAfterPass()
{
	if (switch_gpu_wake_pass(&gWake))
		wakeGlobal();
}
}

extern "C" nvxnu_u32 nvxnu_word_seq(const volatile nvxnu_u32 *word)
{
	return __atomic_load_n(word, __ATOMIC_ACQUIRE);
}

extern "C" void nvxnu_word_wake(volatile nvxnu_u32 *word)
{
	__atomic_fetch_add(word, 1, __ATOMIC_RELEASE);
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the wait event is the word's address
	thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(word)));
}

extern "C" int nvxnu_word_idle(const volatile nvxnu_u32 *word, nvxnu_u32 seq, nvxnu_u64 deadline_ns)
{
	return idleOn(
		wordEvent(word),
		[word] {
			return __atomic_load_n(word, __ATOMIC_ACQUIRE);
		},
		seq, deadline_ns);
}

extern "C" void nvxnu_word_wake_due(const volatile nvxnu_u32 *word, nvxnu_u32 seq, const char *what,
				    nvxnu_u32 value)
{
	wakeDueOn(
		wordEvent(word),
		[word] {
			return __atomic_load_n(word, __ATOMIC_ACQUIRE);
		},
		seq, what, value);
}

extern "C" void nvxnu_kdebug(nvxnu_u32 code, nvxnu_u64 a, nvxnu_u64 b, nvxnu_u64 c)
{
#if SWITCH_FRAME_TIMELINE
	KDBG(SWITCH_KDBG_CODE(code), a, b, c);
#else
	(void)code, (void)a, (void)b, (void)c;
#endif
}

extern "C" void nvxnu_irq_passes(nvxnu_u64 *stall, nvxnu_u64 *nonstall)
{
#if TGM_STATS
	*stall = __atomic_load_n(&gIrqPasses[0], __ATOMIC_RELAXED);
	*nonstall = __atomic_load_n(&gIrqPasses[1], __ATOMIC_RELAXED);
#else
	*stall = *nonstall = 0;
#endif
}

extern "C" void nvxnu_irq_job_passes(nvxnu_u64 *stall, nvxnu_u64 *nonstall)
{
#if TGM_STATS
	*stall = __atomic_load_n(&gJobPasses[0], __ATOMIC_RELAXED);
	*nonstall = __atomic_load_n(&gJobPasses[1], __ATOMIC_RELAXED);
#else
	*stall = *nonstall = 0;
#endif
}

extern "C" void nvxnu_irq_cpus(nvxnu_u64 passes[4], nvxnu_u64 filters[4], nvxnu_u64 *global_wakeups)
{
#if TGM_STATS
	for (int cpu = 0; cpu < 4; cpu++) {
		passes[cpu] = __atomic_load_n(&gIrqCpus[0][cpu], __ATOMIC_RELAXED) +
			      __atomic_load_n(&gIrqCpus[1][cpu], __ATOMIC_RELAXED);
		filters[cpu] = __atomic_load_n(&gFilterCpus[cpu], __ATOMIC_RELAXED);
	}
	*global_wakeups = __atomic_load_n(&gGlobalWakeups, __ATOMIC_RELAXED);
#else
	for (int cpu = 0; cpu < 4; cpu++) {
		passes[cpu] = 0;
		filters[cpu] = 0;
	}
	*global_wakeups = 0;
#endif
}

extern "C" nvxnu_u32 nvxnu_wake_seq(void)
{
	return globalSeq();
}

extern "C" void nvxnu_wake(void)
{
	if (switch_gpu_wake_other(&gWake))
		wakeGlobal();
}

extern "C" void nvxnu_wword_wake(struct switch_gpu_wake_word *word, int pass)
{
	if (pass ? switch_gpu_wake_pass(word) : switch_gpu_wake_other(word))
		thread_wakeup(reinterpret_cast<event_t>(&word->pass));
}

extern "C" int nvxnu_wword_idle(struct switch_gpu_wake_word *word, nvxnu_u32 seq,
				nvxnu_u64 deadline_ns)
{
	switch_idle_note_gpu_wait(true);
	switch_gpu_wake_sleep(word, 1);
	const int woken = idleOn(
		reinterpret_cast<event_t>(&word->pass),
		[word] {
			return switch_gpu_wake_seq(word);
		},
		seq, deadline_ns);
	switch_gpu_wake_sleep(word, 0);
	switch_idle_note_gpu_wait(false);
	return woken;
}

extern "C" void nvxnu_wword_wake_due(struct switch_gpu_wake_word *word, nvxnu_u32 seq,
				     const char *what, nvxnu_u32 value)
{
	switch_gpu_wake_sleep(word, 1);
	wakeDueOn(
		reinterpret_cast<event_t>(&word->pass),
		[word] {
			return switch_gpu_wake_seq(word);
		},
		seq, what, value);
	switch_gpu_wake_sleep(word, 0);
}

extern "C" int nvxnu_idle(nvxnu_u32 seq, nvxnu_u64 deadline_ns)
{
	return nvxnu_wword_idle(&gWake, seq, deadline_ns);
}

extern "C" void nvxnu_wake_due(nvxnu_u32 seq, const char *what, nvxnu_u32 value)
{
	nvxnu_wword_wake_due(&gWake, seq, what, value);
}

// Claims both GPU lines on a work loop (switch_interrupt_nub sleeps until the GIC is up). Called at the end of M1:
// request_irq() has recorded nvkm's handler (nvkm_device_ctor) and nvkm has not armed anything yet, so the PMC
// enables are still at reset and neither line can be asserted.
extern "C" void nvxnu_irq_start(void)
{
	if (__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE))
		return;
	gPmc = switch_mmio_map(kGpuBar0, 0x3000);
	gStallLoop = IOWorkLoop::workLoop();
	gIrqLoop = IOWorkLoop::workLoop();
	IOService *stallNub = switch_interrupt_nub(kGpuIntids[0], false);
	gIrqSources[0] = gStallLoop ? IOFilterInterruptEventSource::filterInterruptEventSource(
					      gStallLoop, gpuInterrupt, gpuFilter, stallNub, 0)
				    : nullptr;
	if (!gPmc || !gIrqSources[0] ||
	    gStallLoop->addEventSource(gIrqSources[0]) != kIOReturnSuccess) {
		panic("tegra-gm20b: cannot attach the GPU stall interrupt (INTID %u)",
		      kGpuIntids[0]);
	}
	IOService *nub = switch_interrupt_nub(kGpuIntids[1], false);
	gIrqSources[1] = gIrqLoop ? IOFilterInterruptEventSource::filterInterruptEventSource(
					    gIrqLoop, gpuInterrupt, gpuFilter, nub, 0)
				  : nullptr;
	if (!gIrqSources[1] || gIrqLoop->addEventSource(gIrqSources[1]) != kIOReturnSuccess) {
		panic("tegra-gm20b: cannot attach the GPU nonstall interrupt (INTID %u)",
		      kGpuIntids[1]);
	}
	gPassGate = IOCommandGate::commandGate(gIrqLoop);
	if (!gPassGate || gIrqLoop->addEventSource(gPassGate) != kIOReturnSuccess)
		panic("tegra-gm20b: cannot add a command gate to the GPU interrupt work loop");
	__atomic_store_n(&gIrqActive, 1, __ATOMIC_RELEASE);
	for (auto *source : gIrqSources)
		source->enable();
}

// System sleep: the GPU's power goes after this returns. Both lines are masked first; the flag is set on both work loops
// (stall first, matching the stall -> nonstall lock order), so any pass already running finishes before this returns.
extern "C" void nvxnu_irq_suspend(void)
{
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE))
		return;
	for (auto *source : gIrqSources)
		source->disable();
	const auto markOff = [](OSObject *, void *, void *, void *, void *) -> IOReturn {
		__atomic_store_n(&gGpuOff, 1, __ATOMIC_RELEASE);
		return kIOReturnSuccess;
	};
	gStallLoop->runAction(markOff, nullptr);
	gIrqLoop->runAction(markOff, nullptr);
}

extern "C" int nvxnu_irq_is_off(void)
{
	return __atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE) != 0 ? 1 : 0;
}

extern "C" void nvxnu_irq_drain(void)
{
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE))
		return;
	gIrqLoop->runAction(
		[](OSObject *, void *, void *, void *, void *) -> IOReturn {
			if (__atomic_load_n(&gGpuOff, __ATOMIC_ACQUIRE))
				return kIOReturnSuccess;
			(void)tgm_chans_completed();
			tgm_present_pass();
			tgm_promise_pass();
			wakeAfterPass();
			switch_gpu_backing_completed();
			return kIOReturnSuccess;
		},
		nullptr);
}

// A channel's teardown, after it cleared its slot of tgm_chan_table: an empty action on the pass's work loop, which runs
// once any pass that may hold the channel has ended. On the work loop itself it runs at once.
extern "C" void nvxnu_pass_barrier(void)
{
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE))
		return;
	gIrqLoop->runAction(
		[](OSObject *, void *, void *, void *, void *) -> IOReturn {
			return kIOReturnSuccess;
		},
		nullptr);
}

namespace
{
struct PassCall {
	void (*fn)(void *);
	void *arg;
};

IOReturn passCall(OSObject *, void *call, void *, void *, void *)
{
	const auto *pass = static_cast<const PassCall *>(call);
	pass->fn(pass->arg);
	return kIOReturnSuccess;
}
}  // namespace

// Before the interrupts are attached there is no pass and no channel: nothing to run beside.
extern "C" void nvxnu_pass_run(void (*fn)(void *), void *arg)
{
	PassCall call{fn, arg};
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE)) {
		fn(arg);
		return;
	}
	gIrqLoop->runAction(passCall, nullptr, &call);
}

extern "C" int nvxnu_pass_try(void (*fn)(void *), void *arg)
{
	PassCall call{fn, arg};
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE)) {
		fn(arg);
		return 1;
	}
	return gPassGate->attemptAction(passCall, &call) == kIOReturnSuccess ? 1 : 0;
}

// After the power-up, before nvkm arms anything (as nvxnu_irq_start() at the end of M1): the PMC enables are at reset.
extern "C" void nvxnu_irq_resume(void)
{
	if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE))
		return;
	gUnhandled[0] = gUnhandled[1] = 0;
	__atomic_store_n(&gGpuOff, 0, __ATOMIC_RELEASE);
	for (auto *source : gIrqSources)
		source->enable();
}

extern "C" void nvxnu_dcache_clean(const void *va, nvxnu_u64 size)
{
	switch_dcache_clean(va, size);
}

extern "C" void nvxnu_dcache_inval(const void *va, nvxnu_u64 size)
{
	switch_dcache_invalidate(va, size);
}

extern "C" void nvxnu_dcache_clean_inval(const void *va, nvxnu_u64 size)
{
	switch_dcache_clean_invalidate(va, size);
}

// Pages outside the kernel's RAM (device memory a task mapped) have no cacheable alias to maintain.
extern "C" void nvxnu_dcache_clean_inval_pa(nvxnu_u64 pa, nvxnu_u64 size)
{
	if (switch_dma_pa_managed(pa)) {
		switch_dcache_phys_lines(SWITCH_DCACHE_CLEAN_INVALIDATE, pa, size);
		switch_dcache_sync();
	}
}

extern "C" void nvxnu_dcache_clean_pages(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	switch_dcache_hw_pages(SWITCH_DCACHE_CLEAN, pas, count);
	switch_dcache_sync();
}

extern "C" void nvxnu_dcache_inval_pages(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	switch_dcache_hw_pages(SWITCH_DCACHE_INVALIDATE, pas, count);
	switch_dcache_sync();
}

// One barrier for the whole list: a pair per page is ~1800 barriers for a 3.6 MB import.
extern "C" void nvxnu_dcache_clean_inval_pages(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	switch_dcache_hw_pages(SWITCH_DCACHE_CLEAN_INVALIDATE, pas, count);
	switch_dcache_sync();
}

extern "C" void nvxnu_dcache_clean_pages_lines(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	switch_dcache_hw_pages(SWITCH_DCACHE_CLEAN, pas, count);
}

extern "C" void nvxnu_dcache_inval_pages_lines(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	switch_dcache_hw_pages(SWITCH_DCACHE_INVALIDATE, pas, count);
}

extern "C" void nvxnu_dcache_clean_inval_pages_lines(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	switch_dcache_hw_pages(SWITCH_DCACHE_CLEAN_INVALIDATE, pas, count);
}

extern "C" void nvxnu_dcache_sync(void)
{
	switch_dcache_sync();
}

extern "C" void switch_gpu_backing_cache(const uint64_t *pages, uint32_t count, uint64_t offset,
					 uint64_t bytes, int operation)
{
	const switch_dcache_op op =
		operation == SWITCH_GPU_CACHE_CLEAN_INVALIDATE ? SWITCH_DCACHE_CLEAN_INVALIDATE
		: operation == SWITCH_GPU_CACHE_INVALIDATE     ? SWITCH_DCACHE_INVALIDATE
							       : SWITCH_DCACHE_CLEAN;
	while (bytes && (offset >> 12) < count) {
		const uint64_t within = offset & 4095;
		const uint64_t span = bytes < 4096 - within ? bytes : 4096 - within;
		const uint64_t pa = pages[offset >> 12] + within;
		if (switch_dma_pa_managed(pa))
			switch_dcache_phys_lines(op, pa, span);
		offset += span;
		bytes -= span;
	}
	switch_dcache_sync();
}

extern "C" void switch_gpu_backing_retire(void);
extern "C" void switch_gpu_backing_expire(void);
static void *switch_backing_retire_work, *switch_backing_expiry_work;
static uint64_t switch_backing_expiry_deadline;

extern "C" int switch_gpu_backing_prepare_retirement(void)
{
	if (!switch_backing_retire_work)
		switch_backing_retire_work = nvxnu_work_alloc(
			[](void *) {
				switch_gpu_backing_retire();
			},
			nullptr);
	if (!switch_backing_expiry_work)
		switch_backing_expiry_work = nvxnu_work_alloc(
			[](void *) {
				switch_gpu_backing_expire();
			},
			nullptr);
	return switch_backing_retire_work && switch_backing_expiry_work ? 0 : -12;
}

extern "C" void switch_gpu_backing_schedule_retirement(void)
{
	nvxnu_work_schedule(switch_backing_retire_work);
}

extern "C" uint64_t switch_gpu_backing_time_ns(void)
{
	return nvxnu_nanotime();
}

extern "C" void switch_gpu_backing_arm_expiry(uint64_t deadline_ns)
{
	__atomic_store_n(&switch_backing_expiry_deadline, deadline_ns, __ATOMIC_RELEASE);
	if (!deadline_ns) {
		nvxnu_work_cancel(switch_backing_expiry_work);
		return;
	}
	const uint64_t now = nvxnu_nanotime();
	nvxnu_work_schedule_after(switch_backing_expiry_work,
				  deadline_ns > now ? deadline_ns - now : 1);
}

extern "C" void switch_gpu_backing_suspend(void)
{
	nvxnu_work_cancel_wait(switch_backing_expiry_work);
}

extern "C" void switch_gpu_backing_resume(void)
{
	const uint64_t deadline_ns =
		__atomic_load_n(&switch_backing_expiry_deadline, __ATOMIC_ACQUIRE);
	if (deadline_ns)
		switch_gpu_backing_arm_expiry(deadline_ns);
}

// The system's page faults so far (every vm_fault) and those that zero-filled a page: XNU's own counters, as vm_stat reads
// them (the stats' "mem" line takes the window's deltas). user_* stay 0: they need user-fault timing, which this
// kernel's XNU does not carry.
extern "C" void nvxnu_vm_faults(struct nvxnu_faults *f)
{
	f->faults = counter_load(&vm_statistics_faults);
	f->zero_fill = counter_load(&vm_statistics_zero_fill_count);
	f->user_n = f->user_ns = f->user_max_ns = 0;
}

// The GPU memory pool, preferably the physical range the kernel keeps out of the VM at boot (arm_vm_init.c
// switch_ram_init, switch_ram_gpu_pool), which its physical aperture
// maps write-combined and nothing maps cacheable: phystokv() is the pool's only mapping (a 128 MiB ml_io_map_wcomb runs
// out of kernel VA).
// Fallback: a contiguous IOBufferMemoryDescriptor below 4 GiB whose pages are switched to write-combined
// for every mapping (the NativeAdreno writeCombinePool() recipe, after cleaning the cacheable alias).
static struct {
	IOBufferMemoryDescriptor *descriptor;
	uint64_t pa, size;
	void *va;
} pool;

extern "C" int nvxnu_pool_init(int *zeroed)
{
	const uint64_t bytes = 256ULL << 20;
	*zeroed = 0;
	if (pool.va)
		return 0;
	uint64_t start = 0;
	uint64_t end = 0;
	if (switch_ram_gpu_pool(&start, &end)) {
		// Bring-up trace: one console line before each step that touches memory or hardware for the first time, so
		// the last line names the step that hung.
		pool.va = reinterpret_cast<void *>(phystokv(start));
		nvxnu_step(
			"tegra-gm20b: M1 step: reserved pool %#llx + %llu MiB at physmap va %p\n",
			start, (end - start) >> 20, pool.va);
		if (!pool.va)
			return -12;
		pool.pa = start;
		pool.size = end - start;
		// No CPU clear (0.3 s of boot for 256 MiB through the write-combined aperture): every page starts
		// dirty, an allocation before the GPU runs zeroes the pages it takes, and the copy engine zeroes the rest
		// once the GPU is up (gpu_scrub.c "pool scrub").
		return 0;
	}
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		kernel_task,
		static_cast<IOOptionBits>(kIODirectionInOut) |
			static_cast<IOOptionBits>(kIOMemoryMapperNone) |
			kIOMemoryPhysicallyContiguous,
		bytes, 0xfffff000ULL);
	if (!md)
		return -12;
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		return -12;
	}
	IOByteCount len = 0;
	const addr64_t first = md->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
	void *va = md->getBytesNoCopy();
	if (!first || (first & PAGE_MASK) || !va || len < bytes || first + bytes > (1ULL << 32)) {
		md->complete();
		md->release();
		return -12;
	}
	memset(va, 0, bytes);
	switch_dcache_clean_invalidate(va, bytes);
	for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
		pmap_set_cache_attributes(static_cast<ppnum_t>(atop_64(first + off)),
					  VM_WIMG_WCOMB);
	}
	pool.descriptor = md;
	pool.pa = first;
	pool.size = bytes;
	pool.va = va;
	*zeroed = 1;
	return 0;
}

extern "C" nvxnu_u32 nvxnu_vm_page_size(void)
{
	return PAGE_SIZE;
}

extern "C" nvxnu_u64 nvxnu_ram_bytes(void)
{
	return max_mem;
}

// The buffer stays wired for the kext's life: nothing gives such memory back.
extern "C" int nvxnu_contig_alloc(nvxnu_u64 bytes, nvxnu_u64 *pa)
{
	switch_dma_buffer buffer = {};
	if (!switch_dma_alloc(&buffer, bytes, 0xffffffffffULL & ~static_cast<uint64_t>(PAGE_MASK)))
		return -12;
	*pa = buffer.pa;
	return 0;
}

extern "C" nvxnu_u64 nvxnu_pool_base_pa(void)
{
	return pool.pa;
}

extern "C" nvxnu_u64 nvxnu_pool_size(void)
{
	return pool.size;
}

extern "C" void *nvxnu_pool_base_va(void)
{
	return pool.va;
}

// Scattered pool pages: one kernel mapping over several physical ranges, remembered for vunmap.
namespace
{
struct nvxnu_vmapping {
	nvxnu_vmapping *next;
	IOMemoryMap *map;
	void *va;
};
}  // namespace

static nvxnu_vmapping *vmaps;
static IOLock *vmaps_lock;

extern "C" void *nvxnu_vmap(const nvxnu_u64 *pas, nvxnu_u32 count)
{
	if (!vmaps_lock) {
		IOLock *fresh = IOLockAlloc();
		// NOLINTNEXTLINE(misc-const-correctness): the compare-and-swap writes the current value back into it
		IOLock *expected = nullptr;
		if (!__atomic_compare_exchange_n(&vmaps_lock, &expected, fresh, false,
						 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			IOLockFree(fresh);
	}
	IOAddressRange *ranges = IONew(IOAddressRange, count);
	if (!ranges)
		return nullptr;
	nvxnu_u32 runs = 0;
	bool whole = true;
	for (nvxnu_u32 i = 0; i < count; i++) {
		if (runs && ranges[runs - 1].address + ranges[runs - 1].length == pas[i]) {
			ranges[runs - 1].length += 4096;
			continue;
		}
		// a kernel mapping is whole VM pages, so only the first run may start inside one and only the last end there
		if (runs &&
		    (((ranges[runs - 1].address + ranges[runs - 1].length) | pas[i]) & PAGE_MASK))
			whole = false;
		ranges[runs++] = {pas[i], 4096};
	}
	if (!whole) {
		IODelete(ranges, IOAddressRange, count);
		return nullptr;
	}
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRanges(
		ranges, runs,
		static_cast<IOOptionBits>(kIODirectionInOut) |
			static_cast<IOOptionBits>(kIOMemoryTypePhysical64),
		TASK_NULL);
	IODelete(ranges, IOAddressRange, count);
	if (!md)
		return nullptr;
	IOMemoryMap *map =
		md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
	md->release();
	nvxnu_vmapping *m = map ? IONew(nvxnu_vmapping, 1) : nullptr;
	if (!m) {
		if (map)
			map->release();
		return nullptr;
	}
	m->map = map;
	m->va = reinterpret_cast<void *>(map->getVirtualAddress());
	IOLockLock(vmaps_lock);
	m->next = vmaps;
	vmaps = m;
	IOLockUnlock(vmaps_lock);
	return m->va;
}

// NOLINTNEXTLINE(misc-const-correctness): nvxnu.h's declaration, which the vendored C code calls
extern "C" void nvxnu_vunmap(void *va)
{
	if (!vmaps_lock)
		return;
	IOLockLock(vmaps_lock);
	for (nvxnu_vmapping **p = &vmaps; *p; p = &(*p)->next) {
		if ((*p)->va == va) {
			nvxnu_vmapping *m = *p;
			*p = m->next;
			IOLockUnlock(vmaps_lock);
			m->map->release();
			IODelete(m, nvxnu_vmapping, 1);
			return;
		}
	}
	IOLockUnlock(vmaps_lock);
}

// The firmware table is firmware.S's.
namespace
{
struct nvxnu_fw_entry {
	const char *name;
	const unsigned char *start;
	const unsigned char *end;
};
}  // namespace

extern "C" const nvxnu_fw_entry tegra_gm20b_firmware[];

extern "C" int nvxnu_firmware_find(const char *name, const void **data, unsigned long *size)
{
	for (const nvxnu_fw_entry *e = tegra_gm20b_firmware; e->name; e++) {
		if (!strcmp(e->name, name)) {
			*data = e->start;
			*size = static_cast<unsigned long>(e->end - e->start);
			return e->end > e->start ? 0 : -2;
		}
	}
	return -2;
}
