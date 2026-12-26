/* SPDX-License-Identifier: MIT */
#include "nak_private.h"
#include "nir_builder.h"
#include <stdio.h>
#include <stdlib.h>

static const struct nir_shader_compiler_options options = {0};

static void
require(bool ok, const char *what)
{
   if (!ok) {
      fprintf(stderr, "%s\n", what);
      abort();
   }
}

static unsigned
count_alu(nir_shader *nir, nir_op op, unsigned bit_size)
{
   unsigned n = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            n += alu->op == op && (!bit_size || alu->def.bit_size == bit_size);
         }
      }
   }
   return n;
}

static nir_intrinsic_instr *
find_intrinsic(nir_shader *nir, nir_intrinsic_op op)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == op)
               return nir_instr_as_intrinsic(instr);
         }
      }
   }
   abort();
}

/* metal2vulkan's tests of |x|'s bits against K, and their integer answers */
enum { MAG_LT_K, MAG_GE_K, K_LT_MAG, K_GE_MAG, MAG_EQ_K, MAG_NE_K, TESTS };

static nir_def *
integer_test(nir_builder *b, unsigned test, nir_def *mag, nir_def *k)
{
   switch (test) {
   case MAG_LT_K: return nir_ult(b, mag, k);
   case MAG_GE_K: return nir_uge(b, mag, k);
   case K_LT_MAG: return nir_ult(b, k, mag);
   case K_GE_MAG: return nir_uge(b, k, mag);
   case MAG_EQ_K: return nir_ieq(b, mag, k);
   default: return nir_ine(b, mag, k);
   }
}

static bool
integer_answer(unsigned test, uint32_t mag, uint32_t k)
{
   switch (test) {
   case MAG_LT_K: return mag < k;
   case MAG_GE_K: return mag >= k;
   case K_LT_MAG: return k < mag;
   case K_GE_MAG: return k >= mag;
   case MAG_EQ_K: return mag == k;
   default: return mag != k;
   }
}

/* nak_nir_lower_float_tests rewrites the test as a float compare, which NIR's
 * constant folding then evaluates: it must give the integer test's answer
 */
static void
float_test(unsigned test, uint32_t k, uint32_t x, bool ftz)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "float-test");
   if (ftz)
      b.shader->info.float_controls_execution_mode = FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO_FP32;
   nir_def *mag = nir_iand_imm(&b, nir_imm_int(&b, x), 0x7fffffff);
   nir_def *answer = integer_test(&b, test, mag, nir_imm_int(&b, k));
   nir_def *zero = nir_imm_int(&b, 0);
   nir_store_ssbo(&b, nir_b2i32(&b, answer), zero, zero);
   require(nak_nir_lower_float_tests(b.shader), "an integer float test left as it was");
   nir_opt_dce(b.shader);
   require(count_alu(b.shader, nir_op_iand, 0) == 0, "the magnitude mask kept");
   nir_opt_constant_folding(b.shader);
   nir_src stored = find_intrinsic(b.shader, nir_intrinsic_store_ssbo)->src[0];
   if (!nir_src_is_const(stored) || nir_src_as_uint(stored) != integer_answer(test, x & 0x7fffffff, k)) {
      fprintf(stderr, "test %u K %08x x %08x ftz %u\n", test, k, x, ftz);
      abort();
   }
   ralloc_free(b.shader);
}

static nir_def *
nan_guarded_texel(nir_builder *b, nir_def *x)
{
   nir_def *nan = nir_ult(b, nir_imm_int(b, 0x7f800000), nir_iand_imm(b, x, 0x7fffffff));
   return nir_bcsel(b, nan, x, nir_f2f32(b, nir_f2f16_rtne(b, x)));
}

static nir_def *
not_a_half(nir_builder *b, nir_def *x)
{
   return nir_fmul_imm(b, x, 3.0);
}

/* NAK's late loop on SM53: its rules and its narrowing of half phis */
static void
late_rules(nir_shader *nir)
{
   const struct nak_compiler nak = {.sm = 53};
   while (nak_nir_lower_algebraic_late(nir, &nak) | nak_nir_narrow_half_phis(nir)) {
      nir_opt_constant_folding(nir);
      nir_opt_copy_prop(nir);
      nir_opt_dce(nir);
   }
}

/* f2f32(f2f16_rtz(c ? constant : arm(x))), as nvk_switch_round.c leaves a
 * half target's output, after the late rules
 */
static nir_shader *
half_target_output(nir_def *(*arm)(nir_builder *, nir_def *), float constant)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "half-output");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *x = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *c = nir_ine_imm(&b, nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 4)), 0);
   nir_def *v = nir_bcsel(&b, c, nir_imm_float(&b, constant), arm(&b, x));
   nir_store_ssbo(&b, nir_f2f32(&b, nir_f2f16_rtz(&b, v)), zero, nir_imm_int(&b, 8));
   late_rules(b.shader);
   return b.shader;
}

static unsigned
count_phis(nir_shader *nir, unsigned bit_size)
{
   unsigned n = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_phi(phi, block)
            n += phi->def.bit_size == bit_size;
      }
   }
   return n;
}

/* A phi of two values, halves held widened or floats that are no half, read
 * through `use`, after the late loop
 */
static nir_shader *
phi_of(bool halves, nir_op use)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "half-phi");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *x = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *h = nir_f2f16_rtne(&b, x);
   nir_push_if(&b, nir_ine_imm(&b, nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 4)), 0));
   nir_def *then_value = halves ? nir_f2f32(&b, h) : nir_fmul_imm(&b, x, 3.0);
   nir_push_else(&b, NULL);
   nir_def *else_value = halves ? nir_f2f32(&b, nir_fneg(&b, h)) : nir_fmul_imm(&b, x, 5.0);
   nir_pop_if(&b, NULL);
   nir_def *phi = nir_if_phi(&b, then_value, else_value);
   nir_store_ssbo(&b, nir_build_alu1(&b, use, phi), zero, nir_imm_int(&b, 8));
   late_rules(b.shader);
   return b.shader;
}

static void
half_phis(void)
{
   nir_shader *halves = phi_of(true, nir_op_f2f16_rtne);
   require(count_phis(halves, 16) == 1 && count_phis(halves, 32) == 0, "a phi of halves left 32-bit");
   require(count_alu(halves, nir_op_f2f32, 0) == 0, "a half widened for its phi");
   require(count_alu(halves, nir_op_f2f16_rtne, 0) == 1, "a half narrowed again after its phi");
   ralloc_free(halves);

   nir_shader *output = phi_of(false, nir_op_f2f16_rtz);
   require(count_phis(output, 32) == 1 && count_alu(output, nir_op_f2f16_rtz, 0) == 1,
           "a half target's rounding moved onto a phi's float sources");
   ralloc_free(output);
}

/* textureWriteRoundingMode 2: metal2vulkan narrows a half target's output to nearest even itself
 * (pipeline/color_writes.rs HALF_NEAREST); nvk_switch_round.c's pair on that half folds away
 * (f2f16_rtz(f2f32(a@16)) -> a) and leaves its rounding
 */
static void
nearest_even_output_survives(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "mode-2-output");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *x = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *rounded = nir_f2f32(&b, nir_f2f16_rtne(&b, x));
   nir_store_ssbo(&b, nir_f2f32(&b, nir_f2f16_rtz(&b, rounded)), zero, nir_imm_int(&b, 8));
   late_rules(b.shader);
   require(count_alu(b.shader, nir_op_f2f16_rtz, 0) == 0, "a nearest-even half rounded toward zero again");
   require(count_alu(b.shader, nir_op_f2f16_rtne, 0) == 1, "the translator's nearest-even rounding lost");
   ralloc_free(b.shader);
}

static void
half_target_rounding(void)
{
   nir_shader *texel = half_target_output(nan_guarded_texel, 0.0f);
   require(count_alu(texel, nir_op_f2f16_rtz, 0) == 0, "a texel's output kept its rounding");
   require(count_alu(texel, nir_op_f2f16_rtne, 0) == 1, "a texel not narrowed once");
   require(count_alu(texel, nir_op_ult, 0) == 0, "a texel's NaN guard kept");
   require(count_alu(texel, nir_op_bcsel, 16) == 1, "the select not made of halves");
   ralloc_free(texel);

   nir_shader *wide = half_target_output(not_a_half, 0.0f);
   require(count_alu(wide, nir_op_f2f16_rtz, 0) == 1 && count_alu(wide, nir_op_bcsel, 32) == 1,
           "a float that is not a half narrowed through its select");
   ralloc_free(wide);

   nir_shader *odd = half_target_output(nan_guarded_texel, 0.3f);
   require(count_alu(odd, nir_op_f2f16_rtz, 0) == 1, "a constant that is not a half rounded");
   ralloc_free(odd);
}

/* nak_nir_strip_half_rounding: an output to a half target reads the float the
 * pair rounds, any other output keeps it
 */
static bool
strips(uint8_t half_targets)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "strip");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *y = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_fs_out_nv(&b, nir_f2f32(&b, nir_f2f16_rtz(&b, y)), .base = NAK_FS_OUT_COLOR1 + 8);
   const bool progress = nak_nir_strip_half_rounding(b.shader, half_targets);
   nir_intrinsic_instr *out = find_intrinsic(b.shader, nir_intrinsic_fs_out_nv);
   const bool reads_y = nir_scalar_resolved(out->src[0].ssa, 0).def == y;
   require(progress == reads_y, "progress and the output disagree");
   ralloc_free(b.shader);
   return reads_y;
}

static unsigned
count_compares_of(nir_shader *nir, unsigned src_bit_size)
{
   unsigned n = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            n += nir_op_infos[alu->op].output_type == nir_type_bool1 &&
                 nir_src_bit_size(alu->src[0].src) == src_bit_size;
         }
      }
   }
   return n;
}

/* Core Animation's transfer curve on a half held widened: its magnitude
 * compared with a half parameter and narrowed, its sign tested against zero
 * and given back to the curve's half value by a select
 */
static void
widened_half_curve(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "half-curve");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *h = nir_f2f16_rtne(&b, nir_load_ssbo(&b, 1, 32, zero, zero));
   nir_def *p = nir_f2f16_rtne(&b, nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 4)));
   nir_def *w = nir_f2f32(&b, h);
   nir_def *m = nir_fabs(&b, w);
   nir_def *below = nir_flt(&b, m, nir_f2f32(&b, p));
   nir_def *m16 = nir_f2f16_rtne(&b, m);
   nir_def *v = nir_f2f32(&b, nir_bcsel(&b, below, nir_fmul(&b, m16, p), nir_fadd(&b, m16, p)));
   nir_def *negative = nir_flt(&b, w, nir_imm_float(&b, 0.0f));
   nir_def *signed_v = nir_bcsel(&b, negative, nir_fneg(&b, v), v);
   nir_store_ssbo(&b, nir_f2f16_rtne(&b, signed_v), zero, nir_imm_int(&b, 8));
   late_rules(b.shader);
   require(count_alu(b.shader, nir_op_f2f32, 0) == 0, "a half widened for its magnitude, compare or sign");
   require(count_alu(b.shader, nir_op_f2f16_rtne, 0) == 2, "a half narrowed again");
   require(count_compares_of(b.shader, 16) == 2 && count_compares_of(b.shader, 32) == 0,
           "a half compared widened");
   require(count_alu(b.shader, nir_op_bcsel, 16) == 2, "the curve's selects not made of halves");
   ralloc_free(b.shader);
}

/* A half's max and min metal2vulkan takes in f32 and narrows: the halves' own
 * after the late rules, a clamp to a half constant included
 */
static void
widened_half_min_max(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "half-min-max");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *h = nir_f2f16_rtne(&b, nir_load_ssbo(&b, 1, 32, zero, zero));
   nir_def *p = nir_f2f16_rtne(&b, nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 4)));
   nir_def *hi = nir_f2f16_rtne(&b, nir_fmax(&b, nir_f2f32(&b, h), nir_f2f32(&b, p)));
   nir_def *lo = nir_f2f16_rtne(&b, nir_fmin(&b, nir_f2f32(&b, hi), nir_imm_float(&b, 0.5f)));
   nir_store_ssbo(&b, lo, zero, nir_imm_int(&b, 8));
   /* a clamp whose max is narrowed only through its min */
   nir_def *clamped = nir_fmin(&b, nir_fmax(&b, nir_f2f32(&b, h), nir_imm_float(&b, 0.0f)), nir_f2f32(&b, p));
   nir_store_ssbo(&b, nir_f2f16_rtne(&b, clamped), zero, nir_imm_int(&b, 12));
   late_rules(b.shader);
   require(count_alu(b.shader, nir_op_f2f32, 0) == 0, "a half widened for its max or min");
   require(count_alu(b.shader, nir_op_fmax, 16) == 2 && count_alu(b.shader, nir_op_fmin, 16) == 2,
           "a half's max or min taken in f32");
   ralloc_free(b.shader);

   /* fadd/fmul with half constant + fsat, fmin/fmax on single-use f2f16_rtne(f32),
    * and bcsel hoisting f2f32 outward.
    */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "half-const-and-f32-minmax");
   zero = nir_imm_int(&b, 0);
   nir_def *x32 = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *y32 = nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 4));
   nir_def *cond = nir_ine_imm(&b, nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 8)), 0);
   nir_def *hx = nir_f2f16_rtne(&b, x32);
   /* f2f16_rtne(fsat(fadd(f2f32(hx), -1.0))) -> fsat(fadd_f16(hx, -1.0h)) */
   nir_def *sat_sum = nir_f2f16_rtne(&b, nir_fsat(&b, nir_fadd_imm(&b, nir_f2f32(&b, hx), -1.0f)));
   /* bcsel(cond, f2f32(sat_sum), 1.0f) -> f2f32(bcsel_f16(cond, sat_sum, 1.0h)) */
   nir_def *sel_wide = nir_bcsel(&b, cond, nir_f2f32(&b, sat_sum), nir_imm_float(&b, 1.0f));
   nir_store_ssbo(&b, nir_f2f16_rtne(&b, sel_wide), zero, nir_imm_int(&b, 12));
   /* fmax_f16(f2f16_rtne(x32 * y32), f2f16_rtne(x32 + y32)) -> f2f16_rtne(fmax_f32(...)) */
   nir_def *m16 = nir_fmax(&b, nir_f2f16_rtne(&b, nir_fmul(&b, x32, y32)),
                           nir_f2f16_rtne(&b, nir_fadd(&b, x32, y32)));
   nir_def *c16 = nir_fmin(&b, m16, nir_imm_float16(&b, 1.0f));
   nir_store_ssbo(&b, c16, zero, nir_imm_int(&b, 16));
   /* Constant-arm bcsel narrowing and nested constant-arm bcsel widening hoist
    * must terminate cleanly without oscillating with f2f16_rtne(bcsel(...)).
    */
   nir_def *cond2 = nir_ine_imm(&b, nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 20)), 0);
   nir_def *const_sel = nir_f2f16_rtne(&b, nir_bcsel(&b, cond, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)));
   nir_store_ssbo(&b, const_sel, zero, nir_imm_int(&b, 24));
   nir_def *nested_sel = nir_bcsel(&b, cond, nir_f2f32(&b, hx),
                                   nir_bcsel(&b, cond2, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)));
   nir_store_ssbo(&b, nir_f2f16_rtne(&b, nested_sel), zero, nir_imm_int(&b, 28));
   late_rules(b.shader);
   require(count_alu(b.shader, nir_op_f2f32, 0) == 0, "widening survived half-const/bcsel folding");
   require(count_alu(b.shader, nir_op_fadd, 16) == 1 && count_alu(b.shader, nir_op_fsat, 16) == 1,
           "half + -1.0 sat did not fold into f16");
   require(count_alu(b.shader, nir_op_fmax, 16) == 0 && count_alu(b.shader, nir_op_fmin, 16) == 0,
           "f16 min/max of single-use f2f16_rtne did not lift to f32 FMNMX");
   require(count_alu(b.shader, nir_op_f2f16_rtne, 0) == 2,
           "expected only hx and single post-FMNMX f2f16_rtne");
   require(count_alu(b.shader, nir_op_bcsel, 16) == 4,
           "expected all 4 bcsels to stay in 16-bit without oscillating");
   ralloc_free(b.shader);
}

static unsigned
count_loops(nir_shader *nir)
{
   unsigned n = 0;
   nir_foreach_function_impl(impl, nir) {
      foreach_list_typed(nir_cf_node, node, node, &impl->body) {
         if (node->type == nir_cf_node_loop)
            n++;
      }
   }
   return n;
}

static void
partial_loop_unroll_tests(void)
{
   /* Runtime-bounded counted loop unrolls into 4x main loop + remainder epilogue */
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "partial-unroll");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *limit = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *init_acc = nir_imm_float(&b, 0.0f);
   nir_block *preheader = nir_cursor_current_block(b.cursor);

   nir_loop *loop = nir_push_loop(&b);
   nir_block *header = nir_loop_first_block(loop);
   nir_phi_instr *iv_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
   nir_phi_instr_add_src(iv_phi, preheader, zero);

   nir_phi_instr *acc_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&acc_phi->instr, &acc_phi->def, 1, 32);
   nir_phi_instr_add_src(acc_phi, preheader, init_acc);

   nir_break_if(&b, nir_ige(&b, &iv_phi->def, limit));
   nir_def *val = nir_load_ssbo(&b, 1, 32, zero, nir_ishl_imm(&b, &iv_phi->def, 2));
   nir_def *next_acc = nir_ffma(&b, val, val, &acc_phi->def);
   nir_def *next_iv = nir_iadd_imm(&b, &iv_phi->def, 1);
   nir_block *latch = nir_loop_last_block(loop);
   nir_phi_instr_add_src(iv_phi, latch, next_iv);
   nir_phi_instr_add_src(acc_phi, latch, next_acc);
   b.cursor = nir_before_block(header);
   nir_builder_instr_insert(&b, &iv_phi->instr);
   nir_builder_instr_insert(&b, &acc_phi->instr);
   nir_pop_loop(&b, loop);

   nir_store_ssbo(&b, &acc_phi->def, zero, nir_imm_int(&b, 4));
   nir_validate_shader(b.shader, "before partial unroll");

   require(nak_nir_opt_loop_unroll_partial(b.shader), "runtime counted loop did not partially unroll");
   nir_validate_shader(b.shader, "after partial unroll");
   /* Exercises use-list integrity on newly created loop phis. */
   nir_opt_phi_to_bool(b.shader);
   nir_opt_dce(b.shader);
   require(count_loops(b.shader) == 2, "expected 4x main loop + remainder epilogue");
   require(count_alu(b.shader, nir_op_ffma, 32) == 5, "expected 4 main FFMAs + 1 epilogue FFMA");
   require(!nak_nir_opt_loop_unroll_partial(b.shader), "partial unroll must be idempotent");
   ralloc_free(b.shader);

   /* Constant trip-count loop is skipped (left for nir_opt_loop_unroll) */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "partial-unroll-const");
   zero = nir_imm_int(&b, 0);
   preheader = nir_cursor_current_block(b.cursor);
   loop = nir_push_loop(&b);
   header = nir_loop_first_block(loop);
   iv_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
   nir_phi_instr_add_src(iv_phi, preheader, zero);
   nir_break_if(&b, nir_ige(&b, &iv_phi->def, nir_imm_int(&b, 16)));
   next_iv = nir_iadd_imm(&b, &iv_phi->def, 1);
   nir_phi_instr_add_src(iv_phi, nir_loop_last_block(loop), next_iv);
   b.cursor = nir_before_block(header);
   nir_builder_instr_insert(&b, &iv_phi->instr);
   nir_pop_loop(&b, loop);
   nir_store_ssbo(&b, &iv_phi->def, zero, zero);
   require(!nak_nir_opt_loop_unroll_partial(b.shader), "constant trip-count loop must not partial-unroll");
   ralloc_free(b.shader);

   /* Barrier inside loop body blocks partial unrolling */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "partial-unroll-barrier");
   zero = nir_imm_int(&b, 0);
   limit = nir_load_ssbo(&b, 1, 32, zero, zero);
   preheader = nir_cursor_current_block(b.cursor);
   loop = nir_push_loop(&b);
   header = nir_loop_first_block(loop);
   iv_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
   nir_phi_instr_add_src(iv_phi, preheader, zero);
   nir_break_if(&b, nir_ige(&b, &iv_phi->def, limit));
   nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   next_iv = nir_iadd_imm(&b, &iv_phi->def, 1);
   nir_phi_instr_add_src(iv_phi, nir_loop_last_block(loop), next_iv);
   b.cursor = nir_before_block(header);
   nir_builder_instr_insert(&b, &iv_phi->instr);
   nir_pop_loop(&b, loop);
   nir_store_ssbo(&b, &iv_phi->def, zero, zero);
   require(!nak_nir_opt_loop_unroll_partial(b.shader), "barrier loop must not partial-unroll");
   ralloc_free(b.shader);

   /* Small ALU-heavy loop (0 mem ops) unrolls 8x */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "partial-unroll-8x-alu");
   zero = nir_imm_int(&b, 0);
   limit = nir_load_ssbo(&b, 1, 32, zero, zero);
   init_acc = nir_imm_float(&b, 1.0f);
   nir_def *k = nir_imm_float(&b, 0.5f);
   preheader = nir_cursor_current_block(b.cursor);
   loop = nir_push_loop(&b);
   header = nir_loop_first_block(loop);
   iv_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
   nir_phi_instr_add_src(iv_phi, preheader, zero);
   acc_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&acc_phi->instr, &acc_phi->def, 1, 32);
   nir_phi_instr_add_src(acc_phi, preheader, init_acc);
   nir_break_if(&b, nir_ige(&b, &iv_phi->def, limit));
   next_acc = nir_ffma(&b, &acc_phi->def, k, k);
   next_iv = nir_iadd_imm(&b, &iv_phi->def, 1);
   latch = nir_loop_last_block(loop);
   nir_phi_instr_add_src(iv_phi, latch, next_iv);
   nir_phi_instr_add_src(acc_phi, latch, next_acc);
   b.cursor = nir_before_block(header);
   nir_builder_instr_insert(&b, &iv_phi->instr);
   nir_builder_instr_insert(&b, &acc_phi->instr);
   nir_pop_loop(&b, loop);
   nir_store_ssbo(&b, &acc_phi->def, zero, nir_imm_int(&b, 4));
   nir_validate_shader(b.shader, "before 8x alu partial unroll");
   require(nak_nir_opt_loop_unroll_partial(b.shader), "small ALU loop did not partially unroll");
   nir_validate_shader(b.shader, "after 8x alu partial unroll");
   nir_opt_phi_to_bool(b.shader);
   require(count_loops(b.shader) == 2, "expected 8x main loop + epilogue");
   require(count_alu(b.shader, nir_op_ffma, 32) == 9, "expected 8 main FFMAs + 1 epilogue FFMA");
   ralloc_free(b.shader);

   /* Inclusive signed <= (break if limit < iv) and unsigned <= (break if ult(limit, iv)) */
   for (int is_unsigned = 0; is_unsigned < 2; is_unsigned++) {
      b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options,
                                         is_unsigned ? "partial-unroll-ule" : "partial-unroll-ile");
      zero = nir_imm_int(&b, 0);
      limit = nir_load_ssbo(&b, 1, 32, zero, zero);
      init_acc = nir_imm_float(&b, 1.0f);
      k = nir_imm_float(&b, 0.25f);
      preheader = nir_cursor_current_block(b.cursor);
      loop = nir_push_loop(&b);
      header = nir_loop_first_block(loop);
      iv_phi = nir_phi_instr_create(b.shader);
      nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
      nir_phi_instr_add_src(iv_phi, preheader, zero);
      acc_phi = nir_phi_instr_create(b.shader);
      nir_def_init(&acc_phi->instr, &acc_phi->def, 1, 32);
      nir_phi_instr_add_src(acc_phi, preheader, init_acc);
      nir_def *done = is_unsigned ? nir_ult(&b, limit, &iv_phi->def)
                                  : nir_ilt(&b, limit, &iv_phi->def);
      nir_break_if(&b, done);
      next_acc = nir_ffma(&b, &acc_phi->def, k, k);
      next_iv = nir_iadd_imm(&b, &iv_phi->def, 1);
      latch = nir_loop_last_block(loop);
      nir_phi_instr_add_src(iv_phi, latch, next_iv);
      nir_phi_instr_add_src(acc_phi, latch, next_acc);
      b.cursor = nir_before_block(header);
      nir_builder_instr_insert(&b, &iv_phi->instr);
      nir_builder_instr_insert(&b, &acc_phi->instr);
      nir_pop_loop(&b, loop);
      nir_store_ssbo(&b, &acc_phi->def, zero, nir_imm_int(&b, 4));
      nir_validate_shader(b.shader, "before inclusive partial unroll");
      require(nak_nir_opt_loop_unroll_partial(b.shader), "inclusive <= loop did not partially unroll");
      nir_validate_shader(b.shader, "after inclusive partial unroll");
      nir_opt_phi_to_bool(b.shader);
      require(count_loops(b.shader) == 2, "expected unrolled main loop + epilogue for <=");
      require(count_alu(b.shader, nir_op_ffma, 32) == 9, "expected 8 main + 1 epilogue FFMA for <=");
      ralloc_free(b.shader);
   }

   /* Descending inclusive >= (step == -1, break if ilt(iv, limit)) */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "partial-unroll-ige-down");
   zero = nir_imm_int(&b, 0);
   nir_def *start = nir_load_ssbo(&b, 1, 32, zero, zero);
   limit = nir_imm_int(&b, 0);
   init_acc = nir_imm_float(&b, 1.0f);
   k = nir_imm_float(&b, 0.25f);
   preheader = nir_cursor_current_block(b.cursor);
   loop = nir_push_loop(&b);
   header = nir_loop_first_block(loop);
   iv_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
   nir_phi_instr_add_src(iv_phi, preheader, start);
   acc_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&acc_phi->instr, &acc_phi->def, 1, 32);
   nir_phi_instr_add_src(acc_phi, preheader, init_acc);
   nir_break_if(&b, nir_ilt(&b, &iv_phi->def, limit));
   next_acc = nir_ffma(&b, &acc_phi->def, k, k);
   next_iv = nir_iadd_imm(&b, &iv_phi->def, -1);
   latch = nir_loop_last_block(loop);
   nir_phi_instr_add_src(iv_phi, latch, next_iv);
   nir_phi_instr_add_src(acc_phi, latch, next_acc);
   b.cursor = nir_before_block(header);
   nir_builder_instr_insert(&b, &iv_phi->instr);
   nir_builder_instr_insert(&b, &acc_phi->instr);
   nir_pop_loop(&b, loop);
   nir_store_ssbo(&b, &acc_phi->def, zero, nir_imm_int(&b, 4));
   nir_validate_shader(b.shader, "before descending >= partial unroll");
   require(nak_nir_opt_loop_unroll_partial(b.shader), "descending >= loop did not partially unroll");
   nir_validate_shader(b.shader, "after descending >= partial unroll");
   nir_opt_phi_to_bool(b.shader);
   require(count_loops(b.shader) == 2, "expected unrolled main loop + epilogue for descending >=");
   require(count_alu(b.shader, nir_op_ffma, 32) == 9, "expected 8 main + 1 epilogue FFMA for descending >=");
   ralloc_free(b.shader);

   /* Bottom-tested (LLVM-rotated do-while) FMA loop: `fma_loop` / `rates_fma` shape. */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "partial-unroll-bottom");
   zero = nir_imm_int(&b, 0);
   limit = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *a_init = nir_load_ssbo(&b, 4, 32, zero, nir_imm_int(&b, 16));
   nir_def *b_init = nir_load_ssbo(&b, 4, 32, zero, nir_imm_int(&b, 32));
   nir_def *c0 = nir_imm_float(&b, 0.75f);
   nir_def *c1 = nir_imm_float(&b, -0.25f);
   preheader = nir_cursor_current_block(b.cursor);
   loop = nir_push_loop(&b);
   header = nir_loop_first_block(loop);
   iv_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&iv_phi->instr, &iv_phi->def, 1, 32);
   nir_phi_instr_add_src(iv_phi, preheader, zero);
   nir_phi_instr *a_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&a_phi->instr, &a_phi->def, 4, 32);
   nir_phi_instr_add_src(a_phi, preheader, a_init);
   nir_phi_instr *b_phi = nir_phi_instr_create(b.shader);
   nir_def_init(&b_phi->instr, &b_phi->def, 4, 32);
   nir_phi_instr_add_src(b_phi, preheader, b_init);
   nir_def *a_next = nir_ffma(&b, &a_phi->def, &b_phi->def, c0);
   nir_def *b_next = nir_ffma(&b, &b_phi->def, a_next, c1);
   next_iv = nir_iadd_imm(&b, &iv_phi->def, 1);
   nir_break_if(&b, nir_ieq(&b, next_iv, limit));
   latch = nir_loop_last_block(loop);
   nir_phi_instr_add_src(iv_phi, latch, next_iv);
   nir_phi_instr_add_src(a_phi, latch, a_next);
   nir_phi_instr_add_src(b_phi, latch, b_next);
   b.cursor = nir_before_block(header);
   nir_builder_instr_insert(&b, &iv_phi->instr);
   nir_builder_instr_insert(&b, &a_phi->instr);
   nir_builder_instr_insert(&b, &b_phi->instr);
   nir_pop_loop(&b, loop);
   nir_store_ssbo(&b, nir_fadd(&b, a_next, b_next), zero, nir_imm_int(&b, 48));
   nir_validate_shader(b.shader, "before bottom-tested partial unroll");
   require(nak_nir_opt_loop_unroll_partial(b.shader), "bottom-tested loop did not partially unroll");
   nir_validate_shader(b.shader, "after bottom-tested partial unroll");
   nir_opt_phi_to_bool(b.shader);
   nir_opt_dce(b.shader);
   require(count_loops(b.shader) == 2, "expected 8x main loop + bottom-tested epilogue");
   require(count_alu(b.shader, nir_op_ffma, 32) == 18, "expected 16 main + 2 epilogue vec4 FFMAs");
   require(!nak_nir_opt_loop_unroll_partial(b.shader), "bottom-tested partial unroll must be idempotent");
   ralloc_free(b.shader);
}

static void
shrink_interlock_tests(void)
{
   /* Non-ordered read-only SSBO load + ALU and guarded-if read-only load hoist
    * ahead of begin_invocation_interlock, while ordered load/store stay inside.
    */
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "shrink-interlock");
   b.shader->info.fs.pixel_interlock_ordered = true;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *cond = nir_ine_imm(&b, nir_load_ubo(&b, 1, 32, zero, zero, .align_mul = 4), 0);

   nir_begin_invocation_interlock(&b);
   nir_def *ord_load = nir_load_ssbo(&b, 1, 32, zero, zero, .access = ACCESS_COHERENT);
   nir_def *ro_load = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 1), zero,
                                    .access = ACCESS_NON_WRITEABLE);
   nir_def *ro_scaled = nir_iadd_imm(&b, ro_load, 7);

   nir_push_if(&b, cond);
   nir_def *branch_ro = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 2), zero,
                                      .access = ACCESS_NON_WRITEABLE);
   nir_def *combined = nir_iadd(&b, ord_load, branch_ro);
   nir_store_ssbo(&b, combined, zero, zero, .access = ACCESS_COHERENT);
   nir_push_else(&b, NULL);
   nir_store_ssbo(&b, nir_iadd(&b, ord_load, ro_scaled), zero, zero,
                  .access = ACCESS_COHERENT);
   nir_pop_if(&b, NULL);

   nir_def *post_only = nir_iadd_imm(&b, ord_load, 42);
   nir_end_invocation_interlock(&b);
   nir_store_output(&b, post_only, zero, .write_mask = 1);

   nir_validate_shader(b.shader, "before shrink_interlock");
   require(nak_nir_shrink_interlock(b.shader), "shrink_interlock made no progress");
   nir_validate_shader(b.shader, "after shrink_interlock");

   /* Count how many non-writeable SSBO loads remain between begin and end. */
   bool inside = false;
   unsigned ro_inside = 0;
   unsigned ord_inside = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_begin_invocation_interlock) {
            inside = true;
         } else if (intr->intrinsic == nir_intrinsic_end_invocation_interlock) {
            inside = false;
         } else if (inside && intr->intrinsic == nir_intrinsic_load_ssbo) {
            if (nir_intrinsic_access(intr) & ACCESS_NON_WRITEABLE)
               ro_inside++;
            else
               ord_inside++;
         }
      }
   }
   require(ro_inside == 0, "non-writeable loads remained inside interlock");
   require(ord_inside == 1, "ordered load must remain inside interlock");
   ralloc_free(b.shader);
}

static void
sm53_half_and_pack_rules(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "sm53-f2f16-norm");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *x = nir_load_ssbo(&b, 1, 32, zero, zero);
   nir_def *h = nir_f2f16(&b, x);
   nir_store_ssbo(&b, h, zero, nir_imm_int(&b, 16));
   nir_def *clamped = nir_f2f16(&b, nir_fmax(&b, nir_f2f32(&b, h), nir_imm_float(&b, 0.5f)));
   nir_store_ssbo(&b, clamped, zero, nir_imm_int(&b, 4));

   nir_def *word = nir_load_ssbo(&b, 1, 32, zero, nir_imm_int(&b, 8));
   nir_def *repacked = nir_ior(&b, nir_extract_u16(&b, word, zero),
                               nir_ishl_imm(&b, nir_extract_u16(&b, word, nir_imm_int(&b, 1)), 16));
   nir_store_ssbo(&b, repacked, zero, nir_imm_int(&b, 12));

   late_rules(b.shader);
   require(count_alu(b.shader, nir_op_f2f16, 0) == 0, "undecorated f2f16 survived SM53 normalization");
   require(count_alu(b.shader, nir_op_f2f16_rtne, 0) == 1, "normalized f2f16 did not feed SM53 half rules");
   require(count_alu(b.shader, nir_op_f2f32, 0) == 0, "normalized f2f16 left widening behind");
   require(count_alu(b.shader, nir_op_fmax, 16) == 1, "normalized f2f16 did not fold fmax to f16");
   require(count_alu(b.shader, nir_op_extract_u16, 0) == 0 && count_alu(b.shader, nir_op_ior, 0) == 0,
           "u16 unpack/repack identity did not fold");
   ralloc_free(b.shader);
}

static void
texs_f16_minmax_fold_tests(void)
{
   const struct nak_compiler nak = {.sm = 53};

   /* Scalar tex with f2f16_rtne(tex.xyz) and f2f16_rtne(fmax(tex.w, 0.0001f)) folds to TEXS.F16 */
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "texs-f16-minmax");
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 0);
   tex->op = nir_texop_txl;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_float32;
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   struct nak_nir_tex_flags flags = {.scalar = true};
   memcpy(&tex->backend_flags, &flags, sizeof(flags));
   nir_builder_instr_insert(&b, &tex->instr);

   nir_def *rgb = nir_f2f16_rtne(&b, nir_channels(&b, &tex->def, 0x7));
   nir_def *alpha_clamped = nir_fmax(&b, nir_channel(&b, &tex->def, 3), nir_imm_float(&b, 0x1.a38p-14f));
   nir_def *alpha16 = nir_f2f16_rtne(&b, alpha_clamped);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_store_ssbo(&b, rgb, zero, zero);
   nir_store_ssbo(&b, alpha16, zero, nir_imm_int(&b, 8));
   nir_opt_copy_prop(b.shader);

   require(nak_nir_sm50_fold_f16_fetches(b.shader, &nak, true), "tex with fmax-clamped channel did not fold to f16");
   nir_validate_shader(b.shader, "after texs_f16 minmax fold");
   memcpy(&flags, &tex->backend_flags, sizeof(flags));
   require(flags.f16 && tex->def.bit_size == 16 && tex->dest_type == nir_type_float16,
           "folded tex missing f16 flags or 16-bit def");
   require(count_alu(b.shader, nir_op_fmax, 16) == 1 && count_alu(b.shader, nir_op_fmax, 32) == 0,
           "clamped channel did not narrow fmax to f16");
   require(count_alu(b.shader, nir_op_f2f16_rtne, 0) == 0, "f2f16_rtne survived TEXS.F16 fold");
   ralloc_free(b.shader);

   /* Negative: non-half constant (0.3f) or fmax(-0.0f) must NOT fold */
   const float bad_consts[] = {0.3f, -0.0f};
   for (unsigned i = 0; i < ARRAY_SIZE(bad_consts); i++) {
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "texs-f16-minmax-reject");
      tex = nir_tex_instr_create(b.shader, 0);
      tex->op = nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->dest_type = nir_type_float32;
      nir_def_init(&tex->instr, &tex->def, 1, 32);
      flags = (struct nak_nir_tex_flags){.scalar = true};
      memcpy(&tex->backend_flags, &flags, sizeof(flags));
      nir_builder_instr_insert(&b, &tex->instr);
      nir_def *clamped = nir_f2f16_rtne(&b, nir_fmax(&b, &tex->def, nir_imm_float(&b, bad_consts[i])));
      nir_store_ssbo(&b, clamped, nir_imm_int(&b, 0), nir_imm_int(&b, 0));
      require(!nak_nir_sm50_fold_f16_fetches(b.shader, &nak, true),
              "unsafe fmax constant folded into TEXS.F16");
      ralloc_free(b.shader);
   }
}

static void
dead_shared_stores_tests(void)
{
   /* Dead store_shared_nv + pure-shared barrier without other sync hazards are eliminated and shared_size zeroed */
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "dead-shared-clean");
   b.shader->info.shared_size = 512;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_store_shared(&b, zero, zero);
   nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   require(nak_nir_opt_dead_shared_stores(b.shader), "dead shared store not eliminated");
   nir_validate_shader(b.shader, "after dead shared store removal");
   require(b.shader->info.shared_size == 0, "shared_size not zeroed");
   nir_intrinsic_instr *bar = find_intrinsic(b.shader, nir_intrinsic_barrier);
   require(nir_intrinsic_memory_modes(bar) == 0 && nir_intrinsic_execution_scope(bar) == SCOPE_NONE,
           "pure-shared barrier not cleared");
   ralloc_free(b.shader);

   /* With store_ssbo present, dead store_shared is still removed but barrier keeps SCOPE_WORKGROUP */
   b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "dead-shared-with-ssbo");
   b.shader->info.shared_size = 256;
   zero = nir_imm_int(&b, 0);
   nir_store_shared(&b, zero, zero);
   nir_store_ssbo(&b, zero, zero, zero);
   nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   require(nak_nir_opt_dead_shared_stores(b.shader), "dead shared store with ssbo not eliminated");
   require(b.shader->info.shared_size == 0, "shared_size not zeroed with ssbo");
   bar = find_intrinsic(b.shader, nir_intrinsic_barrier);
   require(nir_intrinsic_memory_modes(bar) == 0 && nir_intrinsic_execution_scope(bar) == SCOPE_WORKGROUP,
           "execution barrier dropped despite non-shared store");
   ralloc_free(b.shader);

   /* With load_shared or shared_atomic_nv present, pass leaves shared ops and shared_size intact */
   for (int use_atomic = 0; use_atomic < 2; use_atomic++) {
      b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "live-shared");
      b.shader->info.shared_size = 128;
      zero = nir_imm_int(&b, 0);
      nir_store_shared(&b, zero, zero);
      nir_def *v = use_atomic
         ? nir_shared_atomic_nv(&b, 32, zero, zero, zero, .atomic_op = nir_atomic_op_iadd)
         : nir_load_shared(&b, 1, 32, zero);
      nir_store_ssbo(&b, v, zero, zero);
      require(!nak_nir_opt_dead_shared_stores(b.shader), "live shared memory modified");
      require(b.shader->info.shared_size == 128, "live shared_size cleared");
      ralloc_free(b.shader);
   }
}

int
main(void)
{
   static const uint32_t bounds[] = {0x00800000, 0x38800000, 0x477fe000, 0x7f800000};
   static const uint32_t xs[] = {
      0x00000000, 0x80000000, 0x00000001, 0x807fffff, 0x00800000, 0x00800001, 0x387fffff,
      0x38800000, 0x38800001, 0x477fe000, 0x477fefff, 0x477ff000, 0x3f800000, 0xbf800000,
      0x7f7fffff, 0x7f800000, 0xff800000, 0x7f800001, 0x7fc00000, 0xffffffff,
   };
   unsigned n = 0;
   for (unsigned test = 0; test < TESTS; test++)
      for (unsigned k = 0; k < ARRAY_SIZE(bounds); k++)
         for (unsigned x = 0; x < ARRAY_SIZE(xs); x++)
            for (unsigned ftz = 0; ftz < 2; ftz++, n++)
               float_test(test, bounds[k], xs[x], ftz);
   half_target_rounding();
   nearest_even_output_survives();
   half_phis();
   widened_half_curve();
   widened_half_min_max();
   sm53_half_and_pack_rules();
   texs_f16_minmax_fold_tests();
   dead_shared_stores_tests();
   partial_loop_unroll_tests();
   shrink_interlock_tests();
   require(strips(1u << 1), "a half target's output kept its rounding");
   require(!strips(1u << 0), "another target's output lost its rounding");
   printf("%u float tests, 3 half target outputs, 2 phis, a half curve, a half clamp, sm53 half/pack, texs_f16 minmax, dead shared, partial unroll, shrink interlock and 2 strips passed\n", n);
   return 0;
}
