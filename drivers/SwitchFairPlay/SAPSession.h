// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

extern NSErrorDomain const SwitchSAPErrorDomain;

@interface SwitchSAPSession : NSObject
- (instancetype)initWithLibraryDirectory:(NSString *)directory error:(NSError **)error;
- (instancetype)initWithLibraryDirectory:(NSString *)directory
                        storageDirectory:(NSString *)storageDirectory
                                   error:(NSError **)error;
- (BOOL)prepareWithError:(NSError **)error;
- (NSData *)signData:(NSData *)data error:(NSError **)error;
// Returns {"otp": NSData, "mid": NSData} for AMSAnisette's X-Apple-AMD / X-Apple-AMD-M headers,
// or nil with error when the device is not provisioned for anisette yet.
- (NSDictionary<NSString *, NSData *> *)anisetteWithType:(unsigned long)type error:(NSError **)error;
- (NSData *)startStoreProvisioning:(NSData *)spim sessionID:(uint32_t *)sessionOut error:(NSError **)error;
- (BOOL)finishStoreProvisioningWithSessionID:(uint32_t)sessionID
                                 settingInfo:(NSData *)settingInfo
                                transportKey:(NSData *)transportKey
                                      keyBag:(NSData *)keyBag
                                       error:(NSError **)error;
- (BOOL)eraseStoreProvisioningWithError:(NSError **)error;
- (NSDictionary<NSString *, NSString *> *)grandslamHeadersWithError:(NSError **)error;
@end
