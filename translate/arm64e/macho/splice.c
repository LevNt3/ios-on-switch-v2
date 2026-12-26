#include "splice.h"

#include "../a64x/a64x.h"
#include "macho_util.h"

#include <string.h>

#define fail a64x_fail

static bool valid_str(const struct a64x_splice_bundle *b, uint32_t off)
{
    return off < b->strtab_size && memchr(b->strtab + off, '\0', b->strtab_size - off) != NULL;
}

const char *a64x_splice_str(const struct a64x_splice_bundle *b, uint32_t off)
{
    return valid_str(b, off) ? b->strtab + off : "";
}

int a64x_splice_open(const uint8_t *buf, size_t size, struct a64x_splice_bundle *b, char *err, size_t errlen)
{
    memset(b, 0, sizeof(*b));
    if (size < sizeof(struct a64x_splice_hdr))
        return fail(err, errlen, "splice bundle too small");

    struct a64x_splice_hdr h;
    memcpy(&h, buf, sizeof(h));
    if (memcmp(h.magic, A64X_SPLICE_MAGIC, 8) || h.version != A64X_SPLICE_VERSION)
        return fail(err, errlen, "bad splice bundle magic or version");
    if (h.total_size != size)
        return fail(err, errlen, "splice bundle size mismatch");

    uint64_t off = sizeof(h);
    uint64_t units_off = off;
    if (h.nunits > (size - off) / sizeof(struct a64x_splice_unit))
        return fail(err, errlen, "splice units table out of bounds");
    off += (uint64_t)h.nunits * sizeof(struct a64x_splice_unit);

    uint64_t entries_off = off;
    if (h.nentries > (size - off) / sizeof(struct a64x_splice_entry))
        return fail(err, errlen, "splice entries table out of bounds");
    off += (uint64_t)h.nentries * sizeof(struct a64x_splice_entry);

    uint64_t imports_off = off;
    if (h.nimports > (size - off) / sizeof(struct a64x_splice_import))
        return fail(err, errlen, "splice imports table out of bounds");
    off += (uint64_t)h.nimports * sizeof(struct a64x_splice_import);

    uint64_t relocs_off = off;
    if (h.nrelocs > (size - off) / sizeof(struct a64x_splice_reloc))
        return fail(err, errlen, "splice relocs table out of bounds");
    off += (uint64_t)h.nrelocs * sizeof(struct a64x_splice_reloc);

    uint64_t inplace_off = off;
    if (h.ninplace > (size - off) / sizeof(struct a64x_splice_inplace))
        return fail(err, errlen, "splice inplace table out of bounds");
    off += (uint64_t)h.ninplace * sizeof(struct a64x_splice_inplace);

    if (h.strtab_off < off || h.strtab_off > size || h.strtab_size > size - h.strtab_off ||
        h.code_off < (uint64_t)h.strtab_off + h.strtab_size || h.code_off > size || h.code_size > size - h.code_off ||
        (h.code_off & 3u) != 0 || (h.code_size & 3u) != 0)
        return fail(err, errlen, "splice strtab or code blob out of bounds");

    b->nunits = h.nunits;
    b->nentries = h.nentries;
    b->nimports = h.nimports;
    b->nrelocs = h.nrelocs;
    b->ninplace = h.ninplace;
    b->units = (const struct a64x_splice_unit *)(const void *)(buf + units_off);
    b->entries = (const struct a64x_splice_entry *)(const void *)(buf + entries_off);
    b->imports = (const struct a64x_splice_import *)(const void *)(buf + imports_off);
    b->relocs = (const struct a64x_splice_reloc *)(const void *)(buf + relocs_off);
    b->inplace = (const struct a64x_splice_inplace *)(const void *)(buf + inplace_off);
    b->strtab = (const char *)(buf + h.strtab_off);
    b->strtab_size = h.strtab_size;
    b->code = buf + h.code_off;
    b->code_size = h.code_size;

    for (uint32_t i = 0; i < b->nunits; i++) {
        const struct a64x_splice_unit *u = &b->units[i];
        if (!valid_str(b, u->name_off))
            return fail(err, errlen, "splice unit %u has invalid name", i);
        if ((u->code_off & 3u) || (u->text_size & 3u) || (u->total_size & 3u) || u->text_size > u->total_size ||
            u->code_off > b->code_size || u->total_size > b->code_size - u->code_off)
            return fail(err, errlen, "splice unit %u code range out of bounds", i);
        if (u->first_entry > b->nentries || u->nentries > b->nentries - u->first_entry ||
            u->first_import > b->nimports || u->nimports > b->nimports - u->first_import ||
            u->first_reloc > b->nrelocs || u->nrelocs > b->nrelocs - u->first_reloc)
            return fail(err, errlen, "splice unit %u table range out of bounds", i);
        for (uint32_t j = 0; j < u->nentries; j++) {
            const struct a64x_splice_entry *e = &b->entries[u->first_entry + j];
            if (!valid_str(b, e->dylib_off) || !valid_str(b, e->sym_off))
                return fail(err, errlen, "splice entry %u has invalid string", u->first_entry + j);
            if ((e->code_off & 3u) || e->code_off >= u->text_size)
                return fail(err, errlen, "splice entry %u offset out of bounds", u->first_entry + j);
        }
        for (uint32_t j = 0; j < u->nimports; j++) {
            const struct a64x_splice_import *imp = &b->imports[u->first_import + j];
            if (!valid_str(b, imp->dylib_off) || !valid_str(b, imp->sym_off))
                return fail(err, errlen, "splice import %u has invalid string", u->first_import + j);
            if ((imp->insn_off & 3u) || imp->insn_off >= u->text_size)
                return fail(err, errlen, "splice import %u offset out of bounds", u->first_import + j);
            if (imp->is_call > A64X_SPLICE_IMP_PAGEOFF12)
                return fail(err, errlen, "splice import %u has unknown kind %u", u->first_import + j, imp->is_call);
        }
        for (uint32_t j = 0; j < u->nrelocs; j++) {
            const struct a64x_splice_reloc *r = &b->relocs[u->first_reloc + j];
            if ((r->insn_off & 3u) || r->insn_off >= u->text_size || r->target_off >= u->total_size)
                return fail(err, errlen, "splice reloc %u out of bounds", u->first_reloc + j);
            if (r->kind < A64X_SPLICE_RELOC_PAGE21 || r->kind > A64X_SPLICE_RELOC_ADR21)
                return fail(err, errlen, "splice reloc %u has unknown kind %u", u->first_reloc + j, r->kind);
        }
        for (uint32_t o = 0; o < u->text_size; o += 4) {
            uint32_t w;
            memcpy(&w, b->code + u->code_off + o, 4);
            if (a64x_classify(w) != A64X_OK)
                return fail(err, errlen, "splice unit %s word at +%u (%08x) is not ARMv8.0",
                            a64x_splice_str(b, u->name_off), o, w);
        }
    }

    for (uint32_t i = 0; i < b->ninplace; i++) {
        const struct a64x_splice_inplace *ip = &b->inplace[i];
        if (!valid_str(b, ip->dylib_off) || !valid_str(b, ip->sym_off))
            return fail(err, errlen, "splice inplace %u has invalid string", i);
        if (!ip->nwords || (ip->offset & 3u) || (ip->stock_off & 3u) || (ip->patch_off & 3u) ||
            ip->nwords > (b->code_size - ip->stock_off) / 4 || ip->nwords > (b->code_size - ip->patch_off) / 4)
            return fail(err, errlen, "splice inplace %u out of bounds", i);
        for (uint32_t k = 0; k < ip->nwords; k++) {
            uint32_t w;
            memcpy(&w, b->code + ip->patch_off + 4ull * k, 4);
            if (a64x_classify(w) != A64X_OK)
                return fail(err, errlen, "splice inplace %u word %u (%08x) is not ARMv8.0", i, k, w);
        }
    }
    return 0;
}

bool a64x_splice_patch_adrp(uint32_t insn, uint64_t pc, uint64_t target, uint32_t *out)
{
    if ((insn & 0x9F000000u) != 0x90000000u)
        return false;
    int64_t delta = ((int64_t)(target & ~4095ull) - (int64_t)(pc & ~4095ull)) >> 12;
    if (delta < -(1ll << 20) || delta >= (1ll << 20))
        return false;
    uint32_t imm = (uint32_t)delta;
    uint32_t immlo = (imm & 3u) << 29;
    uint32_t immhi = ((imm >> 2) & 0x7FFFFu) << 5;
    *out = (insn & 0x9F00001Fu) | immlo | immhi;
    return true;
}

bool a64x_splice_patch_adr(uint32_t insn, uint64_t pc, uint64_t target, uint32_t *out)
{
    if ((insn & 0x9F000000u) != 0x10000000u)
        return false;
    int64_t delta = (int64_t)(target - pc);
    if (delta < -(1ll << 20) || delta >= (1ll << 20))
        return false;
    uint32_t imm = (uint32_t)delta;
    uint32_t immlo = (imm & 3u) << 29;
    uint32_t immhi = ((imm >> 2) & 0x7FFFFu) << 5;
    *out = (insn & 0x9F00001Fu) | immlo | immhi;
    return true;
}

bool a64x_splice_patch_pageoff12(uint32_t insn, uint64_t target, uint32_t *out)
{
    uint32_t pageoff = (uint32_t)(target & 4095u);
    /* ADD (immediate, 64-bit, sh=0) */
    if ((insn & 0xFFC00000u) == 0x91000000u) {
        *out = (insn & 0xFFC003FFu) | (pageoff << 10);
        return true;
    }
    /* Load/store register (unsigned immediate): GPR or SIMD&FP */
    if ((insn & 0x3B000000u) == 0x39000000u) {
        uint32_t size = (insn >> 30) & 3u;
        uint32_t v = (insn >> 26) & 1u;
        uint32_t opc = (insn >> 22) & 3u;
        uint32_t shift = (v && size == 0 && (opc & 2u)) ? 4u : size;
        if (pageoff & ((1u << shift) - 1u))
            return false;
        *out = (insn & 0xFFC003FFu) | ((pageoff >> shift) << 10);
        return true;
    }
    return false;
}

bool a64x_splice_patch_branch26(uint64_t pc, uint64_t target, bool is_call, uint32_t *out)
{
    int64_t diff = (int64_t)(target - pc);
    if ((diff & 3) || diff < -(1ll << 27) || diff >= (1ll << 27))
        return false;
    uint32_t imm26 = (uint32_t)((diff >> 2) & 0x3FFFFFFu);
    *out = (is_call ? 0x94000000u : 0x14000000u) | imm26;
    return true;
}

static bool read_uleb(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out)
{
    uint64_t v = 0;
    int sh = 0;
    while (*pos < len) {
        uint8_t b = buf[(*pos)++];
        if (sh == 63 && b > 1u)
            return false;
        v |= (uint64_t)(b & 0x7Fu) << sh;
        if (!(b & 0x80u)) {
            *out = v;
            return true;
        }
        sh += 7;
        if (sh >= 64)
            return false;
    }
    return false;
}

bool a64x_macho_find_export(const uint8_t *trie, size_t trie_size, uint64_t image_base, const char *sym,
                            uint64_t *va_out)
{
    if (!trie || !trie_size || !sym || !*sym)
        return false;
    size_t node = 0;
    const char *rem = sym;
    for (int depth = 0; depth < 256; depth++) {
        size_t p = node;
        uint64_t tsize = 0;
        if (!read_uleb(trie, trie_size, &p, &tsize) || tsize > trie_size - p)
            return false;
        if (*rem == '\0') {
            if (!tsize)
                return false;
            size_t tp = p;
            uint64_t flags = 0, off = 0;
            if (!read_uleb(trie, p + (size_t)tsize, &tp, &flags))
                return false;
            if (flags & 0x08u)
                return false;
            if (!read_uleb(trie, p + (size_t)tsize, &tp, &off))
                return false;
            *va_out = image_base + off;
            return true;
        }
        p += (size_t)tsize;
        if (p >= trie_size)
            return false;
        uint8_t nchild = trie[p++];
        bool matched = false;
        for (uint8_t i = 0; i < nchild; i++) {
            size_t es = p;
            while (p < trie_size && trie[p] != 0)
                p++;
            if (p >= trie_size)
                return false;
            size_t elen = p - es;
            p++;
            uint64_t child = 0;
            if (!read_uleb(trie, trie_size, &p, &child))
                return false;
            if (elen > 0 && strncmp(rem, (const char *)(trie + es), elen) == 0) {
                rem += elen;
                if (child >= trie_size)
                    return false;
                node = (size_t)child;
                matched = true;
                break;
            }
        }
        if (!matched)
            return false;
    }
    return false;
}
