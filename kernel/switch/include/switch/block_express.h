// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_BLOCK_EXPRESS_H
#define SWITCH_BLOCK_EXPRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_EXPRESS_NODEV         0xffffffffu
#define SWITCH_EXPRESS_MAX_DEVS      16u
#define SWITCH_EXPRESS_DEFAULT_ALIGN 4096u

#define SWITCH_EXPRESS_CAP_READ    (1u << 0)
#define SWITCH_EXPRESS_CAP_WRITE   (1u << 1)
#define SWITCH_EXPRESS_CAP_FUA     (1u << 2)
#define SWITCH_EXPRESS_CAP_PASSIVE (1u << 3)
#define SWITCH_EXPRESS_CAP_UPL     (1u << 4)
#define SWITCH_EXPRESS_CAP_KMEM    (1u << 5)

#define SWITCH_EXPRESS_IO_WRITE   (1u << 0)
#define SWITCH_EXPRESS_IO_FUA     (1u << 1)
#define SWITCH_EXPRESS_IO_PASSIVE (1u << 2)
#define SWITCH_EXPRESS_IO_META    (1u << 3)
#define SWITCH_EXPRESS_IO_PAGEIO  (1u << 4)
#define SWITCH_EXPRESS_IO_STREAM  (1u << 5)
#define SWITCH_EXPRESS_IO_UPL     (1u << 6)

/* Mirror of XNU <sys/buf.h> / <sys/buf_internal.h> bit values, compile-time checked in block_express.c. */
#define SWITCH_B_READ              0x00000001u
#define SWITCH_B_PHYS              0x00000020u
#define SWITCH_B_PAGEIO            0x00000080u
#define SWITCH_B_META              0x00000100u
#define SWITCH_B_RAW               0x00000200u
#define SWITCH_B_FUA               0x00000400u
#define SWITCH_B_PASSIVE           0x00000800u
#define SWITCH_B_IOSTREAMING       0x00001000u
#define SWITCH_B_ENCRYPTED_IO      0x00004000u
#define SWITCH_B_DONE              0x00020000u
#define SWITCH_B_INVAL             0x00040000u
#define SWITCH_B_ERROR             0x00080000u
#define SWITCH_BA_RAW_ENCRYPTED_IO 0x00000001ULL

#define SWITCH_EXPRESS_FORBIDDEN_BFLAGS \
    (SWITCH_B_RAW | SWITCH_B_ENCRYPTED_IO | SWITCH_B_DONE | SWITCH_B_INVAL | SWITCH_B_ERROR)

struct switch_block_express_io {
    void *bp;
    uint64_t lba;        /* device sector index: part_start_sector + scaled b_blkno */
    uint32_t sectors;    /* transfer length in sector_size units */
    uint32_t bytes;      /* transfer length in bytes */
    void *upl;           /* non-NULL when SWITCH_EXPRESS_IO_UPL is set */
    void *upl_pages;     /* upl_page_info_t * for non-vector, non-device UPL */
    uint32_t upl_offset; /* byte offset into UPL */
    uintptr_t datap;     /* wired kernel VA when !SWITCH_EXPRESS_IO_UPL */
    uint32_t flags;      /* SWITCH_EXPRESS_IO_* */
    uint8_t tier;        /* I/O tier 0..3 */
    uint8_t reserved[3];
};

/* Returns true when accepted (driver must call switch_block_express_complete), or false to fall back to d_strategy. */
typedef bool (*switch_block_express_fn)(void *ctx, const struct switch_block_express_io *io);

struct switch_block_express_config {
    uint32_t dev;
    uint32_t block_size;        /* initial b_blkno unit in bytes (power of 2, >= sector_size) */
    uint32_t sector_size;       /* backing device sector size in bytes (power of 2, >= 512) */
    uint32_t min_bytes;         /* minimum express transfer size in bytes (0 -> align_bytes) */
    uint32_t align_bytes;       /* required byte alignment for offset/size/memory (0 -> 4096) */
    uint32_t max_read_sectors;  /* maximum read length in sector_size units */
    uint32_t max_write_sectors; /* maximum write length in sector_size units */
    uint32_t caps;              /* SWITCH_EXPRESS_CAP_* */
    uint64_t part_start_sector; /* partition start in sector_size units */
    uint64_t part_sectors;      /* partition length in sector_size units */
    switch_block_express_fn fn;
    void *ctx;
};

struct switch_block_express_probe {
    void *bp;
    int64_t blkno;
    int32_t bcount;
    uint32_t b_flags;
    uint64_t ba_flags;
    bool has_cpx;
    void *upl;
    void *upl_pages;
    uint32_t upl_offset;
    uintptr_t datap;
    uint8_t tier;
};

enum switch_block_express_slot_state {
    SWITCH_EXPRESS_SLOT_EMPTY = 0,
    SWITCH_EXPRESS_SLOT_LIVE = 1,
    SWITCH_EXPRESS_SLOT_DRAINING = 2,
};

#define SWITCH_EXPRESS_SLOT_STOPPING 0x80000000u

struct switch_block_express_slot {
    struct switch_block_express_config cfg;
    uint32_t default_block_size;
    uint32_t active_block_size;
    uint32_t active;
    uint32_t state;
};

struct switch_block_express_table {
    struct switch_block_express_slot slots[SWITCH_EXPRESS_MAX_DEVS];
    uint32_t live_count;
    bool disabled;
};

typedef void (*switch_block_express_wake_fn)(struct switch_block_express_slot *slot, void *arg);
typedef void (*switch_block_express_wait_fn)(struct switch_block_express_slot *slot, void *arg);
typedef void (*switch_block_express_stamp_fn)(void *bp, void *arg);

static inline bool switch_block_express_is_pow2(uint32_t v)
{
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline bool switch_block_express_normalize_config(const struct switch_block_express_config *in,
                                                         struct switch_block_express_config *out)
{
    if (in == NULL || out == NULL || in->fn == NULL || in->dev == SWITCH_EXPRESS_NODEV) {
        return false;
    }
    if (in->sector_size < 512u || !switch_block_express_is_pow2(in->sector_size)) {
        return false;
    }
    if (in->block_size < in->sector_size || !switch_block_express_is_pow2(in->block_size)) {
        return false;
    }
    const uint32_t align = in->align_bytes != 0u ? in->align_bytes : SWITCH_EXPRESS_DEFAULT_ALIGN;
    if (align < in->sector_size || !switch_block_express_is_pow2(align)) {
        return false;
    }
    const uint32_t min_bytes = in->min_bytes != 0u ? in->min_bytes : align;
    if (min_bytes < align || (min_bytes & (align - 1u)) != 0u) {
        return false;
    }
    if (in->part_sectors == 0u || in->part_start_sector > UINT64_MAX - in->part_sectors) {
        return false;
    }
    if ((in->caps & (SWITCH_EXPRESS_CAP_READ | SWITCH_EXPRESS_CAP_WRITE)) == 0u) {
        return false;
    }
    if ((in->caps & (SWITCH_EXPRESS_CAP_UPL | SWITCH_EXPRESS_CAP_KMEM)) == 0u) {
        return false;
    }
    if ((in->caps & SWITCH_EXPRESS_CAP_READ) != 0u && in->max_read_sectors == 0u) {
        return false;
    }
    if ((in->caps & SWITCH_EXPRESS_CAP_WRITE) != 0u && in->max_write_sectors == 0u) {
        return false;
    }
    *out = *in;
    out->align_bytes = align;
    out->min_bytes = min_bytes;
    return true;
}

static inline bool switch_block_express_translate(const struct switch_block_express_config *cfg,
                                                  uint32_t active_block_size,
                                                  const struct switch_block_express_probe *probe,
                                                  struct switch_block_express_io *out)
{
    if (cfg == NULL || probe == NULL || out == NULL || probe->bp == NULL) {
        return false;
    }
    if (active_block_size < cfg->sector_size || !switch_block_express_is_pow2(active_block_size)) {
        return false;
    }
    if ((probe->b_flags & SWITCH_EXPRESS_FORBIDDEN_BFLAGS) != 0u ||
        (probe->ba_flags & SWITCH_BA_RAW_ENCRYPTED_IO) != 0u || probe->has_cpx) {
        return false;
    }

    const bool is_read = (probe->b_flags & SWITCH_B_READ) != 0u;
    if (is_read) {
        if ((cfg->caps & SWITCH_EXPRESS_CAP_READ) == 0u) {
            return false;
        }
    } else if ((cfg->caps & SWITCH_EXPRESS_CAP_WRITE) == 0u) {
        return false;
    }

    uint32_t io_flags = is_read ? 0u : SWITCH_EXPRESS_IO_WRITE;
    if ((probe->b_flags & SWITCH_B_FUA) != 0u) {
        if ((cfg->caps & SWITCH_EXPRESS_CAP_FUA) == 0u) {
            return false;
        }
        io_flags |= SWITCH_EXPRESS_IO_FUA;
    }
    if ((probe->b_flags & SWITCH_B_PASSIVE) != 0u) {
        if ((cfg->caps & SWITCH_EXPRESS_CAP_PASSIVE) == 0u) {
            return false;
        }
        io_flags |= SWITCH_EXPRESS_IO_PASSIVE;
    }
    if ((probe->b_flags & SWITCH_B_META) != 0u) {
        io_flags |= SWITCH_EXPRESS_IO_META;
    }
    if ((probe->b_flags & SWITCH_B_PAGEIO) != 0u) {
        io_flags |= SWITCH_EXPRESS_IO_PAGEIO;
    }
    if ((probe->b_flags & SWITCH_B_IOSTREAMING) != 0u) {
        io_flags |= SWITCH_EXPRESS_IO_STREAM;
    }

    const uint32_t align_mask = cfg->align_bytes - 1u;
    if (probe->upl != NULL) {
        if ((cfg->caps & SWITCH_EXPRESS_CAP_UPL) == 0u || probe->upl_pages == NULL ||
            (probe->upl_offset & align_mask) != 0u) {
            return false;
        }
        io_flags |= SWITCH_EXPRESS_IO_UPL;
    } else {
        if ((cfg->caps & SWITCH_EXPRESS_CAP_KMEM) == 0u || (probe->b_flags & SWITCH_B_PHYS) != 0u ||
            probe->datap == 0u || (probe->datap & (uintptr_t)align_mask) != 0u) {
            return false;
        }
    }

    if (probe->bcount <= 0) {
        return false;
    }
    const uint32_t bytes = (uint32_t)probe->bcount;
    if (bytes < cfg->min_bytes || (bytes & align_mask) != 0u || (bytes & (active_block_size - 1u)) != 0u) {
        return false;
    }
    const uint32_t sectors = bytes / cfg->sector_size;
    const uint32_t max_sectors = is_read ? cfg->max_read_sectors : cfg->max_write_sectors;
    if (sectors == 0u || sectors > max_sectors) {
        return false;
    }

    if (probe->blkno < 0) {
        return false;
    }
    const uint64_t scale = (uint64_t)(active_block_size / cfg->sector_size);
    const uint64_t blkno = (uint64_t)probe->blkno;
    if (blkno > UINT64_MAX / scale) {
        return false;
    }
    const uint64_t rel_sector = blkno * scale;
    const uint64_t align_sectors = (uint64_t)(cfg->align_bytes / cfg->sector_size);
    if ((rel_sector & (align_sectors - 1u)) != 0u) {
        return false;
    }
    if (rel_sector >= cfg->part_sectors || (uint64_t)sectors > cfg->part_sectors - rel_sector) {
        return false;
    }

    out->bp = probe->bp;
    out->lba = cfg->part_start_sector + rel_sector;
    out->sectors = sectors;
    out->bytes = bytes;
    out->upl = probe->upl;
    out->upl_pages = probe->upl != NULL ? probe->upl_pages : NULL;
    out->upl_offset = probe->upl != NULL ? probe->upl_offset : 0u;
    out->datap = probe->upl != NULL ? 0u : probe->datap;
    out->flags = io_flags;
    out->tier = probe->tier > 3u ? 3u : probe->tier;
    out->reserved[0] = 0u;
    out->reserved[1] = 0u;
    out->reserved[2] = 0u;
    return true;
}

static inline void switch_block_express_table_init(struct switch_block_express_table *table, bool disabled)
{
    for (uint32_t i = 0u; i < SWITCH_EXPRESS_MAX_DEVS; ++i) {
        table->slots[i].default_block_size = 0u;
        __atomic_store_n(&table->slots[i].active_block_size, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&table->slots[i].active, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&table->slots[i].state, (uint32_t)SWITCH_EXPRESS_SLOT_EMPTY, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&table->live_count, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&table->disabled, disabled, __ATOMIC_RELEASE);
}

static inline void switch_block_express_slot_leave(struct switch_block_express_slot *slot,
                                                   switch_block_express_wake_fn wake, void *arg)
{
    const uint32_t prev = __atomic_fetch_sub(&slot->active, 1u, __ATOMIC_RELEASE);
    const uint32_t after = prev - 1u;
    if ((after & ~SWITCH_EXPRESS_SLOT_STOPPING) == 0u && (after & SWITCH_EXPRESS_SLOT_STOPPING) != 0u && wake != NULL) {
        wake(slot, arg);
    }
}

static inline bool switch_block_express_table_register_locked(struct switch_block_express_table *table,
                                                              const struct switch_block_express_config *cfg)
{
    struct switch_block_express_config norm;
    if (!switch_block_express_normalize_config(cfg, &norm)) {
        return false;
    }
    uint32_t free_idx = SWITCH_EXPRESS_MAX_DEVS;
    for (uint32_t i = 0u; i < SWITCH_EXPRESS_MAX_DEVS; ++i) {
        const uint32_t state = __atomic_load_n(&table->slots[i].state, __ATOMIC_RELAXED);
        if (state == (uint32_t)SWITCH_EXPRESS_SLOT_LIVE && table->slots[i].cfg.dev == norm.dev) {
            return false;
        }
        if (state == (uint32_t)SWITCH_EXPRESS_SLOT_EMPTY && free_idx == SWITCH_EXPRESS_MAX_DEVS) {
            free_idx = i;
        }
    }
    if (free_idx == SWITCH_EXPRESS_MAX_DEVS) {
        return false;
    }
    struct switch_block_express_slot *slot = &table->slots[free_idx];
    slot->cfg = norm;
    slot->default_block_size = norm.block_size;
    __atomic_store_n(&slot->active_block_size, norm.block_size, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->active, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->state, (uint32_t)SWITCH_EXPRESS_SLOT_LIVE, __ATOMIC_RELEASE);
    (void)__atomic_fetch_add(&table->live_count, 1u, __ATOMIC_RELEASE);
    return true;
}

static inline bool switch_block_express_table_unregister_locked(struct switch_block_express_table *table, uint32_t dev,
                                                                switch_block_express_wait_fn wait, void *arg)
{
    struct switch_block_express_slot *slot = NULL;
    for (uint32_t i = 0u; i < SWITCH_EXPRESS_MAX_DEVS; ++i) {
        if (__atomic_load_n(&table->slots[i].state, __ATOMIC_RELAXED) == (uint32_t)SWITCH_EXPRESS_SLOT_LIVE &&
            table->slots[i].cfg.dev == dev) {
            slot = &table->slots[i];
            break;
        }
    }
    if (slot == NULL) {
        return false;
    }
    __atomic_store_n(&slot->state, (uint32_t)SWITCH_EXPRESS_SLOT_DRAINING, __ATOMIC_SEQ_CST);
    (void)__atomic_fetch_sub(&table->live_count, 1u, __ATOMIC_RELEASE);
    const uint32_t prev = __atomic_fetch_or(&slot->active, SWITCH_EXPRESS_SLOT_STOPPING, __ATOMIC_SEQ_CST);
    if ((prev & ~SWITCH_EXPRESS_SLOT_STOPPING) != 0u && wait != NULL) {
        wait(slot, arg);
    }
    slot->cfg.fn = NULL;
    slot->cfg.ctx = NULL;
    slot->cfg.dev = SWITCH_EXPRESS_NODEV;
    slot->default_block_size = 0u;
    __atomic_store_n(&slot->active_block_size, 0u, __ATOMIC_RELAXED);
    __atomic_and_fetch(&slot->active, ~SWITCH_EXPRESS_SLOT_STOPPING, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->state, (uint32_t)SWITCH_EXPRESS_SLOT_EMPTY, __ATOMIC_RELEASE);
    return true;
}

static inline void switch_block_express_table_set_blocksize_locked(struct switch_block_express_table *table,
                                                                   uint32_t dev, uint32_t block_size)
{
    for (uint32_t i = 0u; i < SWITCH_EXPRESS_MAX_DEVS; ++i) {
        struct switch_block_express_slot *slot = &table->slots[i];
        if (__atomic_load_n(&slot->state, __ATOMIC_RELAXED) == (uint32_t)SWITCH_EXPRESS_SLOT_LIVE &&
            slot->cfg.dev == dev) {
            const uint32_t valid =
                (block_size >= slot->cfg.sector_size && switch_block_express_is_pow2(block_size)) ? block_size : 0u;
            __atomic_store_n(&slot->active_block_size, valid, __ATOMIC_RELEASE);
            return;
        }
    }
}

static inline void switch_block_express_table_reset_blocksize_locked(struct switch_block_express_table *table,
                                                                     uint32_t dev)
{
    for (uint32_t i = 0u; i < SWITCH_EXPRESS_MAX_DEVS; ++i) {
        struct switch_block_express_slot *slot = &table->slots[i];
        if (__atomic_load_n(&slot->state, __ATOMIC_RELAXED) == (uint32_t)SWITCH_EXPRESS_SLOT_LIVE &&
            slot->cfg.dev == dev) {
            __atomic_store_n(&slot->active_block_size, slot->default_block_size, __ATOMIC_RELEASE);
            return;
        }
    }
}

/* Lock-free hot-path dispatch against `table`. Calls `stamp` immediately before `fn` so inline completion cannot UAF. */
static inline bool switch_block_express_table_dispatch(struct switch_block_express_table *table, uint32_t dev,
                                                       const struct switch_block_express_probe *probe,
                                                       switch_block_express_stamp_fn stamp, void *stamp_arg,
                                                       switch_block_express_wake_fn wake, void *wake_arg)
{
    if (__atomic_load_n(&table->disabled, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&table->live_count, __ATOMIC_RELAXED) == 0u || dev == SWITCH_EXPRESS_NODEV) {
        return false;
    }
    for (uint32_t i = 0u; i < SWITCH_EXPRESS_MAX_DEVS; ++i) {
        struct switch_block_express_slot *slot = &table->slots[i];
        if (__atomic_load_n(&slot->state, __ATOMIC_ACQUIRE) != (uint32_t)SWITCH_EXPRESS_SLOT_LIVE) {
            continue;
        }
        if (slot->cfg.dev != dev) {
            continue;
        }
        (void)__atomic_fetch_add(&slot->active, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&slot->state, __ATOMIC_SEQ_CST) != (uint32_t)SWITCH_EXPRESS_SLOT_LIVE ||
            slot->cfg.dev != dev) {
            switch_block_express_slot_leave(slot, wake, wake_arg);
            continue;
        }
        const uint32_t blksize = __atomic_load_n(&slot->active_block_size, __ATOMIC_ACQUIRE);
        struct switch_block_express_io io;
        bool accepted = false;
        if (switch_block_express_translate(&slot->cfg, blksize, probe, &io)) {
            if (stamp != NULL) {
                stamp(probe->bp, stamp_arg);
            }
            accepted = slot->cfg.fn(slot->cfg.ctx, &io);
        }
        switch_block_express_slot_leave(slot, wake, wake_arg);
        return accepted;
    }
    return false;
}

#ifdef KERNEL
struct buf;

bool switch_block_express_register(const struct switch_block_express_config *cfg);
bool switch_block_express_unregister(uint32_t dev);
void switch_block_express_set_blocksize(uint32_t dev, uint32_t block_size);
void switch_block_express_reset_blocksize(uint32_t dev);
bool switch_block_express_strategy(uint32_t dev, struct buf *bp);
void switch_block_express_complete(void *bp, int error, uint32_t actual_bytes);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_BLOCK_EXPRESS_H */
