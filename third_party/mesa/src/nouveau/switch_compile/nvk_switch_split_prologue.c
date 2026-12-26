/*
 * Copyright © 2026 Bruno St John
 * SPDX-License-Identifier: MIT
 *
 * Switch: the prologue of a split fragment program (nvk_switch_split.h), the
 * per-draw values the fragment program's per-pixel code reads computed by
 * one lane per draw. Records hold push words, a frontier address and bounded
 * UBO views. Shader constants remain shared in CB1 across the batch.
 */

#include "nvk_switch_split_private.h"
#include "nvk_switch_split_load.h"

#include "nir_builder.h"
#include "util/hash_table.h"

struct prologue {
   nir_builder b;
   nir_def *frontier_va;
   nir_def *record_va;
   nir_def *ubo_va[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_size[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_end16[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_end8[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_end4[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_end2[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_tail16[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_tail8[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_tail4[SWITCH_SPLIT_MAX_UBOS];
   nir_def *ubo_tail2[SWITCH_SPLIT_MAX_UBOS];
   bool ubo_needs_tail16[SWITCH_SPLIT_MAX_UBOS];
   struct hash_table *remap;
   struct hash_table_u64 *chunk_counts;
   struct hash_table_u64 *chunks;
   unsigned cf_depth;
   int8_t shader_data_cbuf;
};

static inline uint64_t
ubo_chunk_key(unsigned ubo, uint32_t chunk_off)
{
   return ((uint64_t)(ubo + 1) << 32) | chunk_off;
}

static inline unsigned
const_offset_align(uint64_t offset)
{
   return offset == 0 ? 16u : MIN2(16u, (unsigned)(offset & -offset));
}

static bool
ubo_const_in_chunk(const nir_intrinsic_instr *ldc, uint64_t *const_off_out,
                   unsigned *total_bytes_out)
{
   if (!nir_src_is_const(ldc->src[1]))
      return false;
   if (ldc->def.bit_size < 8 || (ldc->def.bit_size % 8) != 0)
      return false;
   const uint64_t const_off =
      (uint64_t)nir_intrinsic_base(ldc) + nir_src_as_uint(ldc->src[1]);
   const unsigned total_bytes =
      ldc->def.num_components * (ldc->def.bit_size / 8);
   if (const_off > UINT32_MAX - 16u ||
       (const_off & 15u) + total_bytes > 16u)
      return false;
   *const_off_out = const_off;
   *total_bytes_out = total_bytes;
   return true;
}

static void
scan_ubo_chunks_cf_list(struct split *s, struct prologue *p,
                        struct exec_list *list, unsigned cf_depth)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block: {
         nir_block *block = nir_cf_node_as_block(node);
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_def *def = nir_instr_def(instr);
            if (def == NULL || !BITSET_TEST(s->computed, def->index))
               continue;
            nir_intrinsic_instr *ldc = nir_instr_as_intrinsic(instr);
            if (ldc->intrinsic != nir_intrinsic_ldc_nv)
               continue;
            const uint32_t cbuf = nir_src_as_uint(ldc->src[0]);
            if (s->map->cbufs[cbuf].type != NVK_CBUF_TYPE_UBO_DESC)
               continue;
            const int8_t u = s->ubo_of_cbuf[cbuf];
            uint64_t const_off;
            unsigned total_bytes;
            if (ubo_const_in_chunk(ldc, &const_off, &total_bytes)) {
               p->ubo_needs_tail16[u] = true;
               if (cf_depth == 0) {
                  const uint64_t key =
                     ubo_chunk_key(u, (uint32_t)(const_off & ~15ull));
                  uintptr_t count =
                     (uintptr_t)_mesa_hash_table_u64_search(p->chunk_counts, key);
                  _mesa_hash_table_u64_insert(p->chunk_counts, key,
                                              (void *)(count + 1));
               }
            } else if (ldc->def.bit_size >= 8 && (ldc->def.bit_size % 8) == 0) {
               const unsigned bytes =
                  ldc->def.num_components * (ldc->def.bit_size / 8);
               if (bytes >= 2 && nir_intrinsic_align(ldc) >= 2)
                  p->ubo_needs_tail16[u] = true;
            }
         }
         break;
      }
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         const unsigned next_depth =
            (s->computed_ifs != NULL && _mesa_set_search(s->computed_ifs, nif))
               ? cf_depth + 1
               : cf_depth;
         scan_ubo_chunks_cf_list(s, p, &nif->then_list, next_depth);
         scan_ubo_chunks_cf_list(s, p, &nif->else_list, next_depth);
         break;
      }
      case nir_cf_node_loop:
         scan_ubo_chunks_cf_list(s, p, &nir_cf_node_as_loop(node)->body,
                                 cf_depth);
         break;
      default:
         UNREACHABLE("unknown cf node");
      }
   }
}

static nir_def *
load_ubo_chunk16(struct prologue *p, unsigned u, uint32_t chunk_off)
{
   nir_builder *b = &p->b;
   nir_def *in_bounds = nir_uge_imm(b, p->ubo_size[u], chunk_off + 16u);
   nir_def *addr = nir_iadd_imm(b, p->ubo_va[u], chunk_off);
   nir_def *safe_addr = nir_bcsel(b, in_bounds, addr, p->record_va);
   nir_def *fast = nir_load_global_constant(b, 4, 32, safe_addr, .align_mul = 16);
   nir_def *slow = nir_bcsel(b, nir_ieq_imm(b, p->ubo_end16[u], chunk_off),
                             p->ubo_tail16[u], nir_imm_ivec4(b, 0, 0, 0, 0));
   return nir_bcsel(b, in_bounds, fast, slow);
}

/* Branch-free naturally aligned power-of-two UBO load (1, 2, 4, 8, or 16 bytes).
 * Because `offset + base` is `total_bytes`-aligned and `total_bytes` divides 16,
 * any partial tail straddle must sit at `size & ~(total_bytes - 1)`, which is
 * precomputed in `ubo_tail{2,4,8,16}[u]` (and equals 0 when size is aligned).
 */
static nir_def *
load_ubo_aligned_pow2(struct prologue *p, unsigned u, nir_def *offset32,
                      uint64_t base, unsigned total_bytes, unsigned components,
                      unsigned bits)
{
   nir_builder *b = &p->b;
   nir_def *end_n;
   nir_def *tail_raw = NULL;
   switch (total_bytes) {
   case 1:
      end_n = p->ubo_size[u];
      break;
   case 2:
      end_n = p->ubo_end2[u];
      tail_raw = p->ubo_tail2[u];
      break;
   case 4:
      end_n = p->ubo_end4[u];
      tail_raw = p->ubo_tail4[u];
      break;
   case 8:
      end_n = p->ubo_end8[u];
      tail_raw = p->ubo_tail8[u];
      break;
   case 16:
      end_n = p->ubo_end16[u];
      tail_raw = p->ubo_tail16[u];
      break;
   default:
      UNREACHABLE("expected power-of-two byte width <= 16");
   }

   nir_def *in_bounds;
   nir_def *is_tail = NULL;
   nir_def *off64;
   if (base == 0) {
      in_bounds = nir_ult(b, offset32, end_n);
      if (total_bytes > 1)
         is_tail = nir_ieq(b, offset32, end_n);
      off64 = nir_u2u64(b, offset32);
   } else {
      off64 = nir_iadd_imm(b, nir_u2u64(b, offset32), base);
      nir_def *end64 = nir_u2u64(b, end_n);
      in_bounds = nir_ult(b, off64, end64);
      if (total_bytes > 1)
         is_tail = nir_ieq(b, off64, end64);
   }

   nir_def *addr = nir_iadd(b, p->ubo_va[u], off64);
   nir_def *safe_addr = nir_bcsel(b, in_bounds, addr, p->record_va);
   nir_def *loaded = nir_load_global_constant(b, components, bits, safe_addr,
                                              .align_mul = total_bytes);
   nir_def *fallback = nir_imm_zero(b, components, bits);
   if (total_bytes > 1) {
      nir_def *tail;
      if (total_bytes == 2 && components == 1 && bits == 16) {
         tail = tail_raw;
      } else if (total_bytes == 2) {
         tail = switch_split_slice_uvec(b, nir_u2u32(b, tail_raw), 0,
                                        components, bits);
      } else {
         tail = switch_split_slice_uvec(b, tail_raw, 0, components, bits);
      }
      fallback = nir_bcsel(b, is_tail, tail, fallback);
   }
   return nir_bcsel(b, in_bounds, loaded, fallback);
}

static nir_def *
load_ubo_dynamic(struct prologue *p, unsigned u, nir_def *offset32,
                 uint64_t base, unsigned components, unsigned bits,
                 unsigned align)
{
   nir_builder *b = &p->b;
   const unsigned elem_bytes = bits / 8;
   const unsigned total_bytes = components * elem_bytes;

   if (total_bytes <= 16 && util_is_power_of_two_nonzero(total_bytes) &&
       align >= total_bytes) {
      return load_ubo_aligned_pow2(p, u, offset32, base, total_bytes,
                                   components, bits);
   }

   if (bits == 32 && components == 4 && align >= 8) {
      nir_def *lo = load_ubo_aligned_pow2(p, u, offset32, base, 8, 2, 32);
      nir_def *hi = load_ubo_aligned_pow2(p, u, offset32, base + 8, 8, 2, 32);
      return nir_vec4(b, nir_channel(b, lo, 0), nir_channel(b, lo, 1),
                      nir_channel(b, hi, 0), nir_channel(b, hi, 1));
   }
   if (bits == 32 && components == 3 && align >= 8) {
      nir_def *lo = load_ubo_aligned_pow2(p, u, offset32, base, 8, 2, 32);
      nir_def *hi = load_ubo_aligned_pow2(p, u, offset32, base + 8, 4, 1, 32);
      return nir_vec3(b, nir_channel(b, lo, 0), nir_channel(b, lo, 1), hi);
   }

   if (align >= elem_bytes && elem_bytes <= 8 &&
       util_is_power_of_two_nonzero(elem_bytes)) {
      nir_def *out[NIR_MAX_VEC_COMPONENTS];
      for (unsigned c = 0; c < components; ++c) {
         out[c] = load_ubo_aligned_pow2(p, u, offset32,
                                        base + (uint64_t)c * elem_bytes,
                                        elem_bytes, 1, bits);
      }
      return nir_vec(b, out, components);
   }

   if (align >= 2 && elem_bytes >= 2 && (elem_bytes % 2) == 0) {
      nir_def *out[NIR_MAX_VEC_COMPONENTS];
      for (unsigned c = 0; c < components; ++c) {
         nir_def *acc = nir_imm_intN_t(b, 0, bits);
         for (unsigned h = 0; h < elem_bytes / 2; ++h) {
            nir_def *part = load_ubo_aligned_pow2(
               p, u, offset32, base + (uint64_t)c * elem_bytes + 2 * h, 2, 1, 16);
            nir_def *ext = nir_u2uN(b, part, bits);
            acc = h ? nir_ior(b, acc, nir_ishl_imm(b, ext, 16 * h)) : ext;
         }
         out[c] = acc;
      }
      return nir_vec(b, out, components);
   }

   nir_def *off64 = base ? nir_iadd_imm(b, nir_u2u64(b, offset32), base)
                         : nir_u2u64(b, offset32);
   return switch_split_load_unaligned(b, p->ubo_va[u], p->ubo_size[u], off64,
                                      p->record_va, components, bits);
}

static nir_def *
prologue_ldc(struct split *s, struct prologue *p, nir_intrinsic_instr *ldc)
{
   nir_builder *b = &p->b;
   const uint32_t cbuf = nir_src_as_uint(ldc->src[0]);
   const struct nvk_cbuf *c = &s->map->cbufs[cbuf];
   uint32_t base = nir_intrinsic_base(ldc);
   const unsigned components = ldc->def.num_components;
   const unsigned bits = ldc->def.bit_size;

   switch (c->type) {
   case NVK_CBUF_TYPE_ROOT_DESC: {
      /* ldc_per_draw already verified constant offset within PUSH_BYTES. */
      const uint32_t at = base + nir_src_as_uint(ldc->src[1]) - PUSH_START;
      return nir_load_global_constant(b, components, bits,
                                      nir_iadd_imm(b, p->record_va, at),
                                      .align_mul = const_offset_align(at));
   }
   case NVK_CBUF_TYPE_SHADER_DATA: {
      nir_def *offset = _mesa_hash_table_search(p->remap, ldc->src[1].ssa)->data;
      return nir_ldc_nv(b, components, bits,
                        nir_imm_int(b, p->shader_data_cbuf), offset,
                        .base = base,
                        .align_mul = nir_intrinsic_align_mul(ldc),
                        .align_offset = nir_intrinsic_align_offset(ldc));
   }
   default: {
      const unsigned u = (unsigned)s->ubo_of_cbuf[cbuf];
      uint64_t const_off;
      unsigned total_bytes;
      if (ubo_const_in_chunk(ldc, &const_off, &total_bytes)) {
         const uint32_t chunk_off = (uint32_t)(const_off & ~15ull);
         const unsigned byte_in_chunk = (unsigned)(const_off & 15ull);
         const uint64_t key = ubo_chunk_key(u, chunk_off);
         nir_def *chunk = _mesa_hash_table_u64_search(p->chunks, key);
         if (chunk != NULL)
            return switch_split_slice_uvec(b, chunk, byte_in_chunk,
                                           components, bits);

         if (p->cf_depth == 0) {
            const uintptr_t count =
               (uintptr_t)_mesa_hash_table_u64_search(p->chunk_counts, key);
            if (count >= 2) {
               chunk = load_ubo_chunk16(p, u, chunk_off);
               _mesa_hash_table_u64_insert(p->chunks, key, chunk);
               return switch_split_slice_uvec(b, chunk, byte_in_chunk,
                                              components, bits);
            }
         }

         nir_def *in_bounds =
            nir_uge_imm(b, p->ubo_size[u], (uint32_t)(const_off + total_bytes));
         nir_def *addr = nir_iadd_imm(b, p->ubo_va[u], const_off);
         nir_def *safe_addr = nir_bcsel(b, in_bounds, addr, p->record_va);
         nir_def *fast = nir_load_global_constant(
            b, components, bits, safe_addr,
            .align_mul = const_offset_align(const_off));
         nir_def *tail_slice = switch_split_slice_uvec(
            b, p->ubo_tail16[u], byte_in_chunk, components, bits);
         nir_def *slow =
            nir_bcsel(b, nir_ieq_imm(b, p->ubo_end16[u], chunk_off),
                      tail_slice, nir_imm_zero(b, components, bits));
         return nir_bcsel(b, in_bounds, fast, slow);
      }

      nir_def *offset = _mesa_hash_table_search(p->remap, ldc->src[1].ssa)->data;
      return load_ubo_dynamic(p, u, offset, base, components, bits,
                              MIN2(nir_intrinsic_align(ldc), 16));
   }
   }
}

/* The frontier is 256-byte aligned: the alignment lets NAK merge stores */
static void
store_frontier(struct prologue *p, nir_def *value, uint32_t at)
{
   nir_builder *b = &p->b;
   if (value->bit_size == 1)
      value = nir_b2i32(b, value);
   else if (value->bit_size < 32)
      value = nir_u2u32(b, value);
   nir_store_global(b, value, nir_iadd_imm(b, p->frontier_va, at),
                    .align_mul = 256, .align_offset = at % 256, .write_mask = 1);
}

static void
emit_frontier_stores(struct split *s, struct prologue *p, nir_def *def)
{
   if (!BITSET_TEST(s->frontier, def->index))
      return;
   nir_def *v = _mesa_hash_table_search(p->remap, def)->data;
   const nir_component_mask_t read = nir_def_components_read(def);
   u_foreach_bit(c, read)
      store_frontier(p, nir_channel(&p->b, v, c),
                     s->slot[def->index] + c * slot_bytes(def));
}

static nir_def *
phi_src_for_pred(nir_phi_instr *phi, nir_block *pred)
{
   nir_foreach_phi_src(src, phi) {
      if (src->pred == pred)
         return src->src.ssa;
   }
   UNREACHABLE("missing phi predecessor");
}

static void
build_prologue_cf_list(struct split *s, struct prologue *p, struct exec_list *list)
{
   nir_builder *b = &p->b;
   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block: {
         nir_block *block = nir_cf_node_as_block(node);
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_phi)
               continue;
            nir_def *def = nir_instr_def(instr);
            if (def == NULL || !BITSET_TEST(s->computed, def->index))
               continue;
            if (instr->type == nir_instr_type_intrinsic) {
               nir_def *v = prologue_ldc(s, p, nir_instr_as_intrinsic(instr));
               _mesa_hash_table_insert(p->remap, def, v);
            } else {
               nir_instr *copy = nir_instr_clone_deep(b->shader, instr, p->remap);
               nir_builder_instr_insert(b, copy);
            }
            emit_frontier_stores(s, p, def);
         }
         break;
      }
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         if (s->computed_ifs != NULL && _mesa_set_search(s->computed_ifs, nif)) {
            nir_def *cond = _mesa_hash_table_search(p->remap, nif->condition.ssa)->data;
            nir_if *pro_if = nir_push_if(b, cond);
            p->cf_depth++;
            build_prologue_cf_list(s, p, &nif->then_list);
            nir_push_else(b, pro_if);
            build_prologue_cf_list(s, p, &nif->else_list);
            p->cf_depth--;
            nir_pop_if(b, pro_if);

            nir_block *after = nir_cf_node_as_block(nir_cf_node_next(node));
            nir_block *orig_then = nir_if_last_then_block(nif);
            nir_block *orig_else = nir_if_last_else_block(nif);
            nir_foreach_phi(phi, after) {
               if (!BITSET_TEST(s->computed, phi->def.index))
                  continue;
               nir_def *tval =
                  _mesa_hash_table_search(p->remap, phi_src_for_pred(phi, orig_then))->data;
               nir_def *eval =
                  _mesa_hash_table_search(p->remap, phi_src_for_pred(phi, orig_else))->data;
               nir_def *v = nir_if_phi(b, tval, eval);
               _mesa_hash_table_insert(p->remap, &phi->def, v);
            }
            nir_foreach_phi(phi, after)
               emit_frontier_stores(s, p, &phi->def);
         } else {
            build_prologue_cf_list(s, p, &nif->then_list);
            build_prologue_cf_list(s, p, &nif->else_list);
         }
         break;
      }
      case nir_cf_node_loop:
         build_prologue_cf_list(s, p, &nir_cf_node_as_loop(node)->body);
         break;
      default:
         UNREACHABLE("unknown cf node");
      }
   }
}

static void
build_prologue_body(struct split *s, struct prologue *p)
{
   build_prologue_cf_list(s, p, &s->impl->body);
}

static bool
reads_cbuf_type(struct split *s, enum nvk_cbuf_type type)
{
   nir_foreach_block(block, s->impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (def == NULL || !BITSET_TEST(s->computed, def->index) ||
             instr->type != nir_instr_type_intrinsic)
            continue;
         const uint32_t cbuf =
            nir_src_as_uint(nir_instr_as_intrinsic(instr)->src[0]);
         if (s->map->cbufs[cbuf].type == type)
            return true;
      }
   }
   return false;
}

bool
switch_split_lay_out_cbufs(struct split *s)
{
   struct switch_nvk_split_layout *l = s->layout;
   memset(s->ubo_of_cbuf, -1, sizeof(s->ubo_of_cbuf));
   nir_foreach_block(block, s->impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (def == NULL || !BITSET_TEST(s->computed, def->index) ||
             instr->type != nir_instr_type_intrinsic)
            continue;
         const uint32_t cbuf =
            nir_src_as_uint(nir_instr_as_intrinsic(instr)->src[0]);
         if (s->map->cbufs[cbuf].type == NVK_CBUF_TYPE_UBO_DESC &&
             s->ubo_of_cbuf[cbuf] < 0) {
            if (l->ubo_count == SWITCH_SPLIT_MAX_UBOS)
               return false;
            s->ubo_of_cbuf[cbuf] = l->ubo_count;
            l->ubo_cbuf[l->ubo_count++] = cbuf;
         }
      }
   }
   l->batch_version = SWITCH_SPLIT_BATCH_VERSION;
   l->batch_threads = SWITCH_SPLIT_BATCH_THREADS;
   l->prologue_cbufs = 1;
   if (reads_cbuf_type(s, NVK_CBUF_TYPE_SHADER_DATA))
      l->shader_data_cbuf = l->prologue_cbufs++;
   return true;
}

nir_shader *
switch_split_build_prologue(struct split *s)
{
   struct prologue p = {
      .b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, s->fs->options,
                                          "switch_split_prologue"),
      .remap = _mesa_pointer_hash_table_create(NULL),
      .chunk_counts = _mesa_hash_table_u64_create(NULL),
      .chunks = _mesa_hash_table_u64_create(NULL),
      .shader_data_cbuf = s->layout->shader_data_cbuf,
   };
   nir_builder *b = &p.b;
   nir_shader *pro = b->shader;
   pro->info.workgroup_size[0] = s->layout->batch_threads;
   pro->info.workgroup_size[1] = 1;
   pro->info.workgroup_size[2] = 1;
   pro->info.float_controls_execution_mode =
      s->fs->info.float_controls_execution_mode;
   pro->info.io_lowered = true;
   if (p.shader_data_cbuf > 0) {
      pro->constant_data_size = s->fs->constant_data_size;
      pro->constant_data = ralloc_memdup(pro, s->fs->constant_data,
                                         s->fs->constant_data_size);
   }

   scan_ubo_chunks_cf_list(s, &p, &s->impl->body, 0);

   nir_def *header = nir_ldc_nv(b, 4, 32, nir_imm_int(b, SWITCH_SPLIT_PARAMS_CBUF),
                                nir_imm_int(b, 0), .align_mul = 16);
   nir_def *lane = nir_iadd(b, nir_imul_imm(b, nir_channel(b, nir_load_workgroup_id(b), 0),
                                          s->layout->batch_threads),
                           nir_channel(b, nir_load_local_invocation_id(b), 0));
   nir_def *count = nir_channel(b, header, 2);
   nir_def *stride = nir_channel(b, header, 3);
   nir_def *valid = nir_iand(b, nir_ult(b, lane, count),
                            nir_ieq_imm(b, stride, SWITCH_SPLIT_BATCH_RECORD_BYTES));
   nir_if *active = nir_push_if(b, valid);
   p.record_va = nir_iadd(b, nir_pack_64_2x32_split(b, nir_channel(b, header, 0), nir_channel(b, header, 1)),
                          nir_imul(b, nir_u2u64(b, lane), nir_u2u64(b, stride)));
   p.frontier_va = nir_load_global_constant(
      b, 1, 64, nir_iadd_imm(b, p.record_va, SWITCH_SPLIT_FRONTIER_ADDRESS),
      .align_mul = 16);

   for (uint32_t u = 0; u < s->layout->ubo_count; ++u) {
      const unsigned descriptor = SWITCH_SPLIT_BATCH_BUFFERS + 16 * (1 + u);
      nir_def *desc = nir_load_global_constant(
         b, 4, 32, nir_iadd_imm(b, p.record_va, descriptor), .align_mul = 16);
      p.ubo_va[u] =
         nir_pack_64_2x32_split(b, nir_channel(b, desc, 0), nir_channel(b, desc, 1));
      p.ubo_size[u] = nir_channel(b, desc, 2);
      if (p.ubo_needs_tail16[u]) {
         p.ubo_tail16[u] = switch_split_load_tail16(
            b, p.ubo_va[u], p.ubo_size[u], p.record_va, &p.ubo_end16[u]);
         p.ubo_end8[u] = nir_iand_imm(b, p.ubo_size[u], ~7u);
         p.ubo_end4[u] = nir_iand_imm(b, p.ubo_size[u], ~3u);
         p.ubo_end2[u] = nir_iand_imm(b, p.ubo_size[u], ~1u);
         nir_def *t0 = nir_channel(b, p.ubo_tail16[u], 0);
         nir_def *t1 = nir_channel(b, p.ubo_tail16[u], 1);
         nir_def *t2 = nir_channel(b, p.ubo_tail16[u], 2);
         nir_def *t3 = nir_channel(b, p.ubo_tail16[u], 3);
         p.ubo_tail8[u] = nir_bcsel(
            b, nir_ine_imm(b, nir_iand_imm(b, p.ubo_size[u], 8u), 0),
            nir_vec2(b, t2, t3), nir_vec2(b, t0, t1));
         p.ubo_tail4[u] = nir_bcsel(
            b, nir_ine_imm(b, nir_iand_imm(b, p.ubo_size[u], 4u), 0),
            nir_channel(b, p.ubo_tail8[u], 1), nir_channel(b, p.ubo_tail8[u], 0));
         p.ubo_tail2[u] = nir_u2u16(
            b, nir_bcsel(
                  b, nir_ine_imm(b, nir_iand_imm(b, p.ubo_size[u], 2u), 0),
                  nir_ushr_imm(b, p.ubo_tail4[u], 16), p.ubo_tail4[u]));
      }
   }

   build_prologue_body(s, &p);
   nir_pop_if(b, active);

   _mesa_hash_table_destroy(p.remap, NULL);
   _mesa_hash_table_u64_destroy(p.chunk_counts);
   _mesa_hash_table_u64_destroy(p.chunks);
   nir_validate_shader(pro, "after switch_split_build_prologue");
   return pro;
}
