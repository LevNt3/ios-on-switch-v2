// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_DISPLAYPORT_TEST_PD_ALT_MODE_STUBS_H
#define SWITCH_DISPLAYPORT_TEST_PD_ALT_MODE_STUBS_H

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestLog.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

class IOService : public OSObject {};

#define SWITCH_TEST_REQUIRE_ATTACHED_TIMER 1
#include "kits/SwitchTestStubs/SwitchTestIOKit.h"

#endif
