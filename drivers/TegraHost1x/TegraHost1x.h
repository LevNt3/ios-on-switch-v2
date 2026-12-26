// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tegra210 host1x (version 5) for the engines behind it: syncpoints with threshold interrupts, and command DMA
// channels that feed an engine's class (NVDEC, VIC, NVJPG, NVENC) a stream of host1x opcodes.
//
// Kernel API for host1x clients (drivers/TegraNVDEC). Everything is thread context; waits sleep until the syncpoint
// threshold interrupt (GIC SPI 65) and never poll. host1x is the bus every engine at 0x54000000 sits behind, and the
// boot chain leaves it clocked for the display (hekate clock_enable_host1x, di.c), so it is adopted, never reset.
#ifndef TEGRA_HOST1X_H
#define TEGRA_HOST1X_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    TEGRA_HOST1X_OK = 0,
    TEGRA_HOST1X_ENODEV = -19,  // not started (no client asked: switch-no-nvdec) or failed
    TEGRA_HOST1X_EINVAL = -22,
    TEGRA_HOST1X_ENOMEM = -12,
    TEGRA_HOST1X_ETIMEDOUT = -60,  // the engine did not reach the threshold in time (its interrupt was not lost)
    TEGRA_HOST1X_ELOST = -5,       // the threshold was reached but its interrupt never came (before strict mode only)
    TEGRA_HOST1X_EAGAIN = -35,     // no command arena room until earlier jobs' fences pass
    TEGRA_HOST1X_EFALCON = -14,    // the engine's falcon raised an error (tegra_host1x_syncpt_wait_unless)
    TEGRA_HOST1X_EBUSY = -16,      // another probe holds the probe syncpoints
};

// Host1x class IDs (Linux include/linux/host1x.h: HOST1X_CLASS_HOST1X, ..._NVENC, ..._VIC, ..._NVJPG, ..._NVDEC; L4T
// dc_common.c NV_DISPLAY_CLASS_ID for DC A, whose method offsets are its register indices).
enum {
    TEGRA_HOST1X_CLASS_HOST1X = 0x01,
    TEGRA_HOST1X_CLASS_NVENC = 0x21,
    TEGRA_HOST1X_CLASS_VIC = 0x5d,
    TEGRA_HOST1X_CLASS_DC = 0x70,
    TEGRA_HOST1X_CLASS_NVJPG = 0xc0,
    TEGRA_HOST1X_CLASS_NVDEC = 0xf0,
};

// HOST1X_SYNC_MOD_TEARDOWN bits (Tegra X1 TRM 14.9.14).
enum {
    TEGRA_HOST1X_MODULE_VIC = 13,
    TEGRA_HOST1X_MODULE_NVJPG = 14,
    TEGRA_HOST1X_MODULE_NVDEC = 18,
    TEGRA_HOST1X_MODULE_NVENC = 19,
};

// Syncpoint increment conditions (host1x uclass INCR_SYNCPT bits 15:8).
enum {
    TEGRA_HOST1X_COND_IMMEDIATE = 0,
    TEGRA_HOST1X_COND_OP_DONE = 1
};

// Opcodes (Linux drivers/gpu/host1x/hw/opcodes.h). Method offsets are in words.
static inline uint32_t tegra_host1x_op_setclass(uint32_t cls, uint32_t offset, uint32_t mask)
{
    return (offset << 16) | (cls << 6) | mask;
}

static inline uint32_t tegra_host1x_op_incr(uint32_t offset, uint32_t count)
{
    return (1u << 28) | (offset << 16) | count;
}

static inline uint32_t tegra_host1x_op_nonincr(uint32_t offset, uint32_t count)
{
    return (2u << 28) | (offset << 16) | count;
}

static inline uint32_t tegra_host1x_op_imm(uint32_t offset, uint32_t value)
{
    return (4u << 28) | (offset << 16) | (value & 0xffff);
}

// T210 host1x05 methods 0x4e/0x50 load the full threshold and wait on it; the legacy method 8 truncates to 24 bits.
enum {
    SWITCH_HOST1X_WAIT_WORDS = 3
};

static inline uint32_t tegra_host1x_op_wait_syncpt(uint32_t *w, uint32_t id, uint32_t threshold)
{
    w[0] = tegra_host1x_op_setclass(TEGRA_HOST1X_CLASS_HOST1X, 0x4e, 5);
    w[1] = threshold;
    w[2] = id;
    return SWITCH_HOST1X_WAIT_WORDS;
}

// INCR_SYNCPT (method 0 of every class: the engine's THI implements the host methods) with a condition.
static inline uint32_t tegra_host1x_op_incr_syncpt(uint32_t cond, uint32_t syncpt)
{
    return tegra_host1x_op_imm(0, ((cond & 0xff) << 8) | (syncpt & 0xff));
}

// Module locks, opcode 14, as L4T pushes them on T210 (host1x01_hardware.h op_acquire_mlock, op_release_mlock): TRM
// 14.7 does not list it, so HW Test gpu.x1.host1x_mlock (SwitchHost1xMlockProbe.h) asks the unit first.
static inline uint32_t tegra_host1x_op_acquire_mlock(uint32_t id)
{
    return (14u << 28) | (id & 0xff);
}

static inline uint32_t tegra_host1x_op_release_mlock(uint32_t id)
{
    return (14u << 28) | (1u << 24) | (id & 0xff);
}

// Brings host1x up once (clock and reset adopted or enabled, sync unit configured, the syncpoint interrupt claimed,
// channel 0's command DMA started); each engine's own proof of life is the first increment completed by interrupt.
// Idempotent; returns TEGRA_HOST1X_OK or the failure, after logging one line either way.
int tegra_host1x_start(void);

// A syncpoint from this driver's pool (SwitchHost1xSyncptPool.h): never sleeps, any context. TEGRA_HOST1X_ENOMEM, with
// one os_log_error naming `caller`, when every one is in use. The value is never reset: an owner reads its base fresh.
int tegra_host1x_syncpt_alloc_named(uint32_t *id, const char *caller);
#define tegra_host1x_syncpt_alloc(id) tegra_host1x_syncpt_alloc_named((id), __func__)
// Back to the pool; the pool hands it out again only after every other free one. Thread context. The caller's contract,
// which the driver cannot check, since the value is never reset and a new owner's increments would satisfy an old WAIT:
// every job that named `id` has retired first (or was dropped by its channel's teardown and restart): a host1x
// stream's INCR_SYNCPT or WAIT_SYNCPT, and a GPU channel's SYNCPOINTB increment or wait. An id not handed out now, or one
// a CPU fence or waiter still names, panics; so does, on debug kernels, one whose value is short of a threshold a host1x
// channel's fenced job was given and still holds.
void tegra_host1x_syncpt_free(uint32_t id);
uint32_t tegra_host1x_syncpt_read(uint32_t id);
// Only after the exclusive producer stopped and retained completion records say failed; this never publishes success.
// `max_increments`: the most the caller's cancelled jobs leave outstanding; a longer distance is refused. The jobs
// waiting on the cancelled ones fail first, then the display stream waiting on any of them is cancelled, then the CPU
// increments the syncpoint to `threshold`; an increment that does not take panics.
int tegra_host1x_syncpt_release_failed(uint32_t id, uint32_t threshold, uint32_t max_increments);
// A producer that failed but will still make its own increments (a GPU bridge job held at its gate, SwitchGpuBridge.h):
// the jobs and the display stream waiting on syncpoint `id` short of `threshold` are cancelled as release_failed cancels
// them, and the CPU makes no increment, so the producer's own pass a syncpoint nothing waits on any more.
int tegra_host1x_syncpt_cancel_waiters(uint32_t id, uint32_t threshold);

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
// One CPU increment of a syncpoint no engine increments (SwitchHost1xCpuIncrement.h), so the stream waiting on it goes
// on: a HW Test's gate (TegraVIC's SwitchVICGate.h).
int tegra_host1x_syncpt_cpu_increment(uint32_t id);

// The HW Test probes' syncpoints (the display's class 0x70 probe and window A flip run, the module lock probe): one set,
// taken from the pool at the first claim and never given back, so Run All's probes cost the pool four. One probe holds
// it at a time. A holder takes its thresholds from the values it finds and leaves no stream, condition or wait queued
// on the set when it lets it go.
enum {
    SWITCH_HOST1X_PROBE_SYNCPTS = 4
};

int switch_host1x_probe_syncpts_claim(uint32_t ids[SWITCH_HOST1X_PROBE_SYNCPTS]);  // OK, EBUSY or ENOMEM
void switch_host1x_probe_syncpts_release(void);
#endif

// A stopped engine's cancelled jobs' increments, done by the CPU up to `threshold` in one release: another engine's
// stream waiting on one of them goes on, and the engine's queue renumbers from the syncpoint.
static inline int tegra_host1x_syncpt_release_through(uint32_t id, uint32_t threshold)
{
    const uint32_t now = tegra_host1x_syncpt_read(id);
    return (int32_t)(threshold - now) > 0 ? tegra_host1x_syncpt_release_failed(id, threshold, threshold - now) : 0;
}

// Sleeps until syncpoint `id` reaches `threshold` (wrapping compare) or `timeoutUs` pass, on a fence of the
// syncpoint's list (SwitchHost1xFence.h), so any number of waiters and fences share a syncpoint. A threshold the
// syncpoint reached whose interrupt never reaches the CPU panics (one line, with the GIC's state) once a client has
// proven its engine (tegra_host1x_set_strict); before that it returns TEGRA_HOST1X_ELOST, so a probe that meets a
// missing interrupt logs its own failure line and leaves its engine unpublished instead of stopping the boot.
int tegra_host1x_syncpt_wait(uint32_t id, uint32_t threshold, uint32_t timeoutUs);
// The same, ending at once with TEGRA_HOST1X_EFALCON once *errors is no longer `seen`: an engine whose falcon parked on
// an error never reaches the threshold. Whoever moves *errors (a release store) then kicks the syncpoint.
int tegra_host1x_syncpt_wait_unless(uint32_t id, uint32_t threshold, uint32_t timeoutUs, const uint32_t *errors,
                                    uint32_t seen);
// Wakes the waiters of syncpoint `id` to look at their `errors` word again; a waiter with nothing new sleeps on.
void tegra_host1x_syncpt_kick(uint32_t id);
void tegra_host1x_set_strict(void);

// Command DMA channels, one per engine as mainline gives every client its own (vic.c, nvdec.c, nvjpg.c
// host1x_channel_request; T210 has 14): a stream that waits for another engine (WAIT_SYNCPT) holds up only its own
// engine, and a teardown drops only its own channel's jobs. NVDEC keeps channel 0; the display's class 0x70 streams to
// DC A have their own.
enum {
    TEGRA_HOST1X_CHANNEL_DEFAULT = 0,
    TEGRA_HOST1X_CHANNEL_VIC = 1,
    TEGRA_HOST1X_CHANNEL_NVENC = 2,
    TEGRA_HOST1X_CHANNEL_NVJPG = 3,
    TEGRA_HOST1X_CHANNEL_DISPLAY = 4,
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    // VIC's second and third channels, for jobs that wait on their producers without holding up VIC's others (host1x
    // item 5). Only the module lock probe runs on them until it answers, so debug kernels alone have them, and their
    // rings and arenas are taken at its first run (switch_host1x_probe_channels_take).
    TEGRA_HOST1X_CHANNEL_VIC_SECOND = 5,
    TEGRA_HOST1X_CHANNEL_VIC_THIRD = 6,
    TEGRA_HOST1X_CHANNELS = 7
#else
    TEGRA_HOST1X_CHANNELS = 5
#endif
};

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
int switch_host1x_probe_channels_take(void);  // OK, ENODEV before host1x is up, or ENOMEM
#endif

// A job's stream is written in place in its channel's command arena (below 4 GiB) and host1x gathers it from there, so
// nothing copies it. Reserve room for up to `capacity` words, write the stream (it starts with a SETCLASS), then submit
// the words [first, first + count) of the reservation with the job's own fence: its room is reused once `syncpt`
// reaches `threshold`. Submit and cancel end the reservation; a channel has one open at a time.
// Reserve never sleeps: TEGRA_HOST1X_EAGAIN means the room is held by jobs in flight or another reservation, and
// wait_room sleeps until a reservation would succeed. A caller holding a lock that a fence callback takes (the job
// queues retire from host1x's work loop) drops it before wait_room; begin is reserve and wait_room in a loop.
enum {
    SWITCH_HOST1X_ARENA_WORDS = 8192
};

int switch_host1x_job_reserve(uint32_t channel, uint32_t capacity, uint32_t **words);
int switch_host1x_job_wait_room(uint32_t channel, uint32_t capacity);
int switch_host1x_job_begin(uint32_t channel, uint32_t capacity, uint32_t **words);
int switch_host1x_job_submit(uint32_t channel, const uint32_t *first, uint32_t count, uint32_t syncpt,
                             uint32_t threshold);
void switch_host1x_job_cancel(uint32_t channel);

// Copies `count` opcode words into the channel's arena and gathers them with their fence, for one-off streams (an
// engine's proof of life). Never sleeps: TEGRA_HOST1X_ENOMEM when there is no room.
int switch_host1x_job_copy(uint32_t channel, const uint32_t *words, uint32_t count, uint32_t syncpt,
                           uint32_t threshold);
// The same without a fence: its room comes back with the channel's next fenced job, so a channel holds at most 63 of
// these in a row.
int tegra_host1x_submit_on(uint32_t channel, const uint32_t *words, uint32_t count);
// The same on the default channel.
int tegra_host1x_submit(const uint32_t *words, uint32_t count);
// A job its engine stopped making progress on: teardown drops the channel's pending methods (its engine is reset next),
// restart resumes it empty at its PUT. The caller holds off its own submits in between.
void tegra_host1x_channel_teardown(uint32_t channel);
void tegra_host1x_channel_restart(uint32_t channel);
// After a module's reset, with its channel empty: host1x forgets which channel owned the module ("Whenever a module is
// reset, the corresponding teardown bit ... should be written", TRM 14.9.14). The register's other bits write as
// NO_ACTION, so a write names one module and needs no read-modify-write.
void tegra_host1x_module_teardown(uint32_t module);

// Sleep (called through tegra_nvdec_suspend/resume below, after NVDEC has quiesced). Suspend saves the
// handed-out syncpoint values and stops every channel; resume re-adopts the clock, reconfigures the sync unit, restores
// the values and restarts the channels. Both are no-ops unless host1x is up.
void tegra_host1x_suspend(void);
void tegra_host1x_resume(void);

// Fixed media engine sleep DAG: NVJPG -> NVENC -> NVDEC -> VIC on suspend, reverse on resume.
// Each engine registers into its own slot so bring-up thread timing cannot reorder suspend/resume.
enum tegra_host1x_sleep_engine {
    TEGRA_HOST1X_SLEEP_VIC = 0,
    TEGRA_HOST1X_SLEEP_NVDEC = 1,
    TEGRA_HOST1X_SLEEP_NVENC = 2,
    TEGRA_HOST1X_SLEEP_NVJPG = 3,
    TEGRA_HOST1X_SLEEP_ENGINE_COUNT = 4,
};

void tegra_host1x_set_sleep_client(enum tegra_host1x_sleep_engine engine, void (*suspend)(), void (*resume)());
void tegra_media_suspend(void);
void tegra_media_resume(void);
void tegra_nvdec_suspend(void);
void tegra_nvdec_resume(void);

// Shared PMC partition 26 (NVJPG) owner coordination between NVDEC and NVJPG.
// Callers serialize partition transitions under tegra_nvdec_power_lock().
enum tegra_nvjpg_partition_owner {
    TEGRA_NVJPG_OWNER_NVDEC = 1u << 0,
    TEGRA_NVJPG_OWNER_NVJPG = 1u << 1,
};

void tegra_nvjpg_partition_acquire(uint32_t owner);
bool tegra_nvjpg_partition_release(uint32_t owner);

// A channel's state for a failure line: DMAGET, DMAPUT, CBSTAT (class and offset), CBREAD (last word).
void tegra_host1x_describe_channel(uint32_t channel, char *buffer, size_t size);
// The default channel's.
void tegra_host1x_describe(char *buffer, size_t size);

#ifdef __cplusplus
}
#endif
#endif
