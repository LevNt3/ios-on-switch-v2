// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WLAN_USER_CLIENT_H
#define SWITCH_WLAN_USER_CLIENT_H

#include <IOKit/IOCommandGate.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <stdint.h>
#include "awdl/awdl_apple80211.h"

class SwitchIO80211UserClient;

using swlan_iouc_get_fn = int (*)(void *ctx, int32_t type, int32_t *val, void *out, uint32_t *len, uint32_t capacity);
using swlan_iouc_set_fn = int (*)(void *ctx, int32_t type, int32_t *val, void *data, uint32_t len);
using swlan_iouc_monitor_start_fn = void (*)(void *ctx, SwitchIO80211UserClient *client);

struct SwitchIO80211EventHub {
    SwitchIO80211UserClient *head = nullptr;
    swlan_iouc_get_fn passthroughGet = nullptr;
    swlan_iouc_set_fn passthroughSet = nullptr;
    swlan_iouc_monitor_start_fn onMonitorStart = nullptr;
    void *ctx = nullptr;
    const char *logTag = "en0";

    void broadcast(uint32_t event, const char *ifname, const void *payload, uint32_t len);
    void postToClient(SwitchIO80211UserClient *client, uint32_t event, const char *ifname, const void *payload,
                      uint32_t len);
};

// Multi-client IO80211 user client: each connection owns its own 64 KiB event ring (type 1), 4 KiB state page
// (type 2), and OSAsyncReference64 wake-up, serialized on netLoop via IOCommandGate with no IOLock.
// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs external linkage
class SwitchIO80211UserClient : public IOUserClient {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchIO80211UserClient);

public:
    static IOReturn openClient(IOService *provider, SwitchIO80211EventHub *hub, task_t owningTask, void *securityID,
                               UInt32 type, OSDictionary *properties, IOUserClient **handler);

    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

private:
    friend struct SwitchIO80211EventHub;

    static IOReturn attachGated(OSObject *owner, void *a0, void *, void *, void *);
    static IOReturn detachGated(OSObject *owner, void *a0, void *, void *, void *);
    static IOReturn ensureRingGated(OSObject *owner, void *a0, void *a1, void *, void *);
    static IOReturn startMonitorGated(OSObject *owner, void *a0, void *a1, void *, void *);
    static IOReturn stopMonitorGated(OSObject *owner, void *a0, void *, void *, void *);
    static IOReturn armAsyncGated(OSObject *owner, void *a0, void *a1, void *, void *);

    IOReturn allocatePendingRings(class IOBufferMemoryDescriptor *&ring, class IOBufferMemoryDescriptor *&state) const;
    IOReturn installRingsLocked(class IOBufferMemoryDescriptor *&ring, class IOBufferMemoryDescriptor *&state);
    void stopLocked();
    void deliverLocked(uint32_t event, const char *ifname, const void *payload, uint32_t len);
    IOReturn passthrough(IOExternalMethodArguments *arguments);

    SwitchIO80211EventHub *hub_ = nullptr;
    SwitchIO80211UserClient *next_ = nullptr;
    bool registered_ = false;
    bool monitoring_ = false;
    bool asyncArmed_ = false;
    class IOBufferMemoryDescriptor *ringMem_ = nullptr;
    class IOBufferMemoryDescriptor *stateMem_ = nullptr;
    a80211_ring ring_ = {};
    OSAsyncReference64 asyncRef_ = {};
};

namespace swlan::net {

IOWorkLoop *ensure_net_loop();
IOWorkLoop *net_loop();
IOCommandGate *net_gate();
SwitchIO80211EventHub *awdl_event_hub();
void register_awdl_net_handler(void (*fn)(void *), void *ctx);
void signal_awdl_net();
IOReturn en0_new_user_client(IOService *provider, task_t owningTask, void *securityID, UInt32 type,
                             IOUserClient **handler);

}  // namespace swlan::net

#endif
