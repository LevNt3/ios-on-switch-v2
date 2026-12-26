// SPDX-License-Identifier: MIT
#include "kernel_model.h"
#include "../resource_set.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

namespace {

using kernel_model::model;

constexpr uint32_t kEngines = TegraGM20BEngine3D | TegraGM20BEngineCopy;
constexpr uint32_t kRead = TegraGM20BSurfaceRead, kWrite = TegraGM20BSurfaceWrite;

class ResourceSetTest : public testing::Test {
protected:
    gm20b::Kernel kernel;
    gm20b::ResourceSet set;
    gm20b::SetView view;
    gm20b::Bo root, tickets, ring;
    uint32_t channel = 0;
    const volatile uint32_t *fence = nullptr;

    void SetUp() override
    {
        model = {};
        kernel.observeFrees(set);
        std::string err;
        ASSERT_TRUE(kernel.open(err)) << err;
        ASSERT_TRUE(kernel.allocControl(0x1000, root, gm20b::ControlUse::RootTable));
        ASSERT_TRUE(kernel.allocControl(0x1000, tickets, gm20b::ControlUse::InterlockTickets));
        ASSERT_TRUE(kernel.allocControl(0x10000, ring, gm20b::ControlUse::Ring));
        ASSERT_TRUE(kernel.channel(kEngines, channel, fence));
    }

    bool job(const std::vector<TegraGM20BAbiSurfaceUse> &uses = {}, int *result = nullptr, bool named = true)
    {
        gm20b::KernelJob j;
        j.channel = channel;
        j.uses = uses.data();
        j.useCount = uint32_t(uses.size());
        uint32_t seqno = 0;
        return gm20b::submitInSet(kernel, set, view, named, j, seqno, result);
    }

    const kernel_model::Job &lastJob() const
    {
        return model.jobs.back();
    }

    bool used(uint64_t handle, uint32_t access) const
    {
        for (const auto &use : lastJob().uses)
            if (use.handle == handle && (use.access & access))
                return true;
        return false;
    }
};

// The set's members go with every job that names it, none of them as a use of the job
TEST_F(ResourceSetTest, MembersGoWithTheSetNotAsUses)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&tickets, kWrite}, {&ring, kRead}}));
    ASSERT_TRUE(job());
    EXPECT_EQ(model.setJobs, 1u);
    EXPECT_TRUE(used(root.handle, kWrite));
    EXPECT_TRUE(used(ring.handle, kRead));
    ASSERT_TRUE(job({{0x5000, kRead, 0}}));
    EXPECT_EQ(model.setJobs, 2u);
    EXPECT_EQ(model.staleSets, 0u);
}

// The device's own imported pages and cached BOs join; a BO of another set stays out, by name
TEST_F(ResourceSetTest, ImportsAndCachedBosJoinAndAnotherSetsBoStaysOut)
{
    gm20b::Bo cached, imported;
    ASSERT_TRUE(kernel.alloc(0x10000, false, cached));
    static uint8_t pages[0x4000] __attribute__((aligned(0x4000)));
    ASSERT_TRUE(kernel.import(pages, sizeof pages, imported));
    EXPECT_TRUE(set.add(kernel, {{&root, kWrite}, {&cached, kWrite}, {&imported, kRead}}));
    set.view(view);
    EXPECT_TRUE(view.holds(root));
    EXPECT_TRUE(view.holds(cached));
    EXPECT_TRUE(view.holds(imported));
    ASSERT_TRUE(job());
    EXPECT_TRUE(used(cached.handle, kWrite));
    EXPECT_TRUE(used(imported.handle, kRead));
    gm20b::ResourceSet other;
    EXPECT_FALSE(other.add(kernel, root, kRead)) << "a member of one set joined a second";
}

// A CPU lease takes a member out for good: the next job is refused once, the set is made again without it, and the uses
// the command buffer recorded of it become uses of the job
TEST_F(ResourceSetTest, ACpuLeasedMembersRecordedUsesBecomeTheJobsUses)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&ring, kWrite}}));
    set.view(view);
    const uint32_t removals = view.removals;
    const std::vector<gm20b::SetUse> recorded = {{ring.handle, kWrite}, {root.handle, kWrite}};
    ASSERT_TRUE(kernel.cpuAccess(ring, 0, 0x1000, TegraGM20BCpuRead, true));
    gm20b::SurfaceList uses;
    gm20b::KernelJob j;
    j.channel = channel;
    uint32_t seqno = 0;
    ASSERT_TRUE(gm20b::submitInSet(kernel, set, view, true, j, seqno, nullptr, &uses, &recorded, removals));
    EXPECT_EQ(model.staleSets, 1u);
    EXPECT_FALSE(view.holds(ring));
    EXPECT_TRUE(used(ring.handle, kWrite)) << "a use of the member the CPU took out went unnamed";
    ASSERT_EQ(uses.uses().size(), 1u) << "a member still in the set was named as a use";
}

// An always-used BO the kernel keeps out is a use of every job
TEST_F(ResourceSetTest, AnAlwaysUsedBoOutsideIsAUseOfEveryJob)
{
    ASSERT_TRUE(set.add(kernel, root, kWrite, true));
    ASSERT_TRUE(kernel.cpuAccess(root, 0, 0x1000, TegraGM20BCpuRead, true));
    for (int i = 0; i < 2; ++i) {
        gm20b::SurfaceList uses;
        gm20b::KernelJob j;
        j.channel = channel;
        uint32_t seqno = 0;
        ASSERT_TRUE(gm20b::submitInSet(kernel, set, view, true, j, seqno, nullptr, &uses));
        EXPECT_TRUE(used(root.handle, kWrite));
    }
    EXPECT_EQ(view.outside.size(), 1u);
}

TEST_F(ResourceSetTest, ACpuLeasedMemberIsReadmittedOnRenewAfterLeaseEnds)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&ring, kWrite}, {&tickets, kWrite}}));
    ASSERT_TRUE(kernel.cpuAccess(ring, 0, 0x1000, TegraGM20BCpuRead, true));
    ASSERT_TRUE(job());
    set.view(view);
    EXPECT_FALSE(view.holds(ring));
    EXPECT_TRUE(view.holds(root));
    EXPECT_TRUE(view.holds(tickets));

    ASSERT_TRUE(kernel.cpuAccess(ring, 0, 0x1000, TegraGM20BCpuRead, false));
    // Trigger a generation end so renew() runs again after ring's CPU lease ended.
    ASSERT_TRUE(kernel.cpuAccess(tickets, 0, 0x1000, TegraGM20BCpuRead, true));
    ASSERT_TRUE(job());
    set.view(view);
    EXPECT_TRUE(view.holds(ring)) << "previously CPU-leased member was not re-admitted after its lease ended";
    EXPECT_FALSE(view.holds(tickets));
}

TEST_F(ResourceSetTest, ReadmittedMemberInSurfaceListIsPromotedAndStrippedFromUses)
{
    gm20b::Bo chunk;
    ASSERT_TRUE(kernel.alloc(0x10000, true, chunk));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&chunk, kRead}, {&tickets, kWrite}}));
    // CPU-lease chunk out of the set while the command buffer records an address use for it.
    ASSERT_TRUE(kernel.cpuAccess(chunk, 0, 0x1000, TegraGM20BCpuRead, true));
    ASSERT_TRUE(job());
    set.view(view);
    ASSERT_FALSE(view.holds(chunk));

    gm20b::SurfaceList uses;
    uses.addAddress(chunk.va + 0x100, 0x200, true, TegraGM20BSurfaceRange | TegraGM20BSurfaceHostWritten);

    // End the CPU lease and trigger a renewal so chunk is re-admitted before (or during) submitInSet.
    ASSERT_TRUE(kernel.cpuAccess(chunk, 0, 0x1000, TegraGM20BCpuRead, false));
    ASSERT_TRUE(kernel.cpuAccess(tickets, 0, 0x1000, TegraGM20BCpuRead, true));

    gm20b::KernelJob j;
    j.channel = channel;
    uint32_t seqno = 0;
    int kr = KERN_SUCCESS;
    ASSERT_TRUE(gm20b::submitInSet(kernel, set, view, true, j, seqno, &kr, &uses));
    EXPECT_EQ(kr, KERN_SUCCESS);
    EXPECT_TRUE(view.holds(chunk));
    EXPECT_TRUE(uses.uses().empty()) << "re-admitted member must be stripped from shared uses";
    EXPECT_TRUE(used(chunk.handle, kWrite)) << "re-admitted read member must be promoted for write use";
    EXPECT_TRUE(lastJob().hostWritten) << "host-written flag on stripped member use must reach the job";
}

TEST_F(ResourceSetTest, ReadmittedMemberInUnnamedTransferStillNamesSet)
{
    gm20b::Bo chunk;
    ASSERT_TRUE(kernel.alloc(0x10000, true, chunk));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&chunk, kWrite}}));
    ASSERT_TRUE(kernel.cpuAccess(chunk, 0, 0x1000, TegraGM20BCpuRead, true));
    ASSERT_TRUE(job());
    ASSERT_TRUE(kernel.cpuAccess(chunk, 0, 0x1000, TegraGM20BCpuRead, false));

    gm20b::SurfaceList uses;
    uses.add(chunk.handle, false);
    // Force re-admission before an unnamed transfer submits with chunk in `uses`.
    ASSERT_TRUE(set.add(kernel, tickets, kRead));

    const unsigned setJobsBefore = model.setJobs;
    gm20b::KernelJob j;
    j.channel = channel;
    uint32_t seqno = 0;
    int kr = KERN_SUCCESS;
    ASSERT_TRUE(gm20b::submitInSet(kernel, set, view, false, j, seqno, &kr, &uses));
    EXPECT_EQ(kr, KERN_SUCCESS);
    EXPECT_TRUE(uses.uses().empty());
    EXPECT_EQ(model.setJobs, setJobsBefore + 1u);
    EXPECT_TRUE(used(chunk.handle, kWrite));
}

// A freed member leaves the view before its VA can go to another BO, and the set is made again without it, so the next job
// names a current generation
TEST_F(ResourceSetTest, AFreedMemberLeavesBeforeItsAddressIsGivenBack)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&ring, kRead}}));
    set.view(view);
    const uint64_t ringVa = ring.va;
    ASSERT_TRUE(view.holds(ringVa, 0x100));
    kernel.free(ring);
    set.view(view);
    EXPECT_FALSE(view.holds(ringVa, 0x100));
    EXPECT_TRUE(view.holds(root));
    ASSERT_TRUE(job());
    EXPECT_EQ(model.staleSets, 0u) << "a free the device made itself sent a job to the kernel with an ended generation";
    EXPECT_FALSE(used(ringVa, kRead));
}

// A free the device makes through any path leaves the set: the kernel never sees the handle in a later registration
TEST_F(ResourceSetTest, AnyFreeOfAMemberLeavesTheSet)
{
    gm20b::Bo spare;
    ASSERT_TRUE(kernel.alloc(0x10000, true, spare));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&spare, kRead}}));
    ASSERT_TRUE(kernel.cpuAccess(spare, 0, 0x1000, TegraGM20BCpuWrite, true));
    const uint64_t handle = spare.handle;
    kernel.free(spare);
    ASSERT_TRUE(set.add(kernel, ring, kRead)) << "the kernel refused BO " << model.refusedHandle;
    EXPECT_EQ(model.setRefusals, 0u);
    set.view(view);
    EXPECT_FALSE(view.named(handle));
    EXPECT_TRUE(job());
}

// A BO freed where the set does not hear it (another driver's free of the connection's handle): the kernel refuses the
// registration and names it, and the set is made again once without it
TEST_F(ResourceSetTest, ARefusedMemberIsLeftOutAndTheSetMadeAgainOnce)
{
    gm20b::Bo gone;
    ASSERT_TRUE(kernel.alloc(0x10000, true, gone));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&gone, kRead}}));
    model.freeBo(gone.handle);
    ASSERT_TRUE(set.add(kernel, ring, kRead));
    EXPECT_EQ(model.setRefusals, 1u);
    EXPECT_EQ(set.counts().refusals, 1u);
    EXPECT_EQ(set.counts().rebuilds, 1u);
    EXPECT_TRUE(set.refusal().empty());
    set.view(view);
    EXPECT_FALSE(view.named(gone.handle));
    EXPECT_TRUE(view.holds(ring));
    EXPECT_TRUE(job());
    EXPECT_EQ(model.setJobs, 1u);
}

// Two dead members: the second attempt is refused too, naming the other, so the registration fails with the member
// named and the job of the ended generation is refused with it; neither is sent again, and the next job makes the set
TEST_F(ResourceSetTest, ASecondRefusalFailsTheJobAndLeavesNoRefusedMember)
{
    gm20b::Bo first, second;
    ASSERT_TRUE(kernel.alloc(0x10000, true, first));
    ASSERT_TRUE(kernel.alloc(0x10000, true, second));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&first, kRead}, {&second, kRead}}));
    set.view(view);
    model.freeBo(first.handle);
    model.freeBo(second.handle);
    int result = KERN_SUCCESS;
    EXPECT_FALSE(job({}, &result));
    EXPECT_EQ(result, kIOReturnBadArgument);
    EXPECT_NE(view.refused.find("BO " + std::to_string(second.handle)), std::string::npos) << view.refused;
    EXPECT_NE(view.refused.find("no such BO"), std::string::npos) << view.refused;
    EXPECT_EQ(set.counts().refusals, 2u);
    EXPECT_EQ(set.counts().rebuilds, 0u);
    EXPECT_TRUE(job()) << view.refused;
    EXPECT_TRUE(view.refused.empty());
    EXPECT_EQ(model.setRefusals, 2u);
}

// The set's id refused (no record named): the set is made anew under another id, its members with it
TEST_F(ResourceSetTest, ASetTheKernelNoLongerHoldsIsMadeAnew)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&ring, kRead}}));
    ASSERT_TRUE(job());
    model.sets[0].live = false;
    model.sets[0].members.clear();
    model.bos[root.handle].set = model.bos[ring.handle].set = 0;
    ASSERT_TRUE(set.add(kernel, tickets, kWrite));
    EXPECT_EQ(set.counts().refusals, 1u);
    EXPECT_EQ(set.counts().rebuilds, 1u);
    EXPECT_TRUE(model.sets[0].live);
    EXPECT_EQ(model.sets[0].members.size(), 3u);
    set.view(view);
    EXPECT_TRUE(view.holds(root));
    EXPECT_TRUE(view.holds(ring));
    EXPECT_TRUE(job());
}

// A channel killed after naming the set ends its generation when it is destroyed; the next job, on the channel made
// again, is refused once, renews the set and runs
TEST_F(ResourceSetTest, AKilledChannelsSetIsMadeAgainForTheNextJob)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&tickets, kWrite}}));
    ASSERT_TRUE(job());
    model.inFlight = true;
    ASSERT_TRUE(job());
    model.kill(channel, 2);
    EXPECT_EQ(model.undefined.count(tickets.handle), 1u);
    kernel.closeChannel(channel);
    model.inFlight = false;
    ASSERT_TRUE(kernel.channel(kEngines, channel, fence));
    const uint32_t ended = model.sets[0].generation;
    ASSERT_TRUE(job());
    EXPECT_EQ(model.staleSets, 1u);
    EXPECT_EQ(model.sets[0].generation, ended + 1) << "the set was not made again once, for the refused job";
    EXPECT_EQ(model.undefined.count(tickets.handle), 0u);
    ASSERT_TRUE(job());
    EXPECT_EQ(model.staleSets, 1u);
}

// kIOReturnNotReady while the set's generation is current is a stale native view: the job is refused and the set left as
// it is
TEST_F(ResourceSetTest, ANotReadyTheMirrorDoesNotExplainIsTheJobs)
{
    ASSERT_TRUE(set.add(kernel, root, kWrite));
    model.staleViews = 1;
    const uint32_t generation = model.sets[0].generation;
    int result = KERN_SUCCESS;
    EXPECT_FALSE(job({}, &result));
    EXPECT_EQ(result, kIOReturnNotReady);
    EXPECT_EQ(model.sets[0].generation, generation) << "a stale native view made the set again";
    EXPECT_TRUE(job());
}

// A member named as a use is refused by the kernel; a job that does not name the set may not touch one
TEST_F(ResourceSetTest, AMemberIsNeverAUse)
{
    ASSERT_TRUE(set.add(kernel, root, kWrite));
    int result = KERN_SUCCESS;
    EXPECT_FALSE(job({{root.handle, kWrite, 0}}, &result));
    EXPECT_EQ(result, kIOReturnBadArgument);
    EXPECT_FALSE(job({{root.va, kRead | TegraGM20BSurfaceGpuAddress, 0}}, &result, false));
    EXPECT_EQ(result, kIOReturnBadArgument);
}

// A compositor frame as SubmitAddress named it, 132 uses: 9 control BOs, 93 ranges of the device's own chunks (block-linear
// imports, write-combined and cached BOs), 24 IOSurface layers and 6 native views. With the set, the job names the 30
// shared ones and nothing of the device's own memory.
TEST_F(ResourceSetTest, ACompositorFramesJobNamesOnlyItsSharedUses)
{
    static uint8_t tiled[2][0x40000] __attribute__((aligned(0x4000)));
    static uint8_t layers[24][0x4000] __attribute__((aligned(0x4000)));
    std::vector<gm20b::Bo> control(6), chunks(5), surfaces(24), views(6);
    for (auto &bo : control)
        ASSERT_TRUE(kernel.allocControl(0x1000, bo, gm20b::ControlUse::TextureHeaders));
    ASSERT_TRUE(kernel.import(tiled[0], sizeof tiled[0], chunks[0]));
    ASSERT_TRUE(kernel.import(tiled[1], sizeof tiled[1], chunks[1]));
    ASSERT_TRUE(kernel.alloc(0x40000, true, chunks[2]));
    ASSERT_TRUE(kernel.alloc(0x40000, true, chunks[3]));
    ASSERT_TRUE(kernel.alloc(0x40000, false, chunks[4]));
    for (int i = 0; i < 24; ++i)
        ASSERT_TRUE(kernel.import(layers[i], sizeof layers[i], surfaces[i]));
    for (auto &bo : views)
        ASSERT_TRUE(kernel.alloc(0x4000, true, bo));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&tickets, kWrite}, {&ring, kRead}}, true));
    for (auto &bo : control)
        ASSERT_TRUE(set.add(kernel, bo, kRead, true));
    for (auto &bo : chunks)
        ASSERT_TRUE(set.add(kernel, bo, kWrite));
    set.view(view);
    gm20b::SurfaceList before, after;
    std::vector<gm20b::SetUse> recorded;
    for (const gm20b::Bo *bo : {&root, &tickets, &ring})
        before.add(bo->handle, true);
    for (const auto &bo : control)
        before.add(bo.handle, false);
    for (uint32_t i = 0; i < 93; ++i) {
        const gm20b::Bo &chunk = chunks[i % chunks.size()];
        const uint64_t va = chunk.va + (i / chunks.size()) * 0x2000;
        before.addAddress(va, 0x1000, i % 3 == 0, TegraGM20BSurfaceRange);
        if (const gm20b::SetMember *m = view.find(va, 0x1000))
            recorded.push_back({m->handle, i % 3 == 0 ? kWrite : kRead});
        else
            after.addAddress(va, 0x1000, i % 3 == 0, TegraGM20BSurfaceRange);
    }
    for (const auto &bo : surfaces) {
        before.add(bo.handle, &bo == &surfaces[0]);
        after.add(bo.handle, &bo == &surfaces[0]);
    }
    for (const auto &bo : views) {
        before.add(bo.handle, false);
        after.add(bo.handle, false);
    }
    gm20b::KernelJob j;
    j.channel = channel;
    uint32_t seqno = 0;
    ASSERT_TRUE(gm20b::submitInSet(kernel, set, view, true, j, seqno, nullptr, &after, &recorded, view.removals));
    EXPECT_EQ(before.uses().size(), 132u);
    EXPECT_EQ(after.uses().size(), 30u) << "the job named more than its IOSurfaces and native views";
    EXPECT_EQ(model.setJobs, 1u);
    printf("compositor frame: %zu uses by SubmitAddress, %zu beside the set by SubmitJob, %zu recorded member uses\n",
           before.uses().size(), after.uses().size(), recorded.size());
}

// A command buffer of two jobs touching an IOSurface another process locks between them: with its admission the lock
// orders after the whole command buffer and the second job runs; without it the second job is refused CannotLock (the
// command buffer would end partial)
TEST_F(ResourceSetTest, ACpuLockBetweenACommandBuffersJobsOrdersAfterIt)
{
    static uint8_t pages[0x4000] __attribute__((aligned(0x4000)));
    gm20b::Bo surface;
    ASSERT_TRUE(kernel.import(pages, sizeof pages, surface));
    const std::vector<TegraGM20BAbiSurfaceUse> uses = {{surface.handle, kWrite, 0}};
    auto submit = [&](uint64_t cookie, uint32_t flags, int *result) {
        gm20b::KernelJob j;
        j.channel = channel;
        j.uses = uses.data();
        j.useCount = 1;
        j.admission = cookie;
        j.admissionFlags = flags;
        uint32_t seqno = 0;
        return kernel.submitJob(j, seqno, result);
    };
    const uint64_t cookie = kernel.nextAdmission();
    int result = KERN_SUCCESS;
    ASSERT_TRUE(submit(cookie, TegraGM20BJobAdmissionBegin, &result));
    EXPECT_EQ(model.cpuLock(surface.handle), kIOReturnBusy) << "the lock got between the command buffer's jobs";
    ASSERT_TRUE(submit(cookie, TegraGM20BJobAdmissionContinue | TegraGM20BJobAdmissionEnd, &result));
    EXPECT_EQ(model.cpuLock(surface.handle), KERN_SUCCESS);
    model.cpuLocked.clear();
    ASSERT_TRUE(submit(0, 0, &result));
    ASSERT_EQ(model.cpuLock(surface.handle), KERN_SUCCESS);
    EXPECT_FALSE(submit(0, 0, &result));
    EXPECT_EQ(result, kIOReturnCannotLock);
}

TEST(SetView, HoldsOnlyRangesInsideOneMember)
{
    gm20b::SetView view;
    view.members = {{1, 0x10000, 0x2000, kRead}, {2, 0x20000, 0x1000, kWrite}};
    EXPECT_TRUE(view.holds(0x10000, 0x2000));
    EXPECT_TRUE(view.holds(0x11fff, 1));
    EXPECT_FALSE(view.holds(0x11fff, 2));
    EXPECT_FALSE(view.holds(0xffff, 1));
    EXPECT_FALSE(view.holds(0x12000, 1));
    EXPECT_TRUE(view.holds(0x20800, 0x800));
    EXPECT_FALSE(view.holds(0x21000, 1));
}

TEST_F(ResourceSetTest, SameUsesReusesCachedUsesAndRetriesOnBindOrBoChange)
{
    ASSERT_TRUE(set.add(kernel, root, kWrite));
    gm20b::Bo sharedA, sharedB;
    ASSERT_TRUE(kernel.alloc(0x10000, true, sharedA));
    ASSERT_TRUE(kernel.alloc(0x10000, true, sharedB));
    const std::vector<TegraGM20BAbiSurfaceUse> uses = {{sharedA.handle, kRead, 0}, {sharedB.handle, kWrite, 0}};

    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.sameUseHits, 0u);
    EXPECT_EQ(model.sameUseMisses, 0u);
    EXPECT_EQ(lastJob().flags & TegraGM20BJobSameUses, 0u);
    EXPECT_TRUE(used(sharedA.handle, kRead));
    EXPECT_TRUE(used(sharedB.handle, kWrite));

    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.sameUseHits, 1u);
    EXPECT_EQ(model.sameUseMisses, 0u);
    EXPECT_NE(lastJob().flags & TegraGM20BJobSameUses, 0u);
    EXPECT_TRUE(used(sharedA.handle, kRead));
    EXPECT_TRUE(used(sharedB.handle, kWrite));

    gm20b::Bo extra;
    ASSERT_TRUE(kernel.alloc(0x10000, true, extra));
    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.sameUseMisses, 1u);
    EXPECT_EQ(lastJob().flags & TegraGM20BJobSameUses, 0u);
    EXPECT_TRUE(used(sharedA.handle, kRead));
    EXPECT_TRUE(used(sharedB.handle, kWrite));

    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.sameUseHits, 2u);
    EXPECT_EQ(model.sameUseMisses, 1u);
    EXPECT_NE(lastJob().flags & TegraGM20BJobSameUses, 0u);
}

TEST_F(ResourceSetTest, SameUsesMissAndStaleSetBothRecoverTransparently)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&ring, kWrite}}));
    gm20b::Bo shared;
    ASSERT_TRUE(kernel.alloc(0x10000, true, shared));
    const std::vector<TegraGM20BAbiSurfaceUse> uses = {{shared.handle, kWrite, 0}};

    ASSERT_TRUE(job(uses));
    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.sameUseHits, 1u);

    gm20b::Bo member;
    ASSERT_TRUE(kernel.alloc(0x10000, true, member));
    ASSERT_TRUE(set.add(kernel, member, kRead));
    ASSERT_TRUE(job(uses));
    model.freeBo(member.handle);

    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.staleSets, 1u);
    EXPECT_TRUE(used(shared.handle, kWrite));
    EXPECT_TRUE(used(root.handle, kWrite));
    ASSERT_TRUE(job(uses));
    EXPECT_EQ(model.sameUseHits, 2u);
}

using SetIoctlGate = kernel_model::IoctlGate;

TEST_F(ResourceSetTest, ViewLeavingAndAddLaterDoNotBlockDuringResourceSetIoctls)
{
    gm20b::Bo extraA, extraB, deferredBo;
    ASSERT_TRUE(kernel.alloc(0x10000, true, extraA));
    ASSERT_TRUE(kernel.alloc(0x10000, true, extraB));
    ASSERT_TRUE(kernel.alloc(0x10000, true, deferredBo));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&extraA, kRead}}));

    {
        SetIoctlGate createGate(TegraGM20BMethodResourceSetCreate);
        bool added = false;
        std::thread adder([&] {
            added = set.add(kernel, extraB, kRead);
        });
        ASSERT_TRUE(createGate.waitHeld());

        gm20b::SetView snap;
        set.view(snap);
        EXPECT_TRUE(snap.holds(root));
        EXPECT_TRUE(snap.holds(extraA));
        EXPECT_FALSE(snap.holds(extraB))
            << "uncommitted BO must not appear in SetView before ResourceSetCreate commits";

        set.addLater({{&deferredBo, kRead}});

        const uint64_t freedHandle = extraA.handle;
        EXPECT_TRUE(set.leaving(freedHandle));
        model.freeBo(freedHandle);
        set.view(snap);
        EXPECT_FALSE(snap.named(freedHandle));

        createGate.release();
        adder.join();
        EXPECT_TRUE(added);
        EXPECT_EQ(set.counts().refusals, 0u);
    }

    set.addPending(kernel);
    set.view(view);
    EXPECT_TRUE(view.holds(root));
    EXPECT_TRUE(view.holds(extraB));
    EXPECT_TRUE(view.holds(deferredBo));
    EXPECT_FALSE(view.named(extraA.handle));
    ASSERT_TRUE(job());

    {
        SetIoctlGate releaseGate(TegraGM20BMethodResourceSetRelease);
        std::thread remover([&] {
            set.remove(kernel, {root.handle, extraB.handle, deferredBo.handle});
        });
        ASSERT_TRUE(releaseGate.waitHeld());

        gm20b::SetView snap;
        set.view(snap);
        EXPECT_EQ(snap.set, 0u);
        set.addLater({{&ring, kRead}});

        releaseGate.release();
        remover.join();
    }

    set.addPending(kernel);
    set.view(view);
    EXPECT_TRUE(view.holds(ring));
    ASSERT_TRUE(job());
}

TEST_F(ResourceSetTest, ConcurrentAddFreeViewAndRenewUnderTSan)
{
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&tickets, kWrite}, {&ring, kRead}}));
    std::atomic<bool> stop{false};

    std::thread reader([&] {
        gm20b::SetView localView;
        while (!stop.load(std::memory_order_acquire)) {
            set.view(localView);
            (void)set.refusal();
            (void)set.lastRefusal();
        }
    });

    std::vector<std::thread> workers;
    for (int t = 0; t < 3; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 20; ++i) {
                gm20b::Bo bo;
                ASSERT_TRUE(kernel.alloc(0x10000, true, bo));
                if ((i + t) % 2 == 0) {
                    set.add(kernel, bo, kRead);
                    if (i % 3 == 0)
                        set.promote(kernel, bo.handle);
                } else {
                    set.addLater({{&bo, kRead}});
                    set.addPending(kernel);
                }
                kernel.free(bo);
            }
        });
    }

    for (auto &w : workers)
        w.join();
    stop.store(true, std::memory_order_release);
    reader.join();

    set.view(view);
    EXPECT_TRUE(view.holds(root));
    EXPECT_TRUE(view.holds(tickets));
    EXPECT_TRUE(view.holds(ring));
    ASSERT_TRUE(job());
}

TEST_F(ResourceSetTest, LeavingAnExcludedMemberRemovesItAndReturnsTrue)
{
    gm20b::Bo leased;
    ASSERT_TRUE(kernel.alloc(0x10000, true, leased));
    ASSERT_TRUE(set.add(kernel, {{&root, kWrite}, {&leased, kRead}}));
    ASSERT_TRUE(kernel.cpuAccess(leased, 0, 0x1000, TegraGM20BCpuRead, true));
    ASSERT_TRUE(job());
    set.view(view);
    EXPECT_FALSE(view.holds(leased));

    EXPECT_TRUE(set.leaving(leased.handle));
    EXPECT_FALSE(set.leaving(leased.handle));
    ASSERT_TRUE(kernel.cpuAccess(leased, 0, 0x1000, TegraGM20BCpuRead, false));
    model.freeBo(leased.handle);

    set.left(kernel);
    EXPECT_EQ(set.counts().refusals, 0u);
    ASSERT_TRUE(job());
}

TEST_F(ResourceSetTest, LeavingCandidateDuringSucceedingCreateResyncsWithoutFreedBo)
{
    gm20b::Bo candidate, extra;
    ASSERT_TRUE(kernel.alloc(0x10000, true, candidate));
    ASSERT_TRUE(kernel.alloc(0x10000, true, extra));
    ASSERT_TRUE(set.add(kernel, root, kWrite));

    {
        SetIoctlGate createGate(TegraGM20BMethodResourceSetCreate);
        set.addLater({{&candidate, kRead}, {&extra, kRead}});
        std::thread adder([&] {
            set.addPending(kernel);
        });
        ASSERT_TRUE(createGate.waitHeld());

        // The candidate is in addPending's local batch (not yet in members_), so leaving() returns false while
        // recording it in leftDuringSync_. Release the gate without freeing in kernel_model so ResourceSetCreate
        // succeeds first, then verify syncLocked immediately re-syncs without candidate.
        EXPECT_FALSE(set.leaving(candidate.handle));

        createGate.release();
        adder.join();
    }

    set.view(view);
    EXPECT_TRUE(view.holds(root));
    EXPECT_TRUE(view.holds(extra));
    EXPECT_FALSE(view.named(candidate.handle));
    ASSERT_NE(view.set, 0u);
    const auto &kernelMembers = model.sets[view.set - 1].members;
    const auto hasKernelMember = [&](uint64_t handle) {
        return std::any_of(kernelMembers.begin(), kernelMembers.end(), [&](const TegraGM20BAbiSurfaceUse &u) {
            return u.handle == handle;
        });
    };
    EXPECT_FALSE(hasKernelMember(candidate.handle))
        << "BO freed during a succeeding ResourceSetCreate stayed registered in the kernel set";
    EXPECT_TRUE(hasKernelMember(extra.handle));
    EXPECT_EQ(set.counts().refusals, 0u);
    model.freeBo(candidate.handle);
    ASSERT_TRUE(job());
}

TEST_F(ResourceSetTest, LeftReleasesEmptyKernelSetWhenLastMemberLeaves)
{
    gm20b::Bo sole;
    ASSERT_TRUE(kernel.alloc(0x10000, true, sole));
    ASSERT_TRUE(set.add(kernel, sole, kWrite));
    set.view(view);
    ASSERT_NE(view.set, 0u);
    const uint32_t setId = view.set;
    EXPECT_TRUE(model.sets[setId - 1].live);

    kernel.free(sole);
    set.view(view);
    EXPECT_EQ(view.set, 0u);
    EXPECT_FALSE(model.sets[setId - 1].live) << "empty resource set remained live in the kernel after last BO freed";
}

TEST_F(ResourceSetTest, AddAliasOfRegisteredBoSkipsKernelCreateAndKeepsGeneration)
{
    gm20b::Bo tiled;
    ASSERT_TRUE(kernel.alloc(0x10000, false, tiled));
    ASSERT_TRUE(set.add(kernel, tiled, kWrite));
    set.view(view);
    ASSERT_NE(view.set, 0u);
    const uint32_t genBefore = model.sets[view.set - 1].generation;
    const uint32_t verBefore = view.version;

    gm20b::Bo pitchAlias = tiled;
    pitchAlias.va = pitchAlias.vaBase = tiled.va + 0x200000;
    model.refuseSets = 1;
    ASSERT_TRUE(set.addAlias(kernel, pitchAlias, kWrite));
    EXPECT_EQ(model.refuseSets, 1u) << "addAlias issued an unnecessary ResourceSetCreate";
    EXPECT_EQ(model.sets[view.set - 1].generation, genBefore);
    set.view(view);
    EXPECT_NE(view.version, verBefore);
    EXPECT_TRUE(view.holds(tiled));
    EXPECT_TRUE(view.holds(pitchAlias));
    model.refuseSets = 0;

    gm20b::Bo deferred;
    ASSERT_TRUE(kernel.alloc(0x10000, false, deferred));
    set.addLater({{&deferred, kWrite}});
    gm20b::Bo deferredAlias = deferred;
    deferredAlias.va = deferredAlias.vaBase = deferred.va + 0x300000;
    model.refuseSets = 1;
    ASSERT_TRUE(set.addAlias(kernel, deferredAlias, kWrite));
    EXPECT_EQ(model.refuseSets, 1u) << "addAlias of a pending BO issued an immediate ResourceSetCreate";
    model.refuseSets = 0;
    set.addPending(kernel);
    set.view(view);
    EXPECT_TRUE(view.holds(deferred));
    EXPECT_TRUE(view.holds(deferredAlias));
}

}  // namespace
