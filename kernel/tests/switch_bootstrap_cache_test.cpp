// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

#include "../../bazel/testing/source_text.h"
#include "../switch/include/switch/bootstrap_cache.h"
#include "../switch/include/switch/bootstrap_rules.h"

namespace {
#define SWITCH_BOOTSTRAP_ROOT "/private/var/Switch/bootstrap/TEST/root"
constexpr unsigned MAXPATHLEN = 1024;
constexpr int ZV_NAMEI = 0;

constexpr uint32_t ATTR_CMN_MODTIME = 0x00000400u;
constexpr uint32_t ATTR_CMN_OWNERID = 0x00008000u;
constexpr uint32_t ATTR_CMN_GRPID = 0x00010000u;
constexpr uint32_t ATTR_CMN_ACCESSMASK = 0x00020000u;
constexpr uint32_t ATTR_CMN_EXTENDED_SECURITY = 0x00400000u;
constexpr uint32_t ATTR_CMN_UUID = 0x00800000u;
constexpr uint32_t ATTR_CMN_GRPUUID = 0x01000000u;

struct attrlist {
    uint32_t commonattr;
};

struct mount {};

struct vnode {
    mount *mp = nullptr;
    uint32_t vid = 1;
    bool isdir = false;
    bool islnk = false;
    bool member = false;
    bool alias = false;
    const char *path = "";
};

using vnode_t = vnode *;
using mount_t = mount *;
using lck_spin_t = int;

struct switch_bootstrap_cache_shard {
    lck_spin_t lock;
    uint32_t mutate_gen;
};

mount data_mount, other_mount;
vnode root_node{&data_mount, 1, true, false, true, false, SWITCH_BOOTSTRAP_ROOT};
vnode_t switch_bootstrap_root = &root_node;
mount_t switch_bootstrap_data = &data_mount;
uint64_t switch_bootstrap_tree_gen = 1u;
struct switch_bootstrap_cache_slot switch_bootstrap_cache[SWITCH_BOOTSTRAP_CACHE_SIZE];
struct switch_bootstrap_cache_shard switch_bootstrap_cache_shards[SWITCH_BOOTSTRAP_CACHE_SHARDS];

int member_calls, alias_calls, zalloc_calls, getpath_calls;
std::function<void()> on_member_hook;

void lck_spin_lock(lck_spin_t *)
{}

void lck_spin_unlock(lck_spin_t *)
{}

bool vnode_isdir(vnode_t vp)
{
    return vp->isdir;
}

bool vnode_isreg(vnode_t vp)
{
    return !vp->isdir && !vp->islnk;
}

bool vnode_islnk(vnode_t vp)
{
    return vp->islnk;
}

uint32_t vnode_vid(vnode_t vp)
{
    return vp->vid;
}

bool switch_bootstrap_on_data(vnode_t vp)
{
    return vp && switch_bootstrap_root && vp->mp == switch_bootstrap_data;
}

bool switch_bootstrap_alias(vnode_t vp)
{
    ++alias_calls;
    return vp->alias;
}

bool switch_bootstrap_member(vnode_t vp, bool)
{
    ++member_calls;
    const bool result = vp->member;
    if (on_member_hook) {
        auto hook = on_member_hook;
        on_member_hook = nullptr;
        hook();
    }
    return result;
}

char *zalloc(int)
{
    ++zalloc_calls;
    return static_cast<char *>(std::malloc(MAXPATHLEN));
}

void zfree(int, void *p)
{
    std::free(p);
}

int vn_getpath(vnode_t vp, char *buf, int *len)
{
    ++getpath_calls;
    const size_t n = std::strlen(vp->path) + 1;
    if (n > static_cast<size_t>(*len))
        return -1;
    std::memcpy(buf, vp->path, n);
    *len = static_cast<int>(n);
    return 0;
}

#include "bootstrap_cache_impl.h"

class SwitchBootstrapCacheTest : public testing::Test {
protected:
    void SetUp() override
    {
        std::memset(switch_bootstrap_cache, 0, sizeof(switch_bootstrap_cache));
        std::memset(switch_bootstrap_cache_shards, 0, sizeof(switch_bootstrap_cache_shards));
        switch_bootstrap_tree_gen = 1u;
        switch_bootstrap_root = &root_node;
        switch_bootstrap_data = &data_mount;
        member_calls = alias_calls = zalloc_calls = getpath_calls = 0;
        on_member_hook = nullptr;
    }
};

TEST_F(SwitchBootstrapCacheTest, OrdinaryDataFileCachesNegativelyWithoutPathAllocation)
{
    vnode foreign{&other_mount, 9, true, false, true, false, "/System/Library/CoreServices"};
    EXPECT_EQ(switch_bootstrap_cached_state(&foreign, true), 0u);
    switch_bootstrap_note_vnode_change(&foreign);
    EXPECT_EQ(switch_bootstrap_tree_gen, 1u);
    EXPECT_EQ(member_calls, 0);
    EXPECT_EQ(zalloc_calls, 0);

    vnode ordinary{&data_mount, 10, false, false, false, false, "/private/var/mobile/Library/Caches/cache.db"};
    const uint8_t first = switch_bootstrap_cached_state(&ordinary, true);
    EXPECT_EQ(first, SWITCH_BS_CACHE_MEMBER_KNOWN | SWITCH_BS_CACHE_ALIAS_KNOWN | SWITCH_BS_CACHE_APP_KNOWN);
    EXPECT_EQ(member_calls, 1);
    EXPECT_EQ(alias_calls, 0);
    EXPECT_EQ(zalloc_calls, 0);
    EXPECT_EQ(getpath_calls, 0);

    for (int i = 0; i < 16; ++i) {
        EXPECT_EQ(switch_bootstrap_cached_state(&ordinary, false), first);
        EXPECT_EQ(switch_bootstrap_cached_state(&ordinary, true), first);
        EXPECT_FALSE(switch_bootstrap_image_cached(&ordinary));
    }
    EXPECT_EQ(member_calls, 1);
    EXPECT_EQ(zalloc_calls, 0);
}

TEST_F(SwitchBootstrapCacheTest, BootstrapAppResourceAndAliasStayCachedAcrossRepeatedReads)
{
    vnode asset{&data_mount, 20, false, false, true, false, SWITCH_BOOTSTRAP_ROOT "/Applications/Sileo.app/Assets.car"};
    const uint8_t state = switch_bootstrap_cached_state(&asset, true);
    EXPECT_TRUE(state & SWITCH_BS_CACHE_MEMBER);
    EXPECT_TRUE(state & SWITCH_BS_CACHE_APP);
    EXPECT_EQ(member_calls, 1);
    EXPECT_EQ(zalloc_calls, 1);

    for (int i = 0; i < 554; ++i) {
        const uint8_t cached = switch_bootstrap_cached_state(&asset, true);
        EXPECT_EQ(cached, state);
        EXPECT_TRUE(switch_bootstrap_image_cached(&asset));
    }
    EXPECT_EQ(member_calls, 1);
    EXPECT_EQ(zalloc_calls, 1);

    vnode alias{&data_mount, 21, false, true, false, true, "/private/var/jb"};
    const uint8_t alias_state = switch_bootstrap_cached_state(&alias, true);
    EXPECT_TRUE(alias_state & SWITCH_BS_CACHE_ALIAS);
    EXPECT_FALSE(alias_state & SWITCH_BS_CACHE_MEMBER);
    EXPECT_EQ(alias_calls, 1);
    EXPECT_EQ(member_calls, 1);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(switch_bootstrap_cached_state(&alias, true), alias_state);
    }
    EXPECT_EQ(alias_calls, 1);
    EXPECT_FALSE(switch_bootstrap_image_cached(&alias));
}

TEST_F(SwitchBootstrapCacheTest, VnodeRecycleAndMutationsInvalidateSafely)
{
    alignas(256) vnode file_a{&data_mount, 30, false, false, true, false, SWITCH_BOOTSTRAP_ROOT "/usr/lib/a.dylib"};
    alignas(256) vnode file_b{&data_mount, 31, false, false, true, false, SWITCH_BOOTSTRAP_ROOT "/usr/lib/b.dylib"};
    alignas(256) vnode dir{&data_mount, 32, true, false, true, false, SWITCH_BOOTSTRAP_ROOT "/usr/lib"};

    ASSERT_TRUE(switch_bootstrap_image_cached(&file_a));
    ASSERT_TRUE(switch_bootstrap_image_cached(&file_b));
    EXPECT_EQ(member_calls, 2);

    ++file_a.vid;
    file_a.member = false;
    EXPECT_FALSE(switch_bootstrap_image_cached(&file_a));
    EXPECT_EQ(member_calls, 3);
    EXPECT_TRUE(switch_bootstrap_image_cached(&file_b));
    EXPECT_EQ(member_calls, 3);

    file_a.member = true;
    switch_bootstrap_note_vnode_change(&file_a);
    EXPECT_TRUE(switch_bootstrap_image_cached(&file_a));
    EXPECT_EQ(member_calls, 4);
    EXPECT_TRUE(switch_bootstrap_image_cached(&file_b));
    EXPECT_EQ(member_calls, 4);

    attrlist mtime_only{ATTR_CMN_MODTIME};
    switch_bootstrap_note_setattrlist(&dir, &mtime_only);
    EXPECT_TRUE(switch_bootstrap_image_cached(&file_a));
    EXPECT_TRUE(switch_bootstrap_image_cached(&file_b));
    EXPECT_EQ(member_calls, 4);

    attrlist mode_change{ATTR_CMN_ACCESSMASK};
    file_b.member = false;
    switch_bootstrap_note_setattrlist(&dir, &mode_change);
    EXPECT_FALSE(switch_bootstrap_image_cached(&file_b));
    EXPECT_EQ(member_calls, 5);

    file_a.member = false;
    switch_bootstrap_note_rename(&file_a, nullptr);
    EXPECT_FALSE(switch_bootstrap_image_cached(&file_a));
    EXPECT_EQ(member_calls, 6);
}

TEST_F(SwitchBootstrapCacheTest, ConcurrentMutationDuringWalkNeverPoisonsCacheAndOddSeqMisses)
{
    vnode file{&data_mount, 40, false, false, true, false, SWITCH_BOOTSTRAP_ROOT "/usr/lib/tweak.dylib"};
    on_member_hook = [&]() {
        file.member = false;
        switch_bootstrap_note_vnode_change(&file);
    };
    const uint8_t stale_return = switch_bootstrap_cached_state(&file, false);
    EXPECT_TRUE(stale_return & SWITCH_BS_CACHE_MEMBER);
    EXPECT_EQ(member_calls, 1);

    const uint8_t next = switch_bootstrap_cached_state(&file, false);
    EXPECT_FALSE(next & SWITCH_BS_CACHE_MEMBER);
    EXPECT_EQ(member_calls, 2);

    const uint32_t idx = switch_bootstrap_cache_index(reinterpret_cast<uintptr_t>(&file));
    switch_bootstrap_cache[idx].seq |= 1u;
    uint8_t out = 0;
    EXPECT_FALSE(switch_bootstrap_cache_read(switch_bootstrap_cache, &switch_bootstrap_tree_gen,
                                             reinterpret_cast<uintptr_t>(&file), file.vid, &out));
    switch_bootstrap_cache[idx].seq &= ~1u;
    EXPECT_TRUE(switch_bootstrap_cache_read(switch_bootstrap_cache, &switch_bootstrap_tree_gen,
                                            reinterpret_cast<uintptr_t>(&file), file.vid, &out));
}

TEST(SwitchBootstrapCacheSource, BothKernelsWireInvalidationAndLazyExecve)
{
    for (const char *version : {"10063.141.1", "12377.121.6"}) {
        const std::string base = std::string("../xnu-") + version + "/security/";
        const auto vfs = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "mac_vfs.c"));
        EXPECT_TRUE(vfs.has("switch_bootstrap_note_rename(fvp,"));
        EXPECT_TRUE(vfs.has("switch_bootstrap_note_vnode_change(vp);"));
        EXPECT_TRUE(vfs.has("switch_bootstrap_note_setattrlist(vp, alist);"));
        EXPECT_TRUE(vfs.has("!mac_label_get(mac_cred_label(cred), *mpc->mpc_field_off) && "
                            "switch_bootstrap_tool_image(vp, offset);"));
        EXPECT_FALSE(vfs.has("const bool switch_sandbox_target = switch_bootstrap_tool_image(vp, offset);"));

        const auto file = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "mac_file.c"));
        EXPECT_TRUE(file.has("switch_bootstrap_image_cached(vp)"));
    }
}
}  // namespace
