// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

BOOL switch_appleid_activate_mescal(NSError **error);
NSString *switch_mescal_user_agent_for_signed_request(NSString *existingUserAgent);
