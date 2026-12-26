// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

NSData *switch_sap_client_request(uint32_t opcode, NSData *data, NSError **error);
NSData *switch_sap_client_sign(NSData *data, NSError **error);
// Returns {"otp": NSData, "mid": NSData} for X-Apple-AMD / X-Apple-AMD-M, or nil on error.
NSDictionary<NSString *, NSData *> *switch_sap_client_anisette(unsigned long type, NSError **error);
NSData *switch_sap_client_store_provision_start(NSData *spim, uint32_t *sessionID, NSError **error);
BOOL switch_sap_client_store_provision_finish(uint32_t sessionID, NSData *settingInfo, NSData *transportKey,
                                              NSData *keyBag, NSError **error);
BOOL switch_sap_client_store_erase(NSError **error);
NSDictionary<NSString *, NSString *> *switch_sap_client_grandslam(NSError **error);
