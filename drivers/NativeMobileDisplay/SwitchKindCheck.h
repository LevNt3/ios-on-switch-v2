// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOSurface and IOMemoryDescriptor checks for the swap path. A metaCast given a class name looks the class up on every
// call: an OSSymbol pool lookup, then OSMetaClass::getMetaClassWithName's dictionary lookup under the kernel's global
// class lock. IOMemoryDescriptor's metaclass is the kernel's; IOSurface's belongs to Apple's IOSurface kext, which never
// unloads, so it is looked up on each call until the kext has registered it, then kept. A miss is never kept: the
// object it was asked about cannot be an IOSurface, since an instance exists only after its class is registered.
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSymbol.h>

inline const OSMetaClass *switch_iosurface_meta_cache = nullptr;

inline const OSMetaClass *switch_iosurface_meta()
{
    const OSMetaClass *meta = __atomic_load_n(&switch_iosurface_meta_cache, __ATOMIC_ACQUIRE);
    if (meta)
        return meta;
    const OSSymbol *name = OSSymbol::withCStringNoCopy("IOSurface");
    meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (meta)
        __atomic_store_n(&switch_iosurface_meta_cache, meta, __ATOMIC_RELEASE);
    return meta;
}

inline bool switch_is_iosurface(const OSMetaClassBase *object)
{
    const OSMetaClass *meta = object ? switch_iosurface_meta() : nullptr;
    return meta && object->metaCast(meta);
}

inline bool switch_is_memory_descriptor(const OSMetaClassBase *object)
{
    return object && OSDynamicCast(IOMemoryDescriptor, object);
}
