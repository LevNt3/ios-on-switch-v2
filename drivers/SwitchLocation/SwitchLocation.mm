// SPDX-License-Identifier: BSD-2-Clause-Patent
// -[CLMescalSigner initInSilo:] blocks locationd's silo waiting on fairplayd, which has no
// FairPlayIOKitUserClient on this port; returning nil matches locationd's own SAP-init failure
// path (contract identified by frxncyyy/ios-denniz and oosexgang/hakios-xnu-kernel).
#import "SwitchLocation.h"
#import "kits/SwitchObjC/SwitchObjCHook.h"

#include <os/log.h>
#include <stdlib.h>
#include <string.h>

static NS_RETURNS_RETAINED id switch_init_in_silo(__attribute__((ns_consumed)) id self, SEL selector, id silo)
{
    (void)self;
    (void)selector;
    (void)silo;
    return nil;
}

BOOL switch_location_activate_class(Class signer, NSError **error)
{
    if (!signer)
        return YES;
    static const char *const kInitInSiloArgs[] = {"@", ":", "@"};
    const SwitchObjCMethodSpec spec = {
        "initInSilo:",
        "@",
        kInitInSiloArgs,
        3,
        reinterpret_cast<IMP>(switch_init_in_silo),
        nullptr,
        nullptr,
        "com.brunostjohn.switch.location",
        "-[CLMescalSigner initInSilo:]",
    };
    return switch_objc_replace_method(signer, spec, error);
}

BOOL switch_location_activate(NSError **error)
{
    return switch_location_activate_class(objc_getClass("CLMescalSigner"), error);
}

#if !SWITCH_LOCATION_TEST
__attribute__((constructor)) static void switch_location_start(void)
{
    const char *name = getprogname();
    if (!name || strcmp(name, "locationd") != 0)
        return;
    @autoreleasepool {
        NSError *error = nil;
        if (!switch_location_activate(&error)) {
            os_log_error(OS_LOG_DEFAULT, "SwitchLocation: %{public}@", error);
        }
    }
}
#endif
