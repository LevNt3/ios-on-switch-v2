#include "pngpriv.h"

#include <arm_neon.h>

/* ImageIO compiles libpng with -fbounds-safety (__bidi_indexable), so every
 * row-filter function receives (row_info, row, row_end, prev_row, prev_row_end).
 * Upstream filter_neon_intrinsics.c reads/writes full vector chunks past
 * rowbytes, so we restrict NEON passes to strictly in-bounds prefixes and
 * finish the tail in scalar. */

typedef void (*png_neon_fn)(png_row_infop, png_bytep, png_const_bytep);

static inline void check_row_bounds(const uint8_t *ptr, const uint8_t *end, size_t n)
{
    if (ptr > end || n > (size_t)(end - ptr))
        __builtin_trap();
}

static inline void check_both_bounds(const uint8_t *row, const uint8_t *row_end, const uint8_t *prev,
                                     const uint8_t *prev_end, size_t n)
{
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
}

static inline uint8_t paeth_pred(int a, int b, int c)
{
    int p = b - c;
    int pc = a - c;
    int pa = p < 0 ? -p : p;
    int pb = pc < 0 ? -pc : pc;
    pc = p + pc;
    if (pc < 0)
        pc = -pc;
    if (pb < pa) {
        pa = pb;
        a = b;
    }
    if (pc < pa)
        a = c;
    return (uint8_t)a;
}

static inline __attribute__((always_inline)) size_t run_neon4(png_neon_fn fn, size_t n, uint8_t *row,
                                                              const uint8_t *prev)
{
    size_t vec_n = n & ~(size_t)15;
    if (vec_n != 0) {
        png_row_info ri = {.rowbytes = vec_n};
        fn(&ri, row, prev);
    }
    return vec_n;
}

/* 3-bpp NEON kernels prefetch rp + 12 (16 bytes) and write 4 bytes on the final
 * 3-byte pixel, so keep vec_n + 16 <= n and preserve the 1-byte overwrite. */
static inline __attribute__((always_inline)) size_t run_neon3(png_neon_fn fn, size_t n, uint8_t *row,
                                                              const uint8_t *prev)
{
    if (n < 28)
        return 0;
    size_t vec_n = ((n - 16) / 12) * 12;
    uint8_t saved = row[vec_n];
    png_row_info ri = {.rowbytes = vec_n};
    fn(&ri, row, prev);
    row[vec_n] = saved;
    return vec_n;
}

static inline void filter_sub_tail(size_t n, uint8_t *row, size_t bpp, size_t start)
{
    for (size_t i = (start < bpp ? bpp : start); i < n; i++)
        row[i] = (uint8_t)(row[i] + row[i - bpp]);
}

static inline void filter_avg_tail(size_t n, uint8_t *row, const uint8_t *prev, size_t bpp, size_t i)
{
    if (i == 0) {
        size_t first = n < bpp ? n : bpp;
        for (; i < first; i++)
            row[i] = (uint8_t)(row[i] + (prev[i] >> 1));
    }
    for (; i < n; i++)
        row[i] = (uint8_t)(row[i] + (((int)row[i - bpp] + (int)prev[i]) >> 1));
}

static inline void filter_paeth_tail(size_t n, uint8_t *row, const uint8_t *prev, size_t bpp, size_t i)
{
    if (i == 0) {
        size_t first = n < bpp ? n : bpp;
        for (; i < first; i++)
            row[i] = (uint8_t)(row[i] + prev[i]);
    }
    for (; i < n; i++)
        row[i] = (uint8_t)(row[i] + paeth_pred(row[i - bpp], prev[i], prev[i - bpp]));
}

static void filter_up_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    size_t vec_n = run_neon4(png_read_filter_row_up_neon, n, row, prev);
    for (size_t i = vec_n; i < n; i++)
        row[i] = (uint8_t)(row[i] + prev[i]);
}

static void filter_sub4_impl(size_t n, uint8_t *row)
{
    filter_sub_tail(n, row, 4, run_neon4(png_read_filter_row_sub4_neon, n, row, row));
}

static void filter_sub3_impl(size_t n, uint8_t *row)
{
    filter_sub_tail(n, row, 3, run_neon3(png_read_filter_row_sub3_neon, n, row, row));
}

static void filter_avg4_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    filter_avg_tail(n, row, prev, 4, run_neon4(png_read_filter_row_avg4_neon, n, row, prev));
}

static void filter_avg3_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    filter_avg_tail(n, row, prev, 3, run_neon3(png_read_filter_row_avg3_neon, n, row, prev));
}

static void filter_paeth4_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    filter_paeth_tail(n, row, prev, 4, run_neon4(png_read_filter_row_paeth4_neon, n, row, prev));
}

static void filter_paeth3_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    filter_paeth_tail(n, row, prev, 3, run_neon3(png_read_filter_row_paeth3_neon, n, row, prev));
}

static void filter_sub_inplace(size_t n, uint8_t *row, size_t bpp)
{
    if (n <= bpp)
        return;
    if (bpp == 4)
        filter_sub4_impl(n, row);
    else if (bpp == 3)
        filter_sub3_impl(n, row);
    else
        filter_sub_tail(n, row, bpp, 0);
}

#define DEFINE_PREV_FILTER(name, len_expr, impl)                                                                    \
    void name(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev, const uint8_t *prev_end) \
    {                                                                                                               \
        size_t n = (len_expr);                                                                                      \
        if (n == 0)                                                                                                 \
            return;                                                                                                 \
        check_both_bounds(row, row_end, prev, prev_end, n);                                                         \
        impl(n, row, prev);                                                                                         \
    }

DEFINE_PREV_FILTER(switch_png_filter_up, ri->rowbytes, filter_up_impl)
DEFINE_PREV_FILTER(switch_png_filter_up_32, (uint32_t)ri->rowbytes, filter_up_impl)
DEFINE_PREV_FILTER(switch_png_filter_avg4, ri->rowbytes, filter_avg4_impl)
DEFINE_PREV_FILTER(switch_png_filter_paeth4, ri->rowbytes, filter_paeth4_impl)
DEFINE_PREV_FILTER(switch_png_filter_paeth4_32, (uint32_t)ri->rowbytes, filter_paeth4_impl)
DEFINE_PREV_FILTER(switch_png_filter_paeth3_32, (uint32_t)ri->rowbytes, filter_paeth3_impl)

void switch_png_filter_sub4(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                            const uint8_t *prev_end)
{
    (void)prev;
    (void)prev_end;
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    filter_sub4_impl(n, row);
}

void switch_png_filter_avg3(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                            const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_both_bounds(row, row_end, prev, prev_end, n);
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (bpp == 3)
        filter_avg3_impl(n, row, prev);
    else
        filter_avg_tail(n, row, prev, bpp, 0);
}

void switch_png_filter_sub_general(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                   const uint8_t *prev_end)
{
    (void)prev;
    (void)prev_end;
    size_t n = ri->rowbytes;
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (n <= bpp)
        return;
    check_row_bounds(row, row_end, n);
    filter_sub_inplace(n, row, bpp);
}

void switch_png_filter_sub_apple(const png_row_info *ri, uint8_t *row, uint8_t *row_end, uint8_t *out_row,
                                 uint8_t *out_end)
{
    size_t n = ri->rowbytes;
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    if (bpp == 3 && n >= 32) {
        filter_sub3_impl(n, row);
        return;
    }
    if (ri->apple_out_of_place == 0) {
        filter_sub_inplace(n, row, bpp);
        return;
    }
    check_row_bounds(out_row, out_end, n);
    size_t first = n < bpp ? n : bpp;
    for (size_t i = 0; i < first; i++)
        out_row[i] = row[i];
    for (size_t i = bpp; i < n; i++)
        out_row[i] = (uint8_t)(row[i] + out_row[i - bpp]);
}

void switch_png_filter_avg_general(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                   const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_both_bounds(row, row_end, prev, prev_end, n);
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (bpp == 4)
        filter_avg4_impl(n, row, prev);
    else if (bpp == 3)
        filter_avg3_impl(n, row, prev);
    else
        filter_avg_tail(n, row, prev, bpp, 0);
}

void switch_png_filter_paeth1(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                              const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_both_bounds(row, row_end, prev, prev_end, n);
    int a = (uint8_t)(row[0] + prev[0]);
    int c = prev[0];
    row[0] = (uint8_t)a;
    for (size_t i = 1; i < n; i++) {
        int b = prev[i];
        a = (uint8_t)(row[i] + paeth_pred(a, b, c));
        row[i] = (uint8_t)a;
        c = b;
    }
}

void switch_png_filter_paeth_multi(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                   const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_both_bounds(row, row_end, prev, prev_end, n);
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (bpp == 4)
        filter_paeth4_impl(n, row, prev);
    else if (bpp == 3)
        filter_paeth3_impl(n, row, prev);
    else
        filter_paeth_tail(n, row, prev, bpp, 0);
}
