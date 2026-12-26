// SPDX-License-Identifier: GPL-2.0-only
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_map_xnu.h>
#include <libkern/OSAtomic.h>
#include <arm/caches_internal.h>
#include <arm64/proc_reg.h>
#include <switch/a64x.h>
#include <switch/a64x_jit_pool.h>

#include "../../../translate/arm64e/a64x/a64x.h"

#if CONFIG_A64X

extern lck_grp_t a64x_lck_grp;
extern int a64x_copyio_cas(user_addr_t uaddr, uint32_t size, uint64_t expected, uint64_t desired, uint64_t *old);
extern int switch_user_cache_maintenance(user_addr_t va, vm_size_t len, uint32_t op);

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
static uint64_t a64x_jit_stub_patches;
static uint64_t a64x_jit_pool_slabs;
#define A64X_JIT_INC(counter) OSIncrementAtomic64((SInt64 *)&(counter))
SYSCTL_DECL(_kern_a64x);
SYSCTL_QUAD(_kern_a64x, OID_AUTO, jit_stub_patches, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_jit_stub_patches,
            "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, jit_pool_slabs, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_jit_pool_slabs, "");
#else
#define A64X_JIT_INC(counter) ((void)0)
#endif

struct a64x_jit_pool {
    lck_mtx_t lock;
    struct a64x_jit_pool_state st;
};

static struct a64x_jit_pool *a64x_jit_pool_get_or_create(vm_map_t map)
{
    struct a64x_jit_pool *pool = a64x_vm_map_get_jit_pool(map);
    if (pool != NULL) {
        return pool;
    }
    struct a64x_jit_pool *alloc = kalloc_type(struct a64x_jit_pool, Z_WAITOK | Z_ZERO);
    if (alloc == NULL) {
        return NULL;
    }
    lck_mtx_init(&alloc->lock, &a64x_lck_grp, LCK_ATTR_NULL);
    struct a64x_jit_pool *existing = NULL;
    if (!a64x_vm_map_install_jit_pool(map, alloc, &existing)) {
        lck_mtx_destroy(&alloc->lock, &a64x_lck_grp);
        kfree_type(struct a64x_jit_pool, alloc);
        return existing;
    }
    return alloc;
}

void a64x_jit_pool_destroy(vm_map_t map)
{
    if (map == VM_MAP_NULL) {
        return;
    }
    struct a64x_jit_pool *pool = a64x_vm_map_take_jit_pool(map);
    if (pool == NULL) {
        return;
    }
    for (uint32_t i = 0; i < pool->st.nslabs; i++) {
        a64x_vm_map_free_jit_slab_kva((vm_offset_t)pool->st.slabs[i].kva,
                                      (vm_map_size_t)pool->st.slabs[i].cap_words * sizeof(uint32_t));
    }
    lck_mtx_destroy(&pool->lock, &a64x_lck_grp);
    kfree_type(struct a64x_jit_pool, pool);
}

bool a64x_jit_patch_stub(user_addr_t pc, uint32_t w)
{
    if ((pc & 3u) != 0) {
        return false;
    }
    vm_map_t map = current_map();
    if (map == VM_MAP_NULL || map == kernel_map) {
        return false;
    }

    uint32_t stub_buf[A64X_STUB_MAX];
    /* JIT inline caches can repatch surrounding instructions dynamically, so never assume any register is dead. */
    int probe_n = a64x_stub_v(w, (uint64_t)pc, (uint64_t)pc, 0, 0, false, stub_buf, A64X_STUB_MAX);
    if (probe_n <= 0 || probe_n > A64X_STUB_MAX) {
        return false;
    }

    struct a64x_jit_pool *pool = a64x_jit_pool_get_or_create(map);
    if (pool == NULL) {
        return false;
    }

    uint64_t stub_va = 0;
    vm_offset_t kva_stub = 0;
    uint32_t nwords = 0;
    bool need_sync = false;

    lck_mtx_lock(&pool->lock);
    if (a64x_jit_pool_find_dedup(&pool->st, (uint64_t)pc, w, &stub_va, &nwords)) {
        lck_mtx_unlock(&pool->lock);
        goto patch;
    }

    int slab_idx = a64x_jit_pool_find_slab(&pool->st, (uint64_t)pc, (uint32_t)probe_n);
    if (slab_idx < 0) {
        if (pool->st.nslabs >= A64X_JIT_MAX_SLABS || pool->st.allocating) {
            lck_mtx_unlock(&pool->lock);
            return false;
        }
        pool->st.allocating = true;
        lck_mtx_unlock(&pool->lock);

        vm_map_offset_t new_uva = 0;
        vm_offset_t new_kva = 0;
        kern_return_t kr = a64x_vm_map_alloc_jit_slab(map, (vm_map_offset_t)pc, A64X_JIT_SLAB_SIZE, &new_uva, &new_kva);

        lck_mtx_lock(&pool->lock);
        pool->st.allocating = false;
        if (kr != KERN_SUCCESS) {
            lck_mtx_unlock(&pool->lock);
            return false;
        }
        if (!a64x_jit_pool_add_slab(&pool->st, (uint64_t)new_uva, (uintptr_t)new_kva, A64X_JIT_SLAB_WORDS)) {
            lck_mtx_unlock(&pool->lock);
            a64x_vm_map_free_jit_slab_kva(new_kva, A64X_JIT_SLAB_SIZE);
            return false;
        }
        A64X_JIT_INC(a64x_jit_pool_slabs);

        if (a64x_jit_pool_find_dedup(&pool->st, (uint64_t)pc, w, &stub_va, &nwords)) {
            lck_mtx_unlock(&pool->lock);
            goto patch;
        }
        slab_idx = a64x_jit_pool_find_slab(&pool->st, (uint64_t)pc, (uint32_t)probe_n);
        if (slab_idx < 0) {
            lck_mtx_unlock(&pool->lock);
            return false;
        }
    }

    struct a64x_jit_slab *s = &pool->st.slabs[slab_idx];
    uint32_t off_words = s->used_words;
    stub_va = s->uva + (uint64_t)off_words * sizeof(uint32_t);
    int n = a64x_stub_v(w, (uint64_t)pc, stub_va, 0, 0, false, stub_buf, A64X_STUB_MAX);
    if (n <= 0 || n > A64X_STUB_MAX || (uint32_t)n > s->cap_words - off_words ||
        a64x_branch((uint64_t)pc, stub_va) == 0) {
        lck_mtx_unlock(&pool->lock);
        return false;
    }

    uint32_t *dst = (uint32_t *)s->kva + off_words;
    for (int i = 0; i < n; i++) {
        dst[i] = stub_buf[i];
    }
    s->used_words = off_words + (uint32_t)n;
    kva_stub = (vm_offset_t)((uintptr_t)dst);
    nwords = (uint32_t)n;
    need_sync = true;
    lck_mtx_unlock(&pool->lock);

    if (need_sync) {
        flush_dcache(kva_stub, nwords * (unsigned int)sizeof(uint32_t), FALSE);
        if (switch_user_cache_maintenance((user_addr_t)stub_va, (vm_size_t)nwords * sizeof(uint32_t),
                                          SWITCH_UCM_SYNC_I) != 0) {
            return false;
        }
        /* Publish into dedup only after both D-cache and VIPT I-cache are coherent for stub_va. */
        lck_mtx_lock(&pool->lock);
        a64x_jit_pool_record_dedup(&pool->st, (uint64_t)pc, w, stub_va, nwords);
        lck_mtx_unlock(&pool->lock);
    }

patch:;
    uint32_t b_word = a64x_branch((uint64_t)pc, stub_va);
    if (b_word == 0) {
        return false;
    }
    uint64_t old = 0;
    if (a64x_copyio_cas(pc, 2, w, b_word, &old) != 0) {
        return false;
    }
    if (switch_user_cache_maintenance(pc, sizeof(uint32_t), SWITCH_UCM_SYNC_I) != 0) {
        return false;
    }
    if ((uint32_t)old == w) {
        A64X_JIT_INC(a64x_jit_stub_patches);
    }
    return true;
}

#endif /* CONFIG_A64X */
