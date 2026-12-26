/*
 * Copyright © 2026 Bruno St John
 * SPDX-License-Identifier: MIT
 */

#include "nak_private.h"
#include "nir_builder.h"
#include "nir_control_flow.h"
#include "util/hash_table.h"

#define PARTIAL_UNROLL_FACTOR_MEDIUM 4u
#define PARTIAL_UNROLL_FACTOR_SMALL 8u
#define PARTIAL_UNROLL_SMALL_MAX_BODY_OPS 12u
#define PARTIAL_UNROLL_SMALL_MAX_PHI_SCALARS 12u
#define PARTIAL_UNROLL_MAX_BODY_OPS 24u
#define PARTIAL_UNROLL_MAX_MEM_OPS 4u
#define PARTIAL_UNROLL_MAX_PHIS 12u
#define PARTIAL_UNROLL_MAX_PHI_SCALARS 20u

static bool
def_dominates_block(nir_def *def, nir_block *block)
{
   return nir_block_dominates(nir_def_instr(def)->block, block);
}

static bool
instr_disallowed_in_body(const nir_instr *instr, unsigned *op_count,
                         unsigned *mem_count)
{
   switch (instr->type) {
   case nir_instr_type_load_const:
   case nir_instr_type_undef:
      return false;
   case nir_instr_type_alu: {
      const nir_alu_instr *alu = nir_instr_as_alu(instr);
      if (alu->op != nir_op_mov && !nir_op_is_vec(alu->op))
         (*op_count)++;
      return false;
   }
   case nir_instr_type_tex: {
      const nir_tex_instr *tex = nir_instr_as_tex(instr);
      if (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
          tex->op == nir_texop_lod)
         return true;
      (*op_count)++;
      (*mem_count)++;
      return false;
   }
   case nir_instr_type_intrinsic: {
      const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      switch (intr->intrinsic) {
      case nir_intrinsic_barrier:
      case nir_intrinsic_begin_invocation_interlock:
      case nir_intrinsic_end_invocation_interlock:
      case nir_intrinsic_demote:
      case nir_intrinsic_demote_if:
      case nir_intrinsic_terminate:
      case nir_intrinsic_terminate_if:
      case nir_intrinsic_ddx:
      case nir_intrinsic_ddy:
      case nir_intrinsic_ddx_fine:
      case nir_intrinsic_ddy_fine:
      case nir_intrinsic_ddx_coarse:
      case nir_intrinsic_ddy_coarse:
      case nir_intrinsic_ballot:
      case nir_intrinsic_vote_any:
      case nir_intrinsic_vote_all:
      case nir_intrinsic_vote_ieq:
      case nir_intrinsic_vote_feq:
      case nir_intrinsic_read_invocation:
      case nir_intrinsic_read_first_invocation:
      case nir_intrinsic_shuffle:
      case nir_intrinsic_shuffle_xor:
      case nir_intrinsic_shuffle_up:
      case nir_intrinsic_shuffle_down:
      case nir_intrinsic_quad_broadcast:
      case nir_intrinsic_quad_swap_horizontal:
      case nir_intrinsic_quad_swap_vertical:
      case nir_intrinsic_quad_swap_diagonal:
      case nir_intrinsic_reduce:
      case nir_intrinsic_inclusive_scan:
      case nir_intrinsic_exclusive_scan:
      case nir_intrinsic_global_atomic:
      case nir_intrinsic_global_atomic_swap:
      case nir_intrinsic_ssbo_atomic:
      case nir_intrinsic_ssbo_atomic_swap:
      case nir_intrinsic_shared_atomic:
      case nir_intrinsic_shared_atomic_swap:
      case nir_intrinsic_image_atomic:
      case nir_intrinsic_image_atomic_swap:
      case nir_intrinsic_bindless_image_atomic:
      case nir_intrinsic_bindless_image_atomic_swap:
         return true;
      case nir_intrinsic_load_global:
      case nir_intrinsic_load_global_constant:
      case nir_intrinsic_load_ssbo:
      case nir_intrinsic_load_ubo:
      case nir_intrinsic_load_shared:
      case nir_intrinsic_store_global:
      case nir_intrinsic_store_ssbo:
      case nir_intrinsic_store_shared:
      case nir_intrinsic_image_load:
      case nir_intrinsic_image_store:
      case nir_intrinsic_bindless_image_load:
      case nir_intrinsic_bindless_image_store:
      case nir_intrinsic_ldc_nv:
         (*mem_count)++;
         (*op_count)++;
         return false;
      default:
         if (!(nir_intrinsic_infos[intr->intrinsic].flags &
               NIR_INTRINSIC_CAN_ELIMINATE))
            return true;
         (*op_count)++;
         return false;
      }
   }
   default:
      return true;
   }
}

static bool
is_break_only_list(struct exec_list *list)
{
   if (exec_list_length(list) != 1)
      return false;
   nir_cf_node *node = exec_node_data(nir_cf_node, exec_list_get_head(list), node);
   if (node->type != nir_cf_node_block)
      return false;
   nir_block *blk = nir_cf_node_as_block(node);
   nir_instr *first = nir_block_first_instr(blk);
   nir_instr *last = nir_block_last_instr(blk);
   return first != NULL && first == last && first->type == nir_instr_type_jump &&
          nir_instr_as_jump(first)->type == nir_jump_break;
}

static bool
is_empty_list(struct exec_list *list)
{
   if (exec_list_length(list) != 1)
      return false;
   nir_cf_node *node = exec_node_data(nir_cf_node, exec_list_get_head(list), node);
   if (node->type != nir_cf_node_block)
      return false;
   return exec_list_is_empty(&nir_cf_node_as_block(node)->instr_list);
}

static bool
match_unit_step(nir_def *step_def, nir_def *iv_def, int32_t *step_out)
{
   if (nir_def_instr(step_def)->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *alu = nir_def_as_alu(step_def);
   if (alu->op != nir_op_iadd || alu->def.num_components != 1 ||
       alu->def.bit_size != 32)
      return false;

   for (unsigned i = 0; i < 2; i++) {
      if (alu->src[i].src.ssa == iv_def &&
          nir_src_is_const(alu->src[1 - i].src)) {
         int32_t c = nir_src_as_int(alu->src[1 - i].src);
         if (c == 1 || c == -1) {
            *step_out = c;
            return true;
         }
      }
   }
   return false;
}

static bool
match_continue_cond(nir_def *cond_def, bool break_on_true, nir_def *iv_def,
                    nir_block *preheader, nir_op *cont_op_out,
                    bool *flipped_out, nir_def **limit_out)
{
   bool want_true = !break_on_true;
   while (nir_def_instr(cond_def)->type == nir_instr_type_alu &&
          nir_def_as_alu(cond_def)->op == nir_op_inot) {
      cond_def = nir_def_as_alu(cond_def)->src[0].src.ssa;
      want_true = !want_true;
   }
   if (nir_def_instr(cond_def)->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *cmp = nir_def_as_alu(cond_def);
   if (nir_op_infos[cmp->op].num_inputs != 2 || cmp->def.num_components != 1)
      return false;

   nir_op op = cmp->op;
   if (!want_true) {
      switch (op) {
      case nir_op_ilt: op = nir_op_ige; break;
      case nir_op_ige: op = nir_op_ilt; break;
      case nir_op_ult: op = nir_op_uge; break;
      case nir_op_uge: op = nir_op_ult; break;
      case nir_op_ieq: op = nir_op_ine; break;
      case nir_op_ine: op = nir_op_ieq; break;
      default: return false;
      }
   }

   nir_def *lhs = cmp->src[0].src.ssa;
   nir_def *rhs = cmp->src[1].src.ssa;
   if (lhs->bit_size != 32 || rhs->bit_size != 32 ||
       lhs->num_components != 1 || rhs->num_components != 1)
      return false;

   bool flipped = false;
   nir_def *limit = NULL;
   if (lhs == iv_def && def_dominates_block(rhs, preheader)) {
      limit = rhs;
   } else if (rhs == iv_def && def_dominates_block(lhs, preheader)) {
      limit = lhs;
      flipped = true;
   } else {
      return false;
   }

   switch (op) {
   case nir_op_ilt:
   case nir_op_ult:
   case nir_op_ige:
   case nir_op_uge:
      *cont_op_out = op;
      *flipped_out = flipped;
      *limit_out = limit;
      return true;
   case nir_op_ine:
      *cont_op_out = nir_op_ine;
      *flipped_out = false;
      *limit_out = limit;
      return true;
   default:
      return false;
   }
}

static nir_def *
phi_src_for_block(nir_phi_instr *phi, nir_block *pred)
{
   nir_foreach_phi_src(src, phi) {
      if (src->pred == pred)
         return src->src.ssa;
   }
   return NULL;
}

static nir_def *
build_cont_cond(nir_builder *b, nir_op cont_op, bool cont_flipped,
                nir_def *val, nir_def *limit)
{
   nir_def *cmp_lhs = cont_flipped ? limit : val;
   nir_def *cmp_rhs = cont_flipped ? val : limit;
   switch (cont_op) {
   case nir_op_ine:
      return nir_ine(b, val, limit);
   case nir_op_ilt:
      return nir_ilt(b, cmp_lhs, cmp_rhs);
   case nir_op_ult:
      return nir_ult(b, cmp_lhs, cmp_rhs);
   case nir_op_ige:
      return nir_ige(b, cmp_lhs, cmp_rhs);
   case nir_op_uge:
      return nir_uge(b, cmp_lhs, cmp_rhs);
   default:
      UNREACHABLE("unexpected continue op");
   }
}

static bool
is_exit_cond_only_instr(const nir_instr *instr, const nir_if *exit_if)
{
   const nir_def *def = nir_instr_def((nir_instr *)instr);
   if (def == NULL)
      return false;
   bool used = false;
   nir_foreach_use_including_if(src, def) {
      used = true;
      if (nir_src_is_if(src)) {
         if (nir_src_use_if(src) != exit_if)
            return false;
      } else {
         nir_instr *user = nir_src_use_instr(src);
         if (user->type != nir_instr_type_alu ||
             nir_instr_as_alu(user)->op != nir_op_inot ||
             !is_exit_cond_only_instr(user, exit_if))
            return false;
      }
   }
   return used;
}

static bool
try_partial_unroll_loop(nir_function_impl *impl, nir_loop *loop)
{
   if (loop->partially_unrolled ||
       loop->control == nir_loop_control_dont_unroll ||
       !exec_list_is_empty(&loop->continue_list))
      return false;

   if (exec_list_length(&loop->body) != 3)
      return false;

   nir_cf_node *n0 = exec_node_data(nir_cf_node, exec_list_get_head(&loop->body), node);
   nir_cf_node *n1 = nir_cf_node_next(n0);
   nir_cf_node *n2 = nir_cf_node_next(n1);
   if (n0->type != nir_cf_node_block || n1->type != nir_cf_node_if ||
       n2->type != nir_cf_node_block)
      return false;

   nir_block *header = nir_cf_node_as_block(n0);
   nir_if *exit_if = nir_cf_node_as_if(n1);
   nir_block *latch = nir_cf_node_as_block(n2);
   const bool bottom_tested = exec_list_is_empty(&latch->instr_list);

   bool break_on_true;
   if (is_break_only_list(&exit_if->then_list) &&
       is_empty_list(&exit_if->else_list)) {
      break_on_true = true;
   } else if (is_break_only_list(&exit_if->else_list) &&
              is_empty_list(&exit_if->then_list)) {
      break_on_true = false;
   } else {
      return false;
   }

   nir_cf_node *prev_node = nir_cf_node_prev(&loop->cf_node);
   if (prev_node == NULL || prev_node->type != nir_cf_node_block)
      return false;
   nir_block *preheader = nir_cf_node_as_block(prev_node);

   nir_phi_instr *phis[PARTIAL_UNROLL_MAX_PHIS];
   unsigned num_phis = 0;
   unsigned phi_scalars = 0;
   unsigned body_ops = 0;
   unsigned mem_ops = 0;
   nir_foreach_instr(instr, header) {
      if (instr->type == nir_instr_type_phi) {
         if (num_phis >= PARTIAL_UNROLL_MAX_PHIS)
            return false;
         nir_phi_instr *phi = nir_instr_as_phi(instr);
         if (exec_list_length(&phi->srcs) != 2 ||
             phi_src_for_block(phi, preheader) == NULL ||
             phi_src_for_block(phi, latch) == NULL)
            return false;
         phi_scalars += phi->def.num_components;
         if (phi_scalars > PARTIAL_UNROLL_MAX_PHI_SCALARS)
            return false;
         phis[num_phis++] = phi;
      } else if (bottom_tested) {
         unsigned prev_ops = body_ops;
         if (instr_disallowed_in_body(instr, &body_ops, &mem_ops))
            return false;
         if (is_exit_cond_only_instr(instr, exit_if))
            body_ops = prev_ops;
      } else if (instr->type == nir_instr_type_alu ||
                 instr->type == nir_instr_type_load_const) {
         nir_def *def = nir_instr_def(instr);
         nir_foreach_use_including_if(src, def) {
            if (nir_src_is_if(src)) {
               if (nir_src_use_if(src) != exit_if)
                  return false;
            } else if (nir_src_use_instr(src)->block != header ||
                       nir_src_use_instr(src)->type == nir_instr_type_phi) {
               return false;
            }
         }
      } else {
         return false;
      }
   }
   if (num_phis == 0)
      return false;

   /* Find a unit-step induction variable matching the exit condition. */
   unsigned iv_idx = num_phis;
   int32_t step = 0;
   nir_op cont_op = nir_op_mov;
   nir_def *limit = NULL;
   bool cont_flipped = false;
   for (unsigned i = 0; i < num_phis; i++) {
      nir_def *iv_def = &phis[i]->def;
      if (iv_def->num_components != 1 || iv_def->bit_size != 32)
         continue;
      nir_def *iv_next = phi_src_for_block(phis[i], latch);
      int32_t cand_step = 0;
      if (!match_unit_step(iv_next, iv_def, &cand_step))
         continue;

      /* Match continue orientation to step direction:
       *   step == 1:  iv < limit (!flipped ilt/ult), iv <= limit (flipped ige/uge), iv != limit
       *   step == -1: iv > limit (flipped ilt/ult), iv >= limit (!flipped ige/uge), iv != limit
       */
      nir_op cand_op;
      bool cand_flipped = false;
      nir_def *cand_limit = NULL;
      nir_def *tested_iv = bottom_tested ? iv_next : iv_def;
      if (!match_continue_cond(exit_if->condition.ssa, break_on_true, tested_iv,
                               preheader, &cand_op, &cand_flipped, &cand_limit))
         continue;

      bool is_lt = cand_op == nir_op_ilt || cand_op == nir_op_ult;
      bool is_ge = cand_op == nir_op_ige || cand_op == nir_op_uge;
      bool direction_ok = cand_op == nir_op_ine ||
                          (cand_step == 1 && ((is_lt && !cand_flipped) ||
                                              (is_ge && cand_flipped))) ||
                          (cand_step == -1 && ((is_lt && cand_flipped) ||
                                               (is_ge && !cand_flipped)));
      if (direction_ok) {
         iv_idx = i;
         step = cand_step;
         cont_op = cand_op;
         cont_flipped = cand_flipped;
         limit = cand_limit;
         break;
      }
   }
   if (iv_idx == num_phis)
      return false;

   /* Constant trip counts belong to nir_opt_loop_unroll. */
   nir_def *iv_init = phi_src_for_block(phis[iv_idx], preheader);
   if (nir_def_instr(iv_init)->type == nir_instr_type_load_const &&
       nir_def_instr(limit)->type == nir_instr_type_load_const)
      return false;

   /* Check body safety and size budget. */
   if (!bottom_tested) {
      nir_foreach_instr(instr, latch) {
         if (instr_disallowed_in_body(instr, &body_ops, &mem_ops))
            return false;
      }
   }
   if (body_ops == 0 || body_ops > PARTIAL_UNROLL_MAX_BODY_OPS ||
       mem_ops > PARTIAL_UNROLL_MAX_MEM_OPS)
      return false;

   unsigned unroll_factor =
      (mem_ops == 0 && body_ops <= PARTIAL_UNROLL_SMALL_MAX_BODY_OPS &&
       phi_scalars <= PARTIAL_UNROLL_SMALL_MAX_PHI_SCALARS)
         ? PARTIAL_UNROLL_FACTOR_SMALL
         : PARTIAL_UNROLL_FACTOR_MEDIUM;

   /* Emit main_end in preheader and insert the unrolled main loop ahead of the
    * existing loop (remainder epilogue). For bottom-tested loops, counting from
    * `iv_init + step` reserves at least 1 trip for the original do-while
    * epilogue so all post-loop uses of header definitions remain exact.
    */
   nir_builder b = nir_builder_at(nir_before_cf_node(&loop->cf_node));
   nir_def *trip_base =
      bottom_tested ? nir_iadd_imm(&b, iv_init, step) : iv_init;
   nir_def *cont_init =
      build_cont_cond(&b, cont_op, cont_flipped, trip_base, limit);
   if (bottom_tested && cont_op != nir_op_ine) {
      bool is_signed = cont_op == nir_op_ilt || cont_op == nir_op_ige;
      uint32_t extreme = step == 1 ? (is_signed ? 0x7fffffffu : 0xffffffffu)
                                   : (is_signed ? 0x80000000u : 0x00000000u);
      cont_init = nir_iand(&b, nir_ine_imm(&b, iv_init, extreme), cont_init);
   }
   nir_def *dist = step == 1 ? nir_isub(&b, limit, trip_base)
                             : nir_isub(&b, trip_base, limit);
   nir_def *main_trips = nir_iand_imm(&b, dist, ~(unroll_factor - 1u));
   nir_def *end_val = step == 1 ? nir_iadd(&b, iv_init, main_trips)
                                : nir_isub(&b, iv_init, main_trips);
   nir_def *main_end = nir_bcsel(&b, cont_init, end_val, iv_init);

   nir_def *init_vals[PARTIAL_UNROLL_MAX_PHIS];
   for (unsigned i = 0; i < num_phis; i++)
      init_vals[i] = phi_src_for_block(phis[i], preheader);

   nir_block *before_main = nir_cursor_current_block(b.cursor);
   nir_loop *main_loop = nir_push_loop(&b);
   main_loop->partially_unrolled = true;
   nir_block *main_header = nir_loop_first_block(main_loop);

   nir_phi_instr *main_phis[PARTIAL_UNROLL_MAX_PHIS];
   nir_def *cur[PARTIAL_UNROLL_MAX_PHIS];
   for (unsigned i = 0; i < num_phis; i++) {
      main_phis[i] = nir_phi_instr_create(b.shader);
      nir_def_init(&main_phis[i]->instr, &main_phis[i]->def,
                   phis[i]->def.num_components, phis[i]->def.bit_size);
      nir_phi_instr_add_src(main_phis[i], before_main, init_vals[i]);
      cur[i] = &main_phis[i]->def;
   }

   nir_break_if(&b, nir_ieq(&b, cur[iv_idx], main_end));

   nir_block *body_src = bottom_tested ? header : latch;
   struct hash_table *remap = _mesa_pointer_hash_table_create(NULL);
   for (unsigned u = 0; u < unroll_factor; u++) {
      _mesa_hash_table_clear(remap, NULL);
      for (unsigned i = 0; i < num_phis; i++)
         _mesa_hash_table_insert(remap, &phis[i]->def, cur[i]);

      nir_foreach_instr(instr, body_src) {
         if (instr->type == nir_instr_type_phi)
            continue;
         if (bottom_tested && is_exit_cond_only_instr(instr, exit_if))
            continue;
         nir_instr *clone = nir_instr_clone_deep(b.shader, instr, remap);
         nir_builder_instr_insert(&b, clone);
      }

      nir_def *next_cur[PARTIAL_UNROLL_MAX_PHIS];
      for (unsigned i = 0; i < num_phis; i++) {
         nir_def *body_val = phi_src_for_block(phis[i], latch);
         struct hash_entry *entry = _mesa_hash_table_search(remap, body_val);
         next_cur[i] = entry ? entry->data : body_val;
      }
      memcpy(cur, next_cur, sizeof(cur[0]) * num_phis);
   }
   _mesa_hash_table_destroy(remap, NULL);
   cur[iv_idx] = nir_iadd_imm(&b, &main_phis[iv_idx]->def,
                              step * (int)unroll_factor);

   /* Insert loop phis only after all srcs are added so nir_instr_insert links
    * every phi_src into its def's use list.
    */
   nir_block *main_latch = nir_loop_last_block(main_loop);
   b.cursor = nir_before_block(main_header);
   for (unsigned i = 0; i < num_phis; i++) {
      nir_phi_instr_add_src(main_phis[i], main_latch, cur[i]);
      nir_builder_instr_insert(&b, &main_phis[i]->instr);
   }

   nir_pop_loop(&b, main_loop);

   /* Wire the remainder epilogue loop's header phis from main_loop's exit. */
   nir_block *epilogue_pred =
      nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));
   assert(epilogue_pred != main_header);
   for (unsigned i = 0; i < num_phis; i++) {
      nir_foreach_phi_src(src, phis[i]) {
         if (src->pred == epilogue_pred) {
            nir_src_rewrite(&src->src, &main_phis[i]->def);
            break;
         }
      }
   }
   loop->partially_unrolled = true;
   return true;
}

static bool
partial_unroll_cf_list(nir_function_impl *impl, struct exec_list *cf_list)
{
   bool progress = false;
   foreach_list_typed_safe(nir_cf_node, node, node, cf_list) {
      switch (node->type) {
      case nir_cf_node_block:
         break;
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         progress |= partial_unroll_cf_list(impl, &nif->then_list);
         progress |= partial_unroll_cf_list(impl, &nif->else_list);
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         bool inner = partial_unroll_cf_list(impl, &loop->body);
         progress |= inner;
         if (!inner && try_partial_unroll_loop(impl, loop)) {
            nir_progress(true, impl, nir_metadata_none);
            nir_metadata_require(impl, nir_metadata_dominance);
            progress = true;
         }
         break;
      }
      default:
         UNREACHABLE("unknown cf node");
      }
   }
   return progress;
}

bool
nak_nir_opt_loop_unroll_partial(nir_shader *nir)
{
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      nir_metadata_require(impl, nir_metadata_dominance);
      if (partial_unroll_cf_list(impl, &impl->body)) {
         nir_progress(true, impl, nir_metadata_none);
         progress = true;
      } else {
         nir_no_progress(impl);
      }
   }
   return progress;
}
