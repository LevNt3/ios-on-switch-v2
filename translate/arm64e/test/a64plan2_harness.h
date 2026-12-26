#ifndef TRANSLATE_ARM64E_TEST_A64PLAN2_HARNESS_H
#define TRANSLATE_ARM64E_TEST_A64PLAN2_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void plan2_test_reset(void);
void plan2_test_add_hole(uint64_t va, uint8_t size);
void plan2_test_add_island(uint64_t va, uint32_t size);
void plan2_test_finalize_layout(void);

bool plan2_test_is_hot_image(const char *path);
uint64_t plan2_test_shared_stub(uint32_t word, uint8_t variant, uint64_t site, bool hot, int *pieces, bool *spills);
uint64_t plan2_test_try_hot_spillfree_lse(uint64_t site, uint32_t word, uint32_t dead, bool hot, int *pieces);
uint64_t plan2_test_shared_copies(void);
uint64_t plan2_test_island_stubs(void);
uint64_t plan2_test_single_hole_stubs(void);
uint64_t plan2_test_piece_sites(void);
uint32_t plan2_test_island_used(size_t idx);
size_t plan2_test_patch_count(void);

bool plan2_test_verify_site(uint64_t site, uint32_t orig_word, uint64_t target, bool is_bl, bool *has_dup_out);
uint32_t plan2_test_word_at(uint64_t va, bool *found);
bool plan2_test_target_spills(uint64_t target);

#ifdef __cplusplus
}
#endif

#endif /* TRANSLATE_ARM64E_TEST_A64PLAN2_HARNESS_H */
