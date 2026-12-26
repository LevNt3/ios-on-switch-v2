// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchUPHY.h"
#include <IOKit/IOLib.h>
#include "../../kits/SwitchLock/SwitchLazyLock.h"

namespace {
IOLock *gLock;
switch_uphy_listener gListener;
void *gContext;
bool gReady;

IOLock *lock()
{
    IOLock *lock = switch_lazy_lock(gLock);
    if (__builtin_expect(!lock, 0))
        panic("SwitchUPHY: no memory for lock");
    return lock;
}
}  // namespace

// NOLINTNEXTLINE(misc-const-correctness): kept in gContext for the listener, which owns what it points to
extern "C" void switch_uphy_listen(switch_uphy_listener listener, void *context)
{
    IOLock *l = lock();
    IOLockLock(l);
    gListener = listener;
    gContext = context;
    IOLockUnlock(l);
}

// The flag goes first: a lane user that takes its lane lock after the listener let go sees "not ready".
extern "C" void switch_uphy_announce(bool ready)
{
    IOLock *l = lock();
    IOLockLock(l);
    gReady = ready;
    const switch_uphy_listener listener = gListener;
    void *const context = gContext;
    IOLockUnlock(l);
    if (listener)
        listener(context, ready);
}

extern "C" bool switch_uphy_ready(void)
{
    IOLock *l = lock();
    IOLockLock(l);
    const bool ready = gReady;
    IOLockUnlock(l);
    return ready;
}

extern "C" void switch_uphy_lost(void)
{
    IOLock *l = lock();
    IOLockLock(l);
    gReady = false;
    IOLockUnlock(l);
}
