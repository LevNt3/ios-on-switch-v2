// SPDX-License-Identifier: MIT
#pragma once
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/test/gm20b_hold_stubs.h"
extern "C" {
#include "drivers/TegraGM20B/TegraGM20BSched.h"
}
#include "drivers/TegraGM20B/TegraGM20BSchedPolicy.h"

extern "C" {
void tegra_gm20b_compositor_vsync(uint64_t stamp, uint32_t lead_us, uint64_t interval);
struct switch_gpu_busy tgm_busy;
}

namespace gm20b_period
{
constexpr u64 kMs = 1000000, kPeriod = 16666667, kLatency = 5 * kMs;
constexpr unsigned kChids = 512;

inline nvkm_device device;
inline nvkm_fifo fifo;
inline nvkm_runl runl;
inline nvkm_chid chids;
inline nvkm_timer timer;
inline nvkm_chan_func chanFunc;
inline nvkm_cgrp cgrps[kChids];
inline nvkm_chan chans[kChids];
inline int stopped[kChids];

inline void initDevice(void (*stopFn)(nvkm_chan *), void (*startFn)(nvkm_chan *))
{
	INIT_LIST_HEAD(&fifo.runls);
	list_add_tail(&runl.head, &fifo.runls);
	chids.nr = kChids;
	runl.chid = &chids;
	runl.fifo = &fifo;
	device.fifo = &fifo;
	device.timer = &timer;
	chanFunc.stop = stopFn;
	chanFunc.start = startFn;
}

inline void initAppChannel(unsigned chid)
{
	cgrps[chid].runl = &runl;
	chans[chid].id = static_cast<int>(chid);
	chans[chid].cgrp = &cgrps[chid];
	chans[chid].func = &chanFunc;
	switch_gpu_busy_open(&tgm_busy, chid, 0);
	switch_gpu_busy_level(&tgm_busy, chid, 1);
}
}  // namespace gm20b_period

extern "C" {
int proc_selfpid(void)
{
	return 1;
}

void nvkm_chan_put(nvkm_chan **chan, unsigned long)
{
	*chan = nullptr;
}

u32 nvkm_rd32(nvkm_device *, u32)
{
	return 0;
}

void nvkm_wr32(nvkm_device *, u32, u32)
{
}

u64 nvkm_timer_read(nvkm_timer *)
{
	return nvxnu_nanotime();
}

u64 nvxnu_abstime_to_ns(u64 t)
{
	return t;
}

void nvxnu_log(const char *, ...)
{
}

void nvxnu_panic(const char *, ...)
{
	ADD_FAILURE() << "panic";
}
}
