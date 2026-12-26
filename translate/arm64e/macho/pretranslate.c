#include "macho_util.h"
#include "pretranslate.h"
#include "pt_edits.h"

#include "stub_split.h"
#include "../opt/a64opt.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE                 A64X_XLATE_PAGE
#define WORDS                (PAGE / 4)
#define RET                  0xD65F03C0u
#define NOP                  0xD503201Fu
#define PT_OPT_MAX_FN        4096u
#define PT_OPT_DEFAULT_CAP_B (2ull * 1024ull * 1024ull)
/* x0-x17, x19-x28, x30: never x18 (platform) or x29 (frame); a site's own operands are excluded by the analysis */
#define LIVE_CANDIDATES ((1u << 16) | (1u << 17) | (1u << 30) | (0x7Fu << 9) | 0x1FFu | (0x3FFu << 19))
#define LIVE_BUDGET     2000
#define FN_MAX_WORDS    65536u

#define rd32           a64x_rd32
#define rd64           a64x_rd64
#define wr32           a64x_wr32
#define fail           a64x_fail
#define dead_check_len a64x_dead_check_len

void a64x_pt_tail(const struct a64x_macho *m, uint64_t *lo, uint64_t *hi)
{
    const uint8_t *p = m->base + 32;
    *lo = *hi = 0;
    for (uint32_t i = 0; i < m->ncmds; i++, p += rd32(p + 4)) {
        if (rd32(p) != A64X_LC_SEGMENT_64 || !(rd32(p + 60) & A64X_VM_PROT_EXECUTE))
            continue;
        uint64_t fileoff = rd64(p + 40), filesize = rd64(p + 48), vmsize = rd64(p + 32);
        uint64_t end = fileoff + (filesize < vmsize ? filesize : vmsize),
                 last = fileoff ? fileoff : 32 + rd32(m->base + 20);
        for (uint32_t s = 0; s < rd32(p + 64); s++) {
            const uint8_t *sc = p + 72 + 80 * s;
            uint32_t off = rd32(sc + 48), type = rd32(sc + 64) & 0xFF;
            if (off && type != 0x1 && type != 0xC && type != 0x12 && off + rd64(sc + 40) > last)
                last = off + rd64(sc + 40);
        }
        for (uint64_t b = end; b > last; b--) {
            if (b <= m->size && m->base[b - 1]) {
                last = b;
                break;
            }
        }
        last = (last + 3) & ~3ull;
        if (last < end) {
            *lo = last;
            *hi = end;
        }
        return;
    }
}

static bool ends_flow(uint32_t w)
{
    uint32_t one;
    if (a64x_rewrite1(w, &one))
        w = one;
    return (w & 0x7C000000u) == 0x14000000u || (w & 0xFFFFFC1Fu) == 0xD61F0000u || (w & 0xFFFFFC1Fu) == 0xD63F0000u ||
           w == RET || (w & 0xFFE0001Fu) == 0xD4200000u;
}

static void mark_data(struct a64x_image_xlate *x, uint64_t from, uint64_t to)
{
    for (uint64_t k = from; k < to; k++) {
        if (x->data[k >> 3] & (1u << (k & 7)))
            continue;
        x->data[k >> 3] |= (uint8_t)(1u << (k & 7));
        x->island_words++;
    }
}

int a64x_pt_code_map(const struct a64x_macho *m, uint32_t map_flags, struct a64x_image_xlate *x)
{
    if (a64x_image_islands(m, map_flags, x))
        return -1;
    for (uint32_t r = 0; r < m->nranges; r++) {
        uint64_t lo = m->ranges[r].lo, hi = m->ranges[r].hi;
        if (lo < m->exec_fileoff || hi > m->exec_fileoff + m->exec_filesize)
            continue;
        uint64_t k0 = (lo - m->exec_fileoff) / 4, k1 = (hi - m->exec_fileoff) / 4, piece = k0;
        for (uint64_t k = k0; k < k1; k++) {
            uint32_t w = rd32(m->base + m->exec_fileoff + 4 * k);
            bool data = x->data[k >> 3] & (1u << (k & 7));
            if (data || !(w >> 16)) {
                mark_data(x, piece, k);
                piece = k + 1;
            } else if (ends_flow(w)) {
                piece = k + 1;
            }
        }
        mark_data(x, piece, k1);
    }
    return 0;
}

struct hole {
    uint64_t off;
};

struct shared {
    uint32_t word;
    uint8_t variant;
    bool spills;
    uint64_t off;
};

struct pt_site {
    uint64_t off;
    uint32_t w, dead, vdead;
    uint8_t cls;
    bool can_share;
    bool placed;
};

struct pending_cas {
    size_t site_idx;
    uint64_t win_lo;
    uint32_t win_words;
    int fast_len, fail_len;
    uint64_t consumed[A64X_STUB_MAX];
    int nconsumed;
};

struct pt {
    const struct a64x_macho *m;
    uint8_t *out;
    const uint8_t *data, *entries, *ext_entries;
    uint8_t *chk_head, *chk_body, *chk_free, *inlined, *optimized;
    const struct a64x_pt_edit *edits;
    size_t nedits;
    uint64_t *fstarts;
    size_t nfs;
    struct hole *holes[4]; /* 0..3 -> 3-, 4-, 5-, 6-word holes */
    size_t nholes[4], capholes[4];
    uint64_t tail, tail_end;
    struct shared *sh;
    size_t nsh, capsh;
    struct a64x_pt_result *r;
    void *walk_buf;
    struct a64x_walk walk; /* FN_MAX_WORDS words: a whole function, or the window after a site */
    uint64_t consumed_checks;
    uint64_t opt_budget_bytes;
    bool allow_extra_unique;
    bool optimize;
    bool opt_allow_tail;
    bool oom;
};

struct hole_ctx {
    struct pt *p;
    uint64_t page;
};

static bool bit_get(const struct a64x_macho *m, const uint8_t *bits, uint64_t off)
{
    if (!bits || off < m->exec_fileoff || off - m->exec_fileoff >= m->exec_filesize)
        return false;
    return a64x_bit_get(bits, (off - m->exec_fileoff) / 4);
}

static void bit_set(const struct a64x_macho *m, uint8_t *bits, uint64_t off)
{
    a64x_bit_set(bits, (off - m->exec_fileoff) / 4);
}

static void bit_clr(const struct a64x_macho *m, uint8_t *bits, uint64_t off)
{
    a64x_bit_clr(bits, (off - m->exec_fileoff) / 4);
}

static void mark_free_check(void *ctx, uint32_t index, uint32_t nwords)
{
    (void)nwords;
    struct hole_ctx *hc = ctx;
    if (index > 0)
        bit_set(hc->p->m, hc->p->chk_free, hc->page + 4ull * (index - 1));
}

static void push_hole(struct pt *p, uint64_t off, uint32_t nwords)
{
    int cls = nwords <= 3 ? 0 : nwords >= 6 ? 3 : (int)(nwords - 3);
    struct hole **h = &p->holes[cls];
    size_t *n = &p->nholes[cls], *cap = &p->capholes[cls];
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        struct hole *nh = realloc(*h, nc * sizeof(**h));
        if (!nh) {
            p->oom = true;
            return;
        }
        *h = nh;
        *cap = nc;
    }
    (*h)[(*n)++] = (struct hole){off};
    p->r->hole_words += (uint64_t)(cls + 3);
}

static bool is_code(void *ctx, uint64_t off)
{
    struct pt *p = ctx;
    return a64x_image_is_code(p->m, p->data, off);
}

static bool is_entered(void *ctx, uint64_t off)
{
    struct pt *p = ctx;
    return a64x_pt_entered(p->m, p->entries, off);
}

uint64_t *a64x_pt_load_fstarts(const struct a64x_macho *m, size_t *nfs_out)
{
    *nfs_out = 0;
    if (!m->fs_size)
        return NULL;
    uint64_t *fs = malloc((size_t)m->fs_size * sizeof(uint64_t));
    if (!fs)
        return NULL;
    size_t nfs = 0;
    uint64_t addr = m->text_vmaddr;
    for (uint32_t q = 0; q < m->fs_size;) {
        uint64_t v = 0;
        if (!a64x_read_uleb128(m->base + m->fs_off, m->fs_size, &q, &v) || !v)
            break;
        addr += v;
        if (addr >= m->exec_vmaddr && addr < m->exec_vmaddr + m->exec_filesize)
            fs[nfs++] = addr - m->exec_vmaddr + m->exec_fileoff;
    }
    if (nfs > 1) {
        qsort(fs, nfs, sizeof(uint64_t), a64x_cmp_u64);
        size_t u = 1;
        for (size_t i = 1; i < nfs; i++) {
            if (fs[i] != fs[u - 1])
                fs[u++] = fs[i];
        }
        nfs = u;
    }
    *nfs_out = nfs;
    return fs;
}

static void ext_mark_va(struct a64x_pt_mark_ctx *e, uint64_t va)
{
    a64x_macho_mark_code_va(e->m, e->data, e->bits, va);
}

static void ext_mark_lsda_fns(struct a64x_pt_mark_ctx *e)
{
    const struct a64x_macho *m = e->m;
    uint64_t ui_size = 0;
    uint32_t ui_off = 0, l0 = 0, l1 = 0;
    if (!a64x_macho_find_sect(m->base, m->ncmds, "__TEXT", "__unwind_info", NULL, &ui_size, &ui_off) || !ui_size ||
        ui_off > m->size || ui_size > m->size - ui_off)
        return;
    const uint8_t *u = m->base + ui_off;
    if (!a64x_unwind_lsda_range(u, ui_size, &l0, &l1))
        return;
    for (uint32_t o = l0; o + 8 <= l1; o += 8) {
        uint64_t fstart_va = m->text_vmaddr + rd32(u + o);
        ext_mark_va(e, fstart_va);
        ext_mark_va(e, fstart_va + 4);
    }
}

static bool pt_is_direct_noncall_branch(uint32_t w)
{
    return (w & 0xFC000000u) == 0x14000000u || (w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u ||
           (w & 0x7E000000u) == 0x36000000u;
}

static void pt_fn_bounds_of(const struct a64x_macho *m, const uint64_t *fstarts, size_t nfs, uint64_t off,
                            uint64_t *lo_out, uint64_t *hi_out)
{
    uint64_t slo = m->exec_fileoff, shi = m->exec_fileoff + m->exec_filesize;
    for (uint32_t r = 0; r < m->nranges; r++) {
        if (off >= m->ranges[r].lo && off < m->ranges[r].hi) {
            slo = m->ranges[r].lo;
            shi = m->ranges[r].hi;
            break;
        }
    }
    if (!nfs) {
        *lo_out = 0;
        *hi_out = 0;
        return;
    }
    size_t l = 0, h = nfs;
    while (l < h) {
        size_t mid = (l + h) / 2;
        if (fstarts[mid] <= off)
            l = mid + 1;
        else
            h = mid;
    }
    if (!l || fstarts[l - 1] < slo || fstarts[l - 1] > off) {
        *lo_out = 0;
        *hi_out = 0;
        return;
    }
    *lo_out = fstarts[l - 1];
    *hi_out = (l < nfs && fstarts[l] <= shi) ? fstarts[l] : shi;
}

uint8_t *a64x_pt_ext_entries(const struct a64x_macho *m, const uint8_t *data, const uint64_t *fstarts, size_t nfs)
{
    const uint32_t n = (uint32_t)(m->exec_filesize / 4);
    const bool has_pac = a64x_kind_of(m->cputype, m->cpusubtype, 0) != A64X_KIND_ARM64;
    struct a64x_pt_mark_ctx e = {m, data, calloc(m->exec_filesize / 32 + 1, 1)};
    uint32_t *w = malloc(4ull * n + 4);
    if (!e.bits || !w) {
        free(e.bits);
        free(w);
        return NULL;
    }
    memcpy(w, m->base + m->exec_fileoff, 4ull * n);
    for (size_t i = 0; i < nfs; i++)
        ext_mark_va(&e, m->exec_vmaddr + (fstarts[i] - m->exec_fileoff));
    ext_mark_lsda_fns(&e);
    for (uint32_t k = 0; k < n; k++) {
        uint64_t off = m->exec_fileoff + 4ull * k;
        if (!a64x_image_is_code(m, data, off))
            continue;
        uint64_t va = m->exec_vmaddr + 4ull * k;
        if (w[k] == 0xD503245Fu || w[k] == 0xD50324DFu)
            ext_mark_va(&e, va);
        if (w[k] == 0xD61F0200u && k >= 8) {
            uint64_t table, base, count;
            if (a64x_jump_table(&w[k - 8], va, &table, &base, &count) && count) {
                const uint8_t *t = a64x_macho_at_vm(m, table, 4 * count);
                for (uint64_t ti = 0; t && ti < count; ti++) {
                    int32_t d;
                    memcpy(&d, t + 4 * ti, 4);
                    ext_mark_va(&e, base + (uint64_t)(int64_t)d);
                }
            }
        }
        if (has_pac && a64x_is_dead_check_skip(w, n, k, m->exec_vmaddr))
            continue;
        uint64_t to[1];
        if (a64x_code_refs(w, n, k, m->exec_vmaddr, to)) {
            if (pt_is_direct_noncall_branch(w[k])) {
                uint64_t slo = 0, shi = 0;
                pt_fn_bounds_of(m, fstarts, nfs, off, &slo, &shi);
                if (to[0] >= m->exec_vmaddr && to[0] < m->exec_vmaddr + m->exec_filesize) {
                    uint64_t dst_off = m->exec_fileoff + (to[0] - m->exec_vmaddr);
                    if (!slo || dst_off < slo || dst_off >= shi)
                        ext_mark_va(&e, to[0]);
                }
            } else {
                ext_mark_va(&e, to[0]);
            }
        }
    }
    if (a64x_fixups_each(m, a64x_pt_mark_rebase, &e, NULL, 0)) {
        free(w);
        free(e.bits);
        return NULL;
    }
    free(w);
    return e.bits;
}

uint32_t a64x_pt_fn_words(const struct a64x_macho *m, const uint8_t *data, const uint8_t *entries,
                          const uint64_t *fstarts, size_t nfs, size_t idx, uint32_t *slot_words_out)
{
    if (slot_words_out)
        *slot_words_out = 0;
    if (idx >= nfs)
        return 0;
    uint64_t fstart = fstarts[idx];
    uint64_t sec_hi = 0;
    for (uint32_t r = 0; r < m->nranges; r++) {
        if (fstart >= m->ranges[r].lo && fstart < m->ranges[r].hi) {
            sec_hi = m->ranges[r].hi;
            break;
        }
    }
    if (!sec_hi)
        return 0;
    uint64_t raw_end = (idx + 1 < nfs && fstarts[idx + 1] < sec_hi) ? fstarts[idx + 1] : sec_hi;
    if (raw_end > m->exec_fileoff + m->exec_filesize || raw_end <= fstart + 4)
        return 0;
    uint64_t max_w = (raw_end - fstart) / 4;
    if (max_w > PT_OPT_MAX_FN)
        return 0;
    uint32_t nwords = 0;
    while (nwords < max_w) {
        uint64_t off = fstart + 4ull * nwords;
        if (!a64x_image_is_code(m, data, off))
            break;
        uint32_t w = rd32(m->base + off);
        if (w == 0 || a64x_unallocated(w))
            break;
        nwords++;
    }
    uint32_t pad = nwords;
    while (nwords > 1 && rd32(m->base + fstart + 4ull * (nwords - 1)) == NOP &&
           (!entries || !a64x_pt_entered(m, entries, fstart + 4ull * (nwords - 1))))
        nwords--;
    if (nwords < 2)
        return 0;
    if (slot_words_out)
        *slot_words_out = pad;
    return nwords;
}

static void load_function_starts(struct pt *p)
{
    p->fstarts = a64x_pt_load_fstarts(p->m, &p->nfs);
}

/* registers dead at the site (x30 included), over its whole function when its bounds are known */
static void liveness(const struct pt *p, uint64_t site, bool vtemps, uint32_t *dead, uint32_t *vdead)
{
    const struct a64x_macho *m = p->m;
    uint64_t exec_end = m->exec_fileoff + m->exec_filesize;
    size_t lo = 0, hi = p->nfs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->fstarts[mid] <= site)
            lo = mid + 1;
        else
            hi = mid;
    }
    *vdead = 0;
    if (lo > 0) {
        uint64_t start = p->fstarts[lo - 1], end = lo < p->nfs ? p->fstarts[lo] : exec_end;
        if ((end - start) / 4 <= FN_MAX_WORDS) {
            const uint32_t *fn = (const uint32_t *)(const void *)(m->base + start);
            int n = (int)((end - start) / 4), at = (int)((site - start) / 4);
            *dead = a64x_dead_regs_flow_fn(fn, n, at, LIVE_CANDIDATES, LIVE_BUDGET, &p->walk);
            if (vtemps)
                *vdead = a64x_dead_vregs_flow(fn, n, at, 0xFFFFFFFFu, LIVE_BUDGET, true, &p->walk);
            return;
        }
    }
    uint64_t avail = (exec_end - site) / 4;
    int n = (int)(avail < 16384 ? avail : 16384);
    const uint32_t *w = (const uint32_t *)(const void *)(m->base + site);
    *dead = a64x_dead_regs_flow(w, n, 0, LIVE_CANDIDATES, LIVE_BUDGET, &p->walk);
    if (vtemps)
        *vdead = a64x_dead_vregs_flow(w, n, 0, 0xFFFFFFFFu, LIVE_BUDGET, false, &p->walk);
}

static uint64_t take(struct pt *p, uint32_t n)
{
    if (p->tail + 4ull * n <= p->tail_end) {
        uint64_t at = p->tail;
        p->tail += 4ull * n;
        return at;
    }
    int min_cls = n <= 3 ? 0 : (int)(n - 3);
    for (int cls = min_cls; cls < 4; cls++) {
        if (p->nholes[cls])
            return p->holes[cls][--p->nholes[cls]].off;
    }
    return 0;
}

static uint64_t take_near(struct pt *p, uint32_t n, uint64_t near, uint64_t max_dist)
{
    if (p->tail + 4ull * n <= p->tail_end && a64x_abs_diff_u64(p->tail, near) <= max_dist) {
        uint64_t at = p->tail;
        p->tail += 4ull * n;
        return at;
    }
    int min_cls = n <= 3 ? 0 : (int)(n - 3);
    for (int cls = min_cls; cls < 4; cls++) {
        size_t nh = p->nholes[cls];
        if (!nh)
            continue;
        size_t best = nh;
        uint64_t best_d = UINT64_MAX;
        for (size_t i = 0; i < nh; i++) {
            uint64_t d = a64x_abs_diff_u64(p->holes[cls][i].off, near);
            if (d <= max_dist && d < best_d) {
                best = i;
                best_d = d;
            }
        }
        if (best < nh) {
            uint64_t at = p->holes[cls][best].off;
            if (best + 1 < nh)
                memmove(&p->holes[cls][best], &p->holes[cls][best + 1], (nh - best - 1) * sizeof(struct hole));
            p->nholes[cls]--;
            return at;
        }
    }
    return 0;
}

static int pieces_cls(const struct pt *p, uint32_t n, int cls, uint64_t *addr, uint64_t *links, int *nlinks)
{
    const struct hole *h = p->holes[cls];
    const size_t avail = p->nholes[cls];
    const uint32_t size = (uint32_t)(cls + 3);
    uint32_t k = 0;
    int used = 0;
    *nlinks = 0;
    while (k < n && (size_t)used < avail) {
        uint64_t off = h[avail - 1 - (size_t)used++].off;
        uint32_t room = n - k <= size ? n - k : size - 1;
        for (uint32_t j = 0; j < room; j++)
            addr[k + j] = off + 4ull * j;
        k += room;
        if (k < n)
            links[(*nlinks)++] = off + 4ull * room;
    }
    return k == n ? used : 0;
}

static bool pieces_mixed(const struct pt *p, uint32_t n, uint64_t *addr, uint64_t *links, int *nlinks, size_t used[4])
{
    for (int c = 0; c < 4; c++)
        used[c] = 0;
    uint32_t k = 0;
    *nlinks = 0;
    while (k < n) {
        int best = -1;
        uint64_t best_off = 0;
        for (int c = 0; c < 4; c++) {
            if (used[c] < p->nholes[c]) {
                uint64_t off = p->holes[c][p->nholes[c] - 1 - used[c]].off;
                if (best < 0 || off > best_off) {
                    best = c;
                    best_off = off;
                }
            }
        }
        if (best < 0)
            return false;
        used[best]++;
        uint32_t size = (uint32_t)(best + 3);
        uint32_t room = n - k <= size ? n - k : size - 1;
        for (uint32_t j = 0; j < room; j++)
            addr[k + j] = best_off + 4ull * j;
        k += room;
        if (k < n)
            links[(*nlinks)++] = best_off + 4ull * room;
    }
    return true;
}

/* st[0..n), laid out for `laid`, split over holes; returns where it starts and the words it took, or 0 */
static uint64_t place_split(struct pt *p, const uint32_t *st, int n, uint64_t laid, uint64_t *words)
{
    uint64_t addr[A64X_STUB_MAX], links[A64X_STUB_MAX];
    struct a64x_placed placed[2 * A64X_STUB_MAX];
    for (int cls = 3; cls >= 0; cls--) {
        int nlinks, used = pieces_cls(p, (uint32_t)n, cls, addr, links, &nlinks);
        int np = used ? a64x_stub_split(st, n, laid, addr, links, nlinks, placed) : -1;
        if (np < 0)
            continue;
        for (int i = 0; i < np; i++)
            wr32(p->out + placed[i].at, placed[i].word);
        p->nholes[cls] -= (size_t)used;
        *words = (uint64_t)np;
        return addr[0];
    }
    {
        int nlinks;
        size_t used[4];
        if (pieces_mixed(p, (uint32_t)n, addr, links, &nlinks, used)) {
            int np = a64x_stub_split(st, n, laid, addr, links, nlinks, placed);
            if (np >= 0) {
                for (int i = 0; i < np; i++)
                    wr32(p->out + placed[i].at, placed[i].word);
                for (int c = 0; c < 4; c++)
                    p->nholes[c] -= used[c];
                *words = (uint64_t)np;
                return addr[0];
            }
        }
    }
    return 0;
}

static uint32_t sh_hash(uint32_t w, uint8_t variant)
{
    return (w * 2654435761u) ^ ((uint32_t)variant * 40503u);
}

static const struct shared *sh_find(const struct pt *p, uint32_t w, uint8_t variant)
{
    if (!p->capsh)
        return NULL;
    size_t mask = p->capsh - 1;
    for (size_t idx = sh_hash(w, variant) & mask;; idx = (idx + 1) & mask) {
        if (!p->sh[idx].off)
            return NULL;
        if (p->sh[idx].word == w && p->sh[idx].variant == variant)
            return &p->sh[idx];
    }
}

static bool sh_put(struct pt *p, uint32_t w, uint8_t variant, bool spills, uint64_t off)
{
    if ((p->nsh + 1) * 2 > p->capsh) {
        size_t nc = p->capsh ? p->capsh * 2 : 128;
        struct shared *ns = calloc(nc, sizeof(*ns));
        if (!ns)
            return false;
        size_t mask = nc - 1;
        for (size_t i = 0; i < p->capsh; i++) {
            if (!p->sh[i].off)
                continue;
            size_t idx = sh_hash(p->sh[i].word, p->sh[i].variant) & mask;
            while (ns[idx].off)
                idx = (idx + 1) & mask;
            ns[idx] = p->sh[i];
        }
        free(p->sh);
        p->sh = ns;
        p->capsh = nc;
    }
    size_t mask = p->capsh - 1;
    size_t idx = sh_hash(w, variant) & mask;
    while (p->sh[idx].off)
        idx = (idx + 1) & mask;
    p->sh[idx] = (struct shared){w, variant, spills, off};
    p->nsh++;
    return true;
}

/* a stub for w at a place of its own; shared: returns with RET instead of `b site + 4`. Returns its offset or 0. */
static uint64_t emit(struct pt *p, uint32_t w, uint64_t site, uint32_t dead, uint32_t vdead, bool shared, bool *spills)
{
    uint32_t st[A64X_STUB_MAX];
    int n = a64x_stub_v(w, site, site + 8, dead, vdead, shared, st, A64X_STUB_MAX);
    if (n <= 0 || n > A64X_STUB_MAX)
        return 0;
    uint64_t at = take(p, (uint32_t)n), words = (uint64_t)n;
    if (at && !shared && a64x_stub_v(w, site, at, dead, vdead, false, st, A64X_STUB_MAX) != n)
        return 0;
    if (at) {
        for (int k = 0; k < n; k++)
            wr32(p->out + at + 4ull * k, st[k]);
    } else if (!(at = place_split(p, st, n, site + 8, &words))) {
        return 0;
    }
    p->r->stub_words += words;
    if (spills)
        *spills = a64x_stub_spills(st, n);
    return at;
}

static bool in_edit_range(const struct pt *p, uint64_t off)
{
    for (size_t i = 0; i < p->nedits; i++) {
        uint64_t lo = p->edits[i].fileoff, hi = lo + p->edits[i].stock_len;
        if (off < hi && off + 4 > lo)
            return true;
    }
    return false;
}

static bool pt_win_is_code(void *ctx, uint64_t idx)
{
    struct pt *p = ctx;
    return is_code(p, p->m->exec_fileoff + 4ull * idx);
}

static bool pt_win_is_blocked(void *ctx, uint64_t idx)
{
    struct pt *p = ctx;
    uint64_t off = p->m->exec_fileoff + 4ull * idx;
    return a64x_bit_get(p->inlined, idx) || a64x_bit_get(p->optimized, idx) || in_edit_range(p, off);
}

static bool pt_win_is_entered(void *ctx, uint64_t idx)
{
    struct pt *p = ctx;
    return is_entered(p, p->m->exec_fileoff + 4ull * idx);
}

static bool pt_win_is_chk_head(void *ctx, uint64_t idx)
{
    return a64x_bit_get(((struct pt *)ctx)->chk_head, idx);
}

static bool pt_win_is_chk_body(void *ctx, uint64_t idx)
{
    return a64x_bit_get(((struct pt *)ctx)->chk_body, idx);
}

static uint32_t pt_win_word_at(void *ctx, uint64_t idx)
{
    struct pt *p = ctx;
    return rd32(p->m->base + p->m->exec_fileoff + 4ull * idx);
}

static bool pt_win_is_absorb_nop(void *ctx, uint64_t idx)
{
    return a64x_is_pac_nop(pt_win_word_at(ctx, idx));
}

static int64_t pt_win_check_token(void *ctx, uint64_t head_idx)
{
    return a64x_bit_get(((struct pt *)ctx)->chk_free, head_idx) ? (int64_t)head_idx : -1;
}

static bool find_inline_window(struct pt *p, uint64_t site_off, int need, uint32_t max_win, bool allow_checks,
                               uint64_t *win_lo_out, uint32_t *win_words_out, uint64_t *consumed_out,
                               int *nconsumed_out)
{
    const struct a64x_macho *m = p->m;
    const struct a64x_inline_win_ops ops = {
        .ctx = p,
        .limit = m->exec_filesize / 4,
        .is_code = pt_win_is_code,
        .is_blocked = pt_win_is_blocked,
        .is_entered = pt_win_is_entered,
        .is_chk_head = pt_win_is_chk_head,
        .is_chk_body = pt_win_is_chk_body,
        .is_absorb_nop = pt_win_is_absorb_nop,
        .word_at = pt_win_word_at,
        .check_token = pt_win_check_token,
    };
    uint64_t win_lo_idx = 0, heads[A64X_STUB_MAX];
    int nc = 0;
    if (!a64x_find_inline_window(&ops, (site_off - m->exec_fileoff) / 4, (uint32_t)need, max_win, allow_checks,
                                 &win_lo_idx, win_words_out, NULL, heads, &nc))
        return false;
    for (int i = 0; i < nc; i++) {
        uint64_t hoff = m->exec_fileoff + 4ull * heads[i];
        a64x_bit_clr(p->chk_free, heads[i]);
        p->consumed_checks++;
        if (consumed_out)
            consumed_out[i] = hoff;
    }
    *win_lo_out = m->exec_fileoff + 4ull * win_lo_idx;
    if (nconsumed_out)
        *nconsumed_out = nc;
    return true;
}

static bool place_inline_site(struct pt *p, struct pt_site *s, bool allow_checks, bool allow_tiny)
{
    enum a64x_class c = (enum a64x_class)s->cls;
    if (bit_get(p->m, p->inlined, s->off) || bit_get(p->m, p->optimized, s->off) || in_edit_range(p, s->off))
        return false;
    uint32_t buf[A64X_STUB_MAX];
    int n = -1;
    if (a64x_class_is_lse(c)) {
        n = a64x_inline_lse(s->w, s->dead & ~(1u << 30), buf, A64X_STUB_MAX);
    } else if (allow_tiny) {
        n = a64x_inline_tiny(s->w, s->dead & ~(1u << 30), s->vdead, buf, A64X_STUB_MAX);
    }
    if (n <= 0 || n > A64X_STUB_MAX)
        return false;
    uint64_t win_lo = 0;
    uint32_t win_w = 0;
    uint32_t max_win = a64x_class_is_lse(c) ? A64X_STUB_MAX : 7u;
    if (!find_inline_window(p, s->off, n, max_win, allow_checks, &win_lo, &win_w, NULL, NULL))
        return false;
    for (uint32_t k = 0; k < win_w; k++) {
        uint64_t at = win_lo + 4ull * k;
        wr32(p->out + at, k < (uint32_t)n ? buf[k] : 0xD503201Fu);
        bit_set(p->m, p->inlined, at);
    }
    p->r->inline_sites++;
    p->r->stats.stubs[c]++;
    p->r->stats.left[c]--;
    p->r->sites++;
    s->placed = true;
    return true;
}

static bool reserve_split_cas(struct pt *p, struct pt_site *s, size_t site_idx, bool allow_checks,
                              struct pending_cas *pc)
{
    if (s->cls != A64X_LSE_CAS || bit_get(p->m, p->inlined, s->off) || bit_get(p->m, p->optimized, s->off) ||
        in_edit_range(p, s->off))
        return false;
    int fail_len = 0;
    int fast_len = a64x_inline_cas_split(s->w, s->dead & ~(1u << 30), 0, 0, 0, NULL, 0, NULL, 0, &fail_len);
    if (fast_len <= 0 || fast_len > A64X_STUB_MAX || fail_len <= 0)
        return false;
    uint64_t win_lo = 0;
    uint32_t win_w = 0;
    int nc = 0;
    if (!find_inline_window(p, s->off, fast_len, A64X_STUB_MAX, allow_checks, &win_lo, &win_w, pc->consumed, &nc))
        return false;
    for (uint32_t k = 0; k < win_w; k++)
        bit_set(p->m, p->inlined, win_lo + 4ull * k);
    pc->site_idx = site_idx;
    pc->win_lo = win_lo;
    pc->win_words = win_w;
    pc->fast_len = fast_len;
    pc->fail_len = fail_len;
    pc->nconsumed = nc;
    return true;
}

static bool place_unique_site(struct pt *p, struct pt_site *s);

static bool try_spillfree_lse(struct pt *p, struct pt_site *s, uint32_t sh_dead)
{
    if (!p->allow_extra_unique || !a64x_class_is_lse((enum a64x_class)s->cls))
        return false;
    uint32_t loc_dead = s->dead & ~(1u << 30);
    if ((loc_dead & ~sh_dead) == 0)
        return false;
    uint32_t st_sh[A64X_STUB_MAX], st_loc[A64X_STUB_MAX];
    int n_sh = a64x_stub_v(s->w, s->off, s->off + 8, sh_dead, 0, true, st_sh, A64X_STUB_MAX);
    if (n_sh <= 0 || n_sh > A64X_STUB_MAX || !a64x_stub_spills(st_sh, n_sh))
        return false;
    int n_loc = a64x_stub_v(s->w, s->off, s->off + 8, loc_dead, 0, false, st_loc, A64X_STUB_MAX);
    if (n_loc <= 0 || n_loc > A64X_STUB_MAX || a64x_stub_spills(st_loc, n_loc))
        return false;
    if (p->tail + 4ull * (uint32_t)n_loc > p->tail_end)
        return false;
    if (!place_unique_site(p, s))
        return false;
    p->consumed_checks++;
    return true;
}

static bool place_shared_site(struct pt *p, struct pt_site *s)
{
    enum a64x_class c = (enum a64x_class)s->cls;
    uint32_t need = a64x_class_uses_vtemps(c) ? a64x_vtemps_of(s->w) : 0;
    uint8_t gvar = a64x_shared_gvar(s->w, s->dead);
    uint32_t sh_dead = a64x_shared_dead_mask(gvar);
    if (try_spillfree_lse(p, s, sh_dead))
        return true;
    bool vfree = need && (s->vdead & need) == need;
    uint8_t variant = (uint8_t)(gvar | (vfree ? 2 : 0));
    const struct shared *hit = sh_find(p, s->w, variant);
    uint64_t at = hit ? hit->off : 0;
    bool spills = hit ? hit->spills : false;
    if (!at) {
        at = emit(p, s->w, s->off, sh_dead, vfree ? 0xFFFF0000u : 0, true, &spills);
        if (!at)
            return false;
        if (!sh_put(p, s->w, variant, spills, at)) {
            p->oom = true;
            return false;
        }
        p->r->shared_copies++;
    }
    uint32_t branch = a64x_enc_bl(s->off, at);
    if (!branch)
        return false;
    wr32(p->out + s->off, branch);
    p->r->shared_sites++;
    if (spills)
        p->r->spill_sites++;
    p->r->stats.stubs[c]++;
    p->r->stats.left[c]--;
    p->r->sites++;
    s->placed = true;
    return true;
}

static bool place_unique_site(struct pt *p, struct pt_site *s)
{
    enum a64x_class c = (enum a64x_class)s->cls;
    bool spills = false;
    uint64_t at = emit(p, s->w, s->off, s->dead & ~(1u << 30), s->vdead, false, &spills);
    uint32_t branch = at ? a64x_branch(s->off, at) : 0;
    if (!branch)
        return false;
    wr32(p->out + s->off, branch);
    if (spills)
        p->r->spill_sites++;
    p->r->stats.stubs[c]++;
    p->r->stats.left[c]--;
    p->r->sites++;
    s->placed = true;
    return true;
}

struct pt_opt_cand {
    size_t fidx;
    uint32_t nwords;
    uint32_t slot_words;
    uint64_t score;
};

struct pt_opt_clone {
    uint64_t orig_off;
    uint64_t clone_off;
};

static int cmp_pt_opt_cand(const void *a, const void *b)
{
    const struct pt_opt_cand *x = a, *y = b;
    if (x->score != y->score)
        return x->score > y->score ? -1 : 1;
    return x->fidx < y->fidx ? -1 : x->fidx > y->fidx;
}

static int cmp_pt_opt_clone(const void *a, const void *b)
{
    const struct pt_opt_clone *x = a, *y = b;
    return x->orig_off < y->orig_off ? -1 : x->orig_off > y->orig_off;
}

static uint64_t lookup_pt_clone(const struct pt_opt_clone *clones, size_t nclones, uint64_t orig_off)
{
    size_t lo = 0, hi = nclones;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (clones[mid].orig_off < orig_off)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (lo < nclones && clones[lo].orig_off == orig_off) ? clones[lo].clone_off : 0;
}

static bool pt_opt_words_safe(const uint32_t *w, uint32_t n, uint32_t map_flags)
{
    for (uint32_t i = 0; i < n; i++) {
        enum a64x_class c = a64x_classify(w[i]);
        if (a64x_class_is_baseline(c))
            return false;
        if ((map_flags & A64X_MAP_NO_PAC) && (a64x_class_is_pac(c) || a64x_is_pac_hint(w[i])))
            return false;
    }
    return true;
}

static void run_pt_a64opt(struct pt *p, uint32_t map_flags, struct pt_site *sites, size_t nsites)
{
    const struct a64x_macho *m = p->m;
    if (!p->optimize || !p->nfs || !p->ext_entries)
        return;

    uint64_t def_budget = m->exec_filesize / 4;
    if (def_budget > PT_OPT_DEFAULT_CAP_B)
        def_budget = PT_OPT_DEFAULT_CAP_B;
    uint64_t budget_bytes = p->opt_budget_bytes ? p->opt_budget_bytes : def_budget;
    uint64_t budget_words = budget_bytes / 4;

    struct pt_opt_cand *cands = NULL;
    size_t ncands = 0, capcands = 0;
    for (size_t fi = 0; fi < p->nfs; fi++) {
        uint32_t slot_words = 0;
        uint32_t nwords = a64x_pt_fn_words(m, p->data, p->entries, p->fstarts, p->nfs, fi, &slot_words);
        if (nwords < 2)
            continue;
        uint64_t fstart = p->fstarts[fi];
        bool safe = true, has_loop = false;
        uint32_t n_fp16 = 0, n_stubs = 0, n_pac = 0, n_chk = 0;
        for (uint32_t k = 0; k < slot_words; k++) {
            uint64_t off = fstart + 4ull * k;
            if (off == 28 || in_edit_range(p, off)) {
                safe = false;
                break;
            }
            if (k >= nwords)
                continue;
            if (k > 0 && bit_get(m, p->ext_entries, off)) {
                safe = false;
                break;
            }
            uint32_t w = rd32(m->base + off);
            enum a64x_class c = a64x_classify(w);
            if ((map_flags & A64X_MAP_NO_PAC) && (a64x_class_is_pac(c) || a64x_is_pac_hint(w))) {
                safe = false;
                break;
            }
            if (a64x_has_backward_branch(w))
                has_loop = true;
            if (bit_get(m, p->chk_head, off))
                n_chk++;
            if (a64x_needs_stub(c, w)) {
                n_stubs++;
                if (c == A64X_FP16)
                    n_fp16++;
            } else if (a64x_is_pac_nop(w) || (w & 0xFFFFFF3Fu) == 0xD503241Fu) {
                n_pac++;
            }
        }
        if (!safe || (n_stubs == 0 && n_chk == 0 && n_pac == 0))
            continue;
        uint64_t score = (uint64_t)n_fp16 * (has_loop ? 300ull : 100ull) +
                         (uint64_t)n_stubs * (has_loop ? 120ull : 40ull) + (uint64_t)n_chk * 15ull +
                         (uint64_t)n_pac * 3ull;
        if (ncands == capcands) {
            size_t nc = capcands ? capcands * 2 : 128;
            struct pt_opt_cand *nc_buf = realloc(cands, nc * sizeof(*nc_buf));
            if (!nc_buf) {
                p->oom = true;
                free(cands);
                return;
            }
            cands = nc_buf;
            capcands = nc;
        }
        cands[ncands++] = (struct pt_opt_cand){fi, nwords, slot_words, score};
    }
    if (!ncands)
        return;
    if (ncands > 1)
        qsort(cands, ncands, sizeof(*cands), cmp_pt_opt_cand);

    uint32_t *fn_words = malloc(PT_OPT_MAX_FN * sizeof(uint32_t));
    if (!fn_words) {
        p->oom = true;
        free(cands);
        return;
    }

    struct pt_opt_clone *clones = NULL;
    size_t nclones = 0, capclones = 0;
    uint64_t clone_words_used = 0;

    for (size_t ci = 0; ci < ncands; ci++) {
        uint64_t fstart = p->fstarts[cands[ci].fidx];
        uint32_t nwords = cands[ci].nwords;
        uint32_t slot_words = cands[ci].slot_words;
        uint64_t fstart_va = m->exec_vmaddr + (fstart - m->exec_fileoff);
        memcpy(fn_words, m->base + fstart, 4ull * nwords);

        struct a64opt_fn_in in = {
            .words = fn_words,
            .nwords = nwords,
            .orig_va = fstart_va,
            .clone_va = fstart_va,
            .allow_calls = false,
            .enable_fp16_loop = true,
            .enable_cold_split = true,
        };
        struct a64opt_fn_out out;
        enum a64opt_rc orc = a64opt_optimize_fn(&in, &out);
        if (orc == A64OPT_ERR_OOM) {
            p->oom = true;
            break;
        }
        if (orc != A64OPT_OK)
            continue;
        if (!pt_opt_words_safe(out.words, out.nwords, map_flags)) {
            a64opt_fn_out_free(&out);
            continue;
        }

        uint32_t mark_words = 0;
        bool applied = false;
        if (out.nwords <= slot_words) {
            for (uint32_t k = 0; k < slot_words; k++)
                wr32(p->out + fstart + 4ull * k, k < out.nwords ? out.words[k] : NOP);
            p->r->opt_inplace_fns++;
            mark_words = slot_words;
            applied = true;
        } else if (p->opt_allow_tail && (out.stats.inlined_sites > 0 || out.stats.fp16_loops_lifted > 0) &&
                   clone_words_used + out.nwords <= budget_words && p->tail + 4ull * out.nwords <= p->tail_end) {
            uint64_t clone_off = p->tail;
            uint64_t clone_va = m->exec_vmaddr + (clone_off - m->exec_fileoff);
            uint32_t entry_br = a64x_branch(fstart, clone_off);
            a64opt_fn_out_free(&out);
            if (!entry_br)
                continue;
            in.clone_va = clone_va;
            orc = a64opt_optimize_fn(&in, &out);
            if (orc == A64OPT_ERR_OOM) {
                p->oom = true;
                break;
            }
            if (orc != A64OPT_OK)
                continue;
            if (pt_opt_words_safe(out.words, out.nwords, map_flags) && clone_words_used + out.nwords <= budget_words &&
                p->tail + 4ull * out.nwords <= p->tail_end) {
                for (uint32_t k = 0; k < out.nwords; k++)
                    wr32(p->out + clone_off + 4ull * k, out.words[k]);
                p->tail += 4ull * out.nwords;
                wr32(p->out + fstart, entry_br);
                for (uint32_t k = 1; k < nwords; k++)
                    wr32(p->out + fstart + 4ull * k, NOP);
                clone_words_used += out.nwords;
                p->r->opt_clone_fns++;
                p->r->opt_clone_words += out.nwords;
                p->r->stub_words += out.nwords;
                if (nclones == capclones) {
                    size_t nc = capclones ? capclones * 2 : 64;
                    struct pt_opt_clone *nb = realloc(clones, nc * sizeof(*nb));
                    if (!nb) {
                        p->oom = true;
                        a64opt_fn_out_free(&out);
                        break;
                    }
                    clones = nb;
                    capclones = nc;
                }
                clones[nclones++] = (struct pt_opt_clone){fstart, clone_off};
                mark_words = nwords;
                applied = true;
            }
        }

        if (applied) {
            uint64_t fn_end = fstart + 4ull * mark_words;
            for (uint32_t k = 0; k < mark_words; k++) {
                uint64_t off = fstart + 4ull * k;
                bit_set(m, p->optimized, off);
                if (bit_get(m, p->chk_free, off)) {
                    bit_clr(m, p->chk_free, off);
                    p->consumed_checks++;
                }
            }
            for (size_t si = 0; si < nsites; si++) {
                if (!sites[si].placed && sites[si].off >= fstart && sites[si].off < fn_end) {
                    sites[si].placed = true;
                    p->r->sites++;
                    p->r->inline_sites++;
                    p->r->stats.stubs[sites[si].cls]++;
                    if (p->r->stats.left[sites[si].cls])
                        p->r->stats.left[sites[si].cls]--;
                }
            }
            p->r->opt_fns++;
            p->r->opt_inlined_sites += out.stats.inlined_sites;
            p->r->opt_fp16_loops += out.stats.fp16_loops_lifted;
            p->r->opt_pac_deleted += out.stats.pac_nops_deleted + out.stats.pac_disc_deleted;
            p->r->opt_checks_deleted += out.stats.dead_checks_deleted;
        }
        a64opt_fn_out_free(&out);
    }

    if (!p->oom && nclones > 0) {
        if (nclones > 1)
            qsort(clones, nclones, sizeof(*clones), cmp_pt_opt_clone);
        uint64_t exec_hi = m->exec_fileoff + m->exec_filesize;
        for (uint64_t off = m->exec_fileoff; off + 4 <= exec_hi; off += 4) {
            if (off == 28 || !is_code(p, off) || bit_get(m, p->optimized, off) || bit_get(m, p->chk_body, off) ||
                in_edit_range(p, off))
                continue;
            uint32_t w = rd32(m->base + off);
            if (rd32(p->out + off) != w || (w & 0x7C000000u) != 0x14000000u)
                continue;
            uint64_t tgt = off + (uint64_t)((int64_t)((int32_t)(w << 6) >> 6) * 4);
            uint64_t coff = lookup_pt_clone(clones, nclones, tgt);
            if (!coff)
                continue;
            uint32_t nb = (w >> 31) ? a64x_enc_bl(off, coff) : a64x_branch(off, coff);
            if (!nb)
                continue;
            wr32(p->out + off, nb);
            p->r->opt_callers_redirected++;
        }
    }

    free(clones);
    free(fn_words);
    free(cands);
}

static void free_pt(struct pt *p)
{
    free(p->fstarts);
    for (int c = 0; c < 4; c++)
        free(p->holes[c]);
    free(p->sh);
    free(p->walk_buf);
    free(p->chk_head);
    free(p->chk_body);
    free(p->chk_free);
    free(p->inlined);
    free(p->optimized);
    free((void *)p->data);
    free((void *)p->entries);
    free((void *)p->ext_entries);
}

/* pass 1: one-word rewrites and dead checks; pass 2: a64opt leaf fns, inline LL/SC, shared BL stubs, per-site stubs */
static int translate(struct pt *p, uint32_t map_flags, bool allow_inline_checks, char *why, size_t whylen)
{
    const struct a64x_macho *m = p->m;
    size_t bsz = (size_t)(m->exec_filesize / 32 + 1);
    p->chk_head = calloc(bsz, 1);
    p->chk_body = calloc(bsz, 1);
    p->chk_free = calloc(bsz, 1);
    p->inlined = calloc(bsz, 1);
    p->optimized = calloc(bsz, 1);
    if (!p->chk_head || !p->chk_body || !p->chk_free || !p->inlined || !p->optimized)
        return fail(why, whylen, "out of memory");
    struct a64x_code_map cm = {p, is_code, map_flags, is_entered};
    for (uint64_t off = m->exec_fileoff; off < m->exec_fileoff + m->exec_filesize; off += PAGE) {
        uint32_t in[WORDS] = {0}, now[WORDS];
        uint64_t keep =
            m->exec_fileoff + m->exec_filesize - off < PAGE ? m->exec_fileoff + m->exec_filesize - off : PAGE;
        memcpy(in, m->base + off, keep);
        (void)a64x_translate_page(in, now, WORDS, off, &cm, NULL, 0, &p->r->stats);
        struct hole_ctx hc = {p, off};
        if (!(map_flags & A64X_MAP_NO_PAC)) {
            uint32_t pre[WORDS];
            memcpy(pre, now, sizeof(pre));
            (void)a64x_dead_checks(in, now, WORDS, off, &cm, mark_free_check, &hc);
            for (uint32_t x = 0; x < keep / 4; x++) {
                if (now[x] != pre[x] && (now[x] == 0x14000004u || now[x] == 0x14000006u)) {
                    uint32_t clen = now[x] & 0xFu;
                    bit_set(m, p->chk_head, off + 4ull * x);
                    for (uint32_t j = 0; j < clen; j++)
                        bit_set(m, p->chk_body, off + 4ull * (x + j));
                }
            }
        }
        memcpy(p->out + off, now, keep);
    }
    if (p->oom)
        return fail(why, whylen, "out of memory");
    struct pt_site *sites = NULL;
    size_t nsites = 0, capsites = 0;
    for (uint64_t off = m->exec_fileoff; off + 4 <= m->exec_fileoff + m->exec_filesize; off += 4) {
        uint32_t w = rd32(m->base + off);
        enum a64x_class c = a64x_classify(w);
        if (c == A64X_OK || !a64x_needs_stub(c, w) || !is_code(p, off))
            continue;
        if ((map_flags & A64X_MAP_NO_PAC) && a64x_class_is_pac(c))
            continue;
        if (nsites == capsites) {
            size_t nc = capsites ? capsites * 2 : 128;
            struct pt_site *ns = realloc(sites, nc * sizeof(*ns));
            if (!ns) {
                free(sites);
                return fail(why, whylen, "out of memory");
            }
            sites = ns;
            capsites = nc;
        }
        uint32_t dead, vdead;
        liveness(p, off, a64x_class_uses_vtemps(c), &dead, &vdead);
        bool can_share = ((dead >> 30) & 1) && c != A64X_PAC_LDRA && !(a64x_stub_gprs(w) & (1u << 30));
        sites[nsites++] = (struct pt_site){off, w, dead, vdead, (uint8_t)c, can_share, false};
    }
    run_pt_a64opt(p, map_flags, sites, nsites);
    if (p->oom) {
        free(sites);
        return fail(why, whylen, "out of memory");
    }
    p->allow_extra_unique = allow_inline_checks;
    struct pending_cas *pcas = NULL;
    size_t npcas = 0, cappcas = 0;
    if (!(map_flags & A64X_MAP_NO_PAC)) {
        for (size_t i = 0; i < nsites; i++) {
            if (!sites[i].placed && sites[i].cls != A64X_LSE_CAS)
                (void)place_inline_site(p, &sites[i], false, true);
        }
        if (allow_inline_checks) {
            for (size_t i = 0; i < nsites; i++) {
                if (!sites[i].placed && sites[i].cls != A64X_LSE_CAS)
                    (void)place_inline_site(p, &sites[i], true, true);
            }
        }
        for (int allow_chk = 0; allow_chk < (allow_inline_checks ? 2 : 1); allow_chk++) {
            for (size_t i = 0; i < nsites; i++) {
                if (sites[i].placed || sites[i].cls != A64X_LSE_CAS)
                    continue;
                struct pending_cas item;
                if (reserve_split_cas(p, &sites[i], i, allow_chk != 0, &item)) {
                    if (npcas == cappcas) {
                        size_t nc = cappcas ? cappcas * 2 : 64;
                        struct pending_cas *np = realloc(pcas, nc * sizeof(*np));
                        if (!np) {
                            free(pcas);
                            free(sites);
                            return fail(why, whylen, "out of memory");
                        }
                        pcas = np;
                        cappcas = nc;
                    }
                    pcas[npcas++] = item;
                    sites[i].placed = true;
                }
            }
        }
        uint64_t exec_hi = m->exec_fileoff + m->exec_filesize;
        for (uint64_t off = m->exec_fileoff; off + 4 <= exec_hi; off += 4) {
            if (!bit_get(m, p->chk_head, off) || bit_get(m, p->inlined, off) || bit_get(m, p->optimized, off))
                continue;
            p->r->dead_checks++;
            if (bit_get(m, p->chk_free, off)) {
                uint32_t orig_head = rd32(m->base + off);
                uint32_t clen = dead_check_len(orig_head);
                uint64_t term = off + 4ull * clen;
                uint32_t hoisted = 0;
                if (term + 4 <= exec_hi && is_code(p, term) && !is_entered(p, term) && !bit_get(m, p->inlined, term) &&
                    !bit_get(m, p->optimized, term) && !bit_get(m, p->chk_head, term) && !in_edit_range(p, off) &&
                    !in_edit_range(p, term) &&
                    a64x_hoist_terminator(orig_head, rd32(m->base + term), term, off, &hoisted)) {
                    wr32(p->out + off, hoisted);
                    push_hole(p, off + 4, clen);
                } else {
                    push_hole(p, off + 4, clen - 1);
                }
            }
        }
        if (p->oom) {
            free(pcas);
            free(sites);
            return fail(why, whylen, "out of memory");
        }
        for (size_t i = 0; i < npcas; i++) {
            struct pending_cas *pc = &pcas[i];
            struct pt_site *s = &sites[pc->site_idx];
            uint64_t win_hi = pc->win_lo + 4ull * pc->win_words;
            uint64_t fail_pc = take_near(p, (uint32_t)pc->fail_len, pc->win_lo, 960u << 10);
            uint32_t fast_buf[A64X_STUB_MAX], fail_buf[4];
            int flen = 0;
            int nfast = fail_pc ? a64x_inline_cas_split(s->w, s->dead & ~(1u << 30), pc->win_lo, win_hi, fail_pc,
                                                        fast_buf, A64X_STUB_MAX, fail_buf, 4, &flen)
                                : -1;
            if (nfast > 0 && flen == pc->fail_len) {
                for (uint32_t k = 0; k < pc->win_words; k++)
                    wr32(p->out + pc->win_lo + 4ull * k, k < (uint32_t)nfast ? fast_buf[k] : 0xD503201Fu);
                for (int k = 0; k < flen; k++)
                    wr32(p->out + fail_pc + 4ull * (uint64_t)k, fail_buf[k]);
                p->r->stub_words += (uint64_t)flen;
                p->r->inline_sites++;
                p->r->stats.stubs[A64X_LSE_CAS]++;
                p->r->stats.left[A64X_LSE_CAS]--;
                p->r->sites++;
            } else {
                for (uint32_t k = 0; k < pc->win_words; k++)
                    bit_clr(m, p->inlined, pc->win_lo + 4ull * k);
                for (int c = 0; c < pc->nconsumed; c++) {
                    bit_set(m, p->chk_free, pc->consumed[c]);
                    uint32_t clen = dead_check_len(rd32(m->base + pc->consumed[c]));
                    push_hole(p, pc->consumed[c] + 4, clen - 1);
                    p->r->dead_checks++;
                }
                s->placed = false;
                (void)place_inline_site(p, s, false, false);
            }
        }
        free(pcas);
    }
    for (size_t i = 0; i < nsites; i++) {
        if (!sites[i].placed && sites[i].can_share)
            (void)place_shared_site(p, &sites[i]);
        if (p->oom) {
            free(sites);
            return fail(why, whylen, "out of memory");
        }
    }
    for (size_t i = 0; i < nsites; i++) {
        if (sites[i].placed)
            continue;
        if (!place_unique_site(p, &sites[i])) {
            uint32_t w = sites[i].w;
            uint64_t off = sites[i].off;
            free(sites);
            return fail(why, whylen, "no room for the stub of %08x at 0x%llx (%llu tail words, holes used)", w,
                        (unsigned long long)off, (unsigned long long)p->r->tail_words);
        }
    }
    free(sites);
    return 0;
}

static void reset_pt_for_retry(struct pt *p, uint8_t *out, uint64_t tlo, uint64_t thi, uint64_t island_words)
{
    uint8_t cdhash_in[A64X_CDHASH_SIZE];
    memcpy(cdhash_in, p->r->cdhash_in, sizeof(cdhash_in));
    memset(p->r, 0, sizeof(*p->r));
    memcpy(p->r->cdhash_in, cdhash_in, sizeof(cdhash_in));
    p->r->island_words = island_words;
    p->r->tail_words = (thi - tlo) / 4;
    memcpy(out, p->m->base, p->m->size);
    for (int c = 0; c < 4; c++) {
        free(p->holes[c]);
        p->holes[c] = NULL;
        p->nholes[c] = p->capholes[c] = 0;
    }
    free(p->sh);
    free(p->chk_head);
    free(p->chk_body);
    free(p->chk_free);
    free(p->inlined);
    free(p->optimized);
    p->sh = NULL;
    p->nsh = p->capsh = 0;
    p->chk_head = p->chk_body = p->chk_free = p->inlined = p->optimized = NULL;
    p->tail = tlo;
    p->tail_end = thi;
    p->consumed_checks = 0;
}

static int fallback(struct a64x_pt_result *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static int fallback(struct a64x_pt_result *r, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->why, sizeof(r->why), fmt, ap);
    va_end(ap);
    r->status = A64X_PT_FALLBACK;
    return 0;
}

static int pretranslate_impl(const struct a64x_macho *m, uint8_t *out, const struct a64x_pt_edit *edits, size_t nedits,
                             const struct a64x_pt_opts *opts, struct a64x_pt_result *r, char *err, size_t errlen)
{
    const bool require_adhoc_cs = opts->require_adhoc_cs;
    memset(r, 0, sizeof(*r));
    memcpy(out, m->base, m->size);
    uint64_t sig_off = 0, sig_size = 0;
    bool signed_ok = !a64x_cs_find(m->base, m->size, &sig_off, &sig_size) &&
                     !a64x_cs_check(m->base, m->size, sig_off, sig_size, r->cdhash_in, NULL, 0);
    enum a64x_kind kind = a64x_kind_of(m->cputype, m->cpusubtype, m->marked);
    if (kind == A64X_KIND_NATIVE || kind == A64X_KIND_MARKED) {
        if (nedits)
            return fail(err, errlen, "edits requested for an already native or marked slice");
        r->status = A64X_PT_UNCHANGED;
        return 0;
    }
    if (require_adhoc_cs && !signed_ok) {
        if (nedits)
            return fail(err, errlen, "no valid ad hoc SHA-256 signature");
        return fallback(r, "no valid ad hoc SHA-256 signature");
    }
    if (m->nexec != 1) {
        if (nedits)
            return fail(err, errlen, "%u executable segments", m->nexec);
        return fallback(r, "%u executable segments", m->nexec);
    }
    uint32_t map_flags = kind == A64X_KIND_ARM64 ? A64X_MAP_NO_PAC : 0;
    struct a64x_image_xlate islands;
    if (a64x_pt_code_map(m, map_flags, &islands))
        return fail(err, errlen, "out of memory");
    struct pt p = {
        .m = m,
        .out = out,
        .data = islands.data,
        .edits = edits,
        .nedits = nedits,
        .r = r,
        .opt_budget_bytes = opts->clone_budget_bytes,
        .optimize = opts->optimize,
        .opt_allow_tail = opts->optimize,
    };
    r->island_words = islands.island_words;
    a64x_pt_tail(m, &p.tail, &p.tail_end);
    uint64_t tlo = p.tail, thi = p.tail_end;
    r->tail_words = (p.tail_end - p.tail) / 4;
    load_function_starts(&p);
    p.walk_buf = malloc(A64X_WALK_BYTES(FN_MAX_WORDS));
    p.walk = a64x_walk_in(p.walk_buf, FN_MAX_WORDS);
    p.entries = a64x_pt_entries(m, p.data);
    if (p.optimize && p.nfs)
        p.ext_entries = a64x_pt_ext_entries(m, p.data, p.fstarts, p.nfs);
    int rc = !p.walk_buf ? fail(r->why, sizeof(r->why), "out of memory")
             : p.entries ? translate(&p, map_flags, true, r->why, sizeof(r->why))
                         : fail(r->why, sizeof(r->why), "no entry map (out of memory or unreadable fixups)");
    if (rc && !p.oom && (p.consumed_checks || r->opt_clone_words)) {
        reset_pt_for_retry(&p, out, tlo, thi, islands.island_words);
        p.opt_allow_tail = false;
        rc = translate(&p, map_flags, false, r->why, sizeof(r->why));
    }
    if (rc && !p.oom && p.optimize && r->opt_fns) {
        reset_pt_for_retry(&p, out, tlo, thi, islands.island_words);
        p.optimize = false;
        p.opt_allow_tail = false;
        rc = translate(&p, map_flags, false, r->why, sizeof(r->why));
    }
    if (rc) {
        free_pt(&p);
        memcpy(out, m->base, m->size);
        if (nedits)
            return fail(err, errlen, "%s", r->why);
        r->status = A64X_PT_FALLBACK;
        return 0;
    }
    if (nedits && a64x_pt_apply_edits(m, p.data, tlo, thi, out, edits, nedits, err, errlen)) {
        free_pt(&p);
        memcpy(out, m->base, m->size);
        return -1;
    }
    free_pt(&p);
    for (uint64_t off = m->exec_fileoff; off + 4 <= m->exec_fileoff + m->exec_filesize; off += 4)
        r->changed += rd32(out + off) != rd32(m->base + off);
    struct a64x_fips fips;
    if (a64x_pt_fips(m, m->base, &fips))
        r->fips_mac = a64x_fips_rewrite(m->base + fips.text_fileoff, out + fips.text_fileoff, fips.text_size,
                                        out + fips.mac_fileoff);
    wr32(out + 28, A64X_PRETRANSLATED);
    if (require_adhoc_cs && a64x_cs_rehash(out, m->size, sig_off, sig_size, r->cdhash_out, r->why, sizeof(r->why))) {
        memcpy(out, m->base, m->size);
        if (nedits)
            return fail(err, errlen, "%s", r->why);
        r->status = A64X_PT_FALLBACK;
        return 0;
    }
    r->status = A64X_PT_TRANSLATED;
    r->why[0] = 0;
    return 0;
}

int a64x_pretranslate_opts(const struct a64x_macho *m, uint8_t *out, const struct a64x_pt_opts *opts,
                           struct a64x_pt_result *r, char *err, size_t errlen)
{
    struct a64x_pt_opts def = {.optimize = false, .require_adhoc_cs = true, .clone_budget_bytes = 0};
    return pretranslate_impl(m, out, NULL, 0, opts ? opts : &def, r, err, errlen);
}

int a64x_pretranslate_edits(const struct a64x_macho *m, uint8_t *out, const struct a64x_pt_edit *edits, size_t nedits,
                            struct a64x_pt_result *r, char *err, size_t errlen)
{
    struct a64x_pt_opts opts = {.optimize = false, .require_adhoc_cs = true, .clone_budget_bytes = 0};
    return pretranslate_impl(m, out, edits, nedits, &opts, r, err, errlen);
}

int a64x_pretranslate_edits_opts(const struct a64x_macho *m, uint8_t *out, const struct a64x_pt_edit *edits,
                                 size_t nedits, const struct a64x_pt_opts *opts, struct a64x_pt_result *r, char *err,
                                 size_t errlen)
{
    struct a64x_pt_opts def = {.optimize = false, .require_adhoc_cs = true, .clone_budget_bytes = 0};
    return pretranslate_impl(m, out, edits, nedits, opts ? opts : &def, r, err, errlen);
}

int a64x_pretranslate(const struct a64x_macho *m, uint8_t *out, struct a64x_pt_result *r, char *err, size_t errlen)
{
    struct a64x_pt_opts opts = {.optimize = false, .require_adhoc_cs = true, .clone_budget_bytes = 0};
    return pretranslate_impl(m, out, NULL, 0, &opts, r, err, errlen);
}

int a64x_pretranslate_aot(const struct a64x_macho *m, uint8_t *out, struct a64x_pt_result *r, char *err, size_t errlen)
{
    struct a64x_pt_opts opts = {.optimize = true, .require_adhoc_cs = false, .clone_budget_bytes = 0};
    return pretranslate_impl(m, out, NULL, 0, &opts, r, err, errlen);
}
