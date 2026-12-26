// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#if DEVELOPMENT || DEBUG
#include <IOKit/IOReturn.h>
#include <mach/mach_types.h>
#include <stdint.h>
#include "SwitchHID.h"

class IOService;
class IOUserClient;

bool switch_hid_has_event_driver(IOService *device);

void switch_hid_inject_register_device(SwitchHIDKind kind, IOService *device);
void switch_hid_inject_unregister_device(const IOService *device);
IOReturn switch_hid_inject_open(IOService *device, task_t task, void *security, uint32_t type, IOUserClient **handler);
#endif
