// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "../SwitchWakeHold.h"

namespace {

using switchsuspend::WakeHoldState;

TEST(SwitchWakeHold, NormalAcquireAndTimeoutRelease)
{
    WakeHoldState state;
    EXPECT_TRUE(state.request(1000));
    EXPECT_TRUE(state.beginStart());
    EXPECT_EQ(state.beginFinish(42), 0u);
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Held);

    uint64_t rearm = 0;
    EXPECT_EQ(state.releaseStart(500, &rearm), 0u);
    EXPECT_EQ(rearm, 1000u);

    EXPECT_EQ(state.releaseStart(1000, &rearm), 42u);
    EXPECT_EQ(rearm, 0u);
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Releasing);
    EXPECT_FALSE(state.releaseFinish());
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Idle);
}

TEST(SwitchWakeHold, ReleaseDuringAcquireDoesNotLeakAssertion)
{
    WakeHoldState state;
    EXPECT_TRUE(state.request(1000));
    EXPECT_TRUE(state.beginStart());
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Acquiring);

    // Concurrent release arrives while createPMAssertion() is in flight.
    EXPECT_FALSE(state.requestRelease());
    EXPECT_EQ(state.beginFinish(99), 99u);
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Releasing);
    EXPECT_FALSE(state.releaseFinish());
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Idle);
    EXPECT_EQ(state.assertion, 0u);
}

TEST(SwitchWakeHold, ReleaseBeforeAcquireSkipsCreate)
{
    WakeHoldState state;
    EXPECT_TRUE(state.request(1000));
    EXPECT_FALSE(state.requestRelease());
    EXPECT_FALSE(state.beginStart());
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Idle);
}

TEST(SwitchWakeHold, RequestDuringReleaseReacquiresAfterFinish)
{
    WakeHoldState state;
    EXPECT_TRUE(state.request(1000));
    EXPECT_TRUE(state.beginStart());
    EXPECT_EQ(state.beginFinish(7), 0u);

    EXPECT_TRUE(state.requestRelease());
    uint64_t rearm = 0;
    EXPECT_EQ(state.releaseStart(100, &rearm), 7u);
    EXPECT_EQ(rearm, 0u);

    // A new BT wake requests a hold while the old assertion is still releasing.
    EXPECT_FALSE(state.request(2000));
    EXPECT_TRUE(state.releaseFinish());
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Idle);

    EXPECT_TRUE(state.beginStart());
    EXPECT_EQ(state.beginFinish(8), 0u);
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Held);
    EXPECT_EQ(state.drainForStop(), 8u);
    EXPECT_EQ(state.phase, WakeHoldState::Phase::Idle);
}

}  // namespace
