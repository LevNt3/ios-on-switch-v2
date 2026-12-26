// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchActivation.h"
#import "../SwitchImageRebind.h"

#include <cassert>
#include <cstdint>
#include <cstring>

static int g_fallback_calls;
static int g_device_calls;
static int g_bad_device_calls;
static int g_gestalt_copy_calls;
static int g_gestalt_bool_calls;
static int g_gestalt_ma_copy_calls;
static int g_gestalt_ma_bool_calls;
static int g_bad_gestalt_calls;

static CFTypeRef fake_mg_copy_answer(CFStringRef key)
{
    ++g_fallback_calls;
    return CFRetain(key);
}

static CFTypeRef fake_mg_replacement(CFStringRef key)
{
    return CFRetain(key);
}

static CFTypeRef fake_other_symbol(CFStringRef key)
{
    return key;
}

@interface SwitchActivationFixtureDevice : NSObject
- (BOOL)should_hactivate;
@end

@implementation SwitchActivationFixtureDevice

- (BOOL)should_hactivate
{
    ++g_device_calls;
    return NO;
}

@end

@interface SwitchActivationFixtureBadDevice : NSObject
- (NSString *)should_hactivate;
@end

@implementation SwitchActivationFixtureBadDevice

- (NSString *)should_hactivate
{
    ++g_bad_device_calls;
    return @"no";
}

@end

@interface SwitchActivationFixtureGestalt : NSObject
- (id)copyAnswer:(NSString *)key;
- (BOOL)getBoolAnswer:(NSString *)key;
@end

@implementation SwitchActivationFixtureGestalt

- (id)copyAnswer:(NSString *)key
{
    ++g_gestalt_copy_calls;
    return [NSString stringWithFormat:@"orig:%@", key];
}

- (BOOL)getBoolAnswer:(NSString *)key
{
    ++g_gestalt_bool_calls;
    return [key isEqualToString:@"HasSomething"];
}

@end

@interface SwitchActivationFixtureGestaltMA : NSObject
- (id)copyAnswer:(NSString *)key;
- (BOOL)getBoolAnswer:(NSString *)key;
@end

@implementation SwitchActivationFixtureGestaltMA

- (id)copyAnswer:(NSString *)key
{
    ++g_gestalt_ma_copy_calls;
    return [NSString stringWithFormat:@"ma:%@", key];
}

- (BOOL)getBoolAnswer:(NSString *)key
{
    ++g_gestalt_ma_bool_calls;
    return [key isEqualToString:@"HasMA"];
}

@end

@interface SwitchActivationFixtureBadGestalt : NSObject
- (int)copyAnswer:(NSString *)key;
@end

@implementation SwitchActivationFixtureBadGestalt

- (int)copyAnswer:(NSString *)key
{
    (void)key;
    ++g_bad_gestalt_calls;
    return 7;
}

@end

@interface MobileActivationDaemon : NSObject
- (void)getActivationStateWithCompletionBlock:(void (^)(NSDictionary *, NSError *))completion;
@end

@implementation MobileActivationDaemon

- (void)getActivationStateWithCompletionBlock:(void (^)(NSDictionary *, NSError *))completion
{
    if (completion)
        completion(@{@"Value" : @"Activated"}, nil);
}

@end

struct SyntheticGotImage {
    struct mach_header_64 header;
    struct segment_command_64 segment;
    struct section_64 section;
};

static int cf_int_value(CFTypeRef value)
{
    assert(value != nullptr);
    assert(CFGetTypeID(value) == CFNumberGetTypeID());
    int out = -1;
    assert(CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberIntType, &out));
    return out;
}

static void test_gestalt_hooks(void)
{
    int forced = -1;
    assert(!switch_activation_forced_answer(reinterpret_cast<CFStringRef>(@42), &forced));

    NSError *error = nil;
    assert(switch_activation_activate_gestalt_class(Nil, &error));
    assert(error == nil);

    assert(!switch_activation_activate_gestalt_class([SwitchActivationFixtureBadGestalt class], &error));
    assert(error != nil);
    SwitchActivationFixtureBadGestalt *badGestalt = [[SwitchActivationFixtureBadGestalt alloc] init];
    assert([badGestalt copyAnswer:@"CertificateProductionStatus"] == 7);
    assert(g_bad_gestalt_calls == 1);

    switch_activation_reset_for_test();
    error = nil;
    assert(switch_activation_activate_gestalt_class([SwitchActivationFixtureGestalt class], &error));
    assert(error == nil);
    assert(switch_activation_activate_gestalt_class([SwitchActivationFixtureGestaltMA class], &error));
    assert(error == nil);

    SwitchActivationFixtureGestalt *hlpr = [[SwitchActivationFixtureGestalt alloc] init];
    assert([[hlpr copyAnswer:@"CertificateProductionStatus"] isEqual:@0]);
    assert([[hlpr copyAnswer:@"EffectiveProductionStatusAp"] isEqual:@0]);
    assert([[hlpr copyAnswer:@"CertificateSecurityMode"] isEqual:@1]);
    assert([[hlpr copyAnswer:@"EffectiveSecurityModeSEP"] isEqual:@1]);
    assert(g_gestalt_copy_calls == 0);
    assert([[hlpr copyAnswer:@"ProductType"] isEqualToString:@"orig:ProductType"]);
    assert(g_gestalt_copy_calls == 1);

    assert([hlpr getBoolAnswer:@"CertificateProductionStatus"] == NO);
    assert([hlpr getBoolAnswer:@"EffectiveProductionStatusAp"] == NO);
    assert([hlpr getBoolAnswer:@"CertificateSecurityMode"] == YES);
    assert([hlpr getBoolAnswer:@"EffectiveSecurityModeSEP"] == YES);
    assert(g_gestalt_bool_calls == 0);
    assert([hlpr getBoolAnswer:@"HasSomething"] == YES);
    assert(g_gestalt_bool_calls == 1);

    SwitchActivationFixtureGestaltMA *ma = [[SwitchActivationFixtureGestaltMA alloc] init];
    assert([[ma copyAnswer:@"CertificateProductionStatus"] isEqual:@0]);
    assert([[ma copyAnswer:@"EffectiveSecurityModeSEP"] isEqual:@1]);
    assert(g_gestalt_ma_copy_calls == 0);
    assert([[ma copyAnswer:@"ProductType"] isEqualToString:@"ma:ProductType"]);
    assert(g_gestalt_ma_copy_calls == 1);

    assert([ma getBoolAnswer:@"EffectiveProductionStatusAp"] == NO);
    assert([ma getBoolAnswer:@"CertificateSecurityMode"] == YES);
    assert(g_gestalt_ma_bool_calls == 0);
    assert([ma getBoolAnswer:@"HasMA"] == YES);
    assert(g_gestalt_ma_bool_calls == 1);
}

static void test_main_image_got_rebind(void)
{
    vm_address_t page = 0;
    kern_return_t kr = vm_allocate(mach_task_self(), &page, vm_page_size, VM_FLAGS_ANYWHERE);
    assert(kr == KERN_SUCCESS);
    auto *slots = reinterpret_cast<void **>(page);
    slots[0] = reinterpret_cast<void *>(fake_mg_copy_answer);
    slots[1] = reinterpret_cast<void *>(fake_other_symbol);
    kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
    assert(kr == KERN_SUCCESS);

    SyntheticGotImage image{};
    image.header.magic = MH_MAGIC_64;
    image.header.ncmds = 1;
    image.header.sizeofcmds = sizeof(image.segment) + sizeof(image.section);
    image.segment.cmd = LC_SEGMENT_64;
    image.segment.cmdsize = sizeof(image.segment) + sizeof(image.section);
    std::memcpy(image.segment.segname, "__DATA_CONST", sizeof("__DATA_CONST"));
    image.segment.nsects = 1;
    std::memcpy(image.section.sectname, "__got", sizeof("__got"));
    std::memcpy(image.section.segname, "__DATA_CONST", sizeof("__DATA_CONST"));
    image.section.addr = static_cast<uint64_t>(page);
    image.section.size = 2 * sizeof(void *);
    image.section.flags = S_NON_LAZY_SYMBOL_POINTERS;

    size_t failed = 99;
    size_t rebound = switch_rebind_image_got(reinterpret_cast<const struct mach_header *>(&image.header), 0,
                                             reinterpret_cast<void *>(fake_mg_copy_answer),
                                             reinterpret_cast<void *>(fake_mg_replacement), &failed);
    assert(rebound == 1);
    assert(failed == 0);
    assert(switch_strip_fn_ptr(slots[0]) == switch_strip_fn_ptr(reinterpret_cast<void *>(fake_mg_replacement)));
    assert(switch_strip_fn_ptr(slots[1]) == switch_strip_fn_ptr(reinterpret_cast<void *>(fake_other_symbol)));

    vm_prot_t prot = 0;
    bool queried = switch_query_page_protection(page, &prot);
    assert(queried);
    assert(prot == VM_PROT_READ);

    kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE);
    assert(kr == KERN_SUCCESS);
    slots[0] = reinterpret_cast<void *>(fake_mg_copy_answer);
    std::memcpy(image.segment.segname, "__DATA", sizeof("__DATA"));
    rebound = switch_rebind_image_got(reinterpret_cast<const struct mach_header *>(&image.header), 0,
                                      reinterpret_cast<void *>(fake_mg_copy_answer),
                                      reinterpret_cast<void *>(fake_mg_replacement), &failed);
    assert(rebound == 1);
    assert(failed == 0);
    assert(switch_strip_fn_ptr(slots[0]) == switch_strip_fn_ptr(reinterpret_cast<void *>(fake_mg_replacement)));
    queried = switch_query_page_protection(page, &prot);
    assert(queried);
    assert((prot & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE));

    slots[0] = reinterpret_cast<void *>(fake_mg_copy_answer);
    image.header.flags = kSwitchMachHeaderInCacheFlag;
    rebound = switch_rebind_image_got(reinterpret_cast<const struct mach_header *>(&image.header), 0,
                                      reinterpret_cast<void *>(fake_mg_copy_answer),
                                      reinterpret_cast<void *>(fake_mg_replacement), &failed);
    assert(rebound == 0);
    assert(failed == 0);
    assert(switch_strip_fn_ptr(slots[0]) == switch_strip_fn_ptr(reinterpret_cast<void *>(fake_mg_copy_answer)));

    kr = vm_deallocate(mach_task_self(), page, vm_page_size);
    assert(kr == KERN_SUCCESS);
}

int main(void)
{
    @autoreleasepool {
        CFTypeRef answer =
            switch_activation_copy_answer(CFSTR("CertificateProductionStatus"), YES, fake_mg_copy_answer);
        assert(cf_int_value(answer) == 0);
        CFRelease(answer);

        answer = switch_activation_copy_answer(CFSTR("EffectiveProductionStatusAp"), YES, fake_mg_copy_answer);
        assert(cf_int_value(answer) == 0);
        CFRelease(answer);

        answer = switch_activation_copy_answer(CFSTR("CertificateSecurityMode"), YES, fake_mg_copy_answer);
        assert(cf_int_value(answer) == 1);
        CFRelease(answer);

        answer = switch_activation_copy_answer(CFSTR("EffectiveSecurityModeSEP"), YES, fake_mg_copy_answer);
        assert(cf_int_value(answer) == 1);
        CFRelease(answer);
        assert(g_fallback_calls == 0);

        answer = switch_activation_copy_answer(CFSTR("CertificateProductionStatus"), NO, fake_mg_copy_answer);
        assert(CFEqual(answer, CFSTR("CertificateProductionStatus")));
        CFRelease(answer);
        assert(g_fallback_calls == 1);

        answer = switch_activation_copy_answer(CFSTR("ProductType"), YES, fake_mg_copy_answer);
        assert(CFEqual(answer, CFSTR("ProductType")));
        CFRelease(answer);
        assert(g_fallback_calls == 2);

        NSError *error = nil;
        assert(switch_activation_activate_class(Nil, &error));
        assert(error == nil);

        assert(!switch_activation_activate_class([SwitchActivationFixtureBadDevice class], &error));
        assert(error != nil);
        SwitchActivationFixtureBadDevice *badDevice = [[SwitchActivationFixtureBadDevice alloc] init];
        assert([[badDevice should_hactivate] isEqualToString:@"no"]);
        assert(g_bad_device_calls == 1);

        error = nil;
        assert(switch_activation_activate_class([SwitchActivationFixtureDevice class], &error));
        assert(error == nil);

        SwitchActivationFixtureDevice *device = [[SwitchActivationFixtureDevice alloc] init];
        assert([device should_hactivate] == YES);
        assert(g_device_calls == 0);

        error = nil;
        assert(switch_activation_activate(&error));
        assert(error == nil);
        MobileActivationDaemon *daemon = [[MobileActivationDaemon alloc] init];
        __block NSDictionary *seenDict = nil;
        __block NSError *seenError = [NSError errorWithDomain:@"sentinel" code:1 userInfo:nil];
        [daemon getActivationStateWithCompletionBlock:^(NSDictionary *reply, NSError *err) {
            seenDict = reply;
            seenError = err;
        }];
        assert([seenDict isKindOfClass:NSDictionary.class]);
        assert([seenDict[@"Value"] isEqualToString:@"Activated"]);
        assert(seenError == nil);

        test_gestalt_hooks();
        test_main_image_got_rebind();
    }
    return 0;
}
