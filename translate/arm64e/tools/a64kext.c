/*
 * a64kext: translate the kexts of a prelinked kernel (kernel mode, PAC as the identity, LSE/FP stubs, corecrypto's
 * MSR DIT/SSBS/PAN), each kext's stubs in its own block of one stub region after the kexts' text.
 *
 *   a64kext [--opt] [--opt-budget-kb N] BLOB BLOB_VA JOBS STUBS_VA OUT_BLOB OUT_STUBS
 *
 * BLOB: the kexts' coalesced __TEXT_EXEC bytes as laid out at BLOB_VA (other bytes are not touched).
 * JOBS: per kext "K <id>", then "R <va> <size>" per instruction section, "F <va>" per function start,
 * optional "T <va>" per data-fixup code target, optional "P <va>" per protected SwitchABI site, "E".
 * Prints one line per kext: "S <id> <words> <changed> <stub_first_word> <stub_end_word> <class>=<rw>/<stub>/<left> ..."
 */
#include "../a64x/a64x.h"
#include "../macho/macho_util.h"
#include "../macho/stub_split.h"
#include "../opt/a64opt.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEXT_NOP        0xD503201Fu
#define KEXT_SH_BUCKS   4096u
#define KEXT_WIDE       2000
#define KEXT_OPT_MAX_FN 4096u
#define KEXT_BB_SCAN    32u

struct job {
    char id[160];
    uint64_t r[64][2];
    int nr;
    uint64_t *f;
    size_t nf, capf;
    uint64_t *t;
    size_t nt, capt;
    uint64_t *p;
    size_t np, capp;
};

struct kclone {
    uint64_t orig_va;
    uint64_t clone_va;
    uint32_t nwords;
};

struct khole {
    uint64_t idx;
    uint8_t size;
    uint8_t used;
};

struct ksite {
    uint64_t idx;
    uint32_t w, dead, vdead;
    uint8_t cls, lr_dead;
};

struct kshared {
    uint32_t w;
    uint8_t var;
    uint64_t va;
    struct kshared *next;
};

static const struct job *cur;
static uint8_t *island;
static uint64_t island_lo, island_words;

#define bit_get    a64x_bit_get
#define bit_set    a64x_bit_set
#define chk_len_of a64x_dead_check_len

static inline uint32_t enc_bl(uint64_t from, uint64_t to)
{
    if ((to - from) & 3)
        return 0;
    return a64x_enc_bl(from, to);
}

static bool is_code(void *ctx, uint64_t va)
{
    (void)ctx;
    if (island && va >= island_lo && (va - island_lo) / 4 < island_words) {
        uint64_t w = (va - island_lo) / 4;
        if (bit_get(island, w))
            return false;
    }
    for (int i = 0; i < cur->nr; i++)
        if (va >= cur->r[i][0] && va < cur->r[i][0] + cur->r[i][1])
            return true;
    return false;
}

#define cmp_u64 a64x_cmp_u64

static void u64_push(uint64_t **arr, size_t *len, size_t *cap, size_t init_cap, uint64_t v)
{
    if (*len == *cap) {
        *cap = *cap ? 2 * (*cap) : init_cap;
        *arr = realloc(*arr, *cap * sizeof(uint64_t));
    }
    (*arr)[(*len)++] = v;
}

static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) {
        perror(p);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n + 8);
    if (fread(b, 1, *n, f) != *n) {
        perror(p);
        exit(1);
    }
    fclose(f);
    return b;
}

static bool dead_check_skip_ok(const uint32_t *inbuf, uint64_t nw, uint64_t k, uint64_t lo, uint64_t *first_out)
{
    if (k >= nw || !a64x_is_dead_check_skip(inbuf, (uint32_t)nw, (uint32_t)k, lo))
        return false;
    uint64_t first = (inbuf[k] & ~1u) == 0xB6F00050u ? k - 2 : k - 4;
    for (uint64_t q = first; q <= k + 1; q++)
        if (!is_code(NULL, lo + 4 * q))
            return false;
    *first_out = first;
    return true;
}

static int64_t find_hole_at(const struct khole *holes, size_t nholes, uint64_t idx)
{
    size_t lo = 0, hi = nholes;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (holes[mid].idx < idx)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < nholes && holes[lo].idx == idx && !holes[lo].used)
        return (int64_t)lo;
    return -1;
}

static bool is_kext_absorb_nop(uint32_t w, bool opt_mode)
{
    if (a64x_is_pac_nop(w))
        return true;
    if (!opt_mode)
        return false;
    if (w == KEXT_NOP || (w & 0xFFFFFF3Fu) == 0xD503241Fu)
        return true;
    uint32_t one = 0;
    return a64x_rewrite1_kernel(w, &one) && one == KEXT_NOP;
}

static bool is_bb_movable(uint32_t w)
{
    if (w == 0 || a64x_unallocated(w))
        return false;
    uint32_t op0 = (w >> 25) & 0xFu;
    if ((op0 & 0xEu) == 0xAu)
        return false;
    if ((w & 0x9F000000u) == 0x10000000u)
        return false;
    if ((w & 0x3B000000u) == 0x18000000u)
        return false;
    enum a64x_class c = a64x_classify(w);
    if (c == A64X_OK)
        return true;
    uint32_t one = 0;
    return a64x_rewrite1(w, &one) || a64x_rewrite1_kernel(w, &one);
}

static uint32_t rewrite_bb_word(uint32_t w)
{
    uint32_t one = 0;
    if (a64x_rewrite1_kernel(w, &one) || a64x_rewrite1(w, &one))
        return one;
    return w;
}

static bool is_direct_noncall_branch(uint32_t w)
{
    return (w & 0xFC000000u) == 0x14000000u || (w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u ||
           (w & 0x7E000000u) == 0x36000000u;
}

static bool is_kernel_ok_words(const uint32_t *w, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (a64x_classify(w[i]) != A64X_OK || a64x_unallocated(w[i]))
            return false;
    }
    return true;
}

static bool is_redzone_spill_word(uint32_t w)
{
    if (!a64x_stub_spills(&w, 1))
        return false;
    if ((w & 0xFFE003E0u) == 0xA9A003E0u) {
        int32_t imm7 = (int32_t)(((w >> 15) & 0x7Fu) << 25) >> 25;
        return imm7 * 8 <= -128;
    }
    if ((w & 0xFFE003E0u) == 0xADA003E0u) {
        int32_t imm7 = (int32_t)(((w >> 15) & 0x7Fu) << 25) >> 25;
        return imm7 * 16 <= -128;
    }
    if ((w & 0xFFF00FE0u) == 0xF8100FE0u || (w & 0xFFF00FE0u) == 0x3C900FE0u) {
        int32_t imm9 = (int32_t)(((w >> 12) & 0x1FFu) << 23) >> 23;
        return imm9 <= -128;
    }
    return false;
}

static bool has_added_redzone_spill(const uint32_t *orig, uint32_t norig, const uint32_t *out, uint32_t nout)
{
    for (uint32_t i = 0; i < nout; i++) {
        if (!is_redzone_spill_word(out[i]))
            continue;
        bool in_orig = false;
        for (uint32_t k = 0; k < norig; k++) {
            if (orig[k] == out[i]) {
                in_orig = true;
                break;
            }
        }
        if (!in_orig)
            return true;
    }
    return false;
}

static int cmp_kclone(const void *a, const void *b)
{
    const struct kclone *x = a, *y = b;
    return x->orig_va < y->orig_va ? -1 : x->orig_va > y->orig_va;
}

static uint64_t lookup_kclone(const struct kclone *clones, size_t nclones, uint64_t va)
{
    size_t lo = 0, hi = nclones;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (clones[mid].orig_va < va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (lo < nclones && clones[lo].orig_va == va) ? clones[lo].clone_va : 0;
}

struct kext_win_ctx {
    const uint32_t *inbuf;
    uint32_t *outbuf;
    uint64_t nw;
    uint64_t lo;
    const uint8_t *refbits;
    const uint8_t *protbits;
    const uint8_t *opt_done;
    const uint8_t *chk_head;
    const uint8_t *chk_body;
    uint8_t *inlined;
    struct khole *holes;
    size_t nholes;
    bool opt_mode;
};

static bool kw_is_code(void *ctx, uint64_t idx)
{
    const struct kext_win_ctx *w = ctx;
    return is_code(NULL, w->lo + 4 * idx);
}

static bool kw_is_blocked(void *ctx, uint64_t idx)
{
    const struct kext_win_ctx *w = ctx;
    return bit_get(w->inlined, idx) || bit_get(w->protbits, idx) || bit_get(w->opt_done, idx);
}

static bool kw_is_entered(void *ctx, uint64_t idx)
{
    return bit_get(((const struct kext_win_ctx *)ctx)->refbits, idx);
}

static bool kw_is_chk_head(void *ctx, uint64_t idx)
{
    return bit_get(((const struct kext_win_ctx *)ctx)->chk_head, idx);
}

static bool kw_is_chk_body(void *ctx, uint64_t idx)
{
    return bit_get(((const struct kext_win_ctx *)ctx)->chk_body, idx);
}

static uint32_t kw_word_at(void *ctx, uint64_t idx)
{
    return ((const struct kext_win_ctx *)ctx)->inbuf[idx];
}

static bool kw_is_absorb_nop(void *ctx, uint64_t idx)
{
    const struct kext_win_ctx *w = ctx;
    return is_kext_absorb_nop(w->inbuf[idx], w->opt_mode);
}

static int64_t kw_check_token(void *ctx, uint64_t head_idx)
{
    const struct kext_win_ctx *w = ctx;
    return find_hole_at(w->holes, w->nholes, head_idx + 1);
}

static bool find_kext_inline_window(struct kext_win_ctx *w, uint64_t sidx, uint32_t need, uint32_t max_win,
                                    bool allow_checks, uint64_t *win_lo_out, uint32_t *win_w_out,
                                    int64_t hole_out[A64X_STUB_MAX], int *nhole_out)
{
    const struct a64x_inline_win_ops ops = {
        .ctx = w,
        .limit = w->nw,
        .is_code = kw_is_code,
        .is_blocked = kw_is_blocked,
        .is_entered = kw_is_entered,
        .is_chk_head = kw_is_chk_head,
        .is_chk_body = kw_is_chk_body,
        .is_absorb_nop = kw_is_absorb_nop,
        .word_at = kw_word_at,
        .check_token = kw_check_token,
    };
    return a64x_find_inline_window(&ops, sidx, need, max_win, allow_checks, win_lo_out, win_w_out, hole_out, NULL,
                                   nhole_out);
}

struct kbb_unit {
    uint64_t idx;
    uint32_t len;
    uint32_t free_w;
    int64_t hole_idx;
    bool keep;
};

static bool kw_check_span_ok(struct kext_win_ctx *w, uint64_t head, uint32_t clen, bool allow_head_ref)
{
    for (uint32_t j = 0; j < clen; j++) {
        uint64_t idx = head + j;
        if (!kw_is_code(w, idx) || kw_is_blocked(w, idx))
            return false;
        if ((j > 0 || !allow_head_ref) && bit_get(w->refbits, idx))
            return false;
    }
    return true;
}

static bool emit_bb_word(uint64_t lo, uint64_t orig_idx, uint64_t dst_idx, uint32_t orig_w, uint32_t *out)
{
    uint32_t rw = rewrite_bb_word(orig_w);
    if ((rw & 0x9F000000u) == 0x90000000u && ((lo + 4 * orig_idx) & ~4095ull) != ((lo + 4 * dst_idx) & ~4095ull))
        return false;
    *out = rw;
    return true;
}

static bool try_kext_bb_compact(struct kext_win_ctx *w, uint64_t sidx, const uint32_t *seq, uint32_t nb)
{
    if (nb <= 1 || kw_is_blocked(w, sidx))
        return false;
    uint32_t extra = nb - 1u;
    struct kbb_unit left[KEXT_BB_SCAN], right[KEXT_BB_SCAN];
    int nl = 0, nr = 0;
    uint32_t lfree = 0, rfree = 0;
    uint64_t cur_i = sidx + 1;
    while (nr < (int)KEXT_BB_SCAN && cur_i < w->nw && rfree < extra) {
        if (bit_get(w->refbits, cur_i) || !kw_is_code(w, cur_i) || kw_is_blocked(w, cur_i))
            break;
        if (bit_get(w->chk_head, cur_i)) {
            uint32_t clen = chk_len_of(w->inbuf[cur_i]);
            int64_t hi = find_hole_at(w->holes, w->nholes, cur_i + 1);
            if (hi < 0 || cur_i + clen > w->nw || !kw_check_span_ok(w, cur_i, clen, false))
                break;
            right[nr++] = (struct kbb_unit){cur_i, clen, clen, hi, false};
            rfree += clen;
            cur_i += clen;
            continue;
        }
        if (bit_get(w->chk_body, cur_i))
            break;
        if (is_kext_absorb_nop(w->inbuf[cur_i], true)) {
            right[nr++] = (struct kbb_unit){cur_i, 1, 1, -1, false};
            rfree++;
            cur_i++;
            continue;
        }
        if (!is_bb_movable(w->inbuf[cur_i]))
            break;
        right[nr++] = (struct kbb_unit){cur_i, 1, 0, -1, true};
        cur_i++;
    }
    if (!bit_get(w->refbits, sidx)) {
        cur_i = sidx;
        while (nl < (int)KEXT_BB_SCAN && cur_i > 0 && lfree < extra) {
            uint64_t prev = cur_i - 1;
            if (!kw_is_code(w, prev) || kw_is_blocked(w, prev))
                break;
            if (bit_get(w->chk_body, prev)) {
                uint64_t head = 0;
                uint32_t clen = 0;
                if (prev >= 3 && bit_get(w->chk_head, prev - 3) && chk_len_of(w->inbuf[prev - 3]) == 4) {
                    head = prev - 3;
                    clen = 4;
                } else if (prev >= 5 && bit_get(w->chk_head, prev - 5) && chk_len_of(w->inbuf[prev - 5]) == 6) {
                    head = prev - 5;
                    clen = 6;
                } else {
                    break;
                }
                int64_t hi = find_hole_at(w->holes, w->nholes, head + 1);
                if (hi < 0 || !kw_check_span_ok(w, head, clen, true))
                    break;
                left[nl++] = (struct kbb_unit){head, clen, clen, hi, false};
                lfree += clen;
                cur_i = head;
                if (bit_get(w->refbits, head))
                    break;
                continue;
            }
            if (is_kext_absorb_nop(w->inbuf[prev], true)) {
                left[nl++] = (struct kbb_unit){prev, 1, 1, -1, false};
                lfree++;
                cur_i = prev;
                if (bit_get(w->refbits, prev))
                    break;
                continue;
            }
            if (!is_bb_movable(w->inbuf[prev]))
                break;
            left[nl++] = (struct kbb_unit){prev, 1, 0, -1, true};
            cur_i = prev;
            if (bit_get(w->refbits, prev))
                break;
        }
    }
    if (lfree + rfree < extra)
        return false;
    int best_li = -1, best_ri = -1;
    uint32_t best_chks = UINT32_MAX, best_span = UINT32_MAX;
    uint32_t lf = 0, ls = 0, lc = 0;
    for (int li = 0; li <= nl; li++) {
        if (li > 0) {
            lf += left[li - 1].free_w;
            ls += left[li - 1].len;
            lc += left[li - 1].hole_idx >= 0 ? 1u : 0u;
        }
        uint32_t rf = 0, rs = 0, rc = 0;
        for (int ri = 0; ri <= nr; ri++) {
            if (ri > 0) {
                rf += right[ri - 1].free_w;
                rs += right[ri - 1].len;
                rc += right[ri - 1].hole_idx >= 0 ? 1u : 0u;
            }
            if (lf + rf < extra)
                continue;
            uint32_t chks = lc + rc;
            uint32_t span = ls + 1u + rs;
            if (chks < best_chks || (chks == best_chks && span < best_span)) {
                best_chks = chks;
                best_span = span;
                best_li = li;
                best_ri = ri;
            }
        }
    }
    if (best_li < 0 || best_span > 256u)
        return false;
    uint64_t span_lo = best_li ? left[best_li - 1].idx : sidx;
    uint32_t emit[256];
    uint32_t pos = 0;
    for (int i = best_li - 1; i >= 0; i--) {
        if (left[i].keep && !emit_bb_word(w->lo, left[i].idx, span_lo + pos, w->inbuf[left[i].idx], &emit[pos]))
            return false;
        if (left[i].keep)
            pos++;
    }
    for (uint32_t m = 0; m < nb; m++)
        emit[pos++] = seq[m];
    for (int i = 0; i < best_ri; i++) {
        if (right[i].keep && !emit_bb_word(w->lo, right[i].idx, span_lo + pos, w->inbuf[right[i].idx], &emit[pos]))
            return false;
        if (right[i].keep)
            pos++;
    }
    if (pos > best_span || !is_kernel_ok_words(emit, pos))
        return false;
    while (pos < best_span)
        emit[pos++] = KEXT_NOP;
    for (int i = 0; i < best_li; i++)
        if (left[i].hole_idx >= 0)
            w->holes[left[i].hole_idx].used = 1;
    for (int i = 0; i < best_ri; i++)
        if (right[i].hole_idx >= 0)
            w->holes[right[i].hole_idx].used = 1;
    for (uint32_t m = 0; m < best_span; m++) {
        bit_set(w->inlined, span_lo + m);
        w->outbuf[span_lo + m] = emit[m];
    }
    return true;
}

static int kext_inline_seq(const struct ksite *s, uint32_t buf[A64X_STUB_MAX], uint32_t *max_win_out)
{
    if (a64x_class_is_lse((enum a64x_class)s->cls)) {
        if (max_win_out)
            *max_win_out = A64X_STUB_MAX;
        return a64x_inline_lse(s->w, s->dead, buf, A64X_STUB_MAX);
    }
    if (max_win_out)
        *max_win_out = 7u;
    return a64x_inline_tiny(s->w, s->dead, s->vdead, buf, A64X_STUB_MAX);
}

static void kext_mark_site_done(uint8_t *done, size_t si, uint8_t cls, struct a64x_stats *st)
{
    if (done)
        done[si] = 1;
    st->stubs[cls]++;
    if (st->left[cls])
        st->left[cls]--;
}

static int64_t find_near_hole(const struct khole *holes, size_t nholes, uint64_t near_idx, uint32_t need,
                              uint64_t max_words)
{
    size_t lo = 0, hi = nholes;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (holes[mid].idx < near_idx)
            lo = mid + 1;
        else
            hi = mid;
    }
    int64_t best = -1;
    uint64_t best_d = UINT64_MAX;
    for (int dir = 0; dir < 2; dir++) {
        int64_t i = dir == 0 ? (int64_t)lo - 1 : (int64_t)lo;
        while (i >= 0 && i < (int64_t)nholes) {
            uint64_t d = holes[i].idx >= near_idx ? holes[i].idx - near_idx : near_idx - holes[i].idx;
            if (d > max_words || d >= best_d)
                break;
            if (!holes[i].used && holes[i].size >= need) {
                best = i;
                best_d = d;
                break;
            }
            i += dir == 0 ? -1 : 1;
        }
    }
    return best;
}

static void fn_bounds(const struct job *j, uint64_t va, uint64_t lo, uint64_t hi, uint64_t *fstart, uint64_t *fend)
{
    uint64_t slo = lo, shi = hi;
    for (int i = 0; i < j->nr; i++) {
        if (va >= j->r[i][0] && va < j->r[i][0] + j->r[i][1]) {
            slo = j->r[i][0];
            shi = j->r[i][0] + j->r[i][1];
            break;
        }
    }
    if (j->nf == 0) {
        *fstart = 0;
        *fend = 0;
        return;
    }
    size_t l = 0, h = j->nf;
    while (l < h) {
        size_t m = (l + h) / 2;
        if (j->f[m] <= va)
            l = m + 1;
        else
            h = m;
    }
    if (l == 0 || j->f[l - 1] < slo || j->f[l - 1] > va) {
        *fstart = 0;
        *fend = 0;
        return;
    }
    *fstart = j->f[l - 1];
    *fend = (l < j->nf && j->f[l] <= shi) ? j->f[l] : shi;
}

static bool kext_append_stub(uint32_t *stubs, uint32_t cap, uint32_t *cursor, const uint32_t *st, int n)
{
    if (n <= 0 || *cursor + (uint32_t)n > cap)
        return false;
    memcpy(stubs + *cursor, st, (size_t)n * 4);
    *cursor += (uint32_t)n;
    return true;
}

struct kopt_stats {
    uint64_t inplace_fns;
    uint64_t clone_fns;
    uint64_t clone_words;
    uint64_t inlined_sites;
    uint64_t pac_deleted;
    uint64_t checks_deleted;
    uint64_t fp16_loops;
    uint64_t callers_redirected;
    uint64_t bb_inlined;
};

static bool va_in_kext_code(const struct job *j, uint64_t va, uint64_t *sec_hi_out)
{
    for (int i = 0; i < j->nr; i++) {
        if (va >= j->r[i][0] && va < j->r[i][0] + j->r[i][1]) {
            if (sec_hi_out)
                *sec_hi_out = j->r[i][0] + j->r[i][1];
            return true;
        }
    }
    return false;
}

static void apply_kext_a64opt(const struct job *j, uint64_t lo, uint64_t hi, uint64_t stubs_va, const uint32_t *inbuf,
                              uint32_t *outbuf, uint64_t island_words, const uint8_t *refbits,
                              const uint8_t *extrefbits, const uint8_t *protbits, const uint8_t *chk_body,
                              uint8_t *opt_done, struct khole *holes, size_t nholes, const struct ksite *sites,
                              size_t nsites, uint8_t *done, struct a64x_stats *st, uint32_t *stubs, uint32_t cap,
                              uint32_t *cursor, uint64_t opt_budget_words, uint64_t *clone_words_total,
                              struct kclone **clones_out, size_t *nclones_out, struct kopt_stats *ost)
{
    struct kclone *clones = NULL;
    size_t nclones = 0, capclones = 0;
    uint32_t *fn_words = malloc(KEXT_OPT_MAX_FN * sizeof(uint32_t));
    if (!fn_words)
        return;

    for (size_t fi = 0; fi < j->nf; fi++) {
        uint64_t fstart = j->f[fi];
        uint64_t sec_hi = 0;
        if (fstart < lo || fstart >= hi || !va_in_kext_code(j, fstart, &sec_hi))
            continue;
        uint64_t raw_end = (fi + 1 < j->nf && j->f[fi + 1] < sec_hi) ? j->f[fi + 1] : sec_hi;
        if (raw_end > hi)
            raw_end = hi;
        if (raw_end <= fstart + 4)
            continue;
        uint64_t max_w = (raw_end - fstart) / 4;
        if (max_w > KEXT_OPT_MAX_FN)
            continue;
        uint64_t x0 = (fstart - lo) / 4;
        uint32_t nwords = 0;
        while (nwords < max_w && x0 + nwords < island_words && is_code(NULL, fstart + 4ull * nwords)) {
            uint32_t w = inbuf[x0 + nwords];
            if (w == 0 || a64x_unallocated(w))
                break;
            nwords++;
        }
        uint32_t pad_words = nwords;
        while (nwords > 1 && inbuf[x0 + nwords - 1] == KEXT_NOP && !bit_get(refbits, x0 + nwords - 1) &&
               !bit_get(protbits, x0 + nwords - 1))
            nwords--;
        if (nwords < 2)
            continue;

        bool safe = true;
        for (uint32_t k = 0; k < nwords; k++) {
            if (bit_get(protbits, x0 + k) || (k > 0 && bit_get(extrefbits, x0 + k))) {
                safe = false;
                break;
            }
            uint32_t w = inbuf[x0 + k];
            if ((w & 0xFC000000u) == 0x14000000u) {
                uint64_t pc = fstart + 4ull * k;
                uint64_t tgt = pc + (uint64_t)((int64_t)((int32_t)(w << 6) >> 6) * 4);
                if (tgt >= stubs_va && tgt < stubs_va + 0x200000ull) {
                    safe = false;
                    break;
                }
            }
            uint32_t one = 0;
            fn_words[k] = a64x_rewrite1_kernel(w, &one) ? one : w;
        }
        if (!safe)
            continue;

        struct a64opt_fn_in in = {
            .words = fn_words,
            .nwords = nwords,
            .orig_va = fstart,
            .clone_va = fstart,
            .allow_calls = false,
            .enable_fp16_loop = true,
            .enable_cold_split = true,
        };
        struct a64opt_fn_out out;
        if (a64opt_optimize_fn(&in, &out) != A64OPT_OK)
            continue;
        if (!is_kernel_ok_words(out.words, out.nwords) ||
            has_added_redzone_spill(fn_words, nwords, out.words, out.nwords)) {
            a64opt_fn_out_free(&out);
            continue;
        }

        uint32_t slot_words = nwords;
        for (uint32_t k = nwords; k < pad_words; k++) {
            if (bit_get(protbits, x0 + k) || bit_get(refbits, x0 + k))
                break;
            slot_words = k + 1;
        }

        bool applied = false;
        if (out.nwords <= slot_words) {
            for (uint32_t k = 0; k < slot_words; k++)
                outbuf[x0 + k] = k < out.nwords ? out.words[k] : KEXT_NOP;
            nwords = slot_words;
            ost->inplace_fns++;
            applied = true;
        } else if ((out.stats.inlined_sites > 0 || out.stats.fp16_loops_lifted > 0) &&
                   *clone_words_total + out.nwords <= opt_budget_words && *cursor + out.nwords <= cap) {
            uint64_t clone_va = stubs_va + 4ull * (*cursor);
            uint32_t entry_br = a64x_branch(fstart, clone_va);
            a64opt_fn_out_free(&out);
            if (!entry_br)
                continue;
            in.clone_va = clone_va;
            if (a64opt_optimize_fn(&in, &out) != A64OPT_OK)
                continue;
            if (is_kernel_ok_words(out.words, out.nwords) &&
                !has_added_redzone_spill(fn_words, nwords, out.words, out.nwords) &&
                *clone_words_total + out.nwords <= opt_budget_words &&
                kext_append_stub(stubs, cap, cursor, out.words, (int)out.nwords)) {
                outbuf[x0] = entry_br;
                for (uint32_t k = 1; k < nwords; k++)
                    outbuf[x0 + k] = KEXT_NOP;
                *clone_words_total += out.nwords;
                ost->clone_fns++;
                ost->clone_words += out.nwords;
                if (nclones == capclones) {
                    capclones = capclones ? capclones * 2 : 64;
                    clones = realloc(clones, capclones * sizeof(*clones));
                }
                clones[nclones++] = (struct kclone){fstart, clone_va, out.nwords};
                applied = true;
            }
        }

        if (applied) {
            for (uint32_t k = 0; k < nwords; k++)
                bit_set(opt_done, x0 + k);
            for (size_t hi_i = 0; hi_i < nholes; hi_i++) {
                if (holes[hi_i].idx >= x0 && holes[hi_i].idx < x0 + nwords)
                    holes[hi_i].used = 1;
            }
            for (size_t si = 0; si < nsites; si++) {
                if (!done[si] && sites[si].idx >= x0 && sites[si].idx < x0 + nwords)
                    kext_mark_site_done(done, si, sites[si].cls, st);
            }
            ost->inlined_sites += out.stats.inlined_sites;
            ost->pac_deleted += out.stats.pac_nops_deleted + out.stats.pac_disc_deleted;
            ost->checks_deleted += out.stats.dead_checks_deleted;
            ost->fp16_loops += out.stats.fp16_loops_lifted;
        }
        a64opt_fn_out_free(&out);
    }

    if (nclones > 0) {
        if (nclones > 1)
            qsort(clones, nclones, sizeof(*clones), cmp_kclone);
        for (uint64_t k = 0; k < island_words; k++) {
            if (!is_code(NULL, lo + 4 * k) || bit_get(opt_done, k) || bit_get(chk_body, k) || bit_get(protbits, k))
                continue;
            uint32_t w = inbuf[k];
            if (outbuf[k] != w || (w & 0x7C000000u) != 0x14000000u)
                continue;
            uint64_t va = lo + 4 * k;
            uint64_t tgt = va + (uint64_t)((int64_t)((int32_t)(w << 6) >> 6) * 4);
            uint64_t cva = lookup_kclone(clones, nclones, tgt);
            if (!cva)
                continue;
            uint32_t nb = (w >> 31) ? enc_bl(va, cva) : a64x_branch(va, cva);
            if (!nb)
                continue;
            outbuf[k] = nb;
            ost->callers_redirected++;
        }
    }

    free(fn_words);
    *clones_out = clones;
    *nclones_out = nclones;
}

int a64x_cmd_kext(int argc, char **argv)
{
    bool opt_mode = false;
    uint64_t opt_budget_kb = 768;
    int argi = 1;
    while (argi < argc && argv[argi][0] == '-') {
        if (!strcmp(argv[argi], "--opt")) {
            opt_mode = true;
            argi++;
        } else if (!strcmp(argv[argi], "--no-opt")) {
            opt_mode = false;
            argi++;
        } else if (!strcmp(argv[argi], "--opt-budget-kb") && argi + 1 < argc) {
            opt_budget_kb = strtoull(argv[argi + 1], NULL, 0);
            argi += 2;
        } else {
            fprintf(stderr,
                    "usage: a64kext [--opt] [--opt-budget-kb N] BLOB BLOB_VA JOBS STUBS_VA OUT_BLOB OUT_STUBS\n");
            return 2;
        }
    }
    if (argc - argi != 6) {
        fprintf(stderr, "usage: a64kext [--opt] [--opt-budget-kb N] BLOB BLOB_VA JOBS STUBS_VA OUT_BLOB OUT_STUBS\n");
        return 2;
    }
    size_t n;
    uint8_t *blob = slurp(argv[argi], &n);
    uint64_t base = strtoull(argv[argi + 1], NULL, 0), stubs_va = strtoull(argv[argi + 3], NULL, 0);
    uint8_t *orig = malloc(n);
    memcpy(orig, blob, n);
    FILE *jf = fopen(argv[argi + 2], "r");
    if (!jf) {
        perror(argv[argi + 2]);
        free(orig);
        free(blob);
        return 1;
    }
    uint32_t cap = 1u << 22, *stubs = calloc(cap, 4), cursor = 0;
    uint64_t opt_budget_words = (opt_budget_kb * 1024ULL) / 4ULL;
    uint64_t clone_words_total = 0;
    void *walk_buf = malloc(A64X_WALK_BYTES(65536));
    struct a64x_walk walk = a64x_walk_in(walk_buf, 65536);
    char line[512];
    struct job j;
    memset(&j, 0, sizeof(j));
    while (fgets(line, sizeof(line), jf)) {
        if (line[0] == 'K') {
            free(j.f);
            free(j.t);
            free(j.p);
            memset(&j, 0, sizeof(j));
            sscanf(line + 2, "%159s", j.id);
            continue;
        }
        if (line[0] == 'R') {
            sscanf(line + 2, "%" SCNx64 " %" SCNx64, &j.r[j.nr][0], &j.r[j.nr][1]);
            j.nr++;
            continue;
        }
        if (line[0] == 'F' || line[0] == 'T' || line[0] == 'P') {
            uint64_t val = 0;
            sscanf(line + 2, "%" SCNx64, &val);
            if (line[0] == 'F')
                u64_push(&j.f, &j.nf, &j.capf, 1024, val);
            else if (line[0] == 'T')
                u64_push(&j.t, &j.nt, &j.capt, 256, val);
            else
                u64_push(&j.p, &j.np, &j.capp, 64, val);
            continue;
        }
        if (line[0] != 'E')
            continue;
        cur = &j;
        if (j.nf > 1) {
            qsort(j.f, j.nf, sizeof(uint64_t), cmp_u64);
            size_t u = 1;
            for (size_t k = 1; k < j.nf; k++)
                if (j.f[k] != j.f[u - 1])
                    j.f[u++] = j.f[k];
            j.nf = u;
        }
        uint64_t lo = UINT64_MAX, hi = 0;
        for (int i = 0; i < j.nr; i++) {
            if (j.r[i][0] < lo)
                lo = j.r[i][0];
            if (j.r[i][0] + j.r[i][1] > hi)
                hi = j.r[i][0] + j.r[i][1];
        }
        lo &= ~4095ull;
        hi = (hi + 4095) & ~4095ull;
        struct a64x_code_map cm = {NULL, is_code, A64X_MAP_KERNEL, NULL};
        island_lo = lo;
        island_words = (hi - lo) / 4;
        uint8_t *fsb = calloc(island_words / 8 + 1, 1);
        uint8_t *protbits = calloc(island_words / 8 + 1, 1);
        uint8_t *extrefbits = calloc(island_words / 8 + 1, 1);
        uint8_t *opt_done = calloc(island_words / 8 + 1, 1);
        island = NULL;
        uint8_t *isl = calloc(island_words / 8 + 1, 1);
        for (size_t k = 0; k < j.nf; k++)
            if (j.f[k] >= lo && j.f[k] < hi) {
                bit_set(fsb, (j.f[k] - lo) / 4);
                bit_set(extrefbits, (j.f[k] - lo) / 4);
            }
        for (size_t k = 0; k < j.nt; k++)
            if (j.t[k] >= lo && j.t[k] < hi)
                bit_set(extrefbits, (j.t[k] - lo) / 4);
        for (size_t k = 0; k < j.np; k++)
            if (j.p[k] >= lo && j.p[k] < hi)
                bit_set(protbits, (j.p[k] - lo) / 4);
        for (int i = 0; i < j.nr; i++) {
            uint64_t rlo = j.r[i][0], rhi = rlo + j.r[i][1];
            for (uint64_t va = rlo; va + 4 <= rhi; va += 4) {
                if (va < base || va - base + 4 > n)
                    continue;
                uint32_t insn;
                memcpy(&insn, orig + (va - base), 4);
                if (insn == 0xD503245Fu || insn == 0xD503249Fu || insn == 0xD50324DFu)
                    bit_set(fsb, (va - lo) / 4);
                if (insn == 0xD503245Fu || insn == 0xD50324DFu)
                    bit_set(extrefbits, (va - lo) / 4);
            }
        }
        uint32_t *inbuf = calloc(island_words + 1, 4);
        uint32_t *outbuf = calloc(island_words + 1, 4);
        for (uint64_t va = lo; va < hi; va += 4096) {
            if (va >= base && va - base < n) {
                size_t take = (va - base) + 4096 <= n ? 4096 : n - (va - base);
                memcpy(inbuf + (va - lo) / 4, orig + (va - base), take);
            }
        }
        struct a64x_islands is = {isl, fsb, 0, 0, false, false, 0, 0, 0, 0};
        for (uint64_t va = lo; va < hi; va += 4096)
            a64x_islands_page(&is, inbuf + (va - lo) / 4, 1024, (va - lo) / 4, va, &cm);
        a64x_islands_end(&is, island_words);
        island = isl;

        uint8_t *refbits = calloc(island_words / 8 + 1, 1);
        memcpy(refbits, fsb, island_words / 8 + 1);
        for (size_t k = 0; k < j.nt; k++)
            if (j.t[k] >= lo && j.t[k] < hi)
                bit_set(refbits, (j.t[k] - lo) / 4);
        for (uint64_t k = 0; k < island_words; k++) {
            if (!is_code(NULL, lo + 4 * k))
                continue;
            uint64_t first_skip = 0;
            if (inbuf[k] == 0xD61F0200u && k >= 8) {
                uint64_t table, jbase, count;
                if (a64x_jump_table(&inbuf[k - 8], lo + 4 * k, &table, &jbase, &count)) {
                    for (uint64_t ti = 0; ti < count; ti++) {
                        uint64_t ea = table + 4 * ti;
                        if (ea < base || ea - base + 4 > n)
                            break;
                        int32_t rel;
                        memcpy(&rel, orig + (ea - base), 4);
                        uint64_t dst = jbase + (uint64_t)(int64_t)rel;
                        if (dst >= lo && dst < hi) {
                            bit_set(refbits, (dst - lo) / 4);
                            bit_set(extrefbits, (dst - lo) / 4);
                        }
                    }
                }
            }
            if (dead_check_skip_ok(inbuf, island_words, k, lo, &first_skip))
                continue;
            uint64_t to[1];
            if (a64x_code_refs(inbuf, (uint32_t)island_words, (uint32_t)k, lo, to) && to[0] >= lo && to[0] < hi) {
                uint64_t dst_idx = (to[0] - lo) / 4;
                bit_set(refbits, dst_idx);
                if (is_direct_noncall_branch(inbuf[k])) {
                    uint64_t s_lo = 0, s_hi = 0;
                    fn_bounds(&j, lo + 4 * k, lo, hi, &s_lo, &s_hi);
                    if (!s_lo || to[0] < s_lo || to[0] >= s_hi)
                        bit_set(extrefbits, dst_idx);
                } else {
                    bit_set(extrefbits, dst_idx);
                }
            }
        }
        for (uint64_t k = 0; k < island_words; k++) {
            uint64_t first_skip = 0;
            if (!dead_check_skip_ok(inbuf, island_words, k, lo, &first_skip))
                continue;
            bool entered = false;
            for (uint64_t q = first_skip + 1; q <= k + 1 && !entered; q++)
                entered = bit_get(refbits, q);
            if (entered && k + 2 < island_words)
                bit_set(refbits, k + 2);
            bool ext_entered = false;
            for (uint64_t q = first_skip + 1; q <= k + 1 && !ext_entered; q++)
                ext_entered = bit_get(extrefbits, q);
            if (ext_entered && k + 2 < island_words)
                bit_set(extrefbits, k + 2);
        }

        struct a64x_stats st;
        memset(&st, 0, sizeof(st));
        uint8_t *chk_head = calloc(island_words / 8 + 1, 1);
        uint8_t *chk_body = calloc(island_words / 8 + 1, 1);
        uint8_t *inlined = calloc(island_words / 8 + 1, 1);
        struct khole *holes = NULL;
        size_t nholes = 0, capholes = 0;

        for (uint64_t pg = 0; pg < island_words; pg += 1024) {
            uint32_t chk_tmp[1024];
            a64x_translate_page(inbuf + pg, outbuf + pg, 1024, lo + 4 * pg, &cm, NULL, 0, &st);
            memcpy(chk_tmp, inbuf + pg, sizeof(chk_tmp));
            a64x_dead_checks(inbuf + pg, chk_tmp, 1024, lo + 4 * pg, &cm, NULL, NULL);
            for (uint32_t q = 0; q < 1024; q++) {
                if (chk_tmp[q] == inbuf[pg + q] || (chk_tmp[q] != 0x14000004u && chk_tmp[q] != 0x14000006u))
                    continue;
                uint32_t clen = chk_tmp[q] & 0xFu;
                uint64_t hx = pg + q;
                bool entered = false;
                for (uint32_t m = 0; m < clen && !entered; m++) {
                    if (bit_get(protbits, hx + m))
                        entered = true;
                    if (m > 0 && bit_get(refbits, hx + m))
                        entered = true;
                }
                if (entered)
                    continue;
                outbuf[hx] = chk_tmp[q];
                bit_set(chk_head, hx);
                for (uint32_t m = 0; m < clen; m++)
                    bit_set(chk_body, hx + m);
                if (nholes == capholes) {
                    capholes = capholes ? capholes * 2 : 256;
                    holes = realloc(holes, capholes * sizeof(*holes));
                }
                holes[nholes++] = (struct khole){hx + 1, (uint8_t)(clen - 1), 0};
            }
        }

        struct ksite *sites = NULL;
        size_t nsites = 0, capsites = 0;
        uint32_t cand = (1u << 16) | (1u << 17) | (1u << 30) | (0x7Fu << 9) | 0x1FFu | (0x3FFu << 19);
        for (uint64_t k = 0; k < island_words; k++) {
            uint64_t va = lo + 4 * k;
            if (!is_code(NULL, va))
                continue;
            uint32_t w = inbuf[k];
            enum a64x_class c = a64x_classify(w);
            if (!a64x_needs_stub(c, w))
                continue;
            uint64_t fstart = 0, fend = 0;
            fn_bounds(&j, va, lo, hi, &fstart, &fend);
            uint32_t lr = 0, vd = 0;
            if (fstart && fend > fstart && fend <= hi && fend - fstart <= 4u * 65536) {
                uint64_t fi = (fstart - lo) / 4;
                int fn = (int)((fend - fstart) / 4);
                int at = (int)(k - fi);
                lr = a64x_dead_regs_flow_fn(inbuf + fi, fn, at, cand, KEXT_WIDE, &walk);
                if (a64x_class_uses_vtemps(c))
                    vd = a64x_dead_vregs_flow(inbuf + fi, fn, at, 0xFFFFFFFFu, KEXT_WIDE, true, &walk);
            } else {
                uint64_t avail = island_words - k;
                int wn = (int)(avail < 16384 ? avail : 16384);
                lr = a64x_dead_regs_flow(inbuf + k, wn, 0, cand, KEXT_WIDE, &walk);
                if (a64x_class_uses_vtemps(c))
                    vd = a64x_dead_vregs_flow(inbuf + k, wn, 0, 0xFFFFFFFFu, KEXT_WIDE, false, &walk);
            }
            if (nsites == capsites) {
                capsites = capsites ? capsites * 2 : 512;
                sites = realloc(sites, capsites * sizeof(*sites));
            }
            sites[nsites++] =
                (struct ksite){k,  w,          lr & ~(1u << 30),
                               vd, (uint8_t)c, (uint8_t)(((lr >> 30) & 1) && !(a64x_stub_gprs(w) & (1u << 30)))};
        }

        uint8_t *done = calloc(nsites + 1, 1);
        uint32_t first = cursor;
        struct kclone *clones = NULL;
        size_t nclones = 0;
        struct kopt_stats ost;
        memset(&ost, 0, sizeof(ost));

        if (opt_mode) {
            apply_kext_a64opt(&j, lo, hi, stubs_va, inbuf, outbuf, island_words, refbits, extrefbits, protbits,
                              chk_body, opt_done, holes, nholes, sites, nsites, done, &st, stubs, cap, &cursor,
                              opt_budget_words, &clone_words_total, &clones, &nclones, &ost);
        }

        struct kext_win_ctx kw = {inbuf,    outbuf,   island_words, lo,    refbits, protbits, opt_done,
                                  chk_head, chk_body, inlined,      holes, nholes,  opt_mode};

        for (int allow_chk = 0; allow_chk < 2; allow_chk++) {
            for (size_t si = 0; si < nsites; si++) {
                if (done[si])
                    continue;
                const struct ksite *s = &sites[si];
                uint32_t buf[A64X_STUB_MAX], max_win = 0;
                int nb = kext_inline_seq(s, buf, &max_win);
                if (nb <= 0 || nb > A64X_STUB_MAX)
                    continue;
                uint64_t win_lo = 0;
                uint32_t win_w = 0;
                int64_t hlist[A64X_STUB_MAX];
                int nh = 0;
                if (!find_kext_inline_window(&kw, s->idx, (uint32_t)nb, max_win, allow_chk != 0, &win_lo, &win_w, hlist,
                                             &nh))
                    continue;
                for (int h = 0; h < nh; h++)
                    holes[hlist[h]].used = 1;
                for (uint32_t m = 0; m < win_w; m++) {
                    bit_set(inlined, win_lo + m);
                    outbuf[win_lo + m] = m < (uint32_t)nb ? buf[m] : KEXT_NOP;
                }
                kext_mark_site_done(done, si, s->cls, &st);
            }
        }

        if (opt_mode) {
            for (size_t si = 0; si < nsites; si++) {
                if (done[si])
                    continue;
                const struct ksite *s = &sites[si];
                uint32_t buf[A64X_STUB_MAX];
                int nb = kext_inline_seq(s, buf, NULL);
                if (nb <= 0 || nb > A64X_STUB_MAX)
                    continue;
                if (!try_kext_bb_compact(&kw, s->idx, buf, (uint32_t)nb))
                    continue;
                ost.bb_inlined++;
                kext_mark_site_done(done, si, s->cls, &st);
            }
        }

        for (int allow_chk = 0; allow_chk < 2; allow_chk++) {
            for (size_t si = 0; si < nsites; si++) {
                if (done[si] || (enum a64x_class)sites[si].cls != A64X_LSE_CAS)
                    continue;
                const struct ksite *s = &sites[si];
                int fln = 0;
                int fn = a64x_inline_cas_split(s->w, s->dead, lo + 4 * s->idx, lo + 4 * s->idx + 0x100,
                                               lo + 4 * s->idx + 0x100, NULL, 8, NULL, 8, &fln);
                if (fn <= 0 || fln <= 0)
                    continue;
                uint64_t win_lo = 0;
                uint32_t win_w = 0;
                int64_t hlist[A64X_STUB_MAX];
                int nh = 0;
                if (!find_kext_inline_window(&kw, s->idx, (uint32_t)fn, A64X_STUB_MAX, allow_chk != 0, &win_lo, &win_w,
                                             hlist, &nh))
                    continue;
                for (int h = 0; h < nh; h++)
                    holes[hlist[h]].used = 1;
                uint64_t wlo_va = lo + 4 * win_lo, whi_va = lo + 4 * (win_lo + win_w);
                uint32_t fast[8], fail[8];
                int64_t fhole = find_near_hole(holes, nholes, win_lo, (uint32_t)fln, 240u << 10);
                bool placed = false;
                if (fhole >= 0) {
                    uint64_t fail_va = lo + 4 * holes[fhole].idx;
                    if (a64x_inline_cas_split(s->w, s->dead, wlo_va, whi_va, fail_va, fast, 8, fail, 8, &fln) > 0) {
                        holes[fhole].used = 1;
                        for (int m = 0; m < fln; m++)
                            outbuf[holes[fhole].idx + (uint64_t)m] = fail[m];
                        placed = true;
                    }
                }
                if (!placed) {
                    uint64_t fail_va = stubs_va + 4ull * cursor;
                    if (a64x_inline_cas_split(s->w, s->dead, wlo_va, whi_va, fail_va, fast, 8, fail, 8, &fln) > 0 &&
                        kext_append_stub(stubs, cap, &cursor, fail, fln))
                        placed = true;
                }
                if (!placed) {
                    for (int h = 0; h < nh; h++)
                        holes[hlist[h]].used = 0;
                    continue;
                }
                for (uint32_t m = 0; m < win_w; m++) {
                    bit_set(inlined, win_lo + m);
                    outbuf[win_lo + m] = m < (uint32_t)fn ? fast[m] : KEXT_NOP;
                }
                kext_mark_site_done(done, si, s->cls, &st);
            }
        }

        for (size_t i = 0; i < nholes; i++) {
            if (holes[i].used || (holes[i].size != 3 && holes[i].size != 5))
                continue;
            uint64_t hx = holes[i].idx - 1;
            uint64_t tx = holes[i].idx + holes[i].size;
            if (tx >= island_words || !is_code(NULL, lo + 4 * tx) || bit_get(refbits, tx) || bit_get(inlined, tx) ||
                bit_get(chk_head, tx) || bit_get(chk_body, tx) || bit_get(opt_done, hx) || bit_get(opt_done, tx) ||
                bit_get(protbits, hx) || bit_get(protbits, tx))
                continue;
            uint32_t hoisted = 0;
            if (!a64x_hoist_terminator(inbuf[hx], inbuf[tx], lo + 4 * tx, lo + 4 * hx, &hoisted))
                continue;
            outbuf[hx] = hoisted;
            outbuf[tx] = KEXT_NOP;
            holes[i].size++;
        }

        struct kshared **shtab = calloc(KEXT_SH_BUCKS, sizeof(*shtab));
        for (size_t si = 0; si < nsites; si++) {
            if (done[si])
                continue;
            const struct ksite *s = &sites[si];
            uint64_t va = lo + 4 * s->idx;
            bool ok = false;
            if (s->lr_dead && (enum a64x_class)s->cls != A64X_PAC_LDRA) {
                const uint32_t sh_flags = A64X_STUB_SHARED | A64X_STUB_NO_REDZONE;
                uint8_t gvar = a64x_shared_gvar_ex(s->w, s->dead, sh_flags);
                uint32_t sh_dead = a64x_shared_dead_mask(gvar);
                bool prefer_local = false;
                if (a64x_class_is_lse((enum a64x_class)s->cls) && (s->dead & ~sh_dead)) {
                    uint32_t st_sh[A64X_STUB_MAX], st_loc[A64X_STUB_MAX];
                    int n_sh = a64x_stub_ex(s->w, va, va + 8, sh_dead, 0, sh_flags, st_sh, A64X_STUB_MAX);
                    int n_loc = a64x_stub_ex(s->w, va, va + 8, s->dead, 0, A64X_STUB_NO_REDZONE, st_loc, A64X_STUB_MAX);
                    if (n_sh > 0 && a64x_stub_spills(st_sh, n_sh) && n_loc > 0 && !a64x_stub_spills(st_loc, n_loc))
                        prefer_local = true;
                }
                if (!prefer_local) {
                    uint32_t vt =
                        a64x_class_uses_vtemps((enum a64x_class)s->cls) ? a64x_vtemps_of_ex(s->w, sh_flags) : 0;
                    bool vfree = vt && (s->vdead & vt) == vt;
                    uint8_t var = (uint8_t)(gvar | (vfree ? 2 : 0));
                    uint32_t key = (s->w * 2654435761u ^ var) & (KEXT_SH_BUCKS - 1);
                    uint64_t sva = 0;
                    for (struct kshared *e = shtab[key]; e; e = e->next) {
                        if (e->w == s->w && e->var == var && enc_bl(va, e->va)) {
                            sva = e->va;
                            break;
                        }
                    }
                    if (!sva) {
                        uint32_t sbuf[A64X_STUB_MAX];
                        uint64_t cand_va = stubs_va + 4ull * cursor;
                        int sn = a64x_stub_ex(s->w, va, cand_va, sh_dead, vfree ? 0xFFFF0000u : 0,
                                              A64X_STUB_SHARED | A64X_STUB_NO_REDZONE, sbuf, A64X_STUB_MAX);
                        if (sn > 0 && sn <= A64X_STUB_MAX && enc_bl(va, cand_va) &&
                            kext_append_stub(stubs, cap, &cursor, sbuf, sn)) {
                            sva = cand_va;
                            struct kshared *e = malloc(sizeof(*e));
                            *e = (struct kshared){s->w, var, sva, shtab[key]};
                            shtab[key] = e;
                        }
                    }
                    if (sva) {
                        outbuf[s->idx] = enc_bl(va, sva);
                        ok = true;
                    }
                }
            }
            if (!ok) {
                uint32_t sbuf[A64X_STUB_MAX];
                int sn = a64x_stub_ex(s->w, va, va + 8, s->dead, s->vdead, A64X_STUB_NO_REDZONE, sbuf, A64X_STUB_MAX);
                if (sn > 0 && sn <= A64X_STUB_MAX) {
                    int64_t h = sn <= 6 ? find_near_hole(holes, nholes, s->idx, (uint32_t)sn, 4096) : -1;
                    if (h >= 0) {
                        uint64_t hva = lo + 4 * holes[h].idx;
                        uint32_t br = a64x_branch(va, hva);
                        if (br && a64x_stub_ex(s->w, va, hva, s->dead, s->vdead, A64X_STUB_NO_REDZONE, sbuf,
                                               A64X_STUB_MAX) == sn) {
                            holes[h].used = 1;
                            for (int m = 0; m < sn; m++)
                                outbuf[holes[h].idx + (uint64_t)m] = sbuf[m];
                            outbuf[s->idx] = br;
                            ok = true;
                        }
                    }
                    if (!ok) {
                        uint64_t sva = stubs_va + 4ull * cursor;
                        uint32_t br = a64x_branch(va, sva);
                        if (br &&
                            a64x_stub_ex(s->w, va, sva, s->dead, s->vdead, A64X_STUB_NO_REDZONE, sbuf, A64X_STUB_MAX) ==
                                sn &&
                            kext_append_stub(stubs, cap, &cursor, sbuf, sn)) {
                            outbuf[s->idx] = br;
                            ok = true;
                        }
                    }
                }
            }
            if (ok)
                kext_mark_site_done(NULL, si, s->cls, &st);
        }
        for (uint32_t bi = 0; bi < KEXT_SH_BUCKS; bi++) {
            struct kshared *e = shtab[bi];
            while (e) {
                struct kshared *nx = e->next;
                free(e);
                e = nx;
            }
        }
        free(shtab);

        uint64_t words = 0, changed = 0;
        for (uint64_t k = 0; k < island_words; k++) {
            uint64_t va = lo + 4 * k;
            if (va < base || va - base + 4 > n)
                continue;
            bool mine = false;
            for (int i = 0; i < j.nr; i++)
                if (va >= j.r[i][0] && va < j.r[i][0] + j.r[i][1])
                    mine = true;
            if (!mine)
                continue;
            words++;
            if (inbuf[k] != outbuf[k]) {
                changed++;
                memcpy(blob + (va - base), &outbuf[k], 4);
            }
        }
        for (uint64_t w = 0; w < island_words; w++) {
            if (!bit_get(isl, w))
                continue;
            uint64_t e = w;
            while (e + 1 < island_words && bit_get(isl, e + 1))
                e++;
            printf("I %" PRIx64 " %" PRIu64 "\n", lo + 4 * w, e - w + 1);
            w = e;
        }
        if (opt_mode) {
            for (size_t ci = 0; ci < nclones; ci++)
                printf("C %" PRIx64 " %u\n", clones[ci].clone_va, clones[ci].nwords);
            printf("O %s %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                   " %" PRIu64 "\n",
                   j.id, ost.inplace_fns, ost.clone_fns, ost.clone_words, ost.inlined_sites, ost.pac_deleted,
                   ost.checks_deleted, ost.fp16_loops, ost.callers_redirected, ost.bb_inlined);
        }
        printf("S %s %" PRIu64 " %" PRIu64 " %u %u islands=%" PRIu64, j.id, words, changed, first, cursor, is.words);
        for (int c = 1; c < A64X_NCLASSES; c++)
            if (st.rewrite1[c] || st.stubs[c] || st.left[c])
                printf(" %s=%" PRIu64 "/%" PRIu64 "/%" PRIu64, a64x_class_name(c), st.rewrite1[c], st.stubs[c],
                       st.left[c]);
        printf("\n");

        free(clones);
        free(done);
        free(sites);
        free(holes);
        free(inlined);
        free(chk_body);
        free(chk_head);
        free(refbits);
        free(opt_done);
        free(extrefbits);
        free(protbits);
        free(outbuf);
        free(inbuf);
        free(fsb);
        free(isl);
        island = NULL;
        free(j.f);
        free(j.t);
        free(j.p);
        j.f = j.t = j.p = NULL;
    }
    free(j.f);
    free(j.t);
    free(j.p);
    free(walk_buf);
    fclose(jf);
    FILE *o = fopen(argv[argi + 4], "wb");
    fwrite(blob, 1, n, o);
    fclose(o);
    o = fopen(argv[argi + 5], "wb");
    fwrite(stubs, 4, cursor, o);
    fclose(o);
    free(stubs);
    free(orig);
    free(blob);
    return 0;
}
