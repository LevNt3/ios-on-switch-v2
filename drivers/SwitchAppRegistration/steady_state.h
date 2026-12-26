// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

struct SwitchSteadyStatePaths {
    NSString *journalPath;
    NSString *appliedPath;
    NSString *statePath;
    NSString *overlayApplications;
    NSString *applications;
    NSString *installerApp;
    NSString *internalDaemonRoot;
    NSString *migrationSentinel;
    NSString *migrationMarker;
    NSString *migrationPrefs;
    NSString *osBuild;
};

NSDictionary *switch_steady_state_compute(const SwitchSteadyStatePaths *paths);
BOOL switch_steady_state_matches(const SwitchSteadyStatePaths *paths, NSArray<NSString *> **prunedApplied);
BOOL switch_steady_state_save(const SwitchSteadyStatePaths *paths, NSError **error);
