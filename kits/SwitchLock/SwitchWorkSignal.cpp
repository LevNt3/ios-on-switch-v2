// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchWorkSignal.h"

OSDefineMetaClassAndStructors(SwitchWorkSignal, IOEventSource)

    SwitchWorkSignal *SwitchWorkSignal::withHandler(OSObject *owner, Handler handler, void *context)
{
    SwitchWorkSignal *sig = OSTypeAlloc(SwitchWorkSignal);
    if (!sig || !sig->init(owner)) {
        OSSafeReleaseNULL(sig);
        return nullptr;
    }
    sig->handler_ = handler;
    sig->context_ = context;
    return sig;
}

bool SwitchWorkSignal::checkForWork()
{
    const uint32_t bits = __atomic_exchange_n(&pending_, 0u, __ATOMIC_ACQ_REL);
    if (bits && handler_)
        handler_(context_, bits);
    // Return false so IOWorkLoop opens its gate between bursts; signalWorkAvailable() re-runs without sleeping.
    if (__atomic_load_n(&pending_, __ATOMIC_ACQUIRE) != 0u)
        signalWorkAvailable();
    return false;
}
