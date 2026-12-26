/*
 * A stub split over several holes of dead space: each piece but the last ends in `B next piece`, and the stub's own
 * branches follow the words they target. The dyld cache planner (tools/a64plan2.c) and the offline translation of
 * single images (pretranslate.c) place stubs this way when no one hole holds them.
 */
#ifndef A64X_STUB_SPLIT_H
#define A64X_STUB_SPLIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* B/BL, CBZ/CBNZ, B.cond, TBZ/TBNZ: *is set, and the byte offset to the target returned */
int64_t a64x_branch_offset(uint32_t w, bool *is);

struct a64x_placed {
    uint64_t at;
    uint32_t word;
};

/*
 * st[0..n) as a64x_stub_v laid it out at `laid`, moved word by word to addr[0..n). A branch to a word of the stub
 * goes to that word's new place; any other keeps its target. Where addr[j + 1] does not follow addr[j], the next of
 * links[0..nlinks) becomes `B addr[j + 1]`. out (room for n + nlinks) gets every word with its place. Returns how
 * many, or -1 if a branch cannot reach from its new place.
 */
int a64x_stub_split(const uint32_t *st, int n, uint64_t laid, const uint64_t *addr, const uint64_t *links, int nlinks,
                    struct a64x_placed *out);

/*
 * For a site whose original word `was` is an LSE atomic with acquire and release (now `now`, a B or BL into its stub):
 * whether the stub's success path (every conditional branch falls through: the compare matched, the store-exclusive
 * succeeded) holds a full DMB or DSB between its store-exclusive and the return. True for every other word. word_at
 * reads a stub word, false where there is none.
 */
bool a64x_stub_ordered(uint32_t was, uint64_t site, uint32_t now,
                       bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx);

/*
 * Inline LL/SC window verification ([win_lo, win_hi)):
 *  - a64x_inline_is_ldxr: LDXR{B,H,}/LDAXR{B,H,}/LDXP/LDAXP
 *  - a64x_inline_is_start: a64x_inline_is_ldxr or MRS Xt, NZCV (every inline LL/SC opens with one and emits none after
 *    its load-exclusive, delimiting back-to-back inline windows unambiguously)
 *  - a64x_inline_follow_ext: every path from win_lo stays inside [win_lo, win_hi) (or exits via cold fail in freed
 *    space), executes a load- and store-exclusive with no A12-baseline/register-branch/BL words, and reaches win_hi
 *  - a64x_inline_ordered: acquire+release ordering along the inline success path to win_hi
 */
bool a64x_inline_is_ldxr(uint32_t w);
bool a64x_inline_is_start(uint32_t w);
bool a64x_inline_follow_ext(uint64_t win_lo, uint64_t win_hi,
                            bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w),
                            bool (*freed_word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx);
bool a64x_inline_tiny_follow(uint64_t win_lo, uint64_t win_hi, int body_len,
                             bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx);
bool a64x_inline_ordered(uint32_t was, uint64_t win_lo, uint64_t win_hi,
                         bool (*word_at)(const void *ctx, uint64_t at, uint32_t *w), const void *ctx);

struct a64x_inline_win_ops {
    void *ctx;
    uint64_t limit;
    bool (*is_code)(void *ctx, uint64_t idx);
    bool (*is_blocked)(void *ctx, uint64_t idx);
    bool (*is_entered)(void *ctx, uint64_t idx);
    bool (*is_chk_head)(void *ctx, uint64_t idx);
    bool (*is_chk_body)(void *ctx, uint64_t idx);
    bool (*is_absorb_nop)(void *ctx, uint64_t idx);
    uint32_t (*word_at)(void *ctx, uint64_t idx);
    int64_t (*check_token)(void *ctx, uint64_t head_idx);
};

bool a64x_find_inline_window(const struct a64x_inline_win_ops *ops, uint64_t site_idx, uint32_t need, uint32_t max_win,
                             bool allow_checks, uint64_t *win_lo_idx, uint32_t *win_words, int64_t *tokens_out,
                             uint64_t *heads_out, int *nchecks_out);

struct a64x_inline_verify_ops {
    void *ctx;
    uint64_t base_addr;
    uint64_t nwords;
    const uint8_t *in_bytes;
    const uint8_t *out_bytes;
    uint8_t *freed;
    const uint8_t *entered;
    const uint8_t *dead_head;
    const uint8_t *hoisted_head;
    uint8_t *inlined;
    bool (*is_eligible)(const void *ctx, uint64_t idx);
    bool (*freed_word_at)(const void *ctx, uint64_t addr, uint32_t *w);
    void (*on_site)(void *ctx, int cls);
};

int a64x_verify_inline_windows(const struct a64x_inline_verify_ops *ops, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* A64X_STUB_SPLIT_H */
