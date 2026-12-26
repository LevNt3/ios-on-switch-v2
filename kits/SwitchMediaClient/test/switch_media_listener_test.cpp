// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOKitLib.h>
#include <IOKit/OSMessageNotification.h>
#include <dispatch/dispatch.h>
#include <gtest/gtest.h>
#include <mach/mach.h>
#include <cstring>
#include <vector>
#include "kits/SwitchMediaClient/SwitchMediaListener.h"

namespace {
mach_port_t gRegistered = MACH_PORT_NULL;
mach_port_t gLastPort = MACH_PORT_NULL;
kern_return_t gRegisterResult = KERN_SUCCESS;

struct Event {
    IOReturn result;
    uint32_t a0, a1, a2;
    bool fromWait;
};

struct State {
    std::vector<Event> events;
    dispatch_semaphore_t sem;
};

struct __attribute__((packed)) Msg3 {
    mach_msg_header_t header;
    mach_msg_size_t size;
    natural_t type;
    io_user_reference_t reference[kOSAsyncRef64Count];
    IOReturn result;
    io_user_reference_t arguments[3];
};

void onMsg(void *extra, IOReturn result, const io_user_reference_t *args)
{
    auto *state = *static_cast<State **>(extra);
    state->events.push_back({result, static_cast<uint32_t>(args[0]), static_cast<uint32_t>(args[1]),
                             static_cast<uint32_t>(args[2]), false});
    dispatch_semaphore_signal(state->sem);
}

void onWait(SwitchMediaListener *l, void *extra, uint32_t fence, SwitchMediaRange range, const void *)
{
    auto *state = *static_cast<State **>(extra);
    if (!switch_media_listener_stopped(l)) {
        state->events.push_back({kIOReturnSuccess, fence, range.handle, range.length, true});
        dispatch_semaphore_signal(state->sem);
    }
}

void sendMsg3(IOReturn result, uint32_t a0, uint32_t a1, uint32_t a2)
{
    Msg3 m = {};
    m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    m.header.msgh_size = sizeof(m);
    m.header.msgh_remote_port = gRegistered;
    m.header.msgh_id = kOSNotificationMessageID;
    m.size = sizeof(IOReturn) + sizeof(m.arguments);
    m.type = kIOAsyncCompletionNotificationType;
    m.result = result;
    m.arguments[0] = a0;
    m.arguments[1] = a1;
    m.arguments[2] = a2;

    union {
        mach_msg_header_t header;
        uint8_t bytes[sizeof(Msg3)];
    } aligned;

    memcpy(aligned.bytes, &m, sizeof(m));
    EXPECT_EQ(
        mach_msg(&aligned.header, MACH_SEND_MSG, sizeof(m), 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL),
        MACH_MSG_SUCCESS);
}
}  // namespace

extern "C" kern_return_t IOConnectSetNotificationPort(io_connect_t, uint32_t, mach_port_t port, uintptr_t)
{
    gLastPort = port;
    if (gRegisterResult == KERN_SUCCESS)
        gRegistered = port;
    return gRegisterResult;
}

TEST(SwitchMediaListener, DeliversMessagesOnMachPort)
{
    gRegistered = MACH_PORT_NULL;
    gLastPort = MACH_PORT_NULL;
    gRegisterResult = KERN_SUCCESS;

    State state = {{}, dispatch_semaphore_create(0)};
    State *statePtr = &state;
    dispatch_queue_t queue = dispatch_queue_create("com.brunostjohn.switch.media.listener-test", DISPATCH_QUEUE_SERIAL);
    const SwitchMediaListenerConfig cfg = {"TEST", "ENG", "TestEng", 0x1234, 3, onMsg, onWait, &statePtr,
                                           sizeof(statePtr)};
    SwitchMediaListener *l = switch_media_listener_start(1, queue, &cfg);
    ASSERT_NE(l, nullptr);
    ASSERT_TRUE(switch_media_listener_on_port(l));

    switch_media_listener_submitted(l, 10, {1, 0, 56, 0}, nullptr);
    sendMsg3(kIOReturnSuccess, 10, 0, 99);
    ASSERT_EQ(dispatch_semaphore_wait(state.sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), 0);
    switch_media_listener_stop(l);

    ASSERT_EQ(state.events.size(), 1u);
    EXPECT_FALSE(state.events[0].fromWait);
    EXPECT_EQ(state.events[0].a0, 10u);
    EXPECT_EQ(state.events[0].a2, 99u);
    dispatch_release(state.sem);
    dispatch_release(queue);
}

TEST(SwitchMediaListener, RefusedPortReleasesReceiveRightAndUsesWaitFallback)
{
    gRegistered = MACH_PORT_NULL;
    gLastPort = MACH_PORT_NULL;
    gRegisterResult = kIOReturnNotPermitted;

    State state = {{}, dispatch_semaphore_create(0)};
    State *statePtr = &state;
    dispatch_queue_t queue = dispatch_queue_create("com.brunostjohn.switch.media.fallback-test", DISPATCH_QUEUE_SERIAL);
    const SwitchMediaListenerConfig cfg = {"TEST", "ENG", "TestEng", 0x1234, 3, onMsg, onWait, &statePtr,
                                           sizeof(statePtr)};
    SwitchMediaListener *l = switch_media_listener_start(1, queue, &cfg);
    ASSERT_NE(l, nullptr);
    ASSERT_FALSE(switch_media_listener_on_port(l));
    ASSERT_NE(gLastPort, MACH_PORT_NULL);

    mach_port_type_t type = 0;
    EXPECT_EQ(mach_port_type(mach_task_self(), gLastPort, &type), KERN_INVALID_NAME);

    switch_media_listener_submitted(l, 77, {9, 0, 64, 0}, nullptr);
    ASSERT_EQ(dispatch_semaphore_wait(state.sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), 0);
    switch_media_listener_stop(l);

    ASSERT_EQ(state.events.size(), 1u);
    EXPECT_TRUE(state.events[0].fromWait);
    EXPECT_EQ(state.events[0].a0, 77u);
    EXPECT_EQ(state.events[0].a1, 9u);
    EXPECT_EQ(state.events[0].a2, 64u);
    dispatch_release(state.sem);
    dispatch_release(queue);
}
