/*
 * SPDX-License-Identifier: MIT
 */

#include "nak_private.h"

/*
 * Eliminate compute-shader shared memory stores and pure-shared barriers when
 * nothing in the shader reads or atomically accesses shared memory, and clear
 * nir->info.shared_size so the QMD reserves no static shared memory.
 */
bool
nak_nir_opt_dead_shared_stores(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_COMPUTE &&
       nir->info.stage != MESA_SHADER_KERNEL)
      return false;

   bool has_store = false;
   bool has_shared_barrier = false;
   bool has_other_sync_hazard = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_call)
               return false;
            if (instr->type == nir_instr_type_deref) {
               nir_deref_instr *deref = nir_instr_as_deref(instr);
               if (nir_deref_mode_may_be(deref, nir_var_mem_shared))
                  return false;
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
            switch (intrin->intrinsic) {
            case nir_intrinsic_load_shared:
            case nir_intrinsic_load_shared_nv:
            case nir_intrinsic_load_shared_lock_nv:
            case nir_intrinsic_cmat_load_shared_nv:
            case nir_intrinsic_shared_atomic:
            case nir_intrinsic_shared_atomic_swap:
            case nir_intrinsic_shared_atomic_nv:
            case nir_intrinsic_shared_atomic_swap_nv:
            case nir_intrinsic_store_shared_unlock_nv:
               return false;
            case nir_intrinsic_store_shared:
            case nir_intrinsic_store_shared_nv:
               has_store = true;
               break;
            case nir_intrinsic_barrier:
               if (nir_intrinsic_memory_modes(intrin) & nir_var_mem_shared)
                  has_shared_barrier = true;
               break;
            case nir_intrinsic_store_ssbo:
            case nir_intrinsic_store_global:
            case nir_intrinsic_store_global_nv:
            case nir_intrinsic_ssbo_atomic:
            case nir_intrinsic_ssbo_atomic_swap:
            case nir_intrinsic_global_atomic:
            case nir_intrinsic_global_atomic_swap:
            case nir_intrinsic_global_atomic_nv:
            case nir_intrinsic_global_atomic_swap_nv:
            case nir_intrinsic_image_atomic:
            case nir_intrinsic_image_atomic_swap:
            case nir_intrinsic_bindless_image_atomic:
            case nir_intrinsic_bindless_image_atomic_swap:
            case nir_intrinsic_image_load:
            case nir_intrinsic_bindless_image_load:
            case nir_intrinsic_bindless_image_sparse_load:
            case nir_intrinsic_suldga_nv:
               has_other_sync_hazard = true;
               break;
            default:
               break;
            }
         }
      }
   }
   if (!has_store && !has_shared_barrier && nir->info.shared_size == 0)
      return false;

   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      bool impl_progress = false;
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
            if (intrin->intrinsic == nir_intrinsic_store_shared ||
                intrin->intrinsic == nir_intrinsic_store_shared_nv) {
               nir_instr_remove(instr);
               impl_progress = true;
            } else if (intrin->intrinsic == nir_intrinsic_barrier) {
               const nir_variable_mode modes =
                  nir_intrinsic_memory_modes(intrin);
               if (modes & nir_var_mem_shared) {
                  const nir_variable_mode kept = modes & ~nir_var_mem_shared;
                  nir_intrinsic_set_memory_modes(intrin, kept);
                  if (kept == 0) {
                     nir_intrinsic_set_memory_scope(intrin, SCOPE_NONE);
                     nir_intrinsic_set_memory_semantics(intrin, 0);
                     if (!has_other_sync_hazard)
                        nir_intrinsic_set_execution_scope(intrin, SCOPE_NONE);
                  }
                  impl_progress = true;
               }
            }
         }
      }
      progress |= nir_progress(impl_progress, impl, nir_metadata_control_flow);
   }
   if (nir->info.shared_size != 0) {
      nir->info.shared_size = 0;
      progress = true;
   }
   return progress;
}
