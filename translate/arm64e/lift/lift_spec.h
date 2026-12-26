// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64LIFT_SPEC_H
#define SWITCH_A64LIFT_SPEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A64LIFT_MAX_PARAMS       16
#define A64LIFT_MAX_RODATA       32
#define A64LIFT_MAX_RODATA_BYTES 256
#define A64LIFT_MAX_WORDS        2048

enum a64lift_ty {
    LIFT_TY_VOID = 0,
    LIFT_TY_PTR,
    LIFT_TY_SRET,
    LIFT_TY_I32,
    LIFT_TY_I64,
    LIFT_TY_F16,
    LIFT_TY_F32,
    LIFT_TY_F64,
    LIFT_TY_V4H,
    LIFT_TY_V8H,
    LIFT_TY_V2S,
    LIFT_TY_V4S,
    LIFT_TY_HFA4H,
    LIFT_TY_HFA4F,
    LIFT_TY_I128PAIR,
};

struct a64lift_param {
    enum a64lift_ty ty;
    uint8_t reg;
    bool is_stack;
    uint32_t stack_off;
    uint32_t sret_bytes;
};

struct a64lift_rodata {
    uint64_t va;
    uint32_t align;
    uint32_t size;
    uint8_t bytes[A64LIFT_MAX_RODATA_BYTES];
};

struct a64lift_spec {
    char name[128];
    char dylib[256];
    char symbol[256];
    uint64_t va;
    enum a64lift_ty ret_ty;
    struct a64lift_param params[A64LIFT_MAX_PARAMS];
    uint32_t nparams;
    uint32_t stack_bytes;
    bool fp16_widen;
    struct a64lift_rodata rodata[A64LIFT_MAX_RODATA];
    uint32_t nrodata;
    uint32_t words[A64LIFT_MAX_WORDS];
    uint32_t nwords;
};

bool a64lift_parse_spec(const char *path, struct a64lift_spec *out, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_A64LIFT_SPEC_H */
