// SPDX-License-Identifier: GPL-2.0-only
#include <switch/pmap_tlb_batch.h>

switch_pmap_tlb_action_t switch_pmap_tlb_batch_c_smoke(uint16_t hw_asid, bool is_global, uint32_t hw_pages,
                                                       uint32_t user_threshold, uint32_t global_threshold)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);
    return switch_pmap_tlb_batch_record(&batch, hw_asid, is_global, hw_pages, user_threshold, global_threshold);
}
