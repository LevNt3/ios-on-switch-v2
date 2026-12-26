/*
 * The words of a slice's executable segment that something enters other than by falling into them. Offline stub
 * placement must stay off them: a dead PAC check is a hole only while nothing branches into its freed words.
 */
#include "macho_util.h"
#include "pretranslate.h"

#include <stdlib.h>
#include <string.h>

#define rd32 a64x_rd32

static void mark(struct a64x_pt_mark_ctx *e, uint64_t va)
{
    a64x_macho_mark_code_va(e->m, e->data, e->bits, va);
}

static void mark_lpad(void *ctx, uint64_t va)
{
    mark(ctx, va);
}

static const uint8_t *at_vm_end(const struct a64x_macho *m, uint64_t va, const uint8_t **end)
{
    for (uint32_t s = 0; s < m->nsegs; s++) {
        if (va < m->seg_vmaddr[s])
            continue;
        uint64_t rel = va - m->seg_vmaddr[s];
        uint64_t seg_end = m->seg_fileoff[s] + m->seg_filesize[s];
        if (seg_end > m->size)
            seg_end = m->size;
        if (rel < m->seg_filesize[s] && m->seg_fileoff[s] + rel < seg_end) {
            *end = m->base + seg_end;
            return m->base + m->seg_fileoff[s] + rel;
        }
    }
    return NULL;
}

static void mark_landing_pads(struct a64x_pt_mark_ctx *e)
{
    const struct a64x_macho *m = e->m;
    uint32_t ui_off = 0, l0 = 0, l1 = 0;
    uint64_t ui_size = 0;
    if (!a64x_macho_find_sect(m->base, m->ncmds, "__TEXT", "__unwind_info", NULL, &ui_size, &ui_off))
        return;
    if (!ui_size || ui_off > m->size || ui_size > m->size - ui_off)
        return;
    const uint8_t *u = m->base + ui_off;
    if (!a64x_unwind_lsda_range(u, ui_size, &l0, &l1))
        return;
    for (uint32_t o = l0; o + 8 <= l1; o += 8) {
        uint64_t fstart = m->text_vmaddr + rd32(u + o), lsda = m->text_vmaddr + rd32(u + o + 4);
        const uint8_t *end = NULL;
        const uint8_t *lsda_base = at_vm_end(m, lsda, &end);
        a64x_lsda_walk_lpads(lsda_base, end, fstart, lsda, mark_lpad, e);
    }
}

static void mark_function_starts(struct a64x_pt_mark_ctx *e)
{
    const struct a64x_macho *m = e->m;
    const uint8_t *buf = m->base + m->fs_off;
    uint64_t addr = m->text_vmaddr;
    for (uint32_t q = 0; q < m->fs_size;) {
        uint64_t v = 0;
        if (!a64x_read_uleb128(buf, m->fs_size, &q, &v) || !v || v > UINT64_MAX - addr)
            break;
        addr += v;
        mark(e, addr);
    }
}

static void mark_jump_table(struct a64x_pt_mark_ctx *e, const uint32_t w[9], uint64_t br_va)
{
    uint64_t table, base, count;
    if (!a64x_jump_table(w, br_va, &table, &base, &count) || !count)
        return;
    const uint8_t *t = a64x_macho_at_vm(e->m, table, 4 * count);
    for (uint64_t i = 0; t && i < count; i++) {
        int32_t d;
        memcpy(&d, t + 4 * i, 4);
        mark(e, base + (uint64_t)(int64_t)d);
    }
}

static bool dead_check_skip_in_code(const struct a64x_macho *m, const uint8_t *data, const uint32_t *w, uint32_t n,
                                    uint32_t k, uint32_t *first_out)
{
    if (!a64x_is_dead_check_skip(w, n, k, m->exec_vmaddr))
        return false;
    uint32_t first = (w[k] & ~1u) == 0xB6F00050u ? k - 2 : k - 4;
    for (uint32_t q = first; q <= k + 1; q++) {
        if (!a64x_image_is_code(m, data, m->exec_fileoff + 4ull * q))
            return false;
    }
    *first_out = first;
    return true;
}

uint8_t *a64x_pt_entries(const struct a64x_macho *m, const uint8_t *data)
{
    const uint32_t n = (uint32_t)(m->exec_filesize / 4);
    const bool has_pac = a64x_kind_of(m->cputype, m->cpusubtype, 0) != A64X_KIND_ARM64;
    struct a64x_pt_mark_ctx e = {m, data, calloc(m->exec_filesize / 32 + 1, 1)};
    uint32_t *w = malloc(4ull * n + 4);
    if (!e.bits || !w) {
        free(e.bits);
        free(w);
        return NULL;
    }
    memcpy(w, m->base + m->exec_fileoff, 4ull * n);
    mark_function_starts(&e);
    mark_landing_pads(&e);
    for (uint32_t k = 0; k < n; k++) {
        if (!a64x_image_is_code(m, data, m->exec_fileoff + 4ull * k))
            continue;
        const uint64_t va = m->exec_vmaddr + 4ull * k;
        uint64_t to[1];
        if (w[k] == 0xD61F0200u && k >= 8)
            mark_jump_table(&e, &w[k - 8], va);
        uint32_t first = 0;
        if (has_pac && dead_check_skip_in_code(m, data, w, n, k, &first))
            continue;
        if (a64x_code_refs(w, n, k, m->exec_vmaddr, to))
            mark(&e, to[0]);
    }
    if (a64x_fixups_each(m, a64x_pt_mark_rebase, &e, NULL, 0)) {
        free(w);
        free(e.bits);
        return NULL;
    }
    if (has_pac) {
        for (uint32_t k = 0; k < n; k++) {
            uint32_t first = 0;
            if (!dead_check_skip_in_code(m, data, w, n, k, &first))
                continue;
            bool entered = false;
            for (uint32_t q = first + 1; q <= k + 1 && !entered; q++)
                entered = a64x_bit_get(e.bits, q);
            if (entered)
                mark(&e, m->exec_vmaddr + 4ull * (k + 2));
        }
    }
    free(w);
    return e.bits;
}

bool a64x_pt_entered(const struct a64x_macho *m, const uint8_t *entries, uint64_t off)
{
    if (off < m->exec_fileoff || off - m->exec_fileoff >= m->exec_filesize)
        return false;
    return a64x_bit_get(entries, (off - m->exec_fileoff) / 4);
}
