// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WORK_LOOP_H
#define SWITCH_WORK_LOOP_H

#if __has_include(<IOKit/IOWorkLoop.h>)
#include <IOKit/IOWorkLoop.h>
#endif

template <typename Body> inline IOReturn switch_run_on_workloop(IOWorkLoop *loop, OSObject *owner, Body &&body)
{
    auto *fn = &body;
    return loop->runAction(
        [](OSObject *, void *b, void *, void *, void *) -> IOReturn {
            (*static_cast<decltype(fn)>(b))();
            return kIOReturnSuccess;
        },
        owner, fn);
}

#endif
