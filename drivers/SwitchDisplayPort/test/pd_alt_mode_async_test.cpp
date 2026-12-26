// SPDX-License-Identifier: GPL-2.0-only
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <gtest/gtest.h>
#include <cstring>
#include <vector>

#include "drivers/SwitchDisplayPort/SwitchDisplayPort.h"
#include "drivers/SwitchDisplayPort/SwitchPDAltMode.h"
#include "drivers/SwitchDisplayPort/SwitchPDAltModeHook.h"
#include "drivers/SwitchUSB/XusbLanes.h"
#include "drivers/TegraI2C/TegraI2C.h"

namespace {
struct QueuedI2c {
    unsigned bus;
    struct tegra_i2c_request *req;
    uint8_t reg;
    std::vector<uint8_t> txPayload;
    size_t rxLen;
};

std::vector<QueuedI2c> gPendingI2c;
unsigned gSyncI2cCalls = 0;
unsigned gDisplayPortCalls = 0;
unsigned gLastDisplayLanes = 0;
unsigned gUsbCalls = 0;

bool alwaysAtRest(const void *)
{
    return true;
}

void fireZeroMsTimers()
{
    for (unsigned guard = 0; guard < 16; ++guard) {
        IOTimerEventSource *kick = nullptr;
        for (auto *timer : IOTimerEventSource::all) {
            if (timer->armed && timer->timeoutMs == 0) {
                kick = timer;
                break;
            }
        }
        if (!kick)
            return;
        kick->fire();
    }
}

void completeNextI2c(int status, const std::vector<uint8_t> &rxBytes = {})
{
    ASSERT_FALSE(gPendingI2c.empty());
    const QueuedI2c item = gPendingI2c.front();
    gPendingI2c.erase(gPendingI2c.begin());
    if (status == TEGRA_I2C_OK && item.req->rx != nullptr && item.rxLen > 0) {
        memset(item.req->rx, 0, item.rxLen);
        const size_t copyLen = rxBytes.size() < item.rxLen ? rxBytes.size() : item.rxLen;
        if (copyLen > 0)
            memcpy(item.req->rx, rxBytes.data(), copyLen);
    }
    item.req->complete(item.req->ctx, status);
    fireZeroMsTimers();
}

void resetHarness()
{
    switch_pd_alt_stop();
    gPendingI2c.clear();
    gSyncI2cCalls = 0;
    gDisplayPortCalls = 0;
    gLastDisplayLanes = 0;
    gUsbCalls = 0;
}
}  // namespace

extern "C" int tegra_i2c_submit_async(unsigned bus, struct tegra_i2c_request *req)
{
    const auto *tx = static_cast<const uint8_t *>(req->tx);
    QueuedI2c item = {bus, req, tx != nullptr && req->txlen > 0 ? tx[0] : uint8_t{0}, {}, req->rxlen};
    if (tx != nullptr && req->txlen > 1)
        item.txPayload.assign(tx + 1, tx + req->txlen);
    gPendingI2c.push_back(item);
    return TEGRA_I2C_OK;
}

extern "C" int tegra_i2c_read(unsigned, uint8_t, uint8_t, void *, size_t)
{
    ++gSyncI2cCalls;
    return TEGRA_I2C_EIO;
}

extern "C" int tegra_i2c_write(unsigned, uint8_t, uint8_t, const void *, size_t)
{
    ++gSyncI2cCalls;
    return TEGRA_I2C_EIO;
}

extern "C" int tegra_i2c_transfer(unsigned, uint8_t, const void *, size_t, void *, size_t)
{
    ++gSyncI2cCalls;
    return TEGRA_I2C_EIO;
}

extern "C" void switch_displayport_alt_mode(unsigned lanes, bool, bool)
{
    ++gDisplayPortCalls;
    gLastDisplayLanes = lanes;
}

extern "C" void switch_usb_set_alt_lanes(enum switch_usb3_lanes, bool)
{
    ++gUsbCalls;
}

TEST(PdAltModeAsync, UsesAsyncQueueWithoutBlockingAndQueuesConcurrentAlerts)
{
    resetHarness();
    auto *pd = new IOService;
    auto *loop = new IOWorkLoop;

    // DFP, inserted, no CMD_BUSY -> initiates DP_STATUS async read.
    const uint16_t dfpInserted =
        SWITCH_PD_ALT_STATUS1_INSERT | (SWITCH_PD_ALT_DATA_ROLE_DFP << SWITCH_PD_ALT_STATUS1_DR_SHIFT);
    switch_pd_alt_alert(pd, loop, &alwaysAtRest, SWITCH_PD_ALT_ALERT_CONTRACT, dfpInserted, true, false, false);
    EXPECT_EQ(gSyncI2cCalls, 0u);
    ASSERT_EQ(gPendingI2c.size(), 1u);
    EXPECT_EQ(gPendingI2c[0].reg, 0x18u);  // DP_STATUS

    // A second alert while DP_STATUS is still in flight must NOT overwrite or submit a second concurrent request.
    switch_pd_alt_alert(pd, loop, &alwaysAtRest, SWITCH_PD_ALT_ALERT_CMD_DONE, dfpInserted, true, false, false);
    EXPECT_EQ(gPendingI2c.size(), 1u);

    // Completing DP_STATUS advances to Discover Identity (OUTGOING_VDM then COMMAND).
    completeNextI2c(TEGRA_I2C_OK, {0x00, 0x00});
    ASSERT_EQ(gPendingI2c.size(), 1u);
    EXPECT_EQ(gPendingI2c[0].reg, 0x60u);  // OUTGOING_VDM
    completeNextI2c(TEGRA_I2C_OK);
    ASSERT_EQ(gPendingI2c.size(), 1u);
    EXPECT_EQ(gPendingI2c[0].reg, 0x05u);  // COMMAND
    completeNextI2c(TEGRA_I2C_OK);
    EXPECT_EQ(gSyncI2cCalls, 0u);

    switch_pd_alt_stop();
    EXPECT_TRUE(loop->sources.empty());
    pd->release();
    loop->release();
}

TEST(PdAltModeAsync, LeaveAndStopDiscardStaleInFlightCompletionSafely)
{
    resetHarness();
    auto *pd = new IOService;
    auto *loop = new IOWorkLoop;

    const uint16_t dfpInserted =
        SWITCH_PD_ALT_STATUS1_INSERT | (SWITCH_PD_ALT_DATA_ROLE_DFP << SWITCH_PD_ALT_STATUS1_DR_SHIFT);
    switch_pd_alt_alert(pd, loop, &alwaysAtRest, SWITCH_PD_ALT_ALERT_CONTRACT, dfpInserted, true, false, false);
    ASSERT_EQ(gPendingI2c.size(), 1u);

    // Leaving mid-I2C bumps generation; completing the stale transfer must not start OUTGOING_VDM.
    switch_pd_alt_leave();
    completeNextI2c(TEGRA_I2C_OK, {0x00, 0x00});
    EXPECT_TRUE(gPendingI2c.empty());

    // Start another transfer and tear down via switch_pd_alt_stop() before completion arrives.
    switch_pd_alt_alert(pd, loop, &alwaysAtRest, SWITCH_PD_ALT_ALERT_CONTRACT, dfpInserted, true, false, false);
    ASSERT_EQ(gPendingI2c.size(), 1u);
    switch_pd_alt_stop();
    EXPECT_TRUE(loop->sources.empty());

    // Late completion after stop must not touch detached/freed timers or throw.
    ASSERT_NO_THROW(completeNextI2c(TEGRA_I2C_OK, {0x00, 0x00}));
    EXPECT_TRUE(gPendingI2c.empty());

    pd->release();
    loop->release();
}
