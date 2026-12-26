// SPDX-License-Identifier: GPL-2.0-only
#include <array>
#include <cstring>
#include <memory>
#include <string>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "bazel/testing/source_text.h"
#include "switch/a64x_aot.h"

namespace {

using ::testing::HasSubstr;

std::array<uint8_t, A64X_AOT_CDHASH_LEN> MakeCdhash(uint32_t id)
{
    std::array<uint8_t, A64X_AOT_CDHASH_LEN> out = {};
    for (size_t i = 0; i < out.size(); i++) {
        out[i] = static_cast<uint8_t>((id * 31u + i * 17u) ^ (id >> 8));
    }
    out[0] = static_cast<uint8_t>(id & 0xFFu);
    out[1] = static_cast<uint8_t>((id >> 8) & 0xFFu);
    return out;
}

TEST(XnuA64xAot, RegisterLookupUnregisterAndValidation)
{
    auto st = std::make_unique<struct a64x_aot_state>();
    auto h1 = MakeCdhash(1);

    EXPECT_FALSE(a64x_aot_state_register(st.get(), h1.data(), 0, 4096, 10, 0));
    EXPECT_FALSE(a64x_aot_state_register(st.get(), h1.data(), 100, 0, 10, 0));
    EXPECT_FALSE(a64x_aot_state_register(st.get(), h1.data(), 100, A64X_AOT_MAX_TEXT_BYTES + 1, 10, 0));

    EXPECT_TRUE(a64x_aot_state_register(st.get(), h1.data(), 100, 8192, 1234, 5678));
    EXPECT_EQ(st->entry_count, 1u);

    auto *e = a64x_aot_state_lookup(st.get(), h1.data(), 8192);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->data_file_id, 100u);
    EXPECT_EQ(e->mtime_sec, 1234);
    EXPECT_EQ(e->mtime_nsec, 5678);

    // Mismatched text_size must not hit.
    EXPECT_EQ(a64x_aot_state_lookup(st.get(), h1.data(), 4096), nullptr);

    // Updating existing entry keeps count at 1.
    EXPECT_TRUE(a64x_aot_state_register(st.get(), h1.data(), 200, 16384, 9999, 1));
    EXPECT_EQ(st->entry_count, 1u);
    e = a64x_aot_state_lookup(st.get(), h1.data(), 16384);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->data_file_id, 200u);

    EXPECT_TRUE(a64x_aot_state_unregister(st.get(), h1.data()));
    EXPECT_EQ(st->entry_count, 0u);
    EXPECT_EQ(a64x_aot_state_lookup(st.get(), h1.data(), 16384), nullptr);
}

TEST(XnuA64xAot, TableEvictsLeastRecentlyUsed)
{
    auto st = std::make_unique<struct a64x_aot_state>();
    for (uint32_t i = 0; i < A64X_AOT_TABLE_CAP; i++) {
        auto h = MakeCdhash(i + 1);
        ASSERT_TRUE(a64x_aot_state_register(st.get(), h.data(), i + 1000, 4096, 1, 0));
    }
    EXPECT_EQ(st->entry_count, A64X_AOT_TABLE_CAP);

    // Touch entry 1 so entry 2 becomes the least recently used.
    auto h1 = MakeCdhash(1);
    auto h2 = MakeCdhash(2);
    ASSERT_NE(a64x_aot_state_lookup(st.get(), h1.data(), 4096), nullptr);

    auto h_extra = MakeCdhash(A64X_AOT_TABLE_CAP + 42);
    ASSERT_TRUE(a64x_aot_state_register(st.get(), h_extra.data(), 999999, 4096, 2, 0));
    EXPECT_EQ(st->entry_count, A64X_AOT_TABLE_CAP);
    EXPECT_NE(a64x_aot_state_lookup(st.get(), h1.data(), 4096), nullptr);
    EXPECT_EQ(a64x_aot_state_lookup(st.get(), h2.data(), 4096), nullptr);
    EXPECT_NE(a64x_aot_state_lookup(st.get(), h_extra.data(), 4096), nullptr);
}

TEST(XnuA64xAot, QueueDedupAndFifo)
{
    auto st = std::make_unique<struct a64x_aot_state>();
    auto h1 = MakeCdhash(10);
    auto h2 = MakeCdhash(11);

    EXPECT_FALSE(a64x_aot_state_enqueue(st.get(), h1.data(), 0, "relative/path"));
    EXPECT_TRUE(a64x_aot_state_enqueue(st.get(), h1.data(), 0x4000, "/var/containers/App/bin1"));
    // Duplicate miss for same cdhash is suppressed.
    EXPECT_FALSE(a64x_aot_state_enqueue(st.get(), h1.data(), 0x4000, "/var/containers/App/bin1"));
    EXPECT_TRUE(a64x_aot_state_enqueue(st.get(), h2.data(), 0, "/var/containers/App/bin2"));
    EXPECT_EQ(st->q_count, 2u);

    struct a64x_aot_miss m = {};
    ASSERT_TRUE(a64x_aot_state_dequeue(st.get(), &m));
    EXPECT_EQ(memcmp(m.orig_cdhash, h1.data(), A64X_AOT_CDHASH_LEN), 0);
    EXPECT_EQ(m.slice_off, 0x4000u);
    EXPECT_STREQ(m.path, "/var/containers/App/bin1");

    ASSERT_TRUE(a64x_aot_state_dequeue(st.get(), &m));
    EXPECT_EQ(memcmp(m.orig_cdhash, h2.data(), A64X_AOT_CDHASH_LEN), 0);
    EXPECT_FALSE(a64x_aot_state_dequeue(st.get(), &m));

    // Once registered, enqueue stays suppressed; once unregistered, a fresh miss enqueues again.
    ASSERT_TRUE(a64x_aot_state_register(st.get(), h1.data(), 555, 8192, 10, 0));
    EXPECT_FALSE(a64x_aot_state_enqueue(st.get(), h1.data(), 0x4000, "/var/containers/App/bin1"));
    ASSERT_TRUE(a64x_aot_state_unregister(st.get(), h1.data()));
    EXPECT_TRUE(a64x_aot_state_enqueue(st.get(), h1.data(), 0x4000, "/var/containers/App/bin1"));
}

TEST(XnuA64xAotSource, KernelInvariantsHold)
{
    const std::string aot = switch_ios::test::SourceText("../switch/translate/a64x_aot.c");
    const std::string vm_map = switch_ios::test::SourceText("../xnu-12377.121.6/osfmk/vm/vm_map.c");

    EXPECT_EQ(aot.find("Z_NOFAIL"), std::string::npos);
    EXPECT_EQ(aot.find("kalloc_type(struct a64x_aot_state"), std::string::npos);
    EXPECT_THAT(aot, HasSubstr("kalloc_data(sizeof(struct a64x_aot_state)"));
    EXPECT_THAT(aot, HasSubstr("msleep(&a64x_aot_waitq"));
    EXPECT_THAT(aot, HasSubstr("wakeup(&a64x_aot_waitq)"));
    EXPECT_THAT(switch_ios::test::Body(aot, "sysctl_a64x_aot_dequeue("),
                HasSubstr("kauth_cred_getuid(kauth_cred_get()) != 0"));
    EXPECT_THAT(switch_ios::test::Body(aot, "sysctl_a64x_aot_register("),
                HasSubstr("kauth_cred_getuid(kauth_cred_get()) != 0"));
    EXPECT_THAT(aot, HasSubstr("va.va_uid != 0"));
    EXPECT_THAT(aot, HasSubstr("S_IWGRP | S_IWOTH"));

    const std::string enter_fn = switch_ios::test::Body(vm_map, "a64x_vm_map_enter_aot_text(");
    ASSERT_FALSE(enter_fn.empty());
    EXPECT_THAT(enter_fn, HasSubstr(".vmkf_keep_map_ilocked = true"));
    EXPECT_THAT(enter_fn, HasSubstr("entry->vme_resilient_codesign = TRUE"));
    EXPECT_THAT(enter_fn, HasSubstr("vm_map_ilk_unlock(map)"));
}

}  // namespace
