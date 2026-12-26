// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ephemeral_scratch_model.h"
#include "switch/ephemeral_scratch.h"

namespace {

struct TrackingAlloc {
    size_t live_bytes = 0;
    size_t live_allocs = 0;

    static void *Alloc(void *ctx, size_t size)
    {
        auto *self = static_cast<TrackingAlloc *>(ctx);
        void *p = std::malloc(size);
        if (p != nullptr) {
            self->live_bytes += size;
            ++self->live_allocs;
        }
        return p;
    }

    static void Free(void *ctx, void *ptr, size_t size)
    {
        auto *self = static_cast<TrackingAlloc *>(ctx);
        std::free(ptr);
        self->live_bytes -= size;
        --self->live_allocs;
    }

    struct switch_tmpfs_alloc Ops()
    {
        struct switch_tmpfs_alloc ops = {this, &TrackingAlloc::Alloc, &TrackingAlloc::Free};
        return ops;
    }
};

TEST(SwitchEphemeralScratchTest, BootArgAndQuotaClampPolicy)
{
    EXPECT_FALSE(switch_ephemeral_should_mount(0u, 0u));
    EXPECT_TRUE(switch_ephemeral_should_mount(1u, 0u));
    EXPECT_FALSE(switch_ephemeral_should_mount(1u, 1u));
    EXPECT_FALSE(switch_ephemeral_should_mount(0u, 1u));

    const uint64_t mib = 1024ULL * 1024ULL;
    EXPECT_EQ(switch_ephemeral_clamp_bytes(0u, false, SWITCH_EPHEMERAL_DEFAULT_MB, SWITCH_EPHEMERAL_MIN_MB,
                                           SWITCH_EPHEMERAL_MAX_MB),
              32ULL * mib);
    EXPECT_EQ(switch_ephemeral_clamp_bytes(1u, true, SWITCH_EPHEMERAL_DEFAULT_MB, SWITCH_EPHEMERAL_MIN_MB,
                                           SWITCH_EPHEMERAL_MAX_MB),
              4ULL * mib);
    EXPECT_EQ(switch_ephemeral_clamp_bytes(16u, true, SWITCH_EPHEMERAL_DEFAULT_MB, SWITCH_EPHEMERAL_MIN_MB,
                                           SWITCH_EPHEMERAL_MAX_MB),
              16ULL * mib);
    EXPECT_EQ(switch_ephemeral_clamp_bytes(256u, true, SWITCH_EPHEMERAL_DEFAULT_MB, SWITCH_EPHEMERAL_MIN_MB,
                                           SWITCH_EPHEMERAL_MAX_MB),
              64ULL * mib);
}

TEST(SwitchEphemeralScratchTest, RootModeAndFileIoSparseTruncateUnlink)
{
    TrackingAlloc tracker;
    struct switch_tmpfs_vol vol;
    ASSERT_EQ(switch_tmpfs_vol_init(&vol, tracker.Ops(), 1024 * 1024, 256, SWITCH_EPHEMERAL_ROOT_MODE, 100, 0), 0);
    EXPECT_EQ(vol.root->mode, 01777u);
    EXPECT_EQ(vol.root->uid, 0u);
    EXPECT_EQ(vol.root->gid, 0u);
    EXPECT_EQ(vol.used_bytes, tracker.live_bytes);

    struct switch_tmpfs_node *file = nullptr;
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "scratch.dat", 11, SWITCH_TMPFS_REG, 0644, 501, 501, nullptr, 101, 0,
                                  &file),
              0);
    ASSERT_NE(file, nullptr);
    EXPECT_EQ(switch_tmpfs_lookup(vol.root, "scratch.dat", 11), file);
    EXPECT_EQ(switch_tmpfs_lookup(vol.root, ".", 1), vol.root);
    EXPECT_EQ(switch_tmpfs_lookup(vol.root, "..", 2), vol.root);

    // Write past a 12 KiB sparse hole.
    const std::string payload = "ephemeral-ram-payload";
    size_t written = 0;
    ASSERT_EQ(switch_tmpfs_write(&vol, file, 12288, reinterpret_cast<const uint8_t *>(payload.data()), payload.size(),
                                 102, 0, &written),
              0);
    EXPECT_EQ(written, payload.size());
    EXPECT_EQ(file->size, 12288u + payload.size());
    EXPECT_EQ(file->alloc_blocks, 1u);  // Sparse leading blocks stay unallocated.
    EXPECT_EQ(vol.used_bytes, tracker.live_bytes);

    // Read hole + payload.
    std::vector<uint8_t> rbuf(12288 + payload.size(), 0xAA);
    size_t got = 0;
    ASSERT_EQ(switch_tmpfs_read(file, 0, rbuf.data(), rbuf.size(), &got), 0);
    EXPECT_EQ(got, rbuf.size());
    for (size_t i = 0; i < 12288; ++i) {
        ASSERT_EQ(rbuf[i], 0u);
    }
    EXPECT_EQ(std::memcmp(rbuf.data() + 12288, payload.data(), payload.size()), 0);

    // Truncate back to 0 releases backing pages immediately.
    ASSERT_EQ(switch_tmpfs_truncate(&vol, file, 0, 103, 0), 0);
    EXPECT_EQ(file->size, 0u);
    EXPECT_EQ(file->alloc_blocks, 0u);
    EXPECT_EQ(vol.used_bytes, tracker.live_bytes);

    ASSERT_EQ(switch_tmpfs_unlink(&vol, vol.root, "scratch.dat", 11, false, 104, 0, nullptr), 0);
    EXPECT_EQ(switch_tmpfs_lookup(vol.root, "scratch.dat", 11), nullptr);
    EXPECT_EQ(vol.node_count, 1u);

    switch_tmpfs_vol_destroy(&vol);
    EXPECT_EQ(vol.used_bytes, 0u);
    EXPECT_EQ(tracker.live_bytes, 0u);
    EXPECT_EQ(tracker.live_allocs, 0u);
}

TEST(SwitchEphemeralScratchTest, EnforcesHardByteCapAndReclaimsOnUnlink)
{
    TrackingAlloc tracker;
    struct switch_tmpfs_vol vol;
    // Tight 32 KiB cap to exercise ENOSPC and immediate reclamation.
    ASSERT_EQ(switch_tmpfs_vol_init(&vol, tracker.Ops(), 32768, 64, 01777, 1, 0), 0);

    struct switch_tmpfs_node *f = nullptr;
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "big", 3, SWITCH_TMPFS_REG, 0600, 0, 0, nullptr, 2, 0, &f), 0);

    std::vector<uint8_t> block(4096, 0x5A);
    int last_err = 0;
    uint64_t off = 0;
    for (int i = 0; i < 16; ++i) {
        size_t w = 0;
        last_err = switch_tmpfs_write(&vol, f, off, block.data(), block.size(), 3, 0, &w);
        if (last_err != 0) {
            break;
        }
        off += w;
    }
    EXPECT_EQ(last_err, ENOSPC);
    EXPECT_LE(vol.used_bytes, vol.max_bytes);
    EXPECT_EQ(vol.used_bytes, tracker.live_bytes);

    // Unlinking while held open (refcount=1) keeps data accessible until last ref releases.
    switch_tmpfs_node_retain(f);
    ASSERT_EQ(switch_tmpfs_unlink(&vol, vol.root, "big", 3, false, 4, 0, nullptr), 0);
    EXPECT_EQ(f->nlink, 0u);
    EXPECT_GT(vol.used_bytes, 4096u);

    switch_tmpfs_node_release(&vol, f);
    EXPECT_LT(vol.used_bytes, 4096u);
    EXPECT_EQ(vol.node_count, 1u);

    // Reclaimed budget allows creating and writing a new file cleanly; oversized single write caps cleanly.
    struct switch_tmpfs_node *f2 = nullptr;
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "fresh", 5, SWITCH_TMPFS_REG, 0600, 0, 0, nullptr, 5, 0, &f2), 0);
    size_t w2 = 0;
    ASSERT_EQ(switch_tmpfs_write(&vol, f2, 0, block.data(), block.size(), 6, 0, &w2), 0);
    EXPECT_EQ(w2, block.size());

    std::vector<uint8_t> oversized(28672, 0x33);
    size_t w3 = 0;
    EXPECT_EQ(switch_tmpfs_write(&vol, f2, block.size(), oversized.data(), oversized.size(), 7, 0, &w3), ENOSPC);
    EXPECT_GT(w3, 0u);
    EXPECT_LT(w3, oversized.size());
    EXPECT_LE(vol.used_bytes, vol.max_bytes);
    EXPECT_EQ(vol.used_bytes, tracker.live_bytes);

    switch_tmpfs_vol_destroy(&vol);
    EXPECT_EQ(tracker.live_bytes, 0u);
    EXPECT_EQ(tracker.live_allocs, 0u);
}

TEST(SwitchEphemeralScratchTest, DirectoriesRenameCyclesLinksSymlinksSocketsFifosAndXattrs)
{
    TrackingAlloc tracker;
    struct switch_tmpfs_vol vol;
    ASSERT_EQ(switch_tmpfs_vol_init(&vol, tracker.Ops(), 256 * 1024, 128, 01777, 10, 0), 0);

    struct switch_tmpfs_node *d1 = nullptr;
    struct switch_tmpfs_node *d2 = nullptr;
    struct switch_tmpfs_node *sub = nullptr;
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "d1", 2, SWITCH_TMPFS_DIR, 0755, 0, 0, nullptr, 11, 0, &d1), 0);
    ASSERT_EQ(switch_tmpfs_create(&vol, d1, "sub", 3, SWITCH_TMPFS_DIR, 0755, 0, 0, nullptr, 12, 0, &sub), 0);
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "d2", 2, SWITCH_TMPFS_DIR, 0755, 0, 0, nullptr, 13, 0, &d2), 0);

    // Non-empty rmdir rejected; moving directory into its own descendant rejected.
    EXPECT_EQ(switch_tmpfs_unlink(&vol, vol.root, "d1", 2, true, 14, 0, nullptr), ENOTEMPTY);
    EXPECT_EQ(switch_tmpfs_rename(&vol, vol.root, "d1", 2, sub, "cycle", 5, 15, 0, nullptr), EINVAL);

    // Cross-directory file rename & hardlink.
    struct switch_tmpfs_node *f = nullptr;
    ASSERT_EQ(switch_tmpfs_create(&vol, d1, "a", 1, SWITCH_TMPFS_REG, 0644, 0, 0, nullptr, 16, 0, &f), 0);
    ASSERT_EQ(switch_tmpfs_link(&vol, d2, "a_link", 6, f, 17, 0), 0);
    EXPECT_EQ(f->nlink, 2u);
    ASSERT_EQ(switch_tmpfs_rename(&vol, d1, "a", 1, d2, "b", 1, 18, 0, nullptr), 0);
    EXPECT_EQ(switch_tmpfs_lookup(d1, "a", 1), nullptr);
    EXPECT_EQ(switch_tmpfs_lookup(d2, "b", 1), f);

    // Symlink, Unix socket, and FIFO creation.
    struct switch_tmpfs_node *lnk = nullptr;
    struct switch_tmpfs_node *sock = nullptr;
    struct switch_tmpfs_node *fifo = nullptr;
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "sym", 3, SWITCH_TMPFS_LNK, 0777, 0, 0, "/tmp/target", 19, 0, &lnk),
              0);
    EXPECT_STREQ(lnk->symlink, "/tmp/target");
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "ipc.sock", 8, SWITCH_TMPFS_SOCK, 0666, 0, 0, nullptr, 20, 0, &sock),
              0);
    ASSERT_EQ(switch_tmpfs_create(&vol, vol.root, "pipe", 4, SWITCH_TMPFS_FIFO, 0666, 0, 0, nullptr, 21, 0, &fifo), 0);
    EXPECT_EQ(sock->type, SWITCH_TMPFS_SOCK);
    EXPECT_EQ(fifo->type, SWITCH_TMPFS_FIFO);

    // Extended attributes round-trip + XATTR_CREATE / XATTR_REPLACE semantics.
    const uint8_t xv1[] = {1, 2, 3, 4};
    const uint8_t xv2[] = {9, 8};
    ASSERT_EQ(switch_tmpfs_xattr_set(&vol, f, "com.apple.quarantine", xv1, sizeof(xv1), true, false), 0);
    EXPECT_EQ(switch_tmpfs_xattr_set(&vol, f, "com.apple.quarantine", xv2, sizeof(xv2), true, false), EEXIST);
    ASSERT_EQ(switch_tmpfs_xattr_set(&vol, f, "com.apple.quarantine", xv2, sizeof(xv2), false, true), 0);
    EXPECT_EQ(switch_tmpfs_xattr_set(&vol, f, "missing", xv2, sizeof(xv2), false, true), ENOATTR);

    uint8_t xbuf[16] = {};
    size_t xlen = 0;
    ASSERT_EQ(switch_tmpfs_xattr_get(f, "com.apple.quarantine", xbuf, sizeof(xbuf), &xlen), 0);
    ASSERT_EQ(xlen, sizeof(xv2));
    EXPECT_EQ(std::memcmp(xbuf, xv2, sizeof(xv2)), 0);

    char lbuf[64] = {};
    size_t llen = 0;
    ASSERT_EQ(switch_tmpfs_xattr_list(f, lbuf, sizeof(lbuf), &llen), 0);
    EXPECT_EQ(llen, std::strlen("com.apple.quarantine") + 1u);
    EXPECT_STREQ(lbuf, "com.apple.quarantine");

    ASSERT_EQ(switch_tmpfs_xattr_remove(&vol, f, "com.apple.quarantine"), 0);
    EXPECT_EQ(switch_tmpfs_xattr_get(f, "com.apple.quarantine", xbuf, sizeof(xbuf), &xlen), ENOATTR);

    EXPECT_EQ(vol.used_bytes, tracker.live_bytes);
    switch_tmpfs_vol_destroy(&vol);
    EXPECT_EQ(tracker.live_bytes, 0u);
    EXPECT_EQ(tracker.live_allocs, 0u);
}

}  // namespace
