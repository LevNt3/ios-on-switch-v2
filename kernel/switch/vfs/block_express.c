// SPDX-License-Identifier: GPL-2.0-only
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/buf_internal.h>
#include <sys/time.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <mach/memory_object_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>

#include <switch/block_express.h>

_Static_assert(SWITCH_B_READ == B_READ, "B_READ mismatch");
_Static_assert(SWITCH_B_PHYS == B_PHYS, "B_PHYS mismatch");
_Static_assert(SWITCH_B_PAGEIO == B_PAGEIO, "B_PAGEIO mismatch");
_Static_assert(SWITCH_B_META == B_META, "B_META mismatch");
_Static_assert(SWITCH_B_RAW == B_RAW, "B_RAW mismatch");
_Static_assert(SWITCH_B_FUA == B_FUA, "B_FUA mismatch");
_Static_assert(SWITCH_B_PASSIVE == B_PASSIVE, "B_PASSIVE mismatch");
_Static_assert(SWITCH_B_IOSTREAMING == B_IOSTREAMING, "B_IOSTREAMING mismatch");
_Static_assert(SWITCH_B_ENCRYPTED_IO == B_ENCRYPTED_IO, "B_ENCRYPTED_IO mismatch");
_Static_assert(SWITCH_B_DONE == B_DONE, "B_DONE mismatch");
_Static_assert(SWITCH_B_INVAL == B_INVAL, "B_INVAL mismatch");
_Static_assert(SWITCH_B_ERROR == B_ERROR, "B_ERROR mismatch");
_Static_assert(SWITCH_BA_RAW_ENCRYPTED_IO == BA_RAW_ENCRYPTED_IO, "BA_RAW_ENCRYPTED_IO mismatch");

static LCK_GRP_DECLARE(switch_express_lck_grp, "switch_block_express");
static LCK_MTX_DECLARE(switch_express_lock, &switch_express_lck_grp);

static struct switch_block_express_table switch_express_table;
static uint32_t switch_express_boot_mode; /* 0 = uninit, 1 = enabled, 2 = disabled */

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
uint64_t switch_block_express_hits;
uint64_t switch_block_express_fallbacks;
#endif

static bool switch_block_express_disabled(void)
{
    uint32_t mode = os_atomic_load(&switch_express_boot_mode, relaxed);
    if (__improbable(mode == 0u)) {
        uint32_t disabled = 0u;
        if (PE_state.bootArgs == NULL) {
            return false;
        }
        mode = (PE_parse_boot_argn("switch-no-block-express", &disabled, (int)sizeof(disabled)) && disabled != 0u) ? 2u
                                                                                                                   : 1u;
        os_atomic_store(&switch_express_boot_mode, mode, relaxed);
        if (mode == 2u) {
            __atomic_store_n(&switch_express_table.disabled, true, __ATOMIC_RELEASE);
        }
    }
    return mode == 2u;
}

static void switch_block_express_wake(struct switch_block_express_slot *slot, __unused void *arg)
{
    lck_mtx_lock(&switch_express_lock);
    thread_wakeup((event_t)&slot->active);
    lck_mtx_unlock(&switch_express_lock);
}

static void switch_block_express_wait(struct switch_block_express_slot *slot, __unused void *arg)
{
    while ((__atomic_load_n(&slot->active, __ATOMIC_ACQUIRE) & ~SWITCH_EXPRESS_SLOT_STOPPING) != 0u) {
        (void)lck_mtx_sleep(&switch_express_lock, LCK_SLEEP_DEFAULT, (event_t)&slot->active, THREAD_UNINT);
    }
}

static void switch_block_express_stamp(void *bp_opaque, __unused void *arg)
{
    buf_t bp = (buf_t)bp_opaque;
    microuptime(&bp->b_timestamp_tv);
}

bool switch_block_express_register(const struct switch_block_express_config *cfg)
{
    (void)switch_block_express_disabled();
    lck_mtx_lock(&switch_express_lock);
    const bool ok = switch_block_express_table_register_locked(&switch_express_table, cfg);
    lck_mtx_unlock(&switch_express_lock);
    return ok;
}

bool switch_block_express_unregister(uint32_t dev)
{
    lck_mtx_lock(&switch_express_lock);
    const bool ok =
        switch_block_express_table_unregister_locked(&switch_express_table, dev, switch_block_express_wait, NULL);
    lck_mtx_unlock(&switch_express_lock);
    return ok;
}

void switch_block_express_set_blocksize(uint32_t dev, uint32_t block_size)
{
    if (__atomic_load_n(&switch_express_table.live_count, __ATOMIC_RELAXED) == 0u) {
        return;
    }
    lck_mtx_lock(&switch_express_lock);
    switch_block_express_table_set_blocksize_locked(&switch_express_table, dev, block_size);
    lck_mtx_unlock(&switch_express_lock);
}

void switch_block_express_reset_blocksize(uint32_t dev)
{
    if (__atomic_load_n(&switch_express_table.live_count, __ATOMIC_RELAXED) == 0u) {
        return;
    }
    lck_mtx_lock(&switch_express_lock);
    switch_block_express_table_reset_blocksize_locked(&switch_express_table, dev);
    lck_mtx_unlock(&switch_express_lock);
}

bool switch_block_express_strategy(uint32_t dev, struct buf *bp)
{
    if (__improbable(bp == NULL || switch_block_express_disabled() ||
                     __atomic_load_n(&switch_express_table.live_count, __ATOMIC_RELAXED) == 0u)) {
        return false;
    }

    void *upl = bp->b_upl;
    upl_page_info_t *upl_pages = NULL;
    if (upl != NULL) {
        /* Vector UPLs and device-memory UPLs stay on IOMediaBSDClient's full path. */
        if (bp->b_uploffset < 0 || upl_get_internal_vectorupl((upl_t)upl) != NULL) {
            return false;
        }
        upl_pages = upl_get_internal_page_list((upl_t)upl);
        if (upl_pages == NULL || upl_device_page(upl_pages)) {
            return false;
        }
    }

    struct bufattr *const bap = &bp->b_attr;
    struct switch_block_express_probe probe = {
        .bp = bp,
        .blkno = bp->b_blkno,
        .bcount = bp->b_bcount,
        .b_flags = bp->b_flags,
        .ba_flags = bap->ba_flags,
#if CONFIG_PROTECT
        .has_cpx = bap->ba_cpx != NULL,
#else
        .has_cpx = false,
#endif
        .upl = upl,
        .upl_pages = upl_pages,
        .upl_offset = upl != NULL ? (uint32_t)bp->b_uploffset : 0u,
        .datap = upl != NULL ? 0u : bp->b_datap,
        .tier = (uint8_t)GET_BUFATTR_IO_TIER(bap),
    };

    const bool handled = switch_block_express_table_dispatch(
        &switch_express_table, dev, &probe, switch_block_express_stamp, NULL, switch_block_express_wake, NULL);
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    os_atomic_inc(handled ? &switch_block_express_hits : &switch_block_express_fallbacks, relaxed);
#endif
    return handled;
}

void switch_block_express_complete(void *bp_opaque, int error, uint32_t actual_bytes)
{
    buf_t bp = (buf_t)bp_opaque;
    const uint32_t bcount = bp->b_bcount > 0 ? (uint32_t)bp->b_bcount : 0u;
    if (error != 0) {
        bp->b_error = error;
        bp->b_flags |= B_ERROR;
    } else {
        bp->b_error = 0;
        bp->b_flags &= ~B_ERROR;
    }
    bp->b_resid = actual_bytes <= bcount ? (int)(bcount - actual_bytes) : (int)bcount;
    buf_biodone(bp);
}
