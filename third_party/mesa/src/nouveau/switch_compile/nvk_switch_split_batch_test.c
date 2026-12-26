/* SPDX-License-Identifier: MIT */
#include "nvk_switch_split_private.h"
#include "nvk_switch_split_fold.h"
#include "nir_builder.h"
#include "nak_private.h"
#include <stdio.h>
#include <stdlib.h>

#define RECORDS 33
#define RECORD_VA 0x200000000ull
#define SOURCE_VA 0x300000000ull
#define FRONTIER_VA 0x400000000ull

struct model {
   uint8_t records[RECORDS][SWITCH_SPLIT_BATCH_RECORD_BYTES];
   uint8_t input[RECORDS][64], output[RECORDS][32];
   uint8_t header[16];
   uint32_t size[RECORDS], offset[RECORDS];
   unsigned reads, writes;
};

static void
put(void *at, uint64_t value, unsigned bytes)
{
   for (unsigned i = 0; i < bytes; ++i)
      ((uint8_t *)at)[i] = value >> (8 * i);
}

static int
read_byte(void *ctx, bool global, uint64_t cbuf, uint64_t at)
{
   struct model *m = ctx;
   ++m->reads;
   if (!global) {
      if (cbuf == 0 && at < sizeof(m->header))
         return m->header[at];
      if (cbuf == 1 && at < 256)
         return (at * 13 + 7) & 0xff;
      return -1;
   }
   if (at >= RECORD_VA && at < RECORD_VA + sizeof(m->records))
      return ((uint8_t *)m->records)[at - RECORD_VA];
   if (at >= SOURCE_VA && at < SOURCE_VA + RECORDS * 0x1000ull) {
      at -= SOURCE_VA;
      unsigned row = at / 0x1000, byte = at % 0x1000;
      return byte < m->size[row] ? m->input[row][byte] : -1;
   }
   return -1;
}

static bool
write_byte(void *ctx, uint64_t at, uint8_t byte)
{
   struct model *m = ctx;
   if (at < FRONTIER_VA || at >= FRONTIER_VA + RECORDS * 256ull)
      return false;
   at -= FRONTIER_VA;
   if (at % 256 >= 32)
      return false;
   m->output[at / 256][at % 256] = byte;
   ++m->writes;
   return true;
}

static nir_shader *
program(struct switch_nvk_split_layout *layout, bool aligned)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "batch-source");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *offset = nir_ldc_nv(&b, 1, 32, zero, zero, .base = PUSH_START, .align_mul = 4);
   if (aligned)
      offset = nir_iand_imm(&b, offset, ~15u);
   nir_def *words = nir_ldc_nv(&b, 4, 32, nir_imm_int(&b, 1), offset, .align_mul = 1);
   nir_def *wide = nir_ldc_nv(&b, 1, 64, nir_imm_int(&b, 1), offset,
                              .base = aligned ? 8 : 3, .align_mul = aligned ? 16 : 1,
                              .align_offset = aligned ? 8 : 0);
   nir_def *constant = nir_ldc_nv(&b, 1, 32, nir_imm_int(&b, 2), zero, .base = 12, .align_mul = 4);
   nir_store_output(&b, words, zero, .write_mask = 15);
   nir_store_output(&b, wide, zero, .write_mask = 1);
   nir_store_output(&b, constant, zero, .write_mask = 1);
   nir_store_output(&b, offset, zero, .write_mask = 1);
   nir_index_ssa_defs(b.impl);
   struct nvk_cbuf_map map = {.cbuf_count = 3};
   map.cbufs[0].type = NVK_CBUF_TYPE_ROOT_DESC;
   map.cbufs[1].type = NVK_CBUF_TYPE_UBO_DESC;
   map.cbufs[2].type = NVK_CBUF_TYPE_SHADER_DATA;
   struct split s = {.fs = b.shader, .impl = b.impl, .map = &map, .layout = layout};
   s.computed = rzalloc_array(b.shader, BITSET_WORD, BITSET_WORDS(b.impl->ssa_alloc));
   s.frontier = rzalloc_array(b.shader, BITSET_WORD, BITSET_WORDS(b.impl->ssa_alloc));
   s.slot = rzalloc_array(b.shader, uint32_t, b.impl->ssa_alloc);
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (def)
            BITSET_SET(s.computed, def->index);
      }
   }
   nir_def *values[] = {words, wide, constant, offset};
   const unsigned slots[] = {0, 16, 24, 28};
   for (unsigned i = 0; i < ARRAY_SIZE(values); ++i) {
      BITSET_SET(s.frontier, values[i]->index);
      s.slot[values[i]->index] = slots[i];
   }
   if (!switch_split_lay_out_cbufs(&s))
      abort();
   nir_shader *out = switch_split_build_prologue(&s);
   ralloc_free(b.shader);
   return out;
}

static void
run(nir_shader *source, struct model *m, unsigned lane)
{
   struct switch_fold_model fold = {
      .ctx = m, .read = read_byte, .write = write_byte,
      .workgroup_id = {lane / SWITCH_SPLIT_BATCH_THREADS},
      .local_id = {lane % SWITCH_SPLIT_BATCH_THREADS},
      .check_alignment = true,
   };
   nir_shader *copy = nir_shader_clone(NULL, source);
   if (!switch_fold(copy, &fold)) {
      fprintf(stderr, "lane %u read outside its declared backing\n", lane);
      abort();
   }
   ralloc_free(copy);
}

static void
lower_ids(nir_shader *shader)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(shader);
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
         unsigned base;
         if (load->intrinsic == nir_intrinsic_load_workgroup_id)
            base = NAK_SV_CTAID_X;
         else if (load->intrinsic == nir_intrinsic_load_local_invocation_id)
            base = NAK_SV_TID_X;
         else
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *value[3];
         for (unsigned i = 0; i < 3; ++i)
            value[i] = nir_load_sysval_nv(&b, 32, .base = base + i);
         nir_def_replace(&load->def, nir_vec(&b, value, 3));
      }
   }
}

static void
test(bool aligned)
{
   struct switch_nvk_split_layout layout = {0};
   nir_shader *source = program(&layout, aligned);
   if (layout.batch_version != 1 || layout.batch_threads != 32 ||
       layout.ubo_count != 1 || layout.ubo_cbuf[0] != 1 ||
       layout.prologue_cbufs != 2 || layout.shader_data_cbuf != 1)
      abort();
   struct model m = {0};
   put(m.header, RECORD_VA, 8);
   put(m.header + 8, RECORDS, 4);
   put(m.header + 12, SWITCH_SPLIT_BATCH_RECORD_BYTES, 4);
   for (unsigned row = 0; row < RECORDS; ++row) {
      m.size[row] = (row * 7) % 33;
      m.offset[row] = row % 17;
      if (aligned)
         m.offset[row] &= ~15u;
      put(m.records[row], m.offset[row], 4);
      put(m.records[row] + SWITCH_SPLIT_FRONTIER_ADDRESS, FRONTIER_VA + 256 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 16, SOURCE_VA + 0x1000 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 24, m.size[row], 4);
      for (unsigned byte = 0; byte < 64; ++byte)
         m.input[row][byte] = row * 19 + byte * 3;
   }
   for (unsigned form = 0; form < 2; ++form) {
      if (form)
         lower_ids(source);
      for (unsigned lane = 0; lane < 64; ++lane) {
         unsigned before = m.writes;
         run(source, &m, lane);
         if (m.writes - before != (lane < RECORDS ? 32 : 0))
            abort();
      }
   }
   for (unsigned row = 0; row < RECORDS; ++row) {
      for (unsigned byte = 0; byte < 24; ++byte) {
         unsigned at = m.offset[row] + (byte < 16 ? byte : byte - 16 + (aligned ? 8 : 3));
         uint8_t want = at < m.size[row] ? m.input[row][at] : 0;
         if (m.output[row][byte] != want)
            abort();
      }
      for (unsigned byte = 0; byte < 4; ++byte)
         if (m.output[row][24 + byte] != ((12 + byte) * 13 + 7) % 256 ||
             m.output[row][28 + byte] != ((m.offset[row] >> (8 * byte)) & 0xff))
            abort();
   }
   put(m.header + 12, SWITCH_SPLIT_BATCH_RECORD_BYTES - 1, 4);
   unsigned before = m.writes;
   run(source, &m, 0);
   if (m.writes != before)
      abort();
   ralloc_free(source);
}

static void
test_local_array(unsigned index, bool branch, unsigned replacement)
{
   static const nir_shader_compiler_options options = {0};
   const uint32_t initial[] = {11, 22, 33, 44};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "local-array");
   nir_variable *array = nir_local_variable_create(b.impl, glsl_array_type(glsl_uint_type(), 4, 0), "values");
   nir_deref_instr *base = nir_build_deref_var(&b, array);
   for (unsigned i = 0; i < ARRAY_SIZE(initial); i++)
      nir_store_deref(&b, nir_build_deref_array_imm(&b, base, i), nir_imm_int(&b, initial[i]), 1);

   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *selected = nir_iand_imm(&b, nir_ldc_nv(&b, 1, 32, zero, zero, .align_mul = 4), 3);
   nir_def *condition = nir_ldc_nv(&b, 1, 32, zero, nir_imm_int(&b, 4), .align_mul = 4);
   nir_deref_instr *at = nir_build_deref_array(&b, base, selected);
   nir_def *first = nir_load_deref(&b, at);
   nir_store_global(&b, first, nir_imm_int64(&b, FRONTIER_VA), .align_mul = 4);
   nir_store_deref(&b, at, nir_imm_int(&b, replacement), 1);
   nir_def *next = nir_iand_imm(&b, nir_iadd_imm(&b, selected, 1), 3);
   nir_deref_instr *neighbor = nir_build_deref_array(&b, base, next);
   nir_push_if(&b, nir_ine_imm(&b, condition, 0));
   nir_store_deref(&b, at, nir_imm_int(&b, replacement + 1), 1);
   nir_push_else(&b, NULL);
   nir_store_deref(&b, neighbor, nir_imm_int(&b, replacement + 2), 1);
   nir_pop_if(&b, NULL);
   nir_store_global(&b, nir_load_deref(&b, at), nir_imm_int64(&b, FRONTIER_VA + 4), .align_mul = 4);
   nir_store_global(&b, nir_load_deref(&b, neighbor), nir_imm_int64(&b, FRONTIER_VA + 8), .align_mul = 4);
   nir_validate_shader(b.shader, "before local-array folding");

   struct model m = {0};
   put(m.header, index, 4);
   put(m.header + 4, branch, 4);
   run(b.shader, &m, 0);
   if (m.writes != 12) {
      fprintf(stderr, "local array left %u output bytes, expected 12\n", m.writes);
      abort();
   }
   const uint32_t expected[] = {initial[index], replacement + branch,
                                branch ? initial[(index + 1) & 3] : replacement + 2};
   for (unsigned word = 0; word < ARRAY_SIZE(expected); word++)
      for (unsigned byte = 0; byte < 4; byte++)
         if (m.output[0][word * 4 + byte] != ((expected[word] >> (8 * byte)) & 0xff)) {
            fprintf(stderr, "local array index %u branch %u changed output %u\n", index, branch, word);
            abort();
         }
   ralloc_free(b.shader);
}

static void
test_far_ubo_and_uniform_if_phi(void)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b =
      nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "split-if-phi");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *sel = nir_ldc_nv(&b, 1, 32, zero, zero, .base = PUSH_START, .align_mul = 4);
   nir_def *ubo_a = nir_ldc_nv(&b, 1, 32, nir_imm_int(&b, 1), zero, .base = 0, .align_mul = 4);
   nir_def *ubo_b = nir_ldc_nv(&b, 1, 32, nir_imm_int(&b, 1), zero, .base = 4, .align_mul = 4);

   nir_push_if(&b, nir_ine_imm(&b, sel, 0));
   nir_def *then_v = nir_iadd_imm(&b, ubo_a, 10);
   nir_push_else(&b, NULL);
   nir_def *else_v = nir_iadd_imm(&b, ubo_b, 20);
   nir_pop_if(&b, NULL);
   nir_def *merged = nir_if_phi(&b, then_v, else_v);

   nir_def *pixel = nir_load_frag_coord(&b);
   nir_def *out = nir_iadd(&b, merged, nir_f2u32(&b, nir_channel(&b, pixel, 0)));
   nir_store_output(&b, out, zero, .write_mask = 1);
   nir_validate_shader(b.shader, "before uniform if split");

   struct nvk_cbuf_map map = {.cbuf_count = 2};
   map.cbufs[0].type = NVK_CBUF_TYPE_ROOT_DESC;
   map.cbufs[1].type = NVK_CBUF_TYPE_UBO_DESC;
   map.cbufs[1].desc_set = 0;
   map.cbufs[1].desc_offset = 0x400; /* far set-0 UBO */

   struct switch_nvk_split_nir split_out;
   if (!switch_nvk_split_nir(b.shader, &map, &split_out)) {
      fprintf(stderr, "far set-0 UBO + uniform if/phi failed to split\n");
      abort();
   }

   /* The dead per-draw if must be gone from the rewritten fragment shader. */
   nir_function_impl *fs_impl = nir_shader_get_entrypoint(split_out.fs);
   foreach_list_typed(nir_cf_node, node, node, &fs_impl->body) {
      if (node->type == nir_cf_node_if) {
         fprintf(stderr, "dead per-draw if remained in split fragment shader\n");
         abort();
      }
   }

   /* Fold the generated prologue on both branches. */
   struct model m = {0};
   put(m.header, RECORD_VA, 8);
   put(m.header + 8, 2, 4);
   put(m.header + 12, SWITCH_SPLIT_BATCH_RECORD_BYTES, 4);
   for (unsigned row = 0; row < 2; row++) {
      m.size[row] = 16;
      put(m.records[row], row, 4); /* sel = 0 on row 0, sel = 1 on row 1 */
      put(m.records[row] + SWITCH_SPLIT_FRONTIER_ADDRESS, FRONTIER_VA + 256 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 16, SOURCE_VA + 0x1000 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 24, m.size[row], 4);
      put(m.input[row] + 0, 100 + row, 4); /* ubo_a */
      put(m.input[row] + 4, 200 + row, 4); /* ubo_b */
   }
   run(split_out.prologue, &m, 0);
   run(split_out.prologue, &m, 1);

   uint32_t got0 = 0, got1 = 0;
   for (unsigned i = 0; i < 4; i++) {
      got0 |= (uint32_t)m.output[0][i] << (8 * i);
      got1 |= (uint32_t)m.output[1][i] << (8 * i);
   }
   if (got0 != 220 || got1 != 111) {
      fprintf(stderr, "uniform if/phi folded wrong outputs: got (%u, %u), want (220, 111)\n",
              got0, got1);
      abort();
   }

   ralloc_free(split_out.fs);
   ralloc_free(split_out.prologue);
   ralloc_free(b.shader);
}

static void
test_const_ubo_coalesce_and_tails(void)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options,
                                                  "const-ubo-coalesce");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *one = nir_imm_int(&b, 1);

   /* Multiple constant-offset loads inside chunk [0..16) and [16..32), plus
    * a push word, testing 16/32/64-bit slicing and descriptor caching.
    */
   nir_def *u0 = nir_ldc_nv(&b, 1, 32, one, zero, .base = 0, .align_mul = 4);
   nir_def *u1 = nir_ldc_nv(&b, 1, 32, one, zero, .base = 4, .align_mul = 4);
   nir_def *u2 = nir_ldc_nv(&b, 1, 16, one, zero, .base = 8, .align_mul = 2);
   nir_def *u3 = nir_ldc_nv(&b, 1, 16, one, zero, .base = 10, .align_mul = 2);
   nir_def *u4 = nir_ldc_nv(&b, 1, 32, one, zero, .base = 12, .align_mul = 4);
   nir_def *u5 = nir_ldc_nv(&b, 1, 64, one, zero, .base = 16, .align_mul = 8);
   nir_def *u6 = nir_ldc_nv(&b, 1, 32, one, zero, .base = 24, .align_mul = 4);
   nir_def *push = nir_ldc_nv(&b, 1, 32, zero, zero, .base = PUSH_START, .align_mul = 4);

   nir_def *pack16 = nir_ior(&b, nir_u2u32(&b, u2), nir_ishl_imm(&b, nir_u2u32(&b, u3), 16));
   nir_store_output(&b, u0, zero, .write_mask = 1);
   nir_store_output(&b, u1, zero, .write_mask = 1);
   nir_store_output(&b, pack16, zero, .write_mask = 1);
   nir_store_output(&b, u4, zero, .write_mask = 1);
   nir_store_output(&b, u5, zero, .write_mask = 1);
   nir_store_output(&b, u6, zero, .write_mask = 1);
   nir_store_output(&b, push, zero, .write_mask = 1);
   nir_index_ssa_defs(b.impl);

   struct nvk_cbuf_map map = {.cbuf_count = 2};
   map.cbufs[0].type = NVK_CBUF_TYPE_ROOT_DESC;
   map.cbufs[1].type = NVK_CBUF_TYPE_UBO_DESC;
   struct switch_nvk_split_layout layout = {0};
   struct split s = {.fs = b.shader, .impl = b.impl, .map = &map, .layout = &layout};
   s.computed = rzalloc_array(b.shader, BITSET_WORD, BITSET_WORDS(b.impl->ssa_alloc));
   s.frontier = rzalloc_array(b.shader, BITSET_WORD, BITSET_WORDS(b.impl->ssa_alloc));
   s.slot = rzalloc_array(b.shader, uint32_t, b.impl->ssa_alloc);
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (def)
            BITSET_SET(s.computed, def->index);
      }
   }
   nir_def *values[] = {u0, u1, pack16, u4, u5, u6, push};
   const unsigned slots[] = {0, 4, 8, 12, 16, 24, 28};
   for (unsigned i = 0; i < ARRAY_SIZE(values); ++i) {
      BITSET_SET(s.frontier, values[i]->index);
      s.slot[values[i]->index] = slots[i];
   }
   if (!switch_split_lay_out_cbufs(&s))
      abort();
   nir_shader *pro = switch_split_build_prologue(&s);
   ralloc_free(b.shader);

   /* Structural check: 1 frontier load + 1 cached UBO descriptor + 1 push +
    * 2 coalesced 16B chunk loads + 4 flat tail loads = 9 global loads total,
    * and 0 loops (no per-load byte loop or 21-branch cascade).
    */
   unsigned global_loads = 0;
   unsigned loops = 0;
   nir_function_impl *pro_impl = nir_shader_get_entrypoint(pro);
   nir_foreach_block(block, pro_impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
            if (op == nir_intrinsic_load_global ||
                op == nir_intrinsic_load_global_constant)
               global_loads++;
         }
      }
   }
   foreach_list_typed(nir_cf_node, node, node, &pro_impl->body) {
      if (node->type == nir_cf_node_loop)
         loops++;
   }
   if (global_loads > 10 || loops != 0) {
      fprintf(stderr, "const UBO prologue bloated: %u global loads, %u loops\n",
              global_loads, loops);
      abort();
   }

   /* Exhaustively verify every UBO byte size 0..32 (all 16 tail remainders). */
   struct model m = {0};
   put(m.header, RECORD_VA, 8);
   put(m.header + 8, RECORDS, 4);
   put(m.header + 12, SWITCH_SPLIT_BATCH_RECORD_BYTES, 4);
   for (unsigned row = 0; row < RECORDS; ++row) {
      m.size[row] = row; /* 0..32 inclusive */
      put(m.records[row], 0x55aa0000u | row, 4);
      put(m.records[row] + SWITCH_SPLIT_FRONTIER_ADDRESS, FRONTIER_VA + 256 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 16, SOURCE_VA + 0x1000 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 24, m.size[row], 4);
      for (unsigned byte = 0; byte < 64; ++byte)
         m.input[row][byte] = (uint8_t)(row * 17 + byte * 5 + 1);
   }
   for (unsigned lane = 0; lane < RECORDS; ++lane)
      run(pro, &m, lane);
   for (unsigned row = 0; row < RECORDS; ++row) {
      for (unsigned byte = 0; byte < 28; ++byte) {
         uint8_t want = byte < m.size[row] ? m.input[row][byte] : 0;
         if (m.output[row][byte] != want) {
            fprintf(stderr, "const UBO size=%u byte=%u got=%02x want=%02x\n",
                    row, byte, m.output[row][byte], want);
            abort();
         }
      }
      uint32_t want_push = 0x55aa0000u | row;
      for (unsigned byte = 0; byte < 4; ++byte) {
         if (m.output[row][28 + byte] != ((want_push >> (8 * byte)) & 0xff))
            abort();
      }
   }
   ralloc_free(pro);
}

static void
count_cf(struct exec_list *list, unsigned *ifs, unsigned *loops)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         (*ifs)++;
         nir_if *nif = nir_cf_node_as_if(node);
         count_cf(&nif->then_list, ifs, loops);
         count_cf(&nif->else_list, ifs, loops);
      } else if (node->type == nir_cf_node_loop) {
         (*loops)++;
         count_cf(&nir_cf_node_as_loop(node)->body, ifs, loops);
      }
   }
}

static void
test_dynamic_aligned_ubo_branch_free(void)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "dyn-aligned-ubo");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *dyn_base = nir_iand_imm(
      &b, nir_ldc_nv(&b, 1, 32, zero, zero, .base = PUSH_START, .align_mul = 4), ~7u);

   /* Six aligned dynamic loads sharing dyn_base (matching CA Glass UBO pattern). */
   nir_def *u0 = nir_ldc_nv(&b, 1, 32, nir_imm_int(&b, 1), dyn_base, .base = 0, .align_mul = 8);
   nir_def *u1 = nir_ldc_nv(&b, 1, 32, nir_imm_int(&b, 1), nir_iadd_imm(&b, dyn_base, 4), .base = 0, .align_mul = 4);
   nir_def *u2 = nir_ldc_nv(&b, 1, 64, nir_imm_int(&b, 1), dyn_base, .base = 8, .align_mul = 8);
   nir_def *u3 = nir_ldc_nv(&b, 2, 32, nir_imm_int(&b, 1), dyn_base, .base = 16, .align_mul = 4);
   nir_def *u4 = nir_ldc_nv(&b, 1, 16, nir_imm_int(&b, 1), dyn_base, .base = 24, .align_mul = 2);
   nir_def *u5 = nir_ldc_nv(&b, 1, 8, nir_imm_int(&b, 1), dyn_base, .base = 26, .align_mul = 1);
   nir_def *packed4 = nir_ior(&b, nir_u2u32(&b, u4), nir_ishl_imm(&b, nir_u2u32(&b, u5), 16));

   nir_store_output(&b, u0, zero, .write_mask = 1);
   nir_store_output(&b, u1, zero, .write_mask = 1);
   nir_store_output(&b, u2, zero, .write_mask = 1);
   nir_store_output(&b, u3, zero, .write_mask = 3);
   nir_store_output(&b, packed4, zero, .write_mask = 1);
   nir_index_ssa_defs(b.impl);

   struct nvk_cbuf_map map = {.cbuf_count = 2};
   map.cbufs[0].type = NVK_CBUF_TYPE_ROOT_DESC;
   map.cbufs[1].type = NVK_CBUF_TYPE_UBO_DESC;
   struct switch_nvk_split_layout layout = {0};
   struct split s = {.fs = b.shader, .impl = b.impl, .map = &map, .layout = &layout};
   s.computed = rzalloc_array(b.shader, BITSET_WORD, BITSET_WORDS(b.impl->ssa_alloc));
   s.frontier = rzalloc_array(b.shader, BITSET_WORD, BITSET_WORDS(b.impl->ssa_alloc));
   s.slot = rzalloc_array(b.shader, uint32_t, b.impl->ssa_alloc);
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (def)
            BITSET_SET(s.computed, def->index);
      }
   }
   nir_def *values[] = {u0, u1, u2, u3, packed4};
   const unsigned slots[] = {0, 4, 8, 16, 24};
   for (unsigned i = 0; i < ARRAY_SIZE(values); ++i) {
      BITSET_SET(s.frontier, values[i]->index);
      s.slot[values[i]->index] = slots[i];
   }
   if (!switch_split_lay_out_cbufs(&s))
      abort();
   nir_shader *pro = switch_split_build_prologue(&s);
   ralloc_free(b.shader);

   unsigned ifs = 0, loops = 0;
   count_cf(&nir_shader_get_entrypoint(pro)->body, &ifs, &loops);
   /* Only 2 ifs allowed: active-lane guard + once-per-UBO tail16 guard. */
   if (loops != 0 || ifs > 2) {
      fprintf(stderr, "dynamic aligned UBO prologue not branch-free: %u ifs, %u loops\n",
              ifs, loops);
      abort();
   }

   struct model m = {0};
   put(m.header, RECORD_VA, 8);
   put(m.header + 8, RECORDS, 4);
   put(m.header + 12, SWITCH_SPLIT_BATCH_RECORD_BYTES, 4);
   for (unsigned row = 0; row < RECORDS; ++row) {
      m.size[row] = row; /* 0..32 inclusive */
      m.offset[row] = ((row / 3) % 4) * 8;
      put(m.records[row], m.offset[row], 4);
      put(m.records[row] + SWITCH_SPLIT_FRONTIER_ADDRESS, FRONTIER_VA + 256 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 16, SOURCE_VA + 0x1000 * row, 8);
      put(m.records[row] + SWITCH_SPLIT_BATCH_BUFFERS + 24, m.size[row], 4);
      for (unsigned byte = 0; byte < 64; ++byte)
         m.input[row][byte] = (uint8_t)(row * 23 + byte * 7 + 3);
   }
   for (unsigned lane = 0; lane < RECORDS; ++lane)
      run(pro, &m, lane);
   for (unsigned row = 0; row < RECORDS; ++row) {
      for (unsigned byte = 0; byte < 27; ++byte) {
         unsigned at = m.offset[row] + byte;
         uint8_t want = at < m.size[row] ? m.input[row][at] : 0;
         if (m.output[row][byte] != want) {
            fprintf(stderr, "dyn aligned UBO row=%u size=%u off=%u byte=%u got=%02x want=%02x\n",
                    row, m.size[row], m.offset[row], byte, m.output[row][byte], want);
            abort();
         }
      }
      if (m.output[row][27] != 0)
         abort();
   }
   ralloc_free(pro);
}

static void
test_occupancy_wins(void)
{
   /* Same 8-GPR occupancy bucket (28 vs 30 GPRs -> both 64 warps/SM on GM20B) wins. */
   struct nak_shader_info whole = {.num_instrs = 100, .num_static_cycles = 200, .num_gprs = 28};
   struct nak_shader_info part = {.num_instrs = 80, .num_static_cycles = 180, .num_gprs = 30};
   if (!switch_split_wins(&whole, &part)) {
      fprintf(stderr, "same-occupancy GPR increase was rejected\n");
      abort();
   }

   /* Crossing an occupancy cliff (32 -> 40 GPRs: 64 -> 48 warps/SM) without big cycle win loses. */
   struct nak_shader_info cliff_whole = {.num_instrs = 100, .num_static_cycles = 200, .num_gprs = 32};
   struct nak_shader_info cliff_part = {.num_instrs = 90, .num_static_cycles = 180, .num_gprs = 40};
   if (switch_split_wins(&cliff_whole, &cliff_part)) {
      fprintf(stderr, "occupancy-losing split without sufficient cycle savings should not win\n");
      abort();
   }

   /* Crossing an occupancy cliff WITH large cycle win (>10% occupancy-adjusted) wins. */
   cliff_part.num_static_cycles = 120;
   if (!switch_split_wins(&cliff_whole, &cliff_part)) {
      fprintf(stderr, "high-cycle-saving split should win despite lower occupancy\n");
      abort();
   }
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   test(false);
   test(true);
   for (unsigned index = 0; index < 4; index++)
      for (unsigned branch = 0; branch < 2; branch++) {
         test_local_array(index, branch, 7);
         test_local_array(index, branch, 113);
      }
   test_far_ubo_and_uniform_if_phi();
   test_const_ubo_coalesce_and_tails();
   test_dynamic_aligned_ubo_branch_free();
   test_occupancy_wins();
   glsl_type_singleton_decref();
   puts("33 batched NIR records, 31 inactive lanes, far UBO, uniform if/phi, occupancy wins passed");
   return 0;
}
