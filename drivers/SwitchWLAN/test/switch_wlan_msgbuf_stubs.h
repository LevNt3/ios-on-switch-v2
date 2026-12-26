// Host stand-ins for what drivers/SwitchWLAN/SwitchWLANMsgbuf.cpp takes from the kernel (IOLib, the DMA area's
// IOBufferMemoryDescriptor, panic), for switch_wlan_msgbuf_test.cpp.
#ifndef SWITCH_TEST_SWITCH_WLAN_MSGBUF_STUBS_H
#define SWITCH_TEST_SWITCH_WLAN_MSGBUF_STUBS_H
#define SWITCH_WLAN_MSGBUF_HOST_TEST 1

#include <stdexcept>
#include "drivers/SwitchWLAN/test/switch_wlan_common_stubs.h"

constexpr IOOptionBits kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10;
inline void *kernel_task = nullptr;

// The driver's register accesses: the harness counts them per block (the chip's RAM is the only Mmio Msgbuf uses).
void swlan_test_mmio(const void *mmio, char kind, uint32_t offset);
#define SWLAN_MMIO_TRACE(mmio, kind, offset) swlan_test_mmio(mmio, kind, offset)
// Host tests run at EL0 where ARM64 DC IVAC traps; cache maintenance is a no-op on coherent host memory.
#define SWITCH_DCACHE_OP(op, address) ((void)(address))
#define SWITCH_DCACHE_BARRIER()       __asm__ volatile("" ::: "memory")

inline std::vector<std::string> gLog;

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    swlan_test_append_log(gLog, format, ap, true);
    va_end(ap);
}

struct Panic : std::runtime_error {
    using std::runtime_error::runtime_error;
};

__attribute__((format(printf, 1, 2), noreturn)) inline void panic(const char *format, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    throw Panic(line);
}

inline uint64_t gDelayedUs = 0;

inline void IODelay(unsigned us)
{
    gDelayedUs += us;
}

inline void IOSleep(unsigned ms)
{
    gDelayedUs += ms * 1000ull;
}

// kits/SwitchMMIO's bounded wait: a clock that advances a microsecond per look.
inline uint64_t gClockNs = 0;

extern "C" inline uint64_t mach_absolute_time()
{
    return gClockNs += 1000;
}

extern "C" inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = gClockNs + static_cast<uint64_t>(interval) * scale;
}

extern "C" inline vm_offset_t ml_io_map(vm_offset_t pa, vm_size_t)
{
    return pa;
}

// Allocations of at least this many bytes fail (the large layout's fallback); 0: none fail. The last area handed out,
// for the harness's firmware model to reach by physical address.
inline size_t gFailAllocationsFrom = 0;
inline uint8_t *gAreaBytes = nullptr;
inline size_t gAreaLength = 0;
constexpr uint64_t kFakeAreaPA = 0x9A000000;

class IOBufferMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, IOOptionBits, size_t length, uint64_t)
    {
        if (gFailAllocationsFrom && length >= gFailAllocationsFrom)
            return nullptr;
        auto *m = new IOBufferMemoryDescriptor;
        m->length_ = length;
        if (posix_memalign(&m->bytes_, 16384, length)) {
            delete m;
            return nullptr;
        }
        gAreaBytes = static_cast<uint8_t *>(m->bytes_);
        gAreaLength = length;
        return m;
    }

    uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *segment, IOOptionBits)
    {
        if (segment)
            *segment = length_ - offset;
        return kFakeAreaPA + offset;
    }

    void *getBytesNoCopy()
    {
        return bytes_;
    }

    void release()
    {
        free(bytes_);
        delete this;
    }

private:
    void *bytes_ = nullptr;
    size_t length_ = 0;
};

#endif
