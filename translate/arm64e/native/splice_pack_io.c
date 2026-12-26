#include "splice_pack_io.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *splice_read_all(const char *path, size_t *sz_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "splice_pack: open %s: %s\n", path, strerror(errno));
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fprintf(stderr, "splice_pack: ftell %s failed\n", path);
        exit(1);
    }
    uint8_t *buf = malloc((size_t)sz + 1);
    if (!buf || (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz)) {
        fprintf(stderr, "splice_pack: read %s failed\n", path);
        exit(1);
    }
    buf[sz] = 0;
    fclose(f);
    *sz_out = (size_t)sz;
    return buf;
}

uint32_t strbuf_add(struct strbuf *sb, const char *s)
{
    if (!s)
        s = "";
    size_t slen = strlen(s) + 1;
    for (uint32_t off = 0; off < sb->len;) {
        size_t l = strlen(sb->data + off) + 1;
        if (l == slen && !memcmp(sb->data + off, s, slen))
            return off;
        off += (uint32_t)l;
    }
    if (sb->len + slen > sb->cap) {
        uint32_t ncap = sb->cap ? sb->cap * 2 : 4096;
        while (ncap < sb->len + slen)
            ncap *= 2;
        sb->data = realloc(sb->data, ncap);
        sb->cap = ncap;
    }
    uint32_t off = sb->len;
    memcpy(sb->data + off, s, slen);
    sb->len += (uint32_t)slen;
    return off;
}

uint32_t blob_append(struct blob *bl, const void *src, uint32_t n, uint32_t align)
{
    uint32_t aligned = align > 1 ? (bl->len + align - 1) & ~(align - 1) : bl->len;
    uint32_t end = aligned + n;
    if (end > bl->cap) {
        uint32_t ncap = bl->cap ? bl->cap * 2 : 4096;
        while (ncap < end)
            ncap *= 2;
        bl->data = realloc(bl->data, ncap);
        bl->cap = ncap;
    }
    if (aligned > bl->len)
        memset(bl->data + bl->len, 0, aligned - bl->len);
    if (n && src)
        memcpy(bl->data + aligned, src, n);
    else if (n)
        memset(bl->data + aligned, 0, n);
    bl->len = end;
    return aligned;
}

static uint32_t *parse_hex_words(const char *s, uint32_t *n_out)
{
    size_t cap = 16, n = 0;
    uint32_t *w = malloc(cap * sizeof(*w));
    const char *p = s;
    while (*p) {
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 16);
        if (end == p) {
            fprintf(stderr, "splice_pack: bad hex word list: %s\n", s);
            exit(1);
        }
        if (n == cap) {
            cap *= 2;
            w = realloc(w, cap * sizeof(*w));
        }
        w[n++] = (uint32_t)v;
        if (*end == ',')
            p = end + 1;
        else if (*end == '\0')
            break;
        else {
            fprintf(stderr, "splice_pack: bad separator in hex list: %s\n", s);
            exit(1);
        }
    }
    *n_out = (uint32_t)n;
    return w;
}

void splice_parse_spec(const char *path, struct spec *sp)
{
    memset(sp, 0, sizeof(*sp));
    size_t sz = 0;
    char *text = (char *)splice_read_all(path, &sz);
    char *line = text;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        while (*line && isspace((unsigned char)*line))
            line++;
        if (*line == '\0' || *line == '#') {
            line = nl ? nl + 1 : NULL;
            continue;
        }
        char kind = line[0];
        if (kind == 'E') {
            struct spec_entry e;
            memset(&e, 0, sizeof(e));
            unsigned long long va = 0;
            unsigned long sw = 0;
            if (sscanf(line + 1, "%255s %255s %llx %lx %255s", e.dylib, e.dsc_sym, &va, &sw, e.obj_sym) != 5) {
                fprintf(stderr, "splice_pack: bad E line: %s\n", line);
                exit(1);
            }
            if (!strcmp(e.dsc_sym, "-"))
                e.dsc_sym[0] = '\0';
            e.target_va = (uint64_t)va;
            e.stock_word = (uint32_t)sw;
            sp->entries = realloc(sp->entries, (sp->nentries + 1) * sizeof(*sp->entries));
            sp->entries[sp->nentries++] = e;
        } else if (kind == 'I') {
            struct spec_import im;
            memset(&im, 0, sizeof(im));
            unsigned long long va = 0;
            unsigned long sw = 0;
            long long add = 0;
            if (sscanf(line + 1, "%255s %255s %255s %llx %lx %lld", im.obj_sym, im.dylib, im.dsc_sym, &va, &sw, &add) !=
                6) {
                fprintf(stderr, "splice_pack: bad I line: %s\n", line);
                exit(1);
            }
            if (!strcmp(im.dsc_sym, "-"))
                im.dsc_sym[0] = '\0';
            im.target_va = (uint64_t)va;
            im.stock_word = (uint32_t)sw;
            im.addend = (int64_t)add;
            sp->imports = realloc(sp->imports, (sp->nimports + 1) * sizeof(*sp->imports));
            sp->imports[sp->nimports++] = im;
        } else if (kind == 'P') {
            struct spec_inplace ip;
            memset(&ip, 0, sizeof(ip));
            unsigned long long va = 0;
            unsigned long off = 0;
            char stock_s[4096], patch_s[4096];
            if (sscanf(line + 1, "%255s %255s %llx %lx %4095s %4095s", ip.dylib, ip.dsc_sym, &va, &off, stock_s,
                       patch_s) != 6) {
                fprintf(stderr, "splice_pack: bad P line: %s\n", line);
                exit(1);
            }
            if (!strcmp(ip.dsc_sym, "-"))
                ip.dsc_sym[0] = '\0';
            ip.target_va = (uint64_t)va;
            ip.offset = (uint32_t)off;
            uint32_t ns = 0, np = 0;
            ip.stock = parse_hex_words(stock_s, &ns);
            ip.patch = parse_hex_words(patch_s, &np);
            if (!ns || ns != np) {
                fprintf(stderr, "splice_pack: P line word count mismatch (%u vs %u)\n", ns, np);
                exit(1);
            }
            ip.nwords = ns;
            sp->inplace = realloc(sp->inplace, (sp->ninplace + 1) * sizeof(*sp->inplace));
            sp->inplace[sp->ninplace++] = ip;
        } else {
            fprintf(stderr, "splice_pack: unknown spec line: %s\n", line);
            exit(1);
        }
        line = nl ? nl + 1 : NULL;
    }
    free(text);
}

int splice_classify_section(const char *seg, const char *sect, uint64_t size)
{
    if (!strcmp(seg, "__LD") || !strcmp(seg, "__DWARF") || !strcmp(sect, "__eh_frame") ||
        !strcmp(sect, "__compact_unwind") || !strcmp(sect, "__objc_imageinfo"))
        return 0;
    if (!strcmp(seg, "__TEXT")) {
        if (!strcmp(sect, "__text") || !strcmp(sect, "__text_cold") || !strcmp(sect, "__text_startup"))
            return 1;
        if (!strcmp(sect, "__const") || !strcmp(sect, "__cstring") || !strcmp(sect, "__literal4") ||
            !strcmp(sect, "__literal8") || !strcmp(sect, "__literal16") || !strcmp(sect, "__rodata"))
            return 2;
        if (size == 0)
            return 0;
        fprintf(stderr, "splice_pack: unsupported __TEXT section %s,%s (size %llu)\n", seg, sect,
                (unsigned long long)size);
        exit(1);
    }
    if (size == 0)
        return 0;
    fprintf(stderr, "splice_pack: forbidden writable/non-__TEXT section %s,%s (size %llu)\n", seg, sect,
            (unsigned long long)size);
    exit(1);
}

int splice_cmp_entry(const void *a, const void *b)
{
    const struct a64x_splice_entry *x = a, *y = b;
    if (x->dylib_off != y->dylib_off)
        return x->dylib_off < y->dylib_off ? -1 : 1;
    if (x->sym_off != y->sym_off)
        return x->sym_off < y->sym_off ? -1 : 1;
    return x->target_va < y->target_va ? -1 : x->target_va > y->target_va;
}

int splice_cmp_import(const void *a, const void *b)
{
    const struct a64x_splice_import *x = a, *y = b;
    return x->insn_off < y->insn_off ? -1 : x->insn_off > y->insn_off;
}

int splice_cmp_reloc(const void *a, const void *b)
{
    const struct a64x_splice_reloc *x = a, *y = b;
    if (x->insn_off != y->insn_off)
        return x->insn_off < y->insn_off ? -1 : 1;
    return x->kind < y->kind ? -1 : x->kind > y->kind;
}

int splice_cmp_inplace(const void *a, const void *b)
{
    const struct a64x_splice_inplace *x = a, *y = b;
    if (x->dylib_off != y->dylib_off)
        return x->dylib_off < y->dylib_off ? -1 : 1;
    if (x->sym_off != y->sym_off)
        return x->sym_off < y->sym_off ? -1 : 1;
    if (x->target_va != y->target_va)
        return x->target_va < y->target_va ? -1 : 1;
    return x->offset < y->offset ? -1 : x->offset > y->offset;
}

void splice_write_bundle(const char *out_path, const struct a64x_splice_unit *units, uint32_t nunits,
                         const struct a64x_splice_entry *entries, uint32_t nentries,
                         const struct a64x_splice_import *imports, uint32_t nimports,
                         const struct a64x_splice_reloc *relocs, uint32_t nrelocs,
                         const struct a64x_splice_inplace *inplace, uint32_t ninplace, const struct strbuf *sb,
                         const struct blob *code)
{
    uint32_t strtab_pad = (sb->len + 7u) & ~7u;
    uint32_t code_pad = (code->len + 3u) & ~3u;
    uint64_t off = sizeof(struct a64x_splice_hdr);
    off += (uint64_t)nunits * sizeof(*units);
    off += (uint64_t)nentries * sizeof(*entries);
    off += (uint64_t)nimports * sizeof(*imports);
    off += (uint64_t)nrelocs * sizeof(*relocs);
    off += (uint64_t)ninplace * sizeof(*inplace);

    struct a64x_splice_hdr h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, A64X_SPLICE_MAGIC, 8);
    h.version = A64X_SPLICE_VERSION;
    h.nunits = nunits;
    h.nentries = nentries;
    h.nimports = nimports;
    h.nrelocs = nrelocs;
    h.ninplace = ninplace;
    h.strtab_off = (uint32_t)off;
    h.strtab_size = strtab_pad;
    h.code_off = (uint32_t)(off + strtab_pad);
    h.code_size = code_pad;
    h.total_size = off + strtab_pad + code_pad;

    uint8_t *buf = calloc(1, (size_t)h.total_size);
    if (!buf) {
        fprintf(stderr, "splice_pack: out of memory\n");
        exit(1);
    }
    uint64_t pos = 0;
    memcpy(buf + pos, &h, sizeof(h));
    pos += sizeof(h);
    if (nunits) {
        memcpy(buf + pos, units, (size_t)nunits * sizeof(*units));
        pos += (uint64_t)nunits * sizeof(*units);
    }
    if (nentries) {
        memcpy(buf + pos, entries, (size_t)nentries * sizeof(*entries));
        pos += (uint64_t)nentries * sizeof(*entries);
    }
    if (nimports) {
        memcpy(buf + pos, imports, (size_t)nimports * sizeof(*imports));
        pos += (uint64_t)nimports * sizeof(*imports);
    }
    if (nrelocs) {
        memcpy(buf + pos, relocs, (size_t)nrelocs * sizeof(*relocs));
        pos += (uint64_t)nrelocs * sizeof(*relocs);
    }
    if (ninplace) {
        memcpy(buf + pos, inplace, (size_t)ninplace * sizeof(*inplace));
        pos += (uint64_t)ninplace * sizeof(*inplace);
    }
    if (sb->len)
        memcpy(buf + h.strtab_off, sb->data, sb->len);
    if (code->len)
        memcpy(buf + h.code_off, code->data, code->len);

    struct a64x_splice_bundle chk;
    char err[256];
    if (a64x_splice_open(buf, (size_t)h.total_size, &chk, err, sizeof(err)) != 0) {
        fprintf(stderr, "splice_pack: self-check failed: %s\n", err);
        exit(1);
    }

    FILE *f = fopen(out_path, "wb");
    if (!f || fwrite(buf, 1, (size_t)h.total_size, f) != (size_t)h.total_size || fclose(f) != 0) {
        fprintf(stderr, "splice_pack: write %s failed\n", out_path);
        exit(1);
    }
    free(buf);
}
