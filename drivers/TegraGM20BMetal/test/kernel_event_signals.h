// SPDX-License-Identifier: MIT
// The kernel's side of a job's event signals for a facade test over the kernel model: with kernel events on, the driver
// puts a leased signal in its job (or releases it into the event's word) and raises nothing itself, so the value a CPU
// reader or a later wait sees is the kernel's to raise when the job completes.
#pragma once
#include "kernel_model.h"
#include "../SwitchSharedEvent.h"

namespace kernel_event_signals {

inline void raise(uint32_t port, uint64_t value)
{
    @autoreleasepool {
        SwitchSharedEvent *event = [[SwitchSharedEvent alloc] initWithMachPort:port];
        if (event.signaledValue < value)
            event.signaledValue = value;
    }
}

// Kernel events on, their signals delivered
inline void on()
{
    kernel_model::signalled.store(raise, std::memory_order_release);
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    kernel_model::model.kernelEvents = true;
}

}  // namespace kernel_event_signals
