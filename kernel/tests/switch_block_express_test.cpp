// SPDX-License-Identifier: GPL-2.0-only
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bazel/testing/source_text.h"
#include "switch/block_express.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

namespace {

struct FakeBuf {
    int64_t blkno = 0;
    int32_t bcount = 4096;
    uint32_t b_flags = SWITCH_B_READ;
    uint64_t ba_flags = 0;
    bool has_cpx = false;
    void *upl = nullptr;
    void *upl_pages = nullptr;
    uint32_t upl_offset = 0;
    uintptr_t datap = 0x100000;
    uint8_t tier = 0;
    int b_error = 0;
    int b_resid = 0;
    bool stamped = false;
    bool biodone_called = false;
    bool stamped_before_biodone = false;
    bool freed = false;
};

struct switch_block_express_probe probeOf(FakeBuf *bp)
{
    return {
        bp,      bp->blkno,     bp->bcount,     bp->b_flags, bp->ba_flags, bp->has_cpx,
        bp->upl, bp->upl_pages, bp->upl_offset, bp->datap,   bp->tier,
    };
}

bool translateBuf(const switch_block_express_config &cfg, uint32_t activeBlockSize, FakeBuf *bp,
                  switch_block_express_io *io)
{
    const auto probe = probeOf(bp);
    return switch_block_express_translate(&cfg, activeBlockSize, &probe, io);
}

bool dispatchBuf(switch_block_express_table *table, uint32_t dev, FakeBuf *bp, switch_block_express_stamp_fn stamp,
                 switch_block_express_wake_fn wake = nullptr, void *wakeArg = nullptr)
{
    const auto probe = probeOf(bp);
    return switch_block_express_table_dispatch(table, dev, &probe, stamp, nullptr, wake, wakeArg);
}

void fakeComplete(FakeBuf *bp, int error, uint32_t actual_bytes)
{
    const uint32_t bcount = bp->bcount > 0 ? static_cast<uint32_t>(bp->bcount) : 0u;
    if (error != 0) {
        bp->b_error = error;
        bp->b_flags |= SWITCH_B_ERROR;
    } else {
        bp->b_error = 0;
        bp->b_flags &= ~SWITCH_B_ERROR;
    }
    bp->b_resid = actual_bytes <= bcount ? static_cast<int>(bcount - actual_bytes) : static_cast<int>(bcount);
    bp->stamped_before_biodone = bp->stamped;
    bp->biodone_called = true;
}

void fakeStamp(void *bp_opaque, void *)
{
    auto *bp = static_cast<FakeBuf *>(bp_opaque);
    ASSERT_FALSE(bp->freed);
    bp->stamped = true;
}

struct CaptureDriver {
    bool accept = true;
    bool completeInline = false;
    int inlineError = 0;
    uint32_t inlineBytes = 0;
    std::vector<switch_block_express_io> seen;
};

bool captureFn(void *ctx, const switch_block_express_io *io)
{
    auto *drv = static_cast<CaptureDriver *>(ctx);
    drv->seen.push_back(*io);
    if (!drv->accept) {
        return false;
    }
    if (drv->completeInline) {
        auto *bp = static_cast<FakeBuf *>(io->bp);
        fakeComplete(bp, drv->inlineError, drv->inlineBytes);
        bp->freed = true;
    }
    return true;
}

switch_block_express_config defaultCfg(uint32_t dev, CaptureDriver *drv)
{
    switch_block_express_config cfg = {};
    cfg.dev = dev;
    cfg.block_size = 512;
    cfg.sector_size = 512;
    cfg.min_bytes = 4096;
    cfg.align_bytes = 4096;
    cfg.max_read_sectors = 8192;   // 4 MiB
    cfg.max_write_sectors = 8192;  // 4 MiB
    cfg.caps = SWITCH_EXPRESS_CAP_READ | SWITCH_EXPRESS_CAP_WRITE | SWITCH_EXPRESS_CAP_FUA |
               SWITCH_EXPRESS_CAP_PASSIVE | SWITCH_EXPRESS_CAP_UPL | SWITCH_EXPRESS_CAP_KMEM;
    cfg.part_start_sector = 2048;
    cfg.part_sectors = 1000000;
    cfg.fn = captureFn;
    cfg.ctx = drv;
    return cfg;
}

}  // namespace

TEST(SwitchBlockExpress, ConfigValidation)
{
    CaptureDriver drv;
    switch_block_express_config norm = {};
    switch_block_express_config base = defaultCfg(0x01000001u, &drv);
    EXPECT_TRUE(switch_block_express_normalize_config(&base, &norm));
    EXPECT_EQ(norm.align_bytes, 4096u);
    EXPECT_EQ(norm.min_bytes, 4096u);

    // Defaults align_bytes and min_bytes to 4096 when 0.
    base.align_bytes = 0;
    base.min_bytes = 0;
    EXPECT_TRUE(switch_block_express_normalize_config(&base, &norm));
    EXPECT_EQ(norm.align_bytes, 4096u);
    EXPECT_EQ(norm.min_bytes, 4096u);

    auto bad = defaultCfg(0x01000001u, &drv);
    bad.dev = SWITCH_EXPRESS_NODEV;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));

    bad = defaultCfg(0x01000001u, &drv);
    bad.fn = nullptr;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));

    bad = defaultCfg(0x01000001u, &drv);
    bad.sector_size = 256;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));

    bad = defaultCfg(0x01000001u, &drv);
    bad.sector_size = 4096;
    bad.block_size = 512;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));

    bad = defaultCfg(0x01000001u, &drv);
    bad.part_start_sector = std::numeric_limits<uint64_t>::max() - 10;
    bad.part_sectors = 100;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));

    bad = defaultCfg(0x01000001u, &drv);
    bad.caps = SWITCH_EXPRESS_CAP_READ | SWITCH_EXPRESS_CAP_UPL;
    bad.max_read_sectors = 0;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));

    bad = defaultCfg(0x01000001u, &drv);
    bad.caps = SWITCH_EXPRESS_CAP_WRITE | SWITCH_EXPRESS_CAP_UPL;
    bad.max_write_sectors = 0;
    EXPECT_FALSE(switch_block_express_normalize_config(&bad, &norm));
}

TEST(SwitchBlockExpress, EligibilityAndFlagFiltering)
{
    CaptureDriver drv;
    const auto baseCfg = defaultCfg(0x01000001u, &drv);
    switch_block_express_config cfg = {};
    ASSERT_TRUE(switch_block_express_normalize_config(&baseCfg, &cfg));
    int fakeUpl = 1;
    int fakePages = 2;

    // Aligned 4 KiB UPL read succeeds with translated LBA and attributes.
    FakeBuf bp;
    bp.blkno = 16;  // 8 KiB = 16 sectors (4 KiB aligned)
    bp.bcount = 16384;
    bp.b_flags = SWITCH_B_READ | SWITCH_B_PAGEIO | SWITCH_B_IOSTREAMING | SWITCH_B_PASSIVE;
    bp.upl = &fakeUpl;
    bp.upl_pages = &fakePages;
    bp.upl_offset = 4096;
    bp.tier = 2;

    switch_block_express_io io = {};
    ASSERT_TRUE(translateBuf(cfg, 512, &bp, &io));
    EXPECT_EQ(io.bp, &bp);
    EXPECT_EQ(io.lba, 2048u + 16u);
    EXPECT_EQ(io.sectors, 32u);
    EXPECT_EQ(io.bytes, 16384u);
    EXPECT_EQ(io.upl, &fakeUpl);
    EXPECT_EQ(io.upl_pages, &fakePages);
    EXPECT_EQ(io.upl_offset, 4096u);
    EXPECT_EQ(io.datap, 0u);
    EXPECT_EQ(io.tier, 2u);
    EXPECT_EQ(io.flags,
              SWITCH_EXPRESS_IO_UPL | SWITCH_EXPRESS_IO_PAGEIO | SWITCH_EXPRESS_IO_STREAM | SWITCH_EXPRESS_IO_PASSIVE);

    // Contiguous wired kernel metadata write with FUA succeeds.
    FakeBuf meta;
    meta.blkno = 8;
    meta.bcount = 4096;
    meta.b_flags = SWITCH_B_META | SWITCH_B_FUA;
    meta.datap = 0xfffffe0010004000ULL;
    meta.tier = 1;
    ASSERT_TRUE(translateBuf(cfg, 512, &meta, &io));
    EXPECT_EQ(io.lba, 2048u + 8u);
    EXPECT_EQ(io.sectors, 8u);
    EXPECT_EQ(io.datap, meta.datap);
    EXPECT_EQ(io.upl, nullptr);
    EXPECT_EQ(io.flags, SWITCH_EXPRESS_IO_WRITE | SWITCH_EXPRESS_IO_FUA | SWITCH_EXPRESS_IO_META);

    // Rejects forbidden flags, content-protection crypto context, user-space B_PHYS without UPL, and unaligned inputs.
    for (uint32_t badFlag : {SWITCH_B_RAW, SWITCH_B_ENCRYPTED_IO, SWITCH_B_DONE, SWITCH_B_INVAL, SWITCH_B_ERROR}) {
        FakeBuf f = bp;
        f.b_flags |= badFlag;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io)) << badFlag;
    }

    {
        FakeBuf f = bp;
        f.ba_flags |= SWITCH_BA_RAW_ENCRYPTED_IO;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
    }
    {
        FakeBuf f = bp;
        f.has_cpx = true;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
    }
    {
        // User-space physio (B_PHYS with no UPL) must fall back.
        FakeBuf f = meta;
        f.b_flags = SWITCH_B_READ | SWITCH_B_PHYS;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
    }
    {
        // Direct I/O UPL (B_PHYS with UPL) is allowed because pages are wired in the UPL.
        FakeBuf f = bp;
        f.b_flags |= SWITCH_B_PHYS;
        EXPECT_TRUE(translateBuf(cfg, 512, &f, &io));
    }
    {
        // Unaligned UPL offset, datap, bcount, or sub-4K blkno must fall back.
        FakeBuf f = bp;
        f.upl_offset = 512;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
        f = meta;
        f.datap = 0xfffffe0010004200ULL;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
        f = bp;
        f.bcount = 512;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
        f = bp;
        f.bcount = 6144;
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
        f = bp;
        f.blkno = 1;  // 512-byte offset, not 4 KiB aligned
        EXPECT_FALSE(translateBuf(cfg, 512, &f, &io));
    }
    {
        // Missing FUA or WRITE capability rejects FUA / write requests.
        switch_block_express_config ro = cfg;
        ro.caps &= ~(SWITCH_EXPRESS_CAP_WRITE | SWITCH_EXPRESS_CAP_FUA);
        EXPECT_FALSE(translateBuf(ro, 512, &meta, &io));

        switch_block_express_config noFua = cfg;
        noFua.caps &= ~SWITCH_EXPRESS_CAP_FUA;
        EXPECT_FALSE(translateBuf(noFua, 512, &meta, &io));
    }
}

TEST(SwitchBlockExpress, PartitionBoundsOverflowAndBlocksizeScaling)
{
    CaptureDriver drv;
    const auto baseCfg = defaultCfg(0x01000001u, &drv);
    switch_block_express_config cfg = {};
    ASSERT_TRUE(switch_block_express_normalize_config(&baseCfg, &cfg));
    int fakeUpl = 1, fakePages = 2;

    FakeBuf bp;
    bp.b_flags = SWITCH_B_READ;
    bp.upl = &fakeUpl;
    bp.upl_pages = &fakePages;
    bp.bcount = 4096;

    switch_block_express_io io = {};

    // Exact last 4 KiB block of partition (part_sectors = 1,000,000 -> last 8 sectors start at 999,992).
    bp.blkno = 999992;
    ASSERT_TRUE(translateBuf(cfg, 512, &bp, &io));
    EXPECT_EQ(io.lba, 2048u + 999992u);
    EXPECT_EQ(io.sectors, 8u);

    // Past end of partition by 1 sector (8-sector aligned start 1,000,000) or negative blkno -> reject.
    bp.blkno = 1000000;
    EXPECT_FALSE(translateBuf(cfg, 512, &bp, &io));
    bp.blkno = -8;
    EXPECT_FALSE(translateBuf(cfg, 512, &bp, &io));

    // Exceeds max_read_sectors -> reject.
    bp.blkno = 0;
    bp.bcount = static_cast<int32_t>((cfg.max_read_sectors + 8u) * 512u);
    EXPECT_FALSE(translateBuf(cfg, 512, &bp, &io));

    // DKIOCSETBLOCKSIZE(4096) scales blkno by 8x (4096 / 512).
    bp.bcount = 4096;
    bp.blkno = 100;
    ASSERT_TRUE(translateBuf(cfg, 4096, &bp, &io));
    EXPECT_EQ(io.lba, 2048u + 800u);

    // Multiplication overflow on huge blkno under 4096 block size -> reject cleanly.
    bp.blkno = static_cast<int64_t>(std::numeric_limits<uint64_t>::max() / 4u);
    EXPECT_FALSE(translateBuf(cfg, 4096, &bp, &io));

    // Invalid active_block_size (0 after incompatible DKIOCSETBLOCKSIZE) -> reject cleanly.
    bp.blkno = 0;
    EXPECT_FALSE(translateBuf(cfg, 0, &bp, &io));
}

TEST(SwitchBlockExpress, RoutingBlocksizeResetBootArgDisableAndInlineCompletion)
{
    switch_block_express_table table;
    switch_block_express_table_init(&table, false);

    CaptureDriver rootDrv;
    CaptureDriver cryptexDrv;
    cryptexDrv.completeInline = true;
    cryptexDrv.inlineError = 0;
    cryptexDrv.inlineBytes = 4096;

    const uint32_t rootDev = 0x0e000000u;
    const uint32_t cryptexDev = 0x0e000008u;

    auto rootCfg = defaultCfg(rootDev, &rootDrv);
    auto cryptexCfg = defaultCfg(cryptexDev, &cryptexDrv);
    cryptexCfg.sector_size = 4096;
    cryptexCfg.block_size = 4096;
    cryptexCfg.part_start_sector = 5;  // GPT partition starting at 20 KiB inside cryptex image
    cryptexCfg.part_sectors = 100000;
    cryptexCfg.caps =
        SWITCH_EXPRESS_CAP_READ | SWITCH_EXPRESS_CAP_PASSIVE | SWITCH_EXPRESS_CAP_UPL | SWITCH_EXPRESS_CAP_KMEM;
    cryptexCfg.max_read_sectors = 256;
    cryptexCfg.max_write_sectors = 0;

    ASSERT_TRUE(switch_block_express_table_register_locked(&table, &rootCfg));
    // Duplicate registration of the same dev_t fails cleanly.
    EXPECT_FALSE(switch_block_express_table_register_locked(&table, &rootCfg));
    ASSERT_TRUE(switch_block_express_table_register_locked(&table, &cryptexCfg));

    // Unregistered device falls back cleanly.
    FakeBuf other;
    other.blkno = 0;
    EXPECT_FALSE(dispatchBuf(&table, 0x0e0000ffu, &other, fakeStamp));
    EXPECT_FALSE(other.stamped);

    // DKIOCSETBLOCKSIZE(4096) on rootDev scales LBA, and close resets it back to 512.
    switch_block_express_table_set_blocksize_locked(&table, rootDev, 4096);
    FakeBuf r1;
    r1.blkno = 10;
    ASSERT_TRUE(dispatchBuf(&table, rootDev, &r1, fakeStamp));
    ASSERT_EQ(rootDrv.seen.size(), 1u);
    EXPECT_EQ(rootDrv.seen.back().lba, 2048u + 80u);
    EXPECT_TRUE(r1.stamped);

    switch_block_express_table_reset_blocksize_locked(&table, rootDev);
    FakeBuf r2;
    r2.blkno = 80;
    ASSERT_TRUE(dispatchBuf(&table, rootDev, &r2, fakeStamp));
    EXPECT_EQ(rootDrv.seen.back().lba, 2048u + 80u);

    // Driver decline returns false so spec_strategy falls back to d_strategy.
    rootDrv.accept = false;
    FakeBuf r3;
    r3.blkno = 0;
    EXPECT_FALSE(dispatchBuf(&table, rootDev, &r3, fakeStamp));
    rootDrv.accept = true;

    // Inline completion stamps b_timestamp_tv BEFORE calling driver/biodone so bp freeing is UAF-free.
    FakeBuf c1;
    c1.blkno = 12;
    ASSERT_TRUE(dispatchBuf(&table, cryptexDev, &c1, fakeStamp));
    EXPECT_EQ(cryptexDrv.seen.back().lba, 5u + 12u);
    EXPECT_TRUE(c1.biodone_called);
    EXPECT_TRUE(c1.stamped_before_biodone);
    EXPECT_EQ(c1.b_resid, 0);
    EXPECT_EQ(c1.b_error, 0);

    // Write to read-only cryptex falls back cleanly.
    FakeBuf cWrite;
    cWrite.blkno = 12;
    cWrite.b_flags = 0;  // B_WRITE
    EXPECT_FALSE(dispatchBuf(&table, cryptexDev, &cWrite, fakeStamp));

    // Short read & error completion contract.
    FakeBuf errBuf;
    errBuf.bcount = 8192;
    fakeComplete(&errBuf, 5 /* EIO */, 4096);
    EXPECT_EQ(errBuf.b_error, 5);
    EXPECT_NE(errBuf.b_flags & SWITCH_B_ERROR, 0u);
    EXPECT_EQ(errBuf.b_resid, 4096);

    // Boot-arg disabled table routes everything to fallback.
    switch_block_express_table disabledTable;
    switch_block_express_table_init(&disabledTable, true);
    ASSERT_TRUE(switch_block_express_table_register_locked(&disabledTable, &rootCfg));
    FakeBuf dBuf;
    EXPECT_FALSE(dispatchBuf(&disabledTable, rootDev, &dBuf, fakeStamp));
}

TEST(SwitchBlockExpress, UnregisterQuiescesInFlightDispatch)
{
    switch_block_express_table table;
    switch_block_express_table_init(&table, false);

    struct SyncState {
        std::mutex mu;
        std::condition_variable cv;
        void *blockedBp = nullptr;
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        std::atomic<bool> unregDone{false};
    } sync;

    auto blockingFn = [](void *ctx, const switch_block_express_io *io) -> bool {
        auto *s = static_cast<SyncState *>(ctx);
        if (io->bp != s->blockedBp) {
            return true;
        }
        s->entered.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lk(s->mu);
        s->cv.wait(lk, [&] {
            return s->release.load(std::memory_order_acquire);
        });
        return true;
    };

    auto wakeFn = [](switch_block_express_slot *, void *arg) {
        auto *s = static_cast<SyncState *>(arg);
        std::lock_guard<std::mutex> lk(s->mu);
        s->cv.notify_all();
    };
    auto waitFn = [](switch_block_express_slot *slot, void *arg) {
        auto *s = static_cast<SyncState *>(arg);
        std::unique_lock<std::mutex> lk(s->mu);
        s->cv.wait(lk, [&] {
            return (__atomic_load_n(&slot->active, __ATOMIC_ACQUIRE) & ~SWITCH_EXPRESS_SLOT_STOPPING) == 0u;
        });
    };

    switch_block_express_config cfg = {};
    cfg.dev = 0x0e000001u;
    cfg.block_size = 512;
    cfg.sector_size = 512;
    cfg.max_read_sectors = 1024;
    cfg.caps = SWITCH_EXPRESS_CAP_READ | SWITCH_EXPRESS_CAP_KMEM;
    cfg.part_start_sector = 0;
    cfg.part_sectors = 4096;
    cfg.fn = blockingFn;
    cfg.ctx = &sync;
    ASSERT_TRUE(switch_block_express_table_register_locked(&table, &cfg));

    FakeBuf bp;
    sync.blockedBp = &bp;
    std::thread reader([&] {
        EXPECT_TRUE(dispatchBuf(&table, cfg.dev, &bp, fakeStamp, wakeFn, &sync));
    });

    while (!sync.entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::thread unreg([&] {
        EXPECT_TRUE(switch_block_express_table_unregister_locked(&table, cfg.dev, waitFn, &sync));
        sync.unregDone.store(true, std::memory_order_release);
    });

    while (__atomic_load_n(&table.slots[0].state, __ATOMIC_ACQUIRE) != (uint32_t)SWITCH_EXPRESS_SLOT_DRAINING) {
        std::this_thread::yield();
    }
    // While reader is inside fn, unregister must stay blocked and new dispatches must fall back.
    FakeBuf bp2;
    EXPECT_FALSE(dispatchBuf(&table, cfg.dev, &bp2, fakeStamp, wakeFn, &sync));
    EXPECT_FALSE(sync.unregDone.load(std::memory_order_acquire));

    {
        std::lock_guard<std::mutex> lk(sync.mu);
        sync.release.store(true, std::memory_order_release);
    }
    sync.cv.notify_all();
    reader.join();
    unreg.join();
    EXPECT_TRUE(sync.unregDone.load(std::memory_order_acquire));
    EXPECT_EQ(table.live_count, 0u);
}

TEST(SwitchBlockExpress, BothXnuTreesWireSpecStrategyIoctlCloseAndCryptexHooks)
{
    for (const char *tree : {"../xnu-10063.141.1", "../xnu-12377.121.6"}) {
        SCOPED_TRACE(tree);
        const std::string spec = SourceText(std::string(tree) + "/bsd/miscfs/specfs/spec_vnops.c");
        EXPECT_THAT(spec, HasSubstr("#include <switch/block_express.h>"));

        const CodeText strategy = Block(spec, "spec_strategy(struct vnop_strategy_args *ap)");
        EXPECT_TRUE(strategy.has("if (switch_block_express_strategy((uint32_t)bdev, bp)) { return 0; }"));
        EXPECT_TRUE(
            strategy.before("switch_block_express_strategy((uint32_t)bdev, bp)", "bdevsw[major(bdev)].d_strategy"));

        const CodeText ioctl = Block(spec, "spec_ioctl(struct vnop_ioctl_args *ap)");
        EXPECT_TRUE(ioctl.has("switch_block_express_set_blocksize((uint32_t)dev,"));

        const std::string closeSig = std::string(tree).find("12377") != std::string::npos
                                         ? "spec_close_internal("
                                         : "spec_close(struct vnop_close_args *ap)";
        const CodeText closeFn = Block(spec, closeSig.c_str());
        EXPECT_TRUE(closeFn.has("switch_block_express_reset_blocksize((uint32_t)dev);"));

        const std::string kpi = SourceText(std::string(tree) + "/bsd/vfs/kpi_vfs.c");
        EXPECT_THAT(kpi, HasSubstr("switch_vfs_verify_skipped(void)"));

        const std::string pager = SourceText(std::string(tree) + "/bsd/vm/vnode_pager.c");
        const CodeText reprio = Block(pager, "vnode_pager_issue_reprioritize_io(");
        EXPECT_TRUE(reprio.before("switch_cryptex_reprioritize(", "VNOP_IOCTL(devvp, DKIOCSETTIER"));

        const std::string subr = SourceText(std::string(tree) + "/bsd/vfs/vfs_subr.c");
        EXPECT_THAT(subr, HasSubstr("switch_cryptex_is_direct_dev(vnode_specrdev(devvp))"));
    }

    const std::string impl = SourceText("../switch/vfs/block_express.c");
    EXPECT_THAT(impl, HasSubstr("switch-no-block-express"));
    EXPECT_THAT(impl, HasSubstr("upl_get_internal_vectorupl"));
    EXPECT_THAT(impl, HasSubstr("upl_device_page"));
    EXPECT_THAT(impl, HasSubstr("buf_biodone(bp);"));
    EXPECT_THAT(impl, HasSubstr("#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO"));
    for (const char *log : {"IOLog", "os_log", "kprintf", "printf"}) {
        EXPECT_THAT(impl, Not(HasSubstr(log)));
    }
}
