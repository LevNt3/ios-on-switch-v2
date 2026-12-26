#include "dsc.h"
#include "macho.h"
#include "macho_util.h"
#include "splice.h"
#include "stub_split.h"

#include "../a64x/a64x.h"
#include "../opt/bolt_pack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE  4096u
#define WORDS (PAGE / 4)
#define RET   0xD65F03C0u
#define rd32  a64x_rd32
#define rd64  a64x_rd64
#define fail  a64x_fail

/*
 * every executable mapping of the cache, sorted by address, with per-word verification bitmaps
 */
struct xmap {
    uint64_t addr, size, fileoff;
    const uint8_t *in, *out;
    uint8_t *freed, *entered, *dead_head, *hoisted_head, *inlined, *splice_gap, *spliced_inplace;
    bool all_code; /* a TEXT_STUBS mapping */
    bool is_main_hdr;
};

#define MAX_FIPS 16

struct va_set {
    uint64_t *tab;
    size_t cap;
    size_t len;
};

struct cache {
    struct xmap *maps;
    int n;
    const struct a64x_plan *plan;
    uint64_t fips[MAX_FIPS]; /* the FIPS integrity MACs' addresses, each the one a64x_fips_rewrite leaves */
    int nfips, bad_fips;
    const uint8_t *orig, *out; /* the file a64x_dsc_fips_each is walking, before and after */
    struct va_set splice_ok;   /* open-addressed memo set of verified splice/clone entry VAs */
    uint64_t bolt_table_lo, bolt_table_hi;
};

static void check_fips_mac(void *ctx, const struct a64x_fips *fips)
{
    struct cache *c = ctx;
    if (!a64x_fips_kept(c->orig + fips->text_fileoff, c->out + fips->text_fileoff, fips->text_size,
                        c->orig + fips->mac_fileoff, c->out + fips->mac_fileoff) ||
        c->nfips == MAX_FIPS)
        c->bad_fips++;
    else
        c->fips[c->nfips++] = fips->mac_vmaddr;
}

static bool fips_mac_at(const struct cache *c, uint64_t va)
{
    for (int i = 0; i < c->nfips; i++)
        if (va - c->fips[i] < A64X_FIPS_MAC_SIZE)
            return true;
    return false;
}

static int cmp_xmap(const void *a, const void *b)
{
    const struct xmap *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static struct xmap *map_of(const struct cache *c, uint64_t va)
{
    int lo = 0, hi = c->n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (c->maps[mid].addr + c->maps[mid].size <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < c->n && va >= c->maps[lo].addr ? &c->maps[lo] : NULL;
}

static bool freed_at(const struct cache *c, uint64_t va, uint32_t *w)
{
    struct xmap *m = map_of(c, va);
    if (!m)
        return false;
    uint64_t k = (va - m->addr) / 4;
    *w = rd32(m->out + 4 * k);
    return m->freed[k >> 3] & (1u << (k & 7));
}

static bool splice_gap_at(const struct cache *c, uint64_t va, uint32_t *w)
{
    struct xmap *m = map_of(c, va);
    if (!m)
        return false;
    uint64_t k = (va - m->addr) / 4;
    *w = rd32(m->out + 4 * k);
    return (m->splice_gap[k >> 3] & (1u << (k & 7))) != 0;
}

static bool stub_word(const void *ctx, uint64_t va, uint32_t *w)
{
    return freed_at(ctx, va, w);
}

static bool code_of_plan(void *ctx, uint64_t va)
{
    return a64x_plan_is_code(ctx, va);
}

static void enter(const struct cache *c, uint64_t va)
{
    struct xmap *m = map_of(c, va);
    if (m) {
        uint64_t k = (va - m->addr) / 4;
        m->entered[k >> 3] |= (uint8_t)(1u << (k & 7));
    }
}

static void enter_jump_table(const struct cache *c, const uint32_t w[9], uint64_t br_va)
{
    uint64_t table, base, count;
    if (!a64x_jump_table(w, br_va, &table, &base, &count))
        return;
    for (uint64_t i = 0; i < count; i++) {
        struct xmap *m = map_of(c, table + 4 * i);
        if (!m)
            return;
        enter(c, base + (uint64_t)(int64_t)(int32_t)rd32(m->in + (table + 4 * i - m->addr)));
    }
}

static bool dead_check_skip_in_map(const struct cache *c, const struct xmap *m, const uint32_t *w, uint32_t n,
                                   uint32_t k, uint32_t *first_out)
{
    if (!a64x_is_dead_check_skip(w, n, k, m->addr))
        return false;
    uint32_t first = (w[k] & ~1u) == 0xB6F00050u ? k - 2 : k - 4;
    for (uint32_t q = first; q <= k + 1; q++) {
        if (!m->all_code && !a64x_plan_is_code(c->plan, m->addr + 4ull * q))
            return false;
    }
    *first_out = first;
    return true;
}

static void mark_entries(const struct cache *c)
{
    for (int i = 0; i < c->n; i++) {
        const struct xmap *m = &c->maps[i];
        const uint32_t *w = (const uint32_t *)(const void *)m->in;
        const uint32_t n = (uint32_t)(m->size / 4);
        for (uint32_t k = 0; k < n; k++) {
            uint64_t to[1];
            uint32_t first = 0;
            if (!m->all_code && !a64x_plan_is_code(c->plan, m->addr + 4ull * k))
                continue;
            if (w[k] == 0xD61F0200u && k >= 8)
                enter_jump_table(c, &w[k - 8], m->addr + 4ull * k);
            if (dead_check_skip_in_map(c, m, w, n, k, &first))
                continue;
            if (a64x_code_refs(w, n, k, m->addr, to))
                enter(c, to[0]);
        }
    }
    for (int i = 0; i < c->n; i++) {
        const struct xmap *m = &c->maps[i];
        const uint32_t *w = (const uint32_t *)(const void *)m->in;
        const uint32_t n = (uint32_t)(m->size / 4);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t first = 0;
            if (!dead_check_skip_in_map(c, m, w, n, k, &first))
                continue;
            bool entered = false;
            for (uint32_t q = first + 1; q <= k + 1 && !entered; q++)
                entered = (m->entered[q >> 3] & (1u << (q & 7))) != 0;
            if (entered)
                enter(c, m->addr + 4ull * (k + 2));
        }
    }
}

struct hole_ctx {
    uint8_t *freed;
    uint64_t first; /* word index of the page in its mapping */
};

static void mark_hole(void *ctx, uint32_t index, uint32_t nwords)
{
    struct hole_ctx *h = ctx;
    for (uint64_t k = h->first + index; k < h->first + index + nwords; k++)
        h->freed[k >> 3] |= (uint8_t)(1u << (k & 7));
}

static bool freed_word_cb(const void *ctx, uint64_t addr, uint32_t *out)
{
    return freed_at((const struct cache *)ctx, addr, out);
}

static bool follow(const struct cache *c, uint64_t site, uint32_t w)
{
    return a64x_follow_freed_stub(site, w, freed_word_cb, c);
}

static bool is_stub_class(enum a64x_class c, uint32_t w)
{
    return a64x_needs_stub(c, w);
}

static bool map_out_word(const void *ctx, uint64_t va, uint32_t *w)
{
    const struct xmap *m = ctx;
    if (va < m->addr || va - m->addr + 4 > m->size)
        return false;
    *w = rd32(m->out + (va - m->addr));
    return true;
}

static bool map_is_code(const struct cache *c, const struct xmap *m, uint64_t va)
{
    return m->all_code || a64x_plan_is_code(c->plan, va);
}

static bool splice_ext_target_ok(const struct cache *c, uint64_t t)
{
    struct xmap *tm = map_of(c, t);
    if (!tm)
        return false;
    if (map_is_code(c, tm, t))
        return true;
    /* Dyld shared objc_msgSend$ stub pools sit in RX mappings outside Mach-O sections; accept only original targets. */
    uint64_t wi = (t - tm->addr) / 4;
    uint32_t tw = 0;
    return (tm->entered[wi >> 3] & (1u << (wi & 7))) != 0 && map_out_word(tm, t, &tw) && tw != 0 &&
           !a64x_class_is_baseline(a64x_classify(tw));
}

static bool va_set_has(const struct va_set *s, uint64_t va)
{
    if (!s->cap || va == 0)
        return false;
    size_t mask = s->cap - 1;
    size_t idx = (size_t)((va >> 2) * 0x9E3779B97F4A7C15ull) & mask;
    for (;;) {
        uint64_t k = s->tab[idx];
        if (k == 0)
            return false;
        if (k == va)
            return true;
        idx = (idx + 1) & mask;
    }
}

static bool va_set_put(struct va_set *s, uint64_t va)
{
    if (va == 0)
        return false;
    if ((s->len + 1) * 2 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 256;
        uint64_t *nt = calloc(nc, sizeof(*nt));
        if (!nt)
            return false;
        size_t mask = nc - 1;
        for (size_t i = 0; i < s->cap; i++) {
            uint64_t k = s->tab[i];
            if (!k)
                continue;
            size_t idx = (size_t)((k >> 2) * 0x9E3779B97F4A7C15ull) & mask;
            while (nt[idx])
                idx = (idx + 1) & mask;
            nt[idx] = k;
        }
        free(s->tab);
        s->tab = nt;
        s->cap = nc;
    }
    size_t mask = s->cap - 1;
    size_t idx = (size_t)((va >> 2) * 0x9E3779B97F4A7C15ull) & mask;
    while (s->tab[idx]) {
        if (s->tab[idx] == va)
            return false;
        idx = (idx + 1) & mask;
    }
    s->tab[idx] = va;
    s->len++;
    return true;
}

static bool va_push(uint64_t **arr, size_t *len, size_t *cap, uint64_t va)
{
    if (*len == *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        uint64_t *na = realloc(*arr, nc * sizeof(*na));
        if (!na)
            return false;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*len)++] = va;
    return true;
}

static bool follow_splice(struct cache *c, uint64_t start, char *why, size_t whylen)
{
    if (why && whylen)
        why[0] = '\0';
    if (va_set_has(&c->splice_ok, start))
        return true;
    uint32_t tmp;
    if (!splice_gap_at(c, start, &tmp)) {
        if (why && whylen)
            snprintf(why, whylen, "start 0x%llx not in splice_gap", (unsigned long long)start);
        return false;
    }
    struct va_set seen = {NULL, 0, 0};
    uint64_t *work = NULL, *gap_entries = NULL;
    size_t nw = 0, wcap = 0, ng = 0, gcap = 0;
    bool ok = va_push(&work, &nw, &wcap, start) && va_push(&gap_entries, &ng, &gcap, start);
    while (nw && ok) {
        uint64_t pc = work[--nw];
        for (;;) {
            if (va_set_has(&c->splice_ok, pc))
                break;
            if (!va_set_put(&seen, pc))
                break;
            uint32_t x;
            if (!splice_gap_at(c, pc, &x) || a64x_class_is_baseline(a64x_classify(x))) {
                if (why && whylen)
                    snprintf(why, whylen, "pc 0x%llx (%08x) outside gap or baseline", (unsigned long long)pc, x);
                ok = false;
                break;
            }
            if (x == RET || (x & 0xFFE0001Fu) == 0xD4200000u || (x & 0xFFFFFC1Fu) == 0xD61F0000u)
                break;
            if ((x & 0xFFFFFC1Fu) == 0xD63F0000u) {
                /* BLR Xn: indirect call in a non-leaf clone returns to pc + 4. */
                pc += 4;
                continue;
            }
            if ((x & 0xFE000000u) == 0xD6000000u) {
                if (why && whylen)
                    snprintf(why, whylen, "pc 0x%llx (%08x) disallowed indirect", (unsigned long long)pc, x);
                ok = false;
                break;
            }
            uint64_t t;
            int k = a64x_decode_branch(x, pc, &t);
            if (k == 0) {
                pc += 4;
                continue;
            }
            if (k == 3) {
                if (splice_gap_at(c, t, &tmp)) {
                    if (!va_set_has(&c->splice_ok, t) &&
                        (!va_push(&work, &nw, &wcap, t) || !va_push(&gap_entries, &ng, &gcap, t))) {
                        ok = false;
                        break;
                    }
                } else if (!splice_ext_target_ok(c, t)) {
                    if (why && whylen)
                        snprintf(why, whylen, "BL at 0x%llx -> bad target 0x%llx", (unsigned long long)pc,
                                 (unsigned long long)t);
                    ok = false;
                    break;
                }
                pc += 4;
                continue;
            }
            if (k == 1) {
                if (splice_gap_at(c, t, &tmp)) {
                    if (va_set_has(&c->splice_ok, t))
                        break;
                    if (!va_push(&gap_entries, &ng, &gcap, t)) {
                        ok = false;
                        break;
                    }
                    pc = t;
                    continue;
                }
                if (!splice_ext_target_ok(c, t)) {
                    if (why && whylen)
                        snprintf(why, whylen, "B at 0x%llx -> bad target 0x%llx", (unsigned long long)pc,
                                 (unsigned long long)t);
                    ok = false;
                }
                break;
            }
            if (k == 2) {
                if (!va_push(&work, &nw, &wcap, pc + 4)) {
                    ok = false;
                    break;
                }
                if (!splice_gap_at(c, t, &tmp)) {
                    if (why && whylen)
                        snprintf(why, whylen, "cond at 0x%llx (%08x) -> 0x%llx outside gap", (unsigned long long)pc, x,
                                 (unsigned long long)t);
                    ok = false;
                    break;
                }
                pc = t;
            }
        }
    }
    free(seen.tab);
    free(work);
    if (ok) {
        for (size_t i = 0; i < ng; i++)
            (void)va_set_put(&c->splice_ok, gap_entries[i]);
    }
    free(gap_entries);
    return ok;
}

#define CLONEMAP_MAGIC        0x504D4341u
#define CLONEMAP_ANCHOR_MAGIC 0x504D434141363458ull
#define CLONEMAP_SHIFT        2u
#define CLONEMAP_HDR_BYTES    24u
#define CLONEMAP_ENTRY_BYTES  16u

static const uint8_t *splice_gap_bytes_at(const struct cache *c, uint64_t va, uint64_t len)
{
    if ((va & 3u) != 0 || (len & 3u) != 0 || len == 0)
        return NULL;
    const struct xmap *m = map_of(c, va);
    if (!m || len > m->size || va - m->addr > m->size - len)
        return NULL;
    uint64_t k0 = (va - m->addr) / 4;
    uint64_t nw = len / 4;
    for (uint64_t k = 0; k < nw; k++) {
        uint64_t wi = k0 + k;
        if (!(m->splice_gap[wi >> 3] & (1u << (wi & 7))))
            return NULL;
    }
    return m->out + (va - m->addr);
}

static int check_clonemaps(struct cache *c, char *err, size_t errlen)
{
    for (int i = 0; i < c->n; i++) {
        const struct xmap *m = &c->maps[i];
        for (uint64_t off = 0; off + 16 <= m->size; off += 8) {
            uint64_t wi = off / 4;
            if (!(m->splice_gap[wi >> 3] & (1u << (wi & 7))))
                continue;
            if (rd64(m->out + off) != CLONEMAP_ANCHOR_MAGIC)
                continue;
            int64_t rel = (int64_t)rd64(m->out + off + 8);
            if (rel == 0)
                continue;
            uint64_t anchor_va = m->addr + off + 8;
            uint64_t hdr_va = (uint64_t)((int64_t)anchor_va + rel);
            const uint8_t *hdr = splice_gap_bytes_at(c, hdr_va, CLONEMAP_HDR_BYTES);
            if (!hdr)
                return fail(err, errlen, "clonemap anchor at 0x%llx points outside splice_gap (0x%llx)",
                            (unsigned long long)anchor_va, (unsigned long long)hdr_va);
            uint32_t magic = rd32(hdr + 0);
            uint32_t count = rd32(hdr + 4);
            uint64_t dsc_base = rd64(hdr + 8);
            uint64_t hdr_unslid = rd64(hdr + 16);
            if (magic != CLONEMAP_MAGIC || hdr_unslid != hdr_va || count == 0)
                return fail(err, errlen, "clonemap header at 0x%llx invalid (magic %08x count %u unslid 0x%llx)",
                            (unsigned long long)hdr_va, magic, count, (unsigned long long)hdr_unslid);
            uint64_t tbl_bytes = CLONEMAP_HDR_BYTES + (uint64_t)count * CLONEMAP_ENTRY_BYTES;
            const uint8_t *tbl = splice_gap_bytes_at(c, hdr_va, tbl_bytes);
            if (!tbl)
                return fail(err, errlen, "clonemap table at 0x%llx (%u entries) overflows splice_gap",
                            (unsigned long long)hdr_va, count);
            uint64_t prev_end = 0;
            for (uint32_t ei = 0; ei < count; ei++) {
                const uint8_t *ep = tbl + CLONEMAP_HDR_BYTES + (uint64_t)ei * CLONEMAP_ENTRY_BYTES;
                uint32_t clone_off = rd32(ep + 0);
                uint32_t clone_len = rd32(ep + 4);
                uint32_t orig_off = rd32(ep + 8);
                uint32_t orig_len = rd32(ep + 12);
                if (clone_len == 0 || orig_len == 0)
                    return fail(err, errlen, "clonemap[%u] has zero length", ei);
                if (ei > 0 && prev_end > (uint64_t)clone_off)
                    return fail(err, errlen, "clonemap[%u] unsorted or overlapping (prev_end 0x%llx > 0x%x)", ei,
                                (unsigned long long)prev_end, clone_off);
                prev_end = (uint64_t)clone_off + clone_len;
                uint64_t clone_va = dsc_base + ((uint64_t)clone_off << CLONEMAP_SHIFT);
                uint64_t orig_va = dsc_base + ((uint64_t)orig_off << CLONEMAP_SHIFT);
                if (!splice_gap_bytes_at(c, clone_va, 4ull * clone_len))
                    return fail(err, errlen, "clonemap[%u] clone 0x%llx (%u words) outside splice_gap", ei,
                                (unsigned long long)clone_va, clone_len);
                const struct xmap *om = map_of(c, orig_va);
                uint32_t orig_now = 0;
                if (!om || !map_is_code(c, om, orig_va) || 4ull * orig_len > om->size ||
                    orig_va - om->addr > om->size - 4ull * orig_len || !map_out_word(om, orig_va, &orig_now) ||
                    (orig_now & 0xFC000000u) != 0x14000000u ||
                    orig_va + (uint64_t)((int64_t)((int32_t)(orig_now << 6) >> 6) * 4) != clone_va)
                    return fail(err, errlen, "clonemap[%u] orig 0x%llx does not branch to clone 0x%llx (word %08x)", ei,
                                (unsigned long long)orig_va, (unsigned long long)clone_va, orig_now);
                char why[128] = {0};
                if (!follow_splice(c, clone_va, why, sizeof(why)))
                    return fail(err, errlen, "clonemap[%u] clone 0x%llx failed follow_splice (%s)", ei,
                                (unsigned long long)clone_va, why);
            }
        }
    }
    return 0;
}

struct vseg {
    uint64_t lo, hi;
};

static int cmp_vseg(const void *a, const void *b)
{
    const struct vseg *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void mark_splice_gaps(struct cache *c)
{
    struct vseg *segs = NULL;
    size_t nsegs = 0, cap = 0;
    for (int i = 0; i < c->n; i++) {
        const struct xmap *m = &c->maps[i];
        for (uint64_t k = 0; k + 32 <= m->size; k += PAGE) {
            const uint8_t *h = m->in + k;
            if (rd32(h) != A64X_MH_MAGIC_64 || !(rd32(h + 24) & 0x80000000u))
                continue;
            uint32_t ncmds = rd32(h + 16), sc = rd32(h + 20);
            if (32ull + sc > m->size - k)
                continue;
            const uint8_t *lc = h + 32;
            for (uint32_t ci = 0; ci < ncmds; ci++) {
                uint32_t cmd = rd32(lc), csz = rd32(lc + 4);
                if (cmd == 0x19u && csz >= 72) {
                    uint64_t vm = rd64(lc + 24), vsz = rd64(lc + 32);
                    if (vsz) {
                        if (nsegs == cap) {
                            cap = cap ? cap * 2 : 4096;
                            segs = realloc(segs, cap * sizeof(*segs));
                        }
                        segs[nsegs++] = (struct vseg){vm, vm + vsz};
                    }
                }
                lc += csz;
            }
        }
    }
    if (nsegs > 1)
        qsort(segs, nsegs, sizeof(*segs), cmp_vseg);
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

    for (int i = 0; i < c->n; i++) {
        struct xmap *m = &c->maps[i];
        if (m->is_main_hdr)
            continue;
        uint64_t start_off = m->fileoff < 0x4000u ? 0x4000u - m->fileoff : 0;
        if (start_off >= m->size)
            continue;
        uint64_t lo = (start_off + PAGE - 1) & ~(uint64_t)(PAGE - 1);
        uint64_t hi = m->size & ~(uint64_t)(PAGE - 1);
        for (uint64_t off = lo; off < hi; off += PAGE) {
            uint64_t pg = m->addr + off;
            size_t l = 0, r = nsegs;
            while (l < r) {
                size_t mid = (l + r) / 2;
                if (segs[mid].hi <= pg)
                    l = mid + 1;
                else
                    r = mid;
            }
            if (l < nsegs && segs[l].lo < pg + PAGE)
                continue;
            bool ok = true;
            for (uint64_t b = 0; b < PAGE && ok; b += 8)
                if (rd64(m->in + off + b) != 0)
                    ok = false;
            for (uint64_t w = 0; w < WORDS && ok; w++) {
                uint64_t wi = off / 4 + w;
                if (m->entered[wi >> 3] & (1u << (wi & 7)))
                    ok = false;
            }
            if (!ok)
                continue;
            for (uint64_t w = 0; w < WORDS; w++) {
                uint64_t wi = off / 4 + w;
                m->splice_gap[wi >> 3] |= (uint8_t)(1u << (wi & 7));
            }
        }
    }
    free(segs);
}

static const uint8_t *orig_vmptr(const struct a64x_dsc_file *orig, int nfiles, uint64_t va, uint64_t len)
{
    for (int f = 0; f < nfiles; f++) {
        for (uint32_t mi = 0; mi < orig[f].nmaps; mi++) {
            const struct a64x_dsc_mapping *d = &orig[f].maps[mi];
            if (va >= d->addr && len <= d->size && va - d->addr <= d->size - len)
                return orig[f].base + d->fileoff + (va - d->addr);
        }
    }
    return NULL;
}

static bool resolve_orig_export(const struct a64x_dsc_file *orig, int nfiles, const char *dylib, const char *sym,
                                uint64_t *va_out)
{
    if (nfiles < 1 || orig[0].size < 0x1C8)
        return false;
    const uint8_t *m = orig[0].base;
    uint32_t img_off = rd32(m + 0x1C0), img_cnt = rd32(m + 0x1C4);
    if ((uint64_t)img_off + 32ull * img_cnt > orig[0].size)
        return false;
    for (uint32_t i = 0; i < img_cnt; i++) {
        uint32_t poff = rd32(m + img_off + 32ull * i + 24);
        if (poff >= orig[0].size)
            continue;
        const char *ipath = (const char *)(m + poff);
        if (strcmp(ipath, dylib) != 0)
            continue;
        uint64_t base = rd64(m + img_off + 32ull * i);
        const uint8_t *mh = orig_vmptr(orig, nfiles, base, 32);
        if (!mh)
            return false;
        uint32_t ncmds = rd32(mh + 16), sc = rd32(mh + 20);
        mh = orig_vmptr(orig, nfiles, base, 32ull + sc);
        if (!mh)
            return false;
        const uint8_t *lc = mh + 32;
        uint64_t le_vm = 0, le_fo = 0;
        uint32_t exp_off = 0, exp_sz = 0;
        for (uint32_t ci = 0; ci < ncmds; ci++) {
            uint32_t cmd = rd32(lc), csz = rd32(lc + 4);
            if (cmd == 0x19u && !memcmp(lc + 8, "__LINKEDIT", 10)) {
                le_vm = rd64(lc + 24);
                le_fo = rd64(lc + 40);
            } else if (cmd == 0x80000033u) {
                exp_off = rd32(lc + 8);
                exp_sz = rd32(lc + 12);
            } else if (cmd == 0x80000022u && !exp_sz) {
                exp_off = rd32(lc + 40);
                exp_sz = rd32(lc + 44);
            }
            lc += csz;
        }
        if (!exp_sz || !le_vm)
            return false;
        const uint8_t *trie = orig_vmptr(orig, nfiles, le_vm + (exp_off - le_fo), exp_sz);
        if (!trie)
            return false;
        return a64x_macho_find_export(trie, exp_sz, base, sym, va_out);
    }
    return false;
}

static int mark_spliced_inplace(struct cache *c, const struct a64x_dsc_file *orig, int nfiles,
                                const struct a64x_splice_bundle *splices, char *err, size_t errlen)
{
    if (!splices)
        return 0;
    for (uint32_t i = 0; i < splices->ninplace; i++) {
        const struct a64x_splice_inplace *ip = &splices->inplace[i];
        const char *dylib = a64x_splice_str(splices, ip->dylib_off);
        const char *sym = a64x_splice_str(splices, ip->sym_off);
        uint64_t base_va = ip->target_va;
        if (*sym && !resolve_orig_export(orig, nfiles, dylib, sym, &base_va))
            return fail(err, errlen, "splice inplace %s!%s not found in original cache", dylib, sym);
        uint64_t va = base_va + ip->offset;
        struct xmap *m = map_of(c, va);
        if (!m || va - m->addr + 4ull * ip->nwords > m->size)
            return fail(err, errlen, "splice inplace %s!%s out of executable map", dylib, sym);
        for (uint32_t k = 0; k < ip->nwords; k++) {
            uint64_t wi = (va - m->addr) / 4 + k;
            uint32_t orig_w = rd32(m->in + 4 * wi);
            uint32_t out_w = rd32(m->out + 4 * wi);
            uint32_t expect_stock = rd32(splices->code + ip->stock_off + 4ull * k);
            uint32_t expect_patch = rd32(splices->code + ip->patch_off + 4ull * k);
            if (orig_w != expect_stock || out_w != expect_patch)
                return fail(err, errlen, "splice inplace at 0x%llx[%u] mismatch (orig %08x/%08x out %08x/%08x)",
                            (unsigned long long)va, k, orig_w, expect_stock, out_w, expect_patch);
            m->spliced_inplace[wi >> 3] |= (uint8_t)(1u << (wi & 7));
        }
    }
    return 0;
}

struct dsc_iv_ctx {
    const struct cache *c;
    const struct xmap *m;
    struct a64x_dsc_verify *v;
};

static bool dsc_iv_eligible(const void *ctx, uint64_t idx)
{
    const struct dsc_iv_ctx *ic = ctx;
    return map_is_code(ic->c, ic->m, ic->m->addr + 4 * idx);
}

static bool dsc_iv_freed_word(const void *ctx, uint64_t va, uint32_t *w)
{
    const struct dsc_iv_ctx *ic = ctx;
    return freed_at(ic->c, va, w);
}

static void dsc_iv_on_site(void *ctx, int cls)
{
    struct dsc_iv_ctx *ic = ctx;
    ic->v->sites_ok++;
    ic->v->inline_sites++;
    ic->v->sites[cls]++;
}

static int check_inline_map(const struct cache *c, const struct xmap *m, struct a64x_dsc_verify *v, char *err,
                            size_t errlen)
{
    struct dsc_iv_ctx ic = {c, m, v};
    const struct a64x_inline_verify_ops ops = {
        .ctx = &ic,
        .base_addr = m->addr,
        .nwords = m->size / 4,
        .in_bytes = m->in,
        .out_bytes = m->out,
        .freed = m->freed,
        .entered = m->entered,
        .dead_head = m->dead_head,
        .hoisted_head = m->hoisted_head,
        .inlined = m->inlined,
        .is_eligible = dsc_iv_eligible,
        .freed_word_at = dsc_iv_freed_word,
        .on_site = dsc_iv_on_site,
    };
    return a64x_verify_inline_windows(&ops, err, errlen);
}

static int check_bolt_arena_table(struct cache *c, char *err, size_t errlen)
{
    for (int i = 0; i < c->n; i++) {
        const struct xmap *m = &c->maps[i];
        if (!m->is_main_hdr || m->size < PAGE)
            continue;
        uint64_t off = m->size - PAGE;
        uint64_t va = m->addr + off;
        if (rd64(m->out + off) != SWITCH_BOLT_ARENA_MAGIC)
            return 0;
        for (uint32_t k = 0; k < PAGE; k += 8) {
            if (rd64(m->in + off + k) != 0)
                return fail(err, errlen, "BOLT arena table page 0x%llx was non-zero in original cache",
                            (unsigned long long)va);
        }
        struct switch_bolt_arena_table tbl;
        memcpy(&tbl, m->out + off, sizeof(tbl));
        if (!bolt_arena_table_valid(&tbl, va))
            return fail(err, errlen, "BOLT arena table at 0x%llx is malformed (ver %u count %u)",
                        (unsigned long long)va, tbl.version, tbl.count);
        for (size_t k = sizeof(tbl); k < PAGE; k++) {
            if (m->out[off + k] != 0)
                return fail(err, errlen, "unexpected trailing byte at 0x%llx on BOLT table page",
                            (unsigned long long)(va + k));
        }
        for (uint32_t ei = 0; ei < tbl.count; ei++) {
            const struct switch_bolt_arena_entry *e = &tbl.entries[ei];
            const uint8_t *bytes = splice_gap_bytes_at(c, e->unslid_va, e->size);
            if (!bytes)
                return fail(err, errlen, "BOLT arena[%u] 0x%llx+0x%llx lies outside splice_gap", ei,
                            (unsigned long long)e->unslid_va, (unsigned long long)e->size);
            for (uint64_t woff = 0; woff + 4 <= e->hot_bytes; woff += 4) {
                uint32_t w = rd32(bytes + woff);
                if (a64x_class_is_baseline(a64x_classify(w)))
                    return fail(err, errlen, "BOLT arena[%u] contains A12-baseline word %08x at 0x%llx", ei, w,
                                (unsigned long long)(e->unslid_va + woff));
            }
        }
        c->bolt_table_lo = va;
        c->bolt_table_hi = va + PAGE;
        return 0;
    }
    return 0;
}

static int check_code(struct cache *c, const struct xmap *m, struct a64x_dsc_verify *v, char *err, size_t errlen)
{
    for (uint64_t k = 0; k < m->size / 4; k++) {
        uint64_t va = m->addr + 4 * k;
        uint32_t was = rd32(m->in + 4 * k), now = rd32(m->out + 4 * k), one;
        bool freed = m->freed[k >> 3] & (1u << (k & 7));
        if (!m->all_code && !a64x_plan_is_code(c->plan, va)) {
            if (was != now && !fips_mac_at(c, va)) {
                if (m->splice_gap[k >> 3] & (1u << (k & 7))) {
                    v->spliced_words++;
                    continue;
                }
                if (va >= c->bolt_table_lo && va < c->bolt_table_hi) {
                    v->spliced_words++;
                    continue;
                }
                return fail(err, errlen, "data word at 0x%llx changed", (unsigned long long)va);
            }
            continue;
        }
        v->code_words++;
        enum a64x_class cn = a64x_classify(now), cw = a64x_classify(was);
        if (a64x_class_is_baseline(cn)) {
            v->left_baseline++;
            v->left[cn]++;
        }
        if (m->inlined[k >> 3] & (1u << (k & 7)))
            continue;
        if (m->spliced_inplace[k >> 3] & (1u << (k & 7))) {
            v->spliced_words++;
            if (is_stub_class(cw, was)) {
                v->sites_ok++;
                v->sites[cw]++;
            }
            continue;
        }
        if (was == now)
            continue;
        bool next_freed = k + 1 < m->size / 4 && (m->freed[(k + 1) >> 3] & (1u << ((k + 1) & 7)));
        bool hoisted = (m->hoisted_head[k >> 3] & (1u << (k & 7))) != 0;
        char why[128] = {0};
        if (((now == 0x14000004u || now == 0x14000006u) || hoisted) && next_freed && !freed) {
            v->dead_checks++;
        } else if (a64x_rewrite1(was, &one) && one == now) {
            v->rewritten++;
        } else if (freed) {
            v->stub_words++;
            v->entered_stub_words += (m->entered[k >> 3] >> (k & 7)) & 1;
        } else if ((now & 0xFC000000u) == 0x14000000u &&
                   follow_splice(c, va + (uint64_t)((int64_t)((int32_t)(now << 6) >> 6) * 4), why, sizeof(why))) {
            v->spliced_entries++;
            if (is_stub_class(cw, was)) {
                v->sites_ok++;
                v->sites[cw]++;
            }
        } else if ((was & 0xFC000000u) == 0x94000000u && (now & 0xFC000000u) == 0x94000000u) {
            uint64_t orig_t = va + (uint64_t)((int64_t)((int32_t)(was << 6) >> 6) * 4);
            uint64_t new_t = va + (uint64_t)((int64_t)((int32_t)(now << 6) >> 6) * 4);
            uint32_t orig_now = 0;
            struct xmap *om = map_of(c, orig_t);
            if (!om || !map_out_word(om, orig_t, &orig_now) || (orig_now & 0xFC000000u) != 0x14000000u ||
                orig_t + (uint64_t)((int64_t)((int32_t)(orig_now << 6) >> 6) * 4) != new_t ||
                !follow_splice(c, new_t, why, sizeof(why)))
                return fail(err, errlen, "redirected BL at 0x%llx (%08x -> %08x) failed verification (%s)",
                            (unsigned long long)va, was, now, why);
            v->spliced_entries++;
        } else if (is_stub_class(cw, was)) {
            if (a64x_bl_site_ok(was, now) && follow(c, va, now) && a64x_stub_ordered(was, va, now, stub_word, c)) {
                v->sites_ok++;
                v->sites[cw]++;
            } else {
                v->sites_bad++;
            }
        } else {
            return fail(err, errlen, "code word at 0x%llx: %08x became %08x for no reason (%s)", (unsigned long long)va,
                        was, now, why);
        }
    }
    return 0;
}

/* non-executable bytes: equal, but for 20-byte prebuilt-loader cdhashes with checkCdHash set */
static int check_data(const struct a64x_dsc_file *o, const struct a64x_dsc_file *n, char *err, size_t errlen)
{
    uint64_t lo_sig = o->sig_off, hi_sig = o->sig_off + o->sig_size;
    for (uint64_t at = 0; at < o->size; at++) {
        if (!(at % PAGE) && o->size - at >= PAGE && !memcmp(o->base + at, n->base + at, PAGE)) {
            at += PAGE - 1;
            continue;
        }
        if (o->base[at] == n->base[at] || (at >= lo_sig && at < hi_sig))
            continue;
        bool exec = false;
        for (uint32_t m = 0; m < o->nmaps && !exec; m++)
            exec = (o->maps[m].prot & 4) && at >= o->maps[m].fileoff && at < o->maps[m].fileoff + o->maps[m].size;
        if (exec)
            continue;
        uint64_t rec = at & ~7ull;
        while (rec + A64X_CDHASH_SIZE <= at)
            rec += 8;
        for (; rec + A64X_CDHASH_SIZE > at; rec -= 8) {
            if (rec + A64X_CDHASH_SIZE + 1 < n->size && n->base[rec + A64X_CDHASH_SIZE + 1] == 1 &&
                n->base[rec + A64X_CDHASH_SIZE] <= 1)
                break;
            if (rec < 8)
                return fail(err, errlen, "data byte at 0x%llx changed", (unsigned long long)at);
        }
        if (rec + A64X_CDHASH_SIZE <= at)
            return fail(err, errlen, "data byte at 0x%llx changed", (unsigned long long)at);
        at = rec + A64X_CDHASH_SIZE - 1;
    }
    return 0;
}

int a64x_dsc_verify_spliced(const struct a64x_plan *plan, const struct a64x_dsc_file *orig,
                            const struct a64x_dsc_file *out, int nfiles, const struct a64x_splice_bundle *splices,
                            struct a64x_dsc_verify *v, char *err, size_t errlen)
{
    memset(v, 0, sizeof(*v));
    struct cache c = {
        .maps = calloc((size_t)nfiles * A64X_DSC_MAX_MAPPINGS, sizeof(struct xmap)),
        .plan = plan,
    };
    int rc = c.maps ? 0 : fail(err, errlen, "out of memory");
    for (int f = 0; f < nfiles && !rc; f++) {
        if (orig[f].size != out[f].size || orig[f].nmaps != out[f].nmaps)
            rc = fail(err, errlen, "file %d changed its layout", f);
        bool main_hdr = orig[f].size >= 0x1C8 && rd32(orig[f].base + 0x1C4) > 0;
        for (uint32_t m = 0; m < orig[f].nmaps && !rc; m++) {
            const struct a64x_dsc_mapping *d = &orig[f].maps[m];
            if (!(d->prot & 4))
                continue;
            struct xmap *x = &c.maps[c.n++];
            *x = (struct xmap){d->addr,
                               d->size,
                               d->fileoff,
                               orig[f].base + d->fileoff,
                               out[f].base + d->fileoff,
                               calloc(d->size / 32 + 1, 1),
                               calloc(d->size / 32 + 1, 1),
                               calloc(d->size / 32 + 1, 1),
                               calloc(d->size / 32 + 1, 1),
                               calloc(d->size / 32 + 1, 1),
                               calloc(d->size / 32 + 1, 1),
                               calloc(d->size / 32 + 1, 1),
                               (d->flags & A64X_DSC_MAPPING_TEXT_STUBS) != 0,
                               main_hdr && d->fileoff == 0};
            if (!x->freed || !x->entered || !x->dead_head || !x->hoisted_head || !x->inlined || !x->splice_gap ||
                !x->spliced_inplace)
                rc = fail(err, errlen, "out of memory");
        }
    }
    qsort(c.maps, (size_t)c.n, sizeof(*c.maps), cmp_xmap);
    if (!rc)
        mark_entries(&c);
    if (!rc)
        mark_splice_gaps(&c);
    if (!rc)
        rc = check_bolt_arena_table(&c, err, errlen);
    if (!rc)
        rc = mark_spliced_inplace(&c, orig, nfiles, splices, err, errlen);
    for (int i = 0; i < c.n && !rc; i++) {
        struct a64x_code_map code = {(void *)plan, code_of_plan, 0, NULL};
        for (uint64_t k = 0; k < c.maps[i].size; k += PAGE) {
            uint32_t in[WORDS], scratch[WORDS];
            memcpy(in, c.maps[i].in + k, PAGE);
            memcpy(scratch, in, sizeof(in));
            struct hole_ctx h = {c.maps[i].freed, k / 4};
            a64x_dead_checks(in, scratch, WORDS, c.maps[i].addr + k, &code, mark_hole, &h);
            for (uint32_t q = 0; q < WORDS; q++) {
                if (scratch[q] != in[q] && (scratch[q] == 0x14000004u || scratch[q] == 0x14000006u)) {
                    uint64_t widx = k / 4 + q;
                    c.maps[i].dead_head[widx >> 3] |= (uint8_t)(1u << (widx & 7));
                }
            }
        }
        uint64_t nw = c.maps[i].size / 4;
        for (uint64_t k = 0; k < nw; k++) {
            if (!(c.maps[i].dead_head[k >> 3] & (1u << (k & 7))))
                continue;
            uint32_t was = rd32(c.maps[i].in + 4 * k), now = rd32(c.maps[i].out + 4 * k);
            uint32_t clen = a64x_dead_check_len(was);
            uint64_t term = k + clen;
            if (term >= nw || !map_is_code(&c, &c.maps[i], c.maps[i].addr + 4 * term))
                continue;
            if ((c.maps[i].entered[term >> 3] & (1u << (term & 7))) ||
                (c.maps[i].dead_head[term >> 3] & (1u << (term & 7))) ||
                (c.maps[i].freed[term >> 3] & (1u << (term & 7))))
                continue;
            uint32_t hoisted = 0;
            if (a64x_hoist_terminator(was, rd32(c.maps[i].in + 4 * term), c.maps[i].addr + 4 * term,
                                      c.maps[i].addr + 4 * k, &hoisted) &&
                now == hoisted) {
                c.maps[i].hoisted_head[k >> 3] |= (uint8_t)(1u << (k & 7));
                c.maps[i].freed[term >> 3] |= (uint8_t)(1u << (term & 7));
            }
        }
        /* contiguous zero-padding islands inside code after an unconditional terminator (a64plan2.c) */
        for (uint64_t k = 1; k < nw;) {
            if (rd32(c.maps[i].in + 4 * k) != 0 ||
                (!c.maps[i].all_code && !a64x_plan_is_code(plan, c.maps[i].addr + 4 * k))) {
                k++;
                continue;
            }
            uint64_t end = k;
            bool entered = false;
            while (end < nw && rd32(c.maps[i].in + 4 * end) == 0 &&
                   (c.maps[i].all_code || a64x_plan_is_code(plan, c.maps[i].addr + 4 * end))) {
                entered |= (c.maps[i].entered[end >> 3] >> (end & 7)) & 1;
                end++;
            }
            bool prev_code = c.maps[i].all_code || a64x_plan_is_code(plan, c.maps[i].addr + 4 * (k - 1));
            if (!entered && end - k >= 16 && prev_code && a64x_ends_code(rd32(c.maps[i].in + 4 * (k - 1)))) {
                for (uint64_t z = k; z < end; z++)
                    c.maps[i].freed[z >> 3] |= (uint8_t)(1u << (z & 7));
            }
            k = end;
        }
    }
    for (int f = 0; f < nfiles && !rc; f++) {
        c.orig = orig[f].base;
        c.out = out[f].base;
        (void)a64x_dsc_fips_each(&orig[f], orig[f].base, check_fips_mac, &c);
    }
    v->fips_macs = (uint64_t)c.nfips;
    if (!rc && c.bad_fips)
        rc = fail(err, errlen, "%d FIPS integrity MACs not as the translation leaves them", c.bad_fips);
    for (int i = 0; i < c.n && !rc; i++)
        rc = check_inline_map(&c, &c.maps[i], v, err, errlen);
    for (int i = 0; i < c.n && !rc; i++)
        rc = check_code(&c, &c.maps[i], v, err, errlen);
    if (!rc)
        rc = check_clonemaps(&c, err, errlen);
    for (int f = 0; f < nfiles && !rc; f++) {
        uint8_t h[A64X_CDHASH_SIZE];
        rc = check_data(&orig[f], &out[f], err, errlen);
        if (!rc)
            rc = a64x_cs_check(out[f].base, out[f].size, out[f].sig_off, out[f].sig_size, h, err, errlen);
    }
    for (int i = 0; i < c.n; i++) {
        free(c.maps[i].freed);
        free(c.maps[i].entered);
        free(c.maps[i].dead_head);
        free(c.maps[i].hoisted_head);
        free(c.maps[i].inlined);
        free(c.maps[i].splice_gap);
        free(c.maps[i].spliced_inplace);
    }
    free(c.maps);
    free(c.splice_ok.tab);
    if (!rc && v->entered_stub_words)
        rc = fail(err, errlen, "%llu stub words where the original code branches",
                  (unsigned long long)v->entered_stub_words);
    if (!rc && (v->sites_bad || v->left_baseline))
        rc = fail(err, errlen, "%llu broken sites, %llu A12-baseline words left", (unsigned long long)v->sites_bad,
                  (unsigned long long)v->left_baseline);
    return rc;
}

int a64x_dsc_verify(const struct a64x_plan *plan, const struct a64x_dsc_file *orig, const struct a64x_dsc_file *out,
                    int nfiles, struct a64x_dsc_verify *v, char *err, size_t errlen)
{
    return a64x_dsc_verify_spliced(plan, orig, out, nfiles, NULL, v, err, errlen);
}
