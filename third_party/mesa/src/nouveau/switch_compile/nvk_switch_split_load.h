/* SPDX-License-Identifier: MIT */
#ifndef NVK_SWITCH_SPLIT_LOAD_H
#define NVK_SWITCH_SPLIT_LOAD_H 1

#include "nir_builder.h"

static inline nir_def *
switch_split_extract_byte(nir_builder *b, nir_def *words, unsigned byte_idx)
{
   nir_def *word = nir_channel(b, words, byte_idx / 4);
   unsigned shift = (byte_idx % 4) * 8;
   nir_def *shifted = shift ? nir_ushr_imm(b, word, shift) : word;
   return nir_u2u8(b, shifted);
}

static inline nir_def *
switch_split_slice_uvec(nir_builder *b, nir_def *words, unsigned byte_off,
                        unsigned components, unsigned bits)
{
   const unsigned bytes = bits / 8;
   if (components == 1 && bits == 32 && byte_off == 0 && words->bit_size == 32 &&
       words->num_components == 1)
      return words;

   nir_def *out[NIR_MAX_VEC_COMPONENTS];
   for (unsigned c = 0; c < components; ++c) {
      unsigned at = byte_off + c * bytes;
      if (bits == 8) {
         out[c] = switch_split_extract_byte(b, words, at);
      } else if (bits == 16 && (at % 2) == 0) {
         nir_def *w = nir_channel(b, words, at / 4);
         out[c] = nir_u2u16(b, (at % 4) ? nir_ushr_imm(b, w, 16) : w);
      } else if (bits == 32 && (at % 4) == 0) {
         out[c] = nir_channel(b, words, at / 4);
      } else if (bits == 64 && (at % 4) == 0) {
         nir_def *lo = nir_channel(b, words, at / 4);
         nir_def *hi = nir_channel(b, words, at / 4 + 1);
         out[c] = nir_pack_64_2x32_split(b, lo, hi);
      } else {
         nir_def *acc = nir_imm_intN_t(b, 0, bits);
         for (unsigned i = 0; i < bytes; ++i) {
            nir_def *byte =
               nir_u2uN(b, switch_split_extract_byte(b, words, at + i), bits);
            acc = nir_ior(b, acc, nir_ishl_imm(b, byte, 8 * i));
         }
         out[c] = acc;
      }
   }

   return nir_vec(b, out, components);
}

/* Preloads the single partial 16-byte tail block at `size & ~15` once per UBO
 * via flat branch-free 8/4/2/1-byte aligned loads using `safe_va` (the active
 * lane's 16-byte aligned record address) whenever a sub-load is inactive.
 */
static inline nir_def *
switch_split_load_tail16(nir_builder *b, nir_def *base, nir_def *size,
                         nir_def *safe_va, nir_def **tail_base_out)
{
   nir_def *tail_base = nir_iand_imm(b, size, ~15u);
   nir_def *rem = nir_iand_imm(b, size, 15u);
   *tail_base_out = tail_base;

   nir_if *has_tail = nir_push_if(b, nir_ine_imm(b, rem, 0));
   nir_def *tail_addr = nir_iadd(b, base, nir_u2u64(b, tail_base));
   nir_def *zero32 = nir_imm_int(b, 0);

   nir_def *has8 = nir_ine_imm(b, nir_iand_imm(b, rem, 8u), 0);
   nir_def *l8 = nir_load_global_constant(
      b, 2, 32, nir_bcsel(b, has8, tail_addr, safe_va), .align_mul = 8);
   nir_def *v8 = nir_bcsel(b, has8, l8, nir_imm_ivec2(b, 0, 0));

   nir_def *has4 = nir_ine_imm(b, nir_iand_imm(b, rem, 4u), 0);
   nir_def *off4 = nir_iand_imm(b, rem, 8u);
   nir_def *a4 = nir_iadd(b, tail_addr, nir_u2u64(b, off4));
   nir_def *l4 = nir_load_global_constant(
      b, 1, 32, nir_bcsel(b, has4, a4, safe_va), .align_mul = 4);
   nir_def *v4 = nir_bcsel(b, has4, l4, zero32);

   nir_def *w[4] = {
      nir_bcsel(b, has8, nir_channel(b, v8, 0), v4),
      nir_channel(b, v8, 1),
      nir_bcsel(b, has8, v4, zero32),
      zero32,
   };

   nir_def *has2 = nir_ine_imm(b, nir_iand_imm(b, rem, 2u), 0);
   nir_def *off2 = nir_iand_imm(b, rem, 12u);
   nir_def *a2 = nir_iadd(b, tail_addr, nir_u2u64(b, off2));
   nir_def *l2 = nir_u2u32(
      b, nir_load_global_constant(b, 1, 16, nir_bcsel(b, has2, a2, safe_va),
                                  .align_mul = 2));
   nir_def *v2 = nir_bcsel(b, has2, l2, zero32);
   nir_def *lane2 = nir_ushr_imm(b, off2, 2);
   for (unsigned k = 0; k < 4; ++k)
      w[k] = nir_ior(b, w[k], nir_bcsel(b, nir_ieq_imm(b, lane2, k), v2, zero32));

   nir_def *has1 = nir_ine_imm(b, nir_iand_imm(b, rem, 1u), 0);
   nir_def *off1 = nir_iand_imm(b, rem, 14u);
   nir_def *a1 = nir_iadd(b, tail_addr, nir_u2u64(b, off1));
   nir_def *l1 = nir_u2u32(
      b, nir_load_global_constant(b, 1, 8, nir_bcsel(b, has1, a1, safe_va),
                                  .align_mul = 1));
   nir_def *v1 = nir_bcsel(b, has1, l1, zero32);
   nir_def *v1_shifted = nir_bcsel(b, has2, nir_ishl_imm(b, v1, 16), v1);
   nir_def *lane1 = nir_ushr_imm(b, off1, 2);
   for (unsigned k = 0; k < 4; ++k)
      w[k] = nir_ior(b, w[k], nir_bcsel(b, nir_ieq_imm(b, lane1, k), v1_shifted, zero32));

   nir_def *loaded = nir_vec(b, w, 4);
   nir_push_else(b, has_tail);
   nir_def *zero = nir_imm_ivec4(b, 0, 0, 0, 0);
   nir_pop_if(b, has_tail);

   return nir_if_phi(b, loaded, zero);
}

/* Branch-free, loop-free unaligned bounded load via safe byte reads. */
static inline nir_def *
switch_split_load_unaligned(nir_builder *b, nir_def *base, nir_def *size,
                            nir_def *offset64, nir_def *safe_va,
                            unsigned components, unsigned bits)
{
   const unsigned bytes = bits / 8;
   nir_def *size64 = nir_u2u64(b, size);
   nir_def *zero8 = nir_imm_intN_t(b, 0, 8);
   nir_def *out[NIR_MAX_VEC_COMPONENTS];

   for (unsigned c = 0; c < components; ++c) {
      nir_def *acc = nir_imm_intN_t(b, 0, bits);
      for (unsigned i = 0; i < bytes; ++i) {
         nir_def *at = nir_iadd_imm(b, offset64, (uint64_t)c * bytes + i);
         nir_def *ok = nir_ult(b, at, size64);
         nir_def *addr = nir_bcsel(b, ok, nir_iadd(b, base, at), safe_va);
         nir_def *loaded = nir_load_global_constant(b, 1, 8, addr, .align_mul = 1);
         nir_def *byte = nir_u2uN(b, nir_bcsel(b, ok, loaded, zero8), bits);
         acc = i ? nir_ior(b, acc, nir_ishl_imm(b, byte, 8 * i)) : byte;
      }
      out[c] = acc;
   }

   return nir_vec(b, out, components);
}

#endif
