// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

typedef NS_ENUM(NSInteger, SwitchAdHocSignResult) {
    SwitchAdHocSignFailed = 0,
    SwitchAdHocSignSigned = 1,
    SwitchAdHocSignSkipped = 2,
};

SwitchAdHocSignResult switch_ad_hoc_sign_file(NSURL *fileURL, NSString *identifier, NSError **error);
BOOL switch_ad_hoc_sign_bundle(NSURL *bundleRoot, NSString *rootExecutableName, NSString *rootIdentifier,
                               NSError **error);
