#ifndef A64X_SPLICE_PACK_IO_H
#define A64X_SPLICE_PACK_IO_H

#include "../macho/splice.h"

#include <stddef.h>
#include <stdint.h>

struct strbuf {
    char *data;
    uint32_t len, cap;
};

struct blob {
    uint8_t *data;
    uint32_t len, cap;
};

struct spec_entry {
    char dylib[256], dsc_sym[256], obj_sym[256];
    uint64_t target_va;
    uint32_t stock_word;
};

struct spec_import {
    char obj_sym[256], dylib[256], dsc_sym[256];
    uint64_t target_va;
    uint32_t stock_word;
    int64_t addend;
};

struct spec_inplace {
    char dylib[256], dsc_sym[256];
    uint64_t target_va;
    uint32_t offset, nwords;
    uint32_t *stock, *patch;
};

struct spec {
    struct spec_entry *entries;
    size_t nentries;
    struct spec_import *imports;
    size_t nimports;
    struct spec_inplace *inplace;
    size_t ninplace;
};

uint8_t *splice_read_all(const char *path, size_t *sz_out);
uint32_t strbuf_add(struct strbuf *sb, const char *s);
uint32_t blob_append(struct blob *bl, const void *src, uint32_t n, uint32_t align);
void splice_parse_spec(const char *path, struct spec *sp);
int splice_classify_section(const char *seg, const char *sect, uint64_t size);
int splice_cmp_entry(const void *a, const void *b);
int splice_cmp_import(const void *a, const void *b);
int splice_cmp_reloc(const void *a, const void *b);
int splice_cmp_inplace(const void *a, const void *b);
void splice_write_bundle(const char *out_path, const struct a64x_splice_unit *units, uint32_t nunits,
                         const struct a64x_splice_entry *entries, uint32_t nentries,
                         const struct a64x_splice_import *imports, uint32_t nimports,
                         const struct a64x_splice_reloc *relocs, uint32_t nrelocs,
                         const struct a64x_splice_inplace *inplace, uint32_t ninplace, const struct strbuf *sb,
                         const struct blob *code);

#endif /* A64X_SPLICE_PACK_IO_H */
