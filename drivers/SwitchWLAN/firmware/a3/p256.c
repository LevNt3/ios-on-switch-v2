/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "p256.h"
#include "util.h"

const struct switch_a3_u256 switch_a3_p256_p = {{
    0xffffffffu,
    0xffffffffu,
    0xffffffffu,
    0x00000000u,
    0x00000000u,
    0x00000000u,
    0x00000001u,
    0xffffffffu,
}};

const struct switch_a3_u256 switch_a3_p256_r = {{
    0xfc632551u,
    0xf3b9cac2u,
    0xa7179e84u,
    0xbce6faadu,
    0xffffffffu,
    0xffffffffu,
    0x00000000u,
    0xffffffffu,
}};

static const struct switch_a3_u256 p256_r2_mont = {{
    0x00000003u,
    0x00000000u,
    0xffffffffu,
    0xfffffffbu,
    0xfffffffeu,
    0xffffffffu,
    0xfffffffdu,
    0x00000004u,
}};

static const struct switch_a3_u256 p256_b_mont = {{
    0x29c4bddfu,
    0xd89cdf62u,
    0x78843090u,
    0xacf005cdu,
    0xf7212ed6u,
    0xe5a220abu,
    0x04874834u,
    0xdc30061du,
}};

static __attribute__((noinline)) void u256_zero(struct switch_a3_u256 *a)
{
    switch_a3_memzero(a, sizeof *a);
}

static __attribute__((noinline)) void u256_set_u32(struct switch_a3_u256 *a, uint32_t v)
{
    u256_zero(a);
    a->w[0] = v;
}

static __attribute__((noinline)) void u256_copy(struct switch_a3_u256 *dst, const struct switch_a3_u256 *src)
{
    switch_a3_memcpy(dst, src, sizeof *dst);
}

void switch_a3_u256_from_be(struct switch_a3_u256 *out, const uint8_t be[32])
{
    for (unsigned i = 0; i < 8; ++i) {
        const uint8_t *p = be + (7u - i) * 4u;
        out->w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    }
}

void switch_a3_u256_to_be(uint8_t be[32], const struct switch_a3_u256 *in)
{
    for (unsigned i = 0; i < 8; ++i) {
        uint8_t *p = be + (7u - i) * 4u;
        const uint32_t v = in->w[i];
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }
}

int switch_a3_u256_cmp(const struct switch_a3_u256 *a, const struct switch_a3_u256 *b)
{
    for (int i = 7; i >= 0; --i) {
        if (a->w[i] != b->w[i])
            return a->w[i] < b->w[i] ? -1 : 1;
    }
    return 0;
}

int switch_a3_u256_is_zero(const struct switch_a3_u256 *a)
{
    uint32_t acc = 0;
    for (unsigned i = 0; i < 8; ++i)
        acc |= a->w[i];
    return acc == 0;
}

static __attribute__((noinline)) uint32_t u256_add_raw(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                                       const struct switch_a3_u256 *b)
{
    uint64_t carry = 0;
    for (unsigned i = 0; i < 8; ++i) {
        carry += (uint64_t)a->w[i] + b->w[i];
        out->w[i] = (uint32_t)carry;
        carry >>= 32;
    }
    return (uint32_t)carry;
}

static __attribute__((noinline)) uint32_t u256_sub_raw(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                                       const struct switch_a3_u256 *b)
{
    uint64_t borrow = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t diff = (uint64_t)a->w[i] - b->w[i] - borrow;
        out->w[i] = (uint32_t)diff;
        borrow = (diff >> 63) & 1u;
    }
    return (uint32_t)borrow;
}

static __attribute__((noinline)) void u256_cmov(struct switch_a3_u256 *out, const struct switch_a3_u256 *src,
                                                uint32_t cond)
{
    const uint32_t mask = (uint32_t)-(int32_t)(cond != 0);
    for (unsigned i = 0; i < 8; ++i)
        out->w[i] = (out->w[i] & ~mask) | (src->w[i] & mask);
}

static __attribute__((noinline)) void mod_add(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                              const struct switch_a3_u256 *b, const struct switch_a3_u256 *mod)
{
    struct switch_a3_u256 sum, diff;
    const uint32_t carry = u256_add_raw(&sum, a, b);
    const uint32_t borrow = u256_sub_raw(&diff, &sum, mod);
    u256_copy(out, &sum);
    u256_cmov(out, &diff, carry | (borrow ^ 1u));
}

static __attribute__((noinline)) void mod_sub(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                              const struct switch_a3_u256 *b, const struct switch_a3_u256 *mod)
{
    struct switch_a3_u256 diff, adj;
    const uint32_t borrow = u256_sub_raw(&diff, a, b);
    u256_add_raw(&adj, &diff, mod);
    u256_copy(out, &diff);
    u256_cmov(out, &adj, borrow);
}

void switch_a3_scalar_add(struct switch_a3_u256 *out, const struct switch_a3_u256 *a, const struct switch_a3_u256 *b)
{
    mod_add(out, a, b, &switch_a3_p256_r);
}

void switch_a3_u256_reduce_be(struct switch_a3_u256 *out, const uint8_t *be, size_t len,
                              const struct switch_a3_u256 *mod)
{
    struct switch_a3_u256 acc, diff;
    u256_zero(&acc);
    for (size_t i = 0; i < len; ++i) {
        const uint8_t byte = be[i];
        for (int b = 7; b >= 0; --b) {
            uint32_t carry = (uint32_t)((byte >> b) & 1u);
            for (unsigned j = 0; j < 8; ++j) {
                const uint32_t next = acc.w[j] >> 31;
                acc.w[j] = (acc.w[j] << 1) | carry;
                carry = next;
            }
            const uint32_t borrow = u256_sub_raw(&diff, &acc, mod);
            u256_cmov(&acc, &diff, carry | (borrow ^ 1u));
        }
    }
    u256_copy(out, &acc);
}

static __attribute__((noinline)) void fe_add(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                             const struct switch_a3_u256 *b)
{
    mod_add(out, a, b, &switch_a3_p256_p);
}

static __attribute__((noinline)) void fe_sub(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                             const struct switch_a3_u256 *b)
{
    mod_sub(out, a, b, &switch_a3_p256_p);
}

static __attribute__((noinline)) void fe_neg(struct switch_a3_u256 *out, const struct switch_a3_u256 *a)
{
    struct switch_a3_u256 zero;
    u256_zero(&zero);
    fe_sub(out, &zero, a);
}

static __attribute__((noinline)) void fe_set_r_mont(struct switch_a3_u256 *out)
{
    /* 2^256 mod p == 2^256 - p. */
    u256_zero(out);
    u256_sub_raw(out, out, &switch_a3_p256_p);
}

/* CIOS Montgomery multiplication mod p; -p^-1 mod 2^32 == 1. */
static __attribute__((noinline)) void fe_mul(struct switch_a3_u256 *out, const struct switch_a3_u256 *a,
                                             const struct switch_a3_u256 *b)
{
    union {
        uint32_t t[10];
        struct switch_a3_u256 res;
    } u;

    switch_a3_memzero(&u, sizeof u);
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t carry = 0;
        const uint64_t ai = a->w[i];
        for (unsigned j = 0; j < 8; ++j) {
            carry += ai * b->w[j] + u.t[j];
            u.t[j] = (uint32_t)carry;
            carry >>= 32;
        }
        carry += u.t[8];
        u.t[8] = (uint32_t)carry;
        u.t[9] = (uint32_t)(carry >> 32);

        const uint64_t m = u.t[0];
        carry = (m * switch_a3_p256_p.w[0] + u.t[0]) >> 32;
        for (unsigned j = 1; j < 8; ++j) {
            carry += m * switch_a3_p256_p.w[j] + u.t[j];
            u.t[j - 1] = (uint32_t)carry;
            carry >>= 32;
        }
        carry += u.t[8];
        u.t[7] = (uint32_t)carry;
        u.t[8] = u.t[9] + (uint32_t)(carry >> 32);
    }
    struct switch_a3_u256 diff;
    const uint32_t borrow = u256_sub_raw(&diff, &u.res, &switch_a3_p256_p);
    u256_copy(out, &u.res);
    u256_cmov(out, &diff, u.t[8] | (borrow ^ 1u));
}

static __attribute__((noinline)) void fe_to_mont(struct switch_a3_u256 *out, const struct switch_a3_u256 *a)
{
    fe_mul(out, a, &p256_r2_mont);
}

static __attribute__((noinline)) void fe_from_mont(struct switch_a3_u256 *out, const struct switch_a3_u256 *a)
{
    struct switch_a3_u256 one;
    u256_set_u32(&one, 1u);
    fe_mul(out, a, &one);
}

static __attribute__((noinline)) void fe_pow(struct switch_a3_u256 *out, const struct switch_a3_u256 *base,
                                             const struct switch_a3_u256 *exp)
{
    struct switch_a3_u256 acc, tmp;
    fe_set_r_mont(&acc);
    for (int i = 255; i >= 0; --i) {
        fe_mul(&acc, &acc, &acc);
        fe_mul(&tmp, &acc, base);
        u256_cmov(&acc, &tmp, (exp->w[i >> 5] >> (i & 31)) & 1u);
    }
    u256_copy(out, &acc);
}

static __attribute__((noinline)) void fe_inv(struct switch_a3_u256 *out, const struct switch_a3_u256 *a)
{
    struct switch_a3_u256 exp;
    u256_copy(&exp, &switch_a3_p256_p);
    exp.w[0] -= 2u;
    fe_pow(out, a, &exp);
}

static __attribute__((noinline)) int fe_sqrt(struct switch_a3_u256 *out, const struct switch_a3_u256 *a)
{
    struct switch_a3_u256 exp, root, sq;
    u256_zero(&exp);
    exp.w[2] = exp.w[5] = 0x40000000u;
    exp.w[6] = 0xc0000000u;
    exp.w[7] = 0x3fffffffu;
    fe_pow(&root, a, &exp);
    fe_mul(&sq, &root, &root);
    if (switch_a3_u256_cmp(&sq, a) != 0)
        return 0;
    u256_copy(out, &root);
    return 1;
}

static __attribute__((noinline)) void fe_rhs(struct switch_a3_u256 *out, const struct switch_a3_u256 *xm)
{
    struct switch_a3_u256 x2, x3, three_x;
    fe_mul(&x2, xm, xm);
    fe_mul(&x3, &x2, xm);
    fe_add(&three_x, xm, xm);
    fe_add(&three_x, &three_x, xm);
    fe_sub(out, &x3, &three_x);
    fe_add(out, out, &p256_b_mont);
}

enum {
    FE_OP_ADD,
    FE_OP_SUB,
    FE_OP_MUL,
    FE_OP_TO_MONT,
    FE_OP_FROM_MONT,
    FE_OP_INV,
    FE_OP_NEG,
    FE_OP_RHS,
};

#define FE_INS(op, d, a, b) ((uint16_t)(((op) << 12) | ((d) << 8) | ((a) << 4) | (b)))

static __attribute__((noinline)) void fe_exec(struct switch_a3_u256 *r, const uint16_t *prog, size_t n)
{
    static void (*const binops[3])(struct switch_a3_u256 *, const struct switch_a3_u256 *,
                                   const struct switch_a3_u256 *) = {fe_add, fe_sub, fe_mul};
    static void (*const unops[5])(struct switch_a3_u256 *, const struct switch_a3_u256 *) = {
        fe_to_mont, fe_from_mont, fe_inv, fe_neg, fe_rhs,
    };
    for (size_t i = 0; i < n; ++i) {
        const uint16_t ins = prog[i];
        const unsigned op = ins >> 12;
        struct switch_a3_u256 *const d = &r[(ins >> 8) & 15u];
        const struct switch_a3_u256 *const a = &r[(ins >> 4) & 15u];
        if (op < 3u)
            binops[op](d, a, &r[ins & 15u]);
        else
            unops[op - 3u](d, a);
    }
}

int switch_a3_p256_on_curve(const struct switch_a3_p256_point *pt)
{
    if (!pt || pt->infinity || switch_a3_u256_cmp(&pt->x, &switch_a3_p256_p) >= 0 ||
        switch_a3_u256_cmp(&pt->y, &switch_a3_p256_p) >= 0)
        return 0;
    struct switch_a3_u256 xm, ym, lhs, rhs;
    fe_to_mont(&xm, &pt->x);
    fe_to_mont(&ym, &pt->y);
    fe_mul(&lhs, &ym, &ym);
    fe_rhs(&rhs, &xm);
    return switch_a3_u256_cmp(&lhs, &rhs) == 0;
}

int switch_a3_p256_eval_y(struct switch_a3_u256 *out_y, const struct switch_a3_u256 *x, uint8_t odd)
{
    if (switch_a3_u256_cmp(x, &switch_a3_p256_p) >= 0)
        return 0;
    struct switch_a3_u256 xm, rhs, ym, y;
    fe_to_mont(&xm, x);
    fe_rhs(&rhs, &xm);
    if (!fe_sqrt(&ym, &rhs))
        return 0;
    fe_from_mont(&y, &ym);
    if ((uint8_t)(y.w[0] & 1u) != (odd & 1u))
        fe_neg(&y, &y);
    u256_copy(out_y, &y);
    return 1;
}

void switch_a3_p256_neg(struct switch_a3_p256_point *out, const struct switch_a3_p256_point *pt)
{
    out->infinity = pt->infinity;
    u256_copy(&out->x, &pt->x);
    if (pt->infinity)
        u256_zero(&out->y);
    else
        fe_neg(&out->y, &pt->y);
}

static void jac_set_inf(struct switch_a3_p256_jac *p)
{
    switch_a3_memzero(p, sizeof *p);
}

static void jac_from_affine(struct switch_a3_p256_jac *out, const struct switch_a3_p256_point *pt)
{
    if (pt->infinity) {
        jac_set_inf(out);
        return;
    }
    fe_to_mont(&out->x, &pt->x);
    fe_to_mont(&out->y, &pt->y);
    fe_set_r_mont(&out->z);
}

static __attribute__((noinline)) void jac_to_affine(struct switch_a3_p256_point *out,
                                                    const struct switch_a3_p256_jac *p)
{
    static const uint16_t prog[] = {
        FE_INS(FE_OP_INV, 3, 2, 0),       FE_INS(FE_OP_MUL, 4, 3, 3), FE_INS(FE_OP_MUL, 3, 4, 3),
        FE_INS(FE_OP_MUL, 0, 0, 4),       FE_INS(FE_OP_MUL, 1, 1, 3), FE_INS(FE_OP_FROM_MONT, 0, 0, 0),
        FE_INS(FE_OP_FROM_MONT, 1, 1, 0),
    };
    if (switch_a3_u256_is_zero(&p->z)) {
        switch_a3_memzero(out, sizeof *out);
        out->infinity = 1;
        return;
    }
    struct switch_a3_u256 r[5];
    switch_a3_memcpy(r, p, sizeof *p);
    fe_exec(r, prog, sizeof prog / sizeof *prog);
    switch_a3_memcpy(&out->x, r, 2u * sizeof *r);
    out->infinity = 0;
}

static __attribute__((noinline)) void jac_dbl(struct switch_a3_p256_jac *out, const struct switch_a3_p256_jac *p)
{
    static const uint16_t prog[] = {
        FE_INS(FE_OP_MUL, 3, 2, 2), FE_INS(FE_OP_MUL, 4, 1, 1), FE_INS(FE_OP_MUL, 5, 0, 4), FE_INS(FE_OP_SUB, 6, 0, 3),
        FE_INS(FE_OP_ADD, 7, 0, 3), FE_INS(FE_OP_MUL, 0, 6, 7), FE_INS(FE_OP_ADD, 6, 0, 0), FE_INS(FE_OP_ADD, 7, 6, 0),
        FE_INS(FE_OP_ADD, 2, 1, 2), FE_INS(FE_OP_MUL, 2, 2, 2), FE_INS(FE_OP_SUB, 2, 2, 4), FE_INS(FE_OP_SUB, 2, 2, 3),
        FE_INS(FE_OP_ADD, 6, 5, 5), FE_INS(FE_OP_ADD, 6, 6, 6), FE_INS(FE_OP_ADD, 5, 6, 6), FE_INS(FE_OP_MUL, 0, 7, 7),
        FE_INS(FE_OP_SUB, 0, 0, 5), FE_INS(FE_OP_SUB, 6, 6, 0), FE_INS(FE_OP_MUL, 1, 7, 6), FE_INS(FE_OP_MUL, 4, 4, 4),
        FE_INS(FE_OP_ADD, 4, 4, 4), FE_INS(FE_OP_ADD, 4, 4, 4), FE_INS(FE_OP_ADD, 4, 4, 4), FE_INS(FE_OP_SUB, 1, 1, 4),
    };
    if (switch_a3_u256_is_zero(&p->z) || switch_a3_u256_is_zero(&p->y)) {
        jac_set_inf(out);
        return;
    }
    struct switch_a3_u256 r[8];
    switch_a3_memcpy(r, p, sizeof *p);
    fe_exec(r, prog, sizeof prog / sizeof *prog);
    switch_a3_memcpy(out, r, sizeof *out);
}

static __attribute__((noinline)) void jac_add(struct switch_a3_p256_jac *out, const struct switch_a3_p256_jac *p,
                                              const struct switch_a3_p256_jac *q)
{
    static const uint16_t prog1[] = {
        FE_INS(FE_OP_MUL, 6, 2, 2), FE_INS(FE_OP_MUL, 7, 5, 5), FE_INS(FE_OP_MUL, 0, 0, 7), FE_INS(FE_OP_MUL, 3, 3, 6),
        FE_INS(FE_OP_MUL, 7, 5, 7), FE_INS(FE_OP_MUL, 1, 1, 7), FE_INS(FE_OP_MUL, 6, 2, 6), FE_INS(FE_OP_MUL, 4, 4, 6),
        FE_INS(FE_OP_SUB, 6, 3, 0), FE_INS(FE_OP_SUB, 7, 4, 1),
    };
    static const uint16_t prog2[] = {
        FE_INS(FE_OP_MUL, 2, 2, 5), FE_INS(FE_OP_MUL, 2, 2, 6), FE_INS(FE_OP_MUL, 3, 6, 6), FE_INS(FE_OP_MUL, 4, 6, 3),
        FE_INS(FE_OP_MUL, 5, 0, 3), FE_INS(FE_OP_MUL, 0, 7, 7), FE_INS(FE_OP_SUB, 0, 0, 4), FE_INS(FE_OP_SUB, 0, 0, 5),
        FE_INS(FE_OP_SUB, 0, 0, 5), FE_INS(FE_OP_SUB, 5, 5, 0), FE_INS(FE_OP_MUL, 3, 7, 5), FE_INS(FE_OP_MUL, 4, 1, 4),
        FE_INS(FE_OP_SUB, 1, 3, 4),
    };
    if (switch_a3_u256_is_zero(&p->z)) {
        switch_a3_memcpy(out, q, sizeof *out);
        return;
    }
    if (switch_a3_u256_is_zero(&q->z)) {
        switch_a3_memcpy(out, p, sizeof *out);
        return;
    }
    struct switch_a3_u256 r[8];
    switch_a3_memcpy(&r[0], p, sizeof *p);
    switch_a3_memcpy(&r[3], q, sizeof *q);
    fe_exec(r, prog1, sizeof prog1 / sizeof *prog1);
    if (switch_a3_u256_is_zero(&r[6])) {
        if (switch_a3_u256_is_zero(&r[7]))
            jac_dbl(out, p);
        else
            jac_set_inf(out);
        return;
    }
    fe_exec(r, prog2, sizeof prog2 / sizeof *prog2);
    switch_a3_memcpy(out, r, sizeof *out);
}

void switch_a3_p256_add(struct switch_a3_p256_point *out, const struct switch_a3_p256_point *a,
                        const struct switch_a3_p256_point *b)
{
    struct switch_a3_p256_jac ja, jb, jc;
    jac_from_affine(&ja, a);
    jac_from_affine(&jb, b);
    jac_add(&jc, &ja, &jb);
    jac_to_affine(out, &jc);
}

void switch_a3_p256_mul_init(struct switch_a3_p256_mul_ctx *ctx, const struct switch_a3_u256 *scalar,
                             const struct switch_a3_p256_point *base)
{
    u256_copy(&ctx->scalar, scalar);
    ctx->base_inf = base->infinity ? 1u : 0u;
    if (ctx->base_inf) {
        u256_zero(&ctx->base_x);
        u256_zero(&ctx->base_y);
    } else {
        fe_to_mont(&ctx->base_x, &base->x);
        fe_to_mont(&ctx->base_y, &base->y);
    }
    jac_set_inf(&ctx->acc);
    ctx->bit = 255;
    ctx->done = 0;
}

int switch_a3_p256_mul_step(struct switch_a3_p256_mul_ctx *ctx, uint32_t max_bits, struct switch_a3_p256_point *out)
{
    if (ctx->done)
        return 1;
    struct switch_a3_p256_jac base_jac;
    if (ctx->base_inf) {
        jac_set_inf(&base_jac);
    } else {
        u256_copy(&base_jac.x, &ctx->base_x);
        u256_copy(&base_jac.y, &ctx->base_y);
        fe_set_r_mont(&base_jac.z);
    }
    uint32_t steps = 0;
    while (ctx->bit >= 0 && steps < max_bits) {
        jac_dbl(&ctx->acc, &ctx->acc);
        const uint32_t b = (ctx->scalar.w[ctx->bit >> 5] >> (ctx->bit & 31)) & 1u;
        struct switch_a3_p256_jac added;
        jac_add(&added, &ctx->acc, &base_jac);
        u256_cmov(&ctx->acc.x, &added.x, b);
        u256_cmov(&ctx->acc.y, &added.y, b);
        u256_cmov(&ctx->acc.z, &added.z, b);
        --ctx->bit;
        ++steps;
    }
    if (ctx->bit < 0) {
        jac_to_affine(out, &ctx->acc);
        ctx->done = 1;
        return 1;
    }
    return 0;
}

void switch_a3_p256_mul(struct switch_a3_p256_point *out, const struct switch_a3_u256 *scalar,
                        const struct switch_a3_p256_point *base)
{
    struct switch_a3_p256_mul_ctx ctx;
    switch_a3_p256_mul_init(&ctx, scalar, base);
    switch_a3_p256_mul_step(&ctx, 256, out);
}

/* RFC 9380 / IEEE 802.11-2020 Simplified SWU for P-256 (a = -3, Z = -10). */
__attribute__((noinline)) void switch_a3_p256_sswu(struct switch_a3_p256_point *out, const struct switch_a3_u256 *u)
{
    static const uint16_t prog1[] = {
        FE_INS(FE_OP_TO_MONT, 0, 0, 0), FE_INS(FE_OP_NEG, 0, 0, 0), FE_INS(FE_OP_TO_MONT, 1, 1, 0),
        FE_INS(FE_OP_MUL, 1, 1, 1),     FE_INS(FE_OP_MUL, 2, 0, 1), FE_INS(FE_OP_MUL, 3, 2, 2),
        FE_INS(FE_OP_ADD, 3, 3, 2),
    };
    static const uint16_t prog2[] = {
        FE_INS(FE_OP_INV, 4, 4, 0), FE_INS(FE_OP_MUL, 0, 5, 4), FE_INS(FE_OP_RHS, 3, 0, 0),
        FE_INS(FE_OP_MUL, 1, 2, 0), FE_INS(FE_OP_RHS, 4, 1, 0),
    };
    struct switch_a3_u256 r[7];
    u256_set_u32(&r[0], 10u);
    u256_copy(&r[1], u);
    fe_exec(r, prog1, sizeof prog1 / sizeof *prog1);
    if (switch_a3_u256_is_zero(&r[3])) {
        u256_set_u32(&r[4], 30u);
        fe_to_mont(&r[4], &r[4]);
        u256_copy(&r[5], &p256_b_mont);
    } else {
        fe_set_r_mont(&r[4]);
        fe_add(&r[4], &r[3], &r[4]);
        fe_mul(&r[5], &p256_b_mont, &r[4]);
        fe_add(&r[4], &r[3], &r[3]);
        fe_add(&r[4], &r[4], &r[3]);
    }
    fe_exec(r, prog2, sizeof prog2 / sizeof *prog2);
    const uint32_t qr1 = (uint32_t)fe_sqrt(&r[5], &r[3]);
    fe_sqrt(&r[6], &r[4]);
    u256_cmov(&r[1], &r[0], qr1);
    u256_cmov(&r[6], &r[5], qr1);
    fe_from_mont(&out->x, &r[1]);
    fe_from_mont(&r[0], &r[6]);
    if ((uint8_t)(r[0].w[0] & 1u) != (uint8_t)(u->w[0] & 1u))
        fe_neg(&r[0], &r[0]);
    u256_copy(&out->y, &r[0]);
    out->infinity = 0;
}
