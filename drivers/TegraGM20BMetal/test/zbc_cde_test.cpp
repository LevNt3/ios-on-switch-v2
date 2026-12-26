// SPDX-License-Identifier: MIT
#include "kernel_model.h"
#include "../kernel.h"
#include "../resources.h"
#include "../zbc.h"
#include <gtest/gtest.h>
#include <cstring>
#include <string>

namespace {

using kernel_model::model;

uint32_t fbits(float v)
{
    uint32_t out = 0;
    std::memcpy(&out, &v, sizeof(out));
    return out;
}

TEST(ZbcCde, BootAndCustomClearColorEncodingMatchesL2WordZero)
{
    uint32_t l2 = 0xdeadbeefu;
    const uint32_t transparent[4] = {0, 0, 0, 0};
    EXPECT_TRUE(gm20b::zbcBootColorL2(80, transparent, l2));
    EXPECT_EQ(l2, 0x00000000u);

    const uint32_t black[4] = {0, 0, 0, fbits(1.0f)};
    EXPECT_TRUE(gm20b::zbcBootColorL2(80, black, l2));
    EXPECT_EQ(l2, 0xff000000u);

    const uint32_t white[4] = {fbits(1.0f), fbits(1.0f), fbits(1.0f), fbits(1.0f)};
    EXPECT_TRUE(gm20b::zbcBootColorL2(80, white, l2));
    EXPECT_EQ(l2, 0xffffffffu);

    const uint32_t bgraExact[4] = {fbits(0x12 / 255.0f), fbits(0x34 / 255.0f), fbits(0x56 / 255.0f), fbits(1.0f)};
    EXPECT_FALSE(gm20b::zbcBootColorL2(80, bgraExact, l2));
    EXPECT_TRUE(gm20b::zbcClearColorL2(80, bgraExact, l2));
    EXPECT_EQ(l2, 0xff123456u);

    EXPECT_TRUE(gm20b::zbcClearColorL2(70, bgraExact, l2));
    EXPECT_EQ(l2, 0xff563412u);

    const uint32_t inexact[4] = {fbits(0.12345f), 0, 0, fbits(1.0f)};
    EXPECT_FALSE(gm20b::zbcClearColorL2(80, inexact, l2));
}

TEST(ZbcCde, TableIsHeldTracksPublishedEntries)
{
    gm20b::ZbcTable table;
    TegraGM20BAbiZbc e1 = {}, e2 = {};
    const uint32_t c1[4] = {fbits(0x20 / 255.0f), fbits(0x40 / 255.0f), fbits(0x60 / 255.0f), fbits(1.0f)};
    const uint32_t c2[4] = {fbits(0x80 / 255.0f), fbits(0x40 / 255.0f), fbits(0x20 / 255.0f), fbits(1.0f)};
    ASSERT_TRUE(gm20b::zbcColorEntry(80, c1, e1));
    ASSERT_TRUE(gm20b::zbcColorEntry(80, c2, e2));

    bool wanted = false;
    for (int i = 0; i < gm20b::ZbcTable::kZbcRepeats; ++i)
        EXPECT_FALSE(table.lookup(e1, wanted));
    EXPECT_TRUE(wanted);
    EXPECT_FALSE(table.isHeld(e1));

    TegraGM20BAbiZbc req = {};
    ASSERT_TRUE(table.next(req));
    table.answer(req, true);
    EXPECT_TRUE(table.isHeld(e1));

    for (int i = 0; i < gm20b::ZbcTable::kZbcRepeats; ++i)
        EXPECT_FALSE(table.lookup(e2, wanted));
    ASSERT_TRUE(table.next(req));
    table.answer(req, false);
    EXPECT_FALSE(table.isHeld(e2));
}

TEST(ZbcCde, SurfaceClearAndImportStateMachinesHandleFullPartialAndMulti)
{
    gm20b::ZbcClearRecord rec = {};
    rec.handle = 7;

    gm20b::zbcNoteSurfaceClear(rec, false, true, 0xff112233u);
    EXPECT_EQ(rec.flags, TegraGM20BZbcEntryMerge);
    EXPECT_EQ(rec.state, TegraGM20BZbcStateSingle);
    EXPECT_EQ(rec.color, 0xff112233u);

    gm20b::zbcNoteSurfaceClear(rec, false, false, 0);
    EXPECT_EQ(rec.state, TegraGM20BZbcStateSingle);
    EXPECT_EQ(rec.color, 0xff112233u);

    gm20b::zbcNoteSurfaceClear(rec, false, true, 0xff112233u);
    EXPECT_EQ(rec.state, TegraGM20BZbcStateSingle);

    gm20b::zbcNoteSurfaceClear(rec, false, true, 0xff445566u);
    EXPECT_EQ(rec.state, TegraGM20BZbcStateMulti);
    EXPECT_EQ(rec.color, 0u);

    gm20b::zbcNoteSurfaceClear(rec, true, true, 0xff000000u);
    EXPECT_EQ(rec.flags, TegraGM20BZbcEntryReset);
    EXPECT_EQ(rec.state, TegraGM20BZbcStateSingle);
    EXPECT_EQ(rec.color, 0xff000000u);

    gm20b::zbcNoteSurfaceClear(rec, true, false, 0);
    EXPECT_EQ(rec.flags, TegraGM20BZbcEntryReset);
    EXPECT_EQ(rec.state, TegraGM20BZbcStateNone);
    EXPECT_EQ(rec.color, 0u);

    gm20b::Import imp = {};
    uint8_t state = 0;
    uint32_t color = 0;
    imp.noteZbcClear(true, true, 0xffaabbccu);
    imp.readZbc(state, color);
    EXPECT_EQ(state, TegraGM20BZbcStateSingle);
    EXPECT_EQ(color, 0xffaabbccu);

    imp.noteZbcClear(false, true, 0xffaabbccu);
    imp.readZbc(state, color);
    EXPECT_EQ(state, TegraGM20BZbcStateSingle);

    imp.noteZbcClear(false, true, 0xff010203u);
    imp.readZbc(state, color);
    EXPECT_EQ(state, TegraGM20BZbcStateMulti);

    imp.noteZbcClear(true, true, 0xffffffffu);
    imp.readZbc(state, color);
    EXPECT_EQ(state, TegraGM20BZbcStateSingle);
    EXPECT_EQ(color, 0xffffffffu);
}

TEST(ZbcCde, KernelSubmitJobCarriesExplicitAndScopedZbcAfterEventReleases)
{
    model = {};
    model.kernelEvents = true;
    model.jobZbc = true;

    gm20b::Kernel kernel;
    std::string err;
    ASSERT_TRUE(kernel.open(err)) << err;
    ASSERT_TRUE(kernel.supportsJobZbc());

    gm20b::Bo surf = {};
    ASSERT_TRUE(kernel.alloc(0x10000, true, surf));

    uint32_t channel = 0;
    const volatile uint32_t *fence = nullptr;
    ASSERT_TRUE(kernel.channel(TegraGM20BEngine3D | TegraGM20BEngineCopy, channel, fence));

    TegraGM20BAbiSurfaceUse use = {surf.handle, TegraGM20BSurfaceWrite, 0};
    TegraGM20BAbiJobZbcEntry entry = {};
    entry.handle = surf.handle;
    entry.color = 0xff123456u;
    entry.state = TegraGM20BZbcStateSingle;
    entry.flags = TegraGM20BZbcEntryReset;

    TegraGM20BAbiEventUse sig = {42u, 7u};
    const uint32_t relPayload = 7u;

    gm20b::KernelJob job;
    job.channel = channel;
    job.uses = &use;
    job.useCount = 1;
    job.events.signals = &sig;
    job.events.signalCount = 1;
    job.events.releases = &relPayload;
    job.zbc = &entry;
    job.zbcCount = 1;
    job.hasZbc = true;

    uint32_t seqno = 0;
    ASSERT_TRUE(kernel.submitJob(job, seqno));
    ASSERT_EQ(model.jobs.size(), 1u);
    EXPECT_NE(model.jobs[0].flags & TegraGM20BJobHasZbc, 0u);
    EXPECT_NE(model.jobs[0].flags & TegraGM20BJobHasEvents, 0u);
    EXPECT_NE(model.jobs[0].flags & TegraGM20BJobEventReleases, 0u);
    ASSERT_EQ(model.jobs[0].zbc.size(), 1u);
    EXPECT_EQ(model.jobs[0].zbc[0].handle, surf.handle);
    EXPECT_EQ(model.jobs[0].zbc[0].color, 0xff123456u);
    EXPECT_EQ(model.jobs[0].zbc[0].state, TegraGM20BZbcStateSingle);
    EXPECT_EQ(model.jobs[0].zbc[0].flags, TegraGM20BZbcEntryReset);

    TegraGM20BAbiPush push = {surf.va, 4u, 0u};
    TegraGM20BAbiJobZbcEntry scopedEntry = entry;
    scopedEntry.color = 0xff000000u;
    scopedEntry.flags = TegraGM20BZbcEntryMerge;
    {
        gm20b::ScopedJobZbc scope(true, &scopedEntry, 1);
        gm20b::KernelJob job2;
        job2.channel = channel;
        job2.pushes = &push;
        job2.pushCount = 1;
        job2.uses = &use;
        job2.useCount = 1;
        ASSERT_TRUE(kernel.submitJob(job2, seqno));
    }
    ASSERT_EQ(model.jobs.size(), 2u);
    EXPECT_NE(model.jobs[1].flags & TegraGM20BJobHasZbc, 0u);
    ASSERT_EQ(model.jobs[1].zbc.size(), 1u);
    EXPECT_EQ(model.jobs[1].zbc[0].color, 0xff000000u);
    EXPECT_EQ(model.jobs[1].zbc[0].flags, TegraGM20BZbcEntryMerge);

    gm20b::KernelJob job3;
    job3.channel = channel;
    job3.uses = &use;
    job3.useCount = 1;
    ASSERT_TRUE(kernel.submitJob(job3, seqno));
    ASSERT_EQ(model.jobs.size(), 3u);
    EXPECT_EQ(model.jobs[2].flags & TegraGM20BJobHasZbc, 0u);
    EXPECT_TRUE(model.jobs[2].zbc.empty());
}

}  // namespace
