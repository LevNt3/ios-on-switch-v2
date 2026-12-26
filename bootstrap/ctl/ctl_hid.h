// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include "drivers/SwitchTouch/SwitchHIDInjectABI.h"

bool switch_ctl_query_info(SwitchHIDInjectInfo *out);
int switch_ctl_cmd_tap(int argc, char **argv);
int switch_ctl_cmd_swipe(int argc, char **argv);
int switch_ctl_cmd_touch(int argc, char **argv);
int switch_ctl_cmd_button(int argc, char **argv);
int switch_ctl_cmd_key(int argc, char **argv);
int switch_ctl_cmd_text(int argc, char **argv);
