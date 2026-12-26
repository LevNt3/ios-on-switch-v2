// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

BOOL switch_appleid_activate_itunescloud(NSError **error);

#if SWITCH_APPLEID_TEST
void switch_itunescloud_reset_for_test(void);
#endif
