/*
 * Copyright © 2026 Bruno St John
 * SPDX-License-Identifier: MIT
 *
 * Switch: see nvk_switch_xr_planes.h.
 */

#include "nvk_switch_xr_planes.h"

#include "nir_builder.h"
#include "util/u_dynarray.h"

_Thread_local uint64_t switch_nvk_xr_plane_bindings_current[SWITCH_XR_PLANE_WORDS];

static bool
joined_binding(nir_tex_instr *tex, const uint64_t *bindings)
{
   const int at = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (at < 0)
      return false;
   nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(tex->src[at].src));
   return var != NULL && var->data.descriptor_set == 0 &&
          var->data.binding < 64 * SWITCH_XR_PLANE_WORDS &&
          ((bindings[var->data.binding / 64] >> (var->data.binding % 64)) & 1);
}

static bool
is_target_tex(nir_tex_instr *tex, const uint64_t *bindings)
{
   if ((tex->backend_flags & SWITCH_NVK_TEX_ALPHA_PLANE) || tex->is_shadow || !joined_binding(tex, bindings))
      return false;
   switch (tex->op) {
   case nir_texop_tex:
   case nir_texop_txb:
   case nir_texop_txl:
   case nir_texop_txd:
   case nir_texop_txf:
   case nir_texop_tg4:
      break;
   default:
      return false;
   }
   return nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;
}

static bool
can_bilinear(nir_tex_instr *tex)
{
   switch (tex->op) {
   case nir_texop_tex:
   case nir_texop_txb:
   case nir_texop_txl:
   case nir_texop_txd:
      break;
   default:
      return false;
   }
   return tex->sampler_dim == GLSL_SAMPLER_DIM_2D && !tex->is_array && !tex->is_sparse &&
          tex->def.num_components == 4 &&
          nir_tex_instr_src_index(tex, nir_tex_src_coord) >= 0 &&
          nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 &&
          nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) >= 0 &&
          nir_tex_instr_src_index(tex, nir_tex_src_projector) < 0;
}

static nir_def *
to_half(nir_builder *b, nir_def *x, unsigned bit_size)
{
   nir_def *h = nir_f2f16_rtne(b, x);
   return bit_size == 16 ? h : nir_f2f32(b, h);
}

static nir_def *
decode_code(nir_builder *b, nir_def *v, double codes, double zero, double scale, unsigned bit_size)
{
   nir_def *code = nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, v, codes), 0.5));
   nir_def *x = nir_fmul_imm(b, nir_fadd_imm(b, code, -zero), 1.0 / scale);
   return to_half(b, x, bit_size);
}

static nir_def *
decode_raw(nir_builder *b, nir_def *v, double codes, double zero, double scale, unsigned bit_size)
{
   nir_def *x = nir_fmul_imm(b, nir_fadd_imm(b, nir_fmul_imm(b, v, codes), -zero), 1.0 / scale);
   return to_half(b, x, bit_size);
}

static nir_def *
emit_tg4(nir_builder *b, nir_tex_instr *tex, unsigned component, bool alpha_plane)
{
   const int tex_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   const int smp_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   const int coord_idx = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const int off_idx = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   nir_tex_instr *tg4 = nir_tex_instr_create(b->shader, off_idx >= 0 ? 4 : 3);
   tg4->op = nir_texop_tg4;
   tg4->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tg4->coord_components = 2;
   tg4->dest_type = nir_type_float32;
   tg4->component = component;
   if (alpha_plane)
      tg4->backend_flags |= SWITCH_NVK_TEX_ALPHA_PLANE;
   unsigned at = 0;
   tg4->src[at++] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, tex->src[tex_idx].src.ssa);
   tg4->src[at++] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, tex->src[smp_idx].src.ssa);
   tg4->src[at++] = nir_tex_src_for_ssa(nir_tex_src_coord, tex->src[coord_idx].src.ssa);
   if (off_idx >= 0)
      tg4->src[at++] = nir_tex_src_for_ssa(nir_tex_src_offset, tex->src[off_idx].src.ssa);
   nir_def_init(&tg4->instr, &tg4->def, 4, 32);
   nir_builder_instr_insert(b, &tg4->instr);
   return &tg4->def;
}

static nir_def *
emit_txs(nir_builder *b, nir_tex_instr *tex)
{
   const int tex_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   nir_tex_instr *txs = nir_tex_instr_create(b->shader, 2);
   txs->op = nir_texop_txs;
   txs->sampler_dim = GLSL_SAMPLER_DIM_2D;
   txs->dest_type = nir_type_int32;
   txs->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, tex->src[tex_idx].src.ssa);
   txs->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   nir_def_init(&txs->instr, &txs->def, 2, 32);
   nir_builder_instr_insert(b, &txs->instr);
   return &txs->def;
}

/* GM20B's TMU quantizes 2x2 bilinear weights to 8-bit products summing to 256,
 * shifting saddle-quad 10-bit codes by up to ~0.9 codes (hundreds/thousands of
 * f16 steps near zero). Reconstruct separable 1/256-snapped bilinear in f32
 * from TLD4 taps when the hardware sample is a level-0 bilinear blend, falling
 * back to exact code decode on nearest taps and linear decode otherwise.
 */
static void
lower_bilinear(nir_builder *b, nir_tex_instr *tex, nir_tex_instr *alpha, unsigned bit_size, nir_def *lanes[4])
{
   nir_def *taps[4] = {
      emit_tg4(b, tex, 0, false),
      emit_tg4(b, tex, 1, false),
      emit_tg4(b, tex, 2, false),
      emit_tg4(b, tex, 0, true),
   };
   nir_def *hw[4] = {
      nir_channel(b, &tex->def, 0),
      nir_channel(b, &tex->def, 1),
      nir_channel(b, &tex->def, 2),
      nir_channel(b, &alpha->def, 0),
   };

   nir_def *size = nir_u2f32(b, emit_txs(b, tex));
   const int coord_idx = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   nir_def *coord = nir_channels(b, tex->src[coord_idx].src.ssa, 0x3);
   if (coord->bit_size != 32)
      coord = nir_f2f32(b, coord);
   nir_def *p = nir_fadd_imm(b, nir_fmul(b, coord, size), -0.5);
   nir_def *pq = nir_fmul_imm(b, nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, p, 256.0), 0.5)), 1.0 / 256.0);
   nir_def *w = nir_fsub(b, pq, nir_ffloor(b, pq));
   nir_def *wx = nir_channel(b, w, 0);
   nir_def *wy = nir_channel(b, w, 1);
   nir_def *omx = nir_fsub(b, nir_imm_float(b, 1.0f), wx);
   nir_def *omy = nir_fsub(b, nir_imm_float(b, 1.0f), wy);

   nir_def *is_tap = nir_imm_false(b);
   for (unsigned k = 0; k < 4; k++) {
      nir_def *corner = nir_imm_true(b);
      for (unsigned c = 0; c < 4; c++) {
         nir_def *diff = nir_fabs(b, nir_fsub(b, hw[c], nir_channel(b, taps[c], k)));
         corner = nir_iand(b, corner, nir_fle_imm(b, diff, 1e-6));
      }
      is_tap = nir_ior(b, is_tap, corner);
   }

   nir_def *lin_out[4];
   nir_def *hw_out[4];
   nir_def *all_ok = nir_imm_true(b);
   for (unsigned c = 0; c < 4; c++) {
      const double codes = c < 3 ? 1023.0 : 255.0;
      const double zero = c < 3 ? 384.0 : 0.0;
      const double scale = c < 3 ? 510.0 : 255.0;
      /* NIR tg4 components: x=(0,1), y=(1,1), z=(1,0), w=(0,0) */
      nir_def *t01 = nir_channel(b, taps[c], 0);
      nir_def *t11 = nir_channel(b, taps[c], 1);
      nir_def *t10 = nir_channel(b, taps[c], 2);
      nir_def *t00 = nir_channel(b, taps[c], 3);
      nir_def *c00 = nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, t00, codes), 0.5));
      nir_def *c10 = nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, t10, codes), 0.5));
      nir_def *c01 = nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, t01, codes), 0.5));
      nir_def *c11 = nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, t11, codes), 0.5));
      nir_def *top = nir_fadd(b, nir_fmul(b, omx, c00), nir_fmul(b, wx, c10));
      nir_def *bot = nir_fadd(b, nir_fmul(b, omx, c01), nir_fmul(b, wx, c11));
      nir_def *val = nir_fadd(b, nir_fmul(b, omy, top), nir_fmul(b, wy, bot));
      nir_def *lin_unorm = nir_fmul_imm(b, val, 1.0 / codes);
      nir_def *lo = nir_fmin(b, nir_fmin(b, t00, t10), nir_fmin(b, t01, t11));
      nir_def *hi = nir_fmax(b, nir_fmax(b, t00, t10), nir_fmax(b, t01, t11));
      nir_def *tol = nir_fadd_imm(b, nir_fmul_imm(b, nir_fsub(b, hi, lo), 3.0 / 256.0), 1e-3);
      all_ok = nir_iand(b, all_ok, nir_fge(b, tol, nir_fabs(b, nir_fsub(b, hw[c], lin_unorm))));
      lin_out[c] = to_half(b, nir_fmul_imm(b, nir_fadd_imm(b, val, -zero), 1.0 / scale), bit_size);
      hw_out[c] = nir_bcsel(b, is_tap, decode_code(b, hw[c], codes, zero, scale, bit_size),
                            decode_raw(b, hw[c], codes, zero, scale, bit_size));
   }

   nir_def *use_lin = nir_iand(b, nir_inot(b, is_tap), all_ok);
   for (unsigned c = 0; c < 4; c++)
      lanes[c] = nir_bcsel(b, use_lin, lin_out[c], hw_out[c]);
}

static void
join_tex(nir_builder *b, nir_tex_instr *tex)
{
   const unsigned bit_size = tex->def.bit_size, n = tex->def.num_components;
   tex->dest_type = nir_type_float32;
   tex->def.bit_size = 32;
   b->cursor = nir_after_instr(&tex->instr);
   const uint32_t math = b->fp_math_ctrl;
   b->fp_math_ctrl = math | nir_fp_exact;
   nir_def *lanes[NIR_MAX_VEC_COMPONENTS];
   if (tex->op == nir_texop_tg4 && tex->component == 3) {
      tex->backend_flags |= SWITCH_NVK_TEX_ALPHA_PLANE;
      tex->component = 0;
      for (unsigned i = 0; i < n; i++)
         lanes[i] = decode_code(b, nir_channel(b, &tex->def, i), 255.0, 0.0, 255.0, bit_size);
   } else if (tex->op == nir_texop_tg4) {
      for (unsigned i = 0; i < n; i++)
         lanes[i] = decode_code(b, nir_channel(b, &tex->def, i), 1023.0, 384.0, 510.0, bit_size);
   } else {
      nir_tex_instr *alpha = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
      alpha->backend_flags |= SWITCH_NVK_TEX_ALPHA_PLANE;
      nir_builder_instr_insert(b, &alpha->instr);
      if (can_bilinear(tex)) {
         lower_bilinear(b, tex, alpha, bit_size, lanes);
      } else if (tex->op == nir_texop_txf) {
         for (unsigned i = 0; i < n; i++)
            lanes[i] = i < 3 ? decode_code(b, nir_channel(b, &tex->def, i), 1023.0, 384.0, 510.0, bit_size)
                             : decode_code(b, nir_channel(b, &alpha->def, 0), 255.0, 0.0, 255.0, bit_size);
      } else {
         for (unsigned i = 0; i < n; i++)
            lanes[i] = i < 3 ? decode_raw(b, nir_channel(b, &tex->def, i), 1023.0, 384.0, 510.0, bit_size)
                             : decode_raw(b, nir_channel(b, &alpha->def, 0), 255.0, 0.0, 255.0, bit_size);
      }
   }
   b->fp_math_ctrl = math;
   nir_def *joined = nir_vec(b, lanes, n);
   nir_def_rewrite_uses_after(&tex->def, joined);
}

bool
switch_nvk_xr_planes(nir_shader *nir, const uint64_t *bindings)
{
   uint64_t any = 0;
   for (unsigned w = 0; w < SWITCH_XR_PLANE_WORDS; w++)
      any |= bindings[w];
   if (!any || nir->info.stage != MESA_SHADER_FRAGMENT)
      return false;

   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      struct util_dynarray targets;
      util_dynarray_init(&targets, nir);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex && is_target_tex(nir_instr_as_tex(instr), bindings))
               util_dynarray_append_typed(&targets, nir_tex_instr *, nir_instr_as_tex(instr));
         }
      }
      if (util_dynarray_num_elements(&targets, nir_tex_instr *) == 0) {
         util_dynarray_fini(&targets);
         continue;
      }
      nir_builder b = nir_builder_create(impl);
      util_dynarray_foreach(&targets, nir_tex_instr *, it)
         join_tex(&b, *it);
      util_dynarray_fini(&targets);
      nir_progress(true, impl, nir_metadata_control_flow);
      progress = true;
   }
   return progress;
}
