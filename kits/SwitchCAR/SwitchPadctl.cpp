// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchPadctl.h"
#include "../SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

namespace {
IOLock *gLock;

// The first user allocates it: PCIe, the XUDC and the host come up in no fixed order.
IOLock *padctlLock()
{
    IOLock *lock = switch_lazy_lock(gLock);
    if (__builtin_expect(!lock, 0))
        panic("SwitchPadctl: no memory for the pad controller lock");
    return lock;
}
}  // namespace

extern "C" IOLock *switch_padctl_lock(void)
{
    IOLock *lock = padctlLock();
    IOLockLock(lock);
    return lock;
}

extern "C" void switch_padctl_unlock(void)
{
    IOLockUnlock(__atomic_load_n(&gLock, __ATOMIC_ACQUIRE));
}

extern "C" void switch_padctl_modify(volatile uint8_t *padctl, uint32_t offset, uint32_t clear, uint32_t set)
{
    const SwitchPadctlLocked locked;
    switch_mmio_rmw32(padctl, offset, clear, set);
}
