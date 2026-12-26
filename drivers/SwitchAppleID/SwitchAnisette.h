// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

BOOL switch_appleid_activate_anisette(NSError **error);
#if SWITCH_APPLEID_TEST
void switch_anisette_reset_for_test(void);
#endif
