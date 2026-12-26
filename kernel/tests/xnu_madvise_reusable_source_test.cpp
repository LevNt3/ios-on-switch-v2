// madvise(MADV_FREE_REUSABLE) of one or more pages, the call libmalloc makes when freeing chunks. What the kernel may
// do, as a source guard on both trees. Per single-mapped page: no allocation, no zero fill, four PTE stores (skipping
// pass 2 and the marker bit), one barrier, one invalidate and one synchronise. Multi-page ranges coalesce PTE barrier,
// TLBI and synchronise via pmap_clear_refmod_range_options, bailing out before unfolding contiguous hints under
// PMAP_LOCK_SHARED. Delayed work that only clears/sets reference or wakes pages skips VM_CHECK_MEMORYSTATUS.
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::Body;
using switch_ios::test::Count;
using switch_ios::test::SourceText;

namespace {

const char *const kTrees[] = {"../xnu-12377.121.6", "../xnu-10063.141.1"};

TEST(XnuMadviseReusableSource, NoPageIsZeroedOnFreeUnlessAskedFor)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string vmObject = SourceText(std::string(tree) + "/osfmk/vm/vm_object.c");
        const std::string vmUnix = SourceText(std::string(tree) + "/bsd/vm/vm_unix.c");

        EXPECT_EQ(Count(vmObject, "int madvise_free_debug_sometimes = 1;"), 0u);
        EXPECT_EQ(Count(vmObject, "int madvise_free_debug_sometimes = 0;"), 2u);
        EXPECT_EQ(Count(vmObject, "int madvise_free_debug = 0;"), 2u);
        /* Still there to turn on: vm.madvise_free_debug_sometimes. */
        EXPECT_NE(vmUnix.find("&madvise_free_debug_sometimes, 0,"), std::string::npos);
    }
}

TEST(XnuMadviseReusableSource, SmallRangesTakeNoDelayedWorkContext)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string vmObject = SourceText(std::string(tree) + "/osfmk/vm/vm_object.c");
        const std::string body = Body(vmObject, "\ndeactivate_pages_in_object(\n");

        EXPECT_EQ(Count(body, "vm_page_delayed_work_get_ctx()"), 1u);
        EXPECT_NE(body.find("if (size > 8 * PAGE_SIZE_64) {\n\t\tdwp_start = vm_page_delayed_work_get_ctx();\n\t}"),
                  std::string::npos);
        EXPECT_NE(body.find("dwp_start = dw_array;\n\t\tdw_limit = MIN(dw_limit, 8);\n\t\tdwp_finish_ctx = FALSE;"),
                  std::string::npos);
    }
}

TEST(XnuMadviseReusableSource, ClearingAPagesBitsIsOnePassOneBarrierOneInvalidateOneSynchronise)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string pmapC = SourceText(std::string(tree) + "/osfmk/arm/pmap/pmap.c");
        const std::string body = Body(pmapC, "arm_force_fast_fault_with_flush_range(\n\tppnum_t         ppnum,");

        /* Single-mapped pages skip the marker and pass 2; shared pages still clear the marker in pass 2. */
        EXPECT_EQ(Count(body, "write_pte_fast(pte_p, tmplate);"), 1u);
        EXPECT_EQ(Count(body, "write_pte_fast(pte_p, spte);"), 1u);
        EXPECT_NE(
            body.find(
                "if (orig_pve_p == PV_ENTRY_NULL) {\n\t\t\t\t\t\tsingle_pmap = pmap;\n\t\t\t\t\t\tsingle_va = va;"),
            std::string::npos);
        EXPECT_NE(body.find("if (single_pmap != PMAP_NULL) {\n"
                            "\t\t\tpmap_get_pt_ops(single_pmap)->flush_tlb_region_async(single_va,"),
                  std::string::npos);
        EXPECT_EQ(Count(body, "FLUSH_PTE_STRONG();"), 1u);
        EXPECT_EQ(Count(body, "flush_tlb_region_async("), 2u);
        EXPECT_NE(body.find("pt_attr_page_size(pmap_get_pt_attr(pmap)) * PAGE_RATIO, pmap, true, false);"),
                  std::string::npos);
        EXPECT_EQ(Count(body, "sync_tlb_flush();"), 1u);
        /* A block is unfolded only through the walker, or bailed out when flush_range holds PMAP_LOCK_SHARED. */
        EXPECT_EQ(Count(body, "switch_pmap_hint_unfold_locked("), 0u);
        EXPECT_EQ(Count(body, "switch_pmap_pv_unfold_hints_ex(pai, mode, options, false);"), 1u);
        EXPECT_NE(body.find("if (__improbable(flush_range != NULL && switch_hint_managed_test(phys))) {\n"
                            "\t\t\t\tflush_range->ptfr_unfold_pn = ppnum;\n"
                            "\t\t\t\tpvh_unlock(pai);\n"
                            "\t\t\t\treturn FALSE;"),
                  std::string::npos);
    }
}

TEST(XnuMadviseReusableSource, BulkRefmodClearIsEnabledAndDeadlockFreeWithoutRangeTlbi)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string pmapC = SourceText(std::string(tree) + "/osfmk/arm/pmap/pmap.c");
        const std::string rangeEntry = Body(pmapC, "pmap_clear_refmod_range_options(\n");
        const std::string twig = Body(pmapC, "phys_attribute_clear_twig_internal(\n");
        const std::string range = Body(pmapC, "phys_attribute_clear_range_internal(\n");

        EXPECT_EQ(Count(rangeEntry, "__ARM_RANGE_TLBI__"), 0u);
        EXPECT_NE(rangeEntry.find("phys_attribute_clear_range(pmap, start, end, bits, options);"), std::string::npos);
        EXPECT_NE(twig.find("curr_pte_p += PAGE_RATIO, va += pmap_vm_page_size"), std::string::npos);
        EXPECT_NE(twig.find("pte == ARM_PTE_EMPTY || ARM_PTE_IS_COMPRESSED(pte, curr_pte_p)"), std::string::npos);
        EXPECT_NE(twig.find("if (__improbable(flush_range->ptfr_unfold_pn != 0)) {\n\t\t\t\t\treturn va;"),
                  std::string::npos);
        EXPECT_NE(range.find("FLUSH_PTE_STRONG();"), std::string::npos);
        EXPECT_NE(range.find("flush_range.ptfr_flush_end - flush_range.ptfr_flush_start"), std::string::npos);
        EXPECT_NE(range.find("phys_attribute_clear_internal(flush_range.ptfr_unfold_pn, bits, options, NULL);"),
                  std::string::npos);
    }
}

TEST(XnuMadviseReusableSource, ReferenceOnlyDelayedWorkSkipsMemorystatusCheck)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string vmRes = SourceText(std::string(tree) + "/osfmk/vm/vm_resident.c");
        const std::string body = Body(vmRes, "vm_page_do_delayed_work(\n");

        EXPECT_NE(body.find("any_mask |= dwp->dw_mask;"), std::string::npos);
        EXPECT_NE(body.find("DW_clear_reference | DW_set_reference | DW_clear_busy | DW_PAGE_WAKEUP"),
                  std::string::npos);
        EXPECT_EQ(Count(body, "VM_CHECK_MEMORYSTATUS;"), 1u);
    }
}

TEST(XnuMadviseReusableSource, ReuseAndDeactivateBatchTlbShootdownsEndToEnd)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string pmapC = SourceText(std::string(tree) + "/osfmk/arm/pmap/pmap.c");
        const std::string vmObject = SourceText(std::string(tree) + "/osfmk/vm/vm_object.c");

        const std::string reuse = Body(vmObject, "\nvm_object_reuse_pages(\n");
        EXPECT_NE(reuse.find("pmap_flush_context_init(&pfc);"), std::string::npos);
        EXPECT_NE(reuse.find("pmap_flush_context_bind_pmap(&pfc, cur_pmap);"), std::string::npos);
        EXPECT_NE(reuse.find("pmap_flush(&pfc);"), std::string::npos);

        const std::string deact = Body(vmObject, "\nvm_object_deactivate_pages(\n");
        EXPECT_NE(deact.find("pmap_flush_context_bind_pmap(&pmap_flush_context_storage, pmap);"), std::string::npos);
        EXPECT_NE(deact.find("pmap_flush(&pmap_flush_context_storage);"), std::string::npos);

        const std::string flushFn = Body(pmapC, "\npmap_flush(\n");
        EXPECT_EQ(flushFn.find("not implemented yet"), std::string::npos);
        EXPECT_NE(flushFn.find("FLUSH_PTE_STRONG();"), std::string::npos);
        EXPECT_NE(flushFn.find("flush_tlb_region_async("), std::string::npos);
        EXPECT_NE(flushFn.find("sync_tlb_flush();"), std::string::npos);

        const std::string clearFf = Body(pmapC, "\narm_clear_fast_fault_with_flush_range(\n");
        EXPECT_NE(clearFf.find("deferred_flush_range = true;"), std::string::npos);
        EXPECT_NE(clearFf.find("flush_range->ptfr_flush_needed = true;"), std::string::npos);

        const std::string clearAttr = Body(pmapC, "\nphys_attribute_clear_with_flush_range(\n");
        EXPECT_NE(clearAttr.find("pfc_fr.ptfr_pmap = pfc->pfc_pmap;"), std::string::npos);
        EXPECT_NE(clearAttr.find("pfc_fr.ptfr_unfold_pn != 0"), std::string::npos);
    }
}

TEST(XnuMadviseReusableSource, DeactivateCoalescesCompressedPmapRemoveRuns)
{
    for (const char *tree : kTrees) {
        SCOPED_TRACE(tree);
        const std::string vmObject = SourceText(std::string(tree) + "/osfmk/vm/vm_object.c");
        const std::string body = Body(vmObject, "\ndeactivate_pages_in_object(\n");

        EXPECT_NE(body.find("remove_run_start"), std::string::npos);
        EXPECT_NE(body.find("remove_run_end == pmap_offset"), std::string::npos);
        EXPECT_NE(body.find("pmap_remove_options(pmap, remove_run_start, remove_run_end, PMAP_OPTIONS_REMOVE);"),
                  std::string::npos);
    }
}

}  // namespace
