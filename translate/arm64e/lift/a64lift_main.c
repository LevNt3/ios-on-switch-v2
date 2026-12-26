// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"
#include "lift_spec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool mark_leaders(struct lift_ctx *c)
{
    const struct a64lift_spec *sp = c->spec;
    c->is_leader[0] = 1;
    for (uint32_t i = 0; i < sp->nwords; i++) {
        uint32_t w = sp->words[i];
        int64_t off = 0;
        bool has_tgt = false;
        bool is_term = false;

        if (w == 0xD65F03C0u || w == 0xD65F0BFFu || w == 0xD65F0FFFu || (w & 0xFFE0001Fu) == 0xD4200000u) {
            is_term = true;
        } else if ((w & 0xFC000000u) == 0x14000000u) {
            off = ir_sext64(w & 0x3FFFFFFu, 26);
            has_tgt = true;
            is_term = true;
        } else if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) {
            off = ir_sext64((w >> 5) & 0x7FFFFu, 19);
            has_tgt = true;
            is_term = true;
        } else if ((w & 0x7E000000u) == 0x36000000u) {
            off = ir_sext64((w >> 5) & 0x3FFFu, 14);
            has_tgt = true;
            is_term = true;
        }

        if (has_tgt) {
            int64_t tgt = (int64_t)i + off;
            if (tgt < 0 || (uint64_t)tgt >= sp->nwords) {
                ir_fail(c, i, w, "branch target leaves function");
                return false;
            }
            c->is_leader[(uint32_t)tgt] = 1;
        }
        if (is_term && i + 1 < sp->nwords) {
            c->is_leader[i + 1] = 1;
        }
    }
    return true;
}

static bool run_lift_pass(struct lift_ctx *ctx)
{
    const struct a64lift_spec *sp = ctx->spec;
    for (uint32_t i = 0; i < sp->nwords; i++) {
        if (ctx->is_leader[i]) {
            if (i > 0 && !ctx->block_terminated) {
                ir_emit(ctx, "  br label %%bb_%u\n", i);
            }
            ir_emit(ctx, "bb_%u:\n", i);
            ir_reset_block_state(ctx);
            ctx->block_terminated = false;
        }
        if (ctx->block_terminated) {
            continue;
        }
        uint32_t w = sp->words[i];
        bool ok = lift_decode_int(ctx, i, w) || lift_decode_fp(ctx, i, w) || lift_decode_simd(ctx, i, w);
        if (!ok) {
            ir_fail(ctx, i, w, "unsupported ARM64e instruction");
        }
        if (ctx->failed) {
            return false;
        }
    }
    if (!ctx->block_terminated) {
        ir_emit(ctx, "  unreachable\n");
    }
    return true;
}

int main(int argc, char **argv)
{
    const char *spec_path = NULL;
    const char *out_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--spec") && i + 1 < argc) {
            spec_path = argv[++i];
        } else if (!strcmp(argv[i], "--out") && i + 1 < argc) {
            out_path = argv[++i];
        }
    }
    if (!spec_path || !out_path) {
        fprintf(stderr, "usage: a64lift --spec FILE.lift --out FILE.ll\n");
        return 2;
    }

    struct a64lift_spec sp;
    char err[256] = {0};
    if (!a64lift_parse_spec(spec_path, &sp, err, sizeof(err))) {
        fprintf(stderr, "a64lift: %s\n", err);
        return 1;
    }

    struct lift_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    memset(ctx.const_ptr_arg, -1, sizeof(ctx.const_ptr_arg));
    ctx.spec = &sp;

    if (!mark_leaders(&ctx)) {
        fprintf(stderr, "a64lift: %s\n", ctx.err);
        return 1;
    }

    if (!run_lift_pass(&ctx)) {
        fprintf(stderr, "a64lift: %s\n", ctx.err);
        ir_buf_free(&ctx.body);
        return 1;
    }

    bool any_const_ptr = false;
    int8_t ptr_map[31];
    memset(ptr_map, -1, sizeof(ptr_map));
    for (uint32_t i = 0; i < sp.nparams; i++) {
        const struct a64lift_param *p = &sp.params[i];
        if (!p->is_stack && (p->ty == LIFT_TY_PTR || p->ty == LIFT_TY_SRET) && p->reg < 31 &&
            !(ctx.gpr_written_mask & (1u << p->reg))) {
            ptr_map[p->reg] = (int8_t)i;
            any_const_ptr = true;
        }
    }
    if (any_const_ptr) {
        ir_buf_free(&ctx.body);
        memset(&ctx, 0, sizeof(ctx));
        memcpy(ctx.const_ptr_arg, ptr_map, sizeof(ptr_map));
        ctx.spec = &sp;
        mark_leaders(&ctx);
        if (!run_lift_pass(&ctx)) {
            fprintf(stderr, "a64lift: %s\n", ctx.err);
            ir_buf_free(&ctx.body);
            return 1;
        }
    }

    FILE *out = fopen(out_path, "wb");
    if (!out) {
        fprintf(stderr, "a64lift: cannot write %s\n", out_path);
        ir_buf_free(&ctx.body);
        return 1;
    }
    ir_write_module(&ctx, out);
    bool write_ok = fclose(out) == 0;
    ir_buf_free(&ctx.body);
    if (!write_ok) {
        fprintf(stderr, "a64lift: failed closing %s\n", out_path);
        return 1;
    }
    return 0;
}
