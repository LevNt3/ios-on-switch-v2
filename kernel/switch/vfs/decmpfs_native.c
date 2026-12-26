// SPDX-License-Identifier: GPL-2.0-only
#include <switch/decmpfs_native.h>

#ifdef KERNEL
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/section_keywords.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include <sys/decmpfs.h>
#include <sys/uio_internal.h>
#include <sys/vnode_internal.h>
#include <sys/xattr.h>
#endif

#include "decmpfs_rsrc.h"

#define SWITCH_DECMPFS_WORKERS        3u
#define SWITCH_DECMPFS_MAX_BATCHES    4u
#define SWITCH_DECMPFS_COALESCE_MAX   (528u * 1024u)
#define SWITCH_DECMPFS_MAX_STACK_VECS 8

int switch_decmpfs_decompress_chunk(uint32_t compression_type, const uint8_t *src, size_t src_len, uint8_t *dst,
                                    size_t expected_len, const struct switch_decmpfs_codecs *codecs)
{
    if (expected_len == 0u) {
        return 0;
    }
    if (src == NULL || dst == NULL || src_len == 0u) {
        return EINVAL;
    }
    if (switch_decmpfs_is_raw_prefix(compression_type, src[0])) {
        if (src_len - 1u != expected_len) {
            return EINVAL;
        }
        memcpy(dst, src + 1u, expected_len);
        SWITCH_DECMPFS_STAT_INC(g_decmpfs_chunks_raw);
        return 0;
    }
    struct switch_decmpfs_slot *slot = switch_decmpfs_slot_acquire();
    if (slot == NULL) {
        return ENOMEM;
    }
    int err = switch_decmpfs_decode_with_slot(slot, compression_type, src, src_len, dst, expected_len, codecs);
    switch_decmpfs_slot_release(slot);
    return err;
}

int switch_decmpfs_decompress_xattr(const struct switch_decmpfs_xattr_req *req, uint64_t *bytes_read)
{
    if (req == NULL || bytes_read == NULL || req->nvec < 0 || (req->nvec > 0 && req->vec == NULL)) {
        return EINVAL;
    }
    *bytes_read = 0ULL;
    int err =
        switch_decmpfs_validate_xattr(req->compression_type, req->uncompressed_size, req->payload, req->payload_len);
    if (err != 0) {
        return err;
    }
    size_t want = switch_decmpfs_clamp_want(req->uncompressed_size, req->offset, req->size, req->vec, req->nvec);
    if (want == 0u) {
        return 0;
    }
    if (switch_decmpfs_is_raw_prefix(req->compression_type, req->payload[0])) {
        err = switch_decmpfs_scatter_vecs(req->vec, req->nvec, 0u, req->payload + 1u + (size_t)req->offset, want);
        if (err == 0) {
            *bytes_read = (uint64_t)want;
            SWITCH_DECMPFS_STAT_INC(g_decmpfs_chunks_raw);
        }
        return err;
    }
    struct switch_decmpfs_slot *slot = switch_decmpfs_slot_acquire();
    if (slot == NULL) {
        return ENOMEM;
    }
    uint8_t *direct = (req->offset == 0ULL && (uint64_t)want == req->uncompressed_size)
                          ? switch_decmpfs_direct_vec_ptr(req->vec, req->nvec, 0u, want)
                          : NULL;
    err = direct != NULL ? switch_decmpfs_decode_with_slot(slot, req->compression_type, req->payload, req->payload_len,
                                                           direct, want, req->codecs)
                         : switch_decmpfs_xattr_decode_staged(slot, req, want);
    switch_decmpfs_slot_release(slot);
    if (err == 0) {
        *bytes_read = (uint64_t)want;
    }
    return err;
}

int switch_decmpfs_parse_rsrc_header_io(uint32_t compression_type, uint64_t uncompressed_size, uint64_t rsrc_size,
                                        switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx,
                                        struct switch_decmpfs_rsrc_header *out_hdr)
{
    return switch_decmpfs_parse_rsrc_hdr_impl(compression_type, uncompressed_size, rsrc_size, read_fn, read_ctx,
                                              out_hdr);
}

int switch_decmpfs_read_rsrc_chunks_io(const struct switch_decmpfs_rsrc_header *hdr,
                                       switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx, uint32_t first_chunk,
                                       uint32_t chunk_count, struct switch_decmpfs_chunk_desc *out_chunks)
{
    return switch_decmpfs_read_rsrc_chunks_impl(hdr, read_fn, read_ctx, first_chunk, chunk_count, out_chunks);
}

int switch_decmpfs_parse_rsrc_table(const struct switch_decmpfs_rsrc_view *view, uint32_t first_chunk,
                                    uint32_t chunk_count, struct switch_decmpfs_chunk_desc *out_chunks,
                                    uint32_t *out_total_chunks)
{
    if (view == NULL) {
        return EINVAL;
    }
    struct switch_decmpfs_rsrc_header hdr;
    int err = switch_decmpfs_parse_rsrc_hdr_impl(view->compression_type, view->uncompressed_size, view->size,
                                                 switch_decmpfs_mem_read, (void *)(uintptr_t)view, &hdr);
    if (err != 0) {
        return err;
    }
    if (out_total_chunks != NULL) {
        *out_total_chunks = hdr.num_chunks;
    }
    return switch_decmpfs_read_rsrc_chunks_impl(&hdr, switch_decmpfs_mem_read, (void *)(uintptr_t)view, first_chunk,
                                                chunk_count, out_chunks);
}

#ifdef KERNEL
struct switch_decmpfs_batch {
    const struct switch_decmpfs_chunk_task *tasks;
    const struct switch_decmpfs_codecs *codecs;
    uint32_t count;
    uint32_t next_idx;
    uint32_t active_workers;
    int error;
    bool busy;
    bool closing;
    int done_event;
};

static LCK_GRP_DECLARE(g_decmpfs_lck_grp, "switch-decmpfs");
static LCK_MTX_DECLARE(g_worker_lock, &g_decmpfs_lck_grp);
static struct switch_decmpfs_batch g_batches[SWITCH_DECMPFS_MAX_BATCHES];
static uint32_t g_workers_ready;
static int g_worker_event;

static void switch_decmpfs_batch_record_err(int *dst, int err)
{
    int exp = 0;
    (void)__atomic_compare_exchange_n(dst, &exp, err, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static void switch_decmpfs_run_batch_work(struct switch_decmpfs_batch *b)
{
    struct switch_decmpfs_slot *slot = switch_decmpfs_slot_acquire();
    if (slot == NULL) {
        switch_decmpfs_batch_record_err(&b->error, ENOMEM);
        return;
    }
    while (__atomic_load_n(&b->error, __ATOMIC_ACQUIRE) == 0) {
        uint32_t idx = __atomic_fetch_add(&b->next_idx, 1u, __ATOMIC_RELAXED);
        if (idx >= b->count) {
            break;
        }
        int err = switch_decmpfs_run_one_task(slot, &b->tasks[idx], b->codecs);
        if (err != 0) {
            switch_decmpfs_batch_record_err(&b->error, err);
            break;
        }
    }
    switch_decmpfs_slot_release(slot);
}

static struct switch_decmpfs_batch *switch_decmpfs_pick_batch_locked(uint32_t *rr)
{
    for (uint32_t n = 0u; n < SWITCH_DECMPFS_MAX_BATCHES; n++) {
        uint32_t idx = (*rr + n) % SWITCH_DECMPFS_MAX_BATCHES;
        struct switch_decmpfs_batch *b = &g_batches[idx];
        if (b->busy && !b->closing && __atomic_load_n(&b->error, __ATOMIC_ACQUIRE) == 0 &&
            __atomic_load_n(&b->next_idx, __ATOMIC_RELAXED) < b->count) {
            *rr = (idx + 1u) % SWITCH_DECMPFS_MAX_BATCHES;
            return b;
        }
    }
    return NULL;
}

__attribute__((noreturn)) static void switch_decmpfs_worker_loop(void *param __unused, wait_result_t w __unused)
{
    uint32_t rr = 0u;
    for (;;) {
        lck_mtx_lock(&g_worker_lock);
        struct switch_decmpfs_batch *b = NULL;
        while ((b = switch_decmpfs_pick_batch_locked(&rr)) == NULL) {
            lck_mtx_sleep(&g_worker_lock, LCK_SLEEP_DEFAULT, (event_t)&g_worker_event, THREAD_UNINT);
        }
        b->active_workers++;
        lck_mtx_unlock(&g_worker_lock);

        switch_decmpfs_run_batch_work(b);

        lck_mtx_lock(&g_worker_lock);
        if (--b->active_workers == 0u) {
            thread_wakeup((event_t)&b->done_event);
        }
        lck_mtx_unlock(&g_worker_lock);
    }
}

static bool switch_decmpfs_try_parallel_batch(const struct switch_decmpfs_chunk_task *tasks, uint32_t count,
                                              const struct switch_decmpfs_codecs *codecs, int *out_err)
{
    if (count < 2u || __atomic_load_n(&g_workers_ready, __ATOMIC_ACQUIRE) == 0u) {
        return false;
    }
    lck_mtx_lock(&g_worker_lock);
    struct switch_decmpfs_batch *b = NULL;
    for (uint32_t i = 0u; i < SWITCH_DECMPFS_MAX_BATCHES; i++) {
        if (!g_batches[i].busy) {
            b = &g_batches[i];
            break;
        }
    }
    if (b == NULL) {
        lck_mtx_unlock(&g_worker_lock);
        return false;
    }
    b->tasks = tasks;
    b->codecs = codecs;
    b->count = count;
    b->next_idx = 0u;
    b->active_workers = 0u;
    b->error = 0;
    b->closing = false;
    b->busy = true;
    thread_wakeup((event_t)&g_worker_event);
    lck_mtx_unlock(&g_worker_lock);

    SWITCH_DECMPFS_STAT_INC(g_decmpfs_parallel_batches);
    switch_decmpfs_run_batch_work(b);

    lck_mtx_lock(&g_worker_lock);
    b->closing = true;
    while (b->active_workers > 0u) {
        lck_mtx_sleep(&g_worker_lock, LCK_SLEEP_DEFAULT, (event_t)&b->done_event, THREAD_UNINT);
    }
    *out_err = b->error;
    b->tasks = NULL;
    b->codecs = NULL;
    b->closing = false;
    b->busy = false;
    lck_mtx_unlock(&g_worker_lock);
    return true;
}
#endif

int switch_decmpfs_decode_chunks(const struct switch_decmpfs_chunk_task *tasks, uint32_t count,
                                 const struct switch_decmpfs_codecs *codecs)
{
    if (count == 0u || tasks == NULL) {
        return count == 0u ? 0 : EINVAL;
    }
#ifdef KERNEL
    int par_err = 0;
    if (switch_decmpfs_try_parallel_batch(tasks, count, codecs, &par_err)) {
        return par_err;
    }
#endif
    struct switch_decmpfs_slot *slot = switch_decmpfs_slot_acquire();
    if (slot == NULL) {
        return ENOMEM;
    }
    int err = 0;
    for (uint32_t i = 0u; i < count && err == 0; i++) {
        err = switch_decmpfs_run_one_task(slot, &tasks[i], codecs);
    }
    switch_decmpfs_slot_release(slot);
    return err;
}

static int switch_decmpfs_fetch_batch(const struct switch_decmpfs_rsrc_req *req, size_t want, uint32_t first_chunk,
                                      uint32_t count, const struct switch_decmpfs_chunk_desc *descs)
{
    uint64_t lo_min = 0ULL;
    uint64_t span = 0ULL;
    if (!switch_decmpfs_batch_coalesce_span(descs, count, SWITCH_DECMPFS_COALESCE_MAX, &lo_min, &span)) {
        return switch_decmpfs_fetch_batch_serial(req, want, first_chunk, count, descs);
    }
    uint8_t *comp_buf = (uint8_t *)switch_decmpfs_alloc((size_t)span);
    if (comp_buf == NULL) {
        return ENOMEM;
    }
    int err = switch_decmpfs_read_exact(req->read_fn, req->read_ctx, lo_min, comp_buf, (size_t)span);
    if (err == 0) {
        struct switch_decmpfs_chunk_task tasks[SWITCH_DECMPFS_BATCH_CHUNKS];
        for (uint32_t i = 0u; i < count; i++) {
            switch_decmpfs_fill_task(&tasks[i], req, want, first_chunk + i, &descs[i],
                                     comp_buf + (size_t)(descs[i].rsrc_offset - lo_min));
        }
        err = switch_decmpfs_decode_chunks(tasks, count, req->codecs);
    }
    switch_decmpfs_free(comp_buf, (size_t)span);
    return err;
}

int switch_decmpfs_fetch_rsrc(const struct switch_decmpfs_rsrc_req *req, uint64_t *bytes_read)
{
    if (req == NULL || bytes_read == NULL || req->read_fn == NULL || req->nvec < 0 ||
        (req->nvec > 0 && req->vec == NULL)) {
        return EINVAL;
    }
    *bytes_read = 0ULL;
    size_t want = switch_decmpfs_clamp_want(req->uncompressed_size, req->offset, req->size, req->vec, req->nvec);
    if (want == 0u) {
        return 0;
    }
    struct switch_decmpfs_rsrc_header hdr;
    int err = switch_decmpfs_parse_rsrc_hdr_impl(req->compression_type, req->uncompressed_size, req->rsrc_size,
                                                 req->read_fn, req->read_ctx, &hdr);
    if (err != 0) {
        return err;
    }
    uint32_t cur = (uint32_t)(req->offset >> SWITCH_DECMPFS_CHUNK_SHIFT);
    uint32_t last = (uint32_t)((req->offset + (uint64_t)want - 1ULL) >> SWITCH_DECMPFS_CHUNK_SHIFT);
    while (cur <= last) {
        uint32_t n = last - cur + 1u;
        n = n > SWITCH_DECMPFS_BATCH_CHUNKS ? SWITCH_DECMPFS_BATCH_CHUNKS : n;
        struct switch_decmpfs_chunk_desc descs[SWITCH_DECMPFS_BATCH_CHUNKS];
        err = switch_decmpfs_read_rsrc_chunks_impl(&hdr, req->read_fn, req->read_ctx, cur, n, descs);
        if (err == 0) {
            err = switch_decmpfs_fetch_batch(req, want, cur, n, descs);
        }
        if (err != 0) {
            return err;
        }
        cur += n;
    }
    *bytes_read = (uint64_t)want;
    return 0;
}

#if defined(KERNEL) && (!defined(FS_COMPRESSION) || FS_COMPRESSION)
struct switch_decmpfs_vn_ctx {
    vnode_t vp;
    vfs_context_t ctx;
};

static int switch_decmpfs_vn_rsrc_read(void *ctx, uint64_t offset, void *dst, size_t len, size_t *out_read)
{
    struct switch_decmpfs_vn_ctx *vctx = (struct switch_decmpfs_vn_ctx *)ctx;
    if (offset > (uint64_t)INT64_MAX) {
        *out_read = 0u;
        return EINVAL;
    }
    UIO_STACKBUF(uio_buf, 1);
    uio_t uio = uio_createwithbuffer(1, (off_t)offset, UIO_SYSSPACE, UIO_READ, &uio_buf[0], sizeof(uio_buf));
    if (uio_addiov(uio, CAST_USER_ADDR_T(dst), len) != 0) {
        *out_read = 0u;
        return EINVAL;
    }
    size_t got = len;
    int err =
        vn_getxattr(vctx->vp, XATTR_RESOURCEFORK_NAME, uio, &got, XATTR_NOSECURITY | XATTR_SHOWCOMPRESSION, vctx->ctx);
    *out_read = err == 0 ? got : 0u;
    return err;
}

static int switch_decmpfs_kern_validate(vnode_t vp, vfs_context_t ctx, decmpfs_header *hdr)
{
    if (hdr == NULL || hdr->attr_size < sizeof(decmpfs_disk_header)) {
        return EINVAL;
    }
    if (switch_decmpfs_is_xattr_type(hdr->compression_type)) {
        return switch_decmpfs_validate_xattr(hdr->compression_type, hdr->uncompressed_size, hdr->attr_bytes,
                                             (size_t)hdr->attr_size - sizeof(decmpfs_disk_header));
    }
    if (!switch_decmpfs_is_rsrc_type(hdr->compression_type)) {
        return ENOTSUP;
    }
    if (hdr->uncompressed_size == 0ULL) {
        return 0;
    }
    size_t rsrc_size = 0u;
    int err = vn_getxattr(vp, XATTR_RESOURCEFORK_NAME, NULL, &rsrc_size, XATTR_NOSECURITY | XATTR_SHOWCOMPRESSION, ctx);
    if (err != 0) {
        return err;
    }
    struct switch_decmpfs_vn_ctx vctx = {vp, ctx};
    struct switch_decmpfs_rsrc_header rhdr;
    return switch_decmpfs_parse_rsrc_hdr_impl(hdr->compression_type, hdr->uncompressed_size, (uint64_t)rsrc_size,
                                              switch_decmpfs_vn_rsrc_read, &vctx, &rhdr);
}

static void switch_decmpfs_kern_adjust_fetch(__unused vnode_t vp, __unused vfs_context_t ctx, decmpfs_header *hdr,
                                             off_t *offset, user_ssize_t *size)
{
    if (hdr == NULL || offset == NULL || size == NULL) {
        return;
    }
    int64_t off64 = (int64_t)*offset;
    int64_t sz64 = (int64_t)*size;
    switch_decmpfs_adjust_range(hdr->compression_type, hdr->uncompressed_size, &off64, &sz64);
    *offset = (off_t)off64;
    *size = (user_ssize_t)sz64;
}

static int switch_decmpfs_kern_dispatch(vnode_t vp, vfs_context_t ctx, decmpfs_header *hdr, off_t offset,
                                        user_ssize_t size, const struct switch_decmpfs_iovec *iov, int nvec,
                                        uint64_t *bytes_read)
{
    if (switch_decmpfs_is_xattr_type(hdr->compression_type)) {
        struct switch_decmpfs_xattr_req req = {hdr->compression_type,
                                               hdr->uncompressed_size,
                                               hdr->attr_bytes,
                                               (size_t)hdr->attr_size - sizeof(decmpfs_disk_header),
                                               (uint64_t)offset,
                                               (size_t)size,
                                               iov,
                                               nvec,
                                               NULL};
        return switch_decmpfs_decompress_xattr(&req, bytes_read);
    }
    if (!switch_decmpfs_is_rsrc_type(hdr->compression_type)) {
        return ENOTSUP;
    }
    if (hdr->uncompressed_size == 0ULL || size == 0 || (uint64_t)offset >= hdr->uncompressed_size) {
        *bytes_read = 0ULL;
        return 0;
    }
    size_t rsrc_size = 0u;
    int err = vn_getxattr(vp, XATTR_RESOURCEFORK_NAME, NULL, &rsrc_size, XATTR_NOSECURITY | XATTR_SHOWCOMPRESSION, ctx);
    if (err != 0) {
        return err;
    }
    struct switch_decmpfs_vn_ctx vctx = {vp, ctx};
    struct switch_decmpfs_rsrc_req req = {hdr->compression_type,
                                          hdr->uncompressed_size,
                                          (uint64_t)rsrc_size,
                                          switch_decmpfs_vn_rsrc_read,
                                          &vctx,
                                          (uint64_t)offset,
                                          (size_t)size,
                                          iov,
                                          nvec,
                                          NULL};
    return switch_decmpfs_fetch_rsrc(&req, bytes_read);
}

static int switch_decmpfs_kern_fetch(vnode_t vp, vfs_context_t ctx, decmpfs_header *hdr, off_t offset,
                                     user_ssize_t size, int nvec, decmpfs_vector *vec, uint64_t *bytes_read)
{
    if (hdr == NULL || bytes_read == NULL || offset < 0 || size < 0 || nvec < 0 || (nvec > 0 && vec == NULL) ||
        hdr->attr_size < sizeof(decmpfs_disk_header)) {
        return EINVAL;
    }
    struct switch_decmpfs_iovec stack_iov[SWITCH_DECMPFS_MAX_STACK_VECS];
    struct switch_decmpfs_iovec *iov = stack_iov;
    size_t iov_bytes = 0u;
    if (nvec > SWITCH_DECMPFS_MAX_STACK_VECS) {
        iov_bytes = (size_t)nvec * sizeof(*iov);
        iov = (struct switch_decmpfs_iovec *)switch_decmpfs_alloc(iov_bytes);
        if (iov == NULL) {
            return ENOMEM;
        }
    }
    int err = 0;
    for (int i = 0; i < nvec; i++) {
        if (vec[i].size < 0) {
            err = EINVAL;
            break;
        }
        iov[i] = (struct switch_decmpfs_iovec){(uint8_t *)vec[i].buf, (size_t)vec[i].size};
    }
    if (err == 0) {
        err = switch_decmpfs_kern_dispatch(vp, ctx, hdr, offset, size, iov, nvec, bytes_read);
    }
    if (iov != stack_iov) {
        switch_decmpfs_free(iov, iov_bytes);
    }
    return err;
}

static int switch_decmpfs_kern_free_rsrc(vnode_t vp, vfs_context_t ctx, __unused decmpfs_header *hdr)
{
    int err = vn_removexattr(vp, XATTR_RESOURCEFORK_NAME, XATTR_NOSECURITY, ctx);
    return (err == ENOATTR || err == ENOENT) ? 0 : err;
}

SECURITY_READ_ONLY_EARLY(static decmpfs_registration)
switch_decmpfs_xattr_reg = {DECMPFS_REGISTRATION_VERSION,
                            switch_decmpfs_kern_validate,
                            switch_decmpfs_kern_adjust_fetch,
                            switch_decmpfs_kern_fetch,
                            NULL,
                            NULL};

SECURITY_READ_ONLY_EARLY(static decmpfs_registration)
switch_decmpfs_rsrc_reg = {DECMPFS_REGISTRATION_VERSION,     switch_decmpfs_kern_validate,
                           switch_decmpfs_kern_adjust_fetch, switch_decmpfs_kern_fetch,
                           switch_decmpfs_kern_free_rsrc,    NULL};

bool switch_decmpfs_is_native_reg(const void *reg)
{
    return reg == &switch_decmpfs_xattr_reg || reg == &switch_decmpfs_rsrc_reg;
}

void switch_decmpfs_init(void)
{
    int disable = 0;
    if (PE_parse_boot_argn("switch-no-native-decmpfs", &disable, sizeof(disable)) && disable != 0) {
        os_log(OS_LOG_DEFAULT, "SwitchDecmpfs: disabled by boot-arg");
        return;
    }
    uint32_t spawned = 0u;
    for (uint32_t i = 0u; i < SWITCH_DECMPFS_WORKERS; i++) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(switch_decmpfs_worker_loop, NULL, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
            spawned++;
        }
    }
    __atomic_store_n(&g_workers_ready, spawned, __ATOMIC_RELEASE);

    static const uint32_t k_types[] = {
        SWITCH_DECMPFS_TYPE_ZLIB_XATTR,  SWITCH_DECMPFS_TYPE_ZLIB_RSRC,
#if defined(SWITCH_DECMPFS_HAS_LZFSE) && SWITCH_DECMPFS_HAS_LZFSE
        SWITCH_DECMPFS_TYPE_LZVN_XATTR,  SWITCH_DECMPFS_TYPE_LZVN_RSRC,
        SWITCH_DECMPFS_TYPE_LZFSE_XATTR, SWITCH_DECMPFS_TYPE_LZFSE_RSRC,
#endif
    };
    for (size_t i = 0u; i < sizeof(k_types) / sizeof(k_types[0]); i++) {
        const decmpfs_registration *reg =
            switch_decmpfs_is_xattr_type(k_types[i]) ? &switch_decmpfs_xattr_reg : &switch_decmpfs_rsrc_reg;
        (void)register_decmpfs_decompressor(k_types[i], reg);
    }
    os_log(OS_LOG_DEFAULT, "SwitchDecmpfs: registered %zu native types (%u workers, %u batches)",
           sizeof(k_types) / sizeof(k_types[0]), spawned, SWITCH_DECMPFS_MAX_BATCHES);
}
#elif defined(KERNEL)
bool switch_decmpfs_is_native_reg(const void *reg __unused)
{
    return false;
}

void switch_decmpfs_init(void)
{}
#endif
