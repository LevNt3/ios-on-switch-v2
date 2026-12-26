#include "stub_split.h"

#include "../a64x/a64x.h"
#include "macho_util.h"

#include <stdbool.h>

int64_t a64x_branch_offset(uint32_t w, bool *is)
{
    *is = true;
    if ((w & 0x7C000000u) == 0x14000000u)
        return (int64_t)(int32_t)((w & 0x3FFFFFFu) << 6) >> 4;
    if ((w & 0x7E000000u) == 0x34000000u)
        return (int64_t)(int32_t)(((w >> 5) & 0x7FFFFu) << 13) >> 11;
    if ((w & 0xFF000010u) == 0x54000000u)
        return (int64_t)(int32_t)(((w >> 5) & 0x7FFFFu) << 13) >> 11;
    if ((w & 0x7E000000u) == 0x36000000u)
        return (int64_t)(int32_t)(((w >> 5) & 0x3FFFu) << 18) >> 16;
    *is = false;
    return 0;
}

static uint32_t with_offset(uint32_t w, int64_t off, bool *ok)
{
    *ok = true;
    if ((w & 0x7C000000u) == 0x14000000u) {
        if (off < -(1LL << 27) || off >= (1LL << 27)) {
            *ok = false;
            return 0;
        }
        return (w & 0xFC000000u) | (uint32_t)((off >> 2) & 0x3FFFFFF);
    }
    if ((w & 0x7E000000u) == 0x34000000u || (w & 0xFF000010u) == 0x54000000u) {
        if (off < -(1LL << 20) || off >= (1LL << 20)) {
            *ok = false;
            return 0;
        }
        return (w & 0xFF00001Fu) | (uint32_t)(((off >> 2) & 0x7FFFF) << 5);
    }
    if ((w & 0x7E000000u) == 0x36000000u) {
        if (off < -(1LL << 15) || off >= (1LL << 15)) {
            *ok = false;
            return 0;
        }
        return (w & 0xFFF8001Fu) | (uint32_t)(((off >> 2) & 0x3FFF) << 5);
    }
    *ok = false;
    return 0;
}

int a64x_stub_split(const uint32_t *st, int n, uint64_t laid, const uint64_t *addr, const uint64_t *links, int nlinks,
                    struct a64x_placed *out)
{
    int nout = 0, li = 0;
    for (int j = 0; j < n; j++) {
        bool is_branch, ok = true;
        int64_t off = a64x_branch_offset(st[j], &is_branch);
        uint32_t w = st[j];
        if (is_branch) {
            uint64_t target = laid + 4 * (uint64_t)j + (uint64_t)off;
            if (target >= laid && target < laid + 4 * (uint64_t)n)
                target = addr[(target - laid) / 4];
            w = with_offset(st[j], (int64_t)(target - addr[j]), &ok);
        }
        if (!ok)
            return -1;
        out[nout++] = (struct a64x_placed){addr[j], w};
        if (li < nlinks && j + 1 < n && addr[j + 1] != addr[j] + 4) {
            uint32_t b = a64x_branch(links[li], addr[j + 1]);
            if (!b)
                return -1;
            out[nout++] = (struct a64x_placed){links[li], b};
            li++;
        }
    }
    return nout;
}

static bool acquire_release(uint32_t w)
{
    switch (a64x_classify(w)) {
    case A64X_LSE_LDOP:
    case A64X_LSE_SWP:
        return ((w >> 22) & 3) == 3;
    case A64X_LSE_CAS:
    case A64X_LSE_CASP:
        return ((w >> 22) & 1) && ((w >> 15) & 1);
    default:
        return false;
    }
}

static bool store_exclusive(uint32_t w)
{
    return (w & 0x3FE07C00u) == 0x08007C00u || (w & 0xBFE00000u) == 0x88200000u;
}

static bool store_release_exclusive(uint32_t w)
{
    return (w & 0x3FE08000u) == 0x08008000u || (w & 0xBFE08000u) == 0x88208000u;
}

/* DMB or DSB over the outer-shareable, inner-shareable or full system domain, loads and stores */
static bool full_barrier(uint32_t w)
{
    uint32_t crm = (w >> 8) & 0xF;
    return (w & 0xFFFFF0DFu) == 0xD503309Fu && (crm == 0x3 || crm == 0xB || crm == 0xF);
}

bool a64x_inline_is_ldxr(uint32_t w)
{
    return (w & 0x3FFF7C00u) == 0x085F7C00u || (w & 0xBFFF0000u) == 0x887F0000u;
}

bool a64x_inline_is_start(uint32_t w)
{
    return a64x_inline_is_ldxr(w) || (w & 0xFFFFFFE0u) == 0xD53B4200u;
}

static bool follow_cold_fail(uint64_t start, uint64_t win_hi,
                             bool (*freed_word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx)
{
    uint64_t pc = start;
    for (int step = 0; step < 8; step++) {
        uint32_t x;
        if (!freed_word_at(ctx, pc, &x))
            return false;
        if (a64x_class_is_baseline(a64x_classify(x)))
            return false;
        if ((x & 0xFE000000u) == 0xD6000000u || (x & 0xFC000000u) == 0x94000000u)
            return false;
        bool isb;
        int64_t off = a64x_branch_offset(x, &isb);
        if (!isb) {
            pc += 4;
            continue;
        }
        if ((x & 0xFC000000u) != 0x14000000u)
            return false;
        return pc + (uint64_t)off == win_hi;
    }
    return false;
}

bool a64x_inline_follow_ext(uint64_t win_lo, uint64_t win_hi,
                            bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w),
                            bool (*freed_word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx)
{
    if (win_hi <= win_lo || (win_hi - win_lo) % 4 || (win_hi - win_lo) / 4 > A64X_STUB_MAX)
        return false;
    uint64_t work[64], seen[A64X_STUB_MAX];
    int nw = 0, ns = 0;
    bool saw_ldxr = false, saw_stxr = false, saw_exit = false;
    work[nw++] = win_lo;
    while (nw) {
        uint64_t pc = work[--nw];
        for (;;) {
            if (pc == win_hi) {
                saw_exit = true;
                break;
            }
            if (pc < win_lo || pc > win_hi)
                return false;
            bool dup = false;
            for (int i = 0; i < ns && !dup; i++)
                dup = seen[i] == pc;
            if (dup)
                break;
            if (ns == A64X_STUB_MAX)
                return false;
            seen[ns++] = pc;
            uint32_t x;
            if (!word_at(ctx, pc, &x))
                return false;
            if (a64x_class_is_baseline(a64x_classify(x)))
                return false;
            if ((x & 0xFE000000u) == 0xD6000000u || (x & 0xFC000000u) == 0x94000000u)
                return false;
            saw_ldxr |= a64x_inline_is_ldxr(x);
            saw_stxr |= store_exclusive(x);
            bool isb;
            int64_t off = a64x_branch_offset(x, &isb);
            if (!isb) {
                pc += 4;
                continue;
            }
            uint64_t t = pc + (uint64_t)off;
            bool uncond = (x & 0xFC000000u) == 0x14000000u || (x & 0xFF00000Fu) == 0x5400000Eu;
            if (t < win_lo || t > win_hi) {
                if (uncond || !freed_word_at || !follow_cold_fail(t, win_hi, freed_word_at, ctx))
                    return false;
                pc += 4;
                continue;
            }
            if (!uncond) {
                if (nw == 64)
                    return false;
                work[nw++] = pc + 4;
            }
            pc = t;
        }
    }
    return saw_ldxr && saw_stxr && saw_exit;
}

bool a64x_inline_tiny_follow(uint64_t win_lo, uint64_t win_hi, int body_len,
                             bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx)
{
    if (body_len < 2 || body_len > 3 || win_hi <= win_lo || (win_hi - win_lo) % 4)
        return false;
    uint64_t nw = (win_hi - win_lo) / 4;
    if (nw < (uint64_t)body_len || nw > 7)
        return false;
    for (uint64_t i = 0; i < nw; i++) {
        uint32_t x;
        if (!word_at(ctx, win_lo + 4 * i, &x))
            return false;
        if (i >= (uint64_t)body_len) {
            if (x != 0xD503201Fu)
                return false;
            continue;
        }
        if (a64x_class_is_baseline(a64x_classify(x)) || a64x_unallocated(x) || !(x >> 16))
            return false;
        bool isb;
        (void)a64x_branch_offset(x, &isb);
        if (isb || (x & 0xFE000000u) == 0xD6000000u || (x & 0xFF000000u) == 0xD4000000u)
            return false;
    }
    return true;
}

bool a64x_inline_ordered(uint32_t was, uint64_t win_lo, uint64_t win_hi,
                         bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx)
{
    if (!acquire_release(was))
        return true;
    bool stored = false;
    uint64_t pc = win_lo;
    for (int step = 0; step < 2 * A64X_STUB_MAX && pc >= win_lo && pc < win_hi; step++) {
        uint32_t w;
        if (!word_at(ctx, pc, &w))
            return false;
        if (stored && full_barrier(w))
            return true;
        stored |= store_release_exclusive(w);
        if ((w & 0xFC000000u) == 0x14000000u) {
            uint64_t t = pc + (uint64_t)((int64_t)(int32_t)(w << 6) >> 4);
            if (t == win_hi)
                return false;
            pc = t;
        } else {
            pc += 4;
        }
    }
    return false;
}

bool a64x_stub_ordered(uint32_t was, uint64_t site, uint32_t now,
                       bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx)
{
    if (!acquire_release(was))
        return true;
    bool bl = (now & 0xFC000000u) == 0x94000000u, stored = false;
    if (!bl && (now & 0xFC000000u) != 0x14000000u)
        return false;
    uint64_t pc = site + (uint64_t)((int64_t)(int32_t)(now << 6) >> 4);
    for (int step = 0; step < 4 * A64X_STUB_MAX; step++) {
        uint32_t w;
        if (!word_at(ctx, pc, &w))
            return false;
        bool b = (w & 0xFC000000u) == 0x14000000u;
        uint64_t t = pc + (uint64_t)((int64_t)(int32_t)(w << 6) >> 4);
        if (bl ? w == 0xD65F03C0u : b && t == site + 4)
            return false;
        if (stored && full_barrier(w))
            return true;
        stored |= store_release_exclusive(w);
        pc = b ? t : pc + 4;
    }
    return false;
}

struct win_unit {
    uint64_t idx;
    uint32_t len;
    int64_t token;
};

static bool win_check_range_ok(const struct a64x_inline_win_ops *ops, uint64_t head, uint32_t clen)
{
    for (uint32_t j = 0; j < clen; j++) {
        uint64_t idx = head + j;
        if (!ops->is_code(ops->ctx, idx) || ops->is_blocked(ops->ctx, idx))
            return false;
        if (j > 0 && ops->is_entered(ops->ctx, idx))
            return false;
    }
    return true;
}

bool a64x_find_inline_window(const struct a64x_inline_win_ops *ops, uint64_t site_idx, uint32_t need, uint32_t max_win,
                             bool allow_checks, uint64_t *win_lo_idx, uint32_t *win_words, int64_t *tokens_out,
                             uint64_t *heads_out, int *nchecks_out)
{
    void *ctx = ops->ctx;
    if (ops->is_blocked(ctx, site_idx))
        return false;

    struct win_unit left[A64X_STUB_MAX], right[A64X_STUB_MAX];
    int nl = 0, nr = 0;
    uint32_t lw = 0, rw = 0;

    uint64_t cur = site_idx + 1;
    while (rw < need - 1 && nr < A64X_STUB_MAX && cur < ops->limit) {
        if (ops->is_entered(ctx, cur) || !ops->is_code(ctx, cur) || ops->is_blocked(ctx, cur))
            break;
        if (ops->is_chk_head(ctx, cur)) {
            if (!allow_checks)
                break;
            uint32_t clen = a64x_dead_check_len(ops->word_at(ctx, cur));
            int64_t tok = ops->check_token(ctx, cur);
            if (tok < 0 || cur + clen > ops->limit || !win_check_range_ok(ops, cur, clen))
                break;
            right[nr++] = (struct win_unit){cur, clen, tok};
            rw += clen;
            cur += clen;
            continue;
        }
        if (ops->is_chk_body(ctx, cur) || !ops->is_absorb_nop(ctx, cur))
            break;
        right[nr++] = (struct win_unit){cur, 1, -1};
        rw++;
        cur++;
    }

    if (!ops->is_entered(ctx, site_idx)) {
        cur = site_idx;
        while (lw < need - 1 && nl < A64X_STUB_MAX && cur > 0) {
            uint64_t prev = cur - 1;
            if (!ops->is_code(ctx, prev) || ops->is_blocked(ctx, prev))
                break;
            if (ops->is_chk_body(ctx, prev)) {
                if (!allow_checks)
                    break;
                uint64_t head = 0;
                uint32_t clen = 0;
                if (prev >= 3 && ops->is_chk_head(ctx, prev - 3) &&
                    a64x_dead_check_len(ops->word_at(ctx, prev - 3)) == 4) {
                    head = prev - 3;
                    clen = 4;
                } else if (prev >= 5 && ops->is_chk_head(ctx, prev - 5) &&
                           a64x_dead_check_len(ops->word_at(ctx, prev - 5)) == 6) {
                    head = prev - 5;
                    clen = 6;
                } else {
                    break;
                }
                int64_t tok = ops->check_token(ctx, head);
                if (tok < 0 || !win_check_range_ok(ops, head, clen))
                    break;
                left[nl++] = (struct win_unit){head, clen, tok};
                lw += clen;
                cur = head;
                if (ops->is_entered(ctx, head))
                    break;
                continue;
            }
            if (!ops->is_absorb_nop(ctx, prev))
                break;
            left[nl++] = (struct win_unit){prev, 1, -1};
            lw++;
            cur = prev;
            if (ops->is_entered(ctx, prev))
                break;
        }
    }

    if (lw + 1u + rw < need)
        return false;

    int best_li = -1, best_ri = -1;
    uint32_t best_chks = UINT32_MAX, best_w = UINT32_MAX;
    uint32_t lsum = 0, lchk = 0;
    for (int li = 0; li <= nl; li++) {
        if (li > 0) {
            lsum += left[li - 1].len;
            lchk += left[li - 1].token >= 0 ? 1u : 0u;
        }
        uint32_t rsum = 0, rchk = 0;
        for (int ri = 0; ri <= nr; ri++) {
            if (ri > 0) {
                rsum += right[ri - 1].len;
                rchk += right[ri - 1].token >= 0 ? 1u : 0u;
            }
            uint32_t tot = lsum + 1u + rsum;
            if (tot < need || tot > max_win)
                continue;
            uint32_t chks = lchk + rchk;
            if (chks < best_chks || (chks == best_chks && tot < best_w) ||
                (chks == best_chks && tot == best_w && li < best_li)) {
                best_chks = chks;
                best_w = tot;
                best_li = li;
                best_ri = ri;
            }
        }
    }
    if (best_li < 0)
        return false;

    int nc = 0;
    for (int i = 0; i < best_li; i++) {
        if (left[i].token >= 0) {
            if (tokens_out)
                tokens_out[nc] = left[i].token;
            if (heads_out)
                heads_out[nc] = left[i].idx;
            nc++;
        }
    }
    for (int i = 0; i < best_ri; i++) {
        if (right[i].token >= 0) {
            if (tokens_out)
                tokens_out[nc] = right[i].token;
            if (heads_out)
                heads_out[nc] = right[i].idx;
            nc++;
        }
    }
    *win_lo_idx = best_li ? left[best_li - 1].idx : site_idx;
    *win_words = best_w;
    if (nchecks_out)
        *nchecks_out = nc;
    return true;
}

static bool iv_out_word(const void *ctx, uint64_t addr, uint32_t *w)
{
    const struct a64x_inline_verify_ops *o = ctx;
    if (addr < o->base_addr || ((addr - o->base_addr) & 3u) != 0)
        return false;
    uint64_t idx = (addr - o->base_addr) / 4;
    if (idx >= o->nwords)
        return false;
    *w = a64x_rd32(o->out_bytes + 4 * idx);
    return true;
}

static bool iv_freed_word(const void *ctx, uint64_t addr, uint32_t *w)
{
    const struct a64x_inline_verify_ops *o = ctx;
    return o->freed_word_at(o->ctx, addr, w);
}

static void iv_commit(const struct a64x_inline_verify_ops *o, uint64_t lo, uint64_t hi, enum a64x_class cls)
{
    for (uint64_t q = lo; q < hi; q++) {
        a64x_bit_set(o->inlined, q);
        a64x_bit_clr(o->freed, q);
    }
    o->on_site(o->ctx, (int)cls);
}

static bool iv_word_rewritten_unchanged(uint32_t was, uint32_t now)
{
    uint32_t one;
    return was == now || (a64x_rewrite1(was, &one) && one == now);
}

int a64x_verify_inline_windows(const struct a64x_inline_verify_ops *o, char *err, size_t errlen)
{
    const uint64_t nw = o->nwords;
    for (uint64_t k = 0; k < nw;) {
        uint32_t was = a64x_rd32(o->in_bytes + 4 * k), now = a64x_rd32(o->out_bytes + 4 * k);
        if (!o->is_eligible(o->ctx, k) || a64x_bit_get(o->freed, k) || a64x_bit_get(o->hoisted_head, k) ||
            !a64x_inline_is_start(now) || iv_word_rewritten_unchanged(was, now)) {
            k++;
            continue;
        }
        enum a64x_class cw = a64x_classify(was);
        bool head = a64x_bit_get(o->dead_head, k);
        if ((!a64x_class_is_lse(cw) && !head && !a64x_is_pac_nop(was)) ||
            (head && now == (0x14000000u | a64x_dead_check_len(was)))) {
            k++;
            continue;
        }
        uint64_t p = k, lse_va = 0;
        uint32_t lse_word = 0;
        enum a64x_class lse_cls = A64X_OK;
        bool seen_lse = false, seen_ldxr = false;
        while (p < nw && p - k < A64X_STUB_MAX) {
            if ((p > k && a64x_bit_get(o->entered, p)) || !o->is_eligible(o->ctx, p) ||
                a64x_bit_get(o->hoisted_head, p))
                break;
            uint32_t ow = a64x_rd32(o->in_bytes + 4 * p), nw_w = a64x_rd32(o->out_bytes + 4 * p);
            if (p > k && seen_ldxr && a64x_inline_is_start(nw_w))
                break;
            if (a64x_bit_get(o->dead_head, p)) {
                uint32_t clen = a64x_dead_check_len(ow);
                if (p + clen > nw || nw_w == (0x14000000u | clen))
                    break;
                bool ok = true, saw = seen_ldxr;
                for (uint32_t j = 0; j < clen && ok; j++) {
                    uint64_t pj = p + j;
                    uint32_t cwj = a64x_rd32(o->out_bytes + 4 * pj);
                    if (!o->is_eligible(o->ctx, pj) || (j > 0 && a64x_bit_get(o->entered, pj)) ||
                        (pj > k && saw && a64x_inline_is_start(cwj)))
                        ok = false;
                    saw |= a64x_inline_is_ldxr(cwj);
                }
                if (!ok)
                    break;
                seen_ldxr = saw;
                p += clen;
                continue;
            }
            if (a64x_bit_get(o->freed, p))
                break;
            enum a64x_class oc = a64x_classify(ow);
            if (a64x_class_is_lse(oc)) {
                if (seen_lse)
                    break;
                seen_lse = true;
                lse_va = o->base_addr + 4 * p;
                lse_word = ow;
                lse_cls = oc;
                seen_ldxr |= a64x_inline_is_ldxr(nw_w);
                p++;
                continue;
            }
            if (a64x_is_pac_nop(ow)) {
                if (p > k && iv_word_rewritten_unchanged(ow, nw_w))
                    break;
                seen_ldxr |= a64x_inline_is_ldxr(nw_w);
                p++;
                continue;
            }
            break;
        }
        uint64_t win_lo = o->base_addr + 4 * k, win_hi = o->base_addr + 4 * p;
        if (!seen_lse || !a64x_inline_follow_ext(win_lo, win_hi, iv_out_word, iv_freed_word, o)) {
            k++;
            continue;
        }
        if (!a64x_inline_ordered(lse_word, win_lo, win_hi, iv_out_word, o))
            return a64x_fail(err, errlen,
                             "site at 0x%llx: the inline sequence of %08x has no DMB ISH after its store-exclusive",
                             (unsigned long long)lse_va, lse_word);
        iv_commit(o, k, p, lse_cls);
        k = p;
    }
    for (uint64_t k = 0; k < nw;) {
        uint32_t was = a64x_rd32(o->in_bytes + 4 * k), now = a64x_rd32(o->out_bytes + 4 * k);
        if (!o->is_eligible(o->ctx, k) || a64x_bit_get(o->freed, k) || a64x_bit_get(o->inlined, k) ||
            a64x_bit_get(o->hoisted_head, k) || iv_word_rewritten_unchanged(was, now)) {
            k++;
            continue;
        }
        bool head = a64x_bit_get(o->dead_head, k), isb;
        (void)a64x_branch_offset(now, &isb);
        if (isb || (!a64x_inline_tiny_len(was) && !head && !a64x_is_pac_nop(was)) ||
            (head && now == (0x14000000u | a64x_dead_check_len(was)))) {
            k++;
            continue;
        }
        uint64_t p = k;
        int tiny_len = 0;
        enum a64x_class tiny_cls = A64X_OK;
        while (p < nw && p - k < 7) {
            if ((p > k && a64x_bit_get(o->entered, p)) || !o->is_eligible(o->ctx, p) || a64x_bit_get(o->inlined, p) ||
                a64x_bit_get(o->hoisted_head, p))
                break;
            uint32_t ow = a64x_rd32(o->in_bytes + 4 * p), nw_w = a64x_rd32(o->out_bytes + 4 * p);
            if (tiny_len && p - k >= (uint64_t)tiny_len && nw_w != 0xD503201Fu)
                break;
            if (a64x_bit_get(o->dead_head, p)) {
                uint32_t clen = a64x_dead_check_len(ow);
                if (p + clen > nw || p + clen - k > 7 || nw_w == (0x14000000u | clen))
                    break;
                bool ok = true;
                for (uint32_t j = 0; j < clen && ok; j++) {
                    uint64_t pj = p + j;
                    if (!o->is_eligible(o->ctx, pj) || a64x_bit_get(o->inlined, pj) ||
                        (j > 0 && a64x_bit_get(o->entered, pj)))
                        ok = false;
                }
                if (!ok)
                    break;
                p += clen;
                continue;
            }
            if (a64x_bit_get(o->freed, p))
                break;
            int tl = a64x_inline_tiny_len(ow);
            if (tl > 0) {
                if (tiny_len)
                    break;
                tiny_len = tl;
                tiny_cls = a64x_classify(ow);
                p++;
                continue;
            }
            if (a64x_is_pac_nop(ow)) {
                if (p > k && iv_word_rewritten_unchanged(ow, nw_w))
                    break;
                p++;
                continue;
            }
            break;
        }
        uint64_t win_lo = o->base_addr + 4 * k, win_hi = o->base_addr + 4 * p;
        if (!tiny_len || !a64x_inline_tiny_follow(win_lo, win_hi, tiny_len, iv_out_word, o)) {
            k++;
            continue;
        }
        iv_commit(o, k, p, tiny_cls);
        k = p;
    }
    return 0;
}
