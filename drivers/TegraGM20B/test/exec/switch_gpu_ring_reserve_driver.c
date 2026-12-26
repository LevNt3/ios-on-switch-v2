// SPDX-License-Identifier: MIT
#include "gpu_internal.h"
#include "TegraGM20BCopyResetABI.h"
#include "TegraGM20BRecover.h"
#include "switch_gpu_ring_reserve_harness.h"

#define RING_PUSH_VA 0x2000000000ull
#define RING_SEMA_VA (RING_PUSH_VA + CHAN_PUSH_BYTES + CHAN_GPFIFO_BYTES)
#define RING_USERD_GP_PUT_DWORD (0x8cu / 4u)

struct present_state tgm_present = {.lock = {NULL}};
DEFINE_MUTEX(tgm_live_lock);

static struct tgm_chan test_chan;
static u32 test_push[CHAN_PUSH_BYTES / 4];
static u32 test_gpfifo[CHAN_GPFIFO_BYTES / 4];
static u32 test_userd[0x200 / 4];
static u32 test_sema[4];

static int wait_ready_ret;
static u32 wait_ready_push_get;
static u32 wait_ready_gpfifo_get;
static u32 wait_ready_calls;

static void (*copy_reset_fn)(void *);
static void *copy_reset_ctx;
static u32 copy_reset_scheduled;
static int copy_reset_recover_result;
static u32 copy_reset_recover_status;
static int copy_reset_mid_present;
static int copy_reset_mid_present_status;

void switch_ring_reset(void)
{
	memset(&test_chan, 0, sizeof(test_chan));
	memset(test_push, 0, sizeof(test_push));
	memset(test_gpfifo, 0, sizeof(test_gpfifo));
	memset(test_userd, 0, sizeof(test_userd));
	memset(test_sema, 0, sizeof(test_sema));
	test_chan.chid = 5;
	nvif_chan906f_ctor(&test_chan.chan, test_userd, test_gpfifo, CHAN_GPFIFO_BYTES, test_push,
			   RING_PUSH_VA, CHAN_PUSH_BYTES, test_sema, RING_SEMA_VA);
	wait_ready_ret = 0;
	wait_ready_push_get = 0;
	wait_ready_gpfifo_get = 0;
	wait_ready_calls = 0;
}

void switch_ring_place(uint32_t bgn, uint32_t cur, uint32_t end, uint32_t gpfifo_cur,
		       int32_t gpfifo_free, int defer_kick)
{
	struct nvif_chan *c = &test_chan.chan;

	c->push.bgn = test_push + bgn;
	c->push.cur = test_push + cur;
	c->push.end = test_push + end;
	c->gpfifo.cur = gpfifo_cur;
	c->gpfifo.free = gpfifo_free;
	c->defer_kick = defer_kick != 0;
	test_userd[RING_USERD_GP_PUT_DWORD] = gpfifo_cur;
}

void switch_ring_set_get(uint32_t push_get, uint32_t gpfifo_get)
{
	test_sema[0] = (gpfifo_get << GM20B_RING_PBPTR_BITS) | (push_get & GM20B_RING_PBPTR_MASK);
}

void switch_ring_write_words(uint32_t at, const uint32_t *words, uint32_t count)
{
	for (u32 i = 0; i < count; ++i)
		test_push[at + i] = words[i];
}

uint32_t switch_ring_read_word(uint32_t at)
{
	return test_push[at];
}

void switch_ring_read_state(struct switch_ring_state *out)
{
	struct nvif_chan *c = &test_chan.chan;

	out->push_bgn = (u32)(c->push.bgn - test_push);
	out->push_cur = (u32)(c->push.cur - test_push);
	out->push_end = (u32)(c->push.end - test_push);
	out->push_max = c->push.hw.max;
	out->gpfifo_cur = c->gpfifo.cur;
	out->gpfifo_free = c->gpfifo.free;
	out->gp_put = test_userd[RING_USERD_GP_PUT_DWORD];
	out->defer_kick = c->defer_kick ? 1 : 0;
}

void switch_ring_read_gp_entry(uint32_t slot, struct switch_ring_gp_entry *out)
{
	const size_t base = (size_t)slot * 2u;
	const u32 lo = test_gpfifo[base];
	const u32 hi = test_gpfifo[base + 1u];

	out->addr = ((u64)(hi & 0xffu) << 32) | lo;
	out->dwords = (hi >> 10) & 0x1fffffu;
	out->main = (hi & (1u << 9)) == 0;
	out->no_prefetch = (hi & (1u << 31)) != 0;
}

uint64_t switch_ring_push_va(void)
{
	return RING_PUSH_VA;
}

int switch_ring_room(uint32_t gpfifo_nr, uint32_t push_nr)
{
	return gm20b_ring_room(&test_chan.chan, gpfifo_nr, push_nr);
}

int switch_ring_reserve(uint32_t gpfifo_nr, uint32_t push_nr)
{
	return gm20b_ring_reserve(&test_chan.chan, gpfifo_nr, push_nr);
}

void switch_ring_set_wait_ready(int ret, uint32_t next_push_get, uint32_t next_gpfifo_get)
{
	wait_ready_ret = ret;
	wait_ready_push_get = next_push_get;
	wait_ready_gpfifo_get = next_gpfifo_get;
	wait_ready_calls = 0;
}

uint32_t switch_ring_wait_ready_calls(void)
{
	return wait_ready_calls;
}

int switch_ring_chan_push_wait(uint32_t push_nr)
{
	return chan_push_wait(&test_chan, push_nr);
}

int tgm_chan_wait_ready(struct tgm_chan *chan, u32 gpfifo_nr, u32 push_nr)
{
	(void)chan;
	(void)gpfifo_nr;
	(void)push_nr;
	++wait_ready_calls;
	if (!wait_ready_ret)
		switch_ring_set_get(wait_ready_push_get, wait_ready_gpfifo_get);
	return wait_ready_ret;
}

void *switch_linux_call_alloc(void (*fn)(void *), void *arg)
{
	copy_reset_fn = fn;
	copy_reset_ctx = arg;
	return &copy_reset_fn;
}

bool switch_linux_call_enter(void *work)
{
	(void)work;
	++copy_reset_scheduled;
	return true;
}

void tgm_ctxsw_redo_mark(struct tgm_chan *chan)
{
	(void)chan;
}

enum tgm_ctxsw tgm_kernel_stall_locked(struct tgm_chan *chan, const char *engine, int again,
				       int load, int fatal_ok, u32 *killed)
{
	(void)chan;
	(void)engine;
	(void)again;
	(void)load;
	(void)fatal_ok;
	if (killed)
		*killed = 0;
	return TGM_CTXSW_REDO;
}

int tgm_recover_copy_reset(int chid, void (*mark)(void), uint32_t *status)
{
	(void)chid;
	if (status)
		*status = copy_reset_recover_status;
	if (copy_reset_mid_present) {
		copy_reset_mid_present = 0;
		tgm_copy_reset_presented(copy_reset_mid_present_status);
	}
	if (copy_reset_recover_result && mark)
		mark();
	return copy_reset_recover_result;
}

void switch_copy_reset_fixture_reset(int recover_reset, uint32_t recover_status)
{
	struct TegraGM20BAbiCopyReset in = {TegraGM20BCopyResetDisarm, 0};
	struct TegraGM20BAbiCopyResetReply out = {0};

	tgm_present.chan = &test_chan;
	copy_reset_scheduled = 0;
	copy_reset_recover_result = recover_reset;
	copy_reset_recover_status = recover_status;
	copy_reset_mid_present = 0;
	copy_reset_mid_present_status = 0;
	tgm_copy_reset_call(&in, &out);
}

int switch_copy_reset_call_op(uint32_t op, struct switch_copy_reset_reply *reply)
{
	struct TegraGM20BAbiCopyReset in = {op, 0};
	struct TegraGM20BAbiCopyResetReply out = {0};
	const int ret = tgm_copy_reset_call(&in, &out);

	if (!ret && reply) {
		reply->state = out.state;
		reply->status = out.status;
		reply->engine_status = out.engine_status;
		reply->redone = out.redone;
		reply->killed = out.killed;
		reply->verdict = out.verdict;
	}
	return ret;
}

int switch_copy_reset_armed(void)
{
	return tgm_copy_reset_armed();
}

int switch_copy_reset_take(void)
{
	return tgm_copy_reset_take();
}

void switch_copy_reset_nonstall(void)
{
	tgm_copy_reset_nonstall();
}

void switch_copy_reset_presented(int status)
{
	tgm_copy_reset_presented(status);
}

void switch_copy_reset_redone(void)
{
	tgm_copy_reset_redone();
}

uint32_t switch_copy_reset_work_pending(void)
{
	return copy_reset_scheduled;
}

void switch_copy_reset_run_work(void)
{
	if (!copy_reset_scheduled || !copy_reset_fn)
		return;
	--copy_reset_scheduled;
	copy_reset_fn(copy_reset_ctx);
}

void switch_copy_reset_run_work_with_mid_present(int present_status)
{
	copy_reset_mid_present = 1;
	copy_reset_mid_present_status = present_status;
	switch_copy_reset_run_work();
}
