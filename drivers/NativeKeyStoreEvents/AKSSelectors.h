// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

#include "AKSKeyWrap.h"

namespace aks {

constexpr uint32_t kReturnSuccess = 0;

constexpr uint32_t kSelOpen = 0, kSelLockState = 7, kSelLockDevice = 8, kSelWrapKey = 10, kSelUnwrapKey = 11,
                   kSelGetSystem = 14, kSelDeviceState = 17, kSelGetBagUUID = 23, kSelGetConfiguration = 31,
                   kSelLockDeviceNow = 32, kSelExtendedDeviceState = 35, kSelGeneration = 40, kSelAssertPromote = 100,
                   kSelNotifyStateSet = 102, kSelNotifyStateIsSet = 103, kSelSeSupportInRecovery = 107,
                   kSelPrewarm = 115, kSelMementoState = 139;

struct SimpleDispatch {
    bool handled;
    uint32_t result;
};

inline SimpleDispatch dispatchSimpleSelector(uint32_t selector, uint32_t scalarInputCount, uint32_t *scalarOutputCount,
                                             uint64_t *scalarOutput, uint32_t *notifyState)
{
    if (!scalarOutputCount || !notifyState)
        return {true, kReturnBadArgument};
    switch (selector) {
    case kSelOpen:
    case 4:
    case 5:
    case kSelLockDevice:
    case 9:
    case 12:
    case 13:
    case 26:
    case 27:
    case kSelLockDeviceNow:
    case 55:
    case kSelAssertPromote:
    case 101:
    case kSelPrewarm:
        *scalarOutputCount = 0;
        return {true, kReturnSuccess};
    case kSelGeneration:
        if (*scalarOutputCount >= 1) {
            if (!scalarOutput)
                return {true, kReturnBadArgument};
            scalarOutput[0] = 0;
            *scalarOutputCount = 1;
        }
        return {true, kReturnSuccess};
    case kSelNotifyStateSet:
        __atomic_store_n(notifyState, 1u, __ATOMIC_RELEASE);
        *scalarOutputCount = 0;
        return {true, kReturnSuccess};
    case kSelNotifyStateIsSet:
        if (*scalarOutputCount < 1 || !scalarOutput)
            return {true, kReturnBadArgument};
        scalarOutput[0] = __atomic_load_n(notifyState, __ATOMIC_ACQUIRE);
        *scalarOutputCount = 1;
        return {true, kReturnSuccess};
    case kSelSeSupportInRecovery:
        if (scalarInputCount != 0 || *scalarOutputCount != 1 || !scalarOutput)
            return {true, kReturnBadArgument};
        scalarOutput[0] = 0;
        return {true, kReturnSuccess};
    default:
        return {false, kReturnUnsupported};
    }
}

inline bool shouldReleaseAsyncReference(uint32_t result, bool hasWakePort)
{
    return result == kReturnSuccess && hasWakePort;
}

}  // namespace aks
