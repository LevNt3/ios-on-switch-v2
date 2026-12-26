// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "steady_state.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

class SwitchSteadyStateTest : public testing::Test {
protected:
    NSString *root;
    SwitchSteadyStatePaths paths;

    void SetUp() override
    {
        root = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        NSFileManager *fm = NSFileManager.defaultManager;
        ASSERT_TRUE([fm createDirectoryAtPath:root withIntermediateDirectories:YES attributes:nil error:nil]);

        paths = {
            .journalPath = [root stringByAppendingPathComponent:@"Switch/app-registration.plist"],
            .appliedPath = [root stringByAppendingPathComponent:@"mobile/Library/applied.plist"],
            .statePath = [root stringByAppendingPathComponent:@"mobile/Library/state.plist"],
            .overlayApplications = [root stringByAppendingPathComponent:@"Switch/overlay/Applications"],
            .applications = [root stringByAppendingPathComponent:@"Applications"],
            .installerApp = [root stringByAppendingPathComponent:@"Applications/SwitchInstaller.app"],
            .internalDaemonRoot = [root stringByAppendingPathComponent:@"mobile/Containers/Data/InternalDaemon"],
            .migrationSentinel = [root stringByAppendingPathComponent:@"datamigrator/migrate"],
            .migrationMarker = [root stringByAppendingPathComponent:@"Switch/system-app-migration"],
            .migrationPrefs =
                [root stringByAppendingPathComponent:@"mobile/Library/Preferences/com.apple.migration.plist"],
            .osBuild = @"24B119",
        };
        for (NSString *dir in @[
                 [root stringByAppendingPathComponent:@"Switch"],
                 [root stringByAppendingPathComponent:@"mobile/Library/Preferences"],
                 [root stringByAppendingPathComponent:@"datamigrator"],
                 paths.overlayApplications,
                 paths.applications,
                 paths.internalDaemonRoot,
             ]) {
            ASSERT_TRUE([fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil]);
        }
        addOverlayApp(@"SwitchInstaller.app", @"com.brunostjohn.switch.installer");
        addLsStore(@"LS-DAEMON-UUID", @"com.apple.LaunchServices-1234-v2.csstore", @"store-v1");
        ASSERT_TRUE([[NSData data] writeToFile:paths.migrationMarker atomically:YES]);
        ASSERT_TRUE([@{@"LastSystemVersion" : @"24B119"} writeToFile:paths.migrationPrefs atomically:YES]);
    }

    void TearDown() override
    {
        [[NSFileManager defaultManager] removeItemAtPath:root error:nil];
    }

    void addOverlayApp(NSString *name, NSString *identifier)
    {
        NSFileManager *fm = NSFileManager.defaultManager;
        NSString *overlayApp = [paths.overlayApplications stringByAppendingPathComponent:name];
        NSString *visibleApp = [paths.applications stringByAppendingPathComponent:name];
        ASSERT_TRUE([fm createDirectoryAtPath:overlayApp withIntermediateDirectories:YES attributes:nil error:nil]);
        ASSERT_TRUE([fm createDirectoryAtPath:visibleApp withIntermediateDirectories:YES attributes:nil error:nil]);
        ASSERT_TRUE([@{@"CFBundleIdentifier" : identifier}
            writeToFile:[visibleApp stringByAppendingPathComponent:@"Info.plist"]
             atomically:YES]);
    }

    NSString *addLsStore(NSString *uuid, NSString *fileName, NSString *content)
    {
        NSString *caches = [[paths.internalDaemonRoot stringByAppendingPathComponent:uuid]
            stringByAppendingPathComponent:@"Library/Caches"];
        EXPECT_TRUE([[NSFileManager defaultManager] createDirectoryAtPath:caches
                                              withIntermediateDirectories:YES
                                                               attributes:nil
                                                                    error:nil]);
        NSString *store = [caches stringByAppendingPathComponent:fileName];
        EXPECT_TRUE([content writeToFile:store atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        return store;
    }

    void writeJournal(NSDictionary *journal)
    {
        ASSERT_TRUE([journal writeToFile:paths.journalPath atomically:YES]);
    }

    void writeApplied(NSArray<NSString *> *tokens)
    {
        ASSERT_TRUE([tokens writeToFile:paths.appliedPath atomically:YES]);
    }
};

TEST_F(SwitchSteadyStateTest, MatchesAfterSaveAndInvalidatesOnOverlayOrInstallerChange)
{
    NSArray<NSString *> *pruned = nil;
    EXPECT_FALSE(switch_steady_state_matches(&paths, &pruned));

    NSError *error = nil;
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_EQ(error, nil);
    EXPECT_TRUE(switch_steady_state_matches(&paths, &pruned));
    EXPECT_EQ(pruned, nil);

    // Adding an overlay app invalidates the stamp.
    addOverlayApp(@"Extra.app", @"com.brunostjohn.switch.extra");
    EXPECT_FALSE(switch_steady_state_matches(&paths, &pruned));
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_TRUE(switch_steady_state_matches(&paths, &pruned));

    // Replacing Info.plist invalidates the stamp.
    NSString *info =
        [[paths.applications stringByAppendingPathComponent:@"Extra.app"] stringByAppendingPathComponent:@"Info.plist"];
    NSDictionary *updatedInfo = @{@"CFBundleIdentifier" : @"com.brunostjohn.switch.extra", @"CFBundleVersion" : @"2"};
    ASSERT_TRUE([updatedInfo writeToFile:info atomically:YES]);
    EXPECT_FALSE(switch_steady_state_matches(&paths, &pruned));
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_TRUE(switch_steady_state_matches(&paths, &pruned));

    // Removing SwitchInstaller.app invalidates the stamp.
    ASSERT_TRUE([[NSFileManager defaultManager] removeItemAtPath:paths.installerApp error:nil]);
    ASSERT_TRUE([[NSFileManager defaultManager]
        removeItemAtPath:[paths.overlayApplications stringByAppendingPathComponent:@"SwitchInstaller.app"]
                   error:nil]);
    EXPECT_FALSE(switch_steady_state_matches(&paths, &pruned));
}

TEST_F(SwitchSteadyStateTest, InvalidatesOnPendingJournalAndPrunesStaleAppliedTokens)
{
    NSError *error = nil;
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    writeJournal(@{
        @"Register" : @{
            @"/Applications/SwitchInstaller.app" : @{
                @"BundleIdentifier" : @"com.brunostjohn.switch.installer",
                @"Token" : @"TOK-1",
            },
        },
    });
    NSArray<NSString *> *pruned = nil;
    EXPECT_FALSE(switch_steady_state_matches(&paths, &pruned));

    writeApplied(@[ @"TOK-1" ]);
    EXPECT_TRUE(switch_steady_state_matches(&paths, &pruned));
    EXPECT_EQ(pruned, nil);

    // Once deploy deletes the journal, fast-path still matches and reports stale tokens to prune.
    ASSERT_TRUE([[NSFileManager defaultManager] removeItemAtPath:paths.journalPath error:nil]);
    EXPECT_TRUE(switch_steady_state_matches(&paths, &pruned));
    ASSERT_NE(pruned, nil);
    EXPECT_EQ(pruned.count, 0u);
}

TEST_F(SwitchSteadyStateTest, InvalidatesOnLsStoreRebuildMigrationOrBuildChange)
{
    NSError *error = nil;
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_TRUE(switch_steady_state_matches(&paths, nullptr));

    // Active DataMigrator sentinel disables fast path.
    ASSERT_TRUE([[NSData data] writeToFile:paths.migrationSentinel atomically:YES]);
    EXPECT_FALSE(switch_steady_state_matches(&paths, nullptr));
    ASSERT_TRUE([[NSFileManager defaultManager] removeItemAtPath:paths.migrationSentinel error:nil]);
    EXPECT_TRUE(switch_steady_state_matches(&paths, nullptr));

    // OS build change invalidates stamp.
    paths.osBuild = @"24B120";
    EXPECT_FALSE(switch_steady_state_matches(&paths, nullptr));
    paths.osBuild = @"24B119";
    EXPECT_TRUE(switch_steady_state_matches(&paths, nullptr));

    // Updated com.apple.migration.plist invalidates stamp.
    NSDictionary *updatedMigration =
        @{@"LastSystemVersion" : @"24B119",
          @"DMUserDataDisposition" : @{@"SyntheticDidUpgrade" : @YES}};
    ASSERT_TRUE([updatedMigration writeToFile:paths.migrationPrefs atomically:YES]);
    EXPECT_FALSE(switch_steady_state_matches(&paths, nullptr));
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_TRUE(switch_steady_state_matches(&paths, nullptr));

    // Wiping or rebuilding LaunchServices .csstore invalidates stamp.
    NSString *store = [[paths.internalDaemonRoot stringByAppendingPathComponent:@"LS-DAEMON-UUID"]
        stringByAppendingPathComponent:@"Library/Caches/com.apple.LaunchServices-1234-v2.csstore"];
    ASSERT_TRUE([[NSFileManager defaultManager] removeItemAtPath:store error:nil]);
    EXPECT_FALSE(switch_steady_state_matches(&paths, nullptr));
    EXPECT_FALSE(switch_steady_state_save(&paths, &error));  // refuses to stamp without an LS store anchor

    // Recreated .csstore gets a new inode/birthtime, so the old saved stamp still does not match.
    addLsStore(@"LS-DAEMON-UUID", @"com.apple.LaunchServices-1234-v2.csstore", @"store-v2");
    EXPECT_FALSE(switch_steady_state_matches(&paths, nullptr));
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_TRUE(switch_steady_state_matches(&paths, nullptr));
}

TEST_F(SwitchSteadyStateTest, MissingOverlayMatchesEmptyWhileUnreadableOverlayFailsClosed)
{
    NSFileManager *fm = NSFileManager.defaultManager;
    ASSERT_TRUE([fm removeItemAtPath:paths.overlayApplications error:nil]);
    NSError *error = nil;
    ASSERT_TRUE(switch_steady_state_save(&paths, &error));
    EXPECT_TRUE(switch_steady_state_matches(&paths, nullptr));

    // Non-directory at overlayApplications must fail closed.
    ASSERT_TRUE([[NSData data] writeToFile:paths.overlayApplications atomically:YES]);
    EXPECT_FALSE(switch_steady_state_matches(&paths, nullptr));
}
