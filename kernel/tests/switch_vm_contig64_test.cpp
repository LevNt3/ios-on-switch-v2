#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"
#include "switch/pmap_hint.h"
#include "switch/tiled_fault.h"

namespace {

using switch_ios::test::Body;
using switch_ios::test::Count;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

struct FakeVmObject {
    bool object_is_shared_cache = false;
    uint8_t vo_contig_phase : 2;
    uint8_t vo_contig_eligible : 1;
    int lock_calls = 0;
    int unlock_calls = 0;

    FakeVmObject() : vo_contig_phase(0), vo_contig_eligible(0)
    {}
};

using vm_object_t = FakeVmObject *;
#define VM_OBJECT_NULL nullptr

static inline void vm_object_lock(vm_object_t obj)
{
    ++obj->lock_calls;
}

static inline void vm_object_unlock(vm_object_t obj)
{
    ++obj->unlock_calls;
}

int PAGE_SHIFT_CONST = 14;
#define PAGE_SHIFT PAGE_SHIFT_CONST

#define SWITCH_CONTIG64_PAGES 4u

namespace mark_17_16k {
#undef __ARM_16K_PG__
#define __ARM_16K_PG__ 0
#undef SWITCH_VM_16K_PAGES
#define SWITCH_VM_16K_PAGES 1
#include "vm_contig64_mark_17.h"
}  // namespace mark_17_16k

namespace mark_27_16k {
#undef __ARM_16K_PG__
#define __ARM_16K_PG__ 0
#undef SWITCH_VM_16K_PAGES
#define SWITCH_VM_16K_PAGES 1
#include "vm_contig64_mark_27.h"
}  // namespace mark_27_16k

namespace mark_17_4k {
#undef __ARM_16K_PG__
#define __ARM_16K_PG__ 0
#undef SWITCH_VM_16K_PAGES
#include "vm_contig64_mark_17.h"
}  // namespace mark_17_4k

namespace mark_27_4k {
#undef __ARM_16K_PG__
#define __ARM_16K_PG__ 0
#undef SWITCH_VM_16K_PAGES
#include "vm_contig64_mark_27.h"
}  // namespace mark_27_4k

namespace mark_17_native16k {
#undef __ARM_16K_PG__
#define __ARM_16K_PG__ 1
#undef SWITCH_VM_16K_PAGES
#define SWITCH_VM_16K_PAGES 1
#include "vm_contig64_mark_17.h"
}  // namespace mark_17_native16k

namespace mark_27_native16k {
#undef __ARM_16K_PG__
#define __ARM_16K_PG__ 1
#undef SWITCH_VM_16K_PAGES
#define SWITCH_VM_16K_PAGES 1
#include "vm_contig64_mark_27.h"
}  // namespace mark_27_native16k

namespace blocks_17 {
#include "vm_contig64_blocks_17.h"
}  // namespace blocks_17

namespace blocks_27 {
#include "vm_contig64_blocks_27.h"
}  // namespace blocks_27

#undef PAGE_SHIFT
#undef SWITCH_CONTIG64_PAGES
#undef VM_OBJECT_NULL

constexpr const char *kXnuTrees[] = {"xnu-10063.141.1", "xnu-12377.121.6"};
constexpr const char *kGuard = "#if !__ARM_16K_PG__ && defined(SWITCH_VM_16K_PAGES) && SWITCH_VM_16K_PAGES";

std::string StripComments(const std::string &src)
{
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size();) {
        if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/') {
            i += 2;
            while (i < src.size() && src[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') {
                    out.push_back('\n');
                }
                ++i;
            }
            if (i + 1 < src.size()) {
                i += 2;
            }
            continue;
        }
        out.push_back(src[i++]);
    }
    return out;
}

std::vector<std::string> PreprocessorConditionals(const std::string &src)
{
    std::vector<std::string> directives;
    std::istringstream in(StripComments(src));
    std::string line;
    std::string joined;
    bool continuing = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (continuing) {
            joined += " " + line;
        } else {
            joined = line;
        }
        if (!joined.empty() && joined.back() == '\\') {
            joined.pop_back();
            continuing = true;
            continue;
        }
        continuing = false;

        size_t pos = 0;
        while (pos < joined.size() && (joined[pos] == ' ' || joined[pos] == '\t')) {
            ++pos;
        }
        if (pos >= joined.size() || joined[pos] != '#') {
            continue;
        }
        ++pos;
        while (pos < joined.size() && (joined[pos] == ' ' || joined[pos] == '\t')) {
            ++pos;
        }
        if (joined.compare(pos, 2, "if") == 0 &&
            (pos + 2 == joined.size() || joined[pos + 2] == ' ' || joined[pos + 2] == '\t' || joined[pos + 2] == '(')) {
            directives.push_back(joined);
        } else if (joined.compare(pos, 4, "elif") == 0 && (pos + 4 == joined.size() || joined[pos + 4] == ' ' ||
                                                           joined[pos + 4] == '\t' || joined[pos + 4] == '(')) {
            directives.push_back(joined);
        }
    }
    return directives;
}

TEST(SwitchVmContig64Source, NoPreprocessorDirectiveChecksPageShiftInContig64Files)
{
    constexpr const char *kFiles[] = {
        "/osfmk/vm/vm_page.h",  "/osfmk/vm/vm_pageout.c",  "/osfmk/vm/vm_shared_region.c",
        "/osfmk/vm/vm_fault.c", "/osfmk/vm/vm_resident.c",
    };

    for (const char *tree : kXnuTrees) {
        const std::string vmParam = SourceText(std::string("../") + tree + "/osfmk/mach/arm/vm_param.h");
        EXPECT_THAT(vmParam, HasSubstr("extern int PAGE_SHIFT_CONST;")) << tree;
        EXPECT_THAT(vmParam, HasSubstr("#define PAGE_SHIFT              PAGE_SHIFT_CONST")) << tree;

        for (const char *rel : kFiles) {
            const std::string src = SourceText(std::string("../") + tree + rel);
            ASSERT_FALSE(src.empty()) << tree << rel;
            for (const std::string &cond : PreprocessorConditionals(src)) {
                EXPECT_EQ(cond.find("PAGE_SHIFT"), std::string::npos) << tree << rel << ": " << cond;
            }
        }
    }
}

TEST(SwitchVmContig64Source, CompileTimeGuardAndRuntimeGatesPresentInBothTrees)
{
    for (const char *tree : kXnuTrees) {
        const std::string root = std::string("../") + tree;
        const std::string vmPageH = SourceText(root + "/osfmk/vm/vm_page.h");
        const std::string vmPageout = SourceText(root + "/osfmk/vm/vm_pageout.c");
        const std::string vmSr = SourceText(root + "/osfmk/vm/vm_shared_region.c");
        const std::string vmFault = SourceText(root + "/osfmk/vm/vm_fault.c");
        const std::string vmRes = SourceText(root + "/osfmk/vm/vm_resident.c");

        EXPECT_EQ(Count(vmPageH, kGuard), 1u) << tree;
        EXPECT_EQ(Count(vmPageout, kGuard), 1u) << tree;
        EXPECT_EQ(Count(vmSr, kGuard), 1u) << tree;
        EXPECT_EQ(Count(vmFault, kGuard), 1u) << tree;
        const size_t expectedResGuards = std::string(tree) == "xnu-10063.141.1" ? 24u : 21u;
        EXPECT_EQ(Count(vmRes, kGuard), expectedResGuards) << tree;

        const std::string markFn = Body(vmSr, "\nswitch_sr_mark_contig_object(");
        EXPECT_THAT(markFn, HasSubstr(kGuard)) << tree;
        EXPECT_THAT(markFn, HasSubstr("if (PAGE_SHIFT != 14 || obj == VM_OBJECT_NULL)")) << tree;

        EXPECT_THAT(vmFault,
                    HasSubstr(std::string(kGuard) + "\n\t\t\tif (PAGE_SHIFT == 14 && object->vo_contig_eligible && "
                                                    "!data_already_requested && object->paging_offset == 0)"))
            << tree;

        const std::string startupInit = Body(vmRes, "\nswitch_contig64_startup_init(");
        EXPECT_THAT(startupInit, HasSubstr("if (PAGE_SHIFT != 14)")) << tree;
        EXPECT_THAT(startupInit, HasSubstr("switch_contig64_target_blocks = 0;")) << tree;

        const std::string ctxEnter = Body(vmRes, "\nswitch_vm_contig64_ctx_enter(");
        EXPECT_THAT(ctxEnter,
                    HasSubstr("if (PAGE_SHIFT != 14 || object == VM_OBJECT_NULL || !object->vo_contig_eligible)"))
            << tree;

        const std::string grabFn = Body(vmRes, "\nswitch_contig64_grab_for_thread(");
        EXPECT_THAT(grabFn, HasSubstr("assert(PAGE_SHIFT == 14);")) << tree;

        const std::string reclaimFn = Body(vmRes, "\nswitch_vm_contig64_reclaim(");
        EXPECT_THAT(reclaimFn, HasSubstr("switch_contig64_blocks_for_pages(deficit)")) << tree;
        EXPECT_THAT(reclaimFn, Not(HasSubstr("deficit + SWITCH_CONTIG64_PAGES - 1u"))) << tree;
        EXPECT_THAT(reclaimFn, HasSubstr("switch_contig64_unlock_and_wake(reclaimed);")) << tree;

        const std::string releaseUnusedFn = Body(vmRes, "\nswitch_contig64_release_unused(");
        EXPECT_THAT(releaseUnusedFn, Not(HasSubstr("vm_page_release("))) << tree;
        EXPECT_THAT(releaseUnusedFn, HasSubstr("switch_contig64_unlock_and_wake(freed_regular);")) << tree;

        const std::string pageWaitFn = Body(vmRes, "\nvm_page_wait(");
        EXPECT_THAT(pageWaitFn, HasSubstr("switch_contig64_unlock_and_wake(reclaimed);")) << tree;

        const std::string findContigFn = Body(vmRes, "\nvm_page_find_contiguous(");
        EXPECT_THAT(findContigFn, HasSubstr("switch_contig64_drained = true;")) << tree;
        EXPECT_THAT(findContigFn, HasSubstr("os_atomic_inc(&switch_contig64_bulk_alloc, relaxed);")) << tree;
        EXPECT_THAT(findContigFn, HasSubstr("os_atomic_dec(&switch_contig64_bulk_alloc, relaxed);")) << tree;
        EXPECT_THAT(findContigFn, HasSubstr("switch_contig64_unlock_and_wake(switch_contig64_reclaimed);")) << tree;

        const std::string allocList = Body(vmRes, "\nvm_page_alloc_list(");
        EXPECT_THAT(allocList, HasSubstr("const bool      switch_contig64_bulk = "
                                         "(PAGE_SHIFT == 14 && page_count >= SWITCH_CONTIG64_PAGES);"))
            << tree;
    }
}

TEST(SwitchVmContig64, MarkContigObjectHonorsCompileAndRuntimeGates)
{
    using MarkFn = void (*)(vm_object_t, uint64_t, uint64_t, bool);
    constexpr MarkFn kActiveFns[] = {
        mark_17_16k::switch_sr_mark_contig_object,
        mark_27_16k::switch_sr_mark_contig_object,
    };
    constexpr MarkFn kInactiveFns[] = {
        mark_17_4k::switch_sr_mark_contig_object,
        mark_27_4k::switch_sr_mark_contig_object,
        mark_17_native16k::switch_sr_mark_contig_object,
        mark_27_native16k::switch_sr_mark_contig_object,
    };

    for (MarkFn fn : kActiveFns) {
        PAGE_SHIFT_CONST = 14;
        fn(nullptr, 0x180004000ULL, 0ULL, false);

        for (uint64_t vaSlot = 0; vaSlot < 4; ++vaSlot) {
            for (uint64_t objSlot = 0; objSlot < 4; ++objSlot) {
                FakeVmObject obj;
                const uint64_t va = 0x180000000ULL + (vaSlot << 14);
                const uint64_t off = 0x40000ULL + (objSlot << 14);
                fn(&obj, va, off, false);
                EXPECT_TRUE(obj.object_is_shared_cache);
                EXPECT_EQ(obj.vo_contig_eligible, 1u);
                EXPECT_EQ(obj.vo_contig_phase, ((vaSlot - objSlot) & 3u));
                EXPECT_EQ(obj.lock_calls, 1);
                EXPECT_EQ(obj.unlock_calls, 1);
            }
        }

        FakeVmObject obj;
        fn(&obj, 0x180004000ULL, 0x0ULL, false);
        EXPECT_EQ(obj.vo_contig_phase, 1u);
        fn(&obj, 0x18000c000ULL, 0x0ULL, false);
        EXPECT_EQ(obj.vo_contig_phase, 1u);
        fn(&obj, 0x18000c000ULL, 0x0ULL, true);
        EXPECT_EQ(obj.vo_contig_phase, 3u);

        PAGE_SHIFT_CONST = 12;
        FakeVmObject lowRamObj;
        fn(&lowRamObj, 0x180004000ULL, 0x0ULL, true);
        EXPECT_FALSE(lowRamObj.object_is_shared_cache);
        EXPECT_EQ(lowRamObj.vo_contig_eligible, 0u);
        EXPECT_EQ(lowRamObj.lock_calls, 0);
        EXPECT_EQ(lowRamObj.unlock_calls, 0);
    }

    PAGE_SHIFT_CONST = 14;
    for (MarkFn fn : kInactiveFns) {
        FakeVmObject obj;
        fn(&obj, 0x180004000ULL, 0x0ULL, true);
        EXPECT_FALSE(obj.object_is_shared_cache);
        EXPECT_EQ(obj.vo_contig_eligible, 0u);
        EXPECT_EQ(obj.lock_calls, 0);
        EXPECT_EQ(obj.unlock_calls, 0);
    }
}

TEST(SwitchVmContig64, PhaseHelpersStayWithinFourSlotsAt16KAndOverflowFourSlotsAt4K)
{
    for (uint64_t vaSlot = 0; vaSlot < 4; ++vaSlot) {
        const uint64_t vaBase = 0x180000000ULL + (vaSlot << 14);
        const uint64_t objBase = 0x20000ULL;
        const uint8_t phase = switch_vm_contig_phase(vaBase, objBase, 14u);
        uint64_t firstBlockId = 0;
        for (uint64_t i = 0; i < 4; ++i) {
            const uint64_t off = objBase + (i << 14);
            const uint8_t slot = switch_vm_contig_subpage(off, phase, 14u);
            EXPECT_LT(slot, 4u);
            EXPECT_EQ(slot, ((vaBase + (i << 14)) >> 14) & 3u);
            uint64_t blockStart = 0;
            ASSERT_TRUE(switch_vm_contig_block_start(off, phase, 14u, &blockStart));
            EXPECT_EQ(switch_vm_contig_subpage(blockStart, phase, 14u), 0u);
            if (i == 0 && slot == 0) {
                firstBlockId = switch_vm_contig_block_id(off, phase, 14u);
            }
            if (vaSlot == 0) {
                EXPECT_EQ(switch_vm_contig_block_id(off, phase, 14u), firstBlockId);
            }
        }
    }

    EXPECT_EQ(switch_vm_contig_subpage(15ULL << 12, 0u, 12u), 15u);
    EXPECT_EQ(switch_vm_contig_phase(0x10000ULL, 0x20000ULL, 16u), 0u);
}

TEST(SwitchVmContig64, ReclaimBlocksForPagesNeverOverflowsNearUintMax)
{
    using BlocksFn = unsigned int (*)(unsigned int);
    constexpr BlocksFn kFns[] = {
        blocks_17::switch_contig64_blocks_for_pages,
        blocks_27::switch_contig64_blocks_for_pages,
    };
    constexpr unsigned int kMax = std::numeric_limits<unsigned int>::max();

    for (BlocksFn fn : kFns) {
        EXPECT_EQ(fn(0u), 0u);
        EXPECT_EQ(fn(1u), 1u);
        EXPECT_EQ(fn(3u), 1u);
        EXPECT_EQ(fn(4u), 1u);
        EXPECT_EQ(fn(5u), 2u);
        EXPECT_EQ(fn(8u), 2u);
        EXPECT_EQ(fn(kMax - 3u), 0x3fffffffu);
        EXPECT_EQ(fn(kMax - 2u), 0x40000000u);
        EXPECT_EQ(fn(kMax - 1u), 0x40000000u);
        EXPECT_EQ(fn(kMax), 0x40000000u);
    }
}

TEST(SwitchVmContig64, SwitchKmemAllocRunsNeverStealsPagesOrDrainsContig64)
{
    for (const char *tree : {"xnu-10063.141.1", "xnu-12377.121.6"}) {
        const std::string vmKern = SourceText(std::string("../") + tree + "/osfmk/vm/vm_kern.c");
        const std::string vmRes = SourceText(std::string("../") + tree + "/osfmk/vm/vm_resident.c");

        const std::string allocRuns = Body(vmKern, "\nswitch_kmem_alloc_runs(");
        EXPECT_THAT(allocRuns, HasSubstr("switch_cpm_allocate_free_runs(")) << tree;
        EXPECT_THAT(allocRuns, Not(HasSubstr("cpm_allocate("))) << tree;
        EXPECT_THAT(allocRuns, HasSubstr("vm_page_free_reserved")) << tree;

        const std::string freeRuns = Body(vmRes, "\nswitch_cpm_allocate_free_runs(");
        EXPECT_THAT(freeRuns, HasSubstr("vm_free_page_lock()")) << tree;
        EXPECT_THAT(freeRuns, HasSubstr("vm_page_free_reserved")) << tree;
        EXPECT_THAT(freeRuns, Not(HasSubstr("vm_page_lock_queues"))) << tree;
        EXPECT_THAT(freeRuns, Not(HasSubstr("vm_page_find_contiguous"))) << tree;
        EXPECT_THAT(freeRuns, Not(HasSubstr("switch_contig64"))) << tree;
        EXPECT_THAT(freeRuns, Not(HasSubstr("zone_gc"))) << tree;

        const std::string findContig = Body(vmRes, "\nvm_page_find_contiguous(");
        EXPECT_THAT(findContig, HasSubstr("if (!allow_steal && free_available < (int)contig_pages)")) << tree;
        EXPECT_THAT(findContig, HasSubstr("else if (!allow_steal && m->vmp_q_state != VM_PAGE_ON_FREE_Q)")) << tree;
        EXPECT_THAT(findContig, HasSubstr("if (allow_steal && switch_contig64_blocks > 0)")) << tree;
        EXPECT_THAT(findContig, HasSubstr("if (allow_steal && !switch_contig64_drained && switch_contig64_blocks > 0)"))
            << tree;
        EXPECT_THAT(findContig, HasSubstr("assert(allow_steal);")) << tree;
        EXPECT_THAT(findContig, HasSubstr("zone_gc_called < 2")) << tree;
        EXPECT_THAT(findContig, HasSubstr("allow_steal && ")) << tree;

        const std::string cpmFree = Body(vmRes, "\nswitch_cpm_allocate_free(");
        EXPECT_THAT(cpmFree, HasSubstr("cpm_allocate_internal(size, list, max_pnum, pnum_mask, wire, flags, FALSE)"))
            << tree;
    }

    const std::string fresh = SourceText("../switch/iokit/fresh_memory.cpp");
    const std::string freshFn = Body(fresh, "IOMemoryDescriptor *switch_iokit_fresh_memory(");
    EXPECT_EQ(Count(freshFn, "switch_kmem_alloc_runs("), 1u);
    EXPECT_THAT(freshFn, HasSubstr("kernel_memory_allocate(kernel_map, &va, size, mask, flags, VM_KERN_MEMORY_IOKIT)"));
}

TEST(SwitchVmTiledFault, FourGiBPhysical16KPagesHaveZeroBucketCollisions)
{
    std::vector<uint8_t> seen(SWITCH_VM_TILED_BUCKETS, 0u);
    constexpr uint32_t kStartPn = 0x80000000u >> 14;
    constexpr uint32_t kPages = static_cast<uint32_t>(4ULL << 30 >> 14);
    ASSERT_EQ(kPages, SWITCH_VM_TILED_BUCKETS);
    for (uint32_t i = 0; i < kPages; ++i) {
        const uint32_t b = switch_vm_tiled_bucket(kStartPn + i);
        ASSERT_LT(b, SWITCH_VM_TILED_BUCKETS);
        ASSERT_EQ(seen[b], 0u) << "collision at pn=" << (kStartPn + i) << " bucket=" << b;
        seen[b] = 1u;
    }
}

}  // namespace
