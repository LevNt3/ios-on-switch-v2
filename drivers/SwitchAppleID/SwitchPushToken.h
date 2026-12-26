// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

BOOL switch_appleid_activate_push_token(NSError **error);

#if SWITCH_APPLEID_TEST
void switch_push_token_reset_for_test(void);
#endif
