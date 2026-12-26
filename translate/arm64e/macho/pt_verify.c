#include "macho_util.h"
#include "pretranslate.h"
#include "pt_edits.h"
#include "stub_split.h"
#include "../opt/a64opt.h"

#include <stdlib.h>
#include <string.h>

#define PAGE          A64X_XLATE_PAGE
#define RET           0xD65F03C0u
#define NOP           0xD503201Fu
#define PT_OPT_MAX_FN 4096u
#define rd32          a64x_rd32
#define fail          a64x_fail

struct vclone {
    uint64_t orig_off;
    uint64_t clone_off;
};

struct vctx {
    const struct a64x_macho *m;
    const uint8_t *data, *out, *entries;
    uint8_t *freed;        /* 1 bit per word of the executable segment */
    uint8_t *dead_head;    /* 1 bit per word: first word of a dead PAC check */
    uint8_t *hoisted_head; /* 1 bit per word: dead check whose trailing terminator was hoisted into head */
    uint8_t *inlined;      /* 1 bit per word: validated inline window */
    uint8_t *optimized;    /* 1 bit per word: validated a64opt function body or tail clone */
    uint64_t lo, hi;
    uint64_t tlo, thi;
    uint64_t mac_lo, mac_hi; /* the FIPS integrity MAC, checked against the translated text */
    const struct a64x_pt_edit *edits;
    size_t nedits;
    struct vclone *clones;
    size_t nclones;
};

int a64x_pt_fips(const struct a64x_macho *m, const uint8_t *bytes, struct a64x_fips *fips)
{
    return a64x_fips_find(bytes, m->size, fips) && fips->text_fileoff <= m->size &&
           fips->text_size <= m->size - fips->text_fileoff && fips->mac_fileoff <= m->size - A64X_FIPS_MAC_SIZE;
}

static bool code_at(void *ctx, uint64_t off)
{
    const struct vctx *c = ctx;
    return a64x_image_is_code(c->m, c->data, off);
}

static bool bit_at(const struct vctx *c, const uint8_t *bits, uint64_t off)
{
    if (off < c->lo || off >= c->hi)
        return false;
    return a64x_bit_get(bits, (off - c->lo) / 4);
}

static void bit_mark(const struct vctx *c, uint8_t *bits, uint64_t off)
{
    a64x_bit_set(bits, (off - c->lo) / 4);
}

static bool freed_at(const struct vctx *c, uint64_t off)
{
    return bit_at(c, c->freed, off);
}

static void set_freed(struct vctx *c, uint64_t off)
{
    bit_mark(c, c->freed, off);
}

static void clr_freed(struct vctx *c, uint64_t off)
{
    a64x_bit_clr(c->freed, (off - c->lo) / 4);
}

struct hole_ctx {
    struct vctx *c;
    uint64_t page;
};

static void mark_hole(void *ctx, uint32_t index, uint32_t nwords)
{
    struct hole_ctx *h = ctx;
    for (uint32_t i = 0; i < nwords; i++)
        set_freed(h->c, h->page + 4ull * (index + i));
}

static bool stub_word(const void *ctx, uint64_t off, uint32_t *w)
{
    const struct vctx *c = ctx;
    if (!freed_at(c, off))
        return false;
    *w = rd32(c->out + off);
    return true;
}

static bool follow(const struct vctx *c, uint64_t site, uint32_t w)
{
    return a64x_follow_freed_stub(site, w, stub_word, c);
}

static bool stub_site(enum a64x_class c, uint32_t w)
{
    return a64x_needs_stub(c, w);
}

struct pt_iv_ctx {
    struct vctx *c;
    struct a64x_pt_check *v;
};

static bool pt_iv_eligible(const void *ctx, uint64_t idx)
{
    const struct pt_iv_ctx *ic = ctx;
    const struct vctx *c = ic->c;
    uint64_t off = c->lo + 4 * idx;
    uint32_t edited;
    return code_at((void *)c, off) && off != 28 && !(off >= c->mac_lo && off < c->mac_hi) &&
           !a64x_pt_edited_word(c->edits, c->nedits, off, &edited);
}

static bool pt_iv_freed_word(const void *ctx, uint64_t off, uint32_t *w)
{
    const struct pt_iv_ctx *ic = ctx;
    return stub_word(ic->c, off, w);
}

static void pt_iv_on_site(void *ctx, int cls)
{
    (void)cls;
    struct pt_iv_ctx *ic = ctx;
    ic->v->sites++;
    ic->v->inline_sites++;
}

static int check_inline_windows(struct vctx *c, struct a64x_pt_check *v, char *err, size_t errlen)
{
    struct pt_iv_ctx ic = {c, v};
    const struct a64x_inline_verify_ops ops = {
        .ctx = &ic,
        .base_addr = c->lo,
        .nwords = (c->hi - c->lo) / 4,
        .in_bytes = c->m->base + c->lo,
        .out_bytes = c->out + c->lo,
        .freed = c->freed,
        .entered = c->entries,
        .dead_head = c->dead_head,
        .hoisted_head = c->hoisted_head,
        .inlined = c->inlined,
        .is_eligible = pt_iv_eligible,
        .freed_word_at = pt_iv_freed_word,
        .on_site = pt_iv_on_site,
    };
    return a64x_verify_inline_windows(&ops, err, errlen);
}

static int cmp_vclone(const void *a, const void *b)
{
    const struct vclone *x = a, *y = b;
    return x->orig_off < y->orig_off ? -1 : x->orig_off > y->orig_off;
}

static uint64_t lookup_vclone(const struct vctx *c, uint64_t orig_off)
{
    size_t lo = 0, hi = c->nclones;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c->clones[mid].orig_off < orig_off)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (lo < c->nclones && c->clones[lo].orig_off == orig_off) ? c->clones[lo].clone_off : 0;
}

static bool opt_words_valid(const uint32_t *w, uint32_t n, bool no_pac)
{
    for (uint32_t i = 0; i < n; i++) {
        enum a64x_class cls = a64x_classify(w[i]);
        if (a64x_class_is_baseline(cls))
            return false;
        if (no_pac && (a64x_class_is_pac(cls) || a64x_is_pac_hint(w[i])))
            return false;
    }
    return true;
}

static void undo_inlined_in_range(struct vctx *c, uint64_t start, uint32_t nwords, struct a64x_pt_check *v)
{
    for (uint32_t k = 0; k < nwords; k++) {
        uint64_t off = start + 4ull * k;
        if (!bit_at(c, c->inlined, off))
            continue;
        uint32_t was = rd32(c->m->base + off);
        if (stub_site(a64x_classify(was), was)) {
            if (v->sites)
                v->sites--;
            if (v->inline_sites)
                v->inline_sites--;
        }
        uint64_t bi = (off - c->lo) / 4;
        c->inlined[bi >> 3] &= (uint8_t)~(1u << (bi & 7));
    }
}

static int check_opt_functions(struct vctx *c, bool no_pac, struct a64x_pt_check *v, char *err, size_t errlen)
{
    const struct a64x_macho *m = c->m;
    size_t nfs = 0;
    uint64_t *fstarts = a64x_pt_load_fstarts(m, &nfs);
    if (!fstarts || !nfs) {
        free(fstarts);
        return 0;
    }
    uint8_t *ext = a64x_pt_ext_entries(m, c->data, fstarts, nfs);
    uint32_t *fn_words = malloc(PT_OPT_MAX_FN * sizeof(uint32_t));
    if (!ext || !fn_words) {
        free(fn_words);
        free(ext);
        free(fstarts);
        return fail(err, errlen, "out of memory");
    }

    size_t capclones = 0;
    for (size_t idx = 0; idx < nfs; idx++) {
        uint32_t slot_words = 0;
        uint32_t nwords = a64x_pt_fn_words(m, c->data, c->entries, fstarts, nfs, idx, &slot_words);
        if (nwords < 2)
            continue;
        uint64_t fstart = fstarts[idx];
        bool any_changed = false, blocked = false;
        for (uint32_t k = 0; k < slot_words; k++) {
            uint64_t off = fstart + 4ull * k;
            uint32_t edited = 0;
            if (off == 28 || (off >= c->mac_lo && off < c->mac_hi) ||
                a64x_pt_edited_word(c->edits, c->nedits, off, &edited)) {
                blocked = true;
                break;
            }
            if (rd32(m->base + off) != rd32(c->out + off))
                any_changed = true;
            if (k < nwords) {
                if (k > 0 && bit_at(c, ext, off)) {
                    blocked = true;
                    break;
                }
                if (no_pac) {
                    uint32_t w = rd32(m->base + off);
                    if (a64x_class_is_pac(a64x_classify(w)) || a64x_is_pac_hint(w)) {
                        blocked = true;
                        break;
                    }
                }
            }
        }
        if (blocked || !any_changed)
            continue;

        uint64_t fstart_va = m->exec_vmaddr + (fstart - m->exec_fileoff);
        uint32_t w0 = rd32(c->out + fstart);
        if ((w0 & 0xFC000000u) == 0x14000000u) {
            uint64_t tgt = fstart + (uint64_t)((int64_t)((int32_t)(w0 << 6) >> 6) * 4);
            if (tgt >= c->tlo && tgt < c->thi) {
                bool body_nops = true;
                for (uint32_t k = 1; k < nwords && body_nops; k++)
                    body_nops = rd32(c->out + fstart + 4ull * k) == NOP;
                if (body_nops) {
                    memcpy(fn_words, m->base + fstart, 4ull * nwords);
                    uint64_t tgt_va = m->exec_vmaddr + (tgt - m->exec_fileoff);
                    struct a64opt_fn_in in = {
                        .words = fn_words,
                        .nwords = nwords,
                        .orig_va = fstart_va,
                        .clone_va = tgt_va,
                        .allow_calls = false,
                        .enable_fp16_loop = true,
                        .enable_cold_split = true,
                    };
                    struct a64opt_fn_out opt;
                    if (a64opt_optimize_fn(&in, &opt) == A64OPT_OK) {
                        bool ok = tgt + 4ull * opt.nwords <= c->thi &&
                                  memcmp(c->out + tgt, opt.words, 4ull * opt.nwords) == 0 &&
                                  opt_words_valid(opt.words, opt.nwords, no_pac);
                        for (uint32_t k = 0; k < opt.nwords && ok; k++) {
                            uint64_t co = tgt + 4ull * k;
                            if (bit_at(c, c->optimized, co) || a64x_pt_entered(m, c->entries, co))
                                ok = false;
                        }
                        if (ok) {
                            undo_inlined_in_range(c, fstart, nwords, v);
                            for (uint32_t k = 0; k < nwords; k++) {
                                uint64_t off = fstart + 4ull * k;
                                bit_mark(c, c->optimized, off);
                                clr_freed(c, off);
                                uint32_t orig_w = rd32(m->base + off);
                                if (stub_site(a64x_classify(orig_w), orig_w)) {
                                    v->sites++;
                                    v->inline_sites++;
                                }
                            }
                            for (uint32_t k = 0; k < opt.nwords; k++)
                                bit_mark(c, c->optimized, tgt + 4ull * k);
                            if (c->nclones == capclones) {
                                size_t nc = capclones ? capclones * 2 : 64;
                                struct vclone *nb = realloc(c->clones, nc * sizeof(*nb));
                                if (!nb) {
                                    a64opt_fn_out_free(&opt);
                                    free(fn_words);
                                    free(ext);
                                    free(fstarts);
                                    return fail(err, errlen, "out of memory");
                                }
                                c->clones = nb;
                                capclones = nc;
                            }
                            c->clones[c->nclones++] = (struct vclone){fstart, tgt};
                            v->stub_words += opt.nwords;
                            v->opt_fns++;
                            a64opt_fn_out_free(&opt);
                            continue;
                        }
                        a64opt_fn_out_free(&opt);
                    }
                }
            }
        }

        bool unexplained = false;
        for (uint32_t k = 0; k < slot_words && !unexplained; k++) {
            uint64_t off = fstart + 4ull * k;
            uint32_t was = rd32(m->base + off), now = rd32(c->out + off), one;
            if (was == now || bit_at(c, c->inlined, off) || freed_at(c, off))
                continue;
            if (((now == 0x14000004u || now == 0x14000006u) || bit_at(c, c->hoisted_head, off)) && freed_at(c, off + 4))
                continue;
            if (a64x_rewrite1(was, &one) && one == now)
                continue;
            enum a64x_class cw = a64x_classify(was);
            if (stub_site(cw, was) && a64x_bl_site_ok(was, now) && follow(c, off, now))
                continue;
            unexplained = true;
        }
        if (!unexplained)
            continue;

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
        struct a64opt_fn_out opt;
        if (a64opt_optimize_fn(&in, &opt) == A64OPT_OK) {
            bool ok = opt.nwords <= slot_words && memcmp(c->out + fstart, opt.words, 4ull * opt.nwords) == 0 &&
                      opt_words_valid(opt.words, opt.nwords, no_pac);
            for (uint32_t k = opt.nwords; k < slot_words && ok; k++)
                ok = rd32(c->out + fstart + 4ull * k) == NOP;
            if (ok) {
                undo_inlined_in_range(c, fstart, slot_words, v);
                for (uint32_t k = 0; k < slot_words; k++) {
                    uint64_t off = fstart + 4ull * k;
                    bit_mark(c, c->optimized, off);
                    clr_freed(c, off);
                    if (k < nwords) {
                        uint32_t orig_w = rd32(m->base + off);
                        if (stub_site(a64x_classify(orig_w), orig_w)) {
                            v->sites++;
                            v->inline_sites++;
                        }
                    }
                }
                v->opt_fns++;
            }
            a64opt_fn_out_free(&opt);
        }
    }

    if (c->nclones > 1)
        qsort(c->clones, c->nclones, sizeof(*c->clones), cmp_vclone);
    free(fn_words);
    free(ext);
    free(fstarts);
    return 0;
}

static bool is_clone_caller_redirect(const struct vctx *c, uint64_t off, uint32_t was, uint32_t now)
{
    if (!c->nclones || (was & 0x7C000000u) != 0x14000000u || (now & 0xFC000000u) != (was & 0xFC000000u))
        return false;
    uint64_t orig_tgt = off + (uint64_t)((int64_t)((int32_t)(was << 6) >> 6) * 4);
    uint64_t want = lookup_vclone(c, orig_tgt);
    if (!want)
        return false;
    uint64_t new_tgt = off + (uint64_t)((int64_t)((int32_t)(now << 6) >> 6) * 4);
    return new_tgt == want;
}

static int check_words(struct vctx *c, bool no_pac, struct a64x_pt_check *v, char *err, size_t errlen)
{
    if (!no_pac && check_inline_windows(c, v, err, errlen))
        return -1;
    if (check_opt_functions(c, no_pac, v, err, errlen))
        return -1;
    for (uint64_t off = c->lo; off + 4 <= c->hi; off += 4) {
        uint32_t was = rd32(c->m->base + off), now = rd32(c->out + off), one, edited;
        bool code = code_at(c, off), freed = freed_at(c, off);
        enum a64x_class cn = a64x_classify(now), cw = a64x_classify(was);
        bool counts = !(no_pac && a64x_class_is_pac(cn));
        if (code) {
            v->code_words++;
            if (a64x_class_is_baseline(cn) && counts)
                v->left_baseline++;
        }
        if (bit_at(c, c->inlined, off) || bit_at(c, c->optimized, off))
            continue;
        if (was == now || off == 28 || (off >= c->mac_lo && off < c->mac_hi))
            continue;
        if (!code && !freed)
            return fail(err, errlen, "data word at 0x%llx changed", (unsigned long long)off);
        if (code && !freed && a64x_pt_edited_word(c->edits, c->nedits, off, &edited) && now == edited &&
            cn == A64X_OK && !a64x_unallocated(now) && (now >> 16)) {
            v->rewritten++;
            continue;
        }
        if (freed && a64x_class_is_baseline(cn))
            return fail(err, errlen, "stub word at 0x%llx is %s", (unsigned long long)off, a64x_class_name(cn));
        if (((now == 0x14000004u || now == 0x14000006u) || bit_at(c, c->hoisted_head, off)) && !freed &&
            freed_at(c, off + 4)) {
            v->dead_checks++;
        } else if (code && a64x_rewrite1(was, &one) && one == now) {
            v->rewritten++;
        } else if (code && !freed && is_clone_caller_redirect(c, off, was, now)) {
            v->rewritten++;
        } else if (freed) {
            v->stub_words++;
            v->entered_stub_words += a64x_pt_entered(c->m, c->entries, off);
        } else if (stub_site(cw, was) && !a64x_bl_site_ok(was, now)) {
            return fail(err, errlen, "site at 0x%llx: its BL overwrites the x30 that %08x uses",
                        (unsigned long long)off, was);
        } else if (stub_site(cw, was) && follow(c, off, now)) {
            if (!a64x_stub_ordered(was, off, now, stub_word, c))
                return fail(err, errlen, "site at 0x%llx: the stub of %08x has no DMB ISH after its store-exclusive",
                            (unsigned long long)off, was);
            v->sites++;
        } else {
            return fail(err, errlen, "word at 0x%llx: %08x became %08x", (unsigned long long)off, was, now);
        }
    }
    return 0;
}

static long verify_impl(const struct a64x_macho *m, const uint8_t *out, const struct a64x_pt_edit *edits, size_t nedits,
                        bool check_cs, struct a64x_pt_check *v, char *err, size_t errlen)
{
    memset(v, 0, sizeof(*v));
    uint64_t sig_off = 0, sig_size = 0, tlo, thi;
    if (check_cs && a64x_cs_find(out, m->size, &sig_off, &sig_size))
        return fail(err, errlen, "no code signature");
    if (rd32(out + 28) != A64X_PRETRANSLATED)
        return fail(err, errlen, "not marked");
    uint64_t mac_lo = 0, mac_hi = 0;
    struct a64x_fips fips;
    if (a64x_pt_fips(m, m->base, &fips)) {
        if (!a64x_fips_kept(m->base + fips.text_fileoff, out + fips.text_fileoff, fips.text_size,
                            m->base + fips.mac_fileoff, out + fips.mac_fileoff))
            return fail(err, errlen, "FIPS integrity MAC not as the translation leaves it");
        mac_lo = fips.mac_fileoff;
        mac_hi = mac_lo + A64X_FIPS_MAC_SIZE;
    }
    for (uint64_t at = 0; at < m->size; at++) {
        bool exec = at >= m->exec_fileoff && at < m->exec_fileoff + m->exec_filesize;
        bool in_sig = check_cs && at >= sig_off && at < sig_off + sig_size;
        if (exec || (at >= 28 && at < 32) || in_sig || (at >= mac_lo && at < mac_hi))
            continue;
        if (out[at] != m->base[at])
            return fail(err, errlen, "byte 0x%llx outside the code changed", (unsigned long long)at);
    }
    enum a64x_kind kind = a64x_kind_of(m->cputype, m->cpusubtype, 0);
    uint32_t flags = kind == A64X_KIND_ARM64 ? A64X_MAP_NO_PAC : 0;
    struct a64x_image_xlate islands;
    if (a64x_pt_code_map(m, flags, &islands))
        return fail(err, errlen, "out of memory");
    size_t bsz = (size_t)(m->exec_filesize / 32 + 1);
    struct vctx c = {m,
                     islands.data,
                     out,
                     a64x_pt_entries(m, islands.data),
                     calloc(bsz, 1),
                     calloc(bsz, 1),
                     calloc(bsz, 1),
                     calloc(bsz, 1),
                     calloc(bsz, 1),
                     m->exec_fileoff,
                     m->exec_fileoff + m->exec_filesize,
                     0,
                     0,
                     mac_lo,
                     mac_hi,
                     edits,
                     nedits,
                     NULL,
                     0};
    int rc = c.freed && c.dead_head && c.hoisted_head && c.inlined && c.optimized && c.entries
                 ? 0
                 : fail(err, errlen, "out of memory or unreadable fixups");
    struct a64x_code_map cm = {&c, code_at, flags, NULL};
    for (uint64_t off = c.lo; off < c.hi && !rc && !(flags & A64X_MAP_NO_PAC); off += PAGE) {
        uint32_t in[PAGE / 4] = {0}, scratch[PAGE / 4];
        uint64_t keep = c.hi - off < PAGE ? c.hi - off : PAGE;
        memcpy(in, m->base + off, keep);
        memcpy(scratch, in, sizeof(in));
        struct hole_ctx h = {&c, off};
        a64x_dead_checks(in, scratch, PAGE / 4, off, &cm, mark_hole, &h);
        for (uint32_t q = 0; q < keep / 4; q++) {
            if (scratch[q] != in[q] && (scratch[q] == 0x14000004u || scratch[q] == 0x14000006u))
                bit_mark(&c, c.dead_head, off + 4ull * q);
        }
    }
    for (uint64_t off = c.lo; off + 4 <= c.hi && !rc && !(flags & A64X_MAP_NO_PAC); off += 4) {
        if (!bit_at(&c, c.dead_head, off))
            continue;
        uint32_t orig_head = rd32(m->base + off);
        uint32_t clen = a64x_dead_check_len(orig_head);
        uint64_t term = off + 4ull * clen;
        uint32_t edited, hoisted = 0;
        if (term + 4 > c.hi || !code_at(&c, term) || (term >= c.mac_lo && term < c.mac_hi) ||
            a64x_pt_edited_word(c.edits, c.nedits, off, &edited) ||
            a64x_pt_edited_word(c.edits, c.nedits, term, &edited))
            continue;
        bool entered = false;
        for (uint32_t j = 1; j <= clen && !entered; j++)
            entered = a64x_pt_entered(m, c.entries, off + 4ull * j);
        if (!entered && a64x_hoist_terminator(orig_head, rd32(m->base + term), term, off, &hoisted) &&
            rd32(out + off) == hoisted) {
            bit_mark(&c, c.hoisted_head, off);
            set_freed(&c, term);
        }
    }
    a64x_pt_tail(m, &tlo, &thi);
    c.tlo = tlo;
    c.thi = thi;
    for (uint64_t off = tlo; off < thi && !rc; off += 4)
        set_freed(&c, off);
    if (!rc && nedits)
        rc = a64x_pt_check_edits(m, islands.data, c.freed, tlo, thi, out, edits, nedits, err, errlen);
    if (!rc)
        rc = check_words(&c, flags & A64X_MAP_NO_PAC, v, err, errlen);
    if (!rc && v->entered_stub_words)
        rc = fail(err, errlen, "%llu stub words where something branches", (unsigned long long)v->entered_stub_words);
    if (!rc && v->left_baseline)
        rc = fail(err, errlen, "%llu A12-baseline words left", (unsigned long long)v->left_baseline);
    if (!rc && check_cs)
        rc = a64x_cs_check(out, m->size, sig_off, sig_size, v->cdhash, err, errlen);
    free(c.clones);
    free(c.freed);
    free(c.dead_head);
    free(c.hoisted_head);
    free(c.inlined);
    free(c.optimized);
    free((void *)c.entries);
    free(islands.data);
    return rc ? -1 : (long)v->sites;
}

long a64x_pt_verify_edits(const struct a64x_macho *m, const uint8_t *out, const struct a64x_pt_edit *edits,
                          size_t nedits, struct a64x_pt_check *v, char *err, size_t errlen)
{
    return verify_impl(m, out, edits, nedits, true, v, err, errlen);
}

long a64x_pt_verify(const struct a64x_macho *m, const uint8_t *out, struct a64x_pt_check *v, char *err, size_t errlen)
{
    return verify_impl(m, out, NULL, 0, true, v, err, errlen);
}

long a64x_pt_verify_aot(const struct a64x_macho *m, const uint8_t *out, struct a64x_pt_check *v, char *err,
                        size_t errlen)
{
    return verify_impl(m, out, NULL, 0, false, v, err, errlen);
}
