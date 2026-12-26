#include "a64plan2_harness.h"

#include "../tools/a64plan2.c"

void plan2_test_reset(void)
{
    for (uint32_t i = 0; i < SH_BUCKETS; i++) {
        struct shared *s = sh_tab[i];
        while (s) {
            struct shared *next = s->next;
            free(s);
            s = next;
        }
        sh_tab[i] = NULL;
    }
    sh_copies = 0;
    sh_words = 0;

    free(holes);
    holes = NULL;
    nholes = 0;
    capholes = 0;
    n3 = 0;
    n5 = 0;

    for (int c = 0; c < 4; c++) {
        free(dh[c].idx);
        free(dh[c].nx);
        free(dh[c].pv);
        memset(&dh[c], 0, sizeof(dh[c]));
    }

    free(bin_room);
    free(bin_first);
    free(bin_end);
    bin_room = NULL;
    bin_first = NULL;
    bin_end = NULL;
    bin_base = 0;
    nbins = 0;

    free(islands);
    islands = NULL;
    nislands = 0;
    capislands = 0;
    stat_island_stubs = 0;
    stat_island_words = 0;

    free(patches);
    patches = NULL;
    npatch = 0;
    cappatch = 0;

    stat_single = 0;
    stat_pieces_sites = 0;
    stat_pieces_total = 0;
}

void plan2_test_add_hole(uint64_t va, uint8_t size)
{
    if (nholes == capholes) {
        capholes = capholes ? capholes * 2 : 64;
        holes = realloc(holes, capholes * sizeof(*holes));
    }
    holes[nholes++] = (struct hole){va, size, 0};
    if (size == 3)
        n3++;
    else
        n5++;
}

void plan2_test_add_island(uint64_t va, uint32_t size)
{
    add_island(va, size);
}

void plan2_test_finalize_layout(void)
{
    if (nislands > 0)
        qsort(islands, nislands, sizeof(*islands), cmp_island);
    if (nholes > 0)
        qsort(holes, nholes, sizeof(*holes), cmp_hole);
    build_hole_bins();
}

bool plan2_test_is_hot_image(const char *path)
{
    return is_hot_image(path);
}

uint64_t plan2_test_shared_stub(uint32_t word, uint8_t variant, uint64_t site, bool hot, int *pieces, bool *spills)
{
    return shared_stub(word, variant, site, hot, pieces, spills);
}

uint64_t plan2_test_try_hot_spillfree_lse(uint64_t site, uint32_t word, uint32_t dead, bool hot, int *pieces)
{
    struct site s = {
        .va = site,
        .w = word,
        .dead = dead & ~(1u << 30),
        .vdead = 0,
        .cls = (uint8_t)a64x_classify(word),
        .lr_dead = 1,
        .hot = (uint8_t)(hot ? 1 : 0),
    };
    uint32_t sh_dead = shared_dead_mask(shared_gvar(word, s.dead));
    return try_hot_spillfree_lse(&s, sh_dead, pieces);
}

uint64_t plan2_test_shared_copies(void)
{
    return sh_copies;
}

uint64_t plan2_test_island_stubs(void)
{
    return stat_island_stubs;
}

uint64_t plan2_test_single_hole_stubs(void)
{
    return stat_single;
}

uint64_t plan2_test_piece_sites(void)
{
    return stat_pieces_sites;
}

uint32_t plan2_test_island_used(size_t idx)
{
    return idx < nislands ? islands[idx].used : 0;
}

size_t plan2_test_patch_count(void)
{
    return npatch;
}

bool plan2_test_verify_site(uint64_t site, uint32_t orig_word, uint64_t target, bool is_bl, bool *has_dup_out)
{
    if (npatch > 1)
        qsort(patches, npatch, sizeof(*patches), cmp_patch);
    bool dup = false;
    for (size_t i = 1; i < npatch; i++) {
        if (patches[i].va == patches[i - 1].va) {
            dup = true;
            break;
        }
    }
    if (has_dup_out)
        *has_dup_out = dup;
    if (dup)
        return false;
    uint32_t br = is_bl ? enc_bl(site, target) : a64x_branch(site, target);
    if (!br)
        return false;
    return a64x_bl_site_ok(orig_word, br) && follow(site, br) &&
           a64x_stub_ordered(orig_word, site, br, plan_word, NULL);
}

uint32_t plan2_test_word_at(uint64_t va, bool *found)
{
    if (npatch > 1)
        qsort(patches, npatch, sizeof(*patches), cmp_patch);
    return patch_at(va, found);
}

bool plan2_test_target_spills(uint64_t target)
{
    bool found = false;
    uint32_t w = plan2_test_word_at(target, &found);
    return found && a64x_stub_spills(&w, 1);
}
