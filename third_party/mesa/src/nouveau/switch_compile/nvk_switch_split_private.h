/*
 * Copyright © 2026 Bruno St John
 * SPDX-License-Identifier: MIT
 *
 * Switch: what the split's NIR pass shares with its prologue builder
 * (nvk_switch_split_nir.c, nvk_switch_split_prologue.c).
 */

#ifndef NVK_SWITCH_SPLIT_PRIVATE_H
#define NVK_SWITCH_SPLIT_PRIVATE_H 1

#include "nvk_switch_split.h"

#include "nvk_root_table.h"
#include "nvk_shader.h"

#include "util/bitset.h"
#include "util/set.h"
#include "util/u_math.h"

#define PUSH_START nvk_root_descriptor_offset(push)

struct split {
   nir_shader *fs;
   nir_function_impl *impl;
   const struct nvk_cbuf_map *map;
   BITSET_WORD *per_draw, *frontier, *computed;
   struct set *per_draw_ifs;
   struct set *computed_ifs;
   uint32_t *slot;
   uint32_t frontier_bytes, frontier_values, computed_instrs;
   int8_t ubo_of_cbuf[16];
   struct switch_nvk_split_layout *layout;
};

static inline uint32_t
switch_split_gm20b_occupancy_warps(uint32_t num_gprs)
{
   /* GM20B SM: 65536 regs across 4 schedulers (16384 each), 8-GPR granule per
    * thread (256 regs per warp), max 16 warps per scheduler (64 per SM).
    */
   const uint32_t granule = align(MAX2(num_gprs, 8u), 8u);
   return MIN2(16u, 16384u / (granule * 32u)) * 4u;
}

static inline bool
switch_split_wins(const struct nak_shader_info *whole,
                  const struct nak_shader_info *part)
{
   if (part->num_instrs >= whole->num_instrs ||
       part->num_static_cycles > whole->num_static_cycles ||
       part->slm_size > whole->slm_size)
      return false;
   const uint32_t whole_occ = switch_split_gm20b_occupancy_warps(whole->num_gprs);
   const uint32_t part_occ = switch_split_gm20b_occupancy_warps(part->num_gprs);
   if (part_occ >= whole_occ)
      return true;
   return (uint64_t)part->num_static_cycles * whole_occ * 10 <=
          (uint64_t)whole->num_static_cycles * part_occ * 9;
}

/* A frontier value's slot per component: 4 bytes, 8 for a 64-bit value */
static inline unsigned
slot_bytes(const nir_def *def)
{
   return def->bit_size == 64 ? 8 : 4;
}

/* The prologue's constant buffers for what it reads: false with more uniform
 * buffers than a launch binds
 */
bool switch_split_lay_out_cbufs(struct split *s);
nir_shader *switch_split_build_prologue(struct split *s);

#endif /* NVK_SWITCH_SPLIT_PRIVATE_H */
