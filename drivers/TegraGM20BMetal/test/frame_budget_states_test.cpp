// SPDX-License-Identifier: MIT
// The frame path's budget for a render state's first use: a state the render server placed ahead (Device::
// placeServerStates) costs the thread that first asks for it what a later ask costs, through the facade over the kernel
// model and the fixture pack, in each build of the plugin frame_budget_test.cpp runs over.
#include "frame_budget.h"
#include "pack_fixture_facade.h"
#include "../TegraGM20BMetal.h"

#include <gtest/gtest.h>

#include "bazel/testing/fresh_process.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace frame_budget;

// A render state placed ahead, made of a descriptor read for the first time (42,400 to 45,900 instructions measured,
// 60,800 with every diagnostic on), and how far its first ask may pass a later one: 1,500 to 5,100 measured, where a
// state the ask has to build passes it by 26,000 and more
constexpr uint64_t kPlacedStateCeiling[kBuilds] = {70000, 53000, 53000}, kFirstAskOverAgain = 12000;

// What a launch-set state of the fixture pack costs the thread that asks for it first and again, through the facade in
// a process of its own; `ahead`: the render server's states placed before the asks (Device::placeServerStates). The
// process's first creation is of another state, so what a creation sets up once is in neither.
struct StateAsks {
    uint64_t first = 0, again = 0;
};

StateAsks askFixtureState(bool ahead)
{
    StateAsks asks;
    std::vector<uint8_t> bytes = pack_fixture::readFileBytes(pack_fixture::kPath);
    const std::string pack = bytes.empty() ? std::string() : pack_fixture::writeFacadePack(bytes);
    EXPECT_FALSE(pack.empty());
    if (pack.empty())
        return asks;
    pack_fixture::configurePackImageFromBytes(bytes, true);
    id<MTLDevice> device = harness::open(pack);
    EXPECT_TRUE(device != nil);
    if (!device)
        return asks;
    NSError *error = nil;
    id<MTLLibrary> library =
        [device newLibraryWithURL:[NSURL fileURLWithPath:@(harness::writeMetallib().c_str())] error:&error];
    const std::atomic<bool> running{false};
    if (ahead)
        EXPECT_GT(gRM->raw->placeServerStates(running), 0u);
    EXPECT_TRUE([device newRenderPipelineStateWithDescriptor:harness::descriptor(library, pack_fixture::kPlainFormat)
                                                       error:&error] != nil);
    // a descriptor of its own for each ask, as Core Animation makes one: Metal makes a descriptor's attachment and
    // vertex objects as they are first read, which is a third of what a placed state's creation costs
    MTLRenderPipelineDescriptor *one = harness::descriptor(library, pack_fixture::kVariantsFormat);
    MTLRenderPipelineDescriptor *other = harness::descriptor(library, pack_fixture::kVariantsFormat);
    const uint64_t began = instructions();
    id<MTLRenderPipelineState> first = [device newRenderPipelineStateWithDescriptor:one error:&error];
    const uint64_t between = instructions();
    id<MTLRenderPipelineState> again = [device newRenderPipelineStateWithDescriptor:other error:&error];
    asks = {between - began, instructions() - between};
    EXPECT_TRUE(first != nil && again != nil);
    return asks;
}

// One ask is one sample a process, and one sample on a busy host has read a third over (84,091 against 60,800): the
// cheapest of `kProcesses` fresh processes, each of which leaves its two counts in a file named by the test's process
constexpr int kProcesses = 5;

StateAsks fewestAsks(bool ahead)
{
    return cheapestOfProcesses<StateAsks>(
        ahead ? "frame_budget_asks_ahead" : "frame_budget_asks_cold", kProcesses,
        [ahead](StateAsks &sample) {
            sample = askFixtureState(ahead);
            EXPECT_GT(sample.again, 0u) << "this host counts no instructions";
        },
        [](StateAsks &best, const StateAsks &sample) {
            best.first = std::min(best.first, sample.first);
            best.again = std::min(best.again, sample.again);
        });
}

// A state the render server placed ahead is handed back at Core Animation's first ask for what a later ask costs, under
// the ceiling of a placed state's hand-back: nothing is built on the asking thread, inside a frame
TEST(GM20BFrameBudget, AStatePlacedAheadCostsItsFirstAskWhatALaterOneCosts)
{
    const StateAsks asks = fewestAsks(true);
    printf("frame budget: a state placed ahead: first ask %llu instructions, again %llu (the fewest of %d processes)\n",
           (unsigned long long)asks.first, (unsigned long long)asks.again, kProcesses);
    EXPECT_LE(asks.first, asks.again + kFirstAskOverAgain);
    EXPECT_LE(asks.first, kPlacedStateCeiling[kBuild]);
}

// And one that was not is built by its first ask: what placing ahead takes off the render thread
TEST(GM20BFrameBudget, AStateNotPlacedAheadIsBuiltByItsFirstAsk)
{
    const StateAsks asks = fewestAsks(false);
    printf("frame budget: a state not placed ahead: first ask %llu instructions, again %llu (the fewest of %d "
           "processes)\n",
           (unsigned long long)asks.first, (unsigned long long)asks.again, kProcesses);
    EXPECT_GT(asks.first, asks.again + kFirstAskOverAgain);
}

}  // namespace
