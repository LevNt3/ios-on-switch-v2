#include "splice_pack_io.h"

#include "../a64x/a64x.h"
#include "../macho/macho.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LC_SEGMENT_64 0x19u
#define LC_SYMTAB     0x02u

#define ARM64_RELOC_UNSIGNED   0u
#define ARM64_RELOC_SUBTRACTOR 1u
#define ARM64_RELOC_BRANCH26   2u
#define ARM64_RELOC_PAGE21     3u
#define ARM64_RELOC_PAGEOFF12  4u
#define ARM64_RELOC_ADDEND     10u

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static void wr32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

struct obj_sect {
    char seg[17], sect[17];
    uint64_t addr, size;
    uint32_t fileoff, align, reloff, nreloc, flags;
    int kind; /* 0=ignore, 1=text, 2=rodata */
    uint32_t out_off;
};

struct obj_sym {
    const char *name;
    uint8_t type, sect;
    uint64_t value;
};

static int cmd_pack(int argc, char **argv)
{
    const char *name = NULL, *spec_path = NULL, *obj_path = NULL, *out_path = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc)
            name = argv[++i];
        else if (!strcmp(argv[i], "--spec") && i + 1 < argc)
            spec_path = argv[++i];
        else if (!strcmp(argv[i], "--obj") && i + 1 < argc)
            obj_path = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc)
            out_path = argv[++i];
    }
    if (!name || !spec_path || !out_path) {
        fprintf(stderr, "usage: splice_pack pack --name NAME --spec SPEC [--obj OBJ] --out OUT\n");
        return 1;
    }

    struct spec sp;
    splice_parse_spec(spec_path, &sp);

    struct strbuf sb = {0};
    struct blob code = {0};
    struct a64x_splice_unit unit = {0};
    struct a64x_splice_entry *entries = NULL;
    uint32_t nentries = 0;
    struct a64x_splice_import *imports = NULL;
    uint32_t nimports = 0;
    struct a64x_splice_reloc *relocs = NULL;
    uint32_t nrelocs = 0;
    bool has_unit = false;

    if (obj_path) {
        size_t osz = 0;
        uint8_t *obj = splice_read_all(obj_path, &osz);
        if (osz < 32 || rd32(obj) != A64X_MH_MAGIC_64 || rd32(obj + 12) != 1u) {
            fprintf(stderr, "splice_pack: %s is not an arm64 MH_OBJECT\n", obj_path);
            return 1;
        }
        uint32_t ncmds = rd32(obj + 16);
        uint32_t symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
        struct obj_sect *sects = NULL;
        uint32_t nsects = 0;

        uint64_t pos = 32;
        for (uint32_t c = 0; c < ncmds; c++) {
            uint32_t cmd = rd32(obj + pos), cmdsize = rd32(obj + pos + 4);
            if (cmd == LC_SEGMENT_64) {
                uint32_t ns = rd32(obj + pos + 64);
                sects = realloc(sects, (nsects + ns) * sizeof(*sects));
                for (uint32_t k = 0; k < ns; k++) {
                    const uint8_t *s = obj + pos + 72 + 80ull * k;
                    struct obj_sect *os = &sects[nsects++];
                    memset(os, 0, sizeof(*os));
                    memcpy(os->sect, s, 16);
                    memcpy(os->seg, s + 16, 16);
                    os->addr = rd64(s + 32);
                    os->size = rd64(s + 40);
                    os->fileoff = rd32(s + 48);
                    os->align = rd32(s + 52);
                    os->reloff = rd32(s + 56);
                    os->nreloc = rd32(s + 60);
                    os->flags = rd32(s + 64);
                    os->kind = splice_classify_section(os->seg, os->sect, os->size);
                }
            } else if (cmd == LC_SYMTAB) {
                symoff = rd32(obj + pos + 8);
                nsyms = rd32(obj + pos + 12);
                stroff = rd32(obj + pos + 16);
                strsize = rd32(obj + pos + 20);
            }
            pos += cmdsize;
        }

        struct obj_sym *syms = calloc(nsyms ? nsyms : 1, sizeof(*syms));
        for (uint32_t i = 0; i < nsyms; i++) {
            const uint8_t *n = obj + symoff + 16ull * i;
            uint32_t strx = rd32(n);
            syms[i].name = strx < strsize ? (const char *)(obj + stroff + strx) : "";
            syms[i].type = n[4];
            syms[i].sect = n[5];
            syms[i].value = rd64(n + 8);
        }

        uint32_t max_align = 16;
        uint32_t unit_base = code.len;
        for (int pass = 1; pass <= 2; pass++) {
            for (uint32_t i = 0; i < nsects; i++) {
                if (sects[i].kind != pass || sects[i].size == 0)
                    continue;
                uint32_t al = sects[i].align < 12 ? (1u << sects[i].align) : 4096u;
                if (al < 4)
                    al = 4;
                if (al > max_align)
                    max_align = al;
                uint32_t rel_base = blob_append(&code, obj + sects[i].fileoff, (uint32_t)sects[i].size, al);
                sects[i].out_off = rel_base - unit_base;
            }
            if (pass == 1) {
                uint32_t aligned = (code.len + 15u) & ~15u;
                if (aligned > code.len)
                    blob_append(&code, NULL, aligned - code.len, 1);
                unit.text_size = code.len - unit_base;
            }
        }
        uint32_t tot_aligned = (code.len + 15u) & ~15u;
        if (tot_aligned > code.len)
            blob_append(&code, NULL, tot_aligned - code.len, 1);
        unit.name_off = strbuf_add(&sb, name);
        unit.code_off = unit_base;
        unit.total_size = code.len - unit_base;
        unit.align = max_align;

        for (uint32_t si = 0; si < nsects; si++) {
            if (sects[si].kind == 0 || sects[si].nreloc == 0)
                continue;
            int64_t pending_addend = 0;
            bool has_addend = false;
            uint32_t addend_addr = 0;
            for (uint32_t ri = 0; ri < sects[si].nreloc; ri++) {
                const uint8_t *rp = obj + sects[si].reloff + 8ull * ri;
                uint32_t r_addr = rd32(rp);
                uint32_t r_info = rd32(rp + 4);
                uint32_t r_sym = r_info & 0x00FFFFFFu;
                uint32_t r_extern = (r_info >> 27) & 1u;
                uint32_t r_type = (r_info >> 28) & 0xFu;

                if (r_type == ARM64_RELOC_ADDEND) {
                    pending_addend = ((int32_t)(r_sym << 8)) >> 8;
                    has_addend = true;
                    addend_addr = r_addr;
                    continue;
                }
                int64_t addend = (has_addend && addend_addr == r_addr) ? pending_addend : 0;
                has_addend = false;
                uint32_t insn_off = sects[si].out_off + r_addr;

                if (sects[si].kind == 2 && r_type == ARM64_RELOC_SUBTRACTOR && ri + 1 < sects[si].nreloc) {
                    const uint8_t *rp2 = obj + sects[si].reloff + 8ull * (ri + 1);
                    uint32_t r2_addr = rd32(rp2), r2_info = rd32(rp2 + 4);
                    uint32_t r2_sym = r2_info & 0x00FFFFFFu, r2_ext = (r2_info >> 27) & 1u,
                             r2_type = (r2_info >> 28) & 0xFu;
                    if (r2_addr == r_addr && r2_type == ARM64_RELOC_UNSIGNED && r_extern && r2_ext && r_sym < nsyms &&
                        r2_sym < nsyms && syms[r_sym].sect > 0 && syms[r2_sym].sect > 0) {
                        uint32_t sa = syms[r2_sym].sect - 1, sb_i = syms[r_sym].sect - 1;
                        int64_t va_a = (int64_t)sects[sa].out_off + (int64_t)(syms[r2_sym].value - sects[sa].addr);
                        int64_t va_b = (int64_t)sects[sb_i].out_off + (int64_t)(syms[r_sym].value - sects[sb_i].addr);
                        uint32_t len_log = (r2_info >> 25) & 3u;
                        if (len_log == 2) {
                            int32_t orig = (int32_t)rd32(code.data + unit_base + insn_off);
                            wr32(code.data + unit_base + insn_off, (uint32_t)(orig + (int32_t)(va_a - va_b)));
                            ri++;
                            continue;
                        }
                    }
                }

                if (sects[si].kind != 1) {
                    fprintf(stderr, "splice_pack: unsupported reloc type %u in rodata section %s\n", r_type,
                            sects[si].sect);
                    return 1;
                }

                if (!r_extern) {
                    fprintf(stderr, "splice_pack: unexpected non-extern reloc type %u at +%x\n", r_type, insn_off);
                    return 1;
                }
                if (r_sym >= nsyms) {
                    fprintf(stderr, "splice_pack: reloc sym index %u out of range\n", r_sym);
                    return 1;
                }
                const struct obj_sym *sym = &syms[r_sym];
                bool undef = (sym->type & 0x0Eu) == 0u;
                uint32_t insn = rd32(code.data + unit_base + insn_off);

                if (r_type == ARM64_RELOC_BRANCH26) {
                    bool is_call = (insn & 0xFC000000u) == 0x94000000u;
                    if (!is_call && (insn & 0xFC000000u) != 0x14000000u) {
                        fprintf(stderr, "splice_pack: BRANCH26 at +%x is not B/BL (%08x)\n", insn_off, insn);
                        return 1;
                    }
                    if (undef) {
                        const struct spec_import *found = NULL;
                        for (size_t k = 0; k < sp.nimports; k++)
                            if (!strcmp(sp.imports[k].obj_sym, sym->name)) {
                                found = &sp.imports[k];
                                break;
                            }
                        if (!found) {
                            fprintf(stderr, "splice_pack: undeclared external symbol '%s' referenced at +%x\n",
                                    sym->name, insn_off);
                            return 1;
                        }
                        /* Canonicalize branch imm26 to 0 (patched at plan time). */
                        wr32(code.data + unit_base + insn_off, is_call ? 0x94000000u : 0x14000000u);
                        imports = realloc(imports, (nimports + 1) * sizeof(*imports));
                        imports[nimports++] = (struct a64x_splice_import){
                            strbuf_add(&sb, found->dylib),
                            strbuf_add(&sb, found->dsc_sym),
                            found->target_va,
                            found->addend + addend,
                            found->stock_word,
                            insn_off,
                            is_call ? 1u : 0u,
                            0,
                        };
                    } else {
                        if (sym->sect == 0 || sym->sect > nsects || sects[sym->sect - 1].kind != 1) {
                            fprintf(stderr, "splice_pack: internal branch to non-text symbol '%s'\n", sym->name);
                            return 1;
                        }
                        const struct obj_sect *ts = &sects[sym->sect - 1];
                        int64_t target = (int64_t)ts->out_off + (int64_t)(sym->value - ts->addr) + addend;
                        uint32_t patched = 0;
                        if (target < 0 || (uint64_t)target >= unit.text_size ||
                            !a64x_splice_patch_branch26(insn_off, (uint64_t)target, is_call, &patched)) {
                            fprintf(stderr, "splice_pack: internal branch reloc out of range for '%s'\n", sym->name);
                            return 1;
                        }
                        wr32(code.data + unit_base + insn_off, patched);
                    }
                } else if (r_type == ARM64_RELOC_PAGE21 || r_type == ARM64_RELOC_PAGEOFF12) {
                    if (undef) {
                        const struct spec_import *found = NULL;
                        for (size_t k = 0; k < sp.nimports; k++)
                            if (!strcmp(sp.imports[k].obj_sym, sym->name)) {
                                found = &sp.imports[k];
                                break;
                            }
                        if (!found) {
                            fprintf(stderr, "splice_pack: undeclared external data/symbol '%s' referenced at +%x\n",
                                    sym->name, insn_off);
                            return 1;
                        }
                        uint32_t canon = 0;
                        bool ok = r_type == ARM64_RELOC_PAGE21 ? a64x_splice_patch_adrp(insn, 0, 0, &canon)
                                                               : a64x_splice_patch_pageoff12(insn, 0, &canon);
                        if (!ok) {
                            fprintf(stderr, "splice_pack: unexpected instruction %08x for ext reloc %u at +%x\n", insn,
                                    r_type, insn_off);
                            return 1;
                        }
                        wr32(code.data + unit_base + insn_off, canon);
                        imports = realloc(imports, (nimports + 1) * sizeof(*imports));
                        imports[nimports++] = (struct a64x_splice_import){
                            strbuf_add(&sb, found->dylib),
                            strbuf_add(&sb, found->dsc_sym),
                            found->target_va,
                            found->addend + addend,
                            found->stock_word,
                            insn_off,
                            r_type == ARM64_RELOC_PAGE21 ? A64X_SPLICE_IMP_PAGE21 : A64X_SPLICE_IMP_PAGEOFF12,
                            0,
                        };
                        continue;
                    }
                    if (sym->sect == 0 || sym->sect > nsects || sects[sym->sect - 1].kind == 0) {
                        fprintf(stderr, "splice_pack: PAGE21/PAGEOFF12 to ignored symbol '%s'\n", sym->name);
                        return 1;
                    }
                    const struct obj_sect *ts = &sects[sym->sect - 1];
                    int64_t target = (int64_t)ts->out_off + (int64_t)(sym->value - ts->addr) + addend;
                    if (target < 0 || (uint64_t)target >= unit.total_size) {
                        fprintf(stderr, "splice_pack: PAGE21/PAGEOFF12 target out of range for '%s'\n", sym->name);
                        return 1;
                    }
                    /* Canonicalize immediate to 0 (patched once island VA is chosen). */
                    uint32_t canon = 0;
                    bool ok = r_type == ARM64_RELOC_PAGE21 ? a64x_splice_patch_adrp(insn, 0, 0, &canon)
                                                           : a64x_splice_patch_pageoff12(insn, 0, &canon);
                    if (!ok) {
                        fprintf(stderr, "splice_pack: unexpected instruction %08x for reloc %u at +%x\n", insn, r_type,
                                insn_off);
                        return 1;
                    }
                    wr32(code.data + unit_base + insn_off, canon);
                    relocs = realloc(relocs, (nrelocs + 1) * sizeof(*relocs));
                    relocs[nrelocs++] = (struct a64x_splice_reloc){
                        insn_off,
                        (uint32_t)target,
                        r_type == ARM64_RELOC_PAGE21 ? A64X_SPLICE_RELOC_PAGE21 : A64X_SPLICE_RELOC_PAGEOFF12,
                        0,
                    };
                } else {
                    fprintf(stderr, "splice_pack: unsupported ARM64 reloc type %u at +%x (sym '%s')\n", r_type,
                            insn_off, sym->name);
                    return 1;
                }
            }
        }

        for (size_t i = 0; i < sp.nentries; i++) {
            const struct spec_entry *se = &sp.entries[i];
            uint32_t found_off = UINT32_MAX;
            for (uint32_t j = 0; j < nsyms; j++) {
                if ((syms[j].type & 0x0Eu) != 0x0Eu || syms[j].sect == 0 || syms[j].sect > nsects)
                    continue;
                if (!strcmp(syms[j].name, se->obj_sym)) {
                    const struct obj_sect *ts = &sects[syms[j].sect - 1];
                    if (ts->kind != 1) {
                        fprintf(stderr, "splice_pack: entry '%s' is not in __text\n", se->obj_sym);
                        return 1;
                    }
                    found_off = ts->out_off + (uint32_t)(syms[j].value - ts->addr);
                    break;
                }
            }
            if (found_off == UINT32_MAX) {
                fprintf(stderr, "splice_pack: entry symbol '%s' not found in %s\n", se->obj_sym, obj_path);
                return 1;
            }
            entries = realloc(entries, (nentries + 1) * sizeof(*entries));
            entries[nentries++] = (struct a64x_splice_entry){
                strbuf_add(&sb, se->dylib),
                strbuf_add(&sb, se->dsc_sym),
                se->target_va,
                se->stock_word,
                found_off,
                0,
                0,
            };
        }

        for (uint32_t o = 0; o < unit.text_size; o += 4) {
            uint32_t w = rd32(code.data + unit_base + o);
            enum a64x_class c = a64x_classify(w);
            if (c != A64X_OK) {
                fprintf(stderr, "splice_pack: %s: non-ARMv8.0 word %08x (%s) at __text+0x%x\n", name, w,
                        a64x_class_name(c), o);
                return 1;
            }
        }

        qsort(entries, nentries, sizeof(*entries), splice_cmp_entry);
        qsort(imports, nimports, sizeof(*imports), splice_cmp_import);
        qsort(relocs, nrelocs, sizeof(*relocs), splice_cmp_reloc);
        unit.first_entry = 0;
        unit.nentries = nentries;
        unit.first_import = 0;
        unit.nimports = nimports;
        unit.first_reloc = 0;
        unit.nrelocs = nrelocs;
        has_unit = nentries > 0;

        free(syms);
        free(sects);
        free(obj);
    }

    struct a64x_splice_inplace *inplace = NULL;
    uint32_t ninplace = 0;
    for (size_t i = 0; i < sp.ninplace; i++) {
        const struct spec_inplace *ip = &sp.inplace[i];
        for (uint32_t k = 0; k < ip->nwords; k++) {
            enum a64x_class c = a64x_classify(ip->patch[k]);
            if (c != A64X_OK) {
                fprintf(stderr, "splice_pack: %s: inplace patch word %08x (%s) is not ARMv8.0\n", name, ip->patch[k],
                        a64x_class_name(c));
                return 1;
            }
        }
        uint32_t stock_off = blob_append(&code, ip->stock, 4u * ip->nwords, 4);
        uint32_t patch_off = blob_append(&code, ip->patch, 4u * ip->nwords, 4);
        inplace = realloc(inplace, (ninplace + 1) * sizeof(*inplace));
        inplace[ninplace++] = (struct a64x_splice_inplace){
            strbuf_add(&sb, ip->dylib),
            strbuf_add(&sb, ip->dsc_sym),
            ip->target_va,
            ip->offset,
            ip->nwords,
            stock_off,
            patch_off,
            0,
            0,
        };
    }
    qsort(inplace, ninplace, sizeof(*inplace), splice_cmp_inplace);

    splice_write_bundle(out_path, has_unit ? &unit : NULL, has_unit ? 1u : 0u, entries, nentries, imports, nimports,
                        relocs, nrelocs, inplace, ninplace, &sb, &code);
    return 0;
}

struct loaded_unit {
    struct a64x_splice_bundle b;
    uint8_t *raw;
    const char *sort_key;
};

static int cmp_loaded(const void *a, const void *b)
{
    const struct loaded_unit *x = a, *y = b;
    return strcmp(x->sort_key, y->sort_key);
}

static int cmd_merge(int argc, char **argv)
{
    const char *out_path = NULL;
    const char **inputs = calloc((size_t)argc, sizeof(*inputs));
    int ninputs = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc)
            out_path = argv[++i];
        else
            inputs[ninputs++] = argv[i];
    }
    if (!out_path) {
        fprintf(stderr, "usage: splice_pack merge --out OUT UNIT1.a64xsplice ...\n");
        return 1;
    }

    struct loaded_unit *ls = calloc((size_t)(ninputs ? ninputs : 1), sizeof(*ls));
    for (int i = 0; i < ninputs; i++) {
        size_t sz = 0;
        ls[i].raw = splice_read_all(inputs[i], &sz);
        char err[256];
        if (a64x_splice_open(ls[i].raw, sz, &ls[i].b, err, sizeof(err)) != 0) {
            fprintf(stderr, "splice_pack: %s: %s\n", inputs[i], err);
            return 1;
        }
        const char *bn = strrchr(inputs[i], '/');
        ls[i].sort_key =
            ls[i].b.nunits ? a64x_splice_str(&ls[i].b, ls[i].b.units[0].name_off) : (bn ? bn + 1 : inputs[i]);
    }
    qsort(ls, (size_t)ninputs, sizeof(*ls), cmp_loaded);

    struct strbuf sb = {0};
    struct blob code = {0};
    struct a64x_splice_unit *units = NULL;
    uint32_t nunits = 0;
    struct a64x_splice_entry *entries = NULL;
    uint32_t nentries = 0;
    struct a64x_splice_import *imports = NULL;
    uint32_t nimports = 0;
    struct a64x_splice_reloc *relocs = NULL;
    uint32_t nrelocs = 0;
    struct a64x_splice_inplace *inplace = NULL;
    uint32_t ninplace = 0;

    for (int i = 0; i < ninputs; i++) {
        const struct a64x_splice_bundle *b = &ls[i].b;
        for (uint32_t ui = 0; ui < b->nunits; ui++) {
            const struct a64x_splice_unit *su = &b->units[ui];
            const char *uname = a64x_splice_str(b, su->name_off);
            for (uint32_t k = 0; k < nunits; k++) {
                if (!strcmp(sb.data + units[k].name_off, uname)) {
                    fprintf(stderr, "splice_pack: duplicate unit name '%s'\n", uname);
                    return 1;
                }
            }
            struct a64x_splice_unit du = *su;
            du.name_off = strbuf_add(&sb, uname);
            du.code_off = blob_append(&code, b->code + su->code_off, su->total_size, 16);
            du.first_entry = nentries;
            for (uint32_t j = 0; j < su->nentries; j++) {
                struct a64x_splice_entry e = b->entries[su->first_entry + j];
                e.dylib_off = strbuf_add(&sb, a64x_splice_str(b, e.dylib_off));
                e.sym_off = strbuf_add(&sb, a64x_splice_str(b, e.sym_off));
                entries = realloc(entries, (nentries + 1) * sizeof(*entries));
                entries[nentries++] = e;
            }
            du.first_import = nimports;
            for (uint32_t j = 0; j < su->nimports; j++) {
                struct a64x_splice_import im = b->imports[su->first_import + j];
                im.dylib_off = strbuf_add(&sb, a64x_splice_str(b, im.dylib_off));
                im.sym_off = strbuf_add(&sb, a64x_splice_str(b, im.sym_off));
                imports = realloc(imports, (nimports + 1) * sizeof(*imports));
                imports[nimports++] = im;
            }
            du.first_reloc = nrelocs;
            for (uint32_t j = 0; j < su->nrelocs; j++) {
                relocs = realloc(relocs, (nrelocs + 1) * sizeof(*relocs));
                relocs[nrelocs++] = b->relocs[su->first_reloc + j];
            }
            units = realloc(units, (nunits + 1) * sizeof(*units));
            units[nunits++] = du;
        }
        for (uint32_t j = 0; j < b->ninplace; j++) {
            struct a64x_splice_inplace ip = b->inplace[j];
            ip.dylib_off = strbuf_add(&sb, a64x_splice_str(b, ip.dylib_off));
            ip.sym_off = strbuf_add(&sb, a64x_splice_str(b, ip.sym_off));
            ip.stock_off = blob_append(&code, b->code + ip.stock_off, 4u * ip.nwords, 4);
            ip.patch_off = blob_append(&code, b->code + ip.patch_off, 4u * ip.nwords, 4);
            inplace = realloc(inplace, (ninplace + 1) * sizeof(*inplace));
            inplace[ninplace++] = ip;
        }
    }
    qsort(inplace, ninplace, sizeof(*inplace), splice_cmp_inplace);

    splice_write_bundle(out_path, units, nunits, entries, nentries, imports, nimports, relocs, nrelocs, inplace,
                        ninplace, &sb, &code);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: splice_pack (pack|merge) ...\n");
        return 1;
    }
    if (!strcmp(argv[1], "pack"))
        return cmd_pack(argc - 2, argv + 2);
    if (!strcmp(argv[1], "merge"))
        return cmd_merge(argc - 2, argv + 2);
    fprintf(stderr, "splice_pack: unknown command '%s'\n", argv[1]);
    return 1;
}
