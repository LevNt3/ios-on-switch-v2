// SPDX-License-Identifier: GPL-2.0-only
#include "lift_spec.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool fail_msg(char *err, size_t errlen, const char *msg)
{
    if (err && errlen) {
        snprintf(err, errlen, "%s", msg);
    }
    return false;
}

static bool parse_ty(const char *s, enum a64lift_ty *out)
{
    if (!strcmp(s, "void")) {
        *out = LIFT_TY_VOID;
    } else if (!strcmp(s, "ptr")) {
        *out = LIFT_TY_PTR;
    } else if (!strcmp(s, "sret")) {
        *out = LIFT_TY_SRET;
    } else if (!strcmp(s, "i32")) {
        *out = LIFT_TY_I32;
    } else if (!strcmp(s, "i64")) {
        *out = LIFT_TY_I64;
    } else if (!strcmp(s, "f16")) {
        *out = LIFT_TY_F16;
    } else if (!strcmp(s, "f32")) {
        *out = LIFT_TY_F32;
    } else if (!strcmp(s, "f64")) {
        *out = LIFT_TY_F64;
    } else if (!strcmp(s, "v4h")) {
        *out = LIFT_TY_V4H;
    } else if (!strcmp(s, "v8h")) {
        *out = LIFT_TY_V8H;
    } else if (!strcmp(s, "v2s")) {
        *out = LIFT_TY_V2S;
    } else if (!strcmp(s, "v4s")) {
        *out = LIFT_TY_V4S;
    } else if (!strcmp(s, "hfa4h")) {
        *out = LIFT_TY_HFA4H;
    } else if (!strcmp(s, "hfa4f")) {
        *out = LIFT_TY_HFA4F;
    } else if (!strcmp(s, "x0x1")) {
        *out = LIFT_TY_I128PAIR;
    } else {
        return false;
    }
    return true;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static bool parse_param(const char *tok, struct a64lift_param *p)
{
    const char *colon = strchr(tok, ':');
    if (!colon) {
        return false;
    }
    char ty_buf[32];
    size_t tlen = (size_t)(colon - tok);
    if (tlen == 0 || tlen >= sizeof(ty_buf)) {
        return false;
    }
    memcpy(ty_buf, tok, tlen);
    ty_buf[tlen] = '\0';
    if (!parse_ty(ty_buf, &p->ty)) {
        return false;
    }
    p->is_stack = false;
    p->stack_off = 0;
    p->sret_bytes = 0;
    const char *rhs = colon + 1;
    if (p->ty == LIFT_TY_SRET) {
        p->reg = 8;
        p->sret_bytes = (uint32_t)strtoul(rhs, NULL, 10);
        return p->sret_bytes > 0;
    }
    if (rhs[0] == 's' && rhs[1] == 'p') {
        p->is_stack = true;
        p->reg = 31;
        p->stack_off = (uint32_t)strtoul(rhs + 2, NULL, 10);
        return true;
    }
    if (rhs[0] != 'x' && rhs[0] != 'v') {
        return false;
    }
    unsigned long r = strtoul(rhs + 1, NULL, 10);
    if (r > 30) {
        return false;
    }
    p->reg = (uint8_t)r;
    return true;
}

bool a64lift_parse_spec(const char *path, struct a64lift_spec *out, char *err, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    out->stack_bytes = 256;

    FILE *f = fopen(path, "r");
    if (!f) {
        if (err && errlen) {
            snprintf(err, errlen, "cannot open spec: %s", path);
        }
        return false;
    }

    char line[4096];
    bool in_words = false;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (*p == '\0' || *p == '#') {
            continue;
        }
        char *end = p + strlen(p);
        while (end > p && isspace((unsigned char)end[-1])) {
            *--end = '\0';
        }

        if (in_words) {
            if (!strcmp(p, "end")) {
                in_words = false;
                continue;
            }
            char *tok = strtok(p, " \t,");
            while (tok) {
                if (out->nwords >= A64LIFT_MAX_WORDS) {
                    fclose(f);
                    return fail_msg(err, errlen, "too many instruction words");
                }
                char *ep = NULL;
                unsigned long w = strtoul(tok, &ep, 16);
                if (ep == tok || *ep != '\0') {
                    fclose(f);
                    return fail_msg(err, errlen, "bad hex instruction word");
                }
                out->words[out->nwords++] = (uint32_t)w;
                tok = strtok(NULL, " \t,");
            }
            continue;
        }

        if (!strcmp(p, "words")) {
            in_words = true;
            continue;
        }
        if (!strncmp(p, "name ", 5)) {
            snprintf(out->name, sizeof(out->name), "%s", p + 5);
        } else if (!strncmp(p, "dylib ", 6)) {
            snprintf(out->dylib, sizeof(out->dylib), "%s", p + 6);
        } else if (!strncmp(p, "symbol ", 7)) {
            snprintf(out->symbol, sizeof(out->symbol), "%s", p + 7);
        } else if (!strncmp(p, "va ", 3)) {
            out->va = strtoull(p + 3, NULL, 16);
        } else if (!strncmp(p, "stack ", 6)) {
            out->stack_bytes = (uint32_t)strtoul(p + 6, NULL, 10);
        } else if (!strncmp(p, "fp16 ", 5)) {
            if (!strcmp(p + 5, "widen")) {
                out->fp16_widen = true;
            } else if (!strcmp(p + 5, "exact")) {
                out->fp16_widen = false;
            } else {
                fclose(f);
                return fail_msg(err, errlen, "unknown fp16 mode");
            }
        } else if (!strncmp(p, "abi ", 4)) {
            char *tok = strtok(p + 4, " \t");
            if (!tok || !parse_ty(tok, &out->ret_ty)) {
                fclose(f);
                return fail_msg(err, errlen, "bad abi return type");
            }
            while ((tok = strtok(NULL, " \t")) != NULL) {
                if (out->nparams >= A64LIFT_MAX_PARAMS) {
                    fclose(f);
                    return fail_msg(err, errlen, "too many abi params");
                }
                if (!parse_param(tok, &out->params[out->nparams++])) {
                    fclose(f);
                    return fail_msg(err, errlen, "bad abi param");
                }
            }
        } else if (!strncmp(p, "rodata ", 7)) {
            if (out->nrodata >= A64LIFT_MAX_RODATA) {
                fclose(f);
                return fail_msg(err, errlen, "too many rodata entries");
            }
            struct a64lift_rodata *ro = &out->rodata[out->nrodata++];
            unsigned long long va = 0;
            unsigned long align = 8;
            char hex[A64LIFT_MAX_RODATA_BYTES * 2 + 4];
            if (sscanf(p + 7, "%llx %lu %512s", &va, &align, hex) != 3) {
                fclose(f);
                return fail_msg(err, errlen, "bad rodata line");
            }
            size_t hlen = strlen(hex);
            if ((hlen & 1u) != 0 || hlen / 2 > A64LIFT_MAX_RODATA_BYTES) {
                fclose(f);
                return fail_msg(err, errlen, "bad rodata hex length");
            }
            ro->va = (uint64_t)va;
            ro->align = (uint32_t)align;
            ro->size = (uint32_t)(hlen / 2);
            for (size_t i = 0; i < ro->size; i++) {
                int hi = hex_nibble(hex[2 * i]);
                int lo = hex_nibble(hex[2 * i + 1]);
                if (hi < 0 || lo < 0) {
                    fclose(f);
                    return fail_msg(err, errlen, "bad rodata hex digit");
                }
                ro->bytes[i] = (uint8_t)((hi << 4) | lo);
            }
        } else {
            fclose(f);
            return fail_msg(err, errlen, "unknown directive in spec");
        }
    }
    fclose(f);

    if (!out->name[0] || !out->dylib[0] || !out->va || out->nwords == 0) {
        return fail_msg(err, errlen, "incomplete spec (need name, dylib, va, words)");
    }
    return true;
}
