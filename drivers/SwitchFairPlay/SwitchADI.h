// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>
#include <stdint.h>

@interface SwitchADI : NSObject
- (instancetype)initWithStorageDirectory:(NSString *)storageDirectory error:(NSError **)error;
- (NSDictionary<NSString *, NSData *> *)anisetteWithType:(unsigned long)type error:(NSError **)error;
- (NSData *)startStoreProvisioning:(NSData *)spim sessionID:(uint32_t *)sessionOut error:(NSError **)error;
- (BOOL)finishStoreProvisioningWithSessionID:(uint32_t)sessionID
                                 settingInfo:(NSData *)settingInfo
                                transportKey:(NSData *)transportKey
                                      keyBag:(NSData *)keyBag
                                       error:(NSError **)error;
- (BOOL)eraseStoreProvisioningWithError:(NSError **)error;
- (NSDictionary<NSString *, NSString *> *)grandslamHeadersWithError:(NSError **)error;
- (NSData *)sapExchange:(NSData *)input reset:(BOOL)reset state:(int32_t *)stateOut error:(NSError **)error;
- (NSData *)sapSign:(NSData *)data error:(NSError **)error;
- (void)sapTeardown;
@end
