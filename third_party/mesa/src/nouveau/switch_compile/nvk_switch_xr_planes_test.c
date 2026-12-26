/* SPDX-License-Identifier: MIT */
/* nvk_switch_xr_planes.c over hand-built fragment programs: a sample, fetch
 * or gather of a joined binding reads its header and the next one (the alpha
 * plane's), each read of plane 0's swizzled RGB10A2Unorm (c / 1023) and plane
 * 1's R8Unorm (b / 255) comes out as Metal's half of the code, at f16 and f32;
 * an alpha gather reads plane 1 alone, a size query and another binding's
 * sample are left as they are.
 */
#include "nvk_switch_xr_planes.h"

#include "nir_builder.h"
#include "util/half_float.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SINK 0x1000
#define JOINED 1
#define OTHER 2

static const nir_shader_compiler_options options = {0};
static int failures;
static const uint64_t joined_bindings[SWITCH_XR_PLANE_WORDS] = {1ull << JOINED};

static void
check(bool ok, const char *what)
{
   if (!ok) {
      fprintf(stderr, "FAIL: %s\n", what);
      failures++;
   }
}

static nir_variable *
texture(nir_shader *s, unsigned binding)
{
   const struct glsl_type *type = glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT);
   nir_variable *var = nir_variable_create(s, nir_var_uniform, type, "t");
   var->data.descriptor_set = 0;
   var->data.binding = binding;
   return var;
}

static nir_def *
texture_read_at(nir_builder *b, nir_variable *var, nir_texop op, unsigned bit_size, unsigned component, float u, float v)
{
   nir_deref_instr *d = nir_build_deref_var(b, var);
   const bool fetch = op == nir_texop_txf, query = op == nir_texop_txs;
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, fetch || query ? 2 + fetch : 3);
   tex->op = op;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = query ? 0 : 2;
   tex->dest_type = query ? nir_type_int32 : bit_size == 16 ? nir_type_float16 : nir_type_float32;
   tex->component = component;
   unsigned at = 0;
   tex->src[at++] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &d->def);
   if (fetch) {
      tex->src[at++] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_ivec2(b, 3, 5));
      tex->src[at++] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   } else if (query) {
      tex->src[at++] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   } else {
      tex->src[at++] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &d->def);
      tex->src[at++] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_vec2(b, u, v));
   }
   nir_def_init(&tex->instr, &tex->def, query ? 2 : 4, query ? 32 : bit_size);
   nir_builder_instr_insert(b, &tex->instr);
   return &tex->def;
}

static nir_shader *
program_at(nir_texop op, unsigned binding, unsigned bit_size, unsigned component, float u, float v)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "xr-planes");
   nir_def *texel = texture_read_at(&b, texture(b.shader, binding), op, bit_size, component, u, v);
   nir_store_global(&b, texel, nir_imm_int64(&b, SINK), .align_mul = 4);
   return b.shader;
}

static nir_shader *
program(nir_texop op, unsigned binding, unsigned bit_size, unsigned component)
{
   return program_at(op, binding, bit_size, component, 0.25f, 0.5f);
}

static void
clean(nir_shader *s)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_opt_copy_prop);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_opt_dce);
   } while (progress);
}

struct reads {
   unsigned plane0_tex, plane1_tex, plane0_tg4, plane1_tg4, txs, other;
};

static struct reads
reads_of(nir_shader *s)
{
   struct reads r = {0};
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            const bool alpha = (tex->backend_flags & SWITCH_NVK_TEX_ALPHA_PLANE) != 0;
            if (tex->op == nir_texop_txs) {
               r.txs++;
            } else if (tex->op == nir_texop_tg4) {
               if (alpha)
                  r.plane1_tg4++;
               else
                  r.plane0_tg4++;
            } else if (alpha) {
               r.plane1_tex++;
            } else if (tex->def.bit_size == 32 && tex->dest_type == nir_type_float32) {
               r.plane0_tex++;
            } else {
               r.other++;
            }
         }
      }
   }
   return r;
}

/* Evaluate a lowered program with explicit hardware returns for plane 0/1 tex, 4-channel tg4 taps, and txs size */
static void
eval_program(nir_shader *s, const float word[4], const float alpha[4], const float tg4_taps[4][4], int w, int h,
             float out[4])
{
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            b.cursor = nir_before_instr(instr);
            if (tex->op == nir_texop_txs) {
               nir_def_replace(&tex->def, nir_imm_ivec2(&b, w, h));
               continue;
            }
            const float *v;
            if (tex->op == nir_texop_tg4) {
               const unsigned c = (tex->backend_flags & SWITCH_NVK_TEX_ALPHA_PLANE) ? 3u : tex->component;
               v = tg4_taps[c];
            } else {
               v = (tex->backend_flags & SWITCH_NVK_TEX_ALPHA_PLANE) ? alpha : word;
            }
            nir_def_replace(&tex->def, nir_imm_vec4(&b, v[0], v[1], v[2], v[3]));
         }
      }
   }
   clean(s);
   for (unsigned i = 0; i < 4; i++)
      out[i] = NAN;
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_global)
               continue;
            nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
            if (!nir_src_is_const(store->src[0]))
               continue;
            for (unsigned i = 0; i < 4; i++)
               out[i] = nir_src_comp_as_float(store->src[0], i);
         }
      }
   }
}

static void
joined_at(nir_shader *s, const float word[4], const float alpha[4], float out[4])
{
   const float taps[4][4] = {
      {word[0], word[0], word[0], word[0]},
      {word[1], word[1], word[1], word[1]},
      {word[2], word[2], word[2], word[2]},
      {alpha[0], alpha[0], alpha[0], alpha[0]},
   };
   eval_program(s, word, alpha, taps, 64, 64, out);
}

static float
half_of(double exact)
{
   return _mesa_half_to_float(_mesa_float_to_half((float)exact));
}

static int
half_order(float x)
{
   const uint16_t h = _mesa_float_to_half(x);
   return (h & 0x8000u) ? -(int)(h & 0x7fffu) : (int)(h & 0x7fffu);
}

static void
test_reads(void)
{
   for (unsigned bits = 16; bits <= 32; bits += 16) {
      nir_shader *fetch = program(nir_texop_txf, JOINED, bits, 0);
      check(switch_nvk_xr_planes(fetch, joined_bindings), "a joined fetch is joined");
      nir_validate_shader(fetch, "after switch_nvk_xr_planes fetch");
      const struct reads rf = reads_of(fetch);
      check(rf.plane0_tex == 1 && rf.plane1_tex == 1 && rf.plane0_tg4 == 0 && rf.plane1_tg4 == 0 && rf.txs == 0 &&
               rf.other == 0,
            "a fetch reads plane 0 and plane 1 once each");
      ralloc_free(fetch);

      nir_shader *sample = program(nir_texop_tex, JOINED, bits, 0);
      check(switch_nvk_xr_planes(sample, joined_bindings), "a joined sample is joined");
      nir_validate_shader(sample, "after switch_nvk_xr_planes sample");
      const struct reads rs = reads_of(sample);
      check(rs.plane0_tex == 1 && rs.plane1_tex == 1 && rs.plane0_tg4 == 3 && rs.plane1_tg4 == 1 && rs.txs == 1 &&
               rs.other == 0,
            "a 2D sample emits paired tex, four tg4 gathers, and one txs");
      ralloc_free(sample);
   }
   nir_shader *other = program(nir_texop_tex, OTHER, 32, 0);
   check(!switch_nvk_xr_planes(other, joined_bindings), "another binding's sample is left");
   ralloc_free(other);
   nir_shader *size = program(nir_texop_txs, JOINED, 32, 0);
   check(!switch_nvk_xr_planes(size, joined_bindings), "a size query reads plane 0's header as it is");
   ralloc_free(size);
   nir_shader *vertex = program(nir_texop_tex, JOINED, 32, 0);
   vertex->info.stage = MESA_SHADER_VERTEX;
   check(!switch_nvk_xr_planes(vertex, joined_bindings), "a vertex stage is left");
   ralloc_free(vertex);
   uint64_t high_bindings[SWITCH_XR_PLANE_WORDS] = {0};
   high_bindings[1] = 1ull << JOINED;
   nir_shader *high = program(nir_texop_tex, 64 + JOINED, 32, 0);
   check(switch_nvk_xr_planes(high, high_bindings), "a binding past 63 reads both planes");
   nir_validate_shader(high, "after switch_nvk_xr_planes high");
   const struct reads rh = reads_of(high);
   check(rh.plane0_tex == 1 && rh.plane1_tex == 1 && rh.plane0_tg4 == 3 && rh.plane1_tg4 == 1 && rh.txs == 1 &&
            rh.other == 0,
         "the high binding reads both planes and emits bilinear gathers");
   ralloc_free(high);
}

static void
test_values(void)
{
   const unsigned codes[] = {0, 1, 127, 383, 384, 385, 512, 640, 893, 894, 1000, 1022, 1023};
   const unsigned bytes[] = {0, 1, 77, 128, 250, 254, 255};
   for (unsigned bits = 16; bits <= 32; bits += 16) {
      for (unsigned i = 0; i < ARRAY_SIZE(codes); i++) {
         const unsigned r = codes[i], g = codes[(i + 4) % ARRAY_SIZE(codes)], bl = codes[(i + 9) % ARRAY_SIZE(codes)];
         const unsigned a = bytes[i % ARRAY_SIZE(bytes)];
         const float word[4] = {r / 1023.0f, g / 1023.0f, bl / 1023.0f, 1.0f};
         const float alpha[4] = {a / 255.0f, 0, 0, 1};
         for (unsigned op_i = 0; op_i < 2; op_i++) {
            nir_shader *s = program(op_i ? nir_texop_txf : nir_texop_tex, JOINED, bits, 0);
            switch_nvk_xr_planes(s, joined_bindings);
            float got[4];
            joined_at(s, word, alpha, got);
            const float want[4] = {half_of((r - 384.0) / 510.0), half_of((g - 384.0) / 510.0),
                                   half_of((bl - 384.0) / 510.0), half_of(a / 255.0)};
            char what[128];
            snprintf(what, sizeof(what), "%s f%u codes %u %u %u alpha %u: %g %g %g %g, want %g %g %g %g",
                     op_i ? "txf" : "tex", bits, r, g, bl, a, got[0], got[1], got[2], got[3], want[0], want[1],
                     want[2], want[3]);
            check(memcmp(got, want, sizeof(want)) == 0, what);
            ralloc_free(s);
         }
      }
   }
}

static void
test_gathers(void)
{
   nir_shader *alpha = program(nir_texop_tg4, JOINED, 32, 3);
   switch_nvk_xr_planes(alpha, joined_bindings);
   nir_validate_shader(alpha, "after switch_nvk_xr_planes tg4 alpha");
   const struct reads ra = reads_of(alpha);
   check(ra.plane0_tg4 == 0 && ra.plane1_tg4 == 1 && ra.plane0_tex == 0 && ra.plane1_tex == 0,
         "an alpha gather reads plane 1 alone");
   nir_foreach_function_impl(impl, alpha) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex)
               check(nir_instr_as_tex(instr)->component == 0, "an alpha gather gathers plane 1's red");
         }
      }
   }
   const float bytes[4] = {0, 77 / 255.0f, 128 / 255.0f, 1};
   const float btaps[4][4] = {
      {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {bytes[0], bytes[1], bytes[2], bytes[3]}};
   float got[4];
   eval_program(alpha, bytes, bytes, btaps, 64, 64, got);
   check(got[0] == 0 && got[1] == half_of(77 / 255.0) && got[2] == half_of(128 / 255.0) && got[3] == 1,
         "an alpha gather's four bytes over 255");
   ralloc_free(alpha);

   nir_shader *green = program(nir_texop_tg4, JOINED, 32, 1);
   switch_nvk_xr_planes(green, joined_bindings);
   nir_validate_shader(green, "after switch_nvk_xr_planes tg4 green");
   const struct reads rg = reads_of(green);
   check(rg.plane0_tg4 == 1 && rg.plane1_tg4 == 0 && rg.plane0_tex == 0 && rg.plane1_tex == 0,
         "a colour gather reads plane 0 alone");
   const float codes[4] = {384 / 1023.0f, 894 / 1023.0f, 0, 1};
   const float ctaps[4][4] = {
      {0, 0, 0, 0}, {codes[0], codes[1], codes[2], codes[3]}, {0, 0, 0, 0}, {0, 0, 0, 0}};
   eval_program(green, codes, codes, ctaps, 64, 64, got);
   check(got[0] == 0 && got[1] == 1 && got[2] == half_of(-384 / 510.0) && got[3] == half_of(639 / 510.0),
         "a colour gather's four codes");
   ralloc_free(green);
}

static void
test_linear_and_nearest(void)
{
   /* Saddle quad (c00, c10, c01, c11) with large contrast and near-zero mean, sampled at +1/3 texel
    * with GM20B's 8-bit product weights (114, 57, 57, 28)/256: reconstructed bilinear must match
    * Metal's 85/256 separable filter exactly (0 half steps) and nearest taps must stay exact.
    */
   const unsigned c[4][4] = {
      {0, 1023, 1023, 0},
      {384, 385, 383, 384},
      {0, 768, 512, 1023},
      {12, 240, 200, 30},
   };
   const float u = (0.5f + 1.0f / 3.0f) / 64.0f;
   const float v = (0.5f + 1.0f / 3.0f) / 64.0f;
   float taps[4][4];
   float hw_word[4] = {0, 0, 0, 1}, hw_alpha[4] = {0, 0, 0, 1};
   for (unsigned ch = 0; ch < 4; ch++) {
      const float codes = ch < 3 ? 1023.0f : 255.0f;
      /* NIR tg4 order: x=(0,1), y=(1,1), z=(1,0), w=(0,0) */
      taps[ch][0] = c[ch][2] / codes;
      taps[ch][1] = c[ch][3] / codes;
      taps[ch][2] = c[ch][1] / codes;
      taps[ch][3] = c[ch][0] / codes;
      const float q = (114.0f * c[ch][0] + 57.0f * c[ch][1] + 57.0f * c[ch][2] + 28.0f * c[ch][3]) / (256.0f * codes);
      if (ch < 3)
         hw_word[ch] = q;
      else
         hw_alpha[0] = q;
   }
   for (unsigned bits = 16; bits <= 32; bits += 16) {
      nir_shader *s = program_at(nir_texop_tex, JOINED, bits, 0, u, v);
      switch_nvk_xr_planes(s, joined_bindings);
      float got[4];
      eval_program(s, hw_word, hw_alpha, taps, 64, 64, got);
      const double w = 85.0 / 256.0, inv = 1.0 - w;
      for (unsigned ch = 0; ch < 4; ch++) {
         const double zero = ch < 3 ? 384.0 : 0.0, scale = ch < 3 ? 510.0 : 255.0;
         const double top = (c[ch][0] * inv + c[ch][1] * w);
         const double bot = (c[ch][2] * inv + c[ch][3] * w);
         const double want = (top * inv + bot * w - zero) / scale;
         const int dist = abs(half_order(got[ch]) - half_order((float)want));
         char what[128];
         snprintf(what, sizeof(what), "linear f%u ch%u got %g want %g (dist=%d)", bits, ch, got[ch], want, dist);
         check(dist <= 1, what);
      }
      ralloc_free(s);

      const float near_word[4] = {taps[0][3], taps[1][3], taps[2][3], 1.0f};
      const float near_alpha[4] = {taps[3][3], 0, 0, 1};
      nir_shader *ns = program_at(nir_texop_tex, JOINED, bits, 0, u, v);
      switch_nvk_xr_planes(ns, joined_bindings);
      eval_program(ns, near_word, near_alpha, taps, 64, 64, got);
      const float want_near[4] = {half_of((c[0][0] - 384.0) / 510.0), half_of((c[1][0] - 384.0) / 510.0),
                                  half_of((c[2][0] - 384.0) / 510.0), half_of(c[3][0] / 255.0)};
      check(memcmp(got, want_near, sizeof(want_near)) == 0, "nearest tap stays exact even at fractional uv");
      ralloc_free(ns);

      const float mip_word[4] = {600 / 1023.0f, 600 / 1023.0f, 600 / 1023.0f, 1.0f};
      const float mip_alpha[4] = {100 / 255.0f, 0, 0, 1};
      nir_shader *ms = program_at(nir_texop_tex, JOINED, bits, 0, u, v);
      switch_nvk_xr_planes(ms, joined_bindings);
      eval_program(ms, mip_word, mip_alpha, taps, 64, 64, got);
      const float want_mip[4] = {half_of((600.0 - 384.0) / 510.0), half_of((600.0 - 384.0) / 510.0),
                                 half_of((600.0 - 384.0) / 510.0), half_of(100.0 / 255.0)};
      check(memcmp(got, want_mip, sizeof(want_mip)) == 0, "non-level-0 read falls back to decoded hw");
      ralloc_free(ms);
   }
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   test_reads();
   test_values();
   test_gathers();
   test_linear_and_nearest();
   glsl_type_singleton_decref();
   if (failures)
      return 1;
   puts("joined samples, fetches, gathers and bilinear reads of both planes passed");
   return 0;
}
