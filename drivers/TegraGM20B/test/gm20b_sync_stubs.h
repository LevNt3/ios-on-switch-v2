// SPDX-License-Identifier: MIT
// gpu_sync.c on the host: the live channel list, its locks and the wake word it sleeps on, each lock a real mutex the
// test can see held.
#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "drivers/TegraGM20B/TegraGM20BGpu.h"
#include "drivers/TegraGM20B/SwitchGpuLiveDir.h"
#define GM20B_STUB_LINUX_TYPES 1
#include "gm20b_test_stubs.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned int gfp_t;

#define GFP_KERNEL 0x01u
#define NSEC_PER_MSEC 1000000ULL
#define TGM_WAITERS 128
#define TGM_SYNC_MAX 512
#define TGM_FENCE_BYTES ((size_t)65 * 16 * 1024)
#define TGM_ISOLATE_NS (500 * NSEC_PER_MSEC)

struct mutex {
	void *impl;
};

#define DEFINE_MUTEX(name) struct mutex name = {0}
void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);

void *kmalloc_array(size_t n, size_t size, gfp_t flags);
void kfree(const void *p);
void nvxnu_log(const char *format, ...);

struct tgm_vm {
	u64 fences_va, bind_va;
	u32 bind_target;
	const volatile u32 *bind_cpu;
};

struct tgm_chan {
	struct list_head live;
	u64 id, fault_va, killed_ns;
	volatile u32 *fence_cpu;
	u32 submitted, error, chid;
};

struct fences_state {
	void *va;
};

struct gpu_state {
	int stage;
	int railed;
	int shutting_down;
	struct nvkm_device *device;
};

enum tgm_hang {
	TGM_HANG_STUCK,
	TGM_HANG_RECOVERING,
	TGM_HANG_PROGRESSING,
};

extern struct fences_state tgm_fence_pages;
extern struct gpu_state tgm_gpu;
extern struct list_head tgm_live_chans;
extern struct switch_gpu_live_dir tgm_live_dir;
extern struct mutex tgm_live_lock;

u32 nvxnu_wake_seq(void);
u64 nvxnu_nanotime(void);
int nvxnu_idle(u32 seq, u64 deadline_ns);
void nvxnu_wake_due(u32 seq, const char *what, u32 seqno);

static inline int nvxnu_irq_is_off(void)
{
	return 0;
}

static inline int gate_try(void)
{
	return 1;
}

static inline void gate_leave(void)
{
}

void nvxnu_dcache_clean(const void *va, u64 size);
void nvxnu_dcache_inval(const void *va, u64 size);
void nvxnu_dcache_clean_inval(const void *va, u64 size);
void nvxnu_dcache_clean_pages(const u64 *pas, u32 count);
void nvxnu_dcache_inval_pages(const u64 *pas, u32 count);
void nvxnu_dcache_clean_inval_pages(const u64 *pas, u32 count);
void nvxnu_dcache_clean_pages_lines(const u64 *pas, u32 count);
void nvxnu_dcache_inval_pages_lines(const u64 *pas, u32 count);
void nvxnu_dcache_clean_inval_pages_lines(const u64 *pas, u32 count);
void nvxnu_dcache_sync(void);
void tgm_chan_need_id(u64 id, u32 seqno);
int tgm_chan_announced_id(u64 id, u32 seqno);
int tgm_chan_announced_uid(u32 uid, u32 seqno);
void tgm_chan_wanted(u32 uid, u32 seqno);
enum tgm_hang tgm_hang_recover(struct tgm_chan *late, const char *who, u32 seqno, u64 waited_ns);

static inline struct tgm_chan *live_by(u64 id, int chid)
{
	struct tgm_chan *chan = NULL;

	list_for_each_entry(chan, &tgm_live_chans, live)
	{
		if (id ? chan->id == id : (int)chan->chid == chid)
			return chan;
	}
	return NULL;
}

static inline struct tgm_chan *live_by_uid(u32 uid)
{
	struct tgm_chan *chan = NULL;

	list_for_each_entry(chan, &tgm_live_chans, live)
	{
		if ((u32)chan->id == uid)
			return chan;
	}
	return NULL;
}

u32 tgm_chan_completed(struct tgm_chan *chan);

static inline int sync_done(u64 id, u32 seqno)
{
	struct switch_gpu_live_info info;

	if (!switch_gpu_live_dir_find_id(&tgm_live_dir, id, &info))
		return 1;
	return switch_gpu_live_dir_info_done(&info, tgm_fence_pages.va, TGM_FENCE_BYTES, seqno);
}

#ifdef __cplusplus
}
#endif
