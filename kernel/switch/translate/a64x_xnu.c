// SPDX-License-Identifier: GPL-2.0-only
/*
 * a64x_xnu.c: load-time translation of arm64e user code for an ARMv8.0 core.
 *
 * Images mapped by the kernel (main executable, dyld) and by dyld through mmap(): the executable segment is re-mapped
 * through an apple_protect pager whose transform is a64x_text_page(); a second mapping right after the image holds
 * the stubs (a64x_stub_page()). Both pagers read pages of the image file: apple_protect_pager_data_request()
 * validates every source page against the image's code signature before the transform runs, and marks the result
 * validated only if the source was. The stubs are generated at load time from the same file; at page-in each text
 * page regenerates its own stubs from the validated words and compares: if they differ, the page keeps its
 * original LSE words (they then reach a64x_emulate_user()).
 *
 * The dyld shared cache: every executable cache mapping goes through a64x_cache_page(), which applies the one-word
 * rewrites, turns dead PAC checks into `b ok`, and overlays the words of the translation plan (stubs placed in those
 * dead checks, see translate/arm64e/tools/a64plan2.c). The plan's SHA-256 comes from /chosen/a64x-plan-sha256 in the device tree.
 *
 * Pointer authentication is the identity everywhere: nothing is signed, every authentication succeeds.
 *
 * Plain arm64 images get the same treatment minus the PAC rewrites, and only if their scan finds something the
 * A57 lacks; images marked as built for this core (__TEXT,__a64x_target) are never touched (see <switch/a64x.h>).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/errno.h>
#include <sys/proc_internal.h>
#include <sys/vnode_internal.h>
#include <sys/ubc_internal.h>
#include <sys/sysctl.h>
#include <sys/fcntl.h>
#include <switch/a64x.h>
#include <switch/a64x_cache.h>
#include <switch/pretranslated.h>
#include <mach-o/loader.h>
#include <mach/mach_vm.h>
#include <mach/exception_types.h>
#include <mach/message.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/page_decrypt.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_protos.h>
#include <vm/vm_protos_internal.h>
#include <vm/vm_sanitize_internal.h>
#include <vm/memory_object_xnu.h>
#include <sys/mman_private.h>
#include <libkern/OSAtomic.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <arm64/proc_reg.h>
#include <mach/arm/thread_status.h>

#include "../../../translate/arm64e/a64x/a64x.h"

#if CONFIG_A64X

#define A64X_PAGE                  4096u
#define A64X_WORDS                 (A64X_PAGE / 4)
#define A64X_READ_CLUSTER          (128u * 1024u)
#define A64X_SINGLE_PASS_MAX_BYTES (32u * 1024u * 1024u)
#define A64X_STUB_INIT_CAP         1024u
#define A64X_BRK_STUB              0xD4200020u /* brk #1: never executed (no branch reaches unused stub words) */

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
/* statistics (sysctl kern.a64x.*) */
static uint64_t a64x_images, a64x_pages, a64x_stub_words, a64x_mismatch, a64x_traps, a64x_traps_unhandled;
static uint64_t a64x_cache_pages, a64x_images_native, a64x_images_marked, a64x_island_words;
static uint64_t a64x_images_installed;
static uint64_t a64x_jit_patches;
static uint64_t a64x_image_cache_hits, a64x_image_cache_misses;
#define A64X_INC(counter)        OSIncrementAtomic64((SInt64 *)&(counter))
#define A64X_ADD(counter, delta) OSAddAtomic64((SInt64)(delta), (SInt64 *)&(counter))
#else
#define A64X_INC(counter)        ((void)0)
#define A64X_ADD(counter, delta) ((void)0)
#endif

LCK_GRP_DECLARE(a64x_lck_grp, "a64x");
static LCK_MTX_DECLARE(a64x_plan_lock, &a64x_lck_grp);
static LCK_MTX_DECLARE(a64x_cache_lock, &a64x_lck_grp);
static struct a64x_cache_table a64x_image_cache;

struct a64x_range {
    uint64_t lo, hi;
};

#define A64X_PATCH_STUB     1u
#define A64X_PATCH_INIT_CAP 256u
#define A64X_WALK_FN_WORDS  16384u
#define A64X_SH_SLOTS       1024u

struct a64x_patch {
    uint16_t word;
    uint16_t flags;
    uint32_t insn;
};

/* Immutable once published to a64x_image_cache; holds no vnode reference so vnode recycling is never pinned. */
struct a64x_image {
    volatile SInt32 refs;
    uint64_t text_off, text_size; /* executable segment, absolute file offsets */
    uint64_t stub_off;            /* file pages behind the stub mapping (contents replaced) */
    int64_t stub_delta;           /* stub mapping VA - executable segment VA */
    uint32_t npages;
    uint32_t *patch_off; /* [npages + 1]: index into patches[] per page */
    struct a64x_patch *patches;
    uint32_t npatch, patchcap;
    uint64_t *page_hash; /* [npages]: 64-bit digest of validated source page */
    uint32_t *stubs;
    uint32_t nstub, stubcap;
    uint32_t nranges;
    uint32_t ranges_cap;
    struct a64x_range *ranges; /* instruction sections, absolute file offsets, sorted and merged */
    uint32_t map_flags;        /* A64X_MAP_NO_PAC for plain arm64 */
    uint64_t changed;          /* words the scan rewrote */
    uint8_t *data;             /* [npages * 128]: 1 bit per word of the segment, set = data in __text */
    size_t mem_bytes;
};

static uint64_t a64x_page_digest(const void *page)
{
    const uint64_t *p = page;
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < A64X_PAGE / 8; i++) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

/* Per-mapping pager handle so apple_protect_pager_setup never aliases crypt_ops across processes
 * and per-process stub-map fallback never mutates a shared cached a64x_image. */
struct a64x_pager_ref {
    volatile SInt32 refs;
    struct a64x_image *im;
    bool ended;
    bool no_stubs;
};

static bool img_is_code(void *ctx, uint64_t off)
{
    const struct a64x_image *im = ctx;
    if (im->data && off >= im->text_off) {
        uint64_t k = (off - im->text_off) / 4;
        if (k < (uint64_t)im->npages * A64X_WORDS && (im->data[k >> 3] & (1u << (k & 7)))) {
            return false; /* data island (a64x_islands_*) */
        }
    }
    uint32_t lo = 0, hi = im->nranges;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (im->ranges[mid].hi <= off) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < im->nranges && off >= im->ranges[lo].lo;
}

static void a64x_image_free(struct a64x_image *im)
{
    if (im->patch_off) {
        kfree_data(im->patch_off, (size_t)(im->npages + 1) * sizeof(uint32_t));
    }
    if (im->patches) {
        kfree_data(im->patches, (size_t)im->patchcap * sizeof(struct a64x_patch));
    }
    if (im->page_hash) {
        kfree_data(im->page_hash, (size_t)im->npages * sizeof(uint64_t));
    }
    if (im->stubs) {
        kfree_data(im->stubs, (size_t)im->stubcap * sizeof(uint32_t));
    }
    if (im->ranges) {
        kfree_data(im->ranges, im->ranges_cap * sizeof(struct a64x_range));
    }
    if (im->data) {
        kfree_data(im->data, (size_t)im->npages * (A64X_WORDS / 8));
    }
    kfree_type(struct a64x_image, im);
}

static void a64x_image_release(struct a64x_image *im)
{
    if (OSDecrementAtomic(&im->refs) == 1) {
        a64x_image_free(im);
    }
}

static void a64x_pager_ref_release(struct a64x_pager_ref *ref)
{
    if (OSDecrementAtomic(&ref->refs) == 1) {
        kfree_type(struct a64x_pager_ref, ref);
    }
}

static struct a64x_pager_ref *a64x_pager_ref_new(struct a64x_image *im, bool no_stubs)
{
    struct a64x_pager_ref *ref = kalloc_type(struct a64x_pager_ref, Z_WAITOK | Z_ZERO);
    if (!ref) {
        return NULL;
    }
    OSIncrementAtomic(&im->refs);
    ref->refs = 2; /* 1 for a64x_map_image local scope, 1 transferred to apple_protect_pager */
    ref->im = im;
    ref->no_stubs = no_stubs;
    return ref;
}

static void a64x_pager_end(void *ops)
{
    struct a64x_pager_ref *ref = ops;
    os_atomic_store(&ref->ended, true, release);
    a64x_image_release(ref->im);
    a64x_pager_ref_release(ref);
}

/* apple_protect transform for the executable segment: zero allocations, overlays load-time patches after digest check */
static int a64x_text_page(const void *src, void *dst, unsigned long long off, void *ops)
{
    const struct a64x_pager_ref *ref = ops;
    struct a64x_image *im = ref->im;
    if (off < im->text_off || off >= im->text_off + (uint64_t)im->npages * A64X_PAGE) {
        bcopy(src, dst, A64X_PAGE);
        return 0;
    }
    uint32_t pg = (uint32_t)((off - im->text_off) / A64X_PAGE);
    struct a64x_code_map cm = {im, img_is_code, im->map_flags, NULL};
    (void)a64x_translate_page(src, dst, A64X_WORDS, off, &cm, NULL, 0, NULL);
    uint32_t p0 = im->patch_off ? im->patch_off[pg] : 0;
    uint32_t p1 = im->patch_off ? im->patch_off[pg + 1] : 0;
    if (p1 > p0 && im->patches) {
        bool ok = im->page_hash != NULL && a64x_page_digest(src) == im->page_hash[pg];
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_A64X_VERIFY_STUBS) && SWITCH_A64X_VERIFY_STUBS
        for (uint32_t i = p0; ok && i < p1; i++) {
            const struct a64x_patch *pt = &im->patches[i];
            if (pt->word >= A64X_WORDS || a64x_class_is_baseline(a64x_classify(pt->insn))) {
                ok = false;
            }
        }
#endif
        if (ok) {
            uint32_t *out = dst;
            for (uint32_t i = p0; i < p1; i++) {
                const struct a64x_patch *pt = &im->patches[i];
                if ((pt->flags & A64X_PATCH_STUB) && ref->no_stubs) {
                    continue;
                }
                if (pt->word < A64X_WORDS) {
                    out[pt->word] = pt->insn;
                }
            }
        } else {
            A64X_INC(a64x_mismatch);
            printf("a64x: text page 0x%llx: source differs from validated scan; leaving LSE to trap path\n", off);
        }
    }
    A64X_INC(a64x_pages);
    return 0;
}

/* apple_protect transform for the stub mapping: the source page only provides validation */
static int a64x_stub_page(const void *src, void *dst, unsigned long long off, void *ops)
{
    const struct a64x_pager_ref *ref = ops;
    const struct a64x_image *im = ref->im;
    uint32_t *d = dst;
    (void)src;
    uint64_t w0 = (off - im->stub_off) / 4;
    for (uint32_t i = 0; i < A64X_WORDS; i++) {
        d[i] = w0 + i < im->nstub ? im->stubs[w0 + i] : A64X_BRK_STUB;
    }
    return 0;
}

#define A64X_MAX_SECTIONS 64

/* load commands -> executable segment and instruction sections (over 1 KB: allocated, never on the stack) */
struct a64x_cand {
    uint64_t va, size, off;
};

struct a64x_layout {
    uint64_t exec_fileoff, exec_filesize, exec_vmsize, exec_vmaddr;
    uint64_t vm_end;
    uint32_t nsect, ncand;
    bool marked;                               /* has the __TEXT,__a64x_target section: built for this core */
    uint64_t text_vmaddr;                      /* __TEXT (function starts count from it) */
    uint32_t fs_off, fs_size;                  /* LC_FUNCTION_STARTS, slice-relative */
    uint32_t dic_off, dic_size;                /* LC_DATA_IN_CODE, slice-relative */
    uint32_t cs_off, cs_size;                  /* LC_CODE_SIGNATURE, slice-relative */
    struct a64x_range sect[A64X_MAX_SECTIONS]; /* instruction sections, absolute file offsets, file order */
    struct a64x_cand cand[A64X_MAX_SECTIONS];  /* flagless S_REGULAR sections, promoted via LC_FUNCTION_STARTS */
};

static int a64x_parse(const void *lcmds, size_t size, off_t slice_off, struct a64x_layout *lay)
{
    const struct mach_header_64 *mh = lcmds;
    if (size < sizeof(*mh) || mh->magic != MH_MAGIC_64 || mh->sizeofcmds > size - sizeof(*mh)) {
        return EBADMACHO;
    }
    bzero(lay, sizeof(*lay));
    const uint8_t *p = (const uint8_t *)(mh + 1), *end = p + mh->sizeofcmds;
    int nexec = 0;
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct load_command *lc = (const void *)p;
        if (p + sizeof(*lc) > end || lc->cmdsize < sizeof(*lc) || p + lc->cmdsize > end) {
            return EBADMACHO;
        }
        if (lc->cmd == LC_FUNCTION_STARTS || lc->cmd == LC_DATA_IN_CODE || lc->cmd == LC_CODE_SIGNATURE) {
            const struct linkedit_data_command *ld = (const void *)p;
            if (lc->cmdsize >= sizeof(*ld)) {
                if (lc->cmd == LC_FUNCTION_STARTS) {
                    lay->fs_off = ld->dataoff;
                    lay->fs_size = ld->datasize;
                } else if (lc->cmd == LC_DATA_IN_CODE) {
                    lay->dic_off = ld->dataoff;
                    lay->dic_size = ld->datasize;
                } else {
                    lay->cs_off = ld->dataoff;
                    lay->cs_size = ld->datasize;
                }
            }
        }
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const void *)p;
            if (!strncmp(sg->segname, SEG_TEXT, sizeof(sg->segname))) {
                lay->text_vmaddr = sg->vmaddr;
            }
            if (lc->cmdsize < sizeof(*sg) + (uint64_t)sg->nsects * sizeof(struct section_64)) {
                return EBADMACHO;
            }
            if (strncmp(sg->segname, SEG_PAGEZERO, sizeof(sg->segname))) {
                uint64_t sg_vm_end = 0, sg_file_end = 0;
                if (os_add_overflow(sg->vmaddr, sg->vmsize, &sg_vm_end) ||
                    os_add_overflow(sg->vmaddr, sg->filesize, &sg_file_end)) {
                    return EBADMACHO;
                }
                uint64_t sg_end = MAX(sg_vm_end, sg_file_end);
                if (sg_end > lay->vm_end) {
                    lay->vm_end = sg_end;
                }
            }
            const struct section_64 *ms = (const void *)(sg + 1);
            for (uint32_t s = 0; s < sg->nsects; s++) {
                if (!strncmp(ms[s].segname, A64X_TARGET_SEGNAME, sizeof(ms[s].segname)) &&
                    !strncmp(ms[s].sectname, A64X_TARGET_SECTNAME, sizeof(ms[s].sectname))) {
                    lay->marked = true;
                }
            }
            if (sg->initprot & VM_PROT_EXECUTE) {
                if (nexec++) {
                    return ENOTSUP; /* one executable segment (__TEXT) is all arm64e images have */
                }
                uint64_t seg_end = 0, abs_seg_end = 0;
                if (slice_off < 0 || os_add_overflow((uint64_t)slice_off, sg->fileoff, &lay->exec_fileoff) ||
                    os_add_overflow(sg->fileoff, sg->filesize, &seg_end) ||
                    os_add_overflow((uint64_t)slice_off, seg_end, &abs_seg_end)) {
                    return EBADMACHO;
                }
                lay->exec_filesize = sg->filesize;
                lay->exec_vmsize = sg->vmsize;
                lay->exec_vmaddr = sg->vmaddr;
                const struct section_64 *sc = (const void *)(sg + 1);
                for (uint32_t s = 0; s < sg->nsects; s++) {
                    enum a64x_sect_kind sk =
                        a64x_classify_exec_section(sc[s].sectname, sc[s].addr, sc[s].size, sc[s].flags);
                    if (sk == A64X_SECT_DATA) {
                        continue;
                    }
                    uint64_t lo = 0, hi = 0;
                    if (sc[s].offset < sg->fileoff || sc[s].offset > seg_end || sc[s].size > seg_end - sc[s].offset ||
                        os_add_overflow((uint64_t)slice_off, sc[s].offset, &lo) ||
                        os_add_overflow(lo, sc[s].size, &hi)) {
                        return EBADMACHO;
                    }
                    if (sk == A64X_SECT_CODE) {
                        if (!(sc[s].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) &&
                            (sc[s].offset & 3u) != 0u) {
                            continue;
                        }
                        if (lay->nsect >= A64X_MAX_SECTIONS) {
                            return ENOTSUP;
                        }
                        lay->sect[lay->nsect].lo = lo;
                        lay->sect[lay->nsect].hi = hi;
                        lay->nsect++;
                    } else if ((sc[s].offset & 3u) == 0u && lay->ncand < A64X_MAX_SECTIONS) {
                        uint64_t va_end = 0;
                        if (os_add_overflow(sc[s].addr, sc[s].size, &va_end)) {
                            return EBADMACHO;
                        }
                        lay->cand[lay->ncand].va = sc[s].addr;
                        lay->cand[lay->ncand].size = sc[s].size;
                        lay->cand[lay->ncand].off = lo;
                        lay->ncand++;
                    }
                }
            }
        }
        p += lc->cmdsize;
    }
    if (!nexec) {
        return ENOEXEC;
    }
    if (lay->vm_end < lay->exec_vmaddr) {
        return EBADMACHO;
    }
    return 0;
}

static bool a64x_stubs_grow(struct a64x_image *im, uint32_t keep, uint32_t min_cap)
{
    uint32_t ncap = im->stubcap ? im->stubcap : A64X_STUB_INIT_CAP;
    while (ncap < min_cap) {
        if (ncap > UINT32_MAX / 2) {
            return false;
        }
        ncap *= 2;
    }
    uint32_t *n = kalloc_data((size_t)ncap * sizeof(uint32_t), Z_WAITOK);
    if (!n) {
        return false;
    }
    if (im->stubs) {
        if (keep) {
            bcopy(im->stubs, n, (size_t)keep * sizeof(uint32_t));
        }
        kfree_data(im->stubs, (size_t)im->stubcap * sizeof(uint32_t));
    }
    im->stubs = n;
    im->stubcap = ncap;
    return true;
}

static bool a64x_patches_append(struct a64x_image *im, uint16_t word, uint16_t flags, uint32_t insn)
{
    if (im->npatch == im->patchcap) {
        uint32_t ncap = im->patchcap ? im->patchcap * 2 : A64X_PATCH_INIT_CAP;
        if (ncap < im->patchcap) {
            return false;
        }
        struct a64x_patch *np = kalloc_data((size_t)ncap * sizeof(struct a64x_patch), Z_WAITOK);
        if (!np) {
            return false;
        }
        if (im->patches) {
            if (im->npatch) {
                bcopy(im->patches, np, (size_t)im->npatch * sizeof(struct a64x_patch));
            }
            kfree_data(im->patches, (size_t)im->patchcap * sizeof(struct a64x_patch));
        }
        im->patches = np;
        im->patchcap = ncap;
    }
    im->patches[im->npatch].word = word;
    im->patches[im->npatch].flags = flags;
    im->patches[im->npatch].insn = insn;
    im->npatch++;
    return true;
}

static uint32_t a64x_xnu_enc_bl(uint64_t from, uint64_t to)
{
    int64_t d = (int64_t)(to - from);
    if (d < -(1LL << 27) || d >= (1LL << 27) || (d & 3)) {
        return 0;
    }
    return 0x94000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu);
}

static bool a64x_xnu_is_stub_class(enum a64x_class c, uint32_t w)
{
    return a64x_needs_stub(c, w);
}

struct a64x_sh_slot {
    uint32_t w;
    uint32_t stub_idx;
    uint8_t var;
    uint8_t used;
    uint16_t pad;
};

static uint32_t a64x_xnu_sh_dead(uint8_t var)
{
    if (var & 1) {
        return (1u << 16) | (1u << 17);
    }
    if (var & 4) {
        return 1u << 16;
    }
    if (var & 8) {
        return 1u << 17;
    }
    return 0;
}

static uint8_t a64x_xnu_sh_gvar(uint32_t w, uint32_t dead)
{
    if ((dead & ((1u << 16) | (1u << 17))) == ((1u << 16) | (1u << 17))) {
        return 1;
    }
    uint32_t st[A64X_STUB_MAX];
    int n0 = a64x_stub_v(w, 0x100000, 0x200000, 0, 0, true, st, A64X_STUB_MAX);
    if (n0 <= 0 || !a64x_stub_spills(st, n0)) {
        return 0;
    }
    if (dead & (1u << 16)) {
        int n1 = a64x_stub_v(w, 0x100000, 0x200000, 1u << 16, 0, true, st, A64X_STUB_MAX);
        if (n1 > 0 && !a64x_stub_spills(st, n1)) {
            return 4;
        }
    }
    if (dead & (1u << 17)) {
        int n1 = a64x_stub_v(w, 0x100000, 0x200000, 1u << 17, 0, true, st, A64X_STUB_MAX);
        if (n1 > 0 && !a64x_stub_spills(st, n1)) {
            return 8;
        }
    }
    return 0;
}

static uint32_t a64x_xnu_vtemps_of(uint32_t w)
{
    uint32_t st[A64X_STUB_MAX], m = 0, r = 0, wr = 0;
    int n = a64x_stub_v(w, 0x100000, 0x200000, (1u << 16) | (1u << 17), 0xFFFF0000u, true, st, A64X_STUB_MAX);
    for (int k = 0; k < n && k < A64X_STUB_MAX; k++) {
        a64x_vregs_public(st[k], &r, &wr);
        m |= r | wr;
    }
    uint32_t ops = (1u << (w & 31)) | (1u << ((w >> 5) & 31)) | (1u << ((w >> 16) & 31)) | (1u << ((w >> 16) & 15)) |
                   (1u << ((w >> 10) & 31));
    return m & 0xFFFF0000u & ~ops;
}

static bool a64x_xnu_fn_bounds(const uint32_t *fstarts, uint32_t nfstarts, uint32_t idx, uint32_t total_words,
                               uint32_t *lo_out, uint32_t *hi_out)
{
    if (!fstarts || nfstarts == 0) {
        return false;
    }
    uint32_t l = 0, h = nfstarts;
    while (l < h) {
        uint32_t m = (l + h) / 2;
        if (fstarts[m] <= idx) {
            l = m + 1;
        } else {
            h = m;
        }
    }
    if (l == 0) {
        return false;
    }
    uint32_t flo = fstarts[l - 1];
    uint32_t fhi = l < nfstarts ? fstarts[l] : total_words;
    if (fhi <= flo || fhi - flo > A64X_WALK_FN_WORDS) {
        return false;
    }
    *lo_out = flo;
    *hi_out = fhi;
    return true;
}

struct a64x_scan_ctx {
    const uint32_t *text_buf;
    uint32_t total_words;
    const uint32_t *fstarts;
    uint32_t nfstarts;
    struct a64x_sh_slot *shtab;
    struct a64x_walk *walk;
    const struct a64x_code_map *cm;
    uint32_t cursor;
};

static int a64x_scan_page_words(struct a64x_image *im, uint32_t p, const uint32_t *page, uint32_t *out,
                                struct a64x_scan_ctx *sc)
{
    uint64_t p_off = im->text_off + (uint64_t)p * A64X_PAGE;
    uint64_t stub_base = im->text_off + (uint64_t)im->stub_delta;
    im->page_hash[p] = a64x_page_digest(page);
    im->patch_off[p] = im->npatch;

    (void)a64x_translate_page(page, out, A64X_WORDS, p_off, sc->cm, NULL, 0, NULL);
    if (!(im->map_flags & A64X_MAP_NO_PAC)) {
        a64x_dead_checks(page, out, A64X_WORDS, p_off, sc->cm, NULL, NULL);
    }

    uint32_t stub_buf[A64X_STUB_MAX];
    const uint32_t cand = (1u << 16) | (1u << 17) | (1u << 30) | (0x7Fu << 9) | 0x1FFu | (0x3FFu << 19);

    for (uint32_t i = 0; i < A64X_WORDS; i++) {
        uint32_t w = page[i];
        if (out[i] != w) {
            im->changed++;
            if ((out[i] == 0x14000004u || out[i] == 0x14000006u) && !a64x_patches_append(im, (uint16_t)i, 0, out[i])) {
                return ENOMEM;
            }
            continue;
        }
        uint64_t site_pc = p_off + 4ull * i;
        if (!sc->cm->is_code(sc->cm->ctx, site_pc)) {
            continue;
        }
        enum a64x_class c = a64x_classify(w);
        if ((im->map_flags & A64X_MAP_NO_PAC) && a64x_class_is_pac(c)) {
            continue;
        }
        if (!a64x_xnu_is_stub_class(c, w)) {
            continue;
        }

        uint32_t lr = 0, vd = 0;
        uint32_t flo = 0, fhi = 0;
        uint32_t gidx = p * A64X_WORDS + i;
        if (sc->text_buf && sc->walk->words >= A64X_WALK_FN_WORDS &&
            a64x_xnu_fn_bounds(sc->fstarts, sc->nfstarts, gidx, sc->total_words, &flo, &fhi)) {
            lr = a64x_dead_regs_flow_fn(sc->text_buf + flo, (int)(fhi - flo), (int)(gidx - flo), cand, 500, sc->walk);
            if (a64x_class_uses_vtemps(c)) {
                vd = a64x_dead_vregs_flow(sc->text_buf + flo, (int)(fhi - flo), (int)(gidx - flo), 0xFFFFFFFFu, 500,
                                          true, sc->walk);
            }
        } else {
            lr = a64x_dead_regs_flow(page, A64X_WORDS, (int)i, cand, 200, sc->walk);
            if (a64x_class_uses_vtemps(c)) {
                vd = a64x_dead_vregs_flow(page, A64X_WORDS, (int)i, 0xFFFFFFFFu, 200, false, sc->walk);
            }
        }
        uint32_t dead = lr & ~(1u << 30);
        bool lr_dead = (((lr >> 30) & 1u) != 0) && !(a64x_stub_gprs(w) & (1u << 30));
        uint32_t patch_word = 0;

        if (sc->shtab && lr_dead && c != A64X_PAC_LDRA) {
            uint8_t gvar = a64x_xnu_sh_gvar(w, dead);
            uint32_t sh_dead = a64x_xnu_sh_dead(gvar);
            uint32_t vt = a64x_class_uses_vtemps(c) ? a64x_xnu_vtemps_of(w) : 0;
            bool vfree = vt && (vd & vt) == vt;
            uint8_t var = (uint8_t)(gvar | (vfree ? 2 : 0));
            uint32_t slot = (w * 2654435761u ^ var) & (A64X_SH_SLOTS - 1);
            bool hit = false;
            for (uint32_t probe = 0; probe < 8; probe++) {
                struct a64x_sh_slot *e = &sc->shtab[(slot + probe) & (A64X_SH_SLOTS - 1)];
                if (!e->used) {
                    uint64_t stub_pc = stub_base + 4ull * sc->cursor;
                    uint32_t bl = a64x_xnu_enc_bl(site_pc, stub_pc);
                    int sn = bl ? a64x_stub_v(w, site_pc, stub_pc, sh_dead, vfree ? 0xFFFF0000u : 0, true, stub_buf,
                                              A64X_STUB_MAX)
                                : -1;
                    if (sn > 0 && sn <= A64X_STUB_MAX) {
                        if (im->stubcap - sc->cursor < (uint32_t)sn &&
                            !a64x_stubs_grow(im, sc->cursor, sc->cursor + (uint32_t)sn)) {
                            return ENOMEM;
                        }
                        bcopy(stub_buf, im->stubs + sc->cursor, (size_t)sn * sizeof(uint32_t));
                        e->w = w;
                        e->var = var;
                        e->stub_idx = sc->cursor;
                        e->used = 1;
                        sc->cursor += (uint32_t)sn;
                        patch_word = bl;
                    }
                    hit = true;
                    break;
                }
                if (e->w == w && e->var == var) {
                    uint32_t bl = a64x_xnu_enc_bl(site_pc, stub_base + 4ull * e->stub_idx);
                    if (bl) {
                        patch_word = bl;
                    }
                    hit = true;
                    break;
                }
            }
            (void)hit;
        }

        if (!patch_word) {
            uint64_t stub_pc = stub_base + 4ull * sc->cursor;
            uint32_t br = a64x_branch(site_pc, stub_pc);
            int sn = br ? a64x_stub_v(w, site_pc, stub_pc, dead, vd, false, stub_buf, A64X_STUB_MAX) : -1;
            if (sn > 0 && sn <= A64X_STUB_MAX) {
                if (im->stubcap - sc->cursor < (uint32_t)sn &&
                    !a64x_stubs_grow(im, sc->cursor, sc->cursor + (uint32_t)sn)) {
                    return ENOMEM;
                }
                bcopy(stub_buf, im->stubs + sc->cursor, (size_t)sn * sizeof(uint32_t));
                sc->cursor += (uint32_t)sn;
                patch_word = br;
            }
        }

        if (patch_word) {
            if (!a64x_patches_append(im, (uint16_t)i, A64X_PATCH_STUB, patch_word)) {
                return ENOMEM;
            }
            im->changed++;
        }
    }
    return 0;
}

static int a64x_read_text_chunk(vnode_t vp, uint64_t off, uint32_t *dst, uint32_t bytes)
{
    int resid = 0;
    bzero(dst, bytes);
    return vn_rdwr(UIO_READ, vp, (caddr_t)dst, (int)bytes, (off_t)off, UIO_SYSSPACE, IO_NODELOCKED,
                   vfs_context_ucred(vfs_context_kernel()), &resid, current_proc());
}

/*
 * Single disk-read pass over __TEXT: loads LC_FUNCTION_STARTS and LC_DATA_IN_CODE, reads __TEXT once into a
 * temporary pageable buffer (falling back to two clustered passes only on >32 MiB __TEXT or low memory),
 * finds data islands, and lays out stubs. stub_delta must be fixed before calling.
 */
static int a64x_build_image(struct a64x_image *im, vnode_t vp, const struct a64x_layout *lay, off_t slice_off)
{
    _Static_assert(A64X_MAX_SECTIONS <= 64, "cand_hit bitmask");
    size_t nbits = (size_t)im->npages * A64X_WORDS;
    size_t nbytes = nbits / 8;
    uint8_t *fs = NULL;
    uint64_t cand_hit = 0;
    int error = 0;
    int resid = 0;

    if (nbytes) {
        im->data = kalloc_data(nbytes, Z_WAITOK | Z_ZERO);
        if (!im->data) {
            return ENOMEM;
        }
    }
    if (lay->fs_size && lay->fs_size <= (1u << 24)) {
        uint8_t *buf = kalloc_data(lay->fs_size, Z_WAITOK);
        if (nbytes) {
            fs = kalloc_data(nbytes, Z_WAITOK | Z_ZERO);
        }
        if (buf &&
            !vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)lay->fs_size, slice_off + lay->fs_off, UIO_SYSSPACE,
                     IO_NODELOCKED, vfs_context_ucred(vfs_context_kernel()), &resid, current_proc()) &&
            !resid) {
            uint64_t addr = lay->text_vmaddr;
            for (uint32_t q = 0; q < lay->fs_size;) {
                uint64_t v = 0;
                int sh = 0;
                bool ok = false;
                while (q < lay->fs_size) {
                    uint8_t b = buf[q++];
                    if (sh == 63 && b > 1u) {
                        break;
                    }
                    v |= (uint64_t)(b & 0x7Fu) << sh;
                    if (!(b & 0x80u)) {
                        ok = true;
                        break;
                    }
                    if (sh >= 63) {
                        break;
                    }
                    sh += 7;
                }
                if (!ok || !v || v > UINT64_MAX - addr) {
                    break;
                }
                addr += v;
                if (fs && addr >= lay->exec_vmaddr) {
                    uint64_t k = (addr - lay->exec_vmaddr) / 4;
                    if (k < nbits) {
                        fs[k >> 3] |= (uint8_t)(1u << (k & 7));
                    }
                }
                if ((addr & 3u) == 0u) {
                    for (uint32_t c = 0; c < lay->ncand; c++) {
                        if (!(cand_hit & (1ull << c)) && addr >= lay->cand[c].va &&
                            addr - lay->cand[c].va < lay->cand[c].size) {
                            cand_hit |= 1ull << c;
                        }
                    }
                }
            }
        }
        if (buf) {
            kfree_data(buf, lay->fs_size);
        }
    }

    uint32_t nrange = lay->nsect;
    for (uint32_t c = 0; c < lay->ncand; c++) {
        if (cand_hit & (1ull << c)) {
            nrange++;
        }
    }
    if (nrange > A64X_MAX_SECTIONS) {
        error = ENOTSUP;
        goto out_fs;
    }
    if (nrange) {
        im->ranges = kalloc_data(nrange * sizeof(struct a64x_range), Z_WAITOK);
        if (!im->ranges) {
            error = ENOMEM;
            goto out_fs;
        }
        im->ranges_cap = nrange;
        if (lay->nsect) {
            bcopy(lay->sect, im->ranges, lay->nsect * sizeof(struct a64x_range));
        }
        uint32_t nr = lay->nsect;
        for (uint32_t c = 0; c < lay->ncand; c++) {
            if (cand_hit & (1ull << c)) {
                uint64_t hi = 0;
                if (os_add_overflow(lay->cand[c].off, lay->cand[c].size, &hi)) {
                    error = EBADMACHO;
                    goto out_fs;
                }
                im->ranges[nr].lo = lay->cand[c].off;
                im->ranges[nr].hi = hi;
                nr++;
            }
        }
        for (uint32_t i = 1; i < nr; i++) {
            for (uint32_t j = i; j > 0 && im->ranges[j - 1].lo > im->ranges[j].lo; j--) {
                struct a64x_range t = im->ranges[j];
                im->ranges[j] = im->ranges[j - 1];
                im->ranges[j - 1] = t;
            }
        }
        uint32_t merged = 0;
        for (uint32_t i = 0; i < nr; i++) {
            if (merged > 0 && im->ranges[i].lo <= im->ranges[merged - 1].hi) {
                if (im->ranges[i].hi > im->ranges[merged - 1].hi) {
                    im->ranges[merged - 1].hi = im->ranges[i].hi;
                }
            } else {
                im->ranges[merged++] = im->ranges[i];
            }
        }
        im->nranges = merged;
    }
    if (lay->dic_size && lay->dic_size <= (1u << 20) && im->data) {
        uint8_t *buf = kalloc_data(lay->dic_size, Z_WAITOK);
        if (buf &&
            !vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)lay->dic_size, slice_off + lay->dic_off, UIO_SYSSPACE,
                     IO_NODELOCKED, vfs_context_ucred(vfs_context_kernel()), &resid, current_proc()) &&
            !resid) {
            for (uint32_t q = 0; q + sizeof(struct data_in_code_entry) <= lay->dic_size;
                 q += sizeof(struct data_in_code_entry)) {
                const struct data_in_code_entry *d = (const void *)(buf + q);
                uint64_t lo = (uint64_t)slice_off + d->offset;
                for (uint64_t o = lo; o < lo + d->length; o += 4) {
                    if (o >= im->text_off && (o - im->text_off) / 4 < nbits) {
                        uint64_t k = (o - im->text_off) / 4;
                        im->data[k >> 3] |= (uint8_t)(1u << (k & 7));
                    }
                }
            }
        }
        if (buf) {
            kfree_data(buf, lay->dic_size);
        }
    }

    if (im->npages == 0) {
        goto out_fs;
    }

    uint32_t *out = kalloc_data(A64X_PAGE, Z_WAITOK);
    uint32_t walk_words = A64X_WALK_FN_WORDS;
    void *walk_buf = kalloc_data(A64X_WALK_BYTES(walk_words), Z_WAITOK);
    if (!walk_buf) {
        walk_words = A64X_WORDS;
        walk_buf = kalloc_data(A64X_WALK_BYTES(walk_words), Z_WAITOK);
    }
    struct a64x_sh_slot *shtab = kalloc_data(A64X_SH_SLOTS * sizeof(struct a64x_sh_slot), Z_WAITOK | Z_ZERO);
    if (!out || !walk_buf) {
        error = ENOMEM;
        goto out_scan_scratch;
    }
    if (!a64x_stubs_grow(im, 0, A64X_STUB_INIT_CAP)) {
        error = ENOMEM;
        goto out_scan_scratch;
    }

    size_t text_bytes = (size_t)im->npages * A64X_PAGE;
    uint32_t *text_buf = NULL;
    vm_offset_t text_kmem = 0;
    vm_size_t text_kmem_size = 0;
    if (text_bytes <= A64X_READ_CLUSTER) {
        text_buf = kalloc_data(text_bytes, Z_WAITOK);
    } else if (text_bytes <= A64X_SINGLE_PASS_MAX_BYTES) {
        text_kmem_size = round_page(text_bytes);
        if (kmem_alloc(kernel_map, &text_kmem, text_kmem_size, KMA_DATA_SHARED | KMA_PAGEABLE, VM_KERN_MEMORY_FILE) ==
            KERN_SUCCESS) {
            text_buf = (uint32_t *)text_kmem;
        }
    }

    uint32_t *fstarts = NULL;
    uint32_t nfstarts = 0;
    if (text_buf != NULL && fs != NULL) {
        for (size_t b = 0; b < nbytes; b++) {
            uint8_t v = fs[b];
            while (v) {
                nfstarts++;
                v &= (uint8_t)(v - 1);
            }
        }
        if (nfstarts > 0 && nfstarts <= (1u << 20)) {
            fstarts = kalloc_data((size_t)nfstarts * sizeof(uint32_t), Z_WAITOK);
            if (fstarts) {
                uint32_t fi = 0;
                for (size_t b = 0; b < nbytes; b++) {
                    uint8_t v = fs[b];
                    while (v) {
                        uint32_t bit = (uint32_t)__builtin_ctz(v);
                        fstarts[fi++] = (uint32_t)(b * 8 + bit);
                        v &= (uint8_t)(v - 1);
                    }
                }
            } else {
                nfstarts = 0;
            }
        } else {
            nfstarts = 0;
        }
    }

    struct a64x_walk walk = a64x_walk_in(walk_buf, walk_words);
    struct a64x_code_map cm = {im, img_is_code, im->map_flags, NULL};
    struct a64x_scan_ctx sc = {
        text_buf, (uint32_t)nbits, fstarts, nfstarts, shtab, &walk, &cm, 0,
    };

    if (text_buf != NULL) {
        size_t chunk_pages = MIN((size_t)im->npages, (size_t)(A64X_READ_CLUSTER / A64X_PAGE));
        for (uint32_t pg = 0; pg < im->npages && !error;) {
            uint32_t np = (uint32_t)MIN((size_t)(im->npages - pg), chunk_pages);
            error = a64x_read_text_chunk(vp, im->text_off + (uint64_t)pg * A64X_PAGE,
                                         text_buf + (size_t)pg * A64X_WORDS, np * A64X_PAGE);
            pg += np;
        }
        if (!error) {
            struct a64x_islands is = {im->data, fs, 0, 0, false, false, 0, 0, 0, 0};
            uint8_t *dic_only = im->data;
            im->data = NULL;
            for (uint32_t p = 0; p < im->npages; p++) {
                a64x_islands_page(&is, text_buf + (size_t)p * A64X_WORDS, A64X_WORDS, (uint64_t)p * A64X_WORDS,
                                  im->text_off + (uint64_t)p * A64X_PAGE, &cm);
            }
            a64x_islands_end(&is, nbits);
            im->data = dic_only;
            if (is.runs) {
                A64X_ADD(a64x_island_words, is.words);
            }
            for (uint32_t p = 0; p < im->npages && !error; p++) {
                error = a64x_scan_page_words(im, p, text_buf + (size_t)p * A64X_WORDS, out, &sc);
            }
        }
        if (text_kmem != 0) {
            kmem_free(kernel_map, text_kmem, text_kmem_size);
        } else {
            kfree_data(text_buf, text_bytes);
        }
    } else {
        size_t cluster_pages = MIN((size_t)im->npages, (size_t)(A64X_READ_CLUSTER / A64X_PAGE));
        size_t cluster_bytes = cluster_pages * A64X_PAGE;
        uint32_t *cluster = kalloc_data(cluster_bytes, Z_WAITOK);
        if (!cluster) {
            error = ENOMEM;
        } else {
            struct a64x_islands is = {im->data, fs, 0, 0, false, false, 0, 0, 0, 0};
            uint8_t *dic_only = im->data;
            im->data = NULL;
            for (uint32_t pg = 0; pg < im->npages;) {
                uint32_t np = (uint32_t)MIN((size_t)(im->npages - pg), cluster_pages);
                if (a64x_read_text_chunk(vp, im->text_off + (uint64_t)pg * A64X_PAGE, cluster, np * A64X_PAGE)) {
                    break;
                }
                for (uint32_t j = 0; j < np; j++) {
                    uint32_t p = pg + j;
                    a64x_islands_page(&is, cluster + (size_t)j * A64X_WORDS, A64X_WORDS, (uint64_t)p * A64X_WORDS,
                                      im->text_off + (uint64_t)p * A64X_PAGE, &cm);
                }
                pg += np;
            }
            a64x_islands_end(&is, nbits);
            im->data = dic_only;
            if (is.runs) {
                A64X_ADD(a64x_island_words, is.words);
            }
            for (uint32_t pg = 0; pg < im->npages && !error;) {
                uint32_t np = (uint32_t)MIN((size_t)(im->npages - pg), cluster_pages);
                error = a64x_read_text_chunk(vp, im->text_off + (uint64_t)pg * A64X_PAGE, cluster, np * A64X_PAGE);
                for (uint32_t j = 0; j < np && !error; j++) {
                    error = a64x_scan_page_words(im, pg + j, cluster + (size_t)j * A64X_WORDS, out, &sc);
                }
                pg += np;
            }
            kfree_data(cluster, cluster_bytes);
        }
    }
    if (fstarts) {
        kfree_data(fstarts, (size_t)nfstarts * sizeof(uint32_t));
    }

    im->patch_off[im->npages] = im->npatch;
    im->nstub = sc.cursor;
    if (!error) {
        if (sc.cursor == 0 && im->stubs) {
            kfree_data(im->stubs, (size_t)im->stubcap * sizeof(uint32_t));
            im->stubs = NULL;
            im->stubcap = 0;
        } else if (sc.cursor < im->stubcap) {
            uint32_t *fit = kalloc_data((size_t)sc.cursor * sizeof(uint32_t), Z_WAITOK);
            if (fit) {
                bcopy(im->stubs, fit, (size_t)sc.cursor * sizeof(uint32_t));
                kfree_data(im->stubs, (size_t)im->stubcap * sizeof(uint32_t));
                im->stubs = fit;
                im->stubcap = sc.cursor;
            }
        }
        if (im->npatch == 0 && im->patches) {
            kfree_data(im->patches, (size_t)im->patchcap * sizeof(struct a64x_patch));
            im->patches = NULL;
            im->patchcap = 0;
        } else if (im->npatch < im->patchcap) {
            struct a64x_patch *fit = kalloc_data((size_t)im->npatch * sizeof(struct a64x_patch), Z_WAITOK);
            if (fit) {
                bcopy(im->patches, fit, (size_t)im->npatch * sizeof(struct a64x_patch));
                kfree_data(im->patches, (size_t)im->patchcap * sizeof(struct a64x_patch));
                im->patches = fit;
                im->patchcap = im->npatch;
            }
        }
    }

out_scan_scratch:
    if (shtab) {
        kfree_data(shtab, A64X_SH_SLOTS * sizeof(struct a64x_sh_slot));
    }
    if (out) {
        kfree_data(out, A64X_PAGE);
    }
    if (walk_buf) {
        kfree_data(walk_buf, A64X_WALK_BYTES(walk_words));
    }
out_fs:
    if (fs) {
        kfree_data(fs, nbytes);
    }
    return error;
}

static size_t a64x_image_mem_bytes(const struct a64x_image *im)
{
    return sizeof(*im) + (im->patch_off ? (size_t)(im->npages + 1) * sizeof(uint32_t) : 0) +
           (im->patches ? (size_t)im->patchcap * sizeof(struct a64x_patch) : 0) +
           (im->page_hash ? (size_t)im->npages * sizeof(uint64_t) : 0) +
           (im->stubs ? (size_t)im->stubcap * sizeof(uint32_t) : 0) +
           (im->ranges ? (size_t)im->ranges_cap * sizeof(struct a64x_range) : 0) +
           (im->data ? (size_t)im->npages * (A64X_WORDS / 8) : 0);
}

__attribute__((noinline)) static bool a64x_build_cache_key(vnode_t vp, off_t slice_off, const struct a64x_layout *lay,
                                                           int64_t stub_delta, uint32_t map_flags,
                                                           struct a64x_cache_key *key)
{
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_modify_time);
    VATTR_WANTED(&va, va_change_time);
    if (vnode_getattr(vp, &va, vfs_context_kernel()) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size) ||
        !VATTR_IS_SUPPORTED(&va, va_modify_time) || !VATTR_IS_SUPPORTED(&va, va_change_time)) {
        return false;
    }
    bzero(key, sizeof(*key));
    key->vnode_tag = (uintptr_t)vp;
    key->vid = vnode_vid(vp);
    key->map_flags = map_flags;
    key->slice_off = (int64_t)slice_off;
    key->text_off = lay->exec_fileoff;
    key->text_size = MIN(lay->exec_filesize, lay->exec_vmsize);
    key->stub_delta = stub_delta;
    key->file_size = va.va_data_size;
    key->mtime_sec = va.va_modify_time.tv_sec;
    key->mtime_nsec = va.va_modify_time.tv_nsec;
    key->ctime_sec = va.va_change_time.tv_sec;
    key->ctime_nsec = va.va_change_time.tv_nsec;
    return true;
}

static struct a64x_image *a64x_cache_get_image(const struct a64x_cache_key *key)
{
    lck_mtx_lock(&a64x_cache_lock);
    struct a64x_image *im = a64x_cache_lookup(&a64x_image_cache, key);
    if (im != NULL) {
        OSIncrementAtomic(&im->refs);
    }
    lck_mtx_unlock(&a64x_cache_lock);
    return im;
}

__attribute__((noinline)) static struct a64x_image *a64x_cache_put_image(const struct a64x_cache_key *key,
                                                                         struct a64x_image *im)
{
    void *evicted[A64X_CACHE_CAP];
    uint32_t evicted_count = 0;
    bool inserted = false;

    lck_mtx_lock(&a64x_cache_lock);
    struct a64x_image *res = a64x_cache_insert(&a64x_image_cache, key, im, im->mem_bytes, A64X_CACHE_MAX_BYTES, evicted,
                                               &evicted_count, &inserted);
    if (res != im) {
        OSIncrementAtomic(&res->refs);
    } else if (inserted) {
        OSIncrementAtomic(&im->refs);
    }
    lck_mtx_unlock(&a64x_cache_lock);

    for (uint32_t i = 0; i < evicted_count; i++) {
        a64x_image_release((struct a64x_image *)evicted[i]);
    }
    if (res != im) {
        a64x_image_release(im);
    }
    return res;
}

/* An installed copy of a staged system app (switch_pretranslated_translation): its executable segment is the tree's
 * translation's, laid out as the image is and validated against that file's own signature. ENOENT when there is none;
 * a mapping that fails after the image's own was replaced fails the load. */
static int a64x_map_translation(vm_map_t map, struct vnode *vp, off_t slice_off, const struct a64x_layout *lay,
                                vm_map_offset_t exec_va)
{
    if (!lay->cs_size) {
        return ENOENT;
    }
    const uint64_t exec_bytes = MIN(lay->exec_filesize, lay->exec_vmsize);
    const vm_map_size_t map_size = MIN(vm_map_round_page(exec_bytes, vm_map_page_mask(map)),
                                       vm_map_round_page(lay->exec_vmsize, vm_map_page_mask(map)));
    struct vnode *copy = switch_pretranslated_translation(vp, slice_off, slice_off + lay->cs_off, lay->cs_size);
    if (copy != NULLVP) {
        if (map_size == 0) {
            vnode_put(copy);
            return 0;
        }
        vm_map_kernel_flags_t vmk_flags = VM_MAP_KERNEL_FLAGS_FIXED(.vmf_overwrite = true);
        vmk_flags.vmkf_no_copy_on_read = 1;
        vm_map_offset_t va = exec_va;
        kern_return_t kr = vm_map_enter_mem_object_control(
            map, &va, map_size, 0, vmk_flags, ubc_getobject(copy, UBC_FLAGS_NONE), lay->exec_fileoff, TRUE,
            VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, VM_INHERIT_DEFAULT);
        vnode_put(copy);
        if (kr != KERN_SUCCESS) {
            printf("a64x: %s: the translation's text not mapped (kr %d)\n", vp->v_name ? vp->v_name : "?", kr);
            return EIO;
        }
        A64X_INC(a64x_images_installed);
        return 0;
    }
    const struct cs_blob *blob = ubc_cs_blob_get(vp, CPU_TYPE_ANY, CPU_SUBTYPE_ANY, slice_off);
    if (blob == NULL || lay->exec_filesize == 0) {
        return ENOENT;
    }
    struct vnode *aot_vp = a64x_aot_lookup_vnode(blob->csb_cdhash, lay->exec_filesize);
    if (aot_vp == NULLVP) {
        return ENOENT;
    }
    if (map_size == 0) {
        vnode_put(aot_vp);
        return 0;
    }
    kern_return_t kr = a64x_vm_map_enter_aot_text(map, exec_va, map_size, ubc_getobject(aot_vp, UBC_FLAGS_NONE));
    vnode_put(aot_vp);
    if (kr != KERN_SUCCESS) {
        return ENOENT;
    }
    A64X_INC(a64x_images_installed);
    return 0;
}

static bool a64x_stub_range_ok(vm_map_offset_t exec_va, vm_map_offset_t text_end, vm_map_offset_t stub_va,
                               vm_map_size_t stub_size)
{
    vm_map_offset_t stub_end = 0;
    if (stub_va < 0x100000000ull || os_add_overflow(stub_va, stub_size, &stub_end)) {
        return false;
    }
    uint64_t lo = MIN(exec_va, stub_va);
    uint64_t hi = MAX(text_end, stub_end);
    return hi - lo <= (124u << 20);
}

static int a64x_get_or_build_image(struct vnode *vp, off_t slice_off, const struct a64x_layout *lay, int64_t stub_delta,
                                   uint32_t map_flags, int kind, struct a64x_image **im_out)
{
    struct a64x_cache_key cache_key;
    bool cacheable = a64x_build_cache_key(vp, slice_off, lay, stub_delta, map_flags, &cache_key);
    struct a64x_image *im = cacheable ? a64x_cache_get_image(&cache_key) : NULL;
    if (im != NULL) {
        A64X_INC(a64x_image_cache_hits);
        *im_out = im;
        return 0;
    }
    A64X_INC(a64x_image_cache_misses);
    im = kalloc_type(struct a64x_image, Z_WAITOK | Z_ZERO);
    if (!im) {
        return ENOMEM;
    }
    const uint64_t exec_bytes = MIN(lay->exec_filesize, lay->exec_vmsize);
    im->map_flags = map_flags;
    im->refs = 1;
    im->text_off = lay->exec_fileoff;
    im->text_size = exec_bytes;
    im->stub_off = im->text_off & ~(uint64_t)PAGE_MASK;
    im->stub_delta = stub_delta;
    im->npages = (uint32_t)((exec_bytes + A64X_PAGE - 1) / A64X_PAGE);
    im->patch_off = kalloc_data((size_t)(im->npages + 1) * sizeof(uint32_t), Z_WAITOK | Z_ZERO);
    if (im->npages) {
        im->page_hash = kalloc_data((size_t)im->npages * sizeof(uint64_t), Z_WAITOK | Z_ZERO);
    }
    if (!im->patch_off || (im->npages && !im->page_hash)) {
        a64x_image_release(im);
        return ENOMEM;
    }
    int build_err = a64x_build_image(im, vp, lay, slice_off);
    if (build_err) {
        a64x_image_release(im);
        printf("a64x: %s: translation failed (%d)\n", vp->v_name ? vp->v_name : "?", build_err);
        return build_err;
    }
    if (kind == A64X_IMAGE_ARM64 && im->changed == 0) {
        /* Retain only the lightweight metadata in cache for clean plain-arm64 binaries. */
        if (im->patch_off) {
            kfree_data(im->patch_off, (size_t)(im->npages + 1) * sizeof(uint32_t));
            im->patch_off = NULL;
        }
        if (im->patches) {
            kfree_data(im->patches, (size_t)im->patchcap * sizeof(struct a64x_patch));
            im->patches = NULL;
            im->patchcap = 0;
            im->npatch = 0;
        }
        if (im->page_hash) {
            kfree_data(im->page_hash, (size_t)im->npages * sizeof(uint64_t));
            im->page_hash = NULL;
        }
        if (im->stubs) {
            kfree_data(im->stubs, (size_t)im->stubcap * sizeof(uint32_t));
            im->stubs = NULL;
            im->stubcap = 0;
        }
        if (im->ranges) {
            kfree_data(im->ranges, im->ranges_cap * sizeof(struct a64x_range));
            im->ranges = NULL;
            im->ranges_cap = 0;
            im->nranges = 0;
        }
        if (im->data) {
            kfree_data(im->data, (size_t)im->npages * (A64X_WORDS / 8));
            im->data = NULL;
        }
    }
    im->mem_bytes = a64x_image_mem_bytes(im);
    if (cacheable) {
        im = a64x_cache_put_image(&cache_key, im);
    }
    *im_out = im;
    return 0;
}

static int a64x_map_image(vm_map_t map, struct vnode *vp, off_t slice_off, const struct mach_header_64 *mh,
                          const struct a64x_layout *lay, vm_map_offset_t exec_va)
{
    int kind = a64x_image_kind(mh->cputype, mh->cpusubtype);
    if (kind == A64X_IMAGE_NATIVE) {
        return 0;
    }
    if (mh->reserved == A64X_PRETRANSLATED || lay->marked) {
        /* built for this core: mapped as is, like any binary (signature and trust cache checks unchanged) */
        A64X_INC(a64x_images_marked);
        return 0;
    }
    {
        int error = a64x_map_translation(map, vp, slice_off, lay, exec_va);
        if (error != ENOENT) {
            return error;
        }
    }
    /* stubs go right after the image (same distance in every process) */
    uint64_t image_span = lay->vm_end - lay->exec_vmaddr;
    vm_map_offset_t image_end = 0;
    if (os_add_overflow(exec_va, image_span, &image_end)) {
        return EBADMACHO;
    }
    vm_map_offset_t stub_va = vm_map_round_page(image_end, vm_map_page_mask(map));
    if (stub_va < exec_va || (stub_va - exec_va) > (uint64_t)INT64_MAX) {
        return EBADMACHO;
    }
    int64_t stub_delta = (int64_t)(stub_va - exec_va);
    uint32_t map_flags = kind == A64X_IMAGE_ARM64 ? A64X_MAP_NO_PAC : 0;

    struct a64x_image *im = NULL;
    int build_err = a64x_get_or_build_image(vp, slice_off, lay, stub_delta, map_flags, kind, &im);
    if (build_err) {
        return build_err;
    }

    if (kind == A64X_IMAGE_ARM64 && im->changed == 0) {
        /* plain arm64 with nothing the A57 lacks: keep the file's own mapping (byte-identical, no pager) */
        a64x_image_release(im);
        A64X_INC(a64x_images_native);
        return 0;
    }
    if (lay->cs_size && lay->exec_filesize > 0) {
        a64x_aot_note_miss(vp, slice_off);
    }

    int error = 0;
    vm_map_size_t text_map_size = MIN(vm_map_round_page(im->text_size, vm_map_page_mask(map)),
                                      vm_map_round_page(lay->exec_vmsize, vm_map_page_mask(map)));
    if (text_map_size == 0) {
        a64x_image_release(im);
        return 0;
    }
    vm_map_offset_t text_end = 0;
    if (os_add_overflow(exec_va, text_map_size, &text_end)) {
        a64x_image_release(im);
        return EBADMACHO;
    }
    vm_map_size_t stub_size = vm_map_round_page((vm_map_size_t)im->nstub * 4, vm_map_page_mask(map));
    vm_map_offset_t stub_end = 0;
    bool stub_mapped = false;
    bool no_stubs = (im->nstub == 0);
    if (!no_stubs) {
        if ((im->text_off & PAGE_MASK) != 0 || os_add_overflow(stub_va, stub_size, &stub_end)) {
            no_stubs = true;
        } else if (stub_size > text_map_size) {
            error = EFBIG;
        }
    }
    if (!error && !no_stubs) {
        memory_object_control_t control = ubc_getobject(vp, UBC_FLAGS_NONE);
        vm_map_kernel_flags_t vmk_flags = VM_MAP_KERNEL_FLAGS_FIXED();
        vmk_flags.vmkf_no_copy_on_read = 1;
        kern_return_t kr = KERN_NO_SPACE;
        if (a64x_stub_range_ok(exec_va, text_end, stub_va, stub_size)) {
            kr = vm_map_enter_mem_object_control(map, &stub_va, stub_size, 0, vmk_flags, control, im->stub_off, TRUE,
                                                 VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE,
                                                 VM_INHERIT_DEFAULT);
        }
        if (kr != KERN_SUCCESS) {
            /* Probe nearby VA windows within +-120 MiB before surrendering to trap emulation. */
            static const int64_t kProbeOffsets[] = {
                64 << 10,   256 << 10,  1 << 20,     2 << 20,     4 << 20,      8 << 20,     16 << 20,
                32 << 20,   64 << 20,   96 << 20,    -(64 << 10), -(256 << 10), -(1 << 20),  -(2 << 20),
                -(4 << 20), -(8 << 20), -(16 << 20), -(32 << 20), -(64 << 20),  -(96 << 20),
            };
            vm_map_offset_t cand_va = 0;
            bool found_alt = false;
            for (size_t pi = 0; pi < sizeof(kProbeOffsets) / sizeof(kProbeOffsets[0]); pi++) {
                vm_map_offset_t base_va = kProbeOffsets[pi] > 0 ? stub_va : exec_va;
                int64_t delta = kProbeOffsets[pi];
                if (delta < 0) {
                    uint64_t back = (uint64_t)(-delta) + stub_size;
                    if (base_va <= back) {
                        continue;
                    }
                    cand_va = vm_map_trunc_page(base_va - back, vm_map_page_mask(map));
                } else {
                    if (os_add_overflow(base_va, (uint64_t)delta, &cand_va)) {
                        continue;
                    }
                    cand_va = vm_map_round_page(cand_va, vm_map_page_mask(map));
                }
                if (!a64x_stub_range_ok(exec_va, text_end, cand_va, stub_size)) {
                    continue;
                }
                vm_map_offset_t try_va = cand_va;
                kr = vm_map_enter_mem_object_control(map, &try_va, stub_size, 0, vmk_flags, control, im->stub_off, TRUE,
                                                     VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE,
                                                     VM_INHERIT_DEFAULT);
                if (kr == KERN_SUCCESS) {
                    cand_va = try_va;
                    found_alt = true;
                    break;
                }
            }
            if (found_alt) {
                int64_t alt_delta = (int64_t)(cand_va - exec_va);
                struct a64x_image *alt_im = NULL;
                if (a64x_get_or_build_image(vp, slice_off, lay, alt_delta, map_flags, kind, &alt_im) == 0 &&
                    vm_map_round_page((vm_map_size_t)alt_im->nstub * 4, vm_map_page_mask(map)) <= stub_size) {
                    a64x_image_release(im);
                    im = alt_im;
                    stub_va = cand_va;
                    stub_end = stub_va + stub_size;
                    kr = KERN_SUCCESS;
                } else {
                    if (alt_im) {
                        a64x_image_release(alt_im);
                    }
                    (void)mach_vm_deallocate(map, cand_va, stub_size);
                    kr = KERN_NO_SPACE;
                }
            }
        }
        if (kr != KERN_SUCCESS) {
            printf("a64x: no room for %u stub words near the image (kr %d)\n", im->nstub, kr);
            no_stubs = true;
        } else {
            stub_mapped = true;
            struct a64x_pager_ref *stub_ref = a64x_pager_ref_new(im, false);
            if (!stub_ref) {
                error = ENOMEM;
            } else {
                struct pager_crypt_info ci = {a64x_stub_page, a64x_pager_end, stub_ref, 0};
                kr =
                    vm_map_apple_protected(map, stub_va, stub_end, (vm_object_offset_t)-1, &ci, CRYPTID_APP_ENCRYPTION);
                if (kr != KERN_SUCCESS) {
                    printf("a64x: stub mapping not translated (kr %d)\n", kr);
                    if (!os_atomic_load(&stub_ref->ended, acquire)) {
                        a64x_image_release(im);
                        a64x_pager_ref_release(stub_ref);
                    }
                    error = EIO;
                }
                a64x_pager_ref_release(stub_ref);
            }
        }
    }
    if (!error) {
        struct a64x_pager_ref *text_ref = a64x_pager_ref_new(im, no_stubs);
        if (!text_ref) {
            error = ENOMEM;
        } else {
            struct pager_crypt_info ci = {a64x_text_page, a64x_pager_end, text_ref, 0};
            kern_return_t kr =
                vm_map_apple_protected(map, exec_va, text_end, (vm_object_offset_t)-1, &ci, CRYPTID_APP_ENCRYPTION);
            if (kr != KERN_SUCCESS) {
                printf("a64x: text not translated (kr %d)\n", kr);
                if (!os_atomic_load(&text_ref->ended, acquire)) {
                    a64x_image_release(im);
                    a64x_pager_ref_release(text_ref);
                }
                error = EIO;
            }
            a64x_pager_ref_release(text_ref);
        }
    }
    if (error) {
        if (stub_mapped) {
            (void)mach_vm_deallocate(map, stub_va, stub_size);
        }
        printf("a64x: %s: translation failed (%d)\n", vp->v_name ? vp->v_name : "?", error);
        a64x_image_release(im);
        return error;
    }
    A64X_INC(a64x_images);
    if (!no_stubs) {
        A64X_ADD(a64x_stub_words, im->nstub);
    }
    a64x_image_release(im);
    return 0;
}

int a64x_load_image(vm_map_t map, struct vnode *vp, off_t slice_offset, const void *lcmds, size_t lcmds_size,
                    int64_t slide)
{
    const struct mach_header_64 *mh = lcmds;
    struct a64x_layout *lay = kalloc_type(struct a64x_layout, Z_WAITOK);
    if (!lay) {
        return a64x_image_kind(mh->cputype, mh->cpusubtype) == A64X_IMAGE_ARM64E ? ENOMEM : 0;
    }
    int error = a64x_parse(lcmds, lcmds_size, slice_offset, lay);
    if (!error) {
        error = a64x_map_image(map, vp, slice_offset, mh, lay, (vm_map_offset_t)(lay->exec_vmaddr + slide));
    } else if (a64x_image_kind(mh->cputype, mh->cpusubtype) != A64X_IMAGE_ARM64E) {
        /* only arm64e must be translated to run; an arm64 image we cannot lay out runs as is */
        error = 0;
    }
    kfree_type(struct a64x_layout, lay);
    return error;
}

int a64x_mmap_exec(vm_map_t map, struct vnode *vp, off_t file_pos, vm_map_offset_t addr, vm_map_size_t size)
{
    /* dyld maps a dylib's __TEXT (file offset 0 of its slice, the Mach-O header) executable */
    struct mach_header_64 mh;
    int resid = 0;
    if (size < PAGE_SIZE ||
        vn_rdwr(UIO_READ, vp, (caddr_t)&mh, sizeof(mh), file_pos, UIO_SYSSPACE, IO_NODELOCKED,
                vfs_context_ucred(vfs_context_kernel()), &resid, current_proc()) ||
        resid) {
        return 0;
    }
    if (mh.magic != MH_MAGIC_64 || a64x_image_kind(mh.cputype, mh.cpusubtype) == A64X_IMAGE_NATIVE) {
        return 0;
    }
    if (mh.reserved == A64X_PRETRANSLATED) {
        A64X_INC(a64x_images_marked);
        return 0;
    }
    size_t lsize = sizeof(mh) + mh.sizeofcmds;
    if (lsize > 256 * 1024) {
        return EBADMACHO;
    }
    void *buf = kalloc_data(lsize, Z_WAITOK);
    struct a64x_layout *lay = kalloc_type(struct a64x_layout, Z_WAITOK);
    int error = (!buf || !lay) ? ENOMEM : 0;
    if (!error) {
        error = vn_rdwr(UIO_READ, vp, buf, (int)lsize, file_pos, UIO_SYSSPACE, IO_NODELOCKED,
                        vfs_context_ucred(vfs_context_kernel()), &resid, current_proc());
    }
    if (!error && resid) {
        error = EBADMACHO;
    }
    if (!error) {
        error = a64x_parse(buf, lsize, file_pos, lay);
    }
    if (!error && (lay->exec_fileoff != (uint64_t)file_pos || MIN(lay->exec_filesize, lay->exec_vmsize) > size)) {
        error = ENOTSUP; /* only a mapping of the whole __TEXT from its start is translated */
    }
    if (!error) {
        error = a64x_map_image(map, vp, file_pos, buf, lay, addr);
    }
    if (lay) {
        kfree_type(struct a64x_layout, lay);
    }
    if (buf) {
        kfree_data(buf, lsize);
    }
    if (error && a64x_image_kind(mh.cputype, mh.cpusubtype) != A64X_IMAGE_ARM64E) {
        return 0; /* plain arm64 runs untranslated rather than not at all */
    }
    return error;
}

/*
 * Plan file (built on the host by tools/a64plan, installed in Preboot, hash in /chosen/a64x-plan-sha256):
 *   header, then code ranges (unslid VM addresses, sorted), then a page index (4 KB pages with planned words, sorted),
 *   then the planned words of each page.
 */
struct a64x_plan_hdr {
    char magic[8]; /* "A64XPLN1" */
    uint8_t cache_uuid[16];
    uint32_t nranges, npages;
    uint64_t ranges_off, pages_off, words_off, size;
};

struct a64x_plan_page {
    uint64_t va;           /* unslid, 4 KB aligned */
    uint32_t first, count; /* into the word array */
};

struct a64x_plan_word {
    uint16_t index; /* word in the page */
    uint16_t pad;
    uint32_t word;
};

static const struct a64x_plan_hdr *a64x_plan;
static vm_size_t a64x_plan_size;
static bool a64x_plan_tried;

#define A64X_PLAN_PATH "/private/preboot/a64x/dyld_shared_cache_arm64e.a64xplan"

static void a64x_plan_load(void)
{
    vnode_t vp = NULLVP;
    vfs_context_t ctx = vfs_context_kernel();
    vm_offset_t buf = 0;
    struct vnode_attr va;
    int error = vnode_open(A64X_PLAN_PATH, FREAD, 0, 0, &vp, ctx);
    if (error) {
        printf("a64x: no cache plan at %s (%d): cache LSE sites will trap\n", A64X_PLAN_PATH, error);
        return;
    }
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    error = vnode_getattr(vp, &va, ctx);
    vm_size_t size = (vm_size_t)va.va_data_size;
    if (!error && (size < sizeof(struct a64x_plan_hdr) || size > (512u << 20))) {
        error = EINVAL;
    }
    if (!error &&
        kmem_alloc(kernel_map, &buf, size, KMA_DATA_SHARED | KMA_PAGEABLE, VM_KERN_MEMORY_FILE) != KERN_SUCCESS) {
        error = ENOMEM;
    }
    for (vm_size_t done = 0; !error && done < size;) {
        int resid = 0, chunk = (int)MIN(size - done, 8u << 20);
        error = vn_rdwr(UIO_READ, vp, (caddr_t)(buf + done), chunk, (off_t)done, UIO_SYSSPACE, 0,
                        vfs_context_ucred(ctx), &resid, current_proc());
        done += (vm_size_t)(chunk - resid);
        if (!error && resid == chunk) {
            error = EIO;
        }
    }
    vnode_close(vp, FREAD, ctx);
    /* the plan decides code: it must be the one the boot payload names */
    if (!error) {
        DTEntry chosen;
        void const *want = NULL;
        unsigned int wsize = 0;
        uint8_t got[SHA256_DIGEST_LENGTH];
        SHA256_CTX sha;
        SHA256_Init(&sha);
        SHA256_Update(&sha, (const void *)buf, size);
        SHA256_Final(got, &sha);
        if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
            SecureDTGetProperty(chosen, "a64x-plan-sha256", &want, &wsize) != kSuccess ||
            wsize != SHA256_DIGEST_LENGTH || bcmp(want, got, SHA256_DIGEST_LENGTH)) {
            printf("a64x: cache plan hash does not match /chosen/a64x-plan-sha256: not used\n");
            error = EAUTH;
        }
    }
    const struct a64x_plan_hdr *h = (const void *)buf;
    if (!error && (bcmp(h->magic, "A64XPLN1", 8) || h->size != size ||
                   h->ranges_off + (uint64_t)h->nranges * sizeof(struct a64x_range) > size ||
                   h->pages_off + (uint64_t)h->npages * sizeof(struct a64x_plan_page) > size || h->words_off > size)) {
        error = EINVAL;
    }
    if (error) {
        if (buf) {
            kmem_free(kernel_map, buf, size);
        }
        return;
    }
    a64x_plan = h;
    a64x_plan_size = size;
    printf("a64x: cache plan %u ranges, %u pages\n", h->nranges, h->npages);
}

struct a64x_cache_map {
    uint64_t fileoff, vmaddr;
};

static const struct a64x_range *plan_ranges(void)
{
    return (const void *)((uintptr_t)a64x_plan + a64x_plan->ranges_off);
}

static bool plan_is_code(void *ctx, uint64_t va)
{
    (void)ctx;
    const struct a64x_range *r = plan_ranges();
    uint32_t lo = 0, hi = a64x_plan->nranges;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (r[mid].hi <= va) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < a64x_plan->nranges && va >= r[lo].lo;
}

static int a64x_cache_page(const void *src, void *dst, unsigned long long off, void *ops)
{
    const struct a64x_cache_map *cm = ops;
    uint64_t va = cm->vmaddr + (off - cm->fileoff);
    const uint32_t *in = src;
    uint32_t *out = dst;
    bcopy(src, dst, A64X_PAGE);
    if (!a64x_plan) {
        return 0;
    }
    struct a64x_code_map code = {NULL, plan_is_code, 0, NULL};
    /* one-word rewrites; stub-needing words stay unless the plan places them */
    (void)a64x_translate_page(in, out, A64X_WORDS, va, &code, NULL, 0, NULL);
    /* PAC failure checks that pass by construction -> b ok (fully inside this page, as the planner assumed) */
    a64x_dead_checks(in, out, A64X_WORDS, va, &code, NULL, NULL);
    /* planned words: stub pieces in those dead checks, and the site branches */
    const struct a64x_plan_page *pages = (const void *)((uintptr_t)a64x_plan + a64x_plan->pages_off);
    const struct a64x_plan_word *words = (const void *)((uintptr_t)a64x_plan + a64x_plan->words_off);
    uint32_t lo = 0, hi = a64x_plan->npages;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (pages[mid].va < va) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < a64x_plan->npages && pages[lo].va == va) {
        const struct a64x_plan_word *w = words + pages[lo].first;
        if ((uintptr_t)(w + pages[lo].count) <= (uintptr_t)a64x_plan + a64x_plan_size) {
            for (uint32_t i = 0; i < pages[lo].count; i++) {
                if (w[i].index < A64X_WORDS) {
                    out[w[i].index] = w[i].word;
                }
            }
        }
    }
    A64X_INC(a64x_cache_pages);
    return 0;
}

static void a64x_cache_map_end(void *ops)
{
    kfree_type(struct a64x_cache_map, ops);
}

/*
 * A cache file translated offline: its cdhash is one of /chosen/a64x-cache-pretranslated's (20-byte CodeDirectory
 * hashes, as trust caches hold them). Every page is validated against that cdhash as any file's, so the file maps as
 * stock XNU maps a cache: no pager, no plan.
 */
static uint32_t a64x_cache_pretranslated_logged;

bool a64x_cache_pretranslated(struct vnode *vp)
{
    DTEntry chosen;
    const void *list;
    unsigned int size;
    if (vp == NULLVP || SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "a64x-cache-pretranslated", &list, &size) != kSuccess || size % CS_CDHASH_LEN) {
        return false;
    }
    struct cs_blob *blob = ubc_cs_blob_get(vp, CPU_TYPE_ANY, CPU_SUBTYPE_ANY, 0);
    if (blob == NULL) {
        return false;
    }
    for (unsigned int at = 0; at < size; at += CS_CDHASH_LEN) {
        if (memcmp((const uint8_t *)list + at, blob->csb_cdhash, CS_CDHASH_LEN) == 0) {
            if (!os_atomic_xchg(&a64x_cache_pretranslated_logged, 1, relaxed)) {
                printf("a64x: shared cache translated offline (%u cdhashes listed): mapped stock\n",
                       size / CS_CDHASH_LEN);
            }
            return true;
        }
    }
    return false;
}

void *a64x_shared_cache_pager(void *file_object, uint64_t file_offset, uint64_t size, uint64_t vmaddr, struct vnode *vp)
{
    (void)vp;
    lck_mtx_lock(&a64x_plan_lock);
    if (!a64x_plan_tried) {
        a64x_plan_tried = true;
        a64x_plan_load();
    }
    lck_mtx_unlock(&a64x_plan_lock);
    struct a64x_cache_map *cm = kalloc_type(struct a64x_cache_map, Z_WAITOK);
    if (!cm) {
        return MEMORY_OBJECT_NULL;
    }
    cm->fileoff = file_offset;
    cm->vmaddr = vmaddr;
    struct pager_crypt_info ci = {a64x_cache_page, a64x_cache_map_end, cm, 0};
    memory_object_t mo = apple_protect_pager_setup((vm_object_t)file_object, file_offset, file_offset, &ci, 0,
                                                   vm_map_round_page(size, PAGE_MASK), TRUE);
    if (mo == MEMORY_OBJECT_NULL) {
        kfree_type(struct a64x_cache_map, cm);
    }
    return mo;
}

extern int a64x_copyio_rmw(user_addr_t uaddr, uint32_t size, uint32_t op, uint64_t operand, uint64_t *old);
extern int a64x_copyio_cas(user_addr_t uaddr, uint32_t size, uint64_t expected, uint64_t desired, uint64_t *old);
extern int a64x_copyio_casp(user_addr_t uaddr, uint64_t e0, uint64_t e1, uint64_t d0, uint64_t d1, uint64_t *o0,
                            uint64_t *o1);
extern bool a64x_pc_is_jit(user_addr_t pc);
extern bool a64x_user_neon_d(uint32_t regno, uint64_t *out);
extern int switch_user_cache_maintenance(user_addr_t va, vm_size_t len, uint32_t op);
extern kern_return_t exception_triage(exception_type_t exception, mach_exception_data_t code,
                                      mach_msg_type_number_t codeCnt);

static uint64_t reg(arm_saved_state_t *s, uint32_t r)
{
    return r == 31 ? 0 : get_saved_state_reg(s, r);
}

static void set_reg(arm_saved_state_t *s, uint32_t r, uint64_t v)
{
    if (r != 31) {
#if XNU_12377_121_6
        set_user_saved_state_reg(s, r, v);
#else
        set_saved_state_reg(s, r, v);
#endif
    }
}

static void set_pc(arm_saved_state_t *s, uint64_t pc)
{
#if XNU_12377_121_6
    set_user_saved_state_pc(s, (register_t)pc);
#else
    set_saved_state_pc(s, (register_t)pc);
#endif
}

static void set_lr(arm_saved_state_t *s, uint64_t lr)
{
#if XNU_12377_121_6
    set_user_saved_state_lr(s, (register_t)lr);
#else
    set_saved_state_lr(s, (register_t)lr);
#endif
}

static void set_nzcv_z(arm_saved_state_t *s, bool z)
{
#if XNU_12377_121_6
    mask_user_saved_state_cpsr(s, z ? PSR64_Z : 0, PSR64_NZCV_MASK);
#else
    mask_saved_state_cpsr(s, z ? PSR64_Z : 0, PSR64_NZCV_MASK);
#endif
}

static bool a64x_jit_run_stop(uint32_t insn)
{
    return insn == 0 || a64x_unallocated(insn) || a64x_ends_code(insn) || (insn & 0xFF000000u) == 0xD4000000u;
}

/*
 * Patch neighboring 1:1-rewritable words in the same straight-line code run around a MAP_JIT trap, stopping strictly at
 * terminators/unallocated/zero words so inline constant pools are never touched.
 */
static uint64_t a64x_jit_patch_run(user_addr_t pc, uint32_t w, user_addr_t *lo_io, user_addr_t *hi_io)
{
    uint32_t buf[128];
    user_addr_t pg_lo = pc & ~(user_addr_t)(A64X_PAGE - 1);
    user_addr_t pg_hi = pg_lo + A64X_PAGE;
    user_addr_t win_lo = pc >= pg_lo + 256 ? pc - 256 : pg_lo;
    user_addr_t win_hi = pc + 256 <= pg_hi ? pc + 256 : pg_hi;
    uint32_t nwords = (uint32_t)((win_hi - win_lo) / 4);
    if (nwords == 0 || nwords > 128 || copyin(win_lo, buf, (size_t)nwords * 4) != 0) {
        return 0;
    }
    uint32_t idx = (uint32_t)((pc - win_lo) / 4);
    uint64_t extra = 0;

    for (uint32_t k = idx; k > 0; k--) {
        uint32_t nw = buf[k - 1];
        if (a64x_jit_run_stop(nw)) {
            break;
        }
        uint32_t rew = 0;
        if (a64x_rewrite1(nw, &rew) && rew != nw) {
            user_addr_t va = win_lo + 4ull * (k - 1);
            uint64_t old = 0;
            if (a64x_copyio_cas(va, 2, nw, rew, &old) != 0) {
                break;
            }
            if ((uint32_t)old == nw) {
                extra++;
            }
            if (va < *lo_io) {
                *lo_io = va;
            }
        }
    }
    if (!a64x_jit_run_stop(w)) {
        for (uint32_t k = idx + 1; k < nwords; k++) {
            uint32_t nw = buf[k];
            if (nw == 0 || a64x_unallocated(nw) || (nw & 0xFF000000u) == 0xD4000000u) {
                break;
            }
            uint32_t rew = 0;
            if (a64x_rewrite1(nw, &rew) && rew != nw) {
                user_addr_t va = win_lo + 4ull * k;
                uint64_t old = 0;
                if (a64x_copyio_cas(va, 2, nw, rew, &old) != 0) {
                    break;
                }
                if ((uint32_t)old == nw) {
                    extra++;
                }
                if (va + 4 > *hi_io) {
                    *hi_io = va + 4;
                }
            }
            if (a64x_ends_code(nw)) {
                break;
            }
        }
    }
    return extra;
}

int a64x_emulate_user(arm_saved_state_t *state, uint32_t w)
{
    enum a64x_class c = a64x_classify(w);
    user_addr_t pc = get_saved_state_pc(state);
    uint32_t out = 0;
    bool is_jit = false;

    if (!(pc & 3) && a64x_rewrite1(w, &out)) {
        is_jit = a64x_pc_is_jit(pc);
        if (is_jit) {
            uint64_t patched_old = 0;
            if (a64x_copyio_cas(pc, 2, w, out, &patched_old) == 0) {
                user_addr_t sync_lo = pc, sync_hi = pc + sizeof(uint32_t);
                uint64_t extra = a64x_jit_patch_run(pc, w, &sync_lo, &sync_hi);
                if (switch_user_cache_maintenance(sync_lo, (vm_size_t)(sync_hi - sync_lo), SWITCH_UCM_SYNC_I) == 0) {
                    uint64_t patched_count = extra + ((uint32_t)patched_old == w ? 1u : 0u);
                    if (patched_count) {
                        A64X_ADD(a64x_jit_patches, patched_count);
                    }
                    switch_a64x_trap_noted(c, true);
                    return 1;
                }
            }
        }
    } else if (!(pc & 3) && a64x_xnu_is_stub_class(c, w)) {
        is_jit = a64x_pc_is_jit(pc);
        if (is_jit && a64x_jit_patch_stub(pc, w)) {
            A64X_INC(a64x_jit_patches);
            switch_a64x_trap_noted(c, true);
            return 1;
        }
    }

    uint32_t rs = (w >> 16) & 31, rn = (w >> 5) & 31, rt = w & 31, size = w >> 30;
    user_addr_t addr = rn == 31 ? get_saved_state_sp(state) : get_saved_state_reg(state, rn);
    user_addr_t fault_addr = addr;
    uint64_t old = 0, old2 = 0;
    int error;

    switch (c) {
    case A64X_LSE_LDOP:
    case A64X_LSE_SWP: {
        uint32_t op = (w & (1u << 15)) ? 8 : (w >> 12) & 7;
        error = a64x_copyio_rmw(addr, size, op, reg(state, rs), &old);
        if (!error) {
            set_reg(state, rt, old);
        }
        break;
    }
    case A64X_LSE_CAS:
        error = a64x_copyio_cas(addr, size, reg(state, rs), reg(state, rt), &old);
        if (!error) {
            set_reg(state, rs, old);
        }
        break;
    case A64X_LSE_CASP:
        if ((rs & 1) || (rt & 1)) {
            return 0;
        }
        if (w & (1u << 30)) {
            error = a64x_copyio_casp(addr, reg(state, rs), reg(state, rs + 1), reg(state, rt), reg(state, rt + 1), &old,
                                     &old2);
            if (!error) {
                set_reg(state, rs, old);
                set_reg(state, rs + 1, old2);
            }
        } else {
            /* 32-bit pair = one 64-bit compare-and-swap (little-endian: first register is the low word) */
            uint64_t e = (reg(state, rs) & 0xFFFFFFFFull) | (reg(state, rs + 1) << 32);
            uint64_t d = (reg(state, rt) & 0xFFFFFFFFull) | (reg(state, rt + 1) << 32);
            error = a64x_copyio_cas(addr, 3, e, d, &old);
            if (!error) {
                set_reg(state, rs, old & 0xFFFFFFFFull);
                set_reg(state, rs + 1, old >> 32);
            }
        }
        break;
    case A64X_JSCVT: {
        uint64_t bits = 0;
        if (!a64x_user_neon_d(rn, &bits)) {
            return 0;
        }
        uint32_t res = 0;
        bool exact = a64x_eval_jscvt(bits, &res);
        set_reg(state, rt, res);
        set_nzcv_z(state, exact);
        error = 0;
        break;
    }
    case A64X_PAC_LDRA: {
        int32_t imm = 0;
        bool wb = false;
        uint64_t val = 0;
        a64x_decode_ldra(w, &imm, &wb);
        user_addr_t ea = addr + (int64_t)imm;
        user_addr_t load_ea = (ea & (1ull << 55)) ? ea : (ea & ~0xFF00000000000000ull);
        fault_addr = load_ea;
        /* Single-copy atomic 64-bit load on 8-byte-aligned addresses; LDRAA/LDRAB allows unaligned loads. */
        error = (load_ea & 7) == 0 ? copyin_atomic64(load_ea, &val) : copyin(load_ea, &val, sizeof(val));
        if (!error) {
            if (wb) {
                if (rn == 31) {
                    set_saved_state_sp(state, (register_t)ea);
                } else {
                    set_reg(state, rn, ea);
                }
            }
            set_reg(state, rt, val);
        }
        break;
    }
    case A64X_RCPC_LDAPR: {
        uint32_t bytes = 1u << size;
        uint64_t val = 0;
        if (bytes == 8 && (addr & 7) == 0) {
            error = copyin_atomic64(addr, &val);
        } else if (bytes == 4 && (addr & 3) == 0) {
            uint32_t v32 = 0;
            error = copyin_atomic32(addr, &v32);
            val = v32;
        } else {
            error = copyin(addr, &val, bytes);
        }
        if (!error) {
            __builtin_arm_dmb(DMB_ISHLD);
            set_reg(state, rt, val);
        }
        break;
    }
    case A64X_LOR: {
        uint32_t bytes = 1u << size;
        if (w & (1u << 22)) {
            uint64_t val = 0;
            if (bytes == 8 && (addr & 7) == 0) {
                error = copyin_atomic64(addr, &val);
            } else if (bytes == 4 && (addr & 3) == 0) {
                uint32_t v32 = 0;
                error = copyin_atomic32(addr, &v32);
                val = v32;
            } else {
                error = copyin(addr, &val, bytes);
            }
            if (!error) {
                __builtin_arm_dmb(DMB_ISHLD);
                set_reg(state, rt, val);
            }
        } else {
            uint64_t val = reg(state, rt);
            __builtin_arm_dmb(DMB_ISH);
            if (bytes == 8 && (addr & 7) == 0) {
                error = copyout_atomic64(val, addr);
            } else if (bytes == 4 && (addr & 3) == 0) {
                error = copyout_atomic32((uint32_t)val, addr);
            } else {
                error = copyout(&val, addr, bytes);
            }
        }
        break;
    }
    case A64X_DPB: {
        user_addr_t va = (user_addr_t)reg(state, rt);
        fault_addr = va;
        error = switch_user_cache_maintenance(va, 1, SWITCH_UCM_DC_CVAC);
        break;
    }
    case A64X_SB:
        __builtin_arm_dsb(DSB_NSH);
        __builtin_arm_isb(ISB_SY);
        error = 0;
        break;
    case A64X_PAC_DP:
    case A64X_PAC_XPAC:
        if (!is_jit) {
            goto unhandled;
        }
        error = 0;
        break;
    case A64X_PAC_PACGA: {
        if (!is_jit) {
            goto unhandled;
        }
        if (rt != 31) {
            uint64_t xn = rn == 31 ? 0 : reg(state, rn);
            uint64_t xm = rs == 31 ? get_saved_state_sp(state) : reg(state, rs);
            set_reg(state, rt, a64x_eval_pacga(xn, xm));
        }
        error = 0;
        break;
    }
    case A64X_PAC_RET:
        if (!is_jit) {
            goto unhandled;
        }
        set_pc(state, get_saved_state_lr(state));
        A64X_INC(a64x_traps);
        switch_a64x_trap_noted(c, false);
        return 1;
    case A64X_PAC_BR:
        if (!is_jit) {
            goto unhandled;
        }
        set_pc(state, reg(state, rn));
        A64X_INC(a64x_traps);
        switch_a64x_trap_noted(c, false);
        return 1;
    case A64X_PAC_BLR: {
        if (!is_jit) {
            goto unhandled;
        }
        uint64_t target = reg(state, rn);
        set_lr(state, pc + 4);
        set_pc(state, target);
        A64X_INC(a64x_traps);
        switch_a64x_trap_noted(c, false);
        return 1;
    }
    default:
    unhandled:
        {
            A64X_INC(a64x_traps_unhandled);
            static int logged;
            if (logged < 32) {
                logged++;
                printf("a64x: %s[%d] pc 0x%llx: %08x (%s) not emulated\n", current_proc()->p_comm,
                       proc_getpid(current_proc()), pc, w, a64x_class_name(c));
            }
            return 0;
        }
    }
    if (error) {
        if (error == EFAULT) {
            mach_exception_data_type_t codes[2] = {KERN_INVALID_ADDRESS, (mach_exception_data_type_t)fault_addr};
            exception_triage(EXC_BAD_ACCESS, codes, 2);
            __builtin_unreachable();
        }
        return 0;
    }
#if XNU_12377_121_6
    add_user_saved_state_pc(state, 4);
#else
    add_saved_state_pc(state, 4);
#endif
    A64X_INC(a64x_traps);
    switch_a64x_trap_noted(c, false);
    return 1;
}

SYSCTL_NODE(_kern, OID_AUTO, a64x, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, 0, "arm64e translation");
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
SYSCTL_QUAD(_kern_a64x, OID_AUTO, images, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_images, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, text_pages, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_pages, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, cache_pages, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_cache_pages, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, stub_words, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_stub_words, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, stub_mismatch, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_mismatch, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, traps, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_traps, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, traps_unhandled, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_traps_unhandled,
            "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, jit_patches, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_jit_patches, "");
/* arm64 images that needed nothing (mapped as is) and images marked as built for this core */
SYSCTL_QUAD(_kern_a64x, OID_AUTO, images_native, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_images_native, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, images_marked, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_images_marked, "");
/* images of installed staged system apps mapped from the pretranslated tree */
SYSCTL_QUAD(_kern_a64x, OID_AUTO, images_installed, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_images_installed,
            "");
/* words of __text found to be data (assembler tables) and left untranslated */
SYSCTL_QUAD(_kern_a64x, OID_AUTO, island_words, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_island_words, "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, image_cache_hits, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &a64x_image_cache_hits,
            "");
SYSCTL_QUAD(_kern_a64x, OID_AUTO, image_cache_misses, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &a64x_image_cache_misses, "");
#endif

bool switch_a64x_mmap_refused(vm_map_t map, struct vnode *vp, off_t file_pos, vm_map_offset_t addr, vm_map_size_t size)
{
    if (a64x_mmap_exec(map, vp, file_pos, addr, size) != 0) {
        (void)mach_vm_deallocate(map, addr, size);
        return true;
    }
    return false;
}

#endif /* CONFIG_A64X */
