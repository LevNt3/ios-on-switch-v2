// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOReturn.h>

inline IOReturn switch_errno_to_ioreturn(int err, IOReturn fallback = kIOReturnError)
{
    switch (err) {
    case 0:
        return kIOReturnSuccess;
    case -12:
        return kIOReturnNoMemory;
    case -22:
        return kIOReturnBadArgument;
    case -60:
        return kIOReturnTimeout;
    case -19:
        return kIOReturnNotReady;
    case -95:
        return kIOReturnUnsupported;
    case -125:
        return kIOReturnAborted;
    default:
        return fallback;
    }
}
