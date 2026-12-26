/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_P256_H
#define SWITCH_A3_P256_H

#include <stddef.h>
#include <stdint.h>

struct switch_a3_u256 {
    uint32_t w[8];
};

struct switch_a3_p256_point {
    struct switch_a3_u256 x, y;
    uint8_t infinity;
};

struct switch_a3_p256_jac {
    struct switch_a3_u256 x, y, z;
};

struct switch_a3_p256_mul_ctx {
    uint8_t base_inf;
    uint8_t done;
    int16_t bit;
    struct switch_a3_u256 scalar;
    struct switch_a3_u256 base_x, base_y;
    struct switch_a3_p256_jac acc;
};

extern const struct switch_a3_u256 switch_a3_p256_p;
extern const struct switch_a3_u256 switch_a3_p256_r;

void switch_a3_u256_from_be(struct switch_a3_u256 *out, const uint8_t be[32]);
void switch_a3_u256_to_be(uint8_t be[32], const struct switch_a3_u256 *in);
int switch_a3_u256_cmp(const struct switch_a3_u256 *a, const struct switch_a3_u256 *b);
int switch_a3_u256_is_zero(const struct switch_a3_u256 *a);
void switch_a3_u256_reduce_be(struct switch_a3_u256 *out, const uint8_t *be, size_t len,
                              const struct switch_a3_u256 *mod);

void switch_a3_scalar_add(struct switch_a3_u256 *out, const struct switch_a3_u256 *a, const struct switch_a3_u256 *b);

int switch_a3_p256_on_curve(const struct switch_a3_p256_point *pt);
int switch_a3_p256_eval_y(struct switch_a3_u256 *out_y, const struct switch_a3_u256 *x, uint8_t odd);
void switch_a3_p256_neg(struct switch_a3_p256_point *out, const struct switch_a3_p256_point *pt);
void switch_a3_p256_add(struct switch_a3_p256_point *out, const struct switch_a3_p256_point *a,
                        const struct switch_a3_p256_point *b);
void switch_a3_p256_sswu(struct switch_a3_p256_point *out, const struct switch_a3_u256 *u);

void switch_a3_p256_mul_init(struct switch_a3_p256_mul_ctx *ctx, const struct switch_a3_u256 *scalar,
                             const struct switch_a3_p256_point *base);
int switch_a3_p256_mul_step(struct switch_a3_p256_mul_ctx *ctx, uint32_t max_bits, struct switch_a3_p256_point *out);
void switch_a3_p256_mul(struct switch_a3_p256_point *out, const struct switch_a3_u256 *scalar,
                        const struct switch_a3_p256_point *base);

#endif
