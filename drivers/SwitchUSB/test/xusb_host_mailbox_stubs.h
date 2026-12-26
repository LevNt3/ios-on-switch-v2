// Extra stub types so XusbHost.cpp compiles directly against xusb_register_model on the host.
#ifndef SWITCH_TEST_XUSB_HOST_MAILBOX_STUBS_H
#define SWITCH_TEST_XUSB_HOST_MAILBOX_STUBS_H
#include "xusb_kernel_stubs.h"

#include <cstring>

#include "kits/SwitchTestStubs/SwitchTestOS.h"

constexpr IOOptionBits kIOMapWriteCombineCache = 0x400;
constexpr IOOptionBits kIOMemoryTypeMask = 0xf;
constexpr IOOptionBits kIOMemoryTypeVirtual64 = 0x1;
constexpr IOOptionBits kIOMemoryBufferPageable = 0x10000;
constexpr IOOptionBits _kIOMemorySourceSegment = 0x2;

class IOMemoryDescriptor : public OSObject {
public:
    virtual IOOptionBits getFlags() const
    {
        return 0;
    }

    virtual addr64_t getPhysicalSegment(IOByteCount, IOByteCount *, IOOptionBits = 0)
    {
        return 0;
    }

    virtual IOByteCount readBytes(IOByteCount, void *, IOByteCount)
    {
        return 0;
    }

    virtual IOByteCount writeBytes(IOByteCount, const void *, IOByteCount)
    {
        return 0;
    }
};

class IOGeneralMemoryDescriptor : public IOMemoryDescriptor {};
class IOBufferMemoryDescriptor : public IOGeneralMemoryDescriptor {};

#endif
