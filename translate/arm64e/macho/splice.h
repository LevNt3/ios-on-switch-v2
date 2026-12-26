#ifndef A64X_SPLICE_H
#define A64X_SPLICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A64X_SPLICE_MAGIC   "A64XSPL1"
#define A64X_SPLICE_VERSION 1u

enum a64x_splice_reloc_kind {
    A64X_SPLICE_RELOC_PAGE21 = 1,
    A64X_SPLICE_RELOC_PAGEOFF12 = 2,
    A64X_SPLICE_RELOC_ADR21 = 3,
};

enum a64x_splice_import_kind {
    A64X_SPLICE_IMP_B = 0,
    A64X_SPLICE_IMP_BL = 1,
    A64X_SPLICE_IMP_PAGE21 = 2,
    A64X_SPLICE_IMP_PAGEOFF12 = 3,
};

struct a64x_splice_hdr {
    char magic[8];
    uint32_t version, flags;
    uint32_t nunits, nentries, nimports, nrelocs, ninplace, pad;
    uint32_t strtab_off, strtab_size;
    uint32_t code_off, code_size;
    uint64_t total_size;
};

struct a64x_splice_unit {
    uint32_t name_off, pad;
    uint32_t code_off, text_size, total_size, align;
    uint32_t first_entry, nentries;
    uint32_t first_import, nimports;
    uint32_t first_reloc, nrelocs;
};

struct a64x_splice_entry {
    uint32_t dylib_off, sym_off;
    uint64_t target_va;
    uint32_t stock_word, code_off;
    uint32_t flags, pad;
};

struct a64x_splice_import {
    uint32_t dylib_off, sym_off;
    uint64_t target_va;
    int64_t addend;
    uint32_t stock_word, insn_off;
    uint32_t is_call, pad;
};

struct a64x_splice_reloc {
    uint32_t insn_off, target_off, kind, pad;
};

struct a64x_splice_inplace {
    uint32_t dylib_off, sym_off;
    uint64_t target_va;
    uint32_t offset, nwords;
    uint32_t stock_off, patch_off;
    uint32_t flags, pad;
};

struct a64x_splice_bundle {
    uint32_t nunits, nentries, nimports, nrelocs, ninplace;
    const struct a64x_splice_unit *units;
    const struct a64x_splice_entry *entries;
    const struct a64x_splice_import *imports;
    const struct a64x_splice_reloc *relocs;
    const struct a64x_splice_inplace *inplace;
    const char *strtab;
    uint32_t strtab_size;
    const uint8_t *code;
    uint32_t code_size;
};

int a64x_splice_open(const uint8_t *buf, size_t size, struct a64x_splice_bundle *b, char *err, size_t errlen);
const char *a64x_splice_str(const struct a64x_splice_bundle *b, uint32_t off);

bool a64x_splice_patch_adrp(uint32_t insn, uint64_t pc, uint64_t target, uint32_t *out);
bool a64x_splice_patch_pageoff12(uint32_t insn, uint64_t target, uint32_t *out);
bool a64x_splice_patch_adr(uint32_t insn, uint64_t pc, uint64_t target, uint32_t *out);
bool a64x_splice_patch_branch26(uint64_t pc, uint64_t target, bool is_call, uint32_t *out);
bool a64x_macho_find_export(const uint8_t *trie, size_t trie_size, uint64_t image_base, const char *sym,
                            uint64_t *va_out);

#ifdef __cplusplus
}
#endif

#endif /* A64X_SPLICE_H */
