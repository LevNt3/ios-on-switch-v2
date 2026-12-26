/*
 * a64plan2: translation plan for an arm64e dyld shared cache, second generation.
 *
 * Stub space comes from dead PAC failure checks inside the cache text (a64x_dead_checks: 3-word LR-check holes,
 * 5-word pointer-check holes). Per site, in this order:
 *   1. x30 dead at the site -> `BL shared` + `RET`: one stub per (instruction word, register set) per 128 MB window,
 *      shared by every site in range.
 *   2. a per-site stub (`B stub` ... `B site+4`) in ONE hole within +-128 MB if it fits (no extra branch),
 *   3. else split over holes of one 1 MB bin (each piece ends with `B next`),
 *   4. else through a veneer: site -> `B` in a hole up to 128 MB away -> stub up to 128 MB beyond -> back the same way.
 * Hot libraries are planned first. Sites that still fail keep their word (kernel trap path).
 *
 *   a64plan2 [-o PLAN] [-d DUMP_DISTINCT] DIR/dyld_shared_cache_arm64e
 */
#include "../a64x/a64x.h"
#include "../macho/macho_util.h"
#include "../macho/splice.h"
#include "../macho/stub_split.h"
#include "../opt/a64opt.h"
#include "../opt/a64opt_clonemap.h"
#include "../opt/bolt_pack.h"
#include "tool_util.h"
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline uint16_t u16(const uint8_t *p, uint64_t o)
{
    return a64x_rd16(p + o);
}

static inline uint32_t u32(const uint8_t *p, uint64_t o)
{
    return a64x_rd32(p + o);
}

static inline uint64_t u64(const uint8_t *p, uint64_t o)
{
    return a64x_rd64(p + o);
}

#define mapfile             a64x_mapfile
#define abs_diff_u64        a64x_abs_diff_u64
#define enc_bl              a64x_enc_bl
#define shared_dead_mask    a64x_shared_dead_mask
#define shared_gvar         a64x_shared_gvar
#define vtemps_of           a64x_vtemps_of
#define has_backward_branch a64x_has_backward_branch
#define dead_check_len      a64x_dead_check_len

struct fmap {
    uint64_t addr, size, off;
    int file;
    uint32_t prot;
};
static struct fmap fm[4096];
static int nfm;
static const uint8_t *fb[512];
static uint64_t fsz[512];
static uint8_t *codebits[512], *hotbits[512], *chk_head[512], *chk_body[512], *inline_bits[512], *splice_bits[512],
    *extrefbits[512];

struct vrange {
    uint64_t lo, hi;
};

struct sec {
    uint64_t lo, hi;
    char name[34];
};
static struct sec *secs;
static size_t nsecs, capsecs;

static int cmp_sec(const void *x, const void *y)
{
    const struct sec *a = x, *b = y;
    return a->lo < b->lo ? -1 : a->lo > b->lo;
}
static struct vrange *vr;
static size_t nvr, capvr;
static const char *const hot_images[] = {"/usr/lib/system/",
                                         "/usr/lib/libobjc",
                                         "/usr/lib/libc++",
                                         "/usr/lib/swift/libswiftCore.dylib",
                                         "/usr/lib/libSystem",
                                         "/usr/lib/libz",
                                         "/Frameworks/CoreFoundation.framework/",
                                         "/Frameworks/Foundation.framework/",
                                         "/Frameworks/QuartzCore.framework/",
                                         "/UIKitCore.framework/",
                                         "/Frameworks/CoreGraphics.framework/",
                                         "/Frameworks/IOKit.framework/",
                                         "/Frameworks/Metal.framework/",
                                         "/IOSurface.framework/",
                                         "/BackBoardServices.framework/",
                                         "/FrontBoardServices.framework/",
                                         "/FrontBoard.framework/",
                                         "/SpringBoard",
                                         "/BaseBoard.framework/",
                                         "/RunningBoardServices.framework/",
                                         "/CoreText.framework/",
                                         "/libxpc",
                                         "/Security.framework/",
                                         "/CFNetwork.framework/",
                                         "/ImageIO.framework/",
                                         "/libsqlite3",
                                         "/CoreServices.framework/",
                                         "/MobileCoreServices.framework/",
                                         "/UIFoundation.framework/",
                                         "/libswiftDispatch",
                                         "/libswift_Concurrency",
                                         "/libswiftSynchronization",
                                         "/SwiftUI.framework/",
                                         "/SwiftUICore.framework/",
                                         "/RenderBox.framework/",
                                         "/AttributeGraph.framework/",
                                         "/CoreUI.framework/",
                                         "/CoreImage.framework/",
                                         "/FontServices.framework/",
                                         "/BoardServices.framework/",
                                         "/BackBoardHIDEventFoundation.framework/",
                                         "/BackBoardHIDTouchEventProcessor.framework/",
                                         "/ChronoUIServices.framework/",
                                         "/ControlCenterUI.framework/",
                                         "/libdyld",
                                         NULL};

static bool is_hot_image(const char *ipath)
{
    if (!ipath)
        return false;
    for (int h = 0; hot_images[h]; h++)
        if (strstr(ipath, hot_images[h]))
            return true;
    return false;
}

static bool has_function_start(uint64_t lo, uint64_t size);

static void mark_code(const uint8_t *m)
{
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint64_t addr = u64(m + img_off + 32 * i, 0);
        const char *ipath = (const char *)(m + u32(m + img_off + 32 * i, 24));
        bool hot = is_hot_image(ipath);
        int hf = -1;
        uint64_t hoff = 0;
        for (int q = 0; q < nfm; q++)
            if (addr >= fm[q].addr && addr < fm[q].addr + fm[q].size) {
                hf = fm[q].file;
                hoff = fm[q].off + addr - fm[q].addr;
            }
        if (hf < 0)
            continue;
        const uint8_t *mh = fb[hf] + hoff;
        uint32_t ncmds = u32(mh, 16);
        const uint8_t *lc = mh + 32;
        for (uint32_t c = 0; c < ncmds; c++) {
            if (u32(lc, 0) == 0x19 && (u32(lc, 60) & 4)) {
                uint32_t ns = u32(lc, 64);
                for (uint32_t k = 0; k < ns; k++) {
                    const uint8_t *sp = lc + 72 + 80 * k;
                    uint64_t sa = u64(sp, 32), ss = u64(sp, 40);
                    uint32_t flags = u32(sp, 64);
                    enum a64x_sect_kind sk = a64x_classify_exec_section((const char *)sp, sa, ss, flags);
                    if (sk == A64X_SECT_DATA || (sk == A64X_SECT_CANDIDATE && !has_function_start(sa, ss)))
                        continue;
                    if (nvr == capvr) {
                        capvr = capvr ? capvr * 2 : 65536;
                        vr = realloc(vr, capvr * sizeof(*vr));
                    }
                    vr[nvr].lo = sa;
                    vr[nvr].hi = sa + ss;
                    nvr++;
                    if (nsecs == capsecs) {
                        capsecs = capsecs ? capsecs * 2 : 65536;
                        secs = realloc(secs, capsecs * sizeof(*secs));
                    }
                    secs[nsecs].lo = sa;
                    secs[nsecs].hi = sa + ss;
                    snprintf(secs[nsecs].name, sizeof(secs[nsecs].name), "%.16s,%.16s", (const char *)(sp + 16),
                             (const char *)sp);
                    nsecs++;
                    for (int q = 0; q < nfm; q++)
                        if (sa >= fm[q].addr && sa + ss <= fm[q].addr + fm[q].size) {
                            uint64_t fo = fm[q].off + sa - fm[q].addr;
                            for (uint64_t x = fo / 4; x < (fo + ss) / 4; x++) {
                                codebits[fm[q].file][x >> 3] |= 1 << (x & 7);
                                if (hot)
                                    hotbits[fm[q].file][x >> 3] |= 1 << (x & 7);
                            }
                        }
                }
            }
            lc += u32(lc, 4);
        }
    }
}

/*
 * TEXT_STUBS mappings (dyld_cache_mapping_and_slide_info flag 1 << 3) hold the cross-image stubs of the text next
 * to them (adrp/add/ldr/braa): code that belongs to no image's sections.
 */
static void mark_stub_mappings(int nfiles)
{
    for (int f = 0; f < nfiles; f++) {
        uint32_t so = u32(fb[f], 0x138), sc = u32(fb[f], 0x13C);
        for (uint32_t i = 0; i < sc; i++) {
            const uint8_t *e = fb[f] + so + 56 * i;
            uint64_t addr = u64(e, 0), size = u64(e, 8), off = u64(e, 16);
            if (!(u64(e, 40) & (1u << 3)))
                continue;
            if (nvr == capvr) {
                capvr = capvr ? capvr * 2 : 65536;
                vr = realloc(vr, capvr * sizeof(*vr));
            }
            vr[nvr++] = (struct vrange){addr, addr + size};
            if (nsecs == capsecs) {
                capsecs = capsecs ? capsecs * 2 : 65536;
                secs = realloc(secs, capsecs * sizeof(*secs));
            }
            secs[nsecs].lo = addr;
            secs[nsecs].hi = addr + size;
            snprintf(secs[nsecs].name, sizeof(secs[nsecs].name), "[TEXT_STUBS]");
            nsecs++;
            for (uint64_t x = off / 4; x < (off + size) / 4; x++)
                codebits[f][x >> 3] |= 1 << (x & 7);
        }
    }
}

/* every function start of every image (LC_FUNCTION_STARTS, read through the cache's LINKEDIT mapping) */
static uint64_t *fstarts;
static size_t nfstarts, capfs;
static int map_of(uint64_t va);

static const uint8_t *vmptr(uint64_t va, uint64_t len)
{
    int q = map_of(va);
    if (q < 0 || va + len > fm[q].addr + fm[q].size)
        return NULL;
    return fb[fm[q].file] + fm[q].off + (va - fm[q].addr);
}

static void load_function_starts(const uint8_t *m)
{
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint64_t addr = u64(m + img_off + 32 * i, 0);
        const uint8_t *mh = vmptr(addr, 32);
        if (!mh)
            continue;
        uint32_t ncmds = u32(mh, 16);
        const uint8_t *lc = mh + 32;
        uint64_t text_vm = 0, le_vm = 0, le_fo = 0;
        uint32_t fs_off = 0, fs_size = 0;
        for (uint32_t c = 0; c < ncmds; c++) {
            uint32_t cmd = u32(lc, 0);
            if (cmd == 0x19) {
                if (!memcmp(lc + 8, "__TEXT\0", 7))
                    text_vm = u64(lc, 24);
                if (!memcmp(lc + 8, "__LINKEDIT", 10)) {
                    le_vm = u64(lc, 24);
                    le_fo = u64(lc, 40);
                }
            } else if (cmd == 0x26) {
                fs_off = u32(lc, 8);
                fs_size = u32(lc, 12);
            }
            lc += u32(lc, 4);
        }
        if (!fs_size || !le_vm)
            continue;
        const uint8_t *data = vmptr(le_vm + (fs_off - le_fo), fs_size);
        if (!data)
            continue;
        uint64_t cur = text_vm;
        for (uint32_t q = 0; q < fs_size;) {
            uint64_t v = 0;
            if (!a64x_read_uleb128(data, fs_size, &q, &v) || !v || v > UINT64_MAX - cur)
                break;
            cur += v;
            if (nfstarts == capfs) {
                capfs = capfs ? capfs * 2 : 1 << 22;
                fstarts = realloc(fstarts, capfs * sizeof(uint64_t));
            }
            fstarts[nfstarts++] = cur;
        }
    }
    qsort(fstarts, nfstarts, sizeof(uint64_t), a64x_cmp_u64);
    printf("function starts: %zu\n", nfstarts);
}

static bool has_function_start(uint64_t lo, uint64_t size)
{
    size_t l = 0, r = nfstarts;
    while (l < r) {
        size_t mid = (l + r) / 2;
        if (fstarts[mid] < lo)
            l = mid + 1;
        else
            r = mid;
    }
    for (; l < nfstarts && fstarts[l] - lo < size; l++)
        if ((fstarts[l] & 3u) == 0u)
            return true;
    return false;
}

/* [start, end) of the function holding va, or 0 if unknown */
static uint64_t function_of(uint64_t va, uint64_t *end)
{
    size_t lo = 0, hi = nfstarts;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (fstarts[mid] <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return 0;
    *end = lo < nfstarts ? fstarts[lo] : va + 4;
    return fstarts[lo - 1];
}

static int map_of(uint64_t va)
{
    for (int q = 0; q < nfm; q++)
        if (va >= fm[q].addr && va < fm[q].addr + fm[q].size)
            return q;
    return -1;
}

static bool plan_is_code(void *ctx, uint64_t va)
{
    (void)ctx;
    int q = map_of(va);
    if (q < 0)
        return false;
    uint64_t x = (fm[q].off + va - fm[q].addr) / 4;
    return codebits[fm[q].file][x >> 3] & (1 << (x & 7));
}

static uint8_t *refbits[512];

static bool plan_is_target(void *ctx, uint64_t va)
{
    (void)ctx;
    int q = map_of(va);
    if (q < 0)
        return false;
    uint64_t x = (fm[q].off + va - fm[q].addr) / 4;
    return refbits[fm[q].file] && (refbits[fm[q].file][x >> 3] & (1 << (x & 7)));
}
static const struct a64x_code_map plan_code_map = {NULL, plan_is_code, 0, plan_is_target};

static uint32_t word_at(uint64_t va)
{
    int q = map_of(va);
    return q < 0 ? 0 : u32(fb[fm[q].file], fm[q].off + va - fm[q].addr);
}

static uint8_t *reachbits[512];
static uint64_t *dic_lo, *dic_hi;
static size_t ndic, capdic;

static void load_data_in_code(const uint8_t *m)
{
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint64_t addr = u64(m + img_off + 32 * i, 0);
        const uint8_t *mh = vmptr(addr, 32);
        if (!mh)
            continue;
        uint32_t ncmds = u32(mh, 16);
        const uint8_t *lc = mh + 32;
        uint64_t le_vm = 0, le_fo = 0;
        uint32_t off = 0, size = 0;
        for (uint32_t c = 0; c < ncmds; c++) {
            if (u32(lc, 0) == 0x19 && !memcmp(lc + 8, "__LINKEDIT", 10)) {
                le_vm = u64(lc, 24);
                le_fo = u64(lc, 40);
            }
            if (u32(lc, 0) == 0x29) {
                off = u32(lc, 8);
                size = u32(lc, 12);
            }
            lc += u32(lc, 4);
        }
        if (!size || !le_vm)
            continue;
        const uint8_t *d = vmptr(le_vm + (off - le_fo), size);
        if (!d)
            continue;
        for (uint32_t k = 0; k + 8 <= size; k += 8) {
            if (ndic == capdic) {
                capdic = capdic ? capdic * 2 : 65536;
                dic_lo = realloc(dic_lo, capdic * 8);
                dic_hi = realloc(dic_hi, capdic * 8);
            }
            dic_lo[ndic] = addr + u32(d, k);
            dic_hi[ndic] = addr + u32(d, k) + (u32(d, k + 4) & 0xFFFF);
            ndic++;
        }
    }
    printf("data-in-code ranges: %zu\n", ndic);
}

static bool in_dic(uint64_t va)
{
    for (size_t i = 0; i < ndic; i++)
        if (va >= dic_lo[i] && va < dic_hi[i])
            return true;
    return false;
}

/* landing pads: __unwind_info's LSDA index, then each LSDA's call-site table (offsets from the function start) */
static uint64_t *lpads;
static size_t nlpads, caplpads;
static uint64_t n_lsda, n_lsda_bad;

static void push_lpad(void *ctx, uint64_t va)
{
    (void)ctx;
    if (nlpads == caplpads) {
        caplpads = caplpads ? caplpads * 2 : 1 << 20;
        lpads = realloc(lpads, caplpads * 8);
    }
    lpads[nlpads++] = va;
}

static void load_landing_pads(const uint8_t *m)
{
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint64_t base = u64(m + img_off + 32 * i, 0);
        const uint8_t *mh = vmptr(base, 32);
        if (!mh)
            continue;
        uint64_t ui = 0, uisz = 0;
        if (!a64x_macho_find_sect(mh, u32(mh, 16), "__TEXT", "__unwind_info", &ui, &uisz, NULL) || !ui)
            continue;
        const uint8_t *u = vmptr(ui, uisz);
        uint32_t l0 = 0, l1 = 0;
        if (!a64x_unwind_lsda_range(u, uisz, &l0, &l1))
            continue;
        for (uint32_t o = l0; o + 8 <= l1; o += 8) {
            uint64_t fstart = base + u32(u, o), lsda = base + u32(u, o + 4);
            const uint8_t *p = vmptr(lsda, 16);
            if (!p) {
                n_lsda_bad++;
                continue;
            }
            int q = map_of(lsda);
            const uint8_t *end = fb[fm[q].file] + fm[q].off + fm[q].size;
            n_lsda++;
            if (!a64x_lsda_walk_lpads(p, end, fstart, lsda, push_lpad, NULL))
                n_lsda_bad++;
        }
    }
    printf("landing pads: %zu from %llu LSDAs (%llu unreadable)\n", nlpads, (unsigned long long)n_lsda,
           (unsigned long long)n_lsda_bad);
}

static uint64_t n_indirect_br, n_jt, n_jt_targets, n_jt_unresolved;

/* The targets of the arm64e hardened jump table whose BR is at va (a64x_jump_table): how many were pushed, 0 for an
 * unresolved one, -1 if va is no such dispatch. */
static int jump_table(uint64_t va, uint64_t **stack, size_t *sp, size_t *cap)
{
    uint32_t w[9];
    for (int k = 0; k < 9; k++)
        w[k] = word_at(va - 4 * (8 - k));
    uint64_t table, bse, n;
    if (!a64x_jump_table(w, va, &table, &bse, &n))
        return -1;
    const uint8_t *t = n ? vmptr(table, 4 * n) : NULL;
    if (!t)
        return 0;
    for (uint64_t i = 0; i < n; i++) {
        int32_t d;
        memcpy(&d, t + 4 * i, 4);
        if (*sp == *cap) {
            *cap *= 2;
            *stack = realloc(*stack, *cap * 8);
        }
        (*stack)[(*sp)++] = bse + (int64_t)d;
    }
    return (int)n;
}

/* a word no A12-class code can hold: unallocated top-level groups, non-zero reserved space, SVE/SME, Apple AMX */
static bool impossible_word(uint32_t w)
{
    uint32_t op0 = (w >> 25) & 0xF;
    return (op0 == 0 && (w >> 16)) || op0 == 1 || op0 == 2 || op0 == 3;
}

/*
 * Unallocated in every A-profile ISA up to v9.6 (SVE/SME/AMX are allocated: real code for newer cores sits behind feature
 * checks in functions A12-class cores also run): the top-level groups 0001 and 0011, and the reserved group without SME
 * (bit 31 clear) other than UDF and Apple's AMX page.
 */
static bool unallocated_word(uint32_t w)
{
    uint32_t op0 = (w >> 25) & 0xF;
    return op0 == 1 || op0 == 3 || (op0 == 0 && !(w >> 31) && (w >> 16) && (w & 0xFFFFF000u) != 0x00201000u);
}

static uint8_t *fsbits[512];
static uint64_t n_roots_rejected;
#define BITV(b, x) ((b)[(x) >> 3] & (1 << ((x) & 7)))

static bool va_index(uint64_t va, int *f, uint64_t *x)
{
    int q = map_of(va);
    if (q < 0)
        return false;
    *f = fm[q].file;
    *x = (fm[q].off + va - fm[q].addr) / 4;
    return true;
}

static bool is_terminator(uint32_t e)
{
    return (e & 0xFFE0001Fu) == 0xD4200000u || (e & 0xFFFF0000u) == 0 || e == 0xD65F03C0u ||
           (e & 0xFFFFFC1Fu) == 0xD61F0000u || (e & 0xFC000000u) == 0x14000000u;
}

/*
 * A function start is taken as code only if its first straight-line run (to the first terminator, the next function start, or
 * 64 words) holds no word that A12-class code cannot hold: assembler data tables in __text carry symbols, hence starts.
 */
static bool probe_root(uint64_t va)
{
    int f;
    uint64_t x;
    if (!va_index(va, &f, &x))
        return false;
    for (int k = 0; k < 64; k++, x++) {
        if (!BITV(codebits[f], x))
            return k > 0;
        if (k && BITV(fsbits[f], x))
            return true;
        uint32_t e = u32(fb[f], 4 * x), c;
        if (unallocated_word(e))
            return false;
        if (a64x_rewrite1(e, &c))
            e = c;
        if (is_terminator(e))
            return true;
    }
    return true;
}

static void reach_pass(void)
{
    size_t cap = 1 << 25, sp = 0;
    uint64_t *stack = malloc(cap * 8);
    for (int f = 0; f < 512; f++)
        if (fb[f]) {
            reachbits[f] = calloc(fsz[f] / 32 + 1, 1);
            fsbits[f] = calloc(fsz[f] / 32 + 1, 1);
        }
    for (size_t i = 0; i < nfstarts; i++) {
        int f;
        uint64_t x;
        if (va_index(fstarts[i], &f, &x))
            fsbits[f][x >> 3] |= 1 << (x & 7);
    }
    for (size_t i = 0; i < nfstarts; i++) {
        if (!probe_root(fstarts[i])) {
            n_roots_rejected++;
            continue;
        }
        if (sp == cap) {
            cap *= 2;
            stack = realloc(stack, cap * 8);
        }
        stack[sp++] = fstarts[i];
    }
    for (size_t i = 0; i < nlpads; i++) {
        if (sp == cap) {
            cap *= 2;
            stack = realloc(stack, cap * 8);
        }
        stack[sp++] = lpads[i];
    }
    while (sp) {
        uint64_t va = stack[--sp];
        bool fell = false;
        for (;;) {
            int q = map_of(va);
            if (q < 0)
                break;
            uint64_t x = (fm[q].off + va - fm[q].addr) / 4;
            int f = fm[q].file;
            if (!BITV(codebits[f], x))
                break;
            if (BITV(reachbits[f], x))
                break;
            if (fell && BITV(fsbits[f], x))
                break; /* falling into the next function start: it is judged as its own root */
            reachbits[f][x >> 3] |= 1 << (x & 7);
            uint32_t e = u32(fb[f], 4 * x), c;
            if (a64x_rewrite1(e, &c))
                e = c;
            if ((e & 0xFFE0001Fu) == 0xD4200000u || (e & 0xFFFF0000u) == 0 || e == 0xD65F03C0u)
                break;                              /* BRK, UDF, RET */
            if ((e & 0xFFFFFC1Fu) == 0xD61F0000u) { /* BR */
                int t = jump_table(va, &stack, &sp, &cap);
                if (t > 0) {
                    n_jt++;
                    n_jt_targets += (uint64_t)t;
                } else if (t == 0)
                    n_jt_unresolved++;
                else
                    n_indirect_br++;
                break;
            }
            int64_t tgt = 0;
            bool br = false, uncond = false;
            if ((e & 0xFF000010u) == 0x54000000u) {
                tgt = (int32_t)(((e >> 5) & 0x7FFFF) << 13) >> 13;
                br = true;
            } else if ((e & 0x7E000000u) == 0x34000000u) {
                tgt = (int32_t)(((e >> 5) & 0x7FFFF) << 13) >> 13;
                br = true;
            } else if ((e & 0x7E000000u) == 0x36000000u) {
                tgt = (int32_t)(((e >> 5) & 0x3FFF) << 18) >> 18;
                br = true;
            } else if ((e & 0xFC000000u) == 0x14000000u) {
                tgt = (int32_t)((e & 0x3FFFFFF) << 6) >> 6;
                br = uncond = true;
            } else if ((e & 0xFC000000u) == 0x94000000u) {
                tgt = (int32_t)((e & 0x3FFFFFF) << 6) >> 6;
                br = true;
            }
            if (br) {
                if (sp == cap) {
                    cap *= 2;
                    stack = realloc(stack, cap * 8);
                }
                stack[sp++] = va + 4 * tgt;
                if (uncond)
                    break;
            }
            va += 4;
            fell = true;
        }
    }
    free(stack);
    printf("reach roots: %zu function starts (%llu rejected as data), %zu landing pads\n", nfstarts,
           (unsigned long long)n_roots_rejected, nlpads);
    printf("jump tables: %llu resolved (%llu targets), %llu unresolved; other indirect BR %llu\n",
           (unsigned long long)n_jt, (unsigned long long)n_jt_targets, (unsigned long long)n_jt_unresolved,
           (unsigned long long)n_indirect_br);
}

/*
 * Data islands in __text (assembler tables such as corecrypto's K256, libm's sincos coefficients, AudioCodecs' Hann
 * windows). Recursive descent from the validated function starts, the landing pads and the resolved jump tables marks code.
 * What it does not reach is cut into runs at UDF/zero padding; a run dense in unallocated encodings (at least one word in
 * 32), starting at a function start that failed its probe, or running into padding without ending its code (lzfse's
 * 64-bit mask table, single words between zero halves) is data and leaves the code map: nothing in it is rewritten, here
 * or by the kernel, which takes its code ranges from the plan. Other unreached runs (dead __auth_stubs left by the cache
 * builder's stub elimination, code behind unresolved indirect branches) stay code.
 */
static uint64_t isl_runs, isl_words, isl_mod, isl_sites, code_runs, code_runs_mod, code_mod_words, code_sites,
    reached_impossible, tail_runs, tail_words;
static FILE *isl_out;
static uint64_t ri_hist[4];
static uint64_t cls_unreached_code[64];

static const char *sec_of(uint64_t va)
{
    size_t lo = 0, hi = nsecs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (secs[mid].lo <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo && va < secs[lo - 1].hi ? secs[lo - 1].name : "?";
}

static void drop_data_islands(void)
{
    struct {
        char name[34];
        uint64_t words;
    } bysec[64];

    int nbysec = 0;
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4))
            continue;
        int f = fm[q].file;
        uint64_t x0 = fm[q].off / 4, xn = x0 + fm[q].size / 4;
        for (uint64_t x = x0; x < xn;) {
            if (!BITV(codebits[f], x)) {
                x++;
                continue;
            }
            if (BITV(reachbits[f], x)) {
                uint32_t w = u32(fb[f], 4 * x);
                if (impossible_word(w)) {
                    reached_impossible++;
                    uint32_t op0 = (w >> 25) & 0xF;
                    int k = op0 == 2 ? 0 : op0 == 0 && (w >> 31) ? 1 : (w & 0xFFFFF000u) == 0x00201000u ? 2 : 3;
                    if (k == 3 && isl_out)
                        fprintf(isl_out, "REACHED-UNALLOC %llx %08x\n", (unsigned long long)(fm[q].addr + 4 * (x - x0)),
                                w);
                    ri_hist[k]++;
                }
                x++;
                continue;
            }
            if (!(u32(fb[f], 4 * x) >> 16)) {
                x++;
                continue;
            } /* UDF / zero padding: never rewritten */
            uint64_t y = x;
            bool bad = BITV(fsbits[f], x);
            int nmod = 0, nsite = 0, nun = 0;
            for (; y < xn && BITV(codebits[f], y) && !BITV(reachbits[f], y); y++) {
                uint32_t w = u32(fb[f], 4 * y), one;
                if (!(w >> 16))
                    break;
                if (unallocated_word(w))
                    nun++;
                enum a64x_class c = a64x_classify(w);
                bool st = c == A64X_LSE_CAS || c == A64X_LSE_CASP || c == A64X_LSE_LDOP || c == A64X_LSE_SWP;
                bool md = st || a64x_rewrite1(w, &one);
                nmod += md;
                nsite += st;
            }
            uint64_t va = fm[q].addr + 4 * (x - x0);
            /*
			 * Tables are dense in unallocated words (8-50% here); obfuscated code (CoreALD, MFAAuthentication) reached only
			 * through register branches carries a stray junk word per few hundred instructions. One in 32 separates them.
			 */
            if (nun && (uint64_t)nun * 32 >= y - x)
                bad = true;
            /*
			 * Into padding (not into reached code) without ending its code: the words after the last one that ends code
			 * are data (a64x_ends_code), the code before them stays (dav1d's assembly keeps each jump table right behind
			 * the blocks it dispatches to).
			 */
            const bool padded = y == xn || !BITV(codebits[f], y) || !(u32(fb[f], 4 * y) >> 16);
            if (!bad && padded && !a64x_ends_code(u32(fb[f], 4 * (y - 1)))) {
                uint64_t t = y - 1;
                while (t > x && !a64x_ends_code(u32(fb[f], 4 * (t - 1))))
                    t--;
                if (t == x) {
                    bad = true;
                } else {
                    tail_runs++;
                    tail_words += y - t;
                    if (isl_out)
                        fprintf(isl_out, "TAIL %llx +%llu %s\n", (unsigned long long)(fm[q].addr + 4 * (t - x0)),
                                (unsigned long long)(y - t), sec_of(va));
                    for (uint64_t z = t; z < y; z++)
                        codebits[f][z >> 3] &= (uint8_t)~(1 << (z & 7));
                }
            }
            if (bad) {
                isl_runs++;
                isl_words += y - x;
                isl_mod += nmod;
                isl_sites += nsite;
                if (isl_out && nmod)
                    fprintf(isl_out, "DATA %llx +%llu rewrites %d sites %d %s unalloc %d fs %d\n",
                            (unsigned long long)va, (unsigned long long)(y - x), nmod, nsite, sec_of(va), nun,
                            BITV(fsbits[f], x) ? 1 : 0);
                for (uint64_t z = x; z < y; z++)
                    codebits[f][z >> 3] &= (uint8_t)~(1 << (z & 7));
            } else {
                code_runs++;
                code_runs_mod += nmod > 0;
                code_mod_words += nmod;
                code_sites += nsite;
                if (nmod) {
                    const char *sn = sec_of(va);
                    int b;
                    for (b = 0; b < nbysec && strcmp(bysec[b].name, sn); b++) {
                    }
                    if (b == nbysec && nbysec < 64) {
                        strcpy(bysec[nbysec].name, sn);
                        bysec[nbysec++].words = 0;
                    }
                    if (b < nbysec)
                        bysec[b].words += nmod;
                    for (uint64_t z = x; z < y; z++) {
                        uint32_t w = u32(fb[f], 4 * z), one;
                        enum a64x_class c = a64x_classify(w);
                        if (c != A64X_OK || a64x_rewrite1(w, &one))
                            cls_unreached_code[c & 63]++;
                    }
                }
                if (isl_out && nmod && strstr(sec_of(va), "__text"))
                    fprintf(isl_out, "CODE %llx +%llu rewrites %d sites %d %s\n", (unsigned long long)va,
                            (unsigned long long)(y - x), nmod, nsite, sec_of(va));
            }
            x = y;
        }
    }
    printf("impossible words in reached code: sve %llu sme %llu amx %llu unallocated %llu\n",
           (unsigned long long)ri_hist[0], (unsigned long long)ri_hist[1], (unsigned long long)ri_hist[2],
           (unsigned long long)ri_hist[3]);
    printf(
        "data islands: %llu runs, %llu words, %llu would-be-rewritten words (%llu LSE sites) left alone; data behind "
        "code: %llu runs, %llu words\n",
        (unsigned long long)isl_runs, (unsigned long long)isl_words, (unsigned long long)isl_mod,
        (unsigned long long)isl_sites, (unsigned long long)tail_runs, (unsigned long long)tail_words);
    printf("unreached code-like runs: %llu (%llu with %llu rewrites, %llu LSE sites); by section:",
           (unsigned long long)code_runs, (unsigned long long)code_runs_mod, (unsigned long long)code_mod_words,
           (unsigned long long)code_sites);
    for (int b = 0; b < nbysec; b++)
        printf(" %s %llu", bysec[b].name, (unsigned long long)bysec[b].words);
    printf("\n  by class:");
    for (int c = 0; c < 64; c++)
        if (cls_unreached_code[c])
            printf(" %s %llu", a64x_class_name(c), (unsigned long long)cls_unreached_code[c]);
    printf("\n");
}

/* code ranges for the plan, from the code map (after data islands left it) */
static void ranges_from_codebits(void)
{
    nvr = 0;
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4))
            continue;
        int f = fm[q].file;
        uint64_t x0 = fm[q].off / 4, xn = x0 + fm[q].size / 4;
        for (uint64_t x = x0; x < xn;) {
            if (!(codebits[f][x >> 3] & (1 << (x & 7)))) {
                x++;
                continue;
            }
            uint64_t y = x;
            while (y < xn && (codebits[f][y >> 3] & (1 << (y & 7))))
                y++;
            if (nvr == capvr) {
                capvr = capvr ? capvr * 2 : 65536;
                vr = realloc(vr, capvr * sizeof(*vr));
            }
            vr[nvr].lo = fm[q].addr + 4 * (x - x0);
            vr[nvr].hi = fm[q].addr + 4 * (y - x0);
            nvr++;
            x = y;
        }
    }
}

/*
 * Every code address something enters other than by falling into it: function starts, landing pads, the targets of
 * direct branches, ADR and ADRP+ADD in code, jump tables, and every rebase of the cache's data (slide info v5). No
 * hole may hold one (plan_is_target): compilers share a tail-call PAC check between a signed path and an unsigned early
 * return that branches straight to its EOR (libsystem_trace's _logDestructor in 24B119).
 */
static int xmaps[4096], nxmaps;
static uint64_t n_ref_code, n_ref_data;

static int cmp_xmap(const void *a, const void *b)
{
    const struct fmap *x = &fm[*(const int *)a], *y = &fm[*(const int *)b];
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static void mark_ref_ex(uint64_t va, bool is_ext, bool mark_all_refs)
{
    int lo = 0, hi = nxmaps;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (fm[xmaps[mid]].addr + fm[xmaps[mid]].size <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == nxmaps || va < fm[xmaps[lo]].addr)
        return;
    const struct fmap *q = &fm[xmaps[lo]];
    uint64_t x = (q->off + va - q->addr) / 4;
    if (mark_all_refs)
        refbits[q->file][x >> 3] |= (uint8_t)(1 << (x & 7));
    if (is_ext && extrefbits[q->file])
        extrefbits[q->file][x >> 3] |= (uint8_t)(1 << (x & 7));
}

static void mark_ref(uint64_t va)
{
    mark_ref_ex(va, true, true);
}

static void mark_jump_table(uint64_t va)
{
    uint32_t w[9];
    for (int k = 0; k < 9; k++)
        w[k] = word_at(va - 4 * (8 - k));
    uint64_t table, bse, n;
    const uint8_t *t;
    if (!a64x_jump_table(w, va, &table, &bse, &n) || !n || !(t = vmptr(table, 4 * n)))
        return;
    for (uint64_t i = 0; i < n; i++) {
        int32_t d;
        memcpy(&d, t + 4 * i, 4);
        mark_ref(bse + (int64_t)d);
    }
}

static void mark_slide_rebases(int f)
{
    uint32_t so = u32(fb[f], 0x138), sc = u32(fb[f], 0x13C);
    for (uint32_t i = 0; i < sc; i++) {
        const uint8_t *e = fb[f] + so + 56 * i;
        uint64_t fileoff = u64(e, 16), info = u64(e, 24), info_size = u64(e, 32);
        if (info_size < 24 || u32(fb[f], info) != 5)
            continue;
        uint32_t page_size = u32(fb[f], info + 4), npages = u32(fb[f], info + 8);
        uint64_t value_add = u64(fb[f], info + 16);
        if (24 + 2ull * npages > info_size)
            continue;
        for (uint32_t p = 0; p < npages; p++) {
            uint16_t start;
            memcpy(&start, fb[f] + info + 24 + 2 * p, 2);
            if (start == 0xFFFF)
                continue;
            uint64_t page = fileoff + (uint64_t)p * page_size, loc = page + start;
            while (loc + 8 <= page + page_size && loc + 8 <= fsz[f]) {
                uint64_t v = u64(fb[f], loc);
                mark_ref(value_add + (v & 0x3FFFFFFFFull));
                n_ref_data++;
                uint64_t delta = ((v >> 52) & 0x7FF) * 8;
                if (!delta)
                    break;
                loc += delta;
            }
        }
    }
}

static bool map_dead_check_skip(const struct fmap *q, const uint32_t *w, uint32_t n, uint32_t k, uint32_t *first_out)
{
    if (!a64x_is_dead_check_skip(w, n, k, q->addr))
        return false;
    uint32_t first = (w[k] & ~1u) == 0xB6F00050u ? k - 2 : k - 4;
    for (uint32_t j = first; j <= k + 1; j++) {
        uint64_t x = q->off / 4 + j;
        if (!BITV(codebits[q->file], x))
            return false;
    }
    *first_out = first;
    return true;
}

static void mark_refs(void)
{
    for (int f = 0; f < 512; f++)
        if (fb[f]) {
            refbits[f] = calloc(fsz[f] / 32 + 1, 1);
            extrefbits[f] = calloc(fsz[f] / 32 + 1, 1);
        }
    nxmaps = 0;
    for (int q = 0; q < nfm; q++)
        if (fm[q].prot & 4)
            xmaps[nxmaps++] = q;
    qsort(xmaps, (size_t)nxmaps, sizeof(*xmaps), cmp_xmap);
    for (size_t i = 0; i < nfstarts; i++)
        mark_ref(fstarts[i]);
    for (size_t i = 0; i < nlpads; i++)
        mark_ref(lpads[i]);
    for (int i = 0; i < nxmaps; i++) {
        const struct fmap *q = &fm[xmaps[i]];
        const uint32_t *w = (const uint32_t *)(fb[q->file] + q->off);
        uint32_t n = (uint32_t)(q->size / 4);
        for (uint32_t k = 0; k < n; k++) {
            uint64_t x = q->off / 4 + k, to[1];
            if (!BITV(codebits[q->file], x))
                continue;
            if (w[k] == 0xD61F0200u)
                mark_jump_table(q->addr + 4ull * k);
            uint32_t first = 0;
            if (map_dead_check_skip(q, w, n, k, &first))
                continue;
            if (a64x_code_refs(w, n, k, q->addr, to)) {
                uint64_t pc = q->addr + 4ull * k;
                uint64_t fend = 0;
                uint64_t flo = function_of(pc, &fend);
                bool is_int_br = ((w[k] & 0xFC000000u) == 0x14000000u) || ((w[k] & 0xFF000010u) == 0x54000000u) ||
                                 ((w[k] & 0x7E000000u) == 0x34000000u) || ((w[k] & 0x7E000000u) == 0x36000000u);
                bool is_ext = !is_int_br || !flo || to[0] < flo || to[0] >= fend;
                mark_ref_ex(to[0], is_ext, true);
                n_ref_code++;
            } else if ((w[k] & 0x3B000000u) == 0x18000000u) {
                uint64_t pc = q->addr + 4ull * k;
                int64_t imm19 = ((int64_t)(int32_t)((w[k] >> 5) << 13)) >> 13;
                mark_ref_ex(pc + (uint64_t)(imm19 * 4), true, false);
            }
        }
    }
    for (int f = 0; f < 512; f++)
        if (fb[f])
            mark_slide_rebases(f);
    for (int i = 0; i < nxmaps; i++) {
        const struct fmap *q = &fm[xmaps[i]];
        const uint32_t *w = (const uint32_t *)(fb[q->file] + q->off);
        uint32_t n = (uint32_t)(q->size / 4);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t first = 0;
            if (!map_dead_check_skip(q, w, n, k, &first))
                continue;
            bool entered = false;
            for (uint32_t j = first + 1; j <= k + 1 && !entered; j++) {
                uint64_t x = q->off / 4 + j;
                entered = BITV(refbits[q->file], x) != 0;
            }
            if (entered)
                mark_ref(q->addr + 4ull * (k + 2));
        }
    }
    printf("entries: %llu code references, %llu data rebases, %zu function starts, %zu landing pads\n",
           (unsigned long long)n_ref_code, (unsigned long long)n_ref_data, nfstarts, nlpads);
}

struct hole {
    uint64_t va;
    uint8_t size, used;
};
static struct hole *holes;
static size_t nholes, capholes;
static uint64_t hole_page_va, n3, n5;

static void add_hole(void *ctx, uint32_t index, uint32_t nwords)
{
    (void)ctx;
    if (nholes == capholes) {
        capholes = capholes ? capholes * 2 : 1 << 20;
        holes = realloc(holes, capholes * sizeof(*holes));
    }
    holes[nholes++] = (struct hole){hole_page_va + 4 * (uint64_t)index, (uint8_t)nwords, 0};
    if (nwords == 3)
        n3++;
    else
        n5++;
}

static int cmp_hole(const void *x, const void *y)
{
    const struct hole *a = x, *b = y;
    return a->va < b->va ? -1 : a->va > b->va;
}

/* "next unused hole" to the right / left, per hole size class (3, 4, 5, 6), with path compression */
struct dsu {
    int64_t *idx;
    size_t n;
    int64_t *nx, *pv;
};
static struct dsu dh[4]; /* 0..3 -> sizes 3, 4, 5, 6 */

static struct dsu *dsu_for_size(int size)
{
    int cls = size <= 3 ? 0 : size >= 6 ? 3 : size - 3;
    return &dh[cls];
}

static void dsu_build(struct dsu *d, int size)
{
    d->n = 0;
    d->idx = malloc((nholes ? nholes : 1) * sizeof(int64_t));
    for (size_t i = 0; i < nholes; i++)
        if (!holes[i].used && holes[i].size == size)
            d->idx[d->n++] = (int64_t)i;
    d->nx = malloc((d->n + 1) * sizeof(int64_t));
    d->pv = malloc((d->n + 1) * sizeof(int64_t));
    for (size_t i = 0; i <= d->n; i++) {
        d->nx[i] = (int64_t)i;
        d->pv[i] = (int64_t)i;
    }
}

static int64_t dfind_r(struct dsu *d, int64_t i)
{
    int64_t r = i;
    while (r < (int64_t)d->n && d->nx[r] != r)
        r = d->nx[r];
    while (i < (int64_t)d->n && d->nx[i] != i) {
        int64_t t = d->nx[i];
        d->nx[i] = r;
        i = t;
    }
    return r;
}

static int64_t dfind_l(struct dsu *d, int64_t i)
{
    int64_t r = i;
    while (r >= 0 && d->pv[r] != r)
        r = d->pv[r];
    while (i >= 0 && d->pv[i] != i) {
        int64_t t = d->pv[i];
        d->pv[i] = r;
        i = t;
    }
    return r;
}

static void dsu_take(struct dsu *d, int64_t i)
{
    d->nx[i] = i + 1;
    d->pv[i] = i - 1;
    holes[d->idx[i]].used = 1;
}

static size_t dsu_lower_bound(const struct dsu *d, uint64_t va)
{
    size_t lo = 0, hi = d->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (holes[d->idx[mid]].va < va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* nearest unused hole of this class to `va`, within `range`; returns hole index or -1 */
static int64_t nearest(struct dsu *d, uint64_t va, uint64_t range, int64_t *dsu_pos)
{
    size_t lo = dsu_lower_bound(d, va);
    int64_t r = dfind_r(d, (int64_t)lo), l = dfind_l(d, (int64_t)lo - 1);
    uint64_t dr = r < (int64_t)d->n ? holes[d->idx[r]].va - va : UINT64_MAX;
    uint64_t dl = l >= 0 ? va - holes[d->idx[l]].va : UINT64_MAX;
    int64_t pick = dl <= dr ? l : r;
    uint64_t dist = dl <= dr ? dl : dr;
    if (dist == UINT64_MAX || dist > range)
        return -1;
    *dsu_pos = pick;
    return d->idx[pick];
}

struct patch {
    uint64_t va;
    uint32_t w;
};
static struct patch *patches;
static size_t npatch, cappatch;
static const char *ctx_tag = "?";
static uint64_t ctx_site;

static void add_patch(uint64_t va, uint32_t w)
{
    (void)ctx_tag;
    (void)ctx_site;
    if (npatch == cappatch) {
        cappatch = cappatch ? cappatch * 2 : 1 << 20;
        patches = realloc(patches, cappatch * sizeof(*patches));
    }
    patches[npatch].va = va;
    patches[npatch].w = w;
    npatch++;
}

/*
 * Place a linear stub st[0..n) (laid out for address `dummy`; branches outside it keep their absolute target) into
 * holes. Prefers one hole of size >= n within `range` of `near`; else pieces from one 1 MB bin. Returns the
 * address of its first instruction, or 0. pieces_out: number of holes used.
 */
#define BIN_SHIFT 20
static uint64_t bin_base;
static int64_t nbins, *bin_room, *bin_first, *bin_end;

static bool commit(const uint32_t *st, int n, uint64_t dummy, const uint64_t *addr, const uint64_t *links, int nlinks)
{
    struct a64x_placed placed[A64X_STUB_MAX * 2 + 4];
    int np = a64x_stub_split(st, n, dummy, addr, links, nlinks, placed);
    if (np < 0)
        return false;
    for (int i = 0; i < np; i++)
        add_patch(placed[i].at, placed[i].word);
    return true;
}

static uint64_t stat_single, stat_pieces_sites, stat_pieces_total;

static uint64_t nearest_single_hole(int n, uint64_t near, uint64_t range, struct dsu **dd_out, int64_t *pos_out)
{
    if (n <= 0 || n > 6)
        return UINT64_MAX;
    int min_cls = n <= 3 ? 0 : n - 3;
    uint64_t best_d = UINT64_MAX;
    struct dsu *best_dd = NULL;
    int64_t best_pos = -1;
    for (int cls = min_cls; cls < 4; cls++) {
        int64_t pos = -1;
        int64_t h = nearest(&dh[cls], near, range, &pos);
        if (h < 0)
            continue;
        uint64_t d = abs_diff_u64(holes[h].va, near);
        if (d < best_d) {
            best_d = d;
            best_dd = &dh[cls];
            best_pos = pos;
        }
    }
    if (!best_dd)
        return UINT64_MAX;
    *dd_out = best_dd;
    *pos_out = best_pos;
    return best_d;
}

static uint64_t commit_single_hole(const uint32_t *st, int n, uint64_t dummy, struct dsu *dd, int64_t pos)
{
    int64_t h = dd->idx[pos];
    if (holes[h].used) {
        static int warned;
        if (warned++ < 5)
            fprintf(stderr, "place: DSU returned a used hole %llx (size %d, pos %lld)\n",
                    (unsigned long long)holes[h].va, holes[h].size, (long long)pos);
    }
    uint64_t addr[6];
    for (int j = 0; j < n; j++)
        addr[j] = holes[h].va + 4ull * (uint64_t)j;
    if (!commit(st, n, dummy, addr, NULL, 0))
        return 0;
    dsu_take(dd, pos);
    int64_t bb = (int64_t)((holes[h].va - bin_base) >> BIN_SHIFT);
    if (bb >= 0 && bb < nbins)
        bin_room[bb] -= holes[h].size - 1;
    stat_single++;
    return addr[0];
}

static uint64_t commit_hole_pieces(const uint32_t *st, int n, uint64_t dummy, const int64_t *used_idx, int nu)
{
    uint64_t addr[A64X_STUB_MAX], links[A64X_STUB_MAX];
    int nl = 0, ki = 0;
    for (int i = 0; i < nu && ki < n; i++) {
        int room = holes[used_idx[i]].size, take = n - ki <= room ? n - ki : room - 1;
        for (int j = 0; j < take; j++)
            addr[ki + j] = holes[used_idx[i]].va + 4ull * (uint64_t)j;
        ki += take;
        if (ki < n)
            links[nl++] = holes[used_idx[i]].va + 4ull * (uint64_t)take;
    }
    return commit(st, n, dummy, addr, links, nl) ? addr[0] : 0;
}

static uint64_t place_holes_near(const uint32_t *st, int n, uint64_t dummy, uint64_t near, uint64_t range,
                                 bool five_only, int max_pieces, int *pieces_out)
{
    if (n <= 0 || n > A64X_STUB_MAX || max_pieces < 1)
        return 0;
    if (max_pieces > A64X_STUB_MAX)
        max_pieces = A64X_STUB_MAX;

    int min_cls = five_only ? 2 : 0;
    int64_t lp[4], rp[4];
    for (int cls = 0; cls < 4; cls++) {
        if (cls < min_cls) {
            lp[cls] = -1;
            rp[cls] = (int64_t)dh[cls].n;
        } else {
            int64_t lo = (int64_t)dsu_lower_bound(&dh[cls], near);
            rp[cls] = dfind_r(&dh[cls], lo);
            lp[cls] = dfind_l(&dh[cls], lo - 1);
        }
    }

    int64_t used_idx[A64X_STUB_MAX], used_pos[A64X_STUB_MAX];
    struct dsu *used_dsu[A64X_STUB_MAX];
    int nu = 0, cap = 0;
    uint64_t min_va = UINT64_MAX, max_va = 0;

    while (cap < n && nu < max_pieces) {
        uint64_t best_d = UINT64_MAX;
        int pick_cls = -1, pick_dir = 0;

        for (int cls = min_cls; cls < 4; cls++) {
            int64_t cand[2] = {lp[cls], rp[cls]};
            for (int dir = 0; dir < 2; dir++) {
                int64_t p = cand[dir];
                if (p < 0 || p >= (int64_t)dh[cls].n)
                    continue;
                uint64_t hva = holes[dh[cls].idx[p]].va;
                uint64_t d = abs_diff_u64(hva, near);
                if (d > range)
                    continue;
                uint64_t nmin = hva < min_va ? hva : min_va;
                uint64_t nmax = hva > max_va ? hva : max_va;
                /* Keep fragments inside a 1 MiB span so internal CBNZ/B.cond branches stay in range. */
                if (nu > 0 && nmax - nmin >= (1u << BIN_SHIFT) - 64u)
                    continue;
                if (d < best_d) {
                    best_d = d;
                    pick_cls = cls;
                    pick_dir = dir;
                }
            }
        }
        if (pick_cls < 0)
            return 0;

        struct dsu *dc = &dh[pick_cls];
        int64_t pos = pick_dir == 0 ? lp[pick_cls] : rp[pick_cls];
        int64_t hidx = dc->idx[pos];
        uint64_t hva = holes[hidx].va;

        used_idx[nu] = hidx;
        used_pos[nu] = pos;
        used_dsu[nu] = dc;
        nu++;
        if (hva < min_va)
            min_va = hva;
        if (hva > max_va)
            max_va = hva;
        cap += holes[hidx].size - 1;
        if (cap + 1 >= n)
            cap = n;

        if (pick_dir == 0)
            lp[pick_cls] = dfind_l(dc, lp[pick_cls] - 1);
        else
            rp[pick_cls] = dfind_r(dc, rp[pick_cls] + 1);
    }

    if (cap < n)
        return 0;

    uint64_t va0 = commit_hole_pieces(st, n, dummy, used_idx, nu);
    if (!va0)
        return 0;

    for (int i = 0; i < nu; i++) {
        dsu_take(used_dsu[i], used_pos[i]);
        int64_t bb = (int64_t)((holes[used_idx[i]].va - bin_base) >> BIN_SHIFT);
        if (bb >= 0 && bb < nbins)
            bin_room[bb] -= holes[used_idx[i]].size - 1;
    }
    *pieces_out = nu;
    if (nu == 1) {
        stat_single++;
    } else {
        stat_pieces_sites++;
        stat_pieces_total += (uint64_t)nu;
    }
    return va0;
}

static uint64_t place(const uint32_t *st, int n, uint64_t dummy, uint64_t near, uint64_t range, int *pieces_out)
{
    struct dsu *dd = NULL;
    int64_t pos = -1;
    if (nearest_single_hole(n, near, range, &dd, &pos) != UINT64_MAX) {
        uint64_t va = commit_single_hole(st, n, dummy, dd, pos);
        if (va) {
            *pieces_out = 1;
            return va;
        }
    }
    if (range <= (1u << BIN_SHIFT))
        return place_holes_near(st, n, dummy, near, range, false, A64X_STUB_MAX, pieces_out);
    /* 2. pieces from the nearest bin with room (bins whose room was overcounted are zeroed and skipped) */
    int64_t sb = near >= bin_base ? (int64_t)((near - bin_base) >> BIN_SHIFT)
                                  : -(int64_t)(((bin_base - near) + (1ull << BIN_SHIFT) - 1) >> BIN_SHIFT);
    int64_t chosen = -1;
    int64_t maxd = (int64_t)(range >> BIN_SHIFT);
    int64_t used[A64X_STUB_MAX];
    int nu = 0, cap = 0;
    for (int64_t dlt = 0; dlt <= maxd && chosen < 0; dlt++) {
        for (int sg = 0; sg < 2 && chosen < 0; sg++) {
            int64_t b = sg ? sb - dlt : sb + dlt;
            if ((dlt == 0 && sg) || b < 0 || b >= nbins || bin_room[b] < n + 3)
                continue;
            uint64_t bva = bin_base + ((uint64_t)b << BIN_SHIFT);
            if ((bva > near ? bva + (1u << BIN_SHIFT) - near : near - bva) > range)
                continue;
            nu = 0;
            cap = 0;
            for (int64_t i = bin_first[b]; i < bin_end[b] && cap < n && nu < A64X_STUB_MAX; i++) {
                if (holes[i].used)
                    continue;
                used[nu++] = i;
                cap += holes[i].size - 1;
                if (cap + 1 >= n)
                    cap = n;
            }
            if (cap < n) {
                bin_room[b] = 0;
                continue;
            }
            chosen = b;
        }
    }
    if (chosen < 0)
        return 0;
    uint64_t va0 = commit_hole_pieces(st, n, dummy, used, nu);
    if (!va0)
        return 0;
    for (int i = 0; i < nu; i++) {
        holes[used[i]].used = 1;
        bin_room[chosen] -= holes[used[i]].size - 1;
        /* keep the per-class DSUs consistent */
        struct dsu *dc = dsu_for_size(holes[used[i]].size);
        size_t lo = 0, hi = dc->n;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (dc->idx[mid] < used[i])
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < dc->n && dc->idx[lo] == used[i])
            dsu_take(dc, (int64_t)lo);
    }
    while (bin_first[chosen] < bin_end[chosen] && holes[bin_first[chosen]].used)
        bin_first[chosen]++;
    *pieces_out = nu;
    stat_pieces_sites++;
    stat_pieces_total += (uint64_t)nu;
    return va0;
}

struct island {
    uint64_t va;
    uint32_t used, size;
};
static struct island *islands;
static size_t nislands, capislands;
static uint64_t stat_island_stubs, stat_island_words;

static int cmp_island(const void *x, const void *y)
{
    const struct island *a = x, *b = y;
    return a->va < b->va ? -1 : a->va > b->va;
}

static void add_island(uint64_t va, uint32_t size)
{
    if (nislands == capislands) {
        capislands = capislands ? capislands * 2 : 1024;
        islands = realloc(islands, capislands * sizeof(*islands));
    }
    islands[nislands++] = (struct island){va, 0, size};
}

static uint64_t place_island(const uint32_t *st, int n, uint64_t dummy, uint64_t near, uint64_t range)
{
    if (!nislands)
        return 0;
    size_t lo = 0, hi = nislands;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (islands[mid].va < near)
            lo = mid + 1;
        else
            hi = mid;
    }
    int64_t r = (int64_t)lo, l = (int64_t)lo - 1;
    while (l >= 0 || r < (int64_t)nislands) {
        if (l >= 0) {
            uint64_t lend = islands[l].va + 4ull * islands[l].size;
            uint64_t lb_l = near > lend ? near - lend : 0;
            if (lb_l > range) {
                l = -1;
            } else if (islands[l].size - islands[l].used < (uint32_t)n) {
                l--;
                continue;
            }
        }
        if (r < (int64_t)nislands) {
            uint64_t lb_r = islands[r].va > near ? islands[r].va - near : 0;
            if (lb_r > range) {
                r = (int64_t)nislands;
            } else if (islands[r].size - islands[r].used < (uint32_t)n) {
                r++;
                continue;
            }
        }
        if (l < 0 && r >= (int64_t)nislands)
            break;
        uint64_t dl = l >= 0 ? abs_diff_u64(islands[l].va + 4ull * islands[l].used, near) : UINT64_MAX;
        uint64_t dr = r < (int64_t)nislands ? abs_diff_u64(islands[r].va + 4ull * islands[r].used, near) : UINT64_MAX;
        int64_t idx = dl <= dr ? l-- : r++;
        struct island *isl = &islands[idx];
        uint64_t base = isl->va + 4ull * isl->used;
        if (abs_diff_u64(base, near) > range)
            continue;
        uint64_t addr[A64X_STUB_MAX];
        for (int j = 0; j < n; j++)
            addr[j] = base + 4ull * (uint64_t)j;
        if (commit(st, n, dummy, addr, NULL, 0)) {
            isl->used += (uint32_t)n;
            stat_island_stubs++;
            stat_island_words += (uint64_t)n;
            return base;
        }
    }
    return 0;
}

static uint64_t place_local_stub(const uint32_t *st, int n, uint64_t dummy, uint64_t near, uint64_t range,
                                 bool allow_split, int max_pieces, int *pieces_out)
{
    if (range == 0)
        return 0;
    struct dsu *dd = NULL;
    int64_t pos = -1;
    uint64_t hdist = nearest_single_hole(n, near, range, &dd, &pos);
    if (hdist <= (16u << 10)) {
        uint64_t va = commit_single_hole(st, n, dummy, dd, pos);
        if (va) {
            *pieces_out = 1;
            return va;
        }
        hdist = UINT64_MAX;
    }
    if (hdist != 0) {
        uint64_t island_range = (hdist != UINT64_MAX && hdist - 1 < range) ? (hdist - 1) : range;
        uint64_t va = place_island(st, n, dummy, near, island_range);
        if (va) {
            *pieces_out = 1;
            return va;
        }
    }
    if (hdist != UINT64_MAX) {
        uint64_t va = commit_single_hole(st, n, dummy, dd, pos);
        if (va) {
            *pieces_out = 1;
            return va;
        }
    }
    if (!allow_split)
        return 0;
    uint64_t tight = range < (16u << 10) ? range : (16u << 10);
    uint64_t va = place_holes_near(st, n, dummy, near, tight, true, max_pieces, pieces_out);
    if (va)
        return va;
    return place_holes_near(st, n, dummy, near, range, false, max_pieces, pieces_out);
}

#define SH_MAX_RANGE    (120u << 20)
#define SH_PLACE_RANGE  (100u << 20)
#define SH_HOT_REUSE    (64u << 10)
#define SH_HOT_LOCAL    (256u << 10)
#define SH_COLD_REUSE   (4u << 20)
#define SH_COLD_LOCAL   (1u << 20)
#define SH_LOCAL_PIECES 4

struct shared {
    uint32_t word;
    uint8_t variant;
    uint8_t pieces;
    bool spills;
    uint64_t va;
    struct shared *next;
};

#define SH_BUCKETS (1u << 16)
static struct shared *sh_tab[SH_BUCKETS];
static uint64_t sh_copies, sh_words;

static uint64_t shared_stub(uint32_t w, uint8_t variant, uint64_t site, bool hot, int *pieces, bool *spills)
{
    uint32_t key = (w * 2654435761u ^ variant) & (SH_BUCKETS - 1);
    struct shared *best = NULL;
    uint64_t best_dist = UINT64_MAX;
    for (struct shared *s = sh_tab[key]; s; s = s->next) {
        if (s->word == w && s->variant == variant) {
            uint64_t dist = abs_diff_u64(s->va, site);
            if (dist < SH_MAX_RANGE && (dist < best_dist || (dist == best_dist && best && s->pieces < best->pieces))) {
                best = s;
                best_dist = dist;
            }
        }
    }

    uint64_t reuse_radius = hot ? SH_HOT_REUSE : SH_COLD_REUSE;
    if (best && best_dist <= reuse_radius) {
        *pieces = best->pieces;
        *spills = best->spills;
        return best->va;
    }

    uint32_t st[A64X_STUB_MAX];
    uint64_t dummy = site + 8;
    int n = a64x_stub_v(w, site, dummy, shared_dead_mask(variant), (variant & 2) ? 0xFFFF0000u : 0, true, st,
                        A64X_STUB_MAX);
    if (n <= 0 || n > A64X_STUB_MAX)
        return 0;

    uint64_t local_range = hot ? SH_HOT_LOCAL : SH_COLD_LOCAL;
    if (best && best_dist / 2 < local_range)
        local_range = best_dist / 2;

    int placed_pieces = 0;
    uint64_t va = place_local_stub(st, n, dummy, site, local_range, hot || !best, SH_LOCAL_PIECES, &placed_pieces);
    if (!va && best) {
        *pieces = best->pieces;
        *spills = best->spills;
        return best->va;
    }
    if (!va) {
        va = place_island(st, n, dummy, site, SH_PLACE_RANGE);
        if (va) {
            placed_pieces = 1;
        } else {
            va = place(st, n, dummy, site, SH_PLACE_RANGE, &placed_pieces);
        }
    }
    if (!va)
        return 0;

    bool sp = a64x_stub_spills(st, n);
    struct shared *s = malloc(sizeof(*s));
    *s = (struct shared){w, variant, (uint8_t)placed_pieces, sp, va, sh_tab[key]};
    sh_tab[key] = s;
    sh_copies++;
    sh_words += (uint64_t)n;
    *pieces = placed_pieces;
    *spills = sp;
    return va;
}

static int cmp_patch(const void *x, const void *y)
{
    const struct patch *a = x, *b = y;
    return a->va < b->va ? -1 : a->va > b->va;
}

static int cmp_vr(const void *x, const void *y)
{
    const struct vrange *a = x, *b = y;
    return a->lo < b->lo ? -1 : a->lo > b->lo;
}

static void write_plan(const char *path, const uint8_t *m)
{
    qsort(patches, npatch, sizeof(*patches), cmp_patch);
    qsort(vr, nvr, sizeof(*vr), cmp_vr);
    size_t nm = 0;
    for (size_t i = 0; i < nvr; i++) {
        if (nm && vr[i].lo <= vr[nm - 1].hi) {
            if (vr[i].hi > vr[nm - 1].hi)
                vr[nm - 1].hi = vr[i].hi;
        } else
            vr[nm++] = vr[i];
    }
    nvr = nm;

    struct pp {
        uint64_t va;
        uint32_t first, count;
    } *pages = NULL;

    size_t np = 0, capp = 0;
    for (size_t i = 0; i < npatch; i++) {
        uint64_t pva = patches[i].va & ~4095ull;
        if (!np || pages[np - 1].va != pva) {
            if (np == capp) {
                capp = capp ? capp * 2 : 1 << 16;
                pages = realloc(pages, capp * sizeof(*pages));
            }
            pages[np].va = pva;
            pages[np].first = (uint32_t)i;
            pages[np].count = 0;
            np++;
        }
        pages[np - 1].count++;
    }

    struct {
        char magic[8];
        uint8_t uuid[16];
        uint32_t nranges, npages;
        uint64_t ranges_off, pages_off, words_off, size;
    } h;

    memcpy(h.magic, "A64XPLN1", 8);
    memcpy(h.uuid, m + 0x58, 16);
    h.nranges = (uint32_t)nvr;
    h.npages = (uint32_t)np;
    h.ranges_off = sizeof(h);
    h.pages_off = h.ranges_off + nvr * 16;
    h.words_off = h.pages_off + np * 16;
    h.size = h.words_off + npatch * 8;
    FILE *o = fopen(path, "wb");
    fwrite(&h, sizeof(h), 1, o);
    fwrite(vr, 16, nvr, o);
    for (size_t i = 0; i < np; i++) {
        fwrite(&pages[i].va, 8, 1, o);
        fwrite(&pages[i].first, 4, 1, o);
        fwrite(&pages[i].count, 4, 1, o);
    }
    for (size_t i = 0; i < npatch; i++) {
        uint16_t idx = (uint16_t)((patches[i].va & 4095) / 4), pad = 0;
        fwrite(&idx, 2, 1, o);
        fwrite(&pad, 2, 1, o);
        fwrite(&patches[i].w, 4, 1, o);
    }
    fclose(o);
    printf("plan written: %s: %zu code ranges, %zu pages, %zu words, %.1f MB\n", path, nvr, np, npatch,
           h.size / 1048576.0);
}

static uint32_t patch_at(uint64_t va, bool *found)
{
    size_t lo = 0, hi = npatch;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (patches[mid].va < va)
            lo = mid + 1;
        else
            hi = mid;
    }
    *found = lo < npatch && patches[lo].va == va;
    return *found ? patches[lo].w : 0;
}

static bool plan_word(const void *ctx, uint64_t va, uint32_t *w)
{
    (void)ctx;
    bool found;
    *w = patch_at(va, &found);
    return found;
}

/* follow a translated site through planned words: B chains end with a B to site+4, BL chains with RET */
static int follow(uint64_t site, uint32_t w)
{
    return a64x_follow_freed_stub(site, w, plan_word, NULL) ? 1 : 0;
}

static uint64_t chain_sites, chain_hops;

/* nearest bin with room for n words, any distance; returns bin index or -1 */
static int64_t nearest_bin_any(uint64_t near, int n)
{
    int64_t sb = (int64_t)((near - bin_base) >> BIN_SHIFT);
    for (int64_t dlt = 0; dlt < nbins; dlt++) {
        for (int sg = 0; sg < 2; sg++) {
            int64_t b = sg ? sb - dlt : sb + dlt;
            if ((dlt == 0 && sg) || b < 0 || b >= nbins)
                continue;
            if (bin_room[b] >= n + 3)
                return b;
        }
    }
    return -1;
}

/*
 * site -> V1 -> V2 ... -> stub; stub -> Vk.out -> ... -> V1.out -> site+4. Each veneer is a 3- or 5-word hole
 * holding [B forward][B back]. Hops are at most ~115 MB.
 */
static bool place_chain(uint32_t w, uint32_t dead, uint64_t site)
{
    uint32_t st[A64X_STUB_MAX];
    int n0 = a64x_stub(w, site, site + 8, dead, st, A64X_STUB_MAX);
    if (n0 <= 0 || n0 > A64X_STUB_MAX)
        return false;
    int64_t tb = nearest_bin_any(site, n0);
    static int dbg;
    if (tb < 0) {
        if (getenv("CHAIN_DEBUG") && dbg++ < 10)
            fprintf(stderr, "chain %llx: no bin\n", (unsigned long long)site);
        return false;
    }
    uint64_t target = bin_base + ((uint64_t)tb << BIN_SHIFT) + (1u << (BIN_SHIFT - 1));
    uint64_t ven[8], pos_last = site;
    struct dsu *vd[8];
    int64_t vpos[8], vh;
    int k = 0;
    bool fail = false;
    while (!fail && (target > pos_last ? target - pos_last : pos_last - target) > (120u << 20)) {
        if (k == 8) {
            fail = true;
            break;
        }
        uint64_t want = target > pos_last ? pos_last + (120u << 20) : pos_last - (120u << 20);
        struct dsu *best_d = NULL;
        int64_t best_p = -1;
        if (nearest_single_hole(2, want, 100u << 20, &best_d, &best_p) == UINT64_MAX) {
            fail = true;
            break;
        }
        vh = best_d->idx[best_p];
        uint64_t dold = target > pos_last ? target - pos_last : pos_last - target;
        uint64_t dnew = target > holes[vh].va ? target - holes[vh].va : holes[vh].va - target;
        if (!a64x_branch(pos_last, holes[vh].va) || dnew + (8u << 20) > dold) {
            fail = true;
            break;
        }
        vd[k] = best_d;
        vpos[k] = best_p;
        if (holes[vh].used) {
            static int w2;
            if (w2++ < 5)
                fprintf(stderr, "chain: DSU returned a used hole %llx size %d\n", (unsigned long long)holes[vh].va,
                        holes[vh].size);
        }
        ven[k] = holes[vh].va;
        dsu_take(vd[k], vpos[k]); /* reserve now so the next hop does not pick it */
        pos_last = ven[k];
        k++;
    }
    if (fail && getenv("CHAIN_DEBUG") && dbg++ < 10) {
        fprintf(stderr, "chain %llx: target bin %lld (%+lld MB) failed after %d hops at %llx\n",
                (unsigned long long)site, (long long)tb, (long long)((int64_t)(target - site) >> 20), k,
                (unsigned long long)pos_last);
    }
    if (fail) {
        for (int i = 0; i < k; i++) {
            vd[i]->nx[vpos[i]] = vpos[i];
            vd[i]->pv[vpos[i]] = vpos[i];
            holes[vd[i]->idx[vpos[i]]].used = 0;
        }
        return false;
    }
    /* the stub returns to the last veneer's second word (or to site + 4 when there is no veneer) */
    uint64_t ret_to = k ? ven[k - 1] + 4 : site + 4;
    int n = a64x_stub(w, ret_to - 4, pos_last + 8, dead, st, A64X_STUB_MAX);
    int pieces = 0;
    for (int i = 0; i < k; i++)
        if (!holes[vd[i]->idx[vpos[i]]].used || holes[vd[i]->idx[vpos[i]]].va != ven[i]) {
            static int w3;
            if (w3++ < 5)
                fprintf(stderr, "chain: veneer %d at %llx not marked (hole va %llx used %d)\n", i,
                        (unsigned long long)ven[i], (unsigned long long)holes[vd[i]->idx[vpos[i]]].va,
                        holes[vd[i]->idx[vpos[i]]].used);
        }
    uint64_t sva = place(st, n, pos_last + 8, pos_last, 125u << 20, &pieces);
    for (int i = 0; i < k; i++)
        if (sva == ven[i]) {
            static int w4;
            if (w4++ < 5)
                fprintf(stderr, "chain: stub placed on veneer %d at %llx (pieces %d, n %d)\n", i,
                        (unsigned long long)ven[i], pieces, n);
        }
    if (!sva && getenv("CHAIN_DEBUG") && dbg++ < 10)
        fprintf(stderr, "chain %llx: stub not placed near %llx (target %+lld MB, k %d, n %d)\n",
                (unsigned long long)site, (unsigned long long)pos_last, (long long)((int64_t)(target - site) >> 20), k,
                n);
    if (!sva) {
        /* give the veneer holes back (rare) */
        for (int i = 0; i < k; i++) {
            vd[i]->nx[vpos[i]] = vpos[i];
            vd[i]->pv[vpos[i]] = vpos[i];
            holes[vd[i]->idx[vpos[i]]].used = 0;
        }
        return false;
    }
    uint64_t prev = site;
    for (int i = 0; i < k; i++) {
        uint64_t next_in = i + 1 < k ? ven[i + 1] : sva;
        add_patch(ven[i], a64x_branch(ven[i], next_in));
        add_patch(ven[i] + 4, a64x_branch(ven[i] + 4, i ? ven[i - 1] + 4 : site + 4));
        (void)prev;
    }
    add_patch(site, a64x_branch(site, k ? ven[0] : sva));
    chain_sites++;
    chain_hops += (uint64_t)k;
    return true;
}

double *g_dens;

int cmpd(const void *a, const void *b2)
{
    double x = g_dens[*(const size_t *)a], y = g_dens[*(const size_t *)b2];
    return x < y ? 1 : x > y ? -1 : 0;
}

struct site {
    uint64_t va;
    uint32_t w, dead, vdead;
    uint8_t cls, lr_dead, hot;
};

static uint64_t fp_sites, fp_vspill_before, fp_vspill_after, fp_words_before, fp_words_after;

static int64_t find_free_hole(uint64_t hole_va)
{
    size_t lo = 0, hi = nholes;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (holes[mid].va < hole_va)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < nholes && holes[lo].va == hole_va && !holes[lo].used)
        return (int64_t)lo;
    return -1;
}

struct pending_split {
    size_t site_idx;
    uint64_t win_lo;
    uint32_t win_w;
    int64_t hole_idx[A64X_STUB_MAX];
    int nholes;
};

static bool has_other_hole_or_island(uint64_t near, uint64_t range, uint32_t need, const int64_t *skip, int nskip)
{
    if (nholes > 0) {
        size_t lo = 0, hi = nholes;
        uint64_t min_va = near > range ? near - range : 0;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (holes[mid].va < min_va)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (size_t i = lo; i < nholes; i++) {
            if (holes[i].va > near && holes[i].va - near > range)
                break;
            if (holes[i].used || holes[i].size < need)
                continue;
            bool excluded = false;
            for (int k = 0; k < nskip && !excluded; k++)
                excluded = skip[k] == (int64_t)i;
            if (!excluded)
                return true;
        }
    }
    if (nislands > 0) {
        size_t lo = 0, hi = nislands;
        uint64_t min_va = near > range ? near - range : 0;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (islands[mid].va + 4ull * islands[mid].size <= min_va)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (size_t i = lo; i < nislands; i++) {
            if (islands[i].va > near && islands[i].va - near > range)
                break;
            if (islands[i].size - islands[i].used >= need) {
                uint64_t base = islands[i].va + 4ull * islands[i].used;
                if (abs_diff_u64(base, near) <= range)
                    return true;
            }
        }
    }
    return false;
}

struct plan_win_ctx {
    int f;
    uint64_t map_lo;
    uint64_t base_x;
};

static bool pw_is_code(void *ctx, uint64_t idx)
{
    const struct plan_win_ctx *w = ctx;
    return BITV(codebits[w->f], w->base_x + idx) != 0;
}

static bool pw_is_blocked(void *ctx, uint64_t idx)
{
    const struct plan_win_ctx *w = ctx;
    uint64_t x = w->base_x + idx;
    return BITV(inline_bits[w->f], x) || (splice_bits[w->f] && BITV(splice_bits[w->f], x));
}

static bool pw_is_entered(void *ctx, uint64_t idx)
{
    const struct plan_win_ctx *w = ctx;
    return BITV(refbits[w->f], w->base_x + idx) != 0;
}

static bool pw_is_chk_head(void *ctx, uint64_t idx)
{
    const struct plan_win_ctx *w = ctx;
    return BITV(chk_head[w->f], w->base_x + idx) != 0;
}

static bool pw_is_chk_body(void *ctx, uint64_t idx)
{
    const struct plan_win_ctx *w = ctx;
    return BITV(chk_body[w->f], w->base_x + idx) != 0;
}

static uint32_t pw_word_at(void *ctx, uint64_t idx)
{
    const struct plan_win_ctx *w = ctx;
    return u32(fb[w->f], 4 * (w->base_x + idx));
}

static bool pw_is_absorb_nop(void *ctx, uint64_t idx)
{
    return a64x_is_pac_nop(pw_word_at(ctx, idx));
}

static int64_t pw_check_token(void *ctx, uint64_t head_idx)
{
    const struct plan_win_ctx *w = ctx;
    return find_free_hole(w->map_lo + 4ull * head_idx + 4);
}

static bool find_inline_window(const struct site *s, uint32_t need, uint32_t max_win, bool allow_checks,
                               uint64_t *win_lo_out, uint32_t *win_w_out, int64_t hole_out[A64X_STUB_MAX],
                               int *nhole_out)
{
    int q = map_of(s->va);
    if (q < 0)
        return false;
    struct plan_win_ctx w = {fm[q].file, fm[q].addr, fm[q].off / 4};
    const struct a64x_inline_win_ops ops = {
        .ctx = &w,
        .limit = fm[q].size / 4,
        .is_code = pw_is_code,
        .is_blocked = pw_is_blocked,
        .is_entered = pw_is_entered,
        .is_chk_head = pw_is_chk_head,
        .is_chk_body = pw_is_chk_body,
        .is_absorb_nop = pw_is_absorb_nop,
        .word_at = pw_word_at,
        .check_token = pw_check_token,
    };
    uint64_t win_lo_idx = 0;
    if (!a64x_find_inline_window(&ops, (s->va - fm[q].addr) / 4, need, max_win, allow_checks, &win_lo_idx, win_w_out,
                                 hole_out, NULL, nhole_out))
        return false;
    *win_lo_out = fm[q].addr + 4ull * win_lo_idx;
    return true;
}

static void commit_inline_window(uint64_t win_lo, uint32_t win_w, const int64_t *hlist, int nh, const uint32_t *buf,
                                 int n)
{
    for (int i = 0; i < nh; i++)
        holes[hlist[i]].used = 1;
    int q = map_of(win_lo);
    int f = fm[q].file;
    uint64_t map_lo = fm[q].addr;
    for (uint32_t k = 0; k < win_w; k++) {
        uint64_t at = win_lo + 4ull * k;
        uint64_t ax = (fm[q].off + at - map_lo) / 4;
        a64x_bit_set(inline_bits[f], ax);
        if (buf)
            add_patch(at, k < (uint32_t)n ? buf[k] : 0xD503201Fu);
    }
}

static bool place_inline_site(const struct site *s, bool allow_checks)
{
    uint32_t buf[A64X_STUB_MAX];
    int n;
    uint32_t max_win;
    if (a64x_class_is_lse((enum a64x_class)s->cls)) {
        n = a64x_inline_lse(s->w, s->dead, buf, A64X_STUB_MAX);
        max_win = A64X_STUB_MAX;
    } else {
        n = a64x_inline_tiny(s->w, s->dead, s->vdead, buf, A64X_STUB_MAX);
        max_win = 7;
    }
    if (n <= 0 || n > A64X_STUB_MAX)
        return false;

    uint64_t win_lo = 0;
    uint32_t win_w = 0;
    int64_t hlist[A64X_STUB_MAX];
    int nh = 0;
    if (!find_inline_window(s, (uint32_t)n, max_win, allow_checks, &win_lo, &win_w, hlist, &nh))
        return false;
    commit_inline_window(win_lo, win_w, hlist, nh, buf, n);
    return true;
}

static bool reserve_split_cas(size_t si, const struct site *s, bool allow_checks, struct pending_split *out)
{
    if ((enum a64x_class)s->cls != A64X_LSE_CAS)
        return false;
    int fln = 0;
    int fn = a64x_inline_cas_split(s->w, s->dead, s->va, s->va + 0x100, s->va + 0x100, NULL, 8, NULL, 8, &fln);
    if (fn <= 0 || fln <= 0)
        return false;

    uint64_t win_lo = 0;
    uint32_t win_w = 0;
    int64_t hlist[A64X_STUB_MAX];
    int nh = 0;
    if (!find_inline_window(s, (uint32_t)fn, A64X_STUB_MAX, allow_checks, &win_lo, &win_w, hlist, &nh))
        return false;
    if (!has_other_hole_or_island(win_lo, 960u << 10, (uint32_t)fln, hlist, nh))
        return false;
    commit_inline_window(win_lo, win_w, hlist, nh, NULL, 0);

    out->site_idx = si;
    out->win_lo = win_lo;
    out->win_w = win_w;
    out->nholes = nh;
    for (int i = 0; i < nh; i++)
        out->hole_idx[i] = hlist[i];
    return true;
}

static bool emit_split_cas(const struct pending_split *ps, const struct site *s)
{
    uint64_t win_lo = ps->win_lo;
    uint64_t win_hi = win_lo + 4ull * ps->win_w;
    int fln = 0;
    int fn = a64x_inline_cas_split(s->w, s->dead, win_lo, win_hi, win_lo + 0x100, NULL, 8, NULL, 8, &fln);
    if (fn <= 0 || (uint32_t)fn > ps->win_w || fln <= 0 || fln > 8)
        return false;

    uint32_t fast[8], fail[8];
    uint64_t fail_pc = 0;
    struct dsu *dd = NULL;
    int64_t pos = -1;
    uint64_t hdist = nearest_single_hole(fln, win_lo, 960u << 10, &dd, &pos);
    if (hdist != UINT64_MAX) {
        int64_t h = dd->idx[pos];
        fail_pc = holes[h].va;
        int fn2 = a64x_inline_cas_split(s->w, s->dead, win_lo, win_hi, fail_pc, fast, 8, fail, 8, &fln);
        if (fn2 > 0) {
            dsu_take(dd, pos);
            int64_t bb = (int64_t)((holes[h].va - bin_base) >> BIN_SHIFT);
            if (bb >= 0 && bb < nbins)
                bin_room[bb] -= holes[h].size - 1;
            stat_single++;
        } else {
            fail_pc = 0;
        }
    }
    if (!fail_pc && nislands > 0) {
        size_t lo = 0, hi = nislands;
        uint64_t range = 960u << 10;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (islands[mid].va < win_lo)
                lo = mid + 1;
            else
                hi = mid;
        }
        int64_t r = (int64_t)lo, l = (int64_t)lo - 1;
        while (l >= 0 || r < (int64_t)nislands) {
            if (l >= 0) {
                uint64_t lend = islands[l].va + 4ull * islands[l].size;
                if (win_lo > lend && win_lo - lend > range) {
                    l = -1;
                } else if (islands[l].size - islands[l].used < (uint32_t)fln) {
                    l--;
                    continue;
                }
            }
            if (r < (int64_t)nislands) {
                if (islands[r].va > win_lo && islands[r].va - win_lo > range) {
                    r = (int64_t)nislands;
                } else if (islands[r].size - islands[r].used < (uint32_t)fln) {
                    r++;
                    continue;
                }
            }
            if (l < 0 && r >= (int64_t)nislands)
                break;
            uint64_t dl = l >= 0 ? abs_diff_u64(islands[l].va + 4ull * islands[l].used, win_lo) : UINT64_MAX;
            uint64_t dr =
                r < (int64_t)nislands ? abs_diff_u64(islands[r].va + 4ull * islands[r].used, win_lo) : UINT64_MAX;
            int64_t idx = dl <= dr ? l-- : r++;
            struct island *isl = &islands[idx];
            uint64_t base = isl->va + 4ull * isl->used;
            if (abs_diff_u64(base, win_lo) > range)
                continue;
            int fn2 = a64x_inline_cas_split(s->w, s->dead, win_lo, win_hi, base, fast, 8, fail, 8, &fln);
            if (fn2 > 0) {
                isl->used += (uint32_t)fln;
                stat_island_stubs++;
                stat_island_words += (uint64_t)fln;
                fail_pc = base;
                break;
            }
        }
    }
    if (!fail_pc)
        return false;

    for (uint32_t k = 0; k < ps->win_w; k++)
        add_patch(win_lo + 4ull * k, k < (uint32_t)fn ? fast[k] : 0xD503201Fu);
    for (int j = 0; j < fln; j++)
        add_patch(fail_pc + 4ull * (uint64_t)j, fail[j]);
    return true;
}

static uint64_t try_hot_spillfree_lse(const struct site *s, uint32_t sh_dead, int *pieces_out)
{
    if (!s->hot || !a64x_class_is_lse((enum a64x_class)s->cls))
        return 0;
    if ((s->dead & ~sh_dead) == 0)
        return 0;
    uint32_t st_sh[A64X_STUB_MAX], st_loc[A64X_STUB_MAX];
    uint64_t dummy = s->va + 8;
    int n_sh = a64x_stub_v(s->w, s->va, dummy, sh_dead, 0, true, st_sh, A64X_STUB_MAX);
    if (n_sh <= 0 || n_sh > A64X_STUB_MAX || !a64x_stub_spills(st_sh, n_sh))
        return 0;
    int n_loc = a64x_stub_v(s->w, s->va, dummy, s->dead, 0, false, st_loc, A64X_STUB_MAX);
    if (n_loc <= 0 || n_loc > A64X_STUB_MAX || a64x_stub_spills(st_loc, n_loc))
        return 0;
    return place_local_stub(st_loc, n_loc, dummy, s->va, SH_HOT_LOCAL, true, SH_LOCAL_PIECES, pieces_out);
}

static bool is_stub_class(enum a64x_class c, uint32_t w)
{
    return a64x_needs_stub(c, w);
}

static bool has_vspill(const uint32_t *st, int n)
{
    for (int k = 0; k < n; k++) {
        if ((st[k] & 0xFFC003E0u) == 0xAD8003E0u || (st[k] & 0xFFE00FE0u) == 0x3C800FE0u)
            return true; /* STP/STR Q, [sp, #-x]! */
    }
    return false;
}

static int wide_budget = 2000;
static FILE *cmp_out;
static uint64_t size_hist[A64X_STUB_MAX + 1];

struct splice_gap {
    uint64_t va, size, used;
};

static struct splice_gap *sgaps;
static size_t nsgaps, capsgaps;

static int cmp_vrange(const void *a, const void *b)
{
    const struct vrange *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void collect_splice_gaps(const uint8_t *m)
{
    /* Gather all Mach-O segments inside RX mappings so splice gaps never overlap any image. */
    struct vrange *segs = NULL;
    size_t nsegs = 0, capsegs = 0;
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint64_t addr = u64(m + img_off + 32 * i, 0);
        const uint8_t *mh = vmptr(addr, 32);
        if (!mh)
            continue;
        uint32_t ncmds = u32(mh, 16);
        const uint8_t *lc = mh + 32;
        for (uint32_t c = 0; c < ncmds; c++) {
            if (u32(lc, 0) == 0x19) {
                uint64_t vm = u64(lc, 24), vsz = u64(lc, 32);
                if (vsz) {
                    if (nsegs == capsegs) {
                        capsegs = capsegs ? capsegs * 2 : 4096;
                        segs = realloc(segs, capsegs * sizeof(*segs));
                    }
                    segs[nsegs++] = (struct vrange){vm, vm + vsz};
                }
            }
            lc += u32(lc, 4);
        }
    }
    if (nsegs > 1)
        qsort(segs, nsegs, sizeof(*segs), cmp_vrange);
    size_t mseg = 0;
    for (size_t i = 0; i < nsegs; i++) {
        if (mseg && segs[i].lo <= segs[mseg - 1].hi) {
            if (segs[i].hi > segs[mseg - 1].hi)
                segs[mseg - 1].hi = segs[i].hi;
        } else {
            segs[mseg++] = segs[i];
        }
    }
    nsegs = mseg;

    nsgaps = 0;
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4) || fm[q].file == 0)
            continue;
        int f = fm[q].file;
        uint64_t start_off = fm[q].off < 0x4000u ? 0x4000u - fm[q].off : 0;
        if (start_off >= fm[q].size)
            continue;
        uint64_t lo = (fm[q].addr + start_off + 4095ull) & ~4095ull;
        uint64_t hi = (fm[q].addr + fm[q].size) & ~4095ull;
        uint64_t run_lo = 0, run_hi = 0;
        for (uint64_t pg = lo; pg < hi; pg += 4096ull) {
            bool owned = false;
            size_t l = 0, r = nsegs;
            while (l < r) {
                size_t mid = (l + r) / 2;
                if (segs[mid].hi <= pg)
                    l = mid + 1;
                else
                    r = mid;
            }
            if (l < nsegs && segs[l].lo < pg + 4096ull)
                owned = true;
            bool ok = !owned;
            if (ok) {
                uint64_t fo = fm[q].off + (pg - fm[q].addr);
                const uint8_t *p = fb[f] + fo;
                for (uint32_t k = 0; k < 4096 && ok; k += 8) {
                    if (u64(p, k) != 0)
                        ok = false;
                }
                if (ok) {
                    uint64_t x0 = fo / 4;
                    for (uint32_t k = 0; k < 1024 && ok; k++)
                        if (BITV(codebits[f], x0 + k) || (refbits[f] && BITV(refbits[f], x0 + k)))
                            ok = false;
                }
            }
            if (ok) {
                if (!run_lo)
                    run_lo = pg;
                run_hi = pg + 4096ull;
            } else if (run_lo) {
                if (nsgaps == capsgaps) {
                    capsgaps = capsgaps ? capsgaps * 2 : 64;
                    sgaps = realloc(sgaps, capsgaps * sizeof(*sgaps));
                }
                sgaps[nsgaps++] = (struct splice_gap){run_lo, run_hi - run_lo, 0};
                run_lo = 0;
            }
        }
        if (run_lo) {
            if (nsgaps == capsgaps) {
                capsgaps = capsgaps ? capsgaps * 2 : 64;
                sgaps = realloc(sgaps, capsgaps * sizeof(*sgaps));
            }
            sgaps[nsgaps++] = (struct splice_gap){run_lo, run_hi - run_lo, 0};
        }
    }
    free(segs);
}

static bool resolve_dsc_sym(const uint8_t *m, const char *dylib, const char *sym, uint64_t *va_out)
{
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        const char *ipath = (const char *)(m + u32(m + img_off + 32 * i, 24));
        if (strcmp(ipath, dylib) != 0)
            continue;
        uint64_t base = u64(m + img_off + 32 * i, 0);
        const uint8_t *mh = vmptr(base, 32);
        if (!mh)
            return false;
        uint32_t ncmds = u32(mh, 16);
        const uint8_t *lc = mh + 32;
        uint64_t le_vm = 0, le_fo = 0;
        uint32_t exp_off = 0, exp_sz = 0;
        for (uint32_t c = 0; c < ncmds; c++) {
            uint32_t cmd = u32(lc, 0);
            if (cmd == 0x19 && !memcmp(lc + 8, "__LINKEDIT", 10)) {
                le_vm = u64(lc, 24);
                le_fo = u64(lc, 40);
            } else if (cmd == 0x80000033u) {
                exp_off = u32(lc, 8);
                exp_sz = u32(lc, 12);
            } else if (cmd == 0x80000022u && !exp_sz) {
                exp_off = u32(lc, 40);
                exp_sz = u32(lc, 44);
            }
            lc += u32(lc, 4);
        }
        if (!exp_sz || !le_vm)
            return false;
        const uint8_t *trie = vmptr(le_vm + (exp_off - le_fo), exp_sz);
        if (!trie)
            return false;
        return a64x_macho_find_export(trie, exp_sz, base, sym, va_out);
    }
    return false;
}

static void mark_spliced_range(uint64_t lo, uint64_t nwords)
{
    uint64_t hi = lo + 4ull * nwords;
    int q = map_of(lo);
    if (q >= 0) {
        int f = fm[q].file;
        for (uint64_t k = 0; k < nwords; k++) {
            uint64_t x = (fm[q].off + lo + 4ull * k - fm[q].addr) / 4;
            splice_bits[f][x >> 3] |= (uint8_t)(1u << (x & 7));
            chk_head[f][x >> 3] &= (uint8_t)~(1u << (x & 7));
        }
    }
    /* Invalidate any dead-check hole touching [lo, hi). */
    size_t hl = 0, hr = nholes;
    while (hl < hr) {
        size_t mid = (hl + hr) / 2;
        if (holes[mid].va + 4ull * holes[mid].size <= lo)
            hl = mid + 1;
        else
            hr = mid;
    }
    for (size_t i = hl; i < nholes && holes[i].va < hi + 4; i++)
        holes[i].used = 1;
}

static struct vrange *native_splices;
static size_t n_native_splices, cap_native_splices;

static void record_native_splice(uint64_t lo, uint64_t hi)
{
    if (n_native_splices == cap_native_splices) {
        cap_native_splices = cap_native_splices ? cap_native_splices * 2 : 128;
        native_splices = realloc(native_splices, cap_native_splices * sizeof(*native_splices));
    }
    native_splices[n_native_splices++] = (struct vrange){lo, hi};
}

struct clonemap_anchor {
    uint64_t anchor_va;
    size_t patch_idx;
};

struct clonemap_rec {
    uint64_t clone_va;
    uint32_t clone_nwords;
    uint64_t orig_va;
    uint32_t orig_nwords;
};

static struct clonemap_anchor *cm_anchors;
static size_t n_cm_anchors, cap_cm_anchors;
static struct clonemap_rec *cm_recs;
static size_t n_cm_recs, cap_cm_recs;

static void clonemap_record_anchor(uint64_t anchor_va, size_t patch_idx)
{
    if (n_cm_anchors == cap_cm_anchors) {
        cap_cm_anchors = cap_cm_anchors ? cap_cm_anchors * 2 : 4;
        cm_anchors = realloc(cm_anchors, cap_cm_anchors * sizeof(*cm_anchors));
    }
    cm_anchors[n_cm_anchors++] = (struct clonemap_anchor){anchor_va, patch_idx};
}

static void clonemap_add_record(uint64_t clone_va, uint32_t clone_nwords, uint64_t orig_va, uint32_t orig_nwords)
{
    if (n_cm_recs == cap_cm_recs) {
        cap_cm_recs = cap_cm_recs ? cap_cm_recs * 2 : 4096;
        cm_recs = realloc(cm_recs, cap_cm_recs * sizeof(*cm_recs));
    }
    cm_recs[n_cm_recs++] = (struct clonemap_rec){clone_va, clone_nwords, orig_va, orig_nwords};
}

static uint64_t clonemap_table_bytes(size_t count)
{
    return (uint64_t)sizeof(struct a64opt_clonemap_hdr) + (uint64_t)count * sizeof(struct a64opt_clonemap_entry);
}

static int cmp_clonemap_rec(const void *a, const void *b)
{
    const struct clonemap_rec *x = a, *y = b;
    return x->clone_va < y->clone_va ? -1 : x->clone_va > y->clone_va;
}

static uint64_t dsc_lowest_rx_va(void)
{
    uint64_t lo = UINT64_MAX;
    for (int q = 0; q < nfm; q++) {
        if ((fm[q].prot & 4) && fm[q].addr < lo)
            lo = fm[q].addr;
    }
    return lo == UINT64_MAX ? 0 : lo;
}

static void emit_blob_patches(uint64_t va, const void *buf, size_t nbytes)
{
    const uint8_t *p = (const uint8_t *)buf;
    for (size_t o = 0; o < nbytes; o += 4)
        add_patch(va + o, u32(p, o));
}

static uint64_t clonemap_emit_and_link(uint64_t dsc_base)
{
    if (!n_cm_recs || !n_cm_anchors)
        return 0;

    if (n_cm_recs > 1)
        qsort(cm_recs, n_cm_recs, sizeof(*cm_recs), cmp_clonemap_rec);

    for (size_t i = 0; i < n_cm_recs; i++) {
        const struct clonemap_rec *r = &cm_recs[i];
        if ((r->clone_va & 3u) != 0 || (r->orig_va & 3u) != 0 || r->clone_nwords == 0 || r->orig_nwords == 0 ||
            r->clone_va < dsc_base || r->orig_va < dsc_base) {
            fprintf(stderr, "a64plan2: invalid clonemap record %zu (clone=%llx/%u orig=%llx/%u base=%llx)\n", i,
                    (unsigned long long)r->clone_va, r->clone_nwords, (unsigned long long)r->orig_va, r->orig_nwords,
                    (unsigned long long)dsc_base);
            exit(1);
        }
        uint64_t c_off = (r->clone_va - dsc_base) >> A64OPT_CLONEMAP_SHIFT;
        uint64_t o_off = (r->orig_va - dsc_base) >> A64OPT_CLONEMAP_SHIFT;
        if (c_off > UINT32_MAX || o_off > UINT32_MAX) {
            fprintf(stderr, "a64plan2: clonemap offset exceeds 16 GiB span (clone=%llx orig=%llx base=%llx)\n",
                    (unsigned long long)r->clone_va, (unsigned long long)r->orig_va, (unsigned long long)dsc_base);
            exit(1);
        }
        if (i > 0) {
            uint64_t prev_end = cm_recs[i - 1].clone_va + 4ull * cm_recs[i - 1].clone_nwords;
            if (prev_end > r->clone_va) {
                fprintf(stderr, "a64plan2: overlapping clonemap entries (%llx..%llx vs %llx)\n",
                        (unsigned long long)cm_recs[i - 1].clone_va, (unsigned long long)prev_end,
                        (unsigned long long)r->clone_va);
                exit(1);
            }
        }
    }

    uint64_t total_bytes = clonemap_table_bytes(n_cm_recs);
    int64_t best = -1;
    uint64_t best_va = 0, best_avail = 0;
    for (size_t gi = 0; gi < nsgaps; gi++) {
        uint64_t cand = (sgaps[gi].va + sgaps[gi].used + 15ull) & ~15ull;
        if (cand >= sgaps[gi].va + sgaps[gi].size)
            continue;
        uint64_t avail = (sgaps[gi].va + sgaps[gi].size) - cand;
        if (avail >= total_bytes && avail > best_avail) {
            best = (int64_t)gi;
            best_va = cand;
            best_avail = avail;
        }
    }
    if (best < 0) {
        fprintf(stderr, "a64plan2: no contiguous RX gap for clonemap (%zu entries, %" PRIu64 " bytes)\n", n_cm_recs,
                total_bytes);
        exit(1);
    }

    struct a64opt_clonemap_hdr hdr = {
        .magic = A64OPT_CLONEMAP_MAGIC,
        .count = (uint32_t)n_cm_recs,
        .dsc_base = dsc_base,
        .hdr_unslid_va = best_va,
    };
    emit_blob_patches(best_va, &hdr, sizeof(hdr));
    uint64_t cur_va = best_va + sizeof(hdr);
    for (size_t i = 0; i < n_cm_recs; i++) {
        struct a64opt_clonemap_entry e = {
            .clone_off = (uint32_t)((cm_recs[i].clone_va - dsc_base) >> A64OPT_CLONEMAP_SHIFT),
            .clone_len = cm_recs[i].clone_nwords,
            .orig_off = (uint32_t)((cm_recs[i].orig_va - dsc_base) >> A64OPT_CLONEMAP_SHIFT),
            .orig_len = cm_recs[i].orig_nwords,
        };
        emit_blob_patches(cur_va, &e, sizeof(e));
        cur_va += sizeof(e);
    }
    sgaps[best].used = (best_va + total_bytes) - sgaps[best].va;

    for (size_t i = 0; i < n_cm_anchors; i++) {
        size_t idx = cm_anchors[i].patch_idx;
        uint64_t anchor_va = cm_anchors[i].anchor_va;
        if (idx + 1 >= npatch || patches[idx].va != anchor_va || patches[idx + 1].va != anchor_va + 4) {
            fprintf(stderr, "a64plan2: clonemap anchor patch slot mismatch at %llx\n", (unsigned long long)anchor_va);
            exit(1);
        }
        uint64_t rel = (uint64_t)((int64_t)(best_va - anchor_va));
        patches[idx].w = (uint32_t)(rel & 0xFFFFFFFFu);
        patches[idx + 1].w = (uint32_t)(rel >> 32);
    }

    printf("clonemap: %zu entries (%.1f KB at 0x%llx, base 0x%llx), linked %zu anchor(s)\n", n_cm_recs,
           total_bytes / 1024.0, (unsigned long long)best_va, (unsigned long long)dsc_base, n_cm_anchors);
    return best_va;
}

static void mark_spliced_sites_done(const struct site *sites, size_t nsites, uint8_t *done, uint64_t *by_splice,
                                    uint64_t *hot_sites, uint64_t *hot_ok, uint64_t *lr_dead)
{
    for (size_t i = 0; i < nsites; i++) {
        int q = map_of(sites[i].va);
        if (q < 0)
            continue;
        int f = fm[q].file;
        uint64_t x = (fm[q].off + sites[i].va - fm[q].addr) / 4;
        if (BITV(splice_bits[f], x) && !done[i]) {
            done[i] = 1;
            (*by_splice)++;
            if (sites[i].hot) {
                (*hot_sites)++;
                (*hot_ok)++;
            }
            *lr_dead += sites[i].lr_dead;
        }
    }
}

static void apply_splices(const uint8_t *m, const char *splice_path, const struct site *sites, size_t nsites,
                          uint8_t *done, uint64_t *by_splice, uint64_t *hot_sites, uint64_t *hot_ok, uint64_t *lr_dead)
{
    uint64_t bsz = 0;
    const uint8_t *raw = mapfile(splice_path, &bsz);
    struct a64x_splice_bundle sb;
    char err[256];
    if (a64x_splice_open(raw, (size_t)bsz, &sb, err, sizeof(err)) != 0) {
        fprintf(stderr, "a64plan2: splice bundle %s: %s\n", splice_path, err);
        exit(1);
    }

    collect_splice_gaps(m);

    uint64_t inplace_words = 0;
    for (uint32_t i = 0; i < sb.ninplace; i++) {
        const struct a64x_splice_inplace *ip = &sb.inplace[i];
        const char *dylib = a64x_splice_str(&sb, ip->dylib_off);
        const char *sym = a64x_splice_str(&sb, ip->sym_off);
        uint64_t base_va = ip->target_va;
        if (*sym) {
            if (!resolve_dsc_sym(m, dylib, sym, &base_va)) {
                fprintf(stderr, "a64plan2: splice inplace symbol %s!%s not found\n", dylib, sym);
                exit(1);
            }
        }
        uint64_t va = base_va + ip->offset;
        for (uint32_t k = 0; k < ip->nwords; k++) {
            uint32_t expect = u32(sb.code, ip->stock_off + 4ull * k);
            uint32_t actual = word_at(va + 4ull * k);
            if (actual != expect) {
                fprintf(stderr, "a64plan2: splice inplace %s!%s+0x%x[%u] stock mismatch: got %08x want %08x\n", dylib,
                        *sym ? sym : "-", ip->offset, k, actual, expect);
                exit(1);
            }
        }
        for (uint32_t k = 0; k < ip->nwords; k++)
            add_patch(va + 4ull * k, u32(sb.code, ip->patch_off + 4ull * k));
        mark_spliced_range(va, ip->nwords);
        record_native_splice(va, va + 4ull * ip->nwords);
        inplace_words += ip->nwords;
    }

    uint64_t gap_bytes_used = 0;
    uint32_t total_entries = 0, total_imports = 0;
    for (uint32_t ui = 0; ui < sb.nunits; ui++) {
        const struct a64x_splice_unit *u = &sb.units[ui];
        const char *uname = a64x_splice_str(&sb, u->name_off);
        uint64_t *entry_va = calloc(u->nentries ? u->nentries : 1, sizeof(uint64_t));
        uint64_t *imp_va = calloc(u->nimports ? u->nimports : 1, sizeof(uint64_t));
        uint64_t ref_lo = UINT64_MAX, ref_hi = 0;

        for (uint32_t j = 0; j < u->nentries; j++) {
            const struct a64x_splice_entry *e = &sb.entries[u->first_entry + j];
            const char *dylib = a64x_splice_str(&sb, e->dylib_off);
            const char *sym = a64x_splice_str(&sb, e->sym_off);
            uint64_t va = e->target_va;
            if (*sym && !resolve_dsc_sym(m, dylib, sym, &va)) {
                fprintf(stderr, "a64plan2: splice unit %s entry %s!%s not found\n", uname, dylib, sym);
                exit(1);
            }
            if (e->stock_word && word_at(va) != e->stock_word) {
                fprintf(stderr, "a64plan2: splice unit %s entry %s!%s @ %llx stock mismatch: got %08x want %08x\n",
                        uname, dylib, *sym ? sym : "-", (unsigned long long)va, word_at(va), e->stock_word);
                exit(1);
            }
            entry_va[j] = va;
            if (va < ref_lo)
                ref_lo = va;
            if (va > ref_hi)
                ref_hi = va;
        }
        for (uint32_t j = 0; j < u->nimports; j++) {
            const struct a64x_splice_import *im = &sb.imports[u->first_import + j];
            const char *dylib = a64x_splice_str(&sb, im->dylib_off);
            const char *sym = a64x_splice_str(&sb, im->sym_off);
            uint64_t va = im->target_va;
            if (*sym && !resolve_dsc_sym(m, dylib, sym, &va)) {
                fprintf(stderr, "a64plan2: splice unit %s import %s!%s not found\n", uname, dylib, sym);
                exit(1);
            }
            if (im->stock_word && word_at(va) != im->stock_word) {
                fprintf(stderr, "a64plan2: splice unit %s import %s!%s @ %llx stock mismatch: got %08x want %08x\n",
                        uname, dylib, *sym ? sym : "-", (unsigned long long)va, word_at(va), im->stock_word);
                exit(1);
            }
            va = (uint64_t)((int64_t)va + im->addend);
            imp_va[j] = va;
            if (im->is_call <= A64X_SPLICE_IMP_BL) {
                if (va < ref_lo)
                    ref_lo = va;
                if (va > ref_hi)
                    ref_hi = va;
            }
        }

        uint64_t align = u->align < 64u ? 64u : u->align;
        int64_t best = -1;
        uint64_t best_dist = UINT64_MAX;
        uint64_t best_va = 0;
        for (size_t gi = 0; gi < nsgaps; gi++) {
            uint64_t cand = (sgaps[gi].va + sgaps[gi].used + align - 1) & ~(align - 1);
            if (cand + u->total_size > sgaps[gi].va + sgaps[gi].size)
                continue;
            uint64_t end = cand + u->total_size;
            if (abs_diff_u64(cand, ref_lo) > (124ull << 20) || abs_diff_u64(cand, ref_hi) > (124ull << 20) ||
                abs_diff_u64(end, ref_lo) > (124ull << 20) || abs_diff_u64(end, ref_hi) > (124ull << 20))
                continue;
            uint64_t d = abs_diff_u64(cand, ref_lo);
            if (d < best_dist) {
                best_dist = d;
                best = (int64_t)gi;
                best_va = cand;
            }
        }
        if (best < 0) {
            fprintf(stderr, "a64plan2: no RX zero gap within +-124 MiB for splice unit %s (%u bytes near %llx)\n",
                    uname, u->total_size, (unsigned long long)ref_lo);
            exit(1);
        }
        sgaps[best].used = (best_va + u->total_size) - sgaps[best].va;
        gap_bytes_used += u->total_size;

        uint8_t *buf = malloc(u->total_size);
        memcpy(buf, sb.code + u->code_off, u->total_size);
        for (uint32_t j = 0; j < u->nrelocs; j++) {
            const struct a64x_splice_reloc *r = &sb.relocs[u->first_reloc + j];
            uint32_t w = u32(buf, r->insn_off), out_w = 0;
            uint64_t pc = best_va + r->insn_off, tgt = best_va + r->target_off;
            bool ok = false;
            if (r->kind == A64X_SPLICE_RELOC_PAGE21)
                ok = a64x_splice_patch_adrp(w, pc, tgt, &out_w);
            else if (r->kind == A64X_SPLICE_RELOC_PAGEOFF12)
                ok = a64x_splice_patch_pageoff12(w, tgt, &out_w);
            else if (r->kind == A64X_SPLICE_RELOC_ADR21)
                ok = a64x_splice_patch_adr(w, pc, tgt, &out_w);
            if (!ok) {
                fprintf(stderr, "a64plan2: splice unit %s reloc %u failed at %llx -> %llx\n", uname, j,
                        (unsigned long long)pc, (unsigned long long)tgt);
                exit(1);
            }
            memcpy(buf + r->insn_off, &out_w, 4);
        }
        for (uint32_t j = 0; j < u->nimports; j++) {
            const struct a64x_splice_import *im = &sb.imports[u->first_import + j];
            uint32_t out_w = 0;
            uint64_t pc = best_va + im->insn_off;
            bool ok = false;
            if (im->is_call == A64X_SPLICE_IMP_B || im->is_call == A64X_SPLICE_IMP_BL)
                ok = a64x_splice_patch_branch26(pc, imp_va[j], im->is_call == A64X_SPLICE_IMP_BL, &out_w);
            else if (im->is_call == A64X_SPLICE_IMP_PAGE21)
                ok = a64x_splice_patch_adrp(u32(buf, im->insn_off), pc, imp_va[j], &out_w);
            else if (im->is_call == A64X_SPLICE_IMP_PAGEOFF12)
                ok = a64x_splice_patch_pageoff12(u32(buf, im->insn_off), imp_va[j], &out_w);
            if (!ok) {
                fprintf(stderr, "a64plan2: splice unit %s import %u (kind %u) failed (%llx -> %llx)\n", uname, j,
                        im->is_call, (unsigned long long)pc, (unsigned long long)imp_va[j]);
                exit(1);
            }
            memcpy(buf + im->insn_off, &out_w, 4);
        }
        size_t unit_patch_base = npatch;
        for (uint32_t o = 0; o < u->total_size; o += 4)
            add_patch(best_va + o, u32(buf, o));
        for (uint32_t o = (u->text_size + 7u) & ~7u; o + 16 <= u->total_size; o += 8) {
            if (u64(buf, o) == A64OPT_CLONEMAP_ANCHOR_MAGIC && u64(buf, o + 8) == 0)
                clonemap_record_anchor(best_va + o + 8, unit_patch_base + (o + 8) / 4);
        }
        free(buf);

        for (uint32_t j = 0; j < u->nentries; j++) {
            const struct a64x_splice_entry *e = &sb.entries[u->first_entry + j];
            uint32_t br = 0;
            if (!a64x_splice_patch_branch26(entry_va[j], best_va + e->code_off, false, &br)) {
                fprintf(stderr, "a64plan2: splice unit %s entry %u out of +-128 MiB range (%llx -> %llx)\n", uname, j,
                        (unsigned long long)entry_va[j], (unsigned long long)(best_va + e->code_off));
                exit(1);
            }
            add_patch(entry_va[j], br);
            mark_spliced_range(entry_va[j], 1);
            record_native_splice(entry_va[j], entry_va[j] + 4ull);
        }
        total_entries += u->nentries;
        total_imports += u->nimports;
        free(entry_va);
        free(imp_va);
    }
    if (n_native_splices > 1)
        qsort(native_splices, n_native_splices, sizeof(*native_splices), cmp_vrange);

    mark_spliced_sites_done(sites, nsites, done, by_splice, hot_sites, hot_ok, lr_dead);

    printf("splices: %u units (%.1f KB in %zu RX gaps), %u entries, %u imports, %u inplace (%" PRIu64 " words)\n",
           sb.nunits, gap_bytes_used / 1024.0, nsgaps, total_entries, total_imports, sb.ninplace, inplace_words);
}

struct opt_cand {
    uint64_t va;
    uint64_t ref_lo;
    uint64_t ref_hi;
    uint32_t nwords;
    uint32_t tier;
    uint32_t in_callers;
    uint64_t base_score;
    uint64_t prof_wt;
    uint64_t score;
    uint64_t bolt_weight;
    int64_t arena_idx;
};

static int cmp_opt_cand(const void *a, const void *b)
{
    const struct opt_cand *x = a, *y = b;
    if (x->score != y->score)
        return x->score > y->score ? -1 : 1;
    return x->va < y->va ? -1 : x->va > y->va;
}

struct opt_clone {
    uint64_t orig_va;
    uint64_t clone_va;
    uint32_t nwords;
    size_t patch_idx;
    size_t cold_patch_idx;
    uint32_t cold_nwords;
};

static int cmp_opt_clone(const void *a, const void *b)
{
    const struct opt_clone *x = a, *y = b;
    return x->orig_va < y->orig_va ? -1 : x->orig_va > y->orig_va;
}

static uint64_t lookup_opt_clone(const struct opt_clone *clones, size_t nclones, uint64_t orig_va)
{
    size_t lo = 0, hi = nclones;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (clones[mid].orig_va < orig_va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < nclones && clones[lo].orig_va == orig_va ? clones[lo].clone_va : 0;
}

static bool fast_opt_disallowed(uint32_t w, bool allow_calls)
{
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u)
        return true; /* BR */
    enum a64x_class c = a64x_classify(w);
    if (c == A64X_PAC_BR)
        return true;
    if (!allow_calls) {
        if ((w & 0xFC000000u) == 0x94000000u || (w & 0xFFFFFC1Fu) == 0xD63F0000u || c == A64X_PAC_BLR)
            return true;
    }
    return false;
}

struct unwind_img {
    uint64_t base;
    uint64_t text_lo;
    uint64_t text_hi;
    const uint8_t *u;
    uint64_t uisz;
};

static struct unwind_img *unwind_imgs;
static size_t n_unwind_imgs, cap_unwind_imgs;

static int cmp_unwind_img(const void *a, const void *b)
{
    const struct unwind_img *x = a, *y = b;
    return x->text_lo < y->text_lo ? -1 : x->text_lo > y->text_lo;
}

static void load_unwind_imgs(const uint8_t *m)
{
    n_unwind_imgs = 0;
    uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint64_t base = u64(m + img_off + 32 * i, 0);
        const uint8_t *mh = vmptr(base, 32);
        if (!mh)
            continue;
        uint32_t ncmds = u32(mh, 16);
        uint64_t text_lo = 0, text_hi = 0, ui = 0, uisz = 0;
        if (!a64x_macho_find_sect(mh, ncmds, "__TEXT", "__unwind_info", &ui, &uisz, NULL) || !ui || uisz < 28)
            continue;
        const uint8_t *lc = mh + 32;
        for (uint32_t c = 0; c < ncmds; c++, lc += u32(lc, 4)) {
            if (u32(lc, 0) == 0x19 && !memcmp(lc + 8, "__TEXT\0", 7)) {
                text_lo = u64(lc, 24);
                text_hi = text_lo + u64(lc, 32);
                break;
            }
        }
        const uint8_t *u = vmptr(ui, uisz);
        if (!u || text_hi <= text_lo || u32(u, 0) != 1)
            continue;
        if (n_unwind_imgs == cap_unwind_imgs) {
            cap_unwind_imgs = cap_unwind_imgs ? cap_unwind_imgs * 2 : 4096;
            unwind_imgs = realloc(unwind_imgs, cap_unwind_imgs * sizeof(*unwind_imgs));
        }
        unwind_imgs[n_unwind_imgs++] = (struct unwind_img){base, text_lo, text_hi, u, uisz};
    }
    if (n_unwind_imgs > 1)
        qsort(unwind_imgs, n_unwind_imgs, sizeof(*unwind_imgs), cmp_unwind_img);
}

static void free_unwind_imgs(void)
{
    free(unwind_imgs);
    unwind_imgs = NULL;
    n_unwind_imgs = 0;
    cap_unwind_imgs = 0;
}

static bool unwind_allows_nonleaf_clone(uint64_t fn_va, uint32_t nwords)
{
    size_t lo = 0, hi = n_unwind_imgs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (unwind_imgs[mid].text_hi <= fn_va)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == n_unwind_imgs || fn_va < unwind_imgs[lo].text_lo || fn_va >= unwind_imgs[lo].text_hi)
        return false;
    const struct unwind_img *img = &unwind_imgs[lo];
    if (fn_va < img->base || (fn_va - img->base) + 4ull * nwords > UINT32_MAX)
        return false;

    const uint8_t *u = img->u;
    uint64_t uisz = img->uisz;
    uint32_t fn_off = (uint32_t)(fn_va - img->base);
    uint32_t fn_end = fn_off + 4u * nwords;

    uint32_t common_off = u32(u, 4), common_cnt = u32(u, 8);
    uint32_t idx_off = u32(u, 20), idx_cnt = u32(u, 24);
    if (idx_cnt < 2 || (uint64_t)idx_off + 12ull * idx_cnt > uisz)
        return false;
    uint32_t first_off = u32(u, idx_off);
    uint32_t last_off = u32(u, idx_off + 12ull * (idx_cnt - 1));
    if (fn_off < first_off || fn_off >= last_off)
        return false;

    uint32_t pl = 0, pr = idx_cnt - 1;
    while (pl + 1 < pr) {
        uint32_t mid = pl + (pr - pl) / 2;
        if (u32(u, idx_off + 12ull * mid) <= fn_off)
            pl = mid;
        else
            pr = mid;
    }
    uint32_t page_fn_base = u32(u, idx_off + 12ull * pl);
    uint32_t page_off = u32(u, idx_off + 12ull * pl + 4);
    uint32_t next_page_fn = u32(u, idx_off + 12ull * (pl + 1));
    if (!page_off || (uint64_t)page_off + 8 > uisz || fn_end > next_page_fn)
        return false;

    uint32_t kind = u32(u, page_off);
    uint32_t enc = 0;
    if (kind == 2u) {
        uint64_t eoff = (uint64_t)page_off + u16(u, page_off + 4);
        uint32_t ecnt = u16(u, page_off + 6);
        if (!ecnt || eoff + 8ull * ecnt > uisz || u32(u, eoff) > fn_off)
            return false;
        uint32_t el = 0, er = ecnt;
        while (el + 1 < er) {
            uint32_t mid = el + (er - el) / 2;
            if (u32(u, eoff + 8ull * mid) <= fn_off)
                el = mid;
            else
                er = mid;
        }
        if (el + 1 < ecnt && u32(u, eoff + 8ull * (el + 1)) < fn_end)
            return false;
        enc = u32(u, eoff + 8ull * el + 4);
    } else if (kind == 3u) {
        if ((uint64_t)page_off + 12 > uisz)
            return false;
        uint64_t eoff = (uint64_t)page_off + u16(u, page_off + 4);
        uint32_t ecnt = u16(u, page_off + 6);
        uint64_t encoff = (uint64_t)page_off + u16(u, page_off + 8);
        uint32_t enccnt = u16(u, page_off + 10);
        if (!ecnt || eoff + 4ull * ecnt > uisz || encoff + 4ull * enccnt > uisz)
            return false;
        if (page_fn_base + (u32(u, eoff) & 0x00FFFFFFu) > fn_off)
            return false;
        uint32_t el = 0, er = ecnt;
        while (el + 1 < er) {
            uint32_t mid = el + (er - el) / 2;
            if (page_fn_base + (u32(u, eoff + 4ull * mid) & 0x00FFFFFFu) <= fn_off)
                el = mid;
            else
                er = mid;
        }
        if (el + 1 < ecnt && page_fn_base + (u32(u, eoff + 4ull * (el + 1)) & 0x00FFFFFFu) < fn_end)
            return false;
        uint32_t idx_enc = (u32(u, eoff + 4ull * el) >> 24) & 0xFFu;
        if (idx_enc < common_cnt) {
            if ((uint64_t)common_off + 4ull * idx_enc + 4 > uisz)
                return false;
            enc = u32(u, common_off + 4ull * idx_enc);
        } else if (idx_enc - common_cnt < enccnt) {
            enc = u32(u, encoff + 4ull * (idx_enc - common_cnt));
        } else {
            return false;
        }
    } else {
        return false;
    }

    if (!enc || (enc & 0x40000000u) != 0 || (enc & 0x30000000u) != 0)
        return false;
    uint32_t mode = enc & 0x0F000000u;
    return mode == 0x02000000u || mode == 0x04000000u;
}

static bool in_vranges(const struct vrange *r, size_t n, uint64_t va);

static const uint32_t *a64opt_dsc_lookup_callee(void *ctx, uint64_t callee_va, uint32_t *max_words_out)
{
    (void)ctx;
    if ((callee_va & 3u) != 0)
        return NULL;
    int q = map_of(callee_va);
    if (q < 0 || !(fm[q].prot & 4))
        return NULL;
    int f = fm[q].file;
    uint64_t x0 = (fm[q].off + callee_va - fm[q].addr) / 4;
    if (!BITV(codebits[f], x0) || !BITV(reachbits[f], x0) || in_vranges(native_splices, n_native_splices, callee_va))
        return NULL;
    uint64_t fend = 0;
    if (function_of(callee_va, &fend) != callee_va || fend <= callee_va)
        return NULL;
    if (fend > fm[q].addr + fm[q].size)
        fend = fm[q].addr + fm[q].size;
    uint64_t mw = (fend - callee_va) / 4;
    if (mw > 16u)
        mw = 16u;
    uint32_t avail = 0;
    while (avail < mw && BITV(codebits[f], x0 + avail) &&
           !in_vranges(native_splices, n_native_splices, callee_va + 4ull * avail))
        avail++;
    if (!avail)
        return NULL;
    *max_words_out = avail;
    return (const uint32_t *)(fb[f] + 4 * x0);
}

static const char *const opt_extra_hot_images[] = {
    "/Accelerate.framework/",
    "/vecLib.framework/",
    "/vImage.framework/",
    "/JavaScriptCore.framework/",
    "/WebCore.framework/",
    "/AudioToolbox.framework/",
    "/AudioCodecs",
    "/CoreAudio.framework/",
    "/CoreMedia.framework/",
    "/MediaToolbox.framework/",
    "/VideoToolbox.framework/",
    "/MetalPerformanceShaders",
    "/AppleJPEG.framework/",
    "/CoreVideo.framework/",
    "/Espresso.framework/",
    "/CoreML.framework/",
    NULL,
};

static bool is_opt_extra_hot(const char *ipath)
{
    if (!ipath)
        return false;
    for (int i = 0; opt_extra_hot_images[i]; i++)
        if (strstr(ipath, opt_extra_hot_images[i]))
            return true;
    return false;
}

static bool in_vranges(const struct vrange *r, size_t n, uint64_t va)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (r[mid].hi <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < n && va >= r[lo].lo && va < r[lo].hi;
}

struct img_tier_range {
    uint64_t lo, hi;
    uint32_t tier;
};

static int cmp_img_tier(const void *a, const void *b)
{
    const struct img_tier_range *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static uint32_t lookup_img_tier(const struct img_tier_range *r, size_t n, uint64_t va)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (r[mid].hi <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (lo < n && va >= r[lo].lo && va < r[lo].hi) ? r[lo].tier : 1u;
}

struct bolt_arena_slot {
    uint64_t gap_lo, gap_hi;
    uint64_t cold_pre_lo, cold_pre_hi, cold_pre_cur;
    uint64_t hot_lo, hot_hi, hot_cur;
    uint64_t cold_tail_lo, cold_tail_hi, cold_tail_cur;
    uint64_t est_used;
    uint64_t hot_bytes;
    uint32_t hot_clones;
    bool is_l2_2m;
    bool is_hint64;
};

struct cand_va_ref {
    uint64_t va;
    uint64_t end;
    uint32_t idx;
};

static int cmp_cand_va_ref(const void *a, const void *b)
{
    const struct cand_va_ref *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
}

static int64_t find_cand_exact(const struct cand_va_ref *refs, size_t n, uint64_t va)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (refs[mid].va < va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (lo < n && refs[lo].va == va) ? (int64_t)refs[lo].idx : -1;
}

struct raw_cg_edge {
    uint32_t caller;
    uint32_t callee;
    uint64_t weight;
};

static int cmp_raw_cg_edge(const void *a, const void *b)
{
    const struct raw_cg_edge *x = a, *y = b;
    if (x->caller != y->caller)
        return x->caller < y->caller ? -1 : 1;
    return x->callee < y->callee ? -1 : x->callee > y->callee;
}

static int cmp_bolt_arena_entry(const void *a, const void *b)
{
    const struct switch_bolt_arena_entry *x = a, *y = b;
    return x->unslid_va < y->unslid_va ? -1 : x->unslid_va > y->unslid_va;
}

static bool va_within_branch_range(uint64_t va, uint64_t end_va, uint64_t ref_lo, uint64_t ref_hi, uint64_t max_dist)
{
    return abs_diff_u64(va, ref_lo) <= max_dist && abs_diff_u64(va, ref_hi) <= max_dist &&
           abs_diff_u64(end_va, ref_lo) <= max_dist && abs_diff_u64(end_va, ref_hi) <= max_dist;
}

static int64_t pick_bolt_arena_assign(const struct bolt_arena_slot *arenas, size_t narenas, uint64_t fn_va,
                                      uint64_t ref_lo, uint64_t ref_hi, uint64_t est_bytes, size_t cm_gap,
                                      uint64_t cm_reserve)
{
    int64_t best_l2 = -1, best_h64 = -1, best_fb = -1;
    uint64_t dist_l2 = UINT64_MAX, dist_h64 = UINT64_MAX, dist_fb = UINT64_MAX;
    const uint64_t max_d = (124ull << 20);
    for (size_t gi = 0; gi < narenas; gi++) {
        const struct bolt_arena_slot *a = &arenas[gi];
        uint64_t hot_cap = a->hot_hi > a->hot_lo ? (a->hot_hi - a->hot_lo) : 0;
        if (hot_cap > 0) {
            uint64_t rsv = (gi == cm_gap && a->cold_pre_hi - a->cold_pre_lo < cm_reserve) ? cm_reserve : 0;
            if (a->est_used + est_bytes + rsv <= hot_cap) {
                uint64_t cand = a->hot_lo + a->est_used;
                if (va_within_branch_range(cand, cand + est_bytes, ref_lo, ref_hi, max_d)) {
                    uint64_t d = abs_diff_u64(cand, fn_va);
                    if (a->is_l2_2m && d < dist_l2) {
                        dist_l2 = d;
                        best_l2 = (int64_t)gi;
                    } else if (a->is_hint64 && d < dist_h64) {
                        dist_h64 = d;
                        best_h64 = (int64_t)gi;
                    }
                }
            }
        } else {
            uint64_t pre_cap = a->cold_pre_hi > a->cold_pre_lo ? (a->cold_pre_hi - a->cold_pre_lo) : 0;
            uint64_t rsv = (gi == cm_gap) ? cm_reserve : 0;
            if (a->est_used + est_bytes + rsv <= pre_cap) {
                uint64_t cand = a->cold_pre_lo + a->est_used;
                if (va_within_branch_range(cand, cand + est_bytes, ref_lo, ref_hi, max_d)) {
                    uint64_t d = abs_diff_u64(cand, fn_va);
                    if (d < dist_fb) {
                        dist_fb = d;
                        best_fb = (int64_t)gi;
                    }
                }
            }
        }
    }
    if (best_l2 >= 0)
        return best_l2;
    if (best_h64 >= 0)
        return best_h64;
    return best_fb;
}

static bool alloc_bolt_cold_slot(struct bolt_arena_slot *arenas, size_t narenas, size_t pref_gi, uint64_t hot_va,
                                 uint64_t need_bytes, size_t cm_gap, uint64_t cm_reserve, size_t *out_gi,
                                 bool *out_is_pre, uint64_t *out_va)
{
    int64_t best_gi = -1;
    bool best_pre = true;
    uint64_t best_va = 0, best_dist = UINT64_MAX;
    for (size_t gi = 0; gi < narenas; gi++) {
        const struct bolt_arena_slot *a = &arenas[gi];
        uint64_t pre_rsv = (gi == cm_gap) ? cm_reserve : 0;
        uint64_t cand_pre = (a->cold_pre_cur + 15ull) & ~15ull;
        if (cand_pre < a->cold_pre_hi && a->cold_pre_hi - cand_pre >= need_bytes + pre_rsv) {
            uint64_t d = abs_diff_u64(cand_pre, hot_va);
            if (gi == pref_gi && d <= (960ull << 10)) {
                *out_gi = gi;
                *out_is_pre = true;
                *out_va = cand_pre;
                return true;
            }
            if (d <= (125ull << 20) && d < best_dist) {
                best_dist = d;
                best_gi = (int64_t)gi;
                best_pre = true;
                best_va = cand_pre;
            }
        }
        uint64_t cand_tail = (a->cold_tail_cur + 15ull) & ~15ull;
        if (cand_tail < a->cold_tail_hi && a->cold_tail_hi - cand_tail >= need_bytes) {
            uint64_t d = abs_diff_u64(cand_tail, hot_va);
            if (gi == pref_gi && d <= (960ull << 10)) {
                *out_gi = gi;
                *out_is_pre = false;
                *out_va = cand_tail;
                return true;
            }
            if (d <= (125ull << 20) && d < best_dist) {
                best_dist = d;
                best_gi = (int64_t)gi;
                best_pre = false;
                best_va = cand_tail;
            }
        }
    }
    if (best_gi < 0)
        return false;
    *out_gi = (size_t)best_gi;
    *out_is_pre = best_pre;
    *out_va = best_va;
    return true;
}

static void append_sgap_free(uint64_t lo, uint64_t hi)
{
    lo = (lo + 15ull) & ~15ull;
    if (hi <= lo || hi - lo < 64ull)
        return;
    if (nsgaps == capsgaps) {
        capsgaps = capsgaps ? capsgaps * 2 : 64;
        sgaps = realloc(sgaps, capsgaps * sizeof(*sgaps));
    }
    sgaps[nsgaps++] = (struct splice_gap){lo, hi - lo, 0};
}

static bool find_main_rx_bolt_slot(uint64_t *hdr_va_out)
{
    for (int q = 0; q < nfm; q++) {
        if (fm[q].file != 0 || fm[q].off != 0 || !(fm[q].prot & 4) || fm[q].size < 4096ull)
            continue;
        uint64_t pg_off = fm[q].size - 4096ull;
        uint64_t pg_va = fm[q].addr + pg_off;
        const uint8_t *p = fb[0] + fm[q].off + pg_off;
        bool ok = true;
        for (uint32_t k = 0; k < 4096 && ok; k += 8) {
            if (u64(p, k) != 0)
                ok = false;
        }
        uint64_t x0 = (fm[q].off + pg_off) / 4;
        for (uint32_t k = 0; k < 1024 && ok; k++) {
            if (BITV(codebits[0], x0 + k) || (refbits[0] && BITV(refbits[0], x0 + k)))
                ok = false;
        }
        if (ok) {
            *hdr_va_out = pg_va;
            return true;
        }
    }
    return false;
}

static void bolt_tbl_add(struct switch_bolt_arena_table *tbl, uint64_t va, uint64_t size, uint32_t flags,
                         uint32_t clones, uint64_t hot_bytes, uint32_t *cnt, uint64_t *bytes)
{
    if (!size || tbl->count >= SWITCH_BOLT_ARENA_MAX)
        return;
    tbl->entries[tbl->count++] = (struct switch_bolt_arena_entry){
        .unslid_va = va,
        .size = size,
        .flags = flags,
        .clone_count = clones,
        .hot_bytes = hot_bytes,
    };
    (*cnt)++;
    *bytes += size;
}

static uint64_t redirect_patch_range(size_t base_idx, uint32_t count, const struct opt_clone *clones, size_t nclones)
{
    uint64_t redirected = 0;
    for (uint32_t k = 0; k < count; k++) {
        struct patch *p = &patches[base_idx + k];
        if ((p->w & 0x7C000000u) != 0x14000000u)
            continue;
        uint64_t tgt = p->va + (uint64_t)((int64_t)((int32_t)(p->w << 6) >> 6) * 4);
        uint64_t cva = lookup_opt_clone(clones, nclones, tgt);
        uint32_t new_br = 0;
        if (!cva || !a64x_splice_patch_branch26(p->va, cva, (p->w >> 31) != 0, &new_br))
            continue;
        p->w = new_br;
        redirected++;
    }
    return redirected;
}

static void apply_a64opt_clones(const uint8_t *m, uint64_t budget_kb, const char *profile_path,
                                const struct site *sites, size_t nsites, uint8_t *done, uint64_t *by_splice,
                                uint64_t *hot_sites, uint64_t *hot_ok, uint64_t *lr_dead)
{
    if (!budget_kb)
        return;
    if (!nsgaps)
        collect_splice_gaps(m);
    if (!nsgaps)
        return;

    const bool allow_calls = (n_cm_anchors > 0);
    if (allow_calls)
        load_unwind_imgs(m);

    struct vrange *extra_hot = NULL;
    size_t nextra = 0, capextra = 0;
    struct img_tier_range *tiers = NULL;
    size_t ntiers = 0, captiers = 0;
    {
        uint32_t img_off = u32(m, 0x1C0), img_cnt = u32(m, 0x1C4);
        for (uint32_t i = 0; i < img_cnt; i++) {
            const char *ipath = (const char *)(m + u32(m + img_off + 32 * i, 24));
            bool extra = is_opt_extra_hot(ipath);
            uint32_t tier = bolt_framework_tier(ipath);
            uint64_t addr = u64(m + img_off + 32 * i, 0);
            const uint8_t *mh = vmptr(addr, 32);
            if (!mh)
                continue;
            uint32_t ncmds = u32(mh, 16);
            const uint8_t *lc = mh + 32;
            for (uint32_t c = 0; c < ncmds; c++) {
                if (u32(lc, 0) == 0x19 && (u32(lc, 60) & 4)) {
                    uint64_t vm = u64(lc, 24), vsz = u64(lc, 32);
                    if (vsz) {
                        if (extra) {
                            if (nextra == capextra) {
                                capextra = capextra ? capextra * 2 : 256;
                                extra_hot = realloc(extra_hot, capextra * sizeof(*extra_hot));
                            }
                            extra_hot[nextra++] = (struct vrange){vm, vm + vsz};
                        }
                        if (tier > 1u) {
                            if (ntiers == captiers) {
                                captiers = captiers ? captiers * 2 : 512;
                                tiers = realloc(tiers, captiers * sizeof(*tiers));
                            }
                            tiers[ntiers++] = (struct img_tier_range){vm, vm + vsz, tier};
                        }
                    }
                }
                lc += u32(lc, 4);
            }
        }
        if (nextra > 1)
            qsort(extra_hot, nextra, sizeof(*extra_hot), cmp_vrange);
        if (ntiers > 1)
            qsort(tiers, ntiers, sizeof(*tiers), cmp_img_tier);
    }

    struct bolt_profile bprof = {0};
    if (profile_path && !bolt_profile_load(profile_path, &bprof)) {
        fprintf(stderr, "a64plan2: cannot open profile %s\n", profile_path);
        exit(1);
    }

    struct opt_cand *cands = NULL;
    size_t ncands = 0, capcands = 0;
    size_t prof_matched = 0, prof_cands = 0;
    uint64_t prof_matched_wt = 0;
    uint64_t skipped_unwind = 0;
    for (size_t i = 0; i < nfstarts; i++) {
        uint64_t fn_va = fstarts[i];
        int q = map_of(fn_va);
        if (q < 0 || !(fm[q].prot & 4))
            continue;
        int f = fm[q].file;
        uint64_t x0 = (fm[q].off + fn_va - fm[q].addr) / 4;
        if (!BITV(codebits[f], x0) || !BITV(reachbits[f], x0) || BITV(splice_bits[f], x0))
            continue;
        bool is_hot = BITV(hotbits[f], x0) || in_vranges(extra_hot, nextra, fn_va);
        uint32_t tier = lookup_img_tier(tiers, ntiers, fn_va);

        uint64_t raw_end = (i + 1 < nfstarts) ? fstarts[i + 1] : fm[q].addr + fm[q].size;
        if (raw_end > fm[q].addr + fm[q].size)
            raw_end = fm[q].addr + fm[q].size;
        if (raw_end <= fn_va + 4)
            continue;
        uint64_t max_words = (raw_end - fn_va) / 4;
        if (max_words > 2048u)
            continue;

        uint32_t nwords = 0;
        while (nwords < max_words && BITV(codebits[f], x0 + nwords))
            nwords++;
        while (nwords > 0 && !BITV(reachbits[f], x0 + nwords - 1))
            nwords--;
        if (nwords < 2)
            continue;

        bool safe = true;
        bool has_loop = false;
        bool has_calls = false;
        uint64_t fn_end = fn_va + 4ull * nwords;
        uint64_t pwt = bolt_profile_node_weight(&bprof, fn_va) + bolt_profile_bucket_weight(&bprof, fn_va, fn_end);
        if (pwt > 0) {
            prof_matched++;
            prof_matched_wt += pwt;
        }
        uint64_t ref_lo = fn_va, ref_hi = fn_end;
        uint32_t n_fp16_vec = 0, n_fp16_scal = 0, n_stubs = 0, n_pac = 0, n_chk = 0, n_tiny_bl = 0, n_pac_blr = 0;
        const uint32_t *wptr = (const uint32_t *)(fb[f] + 4 * x0);
        for (uint32_t k = 0; k < nwords; k++) {
            if (k > 0 && (BITV(extrefbits[f], x0 + k) || BITV(splice_bits[f], x0 + k))) {
                safe = false;
                break;
            }
            uint32_t w = wptr[k];
            if (fast_opt_disallowed(w, allow_calls)) {
                safe = false;
                break;
            }
            uint64_t pc = fn_va + 4ull * k;
            if ((w & 0xFC000000u) == 0x94000000u) {
                has_calls = true;
                uint64_t tgt = pc + (uint64_t)((int64_t)((int32_t)(w << 6) >> 6) * 4);
                if (tgt > fn_va && tgt < fn_end) {
                    safe = false;
                    break;
                }
                if (tgt != fn_va) {
                    if (tgt < ref_lo)
                        ref_lo = tgt;
                    if (tgt > ref_hi)
                        ref_hi = tgt;
                    if (allow_calls && is_hot) {
                        uint64_t cend = 0;
                        if (function_of(tgt, &cend) == tgt && cend > tgt && cend - tgt <= 64ull &&
                            !in_vranges(native_splices, n_native_splices, tgt))
                            n_tiny_bl++;
                    }
                }
            } else if ((w & 0xFC000000u) == 0x14000000u) {
                uint64_t tgt = pc + (uint64_t)((int64_t)((int32_t)(w << 6) >> 6) * 4);
                if (tgt < fn_va || tgt >= fn_end) {
                    if (tgt < ref_lo)
                        ref_lo = tgt;
                    if (tgt > ref_hi)
                        ref_hi = tgt;
                }
            } else if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
                has_calls = true;
            }
            if (has_backward_branch(w))
                has_loop = true;
            if (BITV(chk_head[f], x0 + k))
                n_chk++;
            enum a64x_class c = a64x_classify(w);
            if (c == A64X_PAC_BLR) {
                has_calls = true;
                n_pac_blr++;
            }
            if (is_stub_class(c, w)) {
                n_stubs++;
                if (c == A64X_FP16) {
                    if ((w & 0x1E000000u) == 0x0E000000u)
                        n_fp16_vec++;
                    else
                        n_fp16_scal++;
                }
            } else if (a64x_is_pac_nop(w)) {
                n_pac++;
            }
        }
        if (!safe)
            continue;
        if (has_calls && !unwind_allows_nonleaf_clone(fn_va, nwords)) {
            skipped_unwind++;
            continue;
        }
        if (!pwt && !is_hot && n_stubs == 0)
            continue;
        if (!pwt && n_stubs == 0 && n_chk == 0 && n_pac < 2 &&
            !(allow_calls && is_hot && (n_tiny_bl > 0 || (n_pac_blr > 0 && nwords <= 256u))))
            continue;

        uint64_t base_score =
            (uint64_t)n_fp16_vec * (has_loop ? 1200ull : 200ull) +
            (uint64_t)n_fp16_scal * (has_loop ? 350ull : 100ull) + (uint64_t)n_stubs * (has_loop ? 120ull : 40ull) +
            (uint64_t)n_tiny_bl * (has_loop ? 60ull : 15ull) + (uint64_t)n_pac_blr * (has_loop ? 24ull : 8ull) +
            (uint64_t)n_chk * 20ull + (uint64_t)n_pac * 3ull;
        uint64_t weighted = is_hot ? base_score * 4ull : base_score;
        uint64_t pwt_capped = pwt > 100000000ull ? 100000000ull : pwt;
        uint64_t score = pwt_capped * 10000000ull + (weighted * 64ull) / ((uint64_t)nwords + 16ull);
        if (pwt > 0)
            prof_cands++;
        if (ncands == capcands) {
            capcands = capcands ? capcands * 2 : 4096;
            cands = realloc(cands, capcands * sizeof(*cands));
        }
        cands[ncands++] = (struct opt_cand){fn_va, ref_lo, ref_hi, nwords, tier, 0, base_score, pwt, score, 0, -1};
    }
    free(extra_hot);
    free(tiers);

    /* Build static direct BL/B call graph and incoming caller counts over candidates. */
    struct cand_va_ref *va_refs = ncands ? malloc(ncands * sizeof(*va_refs)) : NULL;
    struct raw_cg_edge *cg_edges = NULL;
    size_t n_cg_edges = 0, cap_cg_edges = 0;
    if (ncands > 0 && va_refs) {
        for (size_t i = 0; i < ncands; i++) {
            va_refs[i] = (struct cand_va_ref){cands[i].va, cands[i].va + 4ull * cands[i].nwords, (uint32_t)i};
        }
        qsort(va_refs, ncands, sizeof(*va_refs), cmp_cand_va_ref);
        for (int xi = 0; xi < nxmaps; xi++) {
            const struct fmap *q = &fm[xmaps[xi]];
            int f = q->file;
            const uint32_t *w = (const uint32_t *)(fb[f] + q->off);
            uint64_t nw = q->size / 4;
            for (uint64_t k = 0; k < nw; k++) {
                uint64_t x = q->off / 4 + k;
                if (!BITV(codebits[f], x) || BITV(chk_head[f], x) || BITV(chk_body[f], x))
                    continue;
                uint32_t insn = w[k];
                if ((insn & 0x7C000000u) != 0x14000000u)
                    continue;
                uint64_t va = q->addr + 4ull * k;
                uint64_t tgt = va + (uint64_t)((int64_t)((int32_t)(insn << 6) >> 6) * 4);
                int64_t callee = find_cand_exact(va_refs, ncands, tgt);
                if (callee >= 0 && cands[callee].in_callers < UINT32_MAX)
                    cands[callee].in_callers++;
            }
        }
        for (size_t i = 0; i < ncands; i++) {
            uint64_t callers = cands[i].in_callers > 256u ? 256u : cands[i].in_callers;
            uint64_t bonus = ((uint64_t)cands[i].tier * (1ull + callers) * 8ull) / ((uint64_t)cands[i].nwords + 16ull);
            cands[i].score += bonus;
            uint64_t pwt_capped = cands[i].prof_wt > 100000000ull ? 100000000ull : cands[i].prof_wt;
            cands[i].bolt_weight = pwt_capped * 100000000ull + (1ull + callers) * (uint64_t)cands[i].tier *
                                                                   (cands[i].base_score ? cands[i].base_score : 1ull);
        }
    }
    free(va_refs);

    /* Partition every RX zero gap into aligned 2 MiB / 64 KiB hot super-arena + separate cold zone(s). */
    size_t narenas = nsgaps;
    struct bolt_arena_slot *arenas = calloc(narenas, sizeof(*arenas));
    size_t cm_gap = 0;
    uint64_t best_cm_space = 0;
    for (size_t gi = 0; gi < narenas; gi++) {
        uint64_t free_lo = (sgaps[gi].va + sgaps[gi].used + 4095ull) & ~4095ull;
        uint64_t free_hi = sgaps[gi].va + sgaps[gi].size;
        struct bolt_arena_slot *a = &arenas[gi];
        a->gap_lo = free_lo;
        a->gap_hi = free_hi;
        if (free_hi <= free_lo)
            continue;
        uint64_t lo2m = (free_lo + SWITCH_BOLT_L2_BLOCK_BYTES - 1ull) & ~(SWITCH_BOLT_L2_BLOCK_BYTES - 1ull);
        uint64_t hi2m = free_hi & ~(SWITCH_BOLT_L2_BLOCK_BYTES - 1ull);
        uint64_t lo64 = (free_lo + SWITCH_BOLT_HINT64_BYTES - 1ull) & ~(SWITCH_BOLT_HINT64_BYTES - 1ull);
        uint64_t hi64 = free_hi & ~(SWITCH_BOLT_HINT64_BYTES - 1ull);
        uint64_t hlo = free_lo, hhi = free_lo, pre_hi = free_hi, tail_lo = free_hi;
        if (lo2m + SWITCH_BOLT_L2_BLOCK_BYTES <= hi2m) {
            a->is_l2_2m = a->is_hint64 = true;
            hlo = pre_hi = lo2m;
            hhi = tail_lo = hi2m;
        } else if (lo64 + SWITCH_BOLT_HINT64_BYTES <= hi64) {
            a->is_hint64 = true;
            if (lo64 == free_lo && hi64 == free_hi && (hi64 - lo64) >= 2ull * SWITCH_BOLT_HINT64_BYTES) {
                hi64 -= SWITCH_BOLT_HINT64_BYTES;
            }
            hlo = pre_hi = lo64;
            hhi = tail_lo = hi64;
        }
        a->cold_pre_lo = a->cold_pre_cur = free_lo;
        a->cold_pre_hi = pre_hi;
        a->hot_lo = a->hot_cur = hlo;
        a->hot_hi = hhi;
        a->cold_tail_lo = a->cold_tail_cur = tail_lo;
        a->cold_tail_hi = free_hi;
        uint64_t cm_avail = (a->cold_pre_hi - a->cold_pre_lo) >= (128ull << 10) ? (a->cold_pre_hi - a->cold_pre_lo)
                                                                                : (free_hi - free_lo);
        if (cm_avail > best_cm_space) {
            best_cm_space = cm_avail;
            cm_gap = gi;
        }
    }

    if (ncands > 0) {
        qsort(cands, ncands, sizeof(*cands), cmp_opt_cand);
        struct cand_va_ref *sorted_refs = malloc(ncands * sizeof(*sorted_refs));
        for (size_t i = 0; i < ncands; i++)
            sorted_refs[i] = (struct cand_va_ref){cands[i].va, cands[i].va + 4ull * cands[i].nwords, (uint32_t)i};
        qsort(sorted_refs, ncands, sizeof(*sorted_refs), cmp_cand_va_ref);
        for (size_t ci = 0; ci < ncands; ci++) {
            uint64_t fn_va = cands[ci].va;
            int q = map_of(fn_va);
            if (q < 0)
                continue;
            int f = fm[q].file;
            uint64_t x0 = (fm[q].off + fn_va - fm[q].addr) / 4;
            const uint32_t *wptr = (const uint32_t *)(fb[f] + 4 * x0);
            size_t edge_start = n_cg_edges;
            for (uint32_t k = 0; k < cands[ci].nwords; k++) {
                uint32_t insn = wptr[k];
                if ((insn & 0x7C000000u) != 0x14000000u)
                    continue;
                uint64_t pc = fn_va + 4ull * k;
                uint64_t tgt = pc + (uint64_t)((int64_t)((int32_t)(insn << 6) >> 6) * 4);
                int64_t callee = find_cand_exact(sorted_refs, ncands, tgt);
                if (callee >= 0 && (size_t)callee != ci) {
                    if (n_cg_edges == cap_cg_edges) {
                        cap_cg_edges = cap_cg_edges ? cap_cg_edges * 2 : 4096;
                        cg_edges = realloc(cg_edges, cap_cg_edges * sizeof(*cg_edges));
                    }
                    cg_edges[n_cg_edges++] = (struct raw_cg_edge){(uint32_t)ci, (uint32_t)callee, 0};
                }
            }
            size_t out_deg = n_cg_edges - edge_start;
            if (out_deg > 0) {
                uint64_t ew = cands[ci].bolt_weight / out_deg;
                if (ew == 0)
                    ew = 1ull;
                for (size_t ei = edge_start; ei < n_cg_edges; ei++)
                    cg_edges[ei].weight = ew;
            }
        }
        for (size_t ei = 0; ei < bprof.nedges; ei++) {
            int64_t caller = find_cand_exact(sorted_refs, ncands, bprof.edges[ei].caller_va);
            int64_t callee = find_cand_exact(sorted_refs, ncands, bprof.edges[ei].callee_va);
            if (caller >= 0 && callee >= 0 && caller != callee) {
                if (n_cg_edges == cap_cg_edges) {
                    cap_cg_edges = cap_cg_edges ? cap_cg_edges * 2 : 4096;
                    cg_edges = realloc(cg_edges, cap_cg_edges * sizeof(*cg_edges));
                }
                uint64_t ew_capped = bprof.edges[ei].weight > 100000000ull ? 100000000ull : bprof.edges[ei].weight;
                cg_edges[n_cg_edges++] =
                    (struct raw_cg_edge){(uint32_t)caller, (uint32_t)callee, ew_capped * 100000000ull};
            }
        }
        free(sorted_refs);
        if (n_cg_edges > 1) {
            qsort(cg_edges, n_cg_edges, sizeof(*cg_edges), cmp_raw_cg_edge);
            size_t w = 0;
            for (size_t i = 0; i < n_cg_edges; i++) {
                if (w && cg_edges[i].caller == cg_edges[w - 1].caller && cg_edges[i].callee == cg_edges[w - 1].callee)
                    cg_edges[w - 1].weight += cg_edges[i].weight;
                else
                    cg_edges[w++] = cg_edges[i];
            }
            n_cg_edges = w;
        }
    }

    /* Assign top candidates up to budget_kb to reachable 2 MiB / 64 KiB super-arenas. */
    const uint64_t budget_bytes = budget_kb * 1024ull;
    uint64_t est_budget_used = 0;
    size_t assigned_cnt = 0;
    uint32_t *arena_counts = calloc(narenas, sizeof(uint32_t));
    for (size_t ci = 0; ci < ncands && est_budget_used < budget_bytes; ci++) {
        uint64_t cm_rsv = allow_calls ? (clonemap_table_bytes(assigned_cnt + 256u) + 8192ull) : 0;
        uint64_t est_b = ((uint64_t)cands[ci].nwords * 4ull + 64ull + 15ull) & ~15ull;
        int64_t gi = pick_bolt_arena_assign(arenas, narenas, cands[ci].va, cands[ci].ref_lo, cands[ci].ref_hi, est_b,
                                            cm_gap, cm_rsv);
        if (gi < 0)
            continue;
        cands[ci].arena_idx = gi;
        arenas[gi].est_used += est_b;
        arena_counts[gi]++;
        est_budget_used += est_b;
        assigned_cnt++;
    }

    uint64_t used_bytes = 0, tot_cold_bytes = 0;
    struct opt_clone *clones = NULL;
    size_t nclones = 0, capclones = 0;
    size_t prof_cloned = 0;
    uint64_t prof_cloned_wt = 0;
    uint64_t tot_inlined = 0, tot_callees_inlined = 0;
    uint64_t tot_fp16_loops = 0, tot_fp16_scalar = 0, tot_fp16_mb = 0, tot_fp16_ops = 0;
    uint64_t tot_pac_nops = 0, tot_dead_chk = 0, tot_disc = 0, tot_cold = 0;
    uint32_t tot_cold_split_fns = 0, tot_c3_merges = 0, tot_c3_clusters = 0;
    uint64_t tot_c3_intra = 0, tot_c3_edges = 0;
    int32_t *cand_to_local = ncands ? malloc(ncands * sizeof(int32_t)) : NULL;

    for (size_t gi = 0; gi < narenas && used_bytes < budget_bytes; gi++) {
        uint32_t cnt = arena_counts[gi];
        if (cnt == 0)
            continue;
        uint32_t *members = malloc((size_t)cnt * sizeof(uint32_t));
        struct bolt_node *bnodes = malloc((size_t)cnt * sizeof(*bnodes));
        uint32_t *border = malloc((size_t)cnt * sizeof(uint32_t));
        if (!members || !bnodes || !border) {
            free(members);
            free(bnodes);
            free(border);
            break;
        }
        for (size_t ci = 0; ci < ncands; ci++)
            cand_to_local[ci] = -1;
        uint32_t mpos = 0;
        for (size_t ci = 0; ci < ncands; ci++) {
            if (cands[ci].arena_idx == (int64_t)gi) {
                cand_to_local[ci] = (int32_t)mpos;
                members[mpos] = (uint32_t)ci;
                bnodes[mpos] = (struct bolt_node){
                    .orig_va = cands[ci].va,
                    .size_bytes = cands[ci].nwords * 4u,
                    .tier = cands[ci].tier,
                    .weight = cands[ci].bolt_weight ? cands[ci].bolt_weight : 1ull,
                };
                mpos++;
            }
        }
        struct bolt_edge *bedges = NULL;
        size_t nbedges = 0, capbedges = 0;
        for (size_t ei = 0; ei < n_cg_edges; ei++) {
            int32_t lu = cand_to_local[cg_edges[ei].caller];
            int32_t lv = cand_to_local[cg_edges[ei].callee];
            if (lu >= 0 && lv >= 0 && lu != lv) {
                if (nbedges == capbedges) {
                    capbedges = capbedges ? capbedges * 2 : 512;
                    bedges = realloc(bedges, capbedges * sizeof(*bedges));
                }
                bedges[nbedges++] = (struct bolt_edge){(uint32_t)lu, (uint32_t)lv, cg_edges[ei].weight};
            }
        }
        struct bolt_cluster_stats cstats = {0};
        if (bolt_cluster_order(bnodes, mpos, bedges, nbedges, border, &cstats)) {
            tot_c3_merges += cstats.merges;
            tot_c3_clusters += cstats.clusters_final;
            tot_c3_intra += cstats.intra_cluster_weight;
            tot_c3_edges += cstats.total_edge_weight;
        } else {
            for (uint32_t k = 0; k < mpos; k++)
                border[k] = k;
        }
        free(bedges);
        free(bnodes);

        struct bolt_arena_slot *a = &arenas[gi];
        const bool has_hot_zone = (a->hot_hi > a->hot_lo);

        for (uint32_t bi = 0; bi < mpos && used_bytes < budget_bytes; bi++) {
            uint32_t ci = members[border[bi]];
            uint64_t fn_va = cands[ci].va;
            uint32_t nwords = cands[ci].nwords;
            int q = map_of(fn_va);
            if (q < 0)
                continue;
            int f = fm[q].file;
            uint64_t x0 = (fm[q].off + fn_va - fm[q].addr) / 4;
            if (BITV(splice_bits[f], x0))
                continue;

            uint64_t cm_rsv = allow_calls ? (clonemap_table_bytes(nclones + 64u) + 8192ull) : 0;
            uint64_t zone_lo = has_hot_zone ? a->hot_lo : a->cold_pre_lo;
            uint64_t zone_hi = has_hot_zone ? a->hot_hi : a->cold_pre_hi;
            uint64_t zone_cur = has_hot_zone ? a->hot_cur : a->cold_pre_cur;
            uint64_t rsv = (gi == cm_gap && (!has_hot_zone || (a->cold_pre_hi - a->cold_pre_lo < cm_rsv))) ? cm_rsv : 0;
            uint64_t hot_va = (zone_cur + 15ull) & ~15ull;
            if (hot_va >= zone_hi || zone_hi - hot_va <= rsv)
                continue;
            uint64_t avail = (zone_hi - hot_va) - rsv;
            if (avail < (uint64_t)nwords * 4ull)
                continue;
            if (!va_within_branch_range(hot_va, hot_va + (uint64_t)nwords * 4ull, cands[ci].ref_lo, cands[ci].ref_hi,
                                        (126ull << 20)))
                continue;

            struct a64opt_fn_in in = {
                .words = (const uint32_t *)(fb[f] + 4 * x0),
                .nwords = nwords,
                .orig_va = fn_va,
                .clone_va = hot_va,
                .allow_calls = allow_calls,
                .enable_fp16_loop = true,
                .enable_cold_split = true,
                .enable_tiny_inline = allow_calls,
                .allow_layout_only = (cands[ci].prof_wt > 0),
                .lookup_callee = allow_calls ? a64opt_dsc_lookup_callee : NULL,
                .lookup_ctx = NULL,
            };
            struct a64opt_fn_out out;
            if (a64opt_optimize_fn(&in, &out) != A64OPT_OK)
                continue;

            uint32_t entry_br = 0;
            if (!a64x_splice_patch_branch26(fn_va, hot_va, false, &entry_br)) {
                a64opt_fn_out_free(&out);
                continue;
            }

            /* Try splitting sunk cold blocks out of hot super-arena into a dedicated cold zone. */
            bool did_split = false;
            uint32_t hot_nw = out.nwords, cold_nw = 0;
            uint32_t *hot_buf = NULL, *cold_buf = NULL;
            size_t cold_gi = 0;
            bool cold_is_pre = true;
            uint64_t cold_va = 0;
            if (has_hot_zone && out.stats.cold_blocks_sunk > 0) {
                uint32_t split = bolt_find_cold_split(out.words, out.nwords, out.stats.cold_blocks_sunk);
                if (split > 0 && split < out.nwords) {
                    uint64_t need_cold = 4ull * (out.nwords - split);
                    if (alloc_bolt_cold_slot(arenas, narenas, gi, hot_va, need_cold, cm_gap, cm_rsv, &cold_gi,
                                             &cold_is_pre, &cold_va)) {
                        hot_buf = malloc(((size_t)split + 1) * sizeof(uint32_t));
                        cold_buf = malloc((size_t)(out.nwords - split) * sizeof(uint32_t));
                        if (hot_buf && cold_buf &&
                            bolt_split_hot_cold(out.words, out.nwords, split, hot_va, cold_va, hot_buf, &hot_nw,
                                                cold_buf, &cold_nw) &&
                            4ull * hot_nw <= avail) {
                            did_split = true;
                        } else {
                            free(hot_buf);
                            free(cold_buf);
                            hot_buf = NULL;
                            cold_buf = NULL;
                            hot_nw = out.nwords;
                            cold_nw = 0;
                        }
                    }
                }
            }

            uint64_t hot_bytes = 4ull * hot_nw;
            if (hot_bytes > avail) {
                free(hot_buf);
                free(cold_buf);
                a64opt_fn_out_free(&out);
                continue;
            }

            const uint32_t *emit_hot = did_split ? hot_buf : out.words;
            size_t clone_patch_idx = npatch;
            for (uint32_t k = 0; k < hot_nw; k++)
                add_patch(hot_va + 4ull * k, emit_hot[k]);
            if (has_hot_zone) {
                a->hot_cur = hot_va + hot_bytes;
                a->hot_bytes += hot_bytes;
                a->hot_clones++;
            } else {
                a->cold_pre_cur = hot_va + hot_bytes;
            }
            used_bytes += hot_bytes;

            size_t cold_patch_idx = 0;
            if (did_split) {
                cold_patch_idx = npatch;
                for (uint32_t k = 0; k < cold_nw; k++)
                    add_patch(cold_va + 4ull * k, cold_buf[k]);
                uint64_t cbytes = 4ull * cold_nw;
                if (cold_is_pre)
                    arenas[cold_gi].cold_pre_cur = cold_va + cbytes;
                else
                    arenas[cold_gi].cold_tail_cur = cold_va + cbytes;
                tot_cold_bytes += cbytes;
                tot_cold_split_fns++;
            }
            free(hot_buf);
            free(cold_buf);

            add_patch(fn_va, entry_br);
            mark_spliced_range(fn_va, 1);

            if (nclones == capclones) {
                capclones = capclones ? capclones * 2 : 1024;
                clones = realloc(clones, capclones * sizeof(*clones));
            }
            clones[nclones++] = (struct opt_clone){fn_va, hot_va, hot_nw, clone_patch_idx, cold_patch_idx, cold_nw};
            clonemap_add_record(hot_va, hot_nw, fn_va, nwords);
            if (cands[ci].prof_wt > 0) {
                prof_cloned++;
                prof_cloned_wt += cands[ci].prof_wt;
            }

            tot_inlined += out.stats.inlined_sites;
            tot_callees_inlined += out.stats.callees_inlined;
            tot_fp16_loops += out.stats.fp16_loops_lifted;
            tot_fp16_scalar += out.stats.fp16_scalar_loops_lifted;
            tot_fp16_mb += out.stats.fp16_multiblock_loops_lifted;
            tot_fp16_ops += out.stats.fp16_loop_ops_lifted;
            tot_pac_nops += out.stats.pac_nops_deleted;
            tot_dead_chk += out.stats.dead_checks_deleted;
            tot_disc += out.stats.pac_disc_deleted;
            tot_cold += out.stats.cold_blocks_sunk;
            a64opt_fn_out_free(&out);
            (void)zone_lo;
        }
        free(members);
        free(border);
    }
    free(cand_to_local);
    free(arena_counts);
    free(cg_edges);

    /* Publish 2 MiB / 64 KiB BOLT super-arena descriptor onto main DSC RX trailing zero page. */
    struct switch_bolt_arena_table tbl;
    memset(&tbl, 0, sizeof(tbl));
    uint32_t l2_cnt = 0, h64_cnt = 0;
    uint64_t l2_bytes = 0, h64_bytes = 0;
    uint64_t *hot_reserved_end = calloc(narenas, sizeof(uint64_t));
    for (size_t gi = 0; gi < narenas; gi++) {
        struct bolt_arena_slot *a = &arenas[gi];
        hot_reserved_end[gi] = a->hot_cur;
        if (!a->is_hint64 || a->hot_clones == 0 || a->hot_cur <= a->hot_lo)
            continue;
        if (a->is_l2_2m) {
            uint64_t cur = a->hot_lo;
            uint64_t used_end = a->hot_cur;
            uint64_t l2_start = 0, l2_len = 0, l2_hot = 0;
            uint32_t l2_clones = 0;
            while (cur < used_end) {
                uint64_t rem = used_end - cur;
                if (rem >= (512ull << 10) && cur + SWITCH_BOLT_L2_BLOCK_BYTES <= a->hot_hi) {
                    if (!l2_len)
                        l2_start = cur;
                    l2_len += SWITCH_BOLT_L2_BLOCK_BYTES;
                    l2_hot += rem < SWITCH_BOLT_L2_BLOCK_BYTES ? rem : SWITCH_BOLT_L2_BLOCK_BYTES;
                    l2_clones = a->hot_clones;
                    cur += SWITCH_BOLT_L2_BLOCK_BYTES;
                } else {
                    if (l2_len) {
                        bolt_tbl_add(&tbl, l2_start, l2_len,
                                     SWITCH_BOLT_ARENA_FLAG_L2_2M | SWITCH_BOLT_ARENA_FLAG_HINT64, l2_clones, l2_hot,
                                     &l2_cnt, &l2_bytes);
                        l2_len = 0;
                    }
                    uint64_t end64 = (used_end + SWITCH_BOLT_HINT64_BYTES - 1ull) & ~(SWITCH_BOLT_HINT64_BYTES - 1ull);
                    if (end64 > a->hot_hi)
                        end64 = a->hot_hi;
                    if (end64 > cur)
                        bolt_tbl_add(&tbl, cur, end64 - cur, SWITCH_BOLT_ARENA_FLAG_HINT64, a->hot_clones, rem,
                                     &h64_cnt, &h64_bytes);
                    cur = end64;
                    break;
                }
            }
            if (l2_len)
                bolt_tbl_add(&tbl, l2_start, l2_len, SWITCH_BOLT_ARENA_FLAG_L2_2M | SWITCH_BOLT_ARENA_FLAG_HINT64,
                             l2_clones, l2_hot, &l2_cnt, &l2_bytes);
            hot_reserved_end[gi] = cur > a->hot_cur ? cur : a->hot_cur;
        } else {
            uint64_t end64 = (a->hot_cur + SWITCH_BOLT_HINT64_BYTES - 1ull) & ~(SWITCH_BOLT_HINT64_BYTES - 1ull);
            if (end64 > a->hot_hi)
                end64 = a->hot_hi;
            if (end64 > a->hot_lo && tbl.count < SWITCH_BOLT_ARENA_MAX) {
                bolt_tbl_add(&tbl, a->hot_lo, end64 - a->hot_lo, SWITCH_BOLT_ARENA_FLAG_HINT64, a->hot_clones,
                             a->hot_bytes, &h64_cnt, &h64_bytes);
                hot_reserved_end[gi] = end64;
            }
        }
    }

    /* Rebuild sgaps[] from remaining unused cold/tail ranges so clonemap_emit_and_link never touches hot super-arenas. */
    nsgaps = 0;
    for (size_t gi = 0; gi < narenas; gi++) {
        const struct bolt_arena_slot *a = &arenas[gi];
        append_sgap_free(a->cold_pre_cur, a->cold_pre_hi);
        if (a->hot_hi > a->hot_lo) {
            append_sgap_free(hot_reserved_end[gi], a->hot_hi);
            append_sgap_free(a->cold_tail_cur, a->cold_tail_hi);
        }
    }
    free(hot_reserved_end);
    free(arenas);

    uint64_t hdr_va = 0;
    if (tbl.count > 0 && find_main_rx_bolt_slot(&hdr_va)) {
        if (tbl.count > 1)
            qsort(tbl.entries, tbl.count, sizeof(tbl.entries[0]), cmp_bolt_arena_entry);
        tbl.magic = SWITCH_BOLT_ARENA_MAGIC;
        tbl.version = SWITCH_BOLT_ARENA_VERSION;
        tbl.hdr_unslid_va = hdr_va;
        tbl.total_hot_bytes = used_bytes;
        tbl.total_cold_bytes = tot_cold_bytes;
        tbl.total_hot_funcs = (uint32_t)nclones;
        tbl.total_cold_sunk = tot_cold_split_fns;
        if (bolt_arena_table_valid(&tbl, hdr_va)) {
            const uint8_t *raw = (const uint8_t *)&tbl;
            for (size_t off = 0; off < sizeof(tbl); off += 4) {
                uint32_t w = 0;
                memcpy(&w, raw + off, 4);
                if (w != 0)
                    add_patch(hdr_va + off, w);
            }
        } else {
            hdr_va = 0;
        }
    }

    /* Redirect direct BL / B callers (original DSC code, hot clones, and split cold tails) straight to the clone. */
    uint64_t redirected = 0;
    if (nclones > 0) {
        qsort(clones, nclones, sizeof(*clones), cmp_opt_clone);
        for (int xi = 0; xi < nxmaps; xi++) {
            const struct fmap *q = &fm[xmaps[xi]];
            int f = q->file;
            const uint32_t *w = (const uint32_t *)(fb[f] + q->off);
            uint64_t nw = q->size / 4;
            for (uint64_t k = 0; k < nw; k++) {
                uint64_t x = q->off / 4 + k;
                if (!BITV(codebits[f], x) || BITV(splice_bits[f], x) || BITV(chk_head[f], x) || BITV(chk_body[f], x))
                    continue;
                uint32_t insn = w[k];
                if ((insn & 0x7C000000u) != 0x14000000u)
                    continue;
                uint64_t va = q->addr + 4ull * k;
                uint64_t tgt = va + (uint64_t)((int64_t)((int32_t)(insn << 6) >> 6) * 4);
                uint64_t cva = lookup_opt_clone(clones, nclones, tgt);
                if (!cva)
                    continue;
                uint32_t new_br = 0;
                if (!a64x_splice_patch_branch26(va, cva, (insn >> 31) != 0, &new_br))
                    continue;
                add_patch(va, new_br);
                mark_spliced_range(va, 1);
                redirected++;
            }
        }
        for (size_t ci = 0; ci < nclones; ci++) {
            redirected += redirect_patch_range(clones[ci].patch_idx, clones[ci].nwords, clones, nclones);
            if (clones[ci].cold_nwords > 0)
                redirected += redirect_patch_range(clones[ci].cold_patch_idx, clones[ci].cold_nwords, clones, nclones);
        }
    }

    mark_spliced_sites_done(sites, nsites, done, by_splice, hot_sites, hot_ok, lr_dead);

    printf("a64opt: %zu clones (%.1f KB / %" PRIu64 " KB budget, calls=%s, unwind_skip=%" PRIu64 "), %" PRIu64
           " callers redirected, %" PRIu64 " sites inlined, %" PRIu64 " callees inlined, %" PRIu64
           " FP16 loops (%" PRIu64 " scalar, %" PRIu64 " multi-blk, %" PRIu64 " ops), %" PRIu64
           " dead checks + %" PRIu64 " PAC nops + %" PRIu64 " disc words deleted, %" PRIu64 " cold blocks sunk\n",
           nclones, used_bytes / 1024.0, budget_kb, allow_calls ? "on" : "off", skipped_unwind, redirected, tot_inlined,
           tot_callees_inlined, tot_fp16_loops, tot_fp16_scalar, tot_fp16_mb, tot_fp16_ops, tot_dead_chk, tot_pac_nops,
           tot_disc, tot_cold);
    printf("bolt: %u super-arenas (%u L2-2M = %.1f MiB, %u HINT64 = %.1f KiB), %zu hot funcs (%.1f KiB hot, %.1f KiB "
           "cold split across %u fns), C3 %u merges (%u clusters, %.1f%% intra-cluster edge wt), table @ 0x%llx\n",
           tbl.count, l2_cnt, l2_bytes / (1024.0 * 1024.0), h64_cnt, h64_bytes / 1024.0, nclones, used_bytes / 1024.0,
           tot_cold_bytes / 1024.0, tot_cold_split_fns, tot_c3_merges, tot_c3_clusters,
           tot_c3_edges ? (100.0 * (double)tot_c3_intra / (double)tot_c3_edges) : 0.0, (unsigned long long)hdr_va);
    if (bprof.nnodes || bprof.nbuckets) {
        printf("bolt-profile: %zu nodes + %zu buckets loaded; %zu fns matched (%zu safe cands, %zu cloned = %.1f%% of "
               "matched sample wt)\n",
               bprof.nnodes, bprof.nbuckets, prof_matched, prof_cands, prof_cloned,
               prof_matched_wt ? (100.0 * (double)prof_cloned_wt / (double)prof_matched_wt) : 0.0);
    }

    free_unwind_imgs();
    free(clones);
    free(cands);
    bolt_profile_free(&bprof);
}

static void build_hole_bins(void)
{
    for (int c = 0; c < 4; c++)
        dsu_build(&dh[c], c + 3);
    if (nholes > 0) {
        bin_base = holes[0].va & ~((1ull << BIN_SHIFT) - 1);
        nbins = (int64_t)((holes[nholes - 1].va - bin_base) >> BIN_SHIFT) + 1;
    } else {
        bin_base = 0;
        nbins = 1;
    }
    bin_room = calloc((size_t)nbins, sizeof(int64_t));
    bin_first = calloc((size_t)nbins, sizeof(int64_t));
    bin_end = calloc((size_t)nbins, sizeof(int64_t));
    for (int64_t b = 0; b < nbins; b++)
        bin_first[b] = -1;
    for (size_t i = 0; i < nholes; i++) {
        if (holes[i].used)
            continue;
        int64_t b = (int64_t)((holes[i].va - bin_base) >> BIN_SHIFT);
        if (bin_first[b] < 0)
            bin_first[b] = (int64_t)i;
        bin_end[b] = (int64_t)i + 1;
        bin_room[b] += holes[i].size - 1;
    }
    for (int64_t b = 0; b < nbins; b++)
        if (bin_first[b] < 0)
            bin_first[b] = 0;
}

static void verify_plan_inline_pass(int f, uint64_t base, uint64_t n, uint64_t x0, uint8_t *ver_inlined, bool is_tiny,
                                    uint64_t vcls[A64X_NCLASSES], uint64_t *ok, uint64_t *ok_inline)
{
    uint64_t max_win = is_tiny ? 7u : A64X_STUB_MAX;
    for (uint64_t k = 0; k < n;) {
        uint64_t va = base + 4 * k;
        bool fnd;
        uint32_t nw_w = patch_at(va, &fnd);
        if (!fnd || !BITV(codebits[f], x0 + k) || (is_tiny && BITV(ver_inlined, x0 + k)) ||
            (!is_tiny && !a64x_inline_is_start(nw_w))) {
            k++;
            continue;
        }
        uint32_t ow0 = u32(fb[f], 4 * (x0 + k));
        bool valid_start = is_tiny ? (a64x_inline_tiny_len(ow0) != 0) : a64x_class_is_lse(a64x_classify(ow0));
        if (!valid_start && !BITV(chk_head[f], x0 + k) && !a64x_is_pac_nop(ow0)) {
            k++;
            continue;
        }
        uint64_t p = k;
        uint32_t site_word = 0;
        int tiny_len = 0;
        enum a64x_class site_cls = A64X_OK;
        bool seen_site = false, seen_ldxr = false;
        while (p < n && p - k < max_win) {
            uint64_t xp = x0 + p, pva = base + 4 * p;
            if ((p > k && BITV(refbits[f], xp)) || !BITV(codebits[f], xp) || (is_tiny && BITV(ver_inlined, xp)))
                break;
            bool pf;
            uint32_t pw = patch_at(pva, &pf);
            if (!pf)
                break;
            if (!is_tiny && p > k && seen_ldxr && a64x_inline_is_start(pw))
                break;
            if (is_tiny && tiny_len && p - k >= (uint64_t)tiny_len && pw != 0xD503201Fu)
                break;
            uint32_t ow = u32(fb[f], 4 * xp);
            if (BITV(chk_head[f], xp)) {
                uint32_t clen = dead_check_len(ow);
                if (p + clen > n || (is_tiny && p + clen - k > max_win))
                    break;
                bool ok_c = true, saw = seen_ldxr;
                for (uint32_t j = 0; j < clen && ok_c; j++) {
                    bool jf;
                    uint32_t jw = patch_at(base + 4 * (p + j), &jf);
                    if (!jf || !BITV(codebits[f], xp + j) || (is_tiny && BITV(ver_inlined, xp + j)) ||
                        (j > 0 && BITV(refbits[f], xp + j)))
                        ok_c = false;
                    if (!is_tiny) {
                        if (p + j > k && saw && a64x_inline_is_start(jw))
                            ok_c = false;
                        saw |= a64x_inline_is_ldxr(jw);
                    }
                }
                if (!ok_c)
                    break;
                seen_ldxr = saw;
                p += clen;
                continue;
            }
            if (BITV(chk_body[f], xp))
                break;
            if (!is_tiny) {
                enum a64x_class oc = a64x_classify(ow);
                if (a64x_class_is_lse(oc)) {
                    if (seen_site)
                        break;
                    seen_site = true;
                    site_word = ow;
                    site_cls = oc;
                    seen_ldxr |= a64x_inline_is_ldxr(pw);
                    p++;
                    continue;
                }
            } else {
                int tl = a64x_inline_tiny_len(ow);
                if (tl > 0) {
                    if (seen_site)
                        break;
                    seen_site = true;
                    tiny_len = tl;
                    site_cls = a64x_classify(ow);
                    p++;
                    continue;
                }
            }
            if (a64x_is_pac_nop(ow)) {
                if (!is_tiny)
                    seen_ldxr |= a64x_inline_is_ldxr(pw);
                p++;
                continue;
            }
            break;
        }
        uint64_t win_lo = base + 4 * k, win_hi = base + 4 * p;
        bool valid = seen_site && (is_tiny ? a64x_inline_tiny_follow(win_lo, win_hi, tiny_len, plan_word, NULL)
                                           : (a64x_inline_follow_ext(win_lo, win_hi, plan_word, plan_word, NULL) &&
                                              a64x_inline_ordered(site_word, win_lo, win_hi, plan_word, NULL)));
        if (!valid) {
            k++;
            continue;
        }
        for (uint64_t qk = k; qk < p; qk++) {
            uint64_t xq = x0 + qk;
            ver_inlined[xq >> 3] |= (uint8_t)(1u << (xq & 7));
        }
        vcls[site_cls]++;
        (*ok)++;
        (*ok_inline)++;
        k = p;
    }
}

int a64x_cmd_plan2(int argc, char **argv)
{
    int ch;
    const char *outp = NULL, *dump = NULL, *unplaced_path = NULL, *splice_path = NULL, *profile_path = NULL;
    uint64_t opt_budget_kb = 0;
    int no_shared = 0, no_hops = 0;
    static const struct option long_opts[] = {
        {"bolt-profile", required_argument, NULL, 'B'},
        {NULL, 0, NULL, 0},
    };
    while ((ch = getopt_long(argc, argv, "o:d:u:p:O:P:B:SH", long_opts, NULL)) != -1) {
        if (ch == 'u')
            unplaced_path = optarg;
        if (ch == 'o')
            outp = optarg;
        if (ch == 'd')
            dump = optarg;
        if (ch == 'p')
            splice_path = optarg;
        if (ch == 'O')
            opt_budget_kb = strtoull(optarg, NULL, 10);
        if (ch == 'P' || ch == 'B')
            profile_path = optarg;
        if (ch == 'S')
            no_shared = 1;
        if (ch == 'H')
            no_hops = 1;
    }
    const char *mainpath = argv[optind];
    uint64_t msz;
    const uint8_t *m = mapfile(mainpath, &msz);
    uint32_t sub_off = u32(m, 0x188), sub_cnt = u32(m, 0x18C);
    for (uint32_t f = 0; f <= sub_cnt; f++) {
        char path[4096];
        a64x_dsc_subcache_path(path, sizeof(path), mainpath, m, sub_off, f);
        fb[f] = mapfile(path, &fsz[f]);
        codebits[f] = calloc(fsz[f] / 32 + 1, 1);
        hotbits[f] = calloc(fsz[f] / 32 + 1, 1);
        chk_head[f] = calloc(fsz[f] / 32 + 1, 1);
        chk_body[f] = calloc(fsz[f] / 32 + 1, 1);
        inline_bits[f] = calloc(fsz[f] / 32 + 1, 1);
        splice_bits[f] = calloc(fsz[f] / 32 + 1, 1);
        uint32_t moff = u32(fb[f], 0x10), mcnt = u32(fb[f], 0x14);
        for (uint32_t i = 0; i < mcnt; i++) {
            const uint8_t *e = fb[f] + moff + 32 * i;
            fm[nfm++] = (struct fmap){u64(e, 0), u64(e, 8), u64(e, 16), (int)f, u32(e, 28)};
        }
    }
    load_function_starts(m);
    mark_code(m);
    mark_stub_mappings((int)sub_cnt + 1);
    if (getenv("A64X_CMP"))
        cmp_out = fopen(getenv("A64X_CMP"), "w");
    qsort(secs, nsecs, sizeof(*secs), cmp_sec);
    load_landing_pads(m);
    reach_pass();
    if (getenv("A64X_ISLANDS"))
        isl_out = fopen(getenv("A64X_ISLANDS"), "w");
    uint8_t *orig_code[512] = {0};
    if (getenv("A64X_SIMPLE"))
        for (int f = 0; f < 512; f++)
            if (fb[f]) {
                orig_code[f] = malloc(fsz[f] / 32 + 1);
                memcpy(orig_code[f], codebits[f], fsz[f] / 32 + 1);
            }
    drop_data_islands();
    if (getenv("A64X_SIMPLE")) {
        /*
		 * The kernel's cheap rule for images without a plan (a64x_islands_*: runs cut at UDF, non-code and function
		 * starts; >= 1/32 unallocated = data) against the full analysis above.
		 */
        uint64_t miss_rw = 0, miss_words = 0, lost_code = 0, lost_rw = 0, simple_words = 0;
        for (int q = 0; q < nfm; q++) {
            if (!(fm[q].prot & 4))
                continue;
            int f = fm[q].file;
            uint64_t x0 = fm[q].off / 4, n = fm[q].size / 4;
            uint8_t *data = calloc(n / 8 + 1, 1), *fsl = calloc(n / 8 + 1, 1);
            for (uint64_t k = 0; k < n; k++)
                if (BITV(fsbits[f], x0 + k))
                    fsl[k >> 3] |= 1 << (k & 7);
            struct a64x_islands is = {data, fsl, 0, 0, false, false, 0, 0, 0, 0};
            for (uint64_t k = 0; k < n; k += 1024) {
                uint32_t nw = k + 1024 <= n ? 1024 : (uint32_t)(n - k), wbuf[1024];
                for (uint32_t i = 0; i < nw; i++) {
                    uint64_t x = x0 + k + i;
                    /* non-code words as zero: they close runs like the kernel's code map does */
                    wbuf[i] = BITV(orig_code[f], x) ? u32(fb[f], 4 * x) : 0;
                }
                a64x_islands_page(&is, wbuf, nw, k, fm[q].addr + 4 * k, NULL);
            }
            a64x_islands_end(&is, n);
            simple_words += is.words;
            for (uint64_t k = 0; k < n; k++) {
                uint64_t x = x0 + k;
                if (!BITV(orig_code[f], x))
                    continue;
                uint32_t w = u32(fb[f], 4 * x), one;
                enum a64x_class c = a64x_classify(w);
                bool rw = a64x_rewrite1(w, &one) || a64x_needs_stub(c, w);
                bool full_data = !BITV(codebits[f], x), simple_data = data[k >> 3] & (1 << (k & 7));
                if (full_data && !simple_data) {
                    miss_words++;
                    miss_rw += rw;
                    if (rw && isl_out)
                        fprintf(isl_out, "MISS %llx %08x\n", (unsigned long long)(fm[q].addr + 4 * k), w);
                }
                if (simple_data && BITV(reachbits[f], x)) {
                    lost_code++;
                    lost_rw += rw;
                    if (rw && isl_out)
                        fprintf(isl_out, "LOST %llx %08x\n", (unsigned long long)(fm[q].addr + 4 * k), w);
                }
            }
            free(data);
            free(fsl);
        }
        printf("simple island rule: %llu data words; vs full analysis: %llu data words missed (%llu of them would be "
               "rewritten), "
               "%llu reached code words called data (%llu of them need a rewrite)\n",
               (unsigned long long)simple_words, (unsigned long long)miss_words, (unsigned long long)miss_rw,
               (unsigned long long)lost_code, (unsigned long long)lost_rw);
        return 0;
    }
    if (isl_out)
        fclose(isl_out);
    ranges_from_codebits();
    if (getenv("A64X_CLASSDUMP")) {
        /* every reached code word of the FP16/FCMA/JSCVT/RDM classes: "class word va" */
        FILE *o = fopen(getenv("A64X_CLASSDUMP"), "w");
        for (int q = 0; q < nfm; q++) {
            if (!(fm[q].prot & 4))
                continue;
            int f = fm[q].file;
            for (uint64_t k = 0; k < fm[q].size / 4; k++) {
                uint64_t x = fm[q].off / 4 + k;
                if (!BITV(codebits[f], x))
                    continue;
                uint32_t w = u32(fb[f], 4 * x);
                enum a64x_class c = a64x_classify(w);
                if (c == A64X_FP16 || c == A64X_FCMA || c == A64X_JSCVT || c == A64X_RDM)
                    fprintf(o, "%s %08x %llx %d %d\n", a64x_class_name(c), w, (unsigned long long)(fm[q].addr + 4 * k),
                            BITV(reachbits[f], x) ? 1 : 0, BITV(hotbits[f], x) ? 1 : 0);
            }
        }
        fclose(o);
        return 0;
    }
    if (getenv("A64X_FIND")) {
        uint32_t want[8];
        int nw = 0;
        for (char *t = strtok(getenv("A64X_FIND"), ","); t && nw < 8; t = strtok(NULL, ","))
            want[nw++] = (uint32_t)strtoul(t, NULL, 16);
        for (int q = 0; q < nfm; q++) {
            if (!(fm[q].prot & 4))
                continue;
            int f = fm[q].file;
            for (uint64_t k = 0; k < fm[q].size / 4; k++) {
                uint64_t x = fm[q].off / 4 + k;
                if (!BITV(codebits[f], x))
                    continue;
                uint32_t w = u32(fb[f], 4 * x);
                for (int i = 0; i < nw; i++)
                    if (w == want[i])
                        printf("FOUND %08x at %llx reached %d\n", w, (unsigned long long)(fm[q].addr + 4 * k),
                               BITV(reachbits[f], x) ? 1 : 0);
            }
        }
        return 0;
    }
    if (getenv("A64X_REACH")) {
        load_data_in_code(m);
        FILE *ro = fopen(getenv("A64X_REACH"), "w");
        uint64_t code = 0, rch = 0, mod = 0, mod_un = 0, site = 0, site_un = 0, site_dic = 0, mod_dic = 0;
        for (int q = 0; q < nfm; q++) {
            if (!(fm[q].prot & 4))
                continue;
            int f = fm[q].file;
            for (uint64_t k = 0; k < fm[q].size / 4; k++) {
                uint64_t x = fm[q].off / 4 + k;
                if (!(codebits[f][x >> 3] & (1 << (x & 7))))
                    continue;
                code++;
                bool r = reachbits[f][x >> 3] & (1 << (x & 7));
                rch += r;
                uint32_t w = u32(fb[f], 4 * x), one;
                enum a64x_class c = a64x_classify(w);
                bool st = c == A64X_LSE_CAS || c == A64X_LSE_CASP || c == A64X_LSE_LDOP || c == A64X_LSE_SWP;
                bool md = st || a64x_rewrite1(w, &one) || c != A64X_OK;
                if (!md)
                    continue;
                uint64_t va = fm[q].addr + 4 * k;
                bool dic = ndic && in_dic(va);
                mod++;
                mod_un += !r;
                mod_dic += dic;
                if (st) {
                    site++;
                    site_un += !r;
                    site_dic += dic;
                }
                if (!r)
                    fprintf(ro, "%s %llx %08x %s\n", st ? "SITE" : "WORD", (unsigned long long)va, w,
                            a64x_class_name(c));
            }
        }
        fclose(ro);
        printf("reach: code words %llu reached %llu (%.2f%%), indirect BR stops %llu\n", (unsigned long long)code,
               (unsigned long long)rch, 100.0 * rch / code, (unsigned long long)n_indirect_br);
        printf("reach: modified words %llu unreached %llu in-data-in-code %llu; LSE sites %llu unreached %llu "
               "in-data-in-code %llu\n",
               (unsigned long long)mod, (unsigned long long)mod_un, (unsigned long long)mod_dic,
               (unsigned long long)site, (unsigned long long)site_un, (unsigned long long)site_dic);
        return 0;
    }

    mark_refs();
    /* holes and sites, page by page (the kernel's rule for holes) */
    struct site *sites = NULL;
    size_t nsites = 0, capsites = 0;
    void *walk_buf = malloc(A64X_WALK_BYTES(65536));
    struct a64x_walk walk = a64x_walk_in(walk_buf, 65536);
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4))
            continue;
        const uint8_t *t = fb[fm[q].file] + fm[q].off;
        uint64_t n = fm[q].size / 4, base = fm[q].addr, fo0 = fm[q].off;
        int f = fm[q].file;
        for (uint64_t pg = 0; pg < n; pg += 1024) {
            uint32_t in[1024], out[1024];
            uint32_t nw = pg + 1024 <= n ? 1024 : (uint32_t)(n - pg);
            for (uint32_t x = 0; x < 1024; x++)
                in[x] = x < nw ? u32(t, (pg + x) * 4) : 0;
            memcpy(out, in, sizeof(in));
            hole_page_va = base + 4 * pg;
            a64x_dead_checks(in, out, nw, base + 4 * pg, &plan_code_map, add_hole, NULL);
            for (uint32_t x = 0; x < nw; x++) {
                if (out[x] != in[x] && (out[x] == 0x14000004u || out[x] == 0x14000006u)) {
                    uint64_t xi = (fo0 + 4 * (pg + x)) / 4;
                    uint32_t clen = out[x] & 0xFu;
                    chk_head[f][xi >> 3] |= (uint8_t)(1u << (xi & 7));
                    for (uint32_t j = 0; j < clen; j++) {
                        uint64_t xj = xi + j;
                        chk_body[f][xj >> 3] |= (uint8_t)(1u << (xj & 7));
                    }
                }
            }
            for (uint32_t x = 0; x < nw; x++) {
                uint64_t fo = fo0 + 4 * (pg + x);
                if (!(codebits[f][(fo / 4) >> 3] & (1 << ((fo / 4) & 7))))
                    continue;
                uint32_t w = in[x];
                enum a64x_class c = a64x_classify(w);
                if (!is_stub_class(c, w))
                    continue;
                if (nsites == capsites) {
                    capsites = capsites ? capsites * 2 : 1 << 20;
                    sites = realloc(sites, capsites * sizeof(*sites));
                }
                /* offline: look up to 64 KB ahead (whole functions), not just the page */
                uint64_t k0 = pg + x, avail = n - k0;
                int wn = (int)(avail < 16384 ? avail : 16384);
                const uint32_t *wp = (const uint32_t *)(t + 4 * k0);
                /* the site's own register operands are never scratch; the rest are tested one by one */
                uint32_t cand = (1u << 16) | (1u << 17) | (1u << 30) | (0x7Fu << 9) | 0x1FFu | (0x3FFu << 19);
                uint32_t lr;
                uint64_t fend, fstart = function_of(base + 4 * k0, &fend);
                int q2 = fstart ? map_of(fstart) : -1;
                if (q2 >= 0 && fend > fstart && fend <= fm[q2].addr + fm[q2].size && fend - fstart <= 4u * 65536) {
                    /* the whole function: loops back to before the site and tail calls are understood */
                    const uint32_t *fp = (const uint32_t *)vmptr(fstart, fend - fstart);
                    lr = a64x_dead_regs_flow_fn(fp, (int)((fend - fstart) / 4), (int)((base + 4 * k0 - fstart) / 4),
                                                cand, wide_budget, &walk);
                    if (cmp_out) {
                        static uint64_t nx30;
                        uint32_t lw = a64x_dead_regs_flow(wp, wn, 0, cand, wide_budget, &walk);
                        if (lw & ~lr)
                            fprintf(cmp_out, "LOST %llx %08x win %08x fn %08x\n", (unsigned long long)(base + 4 * k0),
                                    w, lw, lr);
                        if ((lr >> 30) & ~(lw >> 30) & 1) {
                            if (nx30++ % 5000 == 0)
                                fprintf(cmp_out, "X30 %llx %08x fn %llx..%llx\n", (unsigned long long)(base + 4 * k0),
                                        w, (unsigned long long)fstart, (unsigned long long)fend);
                        }
                    }
                } else {
                    lr = a64x_dead_regs_flow(wp, wn, 0, cand, wide_budget, &walk);
                }
                uint32_t vd = 0;
                if (a64x_class_uses_vtemps(c)) {
                    if (q2 >= 0 && fend > fstart && fend <= fm[q2].addr + fm[q2].size && fend - fstart <= 4u * 65536) {
                        const uint32_t *fp = (const uint32_t *)vmptr(fstart, fend - fstart);
                        vd = a64x_dead_vregs_flow(fp, (int)((fend - fstart) / 4), (int)((base + 4 * k0 - fstart) / 4),
                                                  0xFFFFFFFFu, wide_budget, true, &walk);
                    } else {
                        vd = a64x_dead_vregs_flow(wp, wn, 0, 0xFFFFFFFFu, wide_budget, false, &walk);
                    }
                    if (getenv("A64X_NO_VLIVE"))
                        vd = 0;
                    static FILE *vdump;
                    static uint64_t vn;
                    if (!vdump && getenv("A64X_VDUMP"))
                        vdump = fopen(getenv("A64X_VDUMP"), "w");
                    if (vdump && vn++ % 9001 == 0)
                        fprintf(vdump, "%llx %08x vdead %08x\n", (unsigned long long)(base + 4 * k0), w, vd);
                }
                sites[nsites++] = (struct site){base + 4 * (pg + x),
                                                w,
                                                lr & ~(1u << 30),
                                                vd,
                                                (uint8_t)c,
                                                (uint8_t)(((lr >> 30) & 1) && !(a64x_stub_gprs(w) & (1u << 30))),
                                                (uint8_t)((hotbits[f][(fo / 4) >> 3] >> ((fo / 4) & 7)) & 1)};
            }
        }
    }
    free(walk_buf);
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4))
            continue;
        int f = fm[q].file;
        uint64_t nw = fm[q].size / 4, x0 = fm[q].off / 4;
        const uint8_t *t = fb[f] + fm[q].off;
        for (uint64_t k = 1; k < nw;) {
            if (u32(t, 4 * k) != 0 || !BITV(codebits[f], x0 + k)) {
                k++;
                continue;
            }
            uint64_t end = k;
            bool entered = false;
            while (end < nw && u32(t, 4 * end) == 0 && BITV(codebits[f], x0 + end)) {
                entered |= refbits[f] && BITV(refbits[f], x0 + end);
                end++;
            }
            if (!entered && end - k >= 16 && BITV(codebits[f], x0 + k - 1) && a64x_ends_code(u32(t, 4 * (k - 1)))) {
                uint64_t rem = end - k, cur = k;
                while (rem > 0) {
                    uint32_t take = rem > UINT32_MAX ? UINT32_MAX : (uint32_t)rem;
                    add_island(fm[q].addr + 4 * cur, take);
                    cur += take;
                    rem -= take;
                }
            }
            k = end;
        }
    }
    if (nislands > 0)
        qsort(islands, nislands, sizeof(*islands), cmp_island);
    if (nholes > 0)
        qsort(holes, nholes, sizeof(*holes), cmp_hole);
    {
        size_t dup = 0, o = 0;
        for (size_t i = 0; i < nholes; i++) {
            if (o && holes[i].va < holes[o - 1].va + 4u * holes[o - 1].size) {
                dup++;
                continue;
            }
            holes[o++] = holes[i];
        }
        if (dup)
            printf("dropped %zu overlapping hole records\n", dup);
        nholes = o;
    }
    /* placement: native splices first, then full inline, split-CAS reservation, dead-check hoisting, stubs */
    uint64_t by_splice = 0, by_inline = 0, by_split_cas = 0, by_shared = 0, by_single = 0, by_pieces = 0, by_hop = 0,
             failed = 0, hot_sites = 0, hot_ok = 0, lr_dead = 0, hoisted_checks = 0;
    uint64_t spill_sites = 0, extra_branches = 0, failed_cls[A64X_NCLASSES] = {0};
    uint8_t *done = calloc(nsites, 1);
    if (splice_path)
        apply_splices(m, splice_path, sites, nsites, done, &by_splice, &hot_sites, &hot_ok, &lr_dead);
    if (opt_budget_kb)
        apply_a64opt_clones(m, opt_budget_kb, profile_path, sites, nsites, done, &by_splice, &hot_sites, &hot_ok,
                            &lr_dead);
    if (n_cm_recs && n_cm_anchors)
        (void)clonemap_emit_and_link(dsc_lowest_rx_va());
    struct pending_split *splits = NULL;
    size_t nsplits = 0, capsplits = 0;

    for (int allow_chk = 0; allow_chk < 2; allow_chk++) {
        for (int hot = 1; hot >= 0; hot--) {
            for (size_t i = 0; i < nsites; i++) {
                if (done[i] || sites[i].hot != hot)
                    continue;
                if (place_inline_site(&sites[i], allow_chk != 0)) {
                    done[i] = 1;
                    by_inline++;
                    if (sites[i].hot) {
                        hot_sites++;
                        hot_ok++;
                    }
                    lr_dead += sites[i].lr_dead;
                }
            }
        }
    }

    for (int allow_chk = 0; allow_chk < 2; allow_chk++) {
        for (int hot = 1; hot >= 0; hot--) {
            for (size_t i = 0; i < nsites; i++) {
                if (done[i] || sites[i].hot != hot)
                    continue;
                struct pending_split ps;
                if (reserve_split_cas(i, &sites[i], allow_chk != 0, &ps)) {
                    if (nsplits == capsplits) {
                        capsplits = capsplits ? capsplits * 2 : 1024;
                        splits = realloc(splits, capsplits * sizeof(*splits));
                    }
                    splits[nsplits++] = ps;
                    done[i] = 1;
                }
            }
        }
    }

    for (size_t i = 0; i < nholes; i++) {
        if (holes[i].used || (holes[i].size != 3 && holes[i].size != 5))
            continue;
        uint64_t head_va = holes[i].va - 4;
        uint64_t term_va = holes[i].va + 4ull * holes[i].size;
        int q = map_of(head_va);
        if (q < 0 || term_va + 4 > fm[q].addr + fm[q].size)
            continue;
        int f = fm[q].file;
        uint64_t hx = (fm[q].off + head_va - fm[q].addr) / 4;
        uint64_t tx = hx + holes[i].size + 1u;
        if (!BITV(chk_head[f], hx) || !BITV(codebits[f], tx) || BITV(refbits[f], tx) || BITV(inline_bits[f], tx) ||
            (splice_bits[f] && (BITV(splice_bits[f], hx) || BITV(splice_bits[f], tx))) || BITV(chk_head[f], tx) ||
            BITV(chk_body[f], tx))
            continue;
        uint32_t hoisted = 0;
        if (!a64x_hoist_terminator(u32(fb[f], 4 * hx), u32(fb[f], 4 * tx), term_va, head_va, &hoisted))
            continue;
        add_patch(head_va, hoisted);
        holes[i].size++;
        hoisted_checks++;
    }

    build_hole_bins();
    uint64_t hw = 0, hcnt[4] = {0};
    for (size_t i = 0; i < nholes; i++) {
        if (holes[i].used)
            continue;
        hw += holes[i].size;
        if (holes[i].size >= 3 && holes[i].size <= 6)
            hcnt[holes[i].size - 3]++;
    }
    printf("holes: %" PRIu64 " x3 + %" PRIu64 " x4 + %" PRIu64 " x5 + %" PRIu64 " x6 (%" PRIu64 " hoisted) = %" PRIu64
           " words; sites %zu\n",
           hcnt[0], hcnt[1], hcnt[2], hcnt[3], hoisted_checks, hw, nsites);

    for (size_t si = 0; si < nsplits; si++) {
        struct pending_split *ps = &splits[si];
        struct site *s = &sites[ps->site_idx];
        if (emit_split_cas(ps, s)) {
            by_inline++;
            by_split_cas++;
            if (s->hot) {
                hot_sites++;
                hot_ok++;
            }
            lr_dead += s->lr_dead;
        } else {
            int q = map_of(ps->win_lo);
            int f = fm[q].file;
            uint64_t map_lo = fm[q].addr;
            for (uint32_t k = 0; k < ps->win_w; k++) {
                uint64_t ax = (fm[q].off + ps->win_lo + 4ull * k - map_lo) / 4;
                inline_bits[f][ax >> 3] &= (uint8_t)~(1u << (ax & 7));
            }
            done[ps->site_idx] = 0;
        }
    }
    free(splits);

    size_t *ord = malloc(nsites * sizeof(size_t));
    double *dens = calloc(nsites, sizeof(double));
    {
        int64_t *cnt = calloc((size_t)nbins + 1, sizeof(int64_t));
        for (size_t i = 0; i < nsites; i++)
            if (!done[i] && !sites[i].lr_dead && sites[i].va >= bin_base) {
                int64_t b = (int64_t)((sites[i].va - bin_base) >> BIN_SHIFT);
                if (b < nbins)
                    cnt[b + 1]++;
            }
        for (int64_t b = 1; b <= nbins; b++)
            cnt[b] += cnt[b - 1];
        for (size_t i = 0; i < nsites; i++) {
            int64_t b = sites[i].va >= bin_base ? (int64_t)((sites[i].va - bin_base) >> BIN_SHIFT) : 0;
            int64_t lo = b - 64 < 0 ? 0 : b - 64, hi = b + 65 > nbins ? nbins : b + 65;
            dens[i] = (double)(cnt[hi] - cnt[lo]);
        }
        free(cnt);
    }
    for (int hot = 1; hot >= 0; hot--) {
        for (int phase = 0; phase < 2; phase++) {
            size_t no = 0;
            for (size_t i = 0; i < nsites; i++)
                if (!done[i] && sites[i].hot == hot && (phase || sites[i].lr_dead))
                    ord[no++] = i;
            if (phase == 1 && !hot && no > 1) {
                g_dens = dens;
                qsort(ord, no, sizeof(size_t), cmpd);
            }
            for (size_t oi = 0; oi < no; oi++) {
                size_t i = ord[oi];
                struct site *s = &sites[i];
                if (phase == 0) {
                    if (s->hot)
                        hot_sites++;
                    lr_dead += s->lr_dead;
                }
                if (phase == 1 && s->hot && !s->lr_dead)
                    hot_sites++;
                int pieces = 0;
                bool ok = false;
                ctx_site = s->va;
                ctx_tag = phase ? "per-site" : "shared";
                uint8_t gvar = phase == 0 ? shared_gvar(s->w, s->dead) : 0;
                uint32_t sh_dead = shared_dead_mask(gvar);
                if (phase == 0 && !no_shared && s->lr_dead && s->cls != A64X_PAC_LDRA) {
                    uint64_t loc_va = try_hot_spillfree_lse(s, sh_dead, &pieces);
                    if (loc_va) {
                        add_patch(s->va, a64x_branch(s->va, loc_va));
                        ok = true;
                        if (pieces == 1)
                            by_single++;
                        else
                            by_pieces++;
                        extra_branches += 2 + (uint64_t)(pieces - 1);
                    }
                }
                /* 1. shared BL stub */
                if (!ok && phase == 0 && !no_shared && s->lr_dead && s->cls != A64X_PAC_LDRA) {
                    uint32_t vt = a64x_class_uses_vtemps(s->cls) ? vtemps_of(s->w) : 0;
                    bool vfree = vt && (s->vdead & vt) == vt;
                    bool sh_spills = false;
                    uint64_t va = shared_stub(s->w, gvar | (vfree ? 2 : 0), s->va, s->hot != 0, &pieces, &sh_spills);
                    if (va && a64x_class_uses_vtemps(s->cls)) {
                        uint32_t st0[A64X_STUB_MAX], st1[A64X_STUB_MAX];
                        int n0 = a64x_stub_v(s->w, s->va, s->va + 8, sh_dead, 0, true, st0, A64X_STUB_MAX);
                        int n1 = a64x_stub_v(s->w, s->va, s->va + 8, sh_dead, vfree ? 0xFFFF0000u : 0, true, st1,
                                             A64X_STUB_MAX);
                        fp_sites++;
                        fp_words_before += (uint64_t)n0;
                        fp_words_after += (uint64_t)n1;
                        fp_vspill_before += has_vspill(st0, n0);
                        fp_vspill_after += has_vspill(st1, n1);
                    }
                    if (va) {
                        add_patch(s->va, enc_bl(s->va, va));
                        ok = true;
                        by_shared++;
                        if (sh_spills)
                            spill_sites++;
                        extra_branches += 2 + (pieces > 1 ? (uint64_t)(pieces - 1) : 0);
                    }
                }
                if (phase == 0 && !ok) {
                    continue; /* left for phase 1 */
                }
                /* 2./3. per-site stub */
                if (!ok) {
                    uint32_t st[A64X_STUB_MAX];
                    uint64_t dummy = s->va + 8;
                    int n = a64x_stub_v(s->w, s->va, dummy, s->dead, s->vdead, false, st, A64X_STUB_MAX);
                    if (n > 0 && n <= A64X_STUB_MAX)
                        size_hist[n]++;
                    if (n > 0 && a64x_class_uses_vtemps(s->cls)) {
                        uint32_t st0[A64X_STUB_MAX];
                        int n0 = a64x_stub_v(s->w, s->va, dummy, s->dead, 0, false, st0, A64X_STUB_MAX);
                        fp_sites++;
                        fp_words_before += (uint64_t)n0;
                        fp_words_after += (uint64_t)n;
                        fp_vspill_before += has_vspill(st0, n0);
                        fp_vspill_after += has_vspill(st, n);
                    }
                    if (n > 0 && n <= A64X_STUB_MAX) {
                        uint64_t va = 0;
                        if (s->hot)
                            va = place_local_stub(st, n, dummy, s->va, SH_HOT_LOCAL, true, SH_LOCAL_PIECES, &pieces);
                        if (!va)
                            va = place(st, n, dummy, s->va, SH_MAX_RANGE, &pieces);
                        if (!va) {
                            va = place_island(st, n, dummy, s->va, SH_MAX_RANGE);
                            pieces = 1;
                        }
                        if (va) {
                            add_patch(s->va, a64x_branch(s->va, va));
                            ok = true;
                            if (pieces == 1)
                                by_single++;
                            else
                                by_pieces++;
                            if (a64x_stub_spills(st, n))
                                spill_sites++;
                            extra_branches += 2 + (uint64_t)(pieces - 1);
                        }
                    }
                }
                ctx_tag = "chain";
                if (!ok && !no_hops && place_chain(s->w, s->dead, s->va)) {
                    ok = true;
                    by_hop++;
                    extra_branches += 2 + 2 * (chain_hops ? 1 : 0);
                }
                done[i] = 1;
                if (ok && s->hot)
                    hot_ok++;
                if (!ok) {
                    failed++;
                    failed_cls[s->cls]++;
                    if (unplaced_path) {
                        static FILE *uf;
                        if (!uf)
                            uf = fopen(unplaced_path, "w");
                        fprintf(uf, "%llx %08x %u\n", (unsigned long long)s->va, s->w, s->lr_dead);
                    }
                }
            }
        }
    }
    uint64_t placed = by_splice + by_inline + by_shared + by_single + by_pieces + by_hop;
    if (fp_sites)
        printf("FP stubs (V temporaries): %llu sites; Q spills at %llu sites without V liveness, %llu with it; mean "
               "stub %.1f -> %.1f words\n",
               (unsigned long long)fp_sites, (unsigned long long)fp_vspill_before, (unsigned long long)fp_vspill_after,
               (double)fp_words_before / fp_sites, (double)fp_words_after / fp_sites);
    printf("sites %zu: placed %" PRIu64 " (%.2f%%): spliced %" PRIu64 ", inline %" PRIu64 " (%" PRIu64
           " split CAS), shared BL %" PRIu64 ", one hole %" PRIu64 ", pieces %" PRIu64
           " (mean %.2f holes), veneer %" PRIu64 "; trap %" PRIu64 "\n",
           nsites, placed, 100.0 * placed / nsites, by_splice, by_inline, by_split_cas, by_shared, by_single, by_pieces,
           stat_pieces_sites ? (double)stat_pieces_total / stat_pieces_sites : 0.0, by_hop, failed);
    printf("hot libraries: %" PRIu64 " / %" PRIu64 " placed; x30 dead at %" PRIu64 " sites; shared copies %" PRIu64
           " (%" PRIu64 " words, %" PRIu64 " stubs / %" PRIu64 " words in %zu islands)\n",
           hot_ok, hot_sites, lr_dead, sh_copies, sh_words, stat_island_stubs, stat_island_words, nislands);
    printf("veneer chains: %" PRIu64 " sites, %.2f hops each\n", chain_sites,
           chain_sites ? (double)chain_hops / chain_sites : 0.0);
    printf("cost: %.2f taken branches per placed site on average (inline LL/SC = 0); spilling at %" PRIu64 " sites\n",
           placed ? (double)extra_branches / placed : 0.0, spill_sites);
    for (int c = 1; c < A64X_NCLASSES; c++)
        if (failed_cls[c])
            printf("  trap: %-10s %" PRIu64 "\n", a64x_class_name(c), failed_cls[c]);
    printf("per-site stub sizes:");
    for (int k = 1; k <= A64X_STUB_MAX; k++)
        if (size_hist[k])
            printf(" %d:%" PRIu64, k, size_hist[k]);
    printf("\n");

    if (outp)
        write_plan(outp, m);
    else
        qsort(patches, npatch, sizeof(*patches), cmp_patch);
    uint64_t dups = 0;
    {
        for (size_t i = 1; i < npatch; i++)
            if (patches[i].va == patches[i - 1].va) {
                if (dups < 4)
                    fprintf(stderr, "duplicate plan word at %llx: %08x / %08x\n", (unsigned long long)patches[i].va,
                            patches[i - 1].w, patches[i].w);
                dups++;
            }
        printf("duplicate plan addresses: %" PRIu64 "\n", dups);
    }

    /* verification: simulate the kernel transform; follow every translated site */
    uint64_t ok = 0, ok_inline = 0, bad = 0, changed = 0, pages = 0, vcls[A64X_NCLASSES] = {0};
    static uint8_t seen[1u << 29];
    uint8_t *ver_inlined[512] = {0};
    for (int f = 0; f < 512; f++)
        if (fb[f])
            ver_inlined[f] = calloc(fsz[f] / 32 + 1, 1);
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4))
            continue;
        int f = fm[q].file;
        uint64_t n = fm[q].size / 4, base = fm[q].addr, x0 = fm[q].off / 4;
        verify_plan_inline_pass(f, base, n, x0, ver_inlined[f], false, vcls, &ok, &ok_inline);
        verify_plan_inline_pass(f, base, n, x0, ver_inlined[f], true, vcls, &ok, &ok_inline);
    }
    FILE *d = dump ? fopen(dump, "w") : NULL;
    for (int q = 0; q < nfm; q++) {
        if (!(fm[q].prot & 4))
            continue;
        int f = fm[q].file;
        const uint8_t *t = fb[f] + fm[q].off;
        uint64_t n = fm[q].size / 4, base = fm[q].addr, x0 = fm[q].off / 4;
        for (uint64_t pg = 0; pg < n; pg += 1024) {
            uint32_t in[1024], out[1024];
            uint32_t nw = pg + 1024 <= n ? 1024 : (uint32_t)(n - pg);
            for (uint32_t x = 0; x < 1024; x++)
                in[x] = x < nw ? u32(t, (pg + x) * 4) : 0;
            uint64_t va = base + 4 * pg;
            a64x_translate_page(in, out, nw, va, &plan_code_map, NULL, 0, NULL);
            a64x_dead_checks(in, out, nw, va, &plan_code_map, NULL, NULL);
            for (uint32_t x = 0; x < nw; x++) {
                bool fnd;
                uint32_t w = patch_at(va + 4 * x, &fnd);
                if (fnd)
                    out[x] = w;
            }
            pages++;
            for (uint32_t x = 0; x < nw; x++) {
                if (!plan_is_code(NULL, va + 4 * x))
                    continue;
                if (out[x] != in[x])
                    changed++;
                if (d && !(seen[out[x] >> 3] & (1 << (out[x] & 7)))) {
                    seen[out[x] >> 3] |= 1 << (out[x] & 7);
                    fprintf(d, "%08x\n", out[x]);
                }
                if (BITV(ver_inlined[f], x0 + pg + x))
                    continue;
                if (splice_bits[f] && BITV(splice_bits[f], x0 + pg + x)) {
                    if (a64x_class_is_baseline(a64x_classify(out[x])))
                        bad++;
                    else if (is_stub_class(a64x_classify(in[x]), in[x]))
                        ok++;
                    continue;
                }
                enum a64x_class c = a64x_classify(in[x]);
                if (c != A64X_PAC_LDRA && is_stub_class(c, in[x]) && out[x] != in[x]) {
                    vcls[c]++;
                    if (a64x_bl_site_ok(in[x], out[x]) && follow(va + 4 * x, out[x]) &&
                        a64x_stub_ordered(in[x], va + 4 * x, out[x], plan_word, NULL))
                        ok++;
                    else {
                        bad++;
                        if (bad < 3) {
                            fprintf(stderr, "broken site %llx word %08x out %08x\n", (unsigned long long)(va + 4 * x),
                                    in[x], out[x]);
                            uint64_t pc = va + 4 * x + ((int64_t)(int32_t)((out[x] & 0x3FFFFFFu) << 6) >> 4);
                            for (int stp = 0; stp < 24; stp++) {
                                bool f2;
                                uint32_t ww = patch_at(pc, &f2);
                                fprintf(stderr, "   %llx %s %08x\n", (unsigned long long)pc, f2 ? "plan" : "ORIG",
                                        f2 ? ww : word_at(pc));
                                if (!f2)
                                    break;
                                if ((ww & 0xFC000000u) == 0x14000000u)
                                    pc += ((int64_t)(int32_t)((ww & 0x3FFFFFFu) << 6) >> 4);
                                else
                                    pc += 4;
                            }
                        }
                    }
                }
            }
        }
    }
    for (int f = 0; f < 512; f++)
        free(ver_inlined[f]);
    if (d)
        fclose(d);
    printf("verify: %" PRIu64 " pages, %" PRIu64
           " code words changed; stub sites with every path reaching their return %" PRIu64 " (%" PRIu64
           " inline), broken %" PRIu64 " (",
           pages, changed, ok, ok_inline, bad);
    for (int c = 1; c < A64X_NCLASSES; c++)
        if (vcls[c])
            printf(" %s %" PRIu64, a64x_class_name(c), vcls[c]);
    printf(" )\n");
    (void)word_at;
    return (bad || dups) ? 1 : 0;
}
