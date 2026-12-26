// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "../SwitchPowerClient.h"

namespace {

using switch_display::kInvalidVirtualSlot;
using switch_display::kRequestPowerChangeSelector;
using switch_display::PatchedClientVtablePool;
using switch_display::virtualSlotIndex;

struct FakeExternalArgs {
    const uint64_t *scalarInput = nullptr;
    uint32_t scalarInputCount = 0;
    uint32_t structureInputSize = 0;
    void *structureInputDescriptor = nullptr;
    uint32_t scalarOutputCount = 0;
    uint32_t structureOutputSize = 0;
    void *structureOutputDescriptor = nullptr;
};

struct FakeExternalArgsOpaque;

struct FakeClient2022 {
    uintptr_t *vtable = nullptr;
    int id = 0;
};

struct FakeClientLegacy {
    uintptr_t *vtable = nullptr;
    int id = 0;
};

struct CallLog {
    std::vector<bool> powerRequests;
    bool powerAccept = true;
    bool sleepEnabled = true;
    unsigned sleepChecks = 0;

    unsigned forwardedCalls = 0;
    const void *lastClient = nullptr;
    uint32_t lastSelector = 0;
    const void *lastArgs = nullptr;
    const void *lastDispatch = nullptr;
    const void *lastTarget = nullptr;
    const void *lastRef = nullptr;
    int32_t forwardReturn = 0x1234;
};

CallLog gLog;

using Pool2022 = PatchedClientVtablePool<188, 186, 4>;
using PoolLegacy = PatchedClientVtablePool<187, 168, 4>;

int32_t originalExternal2022(FakeClient2022 *client, uint32_t selector, FakeExternalArgsOpaque *opaque)
{
    ++gLog.forwardedCalls;
    gLog.lastClient = client;
    gLog.lastSelector = selector;
    gLog.lastArgs = opaque;
    return gLog.forwardReturn;
}

int32_t wrappedExternal2022(FakeClient2022 *client, uint32_t selector, FakeExternalArgsOpaque *opaque)
{
    const auto *args = reinterpret_cast<const FakeExternalArgs *>(opaque);
    const auto sleepCheck = []() {
        ++gLog.sleepChecks;
        return gLog.sleepEnabled;
    };
    const auto request = [](bool on) {
        gLog.powerRequests.push_back(on);
        return gLog.powerAccept;
    };
    if (switch_display::handlePowerRequest(selector, args, sleepCheck, request))
        return 0;
    using Fn = int32_t (*)(FakeClient2022 *, uint32_t, FakeExternalArgsOpaque *);
    return reinterpret_cast<Fn>(Pool2022::originalExternal(client))(client, selector, opaque);
}

int32_t originalExternalLegacy(FakeClientLegacy *client, uint32_t selector, FakeExternalArgs *args, void *dispatch,
                               void *target, void *ref)
{
    ++gLog.forwardedCalls;
    gLog.lastClient = client;
    gLog.lastSelector = selector;
    gLog.lastArgs = args;
    gLog.lastDispatch = dispatch;
    gLog.lastTarget = target;
    gLog.lastRef = ref;
    return gLog.forwardReturn;
}

int32_t wrappedExternalLegacy(FakeClientLegacy *client, uint32_t selector, FakeExternalArgs *args, void *dispatch,
                              void *target, void *ref)
{
    const auto sleepCheck = []() {
        ++gLog.sleepChecks;
        return gLog.sleepEnabled;
    };
    const auto request = [](bool on) {
        gLog.powerRequests.push_back(on);
        return gLog.powerAccept;
    };
    if (switch_display::handlePowerRequest(selector, args, sleepCheck, request))
        return 0;
    using Fn = int32_t (*)(FakeClientLegacy *, uint32_t, FakeExternalArgs *, void *, void *, void *);
    return reinterpret_cast<Fn>(PoolLegacy::originalExternal(client))(client, selector, args, dispatch, target, ref);
}

int32_t invoke2022(FakeClient2022 *client, uint32_t selector, FakeExternalArgs *args)
{
    using Fn = int32_t (*)(FakeClient2022 *, uint32_t, FakeExternalArgsOpaque *);
    auto fn = reinterpret_cast<Fn>(client->vtable[186]);
    return fn(client, selector, reinterpret_cast<FakeExternalArgsOpaque *>(args));
}

int32_t invokeLegacy(FakeClientLegacy *client, uint32_t selector, FakeExternalArgs *args, void *dispatch, void *target,
                     void *ref)
{
    using Fn = int32_t (*)(FakeClientLegacy *, uint32_t, FakeExternalArgs *, void *, void *, void *);
    auto fn = reinterpret_cast<Fn>(client->vtable[168]);
    return fn(client, selector, args, dispatch, target, ref);
}

class SampleBase {
public:
    virtual ~SampleBase() = default;

    virtual int first()
    {
        return 1;
    }

    virtual int externalMethod(uint32_t, FakeExternalArgs *)
    {
        return 2;
    }

    int nonVirtual()
    {
        return 3;
    }
};

class Sample2022 : public SampleBase {
public:
    int externalMethod(uint32_t, FakeExternalArgs *) override
    {
        return 4;
    }

    virtual int externalMethod(uint32_t, FakeExternalArgsOpaque *) = 0;

    virtual int subclassInit()
    {
        return 5;
    }
};

class Sample2022Concrete : public Sample2022 {
public:
    int externalMethod(uint32_t, FakeExternalArgsOpaque *) override
    {
        return 6;
    }
};

class SwitchPowerClientTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        gLog = {};
    }
};

TEST_F(SwitchPowerClientTest, Client2022HandlesSelector12AndForwardsAllOthersWithin188Slots)
{
    std::array<uintptr_t, 188> origTable = {};
    for (size_t i = 0; i < origTable.size(); ++i)
        origTable[i] = 0x10000u + i;
    origTable[186] = reinterpret_cast<uintptr_t>(&originalExternal2022);
    origTable[187] = 0xfeedfaceu;

    Pool2022 pool = {};
    uintptr_t *patched = pool.findOrInstallLocked(origTable.data(), reinterpret_cast<uintptr_t>(&wrappedExternal2022));
    ASSERT_NE(patched, nullptr);
    EXPECT_EQ(pool.count, 1u);
    EXPECT_EQ(patched[187], 0xfeedfaceu);
    EXPECT_EQ(patched[0], 0x10000u);
    EXPECT_EQ(patched[185], 0x10000u + 185u);
    EXPECT_EQ(patched[188], reinterpret_cast<uintptr_t>(&originalExternal2022));

    FakeClient2022 client = {patched, 42};

    uint64_t offVal = 0;
    FakeExternalArgs args = {};
    args.scalarInput = &offVal;
    args.scalarInputCount = 1;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &args), 0);
    ASSERT_EQ(gLog.powerRequests.size(), 1u);
    EXPECT_FALSE(gLog.powerRequests[0]);
    EXPECT_EQ(gLog.forwardedCalls, 0u);

    uint64_t onVal = 1;
    args.scalarInput = &onVal;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &args), 0);
    ASSERT_EQ(gLog.powerRequests.size(), 2u);
    EXPECT_TRUE(gLog.powerRequests[1]);

    uint64_t nonZeroVal = 2;
    args.scalarInput = &nonZeroVal;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &args), 0);
    ASSERT_EQ(gLog.powerRequests.size(), 3u);
    EXPECT_TRUE(gLog.powerRequests[2]);
    EXPECT_EQ(gLog.forwardedCalls, 0u);

    const unsigned checksBeforeNon12 = gLog.sleepChecks;
    EXPECT_EQ(invoke2022(&client, 72, &args), gLog.forwardReturn);
    EXPECT_EQ(gLog.sleepChecks, checksBeforeNon12);
    EXPECT_EQ(gLog.forwardedCalls, 1u);
    EXPECT_EQ(gLog.lastClient, &client);
    EXPECT_EQ(gLog.lastSelector, 72u);
    EXPECT_EQ(gLog.lastArgs, &args);

    gLog.sleepEnabled = false;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &args), gLog.forwardReturn);
    EXPECT_EQ(gLog.forwardedCalls, 2u);
    EXPECT_EQ(gLog.powerRequests.size(), 3u);

    gLog.sleepEnabled = true;
    gLog.powerAccept = false;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &args), gLog.forwardReturn);
    EXPECT_EQ(gLog.forwardedCalls, 3u);
    EXPECT_EQ(gLog.powerRequests.size(), 4u);

    gLog.powerAccept = true;
    FakeExternalArgs badCount = args;
    badCount.scalarInputCount = 2;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &badCount), gLog.forwardReturn);
    EXPECT_EQ(gLog.forwardedCalls, 4u);

    FakeExternalArgs hasStructOut = args;
    hasStructOut.structureOutputSize = 4;
    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, &hasStructOut), gLog.forwardReturn);
    EXPECT_EQ(gLog.forwardedCalls, 5u);

    EXPECT_EQ(invoke2022(&client, kRequestPowerChangeSelector, nullptr), gLog.forwardReturn);
    EXPECT_EQ(gLog.forwardedCalls, 6u);
}

TEST_F(SwitchPowerClientTest, LegacyClientHandlesSelector12AndForwardsAllSixArgsWithin187Slots)
{
    std::array<uintptr_t, 187> origTable = {};
    for (size_t i = 0; i < origTable.size(); ++i)
        origTable[i] = 0x20000u + i;
    origTable[168] = reinterpret_cast<uintptr_t>(&originalExternalLegacy);
    origTable[186] = 0xcafebabeu;

    PoolLegacy pool = {};
    uintptr_t *patched =
        pool.findOrInstallLocked(origTable.data(), reinterpret_cast<uintptr_t>(&wrappedExternalLegacy));
    ASSERT_NE(patched, nullptr);
    EXPECT_EQ(patched[186], 0xcafebabeu);
    EXPECT_EQ(patched[187], reinterpret_cast<uintptr_t>(&originalExternalLegacy));

    FakeClientLegacy client = {patched, 7};
    uint64_t val = 0;
    FakeExternalArgs args = {};
    args.scalarInput = &val;
    args.scalarInputCount = 1;

    int dispatchTag = 1, targetTag = 2, refTag = 3;
    EXPECT_EQ(invokeLegacy(&client, kRequestPowerChangeSelector, &args, &dispatchTag, &targetTag, &refTag), 0);
    ASSERT_EQ(gLog.powerRequests.size(), 1u);
    EXPECT_FALSE(gLog.powerRequests[0]);
    EXPECT_EQ(gLog.forwardedCalls, 0u);

    EXPECT_EQ(invokeLegacy(&client, 5, &args, &dispatchTag, &targetTag, &refTag), gLog.forwardReturn);
    EXPECT_EQ(gLog.forwardedCalls, 1u);
    EXPECT_EQ(gLog.lastClient, &client);
    EXPECT_EQ(gLog.lastSelector, 5u);
    EXPECT_EQ(gLog.lastArgs, &args);
    EXPECT_EQ(gLog.lastDispatch, &dispatchTag);
    EXPECT_EQ(gLog.lastTarget, &targetTag);
    EXPECT_EQ(gLog.lastRef, &refTag);
}

TEST_F(SwitchPowerClientTest, VtablePoolDeduplicatesIsIdempotentAndBoundsCapacity)
{
    Pool2022 pool = {};
    std::array<std::array<uintptr_t, 188>, 5> originals = {};
    for (size_t k = 0; k < originals.size(); ++k)
        originals[k][186] = 0x5000u + k;

    const uintptr_t wrapper = reinterpret_cast<uintptr_t>(&wrappedExternal2022);
    EXPECT_EQ(pool.findOrInstallLocked(nullptr, wrapper), nullptr);

    uintptr_t *first = pool.findOrInstallLocked(originals[0].data(), wrapper);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(pool.findOrInstallLocked(originals[0].data(), wrapper), first);
    EXPECT_EQ(pool.findOrInstallLocked(first, wrapper), first);
    EXPECT_EQ(pool.count, 1u);

    for (size_t k = 1; k < Pool2022::kMaxTables; ++k)
        EXPECT_NE(pool.findOrInstallLocked(originals[k].data(), wrapper), nullptr);
    EXPECT_EQ(pool.count, Pool2022::kMaxTables);
    EXPECT_EQ(pool.findOrInstallLocked(originals[4].data(), wrapper), nullptr);
}

TEST_F(SwitchPowerClientTest, VirtualSlotIndexMatchesActualObjectVtableSlots)
{
    using LegacyFn = int (SampleBase::*)(uint32_t, FakeExternalArgs *);
    using V2022Fn = int (Sample2022::*)(uint32_t, FakeExternalArgsOpaque *);

    const unsigned firstSlot = virtualSlotIndex(&SampleBase::first);
    const unsigned legacySlot = virtualSlotIndex(static_cast<LegacyFn>(&SampleBase::externalMethod));
    const unsigned v2022Slot = virtualSlotIndex(static_cast<V2022Fn>(&Sample2022::externalMethod));
    const unsigned initSlot = virtualSlotIndex(&Sample2022::subclassInit);

    EXPECT_NE(firstSlot, kInvalidVirtualSlot);
    EXPECT_EQ(legacySlot, firstSlot + 1u);
    EXPECT_EQ(v2022Slot, legacySlot + 1u);
    EXPECT_EQ(initSlot, v2022Slot + 1u);
    EXPECT_EQ(virtualSlotIndex(&SampleBase::nonVirtual), kInvalidVirtualSlot);

    Sample2022Concrete obj;
    const uintptr_t *vtable = *reinterpret_cast<const uintptr_t *const *>(&obj);
    EXPECT_NE(vtable[legacySlot], 0u);
    EXPECT_NE(vtable[v2022Slot], 0u);
    EXPECT_NE(vtable[legacySlot], vtable[v2022Slot]);
}

}  // namespace
