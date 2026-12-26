// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_fp16_decode.h"

#include <string.h>

bool a64opt_decode_fp16_loop_op(uint32_t w, struct fp16_decoded *out)
{
    memset(out, 0, sizeof(*out));
    uint32_t d = w & 31u;
    uint32_t n = (w >> 5) & 31u;
    uint32_t m = (w >> 16) & 31u;
    uint32_t a = (w >> 10) & 31u;

    /* Scalar 3-source FP16: FMADD / FMSUB / FNMADD / FNMSUB Hd, Hn, Hm, Ha */
    if ((w & 0xFFC00000u) == 0x1FC00000u) {
        out->kind = OP_SCALAR_3SRC;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->n = n;
        out->m = m;
        out->a = a;
        out->s4_word = w & ~0x00C00000u;
        return true;
    }

    /* Scalar 2-source FP16: FMUL/FDIV/FADD/FSUB/FMAX/FMIN/FMAXNM/FMINNM/FNMUL Hd, Hn, Hm */
    if ((w & 0xFFE00C00u) == 0x1EE00800u) {
        uint32_t opc = (w >> 12) & 0xFu;
        if (opc <= 8u) {
            out->kind = OP_SCALAR_2SRC;
            out->mode = FP16_MODE_1H;
            out->d = d;
            out->n = n;
            out->m = m;
            out->s4_word = w & ~0x00C00000u;
            return true;
        }
        return false;
    }

    /* Scalar 1-source FP16: FMOV/FABS/FNEG/FSQRT/FRINT* Hd, Hn */
    if ((w & 0xFFE07C00u) == 0x1EE04000u) {
        uint32_t opc = (w >> 15) & 0x3Fu;
        if (opc <= 3u || (opc >= 8u && opc <= 15u && opc != 13u)) {
            out->kind = OP_SCALAR_1SRC;
            out->mode = FP16_MODE_1H;
            out->d = d;
            out->n = n;
            out->s4_word = w & ~0x00C00000u;
            return true;
        }
        return false;
    }

    /* Scalar FCMP / FCMPE Hn, Hm|#0.0 */
    if ((w & 0xFFE0FC07u) == 0x1EE02000u) {
        bool is_zero = ((w >> 3) & 1u) != 0;
        if (is_zero && m != 0) {
            return false;
        }
        out->kind = OP_SCALAR_CMP;
        out->mode = FP16_MODE_1H;
        out->n = n;
        out->m = m;
        out->cmp_zero = is_zero;
        out->s4_word = w & ~0x00C00000u;
        return true;
    }

    /* Scalar FCCMP / FCCMPE Hn, Hm, #nzcv, cond */
    if ((w & 0xFFE00C00u) == 0x1EE00400u) {
        out->kind = OP_SCALAR_FCCMP;
        out->mode = FP16_MODE_1H;
        out->n = n;
        out->m = m;
        out->s4_word = w & ~0x00C00000u;
        return true;
    }

    /* Scalar FCSEL Hd, Hn, Hm, cond */
    if ((w & 0xFFE00C00u) == 0x1EE00C00u) {
        out->kind = OP_SCALAR_FCSEL;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->n = n;
        out->m = m;
        out->s4_word = w & ~0x00C00000u;
        return true;
    }

    /* Scalar FMOV Hd, #imm8 */
    if ((w & 0xFFE01FE0u) == 0x1EE01000u) {
        out->kind = OP_SCALAR_FMOV_IMM;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->s4_word = w & ~0x00C00000u;
        return true;
    }

    /* Scalar FMOV Hd, WZR / FMOV Sd, WZR / FMOV Dd, XZR (zero init) */
    if ((w & 0xFFFFFFE0u) == 0x1EE703E0u || (w & 0xFFFFFFE0u) == 0x1E2703E0u || (w & 0xFFFFFFE0u) == 0x9E6703E0u) {
        out->kind = OP_ZERO_SCALAR;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->s4_word = 0x1E2703E0u | d;
        return true;
    }

    /* Scalar SCVTF / UCVTF Hd, Wn/Xn (integer -> half) */
    if ((w & 0x7FFEFC00u) == 0x1EE20000u) {
        out->kind = OP_SCALAR_INT_TO_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->s4_word = w & ~0x00C00000u;
        return true;
    }

    /* Scalar FCVT{N,P,M,Z,A}{S,U} Wd/Xd, Hn (half -> integer) */
    if ((w & 0x7FE0FC00u) == 0x1EE00000u) {
        uint32_t opc = (w >> 16) & 7u;
        uint32_t rmode = (w >> 19) & 3u;
        if (opc <= 1u || ((opc == 4u || opc == 5u) && rmode == 0u)) {
            out->kind = OP_SCALAR_H_TO_INT;
            out->mode = FP16_MODE_1H;
            out->n = n;
            out->s4_word = w & ~0x00C00000u;
            return true;
        }
    }

    /* ARMv8.0 scalar conversions between half and single/double */
    if ((w & 0xFFFFFC00u) == 0x1EE24000u) { /* FCVT Sd, Hn -> FMOV Sd, Sn */
        out->kind = OP_SCALAR_CVT_FROM_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->n = n;
        out->s4_word = 0x1E204000u | (n << 5) | d;
        return true;
    }
    if ((w & 0xFFFFFC00u) == 0x1EE2C000u) { /* FCVT Dd, Hn -> FCVT Dd, Sn */
        out->kind = OP_SCALAR_CVT_FROM_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->n = n;
        out->s4_word = 0x1E22C000u | (n << 5) | d;
        return true;
    }
    if ((w & 0xFFFFFC00u) == 0x1E23C000u) { /* FCVT Hd, Sn -> FMOV Sd, Sn */
        out->kind = OP_SCALAR_CVT_TO_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->n = n;
        out->s4_word = 0x1E204000u | (n << 5) | d;
        return true;
    }
    if ((w & 0xFFFFFC00u) == 0x1E63C000u) { /* FCVT Hd, Dn -> FCVT Sd, Dn */
        out->kind = OP_SCALAR_CVT_TO_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        out->n = n;
        out->s4_word = 0x1E624000u | (n << 5) | d;
        return true;
    }

    /* LDR Ht / STR Ht (16-bit scalar FP) */
    if ((w & 0xFFC00000u) == 0x7D400000u || (w & 0xFFE00400u) == 0x7C400400u || (w & 0xFFE00C00u) == 0x7C400000u ||
        (w & 0xFFE00C00u) == 0x7C600800u) {
        out->kind = OP_LDR_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        return true;
    }
    if ((w & 0xFFC00000u) == 0x7D000000u || (w & 0xFFE00400u) == 0x7C000400u || (w & 0xFFE00C00u) == 0x7C000000u ||
        (w & 0xFFE00C00u) == 0x7C200800u) {
        out->kind = OP_STR_H;
        out->mode = FP16_MODE_1H;
        out->d = d;
        return true;
    }

    /* 3-same vector FP16: 0 Q U 01110 a 10 Rm 00 opc 1 */
    if ((w & 0x9F60C400u) == 0x0E400400u) {
        uint32_t q = (w >> 30) & 1u;
        uint32_t u = (w >> 29) & 1u;
        uint32_t sa = (w >> 23) & 1u;
        uint32_t opc = (w >> 11) & 7u;
        uint32_t key = (u << 4) | (sa << 3) | opc;
        switch (key) {
        case 0x00: /* FMAXNM */
        case 0x01: /* FMLA */
        case 0x02: /* FADD */
        case 0x06: /* FMAX */
        case 0x08: /* FMINNM */
        case 0x09: /* FMLS */
        case 0x0A: /* FSUB */
        case 0x0E: /* FMIN */
        case 0x13: /* FMUL */
        case 0x17: /* FDIV */
            break;
        default:
            return false;
        }
        out->kind = OP_THREE_SAME;
        out->mode = q ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        out->n = n;
        out->m = m;
        out->reads_d = (key == 0x01 || key == 0x09);
        out->s4_word = (((w & ~((3u << 21) | (3u << 14))) | (1u << 21) | (3u << 14)) | (1u << 30)) & ~0x001F03FFu;
        return true;
    }

    /* 2-reg misc vector FP16: 0 Q U 01110 a 1111 00 opc 10 */
    if ((w & 0x9F7E0C00u) == 0x0E780800u) {
        uint32_t q = (w >> 30) & 1u;
        uint32_t u = (w >> 29) & 1u;
        uint32_t sa = (w >> 23) & 1u;
        uint32_t opc = (w >> 12) & 0x1Fu;
        bool ok = (sa == 1u && opc == 0x0Fu) ||            /* FABS / FNEG */
                  (sa == 1u && u == 1u && opc == 0x1Fu) || /* FSQRT */
                  (opc == 0x18u || opc == 0x19u);          /* FRINT* */
        if (!ok) {
            return false;
        }
        out->kind = OP_TWO_MISC;
        out->mode = q ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        out->n = n;
        out->s4_word = (((w & ~(0x3Fu << 17)) | (0x10u << 17)) | (1u << 30)) & ~0x3FFu;
        return true;
    }

    /* By-element vector FP16: 0 Q U 01111 00 L M Rm opc H 0 (FMLA / FMLS / FMUL / FMULX) */
    if ((w & 0x9FC00400u) == 0x0F000000u) {
        uint32_t q = (w >> 30) & 1u;
        uint32_t u = (w >> 29) & 1u;
        uint32_t opc = (w >> 12) & 0xFu;
        uint32_t rm = (w >> 16) & 0xFu;
        uint32_t idx = (((w >> 11) & 1u) << 2) | (((w >> 21) & 1u) << 1) | ((w >> 20) & 1u);
        uint32_t s4 = 0;
        bool reads_d = false;
        if (!u && opc == 1u) {
            s4 = 0x4E20CC00u;
            reads_d = true;
        } else if (!u && opc == 5u) {
            s4 = 0x4EA0CC00u;
            reads_d = true;
        } else if (opc == 9u) {
            s4 = u ? 0x4E20DC00u : 0x6E20DC00u;
        } else {
            return false;
        }
        if (!q && idx >= 4u) {
            return false;
        }
        out->kind = OP_BY_ELEM;
        out->mode = q ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        out->n = n;
        out->m = rm;
        out->elem_idx = idx;
        out->reads_d = reads_d;
        out->s4_word = s4;
        return true;
    }

    /* DUP Vd.{4h,8h}, Vn.h[idx]: 0 Q 0 01110000 imm5 0 0000 1 Rn Rd */
    if ((w & 0xBFE0FC00u) == 0x0E000400u) {
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        if ((imm5 & 3u) == 2u) {
            uint32_t q = (w >> 30) & 1u;
            uint32_t idx = imm5 >> 2;
            if (!q && idx >= 4u) {
                return false;
            }
            out->kind = OP_DUP_ELEM;
            out->mode = q ? FP16_MODE_8H : FP16_MODE_4H;
            out->d = d;
            out->n = n;
            out->elem_idx = idx;
            return true;
        }
    }

    /* LDR Dt / STR Dt (64-bit SIMD) */
    if ((w & 0xFFC00000u) == 0xFD400000u || (w & 0xFFE00400u) == 0xFC400400u || (w & 0xFFE00C00u) == 0xFC400000u ||
        (w & 0xFFE00C00u) == 0xFC600800u) {
        out->kind = OP_LDR_VEC;
        out->mode = FP16_MODE_4H;
        out->d = d;
        return true;
    }
    if ((w & 0xFFC00000u) == 0xFD000000u || (w & 0xFFE00400u) == 0xFC000400u || (w & 0xFFE00C00u) == 0xFC000000u ||
        (w & 0xFFE00C00u) == 0xFC200800u) {
        out->kind = OP_STR_VEC;
        out->mode = FP16_MODE_4H;
        out->d = d;
        return true;
    }

    /* LDR Qt / STR Qt (128-bit SIMD) */
    if ((w & 0xFFC00000u) == 0x3DC00000u || (w & 0xFFE00400u) == 0x3CC00400u || (w & 0xFFE00C00u) == 0x3CC00000u ||
        (w & 0xFFE00C00u) == 0x3CE00800u) {
        out->kind = OP_LDR_VEC;
        out->mode = FP16_MODE_8H;
        out->d = d;
        return true;
    }
    if ((w & 0xFFC00000u) == 0x3D800000u || (w & 0xFFE00400u) == 0x3C800400u || (w & 0xFFE00C00u) == 0x3C800000u ||
        (w & 0xFFE00C00u) == 0x3CA00800u) {
        out->kind = OP_STR_VEC;
        out->mode = FP16_MODE_8H;
        out->d = d;
        return true;
    }

    /* 1-register LD1 / ST1 (multiple structures, with or without post-index) */
    if ((w & 0xBFFFF000u) == 0x0C407000u || (w & 0xBFE0F000u) == 0x0CC07000u) {
        out->kind = OP_LDR_VEC;
        out->mode = (w >> 30) ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        return true;
    }
    if ((w & 0xBFFFF000u) == 0x0C007000u || (w & 0xBFE0F000u) == 0x0C807000u) {
        out->kind = OP_STR_VEC;
        out->mode = (w >> 30) ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        return true;
    }

    /* LDP / STP / LDNP / STNP (SIMD&FP, 64-bit D or 128-bit Q) */
    if ((w & 0x3E000000u) == 0x2C000000u) {
        uint32_t opc = (w >> 30) & 3u;
        if (opc == 1u || opc == 2u) {
            bool is_load = ((w >> 22) & 1u) != 0;
            uint32_t rt2 = (w >> 10) & 31u;
            if (is_load && d == rt2) {
                return false;
            }
            out->kind = is_load ? OP_LDP_VEC : OP_STP_VEC;
            out->mode = (opc == 2u) ? FP16_MODE_8H : FP16_MODE_4H;
            out->d = d;
            out->d2 = rt2;
            return true;
        }
    }

    /* MOV Vd.{8b,16b}, Vn.{8b,16b} */
    if ((w & 0xBFE0FC00u) == 0x0EA01C00u && m == n) {
        out->kind = OP_MOV_VEC;
        out->mode = (w >> 30) ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        out->n = n;
        return true;
    }

    /* MOVI Vd, #0 or EOR Vd, Vd, Vd */
    if ((w & 0xBFFFFC00u) == 0x0F000400u || (w & 0xBFFFFC00u) == 0x2F00E400u ||
        ((w & 0xBFE0FC00u) == 0x2E201C00u && d == n && n == m)) {
        out->kind = OP_ZERO_VEC;
        out->mode = (w >> 30) ? FP16_MODE_8H : FP16_MODE_4H;
        out->d = d;
        return true;
    }

    return false;
}
