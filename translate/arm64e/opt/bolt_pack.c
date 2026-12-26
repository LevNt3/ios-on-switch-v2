// SPDX-License-Identifier: GPL-2.0-only
#include "bolt_pack.h"

#include "a64opt_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool path_has(const char *path, const char *needle)
{
    return path && strstr(path, needle) != NULL;
}

uint32_t bolt_framework_tier(const char *image_path)
{
    if (!image_path || !*image_path) {
        return 1u;
    }
    if (path_has(image_path, ".axbundle/")) {
        return 1u;
    }
    if (path_has(image_path, "/libobjc.") || path_has(image_path, "/libsystem_malloc.") ||
        path_has(image_path, "/libsystem_c.") || path_has(image_path, "/libsystem_platform.") ||
        path_has(image_path, "/libsystem_pthread.") || path_has(image_path, "/libsystem_kernel.") ||
        path_has(image_path, "/libdispatch.") || path_has(image_path, "/libswiftCore.") ||
        path_has(image_path, "/libswiftSynchronization.")) {
        return 16u;
    }
    if (path_has(image_path, "/CoreFoundation.framework/") || path_has(image_path, "/Foundation.framework/") ||
        path_has(image_path, "/QuartzCore.framework/") || path_has(image_path, "/RenderBox.framework/") ||
        path_has(image_path, "/UIKitCore.framework/") || path_has(image_path, "/SwiftUI.framework/") ||
        path_has(image_path, "/SwiftUICore.framework/") || path_has(image_path, "/CoreGraphics.framework/")) {
        return 10u;
    }
    if (path_has(image_path, "/JavaScriptCore.framework/") || path_has(image_path, "/WebCore.framework/") ||
        path_has(image_path, "/ImageIO.framework/") || path_has(image_path, "/Accelerate.framework/") ||
        path_has(image_path, "/CoreImage.framework/") || path_has(image_path, "/vImage.framework/") ||
        path_has(image_path, "/libFontParser.") || path_has(image_path, "/SpringBoardHome.framework/") ||
        path_has(image_path, "/ChronoUIServices.framework/") || path_has(image_path, "/ControlCenterUI.framework/") ||
        path_has(image_path, "/BoardServices.framework/") || path_has(image_path, "/BackBoardHID")) {
        return 6u;
    }
    if (path_has(image_path, "/usr/lib/system/") || path_has(image_path, "/usr/lib/swift/")) {
        return 2u;
    }
    return 1u;
}

static int cmp_prof_node(const void *a, const void *b)
{
    const struct bolt_prof_node *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
}

static int cmp_prof_edge(const void *a, const void *b)
{
    const struct bolt_prof_edge *x = a, *y = b;
    if (x->caller_va != y->caller_va) {
        return x->caller_va < y->caller_va ? -1 : 1;
    }
    return x->callee_va < y->callee_va ? -1 : x->callee_va > y->callee_va;
}

bool bolt_profile_load(const char *path, struct bolt_profile *out)
{
    memset(out, 0, sizeof(*out));
    if (!path || !*path) {
        return false;
    }
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return false;
    }
    size_t capn = 0, capb = 0, cape = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0' || *p == '\n' || *p == '#') {
            continue;
        }
        if ((*p == 'E' || *p == 'e') && (p[1] == ' ' || p[1] == '\t')) {
            unsigned long long caller = 0, callee = 0, wt = 0;
            if (sscanf(p + 1, "%llx %llx %llu", &caller, &callee, &wt) == 3 && caller && callee && wt) {
                if (out->nedges == cape) {
                    size_t ncap = cape ? cape * 2 : 1024;
                    struct bolt_prof_edge *ne = realloc(out->edges, ncap * sizeof(*ne));
                    if (!ne) {
                        fclose(fp);
                        bolt_profile_free(out);
                        return false;
                    }
                    out->edges = ne;
                    cape = ncap;
                }
                out->edges[out->nedges++] = (struct bolt_prof_edge){caller, callee, wt};
            }
            continue;
        }
        if ((*p == 'B' || *p == 'b') && (p[1] == ' ' || p[1] == '\t')) {
            unsigned long long va = 0, wt = 0;
            if (sscanf(p + 1, "%llx %llu", &va, &wt) == 2 && va && wt) {
                if (out->nbuckets == capb) {
                    size_t ncap = capb ? capb * 2 : 1024;
                    struct bolt_prof_node *nb = realloc(out->buckets, ncap * sizeof(*nb));
                    if (!nb) {
                        fclose(fp);
                        bolt_profile_free(out);
                        return false;
                    }
                    out->buckets = nb;
                    capb = ncap;
                }
                out->buckets[out->nbuckets++] = (struct bolt_prof_node){va, wt};
            }
            continue;
        }
        unsigned long long va = 0, wt = 0;
        if (sscanf(p, "%llx %llu", &va, &wt) == 2 && va && wt) {
            if (out->nnodes == capn) {
                size_t ncap = capn ? capn * 2 : 1024;
                struct bolt_prof_node *nn = realloc(out->nodes, ncap * sizeof(*nn));
                if (!nn) {
                    fclose(fp);
                    bolt_profile_free(out);
                    return false;
                }
                out->nodes = nn;
                capn = ncap;
            }
            out->nodes[out->nnodes++] = (struct bolt_prof_node){va, wt};
        }
    }
    fclose(fp);

    if (out->nnodes > 1) {
        qsort(out->nodes, out->nnodes, sizeof(*out->nodes), cmp_prof_node);
        size_t w = 0;
        for (size_t i = 0; i < out->nnodes; i++) {
            if (w && out->nodes[i].va == out->nodes[w - 1].va) {
                out->nodes[w - 1].weight += out->nodes[i].weight;
            } else {
                out->nodes[w++] = out->nodes[i];
            }
        }
        out->nnodes = w;
    }
    if (out->nbuckets > 1) {
        qsort(out->buckets, out->nbuckets, sizeof(*out->buckets), cmp_prof_node);
        size_t w = 0;
        for (size_t i = 0; i < out->nbuckets; i++) {
            if (w && out->buckets[i].va == out->buckets[w - 1].va) {
                out->buckets[w - 1].weight += out->buckets[i].weight;
            } else {
                out->buckets[w++] = out->buckets[i];
            }
        }
        out->nbuckets = w;
    }
    if (out->nedges > 1) {
        qsort(out->edges, out->nedges, sizeof(*out->edges), cmp_prof_edge);
        size_t w = 0;
        for (size_t i = 0; i < out->nedges; i++) {
            if (w && out->edges[i].caller_va == out->edges[w - 1].caller_va &&
                out->edges[i].callee_va == out->edges[w - 1].callee_va) {
                out->edges[w - 1].weight += out->edges[i].weight;
            } else {
                out->edges[w++] = out->edges[i];
            }
        }
        out->nedges = w;
    }
    return true;
}

void bolt_profile_free(struct bolt_profile *prof)
{
    if (!prof) {
        return;
    }
    free(prof->nodes);
    free(prof->buckets);
    free(prof->edges);
    memset(prof, 0, sizeof(*prof));
}

uint64_t bolt_profile_node_weight(const struct bolt_profile *prof, uint64_t va)
{
    if (!prof || !prof->nnodes) {
        return 0;
    }
    size_t lo = 0, hi = prof->nnodes;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (prof->nodes[mid].va < va) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return (lo < prof->nnodes && prof->nodes[lo].va == va) ? prof->nodes[lo].weight : 0;
}

uint64_t bolt_profile_bucket_weight(const struct bolt_profile *prof, uint64_t fn_va, uint64_t fn_end)
{
    if (!prof || !prof->nbuckets || fn_end <= fn_va) {
        return 0;
    }
    uint64_t min_va = fn_va >= SWITCH_BOLT_BUCKET_BYTES ? fn_va - (SWITCH_BOLT_BUCKET_BYTES - 1ull) : 0;
    size_t lo = 0, hi = prof->nbuckets;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (prof->buckets[mid].va < min_va) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    uint64_t sum = 0;
    for (size_t i = lo; i < prof->nbuckets && prof->buckets[i].va < fn_end; i++) {
        uint64_t b_lo = prof->buckets[i].va;
        uint64_t b_hi = b_lo + SWITCH_BOLT_BUCKET_BYTES;
        uint64_t ov_lo = b_lo > fn_va ? b_lo : fn_va;
        uint64_t ov_hi = b_hi < fn_end ? b_hi : fn_end;
        if (ov_hi > ov_lo) {
            uint64_t ov = ov_hi - ov_lo;
            __uint128_t part = ((__uint128_t)prof->buckets[i].weight * ov + (SWITCH_BOLT_BUCKET_BYTES / 2ull)) /
                               SWITCH_BOLT_BUCKET_BYTES;
            sum += (uint64_t)part;
        }
    }
    return sum;
}

uint64_t bolt_profile_edge_weight(const struct bolt_profile *prof, uint64_t caller_va, uint64_t callee_va)
{
    if (!prof || !prof->nedges) {
        return 0;
    }
    size_t lo = 0, hi = prof->nedges;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const struct bolt_prof_edge *e = &prof->edges[mid];
        if (e->caller_va < caller_va || (e->caller_va == caller_va && e->callee_va < callee_va)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < prof->nedges && prof->edges[lo].caller_va == caller_va && prof->edges[lo].callee_va == callee_va) {
        return prof->edges[lo].weight;
    }
    return 0;
}

struct c3_cluster {
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint64_t size_bytes;
    uint64_t weight;
    uint64_t head_va;
    bool alive;
};

static const struct bolt_node *g_c3_nodes;
static const struct c3_cluster *g_c3_clusters;

static int cmp_node_desc(const void *a, const void *b)
{
    uint32_t ia = *(const uint32_t *)a;
    uint32_t ib = *(const uint32_t *)b;
    const struct bolt_node *x = &g_c3_nodes[ia];
    const struct bolt_node *y = &g_c3_nodes[ib];
    if (x->weight != y->weight) {
        return x->weight > y->weight ? -1 : 1;
    }
    if (x->tier != y->tier) {
        return x->tier > y->tier ? -1 : 1;
    }
    return x->orig_va < y->orig_va ? -1 : x->orig_va > y->orig_va;
}

static int cmp_cluster_density_desc(const void *a, const void *b)
{
    uint32_t ca = *(const uint32_t *)a;
    uint32_t cb = *(const uint32_t *)b;
    const struct c3_cluster *x = &g_c3_clusters[ca];
    const struct c3_cluster *y = &g_c3_clusters[cb];
    uint64_t sx = x->size_bytes < 64ull ? 64ull : x->size_bytes;
    uint64_t sy = y->size_bytes < 64ull ? 64ull : y->size_bytes;
    /* Compare x->weight / sx vs y->weight / sy without floating-point drift or 64-bit overflow. */
    __uint128_t lhs = (__uint128_t)x->weight * sy;
    __uint128_t rhs = (__uint128_t)y->weight * sx;
    if (lhs != rhs) {
        return lhs > rhs ? -1 : 1;
    }
    if (x->weight != y->weight) {
        return x->weight > y->weight ? -1 : 1;
    }
    return x->head_va < y->head_va ? -1 : x->head_va > y->head_va;
}

static uint32_t find_cluster(uint32_t *cid, uint32_t x)
{
    while (cid[x] != x) {
        cid[x] = cid[cid[x]];
        x = cid[x];
    }
    return x;
}

bool bolt_cluster_order(const struct bolt_node *nodes, uint32_t nnodes, const struct bolt_edge *edges, size_t nedges,
                        uint32_t *order_out, struct bolt_cluster_stats *stats_out)
{
    if (stats_out) {
        memset(stats_out, 0, sizeof(*stats_out));
    }
    if (nnodes == 0) {
        return true;
    }
    if (!nodes || !order_out) {
        return false;
    }

    uint32_t *work = malloc((size_t)nnodes * sizeof(uint32_t));
    uint32_t *cid = malloc((size_t)nnodes * sizeof(uint32_t));
    uint32_t *next_in_cluster = malloc((size_t)nnodes * sizeof(uint32_t));
    struct c3_cluster *clusters = malloc((size_t)nnodes * sizeof(struct c3_cluster));
    uint32_t *in_head = malloc(((size_t)nnodes + 1) * sizeof(uint32_t));
    uint32_t *in_cur = malloc((size_t)nnodes * sizeof(uint32_t));
    uint64_t *in_total = calloc((size_t)nnodes, sizeof(uint64_t));
    struct bolt_edge *in_edges = nedges ? malloc(nedges * sizeof(struct bolt_edge)) : NULL;
    bool ok = false;
    if (!work || !cid || !next_in_cluster || !clusters || !in_head || !in_cur || !in_total || (nedges && !in_edges))
        goto done;

    for (uint32_t i = 0; i < nnodes; i++) {
        work[i] = i;
        cid[i] = i;
        next_in_cluster[i] = UINT32_MAX;
        clusters[i] = (struct c3_cluster){
            .head = i,
            .tail = i,
            .count = 1u,
            .size_bytes = nodes[i].size_bytes ? nodes[i].size_bytes : 4u,
            .weight = nodes[i].weight ? nodes[i].weight : 1ull,
            .head_va = nodes[i].orig_va,
            .alive = true,
        };
    }

    memset(in_head, 0, ((size_t)nnodes + 1) * sizeof(uint32_t));
    for (size_t ei = 0; ei < nedges; ei++) {
        uint32_t u = edges[ei].caller, v = edges[ei].callee;
        if (u < nnodes && v < nnodes && u != v && edges[ei].weight > 0) {
            in_head[v + 1]++;
            in_total[v] += edges[ei].weight;
        }
    }
    for (uint32_t i = 1; i <= nnodes; i++) {
        in_head[i] += in_head[i - 1];
    }
    memcpy(in_cur, in_head, (size_t)nnodes * sizeof(uint32_t));
    for (size_t ei = 0; ei < nedges; ei++) {
        uint32_t u = edges[ei].caller, v = edges[ei].callee;
        if (u < nnodes && v < nnodes && u != v && edges[ei].weight > 0) {
            in_edges[in_cur[v]++] = edges[ei];
        }
    }

    g_c3_nodes = nodes;
    qsort(work, nnodes, sizeof(uint32_t), cmp_node_desc);

    uint32_t merges = 0;
    for (uint32_t wi = 0; wi < nnodes; wi++) {
        uint32_t v = work[wi];
        uint32_t cv = find_cluster(cid, v);
        if (clusters[cv].head != v) {
            continue;
        }
        uint32_t e0 = in_head[v], e1 = in_head[v + 1];
        if (e0 == e1 || in_total[v] == 0) {
            continue;
        }
        uint64_t denom = in_total[v] > nodes[v].weight ? in_total[v] : nodes[v].weight;
        uint32_t best_u = UINT32_MAX;
        uint64_t best_w = 0;
        for (uint32_t ei = e0; ei < e1; ei++) {
            uint32_t u = in_edges[ei].caller;
            uint32_t cu = find_cluster(cid, u);
            if (cu == cv) {
                continue;
            }
            uint64_t ew = in_edges[ei].weight;
            if (ew * 10ull < denom) {
                continue;
            }
            if (clusters[cu].size_bytes + clusters[cv].size_bytes > SWITCH_BOLT_MAX_CLUSTER) {
                continue;
            }
            /* Prevent pulling a dense hot leaf into a huge lukewarm chain unless the edge dominates. */
            if (ew * 2ull < denom) {
                __uint128_t merged_w = (__uint128_t)(clusters[cu].weight + clusters[cv].weight);
                __uint128_t merged_sz = (__uint128_t)(clusters[cu].size_bytes + clusters[cv].size_bytes);
                if (merged_w * clusters[cv].size_bytes * 8u < (__uint128_t)clusters[cv].weight * merged_sz) {
                    continue;
                }
            }
            if (best_u == UINT32_MAX || ew > best_w || (ew == best_w && nodes[u].weight > nodes[best_u].weight) ||
                (ew == best_w && nodes[u].weight == nodes[best_u].weight && nodes[u].orig_va < nodes[best_u].orig_va)) {
                best_u = u;
                best_w = ew;
            }
        }
        if (best_u == UINT32_MAX) {
            continue;
        }
        uint32_t cu = find_cluster(cid, best_u);
        next_in_cluster[clusters[cu].tail] = clusters[cv].head;
        clusters[cu].tail = clusters[cv].tail;
        clusters[cu].count += clusters[cv].count;
        clusters[cu].size_bytes += clusters[cv].size_bytes;
        clusters[cu].weight += clusters[cv].weight;
        clusters[cv].alive = false;
        cid[cv] = cu;
        merges++;
    }

    uint32_t nlive = 0;
    for (uint32_t i = 0; i < nnodes; i++) {
        if (clusters[i].alive) {
            work[nlive++] = i;
        }
    }
    g_c3_clusters = clusters;
    if (nlive > 1) {
        qsort(work, nlive, sizeof(uint32_t), cmp_cluster_density_desc);
    }

    uint32_t out_pos = 0;
    for (uint32_t ci = 0; ci < nlive; ci++) {
        for (uint32_t n = clusters[work[ci]].head; n != UINT32_MAX; n = next_in_cluster[n]) {
            order_out[out_pos++] = n;
        }
    }

    if (stats_out) {
        stats_out->clusters_final = nlive;
        stats_out->merges = merges;
        uint64_t intra = 0, tot = 0;
        for (size_t ei = 0; ei < nedges; ei++) {
            uint32_t u = edges[ei].caller, v = edges[ei].callee;
            if (u < nnodes && v < nnodes && u != v && edges[ei].weight > 0) {
                tot += edges[ei].weight;
                if (find_cluster(cid, u) == find_cluster(cid, v)) {
                    intra += edges[ei].weight;
                }
            }
        }
        stats_out->intra_cluster_weight = intra;
        stats_out->total_edge_weight = tot;
    }

    ok = out_pos == nnodes;
done:
    free(work);
    free(cid);
    free(next_in_cluster);
    free(clusters);
    free(in_head);
    free(in_cur);
    free(in_total);
    free(in_edges);
    return ok;
}

enum bolt_pcrel_kind {
    PCREL_NONE = 0,
    PCREL_B,
    PCREL_BL,
    PCREL_BCOND,
    PCREL_CBZ,
    PCREL_TBZ,
    PCREL_ADR,
    PCREL_ADRP,
    PCREL_LDR_LIT,
};

static enum bolt_pcrel_kind decode_pcrel(uint32_t w, uint64_t pc, uint64_t *target_out)
{
    if ((w & 0xFC000000u) == 0x14000000u) {
        *target_out = pc + (uint64_t)(a64opt_sext(w & 0x3FFFFFFu, 26) * 4);
        return PCREL_B;
    }
    if ((w & 0xFC000000u) == 0x94000000u) {
        *target_out = pc + (uint64_t)(a64opt_sext(w & 0x3FFFFFFu, 26) * 4);
        return PCREL_BL;
    }
    if ((w & 0xFF000010u) == 0x54000000u) {
        *target_out = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x7FFFFu, 19) * 4);
        return PCREL_BCOND;
    }
    if ((w & 0x7E000000u) == 0x34000000u) {
        *target_out = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x7FFFFu, 19) * 4);
        return PCREL_CBZ;
    }
    if ((w & 0x7E000000u) == 0x36000000u) {
        *target_out = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x3FFFu, 14) * 4);
        return PCREL_TBZ;
    }
    if ((w & 0x1F000000u) == 0x10000000u) {
        uint64_t imm21 = (((uint64_t)(w >> 5) & 0x7FFFFull) << 2) | (((uint64_t)w >> 29) & 3ull);
        if (w & 0x80000000u) {
            *target_out = (pc & ~0xFFFull) + (uint64_t)(a64opt_sext(imm21, 21) << 12);
            return PCREL_ADRP;
        }
        *target_out = pc + (uint64_t)a64opt_sext(imm21, 21);
        return PCREL_ADR;
    }
    if ((w & 0x3B000000u) == 0x18000000u) {
        *target_out = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x7FFFFu, 19) * 4);
        return PCREL_LDR_LIT;
    }
    return PCREL_NONE;
}

static bool encode_pcrel(uint32_t orig_w, enum bolt_pcrel_kind kind, uint64_t from_va, uint64_t to_va, uint32_t *out_w)
{
    int64_t diff = (int64_t)(to_va - from_va);
    switch (kind) {
    case PCREL_B:
    case PCREL_BL: {
        if ((diff & 3) != 0) {
            return false;
        }
        int64_t imm = diff >> 2;
        if (imm < -(1ll << 25) || imm >= (1ll << 25)) {
            return false;
        }
        *out_w = (kind == PCREL_BL ? 0x94000000u : 0x14000000u) | ((uint32_t)imm & 0x3FFFFFFu);
        return true;
    }
    case PCREL_BCOND:
    case PCREL_CBZ:
    case PCREL_LDR_LIT: {
        if ((diff & 3) != 0) {
            return false;
        }
        int64_t imm = diff >> 2;
        if (imm < -(1ll << 18) || imm >= (1ll << 18)) {
            return false;
        }
        *out_w = (orig_w & ~0x00FFFFE0u) | (((uint32_t)imm & 0x7FFFFu) << 5);
        return true;
    }
    case PCREL_TBZ: {
        if ((diff & 3) != 0) {
            return false;
        }
        int64_t imm = diff >> 2;
        if (imm < -(1ll << 13) || imm >= (1ll << 13)) {
            return false;
        }
        *out_w = (orig_w & ~0x0007FFE0u) | (((uint32_t)imm & 0x3FFFu) << 5);
        return true;
    }
    case PCREL_ADR: {
        if (diff < -(1ll << 20) || diff >= (1ll << 20)) {
            return false;
        }
        uint32_t imm = (uint32_t)diff & 0x1FFFFFu;
        *out_w = (orig_w & ~0x60FFFFE0u) | ((imm & 3u) << 29) | ((imm >> 2) << 5);
        return true;
    }
    case PCREL_ADRP: {
        int64_t pages = ((int64_t)((to_va & ~0xFFFull) - (from_va & ~0xFFFull))) >> 12;
        if (pages < -(1ll << 20) || pages >= (1ll << 20)) {
            return false;
        }
        uint32_t imm = (uint32_t)pages & 0x1FFFFFu;
        *out_w = (orig_w & ~0x60FFFFE0u) | ((imm & 3u) << 29) | ((imm >> 2) << 5);
        return true;
    }
    default:
        return false;
    }
}

uint32_t bolt_find_cold_split(const uint32_t *words, uint32_t nwords, uint32_t cold_blocks_sunk)
{
    if (!words || nwords < 2 || cold_blocks_sunk == 0) {
        return nwords;
    }
    uint8_t *leader = calloc(nwords, 1);
    if (!leader) {
        return nwords;
    }
    leader[0] = 1;
    const uint64_t base = 0x10000000ull;
    const uint64_t end = base + 4ull * nwords;
    for (uint32_t i = 0; i < nwords; i++) {
        uint64_t tgt = 0;
        enum bolt_pcrel_kind k = decode_pcrel(words[i], base + 4ull * i, &tgt);
        if (k >= PCREL_B && k <= PCREL_TBZ) {
            if (k != PCREL_BL && tgt >= base && tgt < end) {
                leader[(tgt - base) / 4] = 1;
            }
            if (i + 1 < nwords && k != PCREL_BL) {
                leader[i + 1] = 1;
            }
        } else if (a64x_ends_code(words[i]) && i + 1 < nwords) {
            leader[i + 1] = 1;
        }
    }

    uint32_t nblks = 0;
    for (uint32_t i = 0; i < nwords; i++) {
        if (leader[i]) {
            nblks++;
        }
    }
    uint32_t *bstart = malloc(((size_t)nblks + 1) * sizeof(uint32_t));
    uint32_t *w2b = malloc((size_t)nwords * sizeof(uint32_t));
    uint8_t *is_cold = calloc(nblks, 1);
    if (!bstart || !w2b || !is_cold) {
        free(leader);
        free(bstart);
        free(w2b);
        free(is_cold);
        return nwords;
    }
    uint32_t bi = 0;
    for (uint32_t i = 0; i < nwords; i++) {
        if (leader[i]) {
            bstart[bi++] = i;
        }
        w2b[i] = bi - 1;
    }
    bstart[nblks] = nwords;

    for (uint32_t b = 1; b < nblks; b++) {
        uint32_t last = bstart[b + 1] - 1;
        if (a64opt_is_brk(words[last])) {
            is_cold[b] = 1;
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 1; b < nblks; b++) {
            if (is_cold[b]) {
                continue;
            }
            uint32_t last = bstart[b + 1] - 1;
            uint32_t w = words[last];
            uint64_t tgt = 0;
            enum bolt_pcrel_kind k = decode_pcrel(w, base + 4ull * last, &tgt);
            if (k == PCREL_B) {
                if (tgt >= base && tgt < end && is_cold[w2b[(tgt - base) / 4]]) {
                    is_cold[b] = 1;
                    changed = true;
                }
            } else if (k == PCREL_BCOND || k == PCREL_CBZ || k == PCREL_TBZ) {
                bool t_cold = (tgt >= base && tgt < end && is_cold[w2b[(tgt - base) / 4]]);
                bool f_cold = (b + 1 < nblks && is_cold[b + 1]);
                if (t_cold && f_cold) {
                    is_cold[b] = 1;
                    changed = true;
                }
            } else if (!a64x_ends_code(w) && b + 1 < nblks && is_cold[b + 1]) {
                is_cold[b] = 1;
                changed = true;
            }
        }
    }

    uint32_t first_cold = nblks;
    while (first_cold > 1 && is_cold[first_cold - 1]) {
        first_cold--;
    }
    uint32_t split_w = (first_cold < nblks) ? bstart[first_cold] : nwords;
    free(leader);
    free(bstart);
    free(w2b);
    free(is_cold);
    return split_w;
}

bool bolt_split_hot_cold(const uint32_t *words, uint32_t nwords, uint32_t hot_nwords, uint64_t hot_va, uint64_t cold_va,
                         uint32_t *hot_out, uint32_t *hot_out_nwords, uint32_t *cold_out, uint32_t *cold_out_nwords)
{
    if (!words || !hot_out || !cold_out || !hot_out_nwords || !cold_out_nwords) {
        return false;
    }
    if (hot_nwords == 0 || hot_nwords >= nwords) {
        return false;
    }
    const uint32_t cold_nwords = nwords - hot_nwords;
    const uint64_t orig_cold_lo = hot_va + 4ull * hot_nwords;
    const uint64_t orig_cold_hi = hot_va + 4ull * nwords;

    /* Reject cold calls so every BL/BLR return PC stays inside the hot clone-map record. */
    for (uint32_t k = hot_nwords; k < nwords; k++) {
        if (a64opt_is_call(words[k])) {
            return false;
        }
    }

    for (uint32_t k = 0; k < hot_nwords; k++) {
        uint32_t w = words[k];
        uint64_t pc = hot_va + 4ull * k;
        uint64_t tgt = 0;
        enum bolt_pcrel_kind pk = decode_pcrel(w, pc, &tgt);
        if (pk != PCREL_NONE && pk != PCREL_ADRP && tgt >= orig_cold_lo && tgt < orig_cold_hi) {
            if (pk == PCREL_ADR || pk == PCREL_LDR_LIT || pk == PCREL_BL) {
                return false;
            }
            uint64_t new_tgt = cold_va + (tgt - orig_cold_lo);
            if (!encode_pcrel(w, pk, pc, new_tgt, &w)) {
                return false;
            }
        }
        hot_out[k] = w;
    }

    uint32_t hout = hot_nwords;
    if (!a64x_ends_code(words[hot_nwords - 1])) {
        uint32_t br = 0;
        if (!encode_pcrel(0x14000000u, PCREL_B, hot_va + 4ull * hout, cold_va, &br)) {
            return false;
        }
        hot_out[hout++] = br;
    }

    for (uint32_t j = 0; j < cold_nwords; j++) {
        uint32_t w = words[hot_nwords + j];
        uint64_t old_pc = orig_cold_lo + 4ull * j;
        uint64_t new_pc = cold_va + 4ull * j;
        uint64_t tgt = 0;
        enum bolt_pcrel_kind pk = decode_pcrel(w, old_pc, &tgt);
        if (pk != PCREL_NONE) {
            uint64_t new_tgt = (tgt >= orig_cold_lo && tgt < orig_cold_hi) ? (cold_va + (tgt - orig_cold_lo)) : tgt;
            if (!encode_pcrel(w, pk, new_pc, new_tgt, &w)) {
                return false;
            }
        }
        cold_out[j] = w;
    }

    *hot_out_nwords = hout;
    *cold_out_nwords = cold_nwords;
    return true;
}

bool bolt_arena_table_valid(const struct switch_bolt_arena_table *tbl, uint64_t expected_hdr_va)
{
    return switch_bolt_arena_table_valid(tbl, expected_hdr_va);
}
