#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include <switch/a64x_cache.h>
#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::SourceText;

namespace {

struct a64x_cache_key MakeKey(uintptr_t tag, uint32_t vid)
{
    struct a64x_cache_key k = {};
    k.vnode_tag = tag;
    k.vid = vid;
    k.map_flags = 0;
    k.slice_off = 0x4000;
    k.text_off = 0x4000;
    k.text_size = 0x20000;
    k.stub_delta = 0x40000;
    k.file_size = 0x80000;
    k.mtime_sec = 1700000000;
    k.mtime_nsec = 1234;
    k.ctime_sec = 1700000000;
    k.ctime_nsec = 5678;
    return k;
}

TEST(SwitchA64xCache, HitMissAndInvalidationDimensions)
{
    struct a64x_cache_table cache = {};
    const auto base = MakeKey(0x1000, 1);
    int val1 = 1;
    void *evicted[A64X_CACHE_CAP] = {};
    uint32_t evictedCount = 0;
    bool inserted = false;

    EXPECT_EQ(a64x_cache_lookup(&cache, &base), nullptr);
    EXPECT_EQ(a64x_cache_insert(&cache, &base, &val1, 4096, A64X_CACHE_MAX_BYTES, evicted, &evictedCount, &inserted),
              &val1);
    EXPECT_TRUE(inserted);
    EXPECT_EQ(evictedCount, 0u);
    EXPECT_EQ(cache.count, 1u);
    EXPECT_EQ(cache.total_bytes, 4096u);
    EXPECT_EQ(a64x_cache_lookup(&cache, &base), &val1);

    // Racing duplicate insert returns the existing entry without mutating count/bytes.
    int dup = 2;
    EXPECT_EQ(a64x_cache_insert(&cache, &base, &dup, 4096, A64X_CACHE_MAX_BYTES, evicted, &evictedCount, &inserted),
              &val1);
    EXPECT_FALSE(inserted);
    EXPECT_EQ(cache.count, 1u);

    // Every key dimension invalidates a cache lookup on change.
    auto checkMiss = [&](auto mutate) {
        auto k = base;
        mutate(k);
        EXPECT_EQ(a64x_cache_lookup(&cache, &k), nullptr);
    };
    checkMiss([](auto &k) {
        k.vnode_tag += 8;
    });
    checkMiss([](auto &k) {
        k.vid += 1;
    });
    checkMiss([](auto &k) {
        k.map_flags ^= 1u;
    });
    checkMiss([](auto &k) {
        k.slice_off += 0x4000;
    });
    checkMiss([](auto &k) {
        k.text_off += 0x4000;
    });
    checkMiss([](auto &k) {
        k.text_size += 0x4000;
    });
    checkMiss([](auto &k) {
        k.stub_delta += 0x4000;
    });
    checkMiss([](auto &k) {
        k.file_size += 1;
    });
    checkMiss([](auto &k) {
        k.mtime_sec += 1;
    });
    checkMiss([](auto &k) {
        k.mtime_nsec += 1;
    });
    checkMiss([](auto &k) {
        k.ctime_sec += 1;
    });
    checkMiss([](auto &k) {
        k.ctime_nsec += 1;
    });
}

TEST(SwitchA64xCache, LruEvictionOnSlotAndByteCaps)
{
    struct a64x_cache_table cache = {};
    int values[A64X_CACHE_CAP + 4] = {};
    void *evicted[A64X_CACHE_CAP] = {};
    uint32_t evictedCount = 0;
    bool inserted = false;

    for (uint32_t i = 0; i < A64X_CACHE_CAP; ++i) {
        const auto k = MakeKey(0x2000 + i * 16u, i + 1u);
        ASSERT_EQ(
            a64x_cache_insert(&cache, &k, &values[i], 1024, A64X_CACHE_MAX_BYTES, evicted, &evictedCount, &inserted),
            &values[i]);
        ASSERT_TRUE(inserted);
        ASSERT_EQ(evictedCount, 0u);
    }
    EXPECT_EQ(cache.count, A64X_CACHE_CAP);

    // Touch slot 0 so slot 1 becomes the LRU victim.
    const auto k0 = MakeKey(0x2000, 1u);
    const auto k1 = MakeKey(0x2010, 2u);
    EXPECT_EQ(a64x_cache_lookup(&cache, &k0), &values[0]);

    const auto kNew = MakeKey(0x9000, 999u);
    EXPECT_EQ(a64x_cache_insert(&cache, &kNew, &values[A64X_CACHE_CAP], 1024, A64X_CACHE_MAX_BYTES, evicted,
                                &evictedCount, &inserted),
              &values[A64X_CACHE_CAP]);
    EXPECT_TRUE(inserted);
    ASSERT_EQ(evictedCount, 1u);
    EXPECT_EQ(evicted[0], &values[1]);
    EXPECT_EQ(a64x_cache_lookup(&cache, &k0), &values[0]);
    EXPECT_EQ(a64x_cache_lookup(&cache, &k1), nullptr);

    // Byte cap evicts multiple LRU entries until the new entry fits.
    struct a64x_cache_table small = {};
    const auto a = MakeKey(0x100, 1);
    const auto b = MakeKey(0x200, 2);
    const auto c = MakeKey(0x300, 3);
    a64x_cache_insert(&small, &a, &values[0], 4000, 8000, evicted, &evictedCount, &inserted);
    a64x_cache_insert(&small, &b, &values[1], 4000, 8000, evicted, &evictedCount, &inserted);
    a64x_cache_insert(&small, &c, &values[2], 7000, 8000, evicted, &evictedCount, &inserted);
    EXPECT_TRUE(inserted);
    EXPECT_EQ(evictedCount, 2u);
    EXPECT_EQ(small.count, 1u);
    EXPECT_EQ(small.total_bytes, 7000u);

    // Entry larger than max_bytes is skipped without disturbing cached entries.
    const auto huge = MakeKey(0x400, 4);
    EXPECT_EQ(a64x_cache_insert(&small, &huge, &values[3], 9000, 8000, evicted, &evictedCount, &inserted), &values[3]);
    EXPECT_FALSE(inserted);
    EXPECT_EQ(evictedCount, 0u);
    EXPECT_EQ(small.count, 1u);
    EXPECT_EQ(a64x_cache_lookup(&small, &c), &values[2]);
}

TEST(SwitchCacheHardeningSource, XnuCacheAndCoherencyBothTrees)
{
    for (const char *tree : {"../xnu-12377.121.6", "../xnu-10063.141.1"}) {
        SCOPED_TRACE(tree);
        const std::string root(tree);
        const std::string bcm = SourceText(root + "/pexpert/pexpert/arm64/BCM2837.h");
        const std::string start = SourceText(root + "/osfmk/arm64/start.s");
        const std::string cachesAsm = SourceText(root + "/osfmk/arm64/caches_asm.s");
        const std::string cachesC = SourceText(root + "/osfmk/arm/caches.c");
        const std::string cpuCommonC = SourceText(root + "/osfmk/arm/cpu_common.c");
        const std::string pmapC = SourceText(root + "/osfmk/arm/pmap/pmap.c");
        const std::string iomd = SourceText(root + "/iokit/Kernel/IOMemoryDescriptor.cpp");
        const std::string iodma = SourceText(root + "/iokit/Kernel/IODMACommand.cpp");
        const std::string decmpfs = SourceText(root + "/bsd/kern/decmpfs.c");

        EXPECT_NE(bcm.find("#define __ARM_IC_NOALIAS_ICACHE__ 1"), std::string::npos);

        EXPECT_NE(start.find("#if !defined(__ARM_IC_NOALIAS_ICACHE__) || defined(BCM2837)"), std::string::npos);
        EXPECT_NE(cachesAsm.find("cbz\t\tx1, L_ipui_done"), std::string::npos);
        EXPECT_NE(cachesAsm.find("FlushPoC_DcacheRegion_nobarrier"), std::string::npos);

        // Boot-time and secondary-core PIPT CTR_EL0 assertion runs unconditionally in cpu_machine_init and pmap_bootstrap.
        EXPECT_EQ(cachesC.find("CTR_EL0_L1Ip_PIPT"), std::string::npos);
        const std::string cpuInit = Between(cpuCommonC, "\ncpu_machine_init(", "\ncurrent_processor(");
        EXPECT_NE(cpuInit.find("CTR_EL0_L1Ip_PIPT"), std::string::npos);
        EXPECT_NE(pmapC.find("CTR_EL0_L1Ip_PIPT"), std::string::npos);

        // dcache_incoherent_io_flush64 skips non-cacheable WIMG pages.
        const std::string flushFn =
            Between(cachesC, "\ndcache_incoherent_io_flush64(\n", "\ndcache_incoherent_io_store64(");
        EXPECT_NE(flushFn.find("VM_WIMG_WCOMB"), std::string::npos);
        EXPECT_NE(flushFn.find("VM_WIMG_IO"), std::string::npos);
        EXPECT_NE(flushFn.find("VM_WIMG_RT"), std::string::npos);

        // IOMemoryDescriptor readBytes/writeBytes drop cppvFsnk.
        const std::string readBytes =
            Between(iomd, "IOMemoryDescriptor::readBytes\n", "IOMemoryDescriptor::writeBytes\n");
        const std::string writeBytes =
            Between(iomd, "IOMemoryDescriptor::writeBytes\n", "IOGeneralMemoryDescriptor::setPosition");
        EXPECT_EQ(readBytes.find("cppvFsnk"), std::string::npos);
        EXPECT_EQ(writeBytes.find("cppvFsnk"), std::string::npos);
        EXPECT_NE(writeBytes.find("defined(ARM64_BOARD_CONFIG_BCM2837)"), std::string::npos);

        // IODMACommand drops cppvFsnk on kWalkSyncIn (keeps it on kWalkSyncOut), drops it in transferSegment,
        // and stores fCopyMD on SyncOut.
        const std::string segOp = Between(iodma, "IODMACommand::segmentOp(", "IODMACommand::createCopyBuffer(");
        const std::string syncIn = Between(segOp, "if (kWalkSyncIn & op)", "} else {");
        const std::string syncOut = Between(segOp, "} else {", "address += chunk;");
        const std::string walkAll = Between(iodma, "IODMACommand::walkAll(", "\nIOReturn\nIODMACommand::");
        const std::string xfer = Between(iodma, "IODMACommand::transferSegment(", "IODMACommand::transfer(");
        EXPECT_EQ(syncIn.find("cppvFsnk"), std::string::npos);
        EXPECT_NE(syncOut.find("cppvFsnk"), std::string::npos);
        EXPECT_NE(walkAll.find("kIOMemoryIncoherentIOStore"), std::string::npos);
        EXPECT_EQ(xfer.find("cppvFsnk"), std::string::npos);

        // decmpfs skips incoherent flush on coherent Cortex-A57 UBC buffers.
        EXPECT_NE(decmpfs.find("!defined(ARM64_BOARD_CONFIG_BCM2837)"), std::string::npos);
    }

    // xnu-12377 batches non-UPL page lists in pmap_batch_set_cache_attributes.
    const std::string pmap12377 = SourceText("../xnu-12377.121.6/osfmk/arm/pmap/pmap.c");
    const std::string batchFn =
        Between(pmap12377, "\npmap_batch_set_cache_attributes(\n", "\npmap_flush_tlb_for_paddr_locked_batched_async(");
    EXPECT_NE(batchFn.find("pmap_update_cache_attributes_locked(pn, attr, false)"), std::string::npos);
    EXPECT_NE(batchFn.find("pmap_flush_tlb_for_paddr_locked_batched_async(paddr, &tlb_batch)"), std::string::npos);
    EXPECT_NE(batchFn.find("FlushPoC_DcacheRegion_nobarrier(phystokv(paddr), PAGE_SIZE)"), std::string::npos);
}

TEST(SwitchCacheHardeningSource, A64xSinglePassCacheAndVerifyGate)
{
    const std::string a64x = SourceText("../switch/translate/a64x_xnu.c");
    EXPECT_NE(a64x.find("#include <switch/a64x_cache.h>"), std::string::npos);
    EXPECT_NE(a64x.find("a64x_build_image("), std::string::npos);
    EXPECT_EQ(a64x.find("a64x_find_islands("), std::string::npos);
    EXPECT_NE(a64x.find("SWITCH_A64X_VERIFY_STUBS"), std::string::npos);
    EXPECT_NE(a64x.find("struct a64x_pager_ref"), std::string::npos);
    EXPECT_NE(a64x.find("vmkf_no_copy_on_read = 1"), std::string::npos);
    EXPECT_EQ(a64x.find("Z_NOFAIL"), std::string::npos);
}

TEST(SwitchCacheHardeningSource, IcacheLoopVersionContained)
{
    const std::string sleh27 = SourceText("../xnu-12377.121.6/osfmk/arm64/sleh.c");
    const std::string sleh17 = SourceText("../xnu-10063.141.1/osfmk/arm64/sleh.c");
    const std::string loopHdr = SourceText("../switch/include/switch/icache_loop.h");
    const std::string loop17 = SourceText("../switch/include/switch/icache_loop_21H461.h");
    const std::string loop27 = SourceText("../switch/include/switch/icache_loop_24B119.h");

    EXPECT_NE(sleh27.find("#include <switch/icache_loop.h>"), std::string::npos);
    EXPECT_NE(sleh17.find("#include <switch/icache_loop.h>"), std::string::npos);
    EXPECT_NE(sleh27.find("rt == SWITCH_ICACHE_LOOP_LINE_REG"), std::string::npos);
    EXPECT_NE(sleh17.find("rt == SWITCH_ICACHE_LOOP_LINE_REG"), std::string::npos);
    EXPECT_EQ(sleh27.find("rt == 9"), std::string::npos);
    EXPECT_EQ(sleh17.find("rt == 9"), std::string::npos);
    EXPECT_EQ(sleh27.find("0xd50b7529"), std::string::npos);
    EXPECT_EQ(sleh17.find("0xd50b7529"), std::string::npos);
    EXPECT_NE(loopHdr.find("icache_loop_21H461.h"), std::string::npos);
    EXPECT_NE(loopHdr.find("icache_loop_24B119.h"), std::string::npos);
    EXPECT_NE(loop17.find("0xd50b7529"), std::string::npos);
    EXPECT_NE(loop27.find("0xd50b7529"), std::string::npos);
    EXPECT_NE(loop27.find("0xf1000442"), std::string::npos);
    EXPECT_NE(loop27.find("0x54ffff01"), std::string::npos);
}

TEST(SwitchCacheHardeningSource, PretranslatedLocksAndPrefetchAtomics)
{
    const std::string pt = SourceText("../switch/vfs/pretranslated.c");
    EXPECT_NE(pt.find("struct switch_pt_cache_lock"), std::string::npos);
    EXPECT_NE(pt.find("aligned(64)"), std::string::npos);
    EXPECT_NE(pt.find("_Static_assert(sizeof(struct switch_pt_cache_lock) == 64"), std::string::npos);

    const std::string pace = SourceText("../switch/vm/prefetch_pace.h");
    const std::string pvm = SourceText("../switch/vm/prefetch_vm.c");
    const std::string psave = SourceText("../switch/vm/prefetch_save.c");

    EXPECT_EQ(pace.find("__ATOMIC_SEQ_CST"), std::string::npos);
    // One, once a boot: the fence between the user replay's re-arm and its read of the shutdown request.
    const size_t fence = pvm.find("__atomic_thread_fence(__ATOMIC_SEQ_CST);");
    ASSERT_NE(fence, std::string::npos);
    const size_t token = pvm.find("__ATOMIC_SEQ_CST");
    EXPECT_GT(token, fence);
    EXPECT_EQ(pvm.find("__ATOMIC_SEQ_CST", token + 1), std::string::npos);
    EXPECT_GT(fence, pvm.find("bool switch_vm_prefetch_begin_user("));
    EXPECT_LT(fence, pvm.find("void switch_vm_prefetch_end_replay(void)"));
    EXPECT_NE(pvm.find("switch_vm_prefetch_wait_save_delay("), std::string::npos);
    EXPECT_NE(psave.find("switch_vm_prefetch_wait_save_delay("), std::string::npos);
}

TEST(SwitchCacheHardeningSource, IOMemoryMapUnmapDoesNotRetainFreeingMemory)
{
    for (const char *path : {
             "../xnu-12377.121.6/iokit/Kernel/IOMemoryDescriptor.cpp",
             "../xnu-10063.141.1/iokit/Kernel/IOMemoryDescriptor.cpp",
         }) {
        SCOPED_TRACE(path);
        const std::string src = SourceText(path);
        const std::string unmap = Between(src, "IOMemoryMap::unmap( void )", "IOMemoryMap::taskDied( void )");
        ASSERT_FALSE(unmap.empty());
        EXPECT_EQ(unmap.find("OSSharedPtr<IOMemoryDescriptor>"), std::string::npos);
        EXPECT_EQ(unmap.find("memory = fMemory;"), std::string::npos);
        EXPECT_NE(unmap.find("memory = fMemory.get();"), std::string::npos);
        EXPECT_NE(unmap.find("memoryFlags = memory->getFlags();"), std::string::npos);
        EXPECT_NE(unmap.find("switchDoUnmapDetached(memoryFlags,"), std::string::npos);
    }
}

}  // namespace
