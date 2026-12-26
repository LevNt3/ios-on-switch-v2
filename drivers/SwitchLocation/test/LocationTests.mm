// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchLocation.h"

#include <cassert>

static int g_original_calls;
static int g_deallocs;
static int g_bad_abi_calls;
static int g_super_calls;

@interface SwitchLocationFixtureSigner : NSObject
- (id)initInSilo:(id)silo;
@end

@implementation SwitchLocationFixtureSigner

- (id)initInSilo:(id)silo
{
    (void)silo;
    ++g_original_calls;
    return [super init];
}

- (void)dealloc
{
    ++g_deallocs;
}

@end

@interface SwitchLocationFixtureBadABI : NSObject
- (void)initInSilo:(int)silo;
@end

@implementation SwitchLocationFixtureBadABI

- (void)initInSilo:(int)silo
{
    (void)silo;
    ++g_bad_abi_calls;
}

@end

@interface SwitchLocationFixtureNoMethod : NSObject
@end

@implementation SwitchLocationFixtureNoMethod
@end

@interface SwitchLocationFixtureBase : NSObject
- (id)initInSilo:(id)silo;
@end

@implementation SwitchLocationFixtureBase

- (id)initInSilo:(id)silo
{
    (void)silo;
    ++g_super_calls;
    return [super init];
}

@end

@interface SwitchLocationFixtureSubclass : SwitchLocationFixtureBase
@end

@implementation SwitchLocationFixtureSubclass
@end

int main(void)
{
    @autoreleasepool {
        NSError *error = nil;
        assert(switch_location_activate_class(Nil, &error));
        assert(error == nil);
        assert(switch_location_activate_class([SwitchLocationFixtureNoMethod class], &error));
        assert(error == nil);

        assert(switch_location_activate_class([SwitchLocationFixtureSubclass class], &error));
        assert(error == nil);
        id inherited = [[SwitchLocationFixtureBase alloc] initInSilo:@"silo"];
        assert(inherited != nil);
        assert(g_super_calls == 1);

        assert(!switch_location_activate_class([SwitchLocationFixtureBadABI class], &error));
        assert(error != nil);
        SwitchLocationFixtureBadABI *bad = [[SwitchLocationFixtureBadABI alloc] init];
        [bad initInSilo:7];
        assert(g_bad_abi_calls == 1);

        error = nil;
        assert(switch_location_activate_class([SwitchLocationFixtureSigner class], &error));
        assert(error == nil);
        id result = nil;
        @autoreleasepool {
            result = [[SwitchLocationFixtureSigner alloc] initInSilo:@"silo"];
        }
        assert(result == nil);
        assert(g_original_calls == 0);
        assert(g_deallocs == 1);
    }
    return 0;
}
