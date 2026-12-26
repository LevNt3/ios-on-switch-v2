// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

bool switch_ctl_query_display_size(uint32_t *width, uint32_t *height);
int switch_ctl_cmd_screenshot(int argc, char **argv);
