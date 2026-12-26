// SPDX-License-Identifier: BSD-2-Clause-Patent
// NVRAM controller for XNU's IODTNVRAM, kept in a file on the Data volume: /private/var/Switch/nvram.bin (format in
// SwitchNVRAMStore.h).
//
// IODTNVRAM builds its variables from /chosen/nvram-proxy-data (an empty bank from the packaging) when the platform
// expert starts, and commits them through its controller: select, eraseBank and write of the whole bank, then sync().
// This controller holds the bank in RAM, seeded from the same proxy. Without a controller every sync fails with
// kIOReturnNotReady and the "IONVRAM" resource is never published (IOPlatformExpert::registerNVRAMController publishes
// it); the original AppleImage4 waits for that resource, without a timeout, before every NVRAM write.
//
// Restore. Nothing can read the Data volume before the kernel mounts it, just before launchd starts (kern_exec.c
// load_init_program), so until then IODTNVRAM has only the proxy and what the kernel set since boot (AppleImage4, the
// boot-args default). switch_nvram_data_mounted(), called there, reads the file on a kernel thread and gives its
// newest valid bank to IODTNVRAM (IONVRAMCHRPHandler::switchRestore, XNU patch), which adds each variable not set
// since boot; then Lockdown Mode, which the kernel read before, is read again. Userland sees the saved NVRAM from its
// first read. A missing or unusable file means an empty NVRAM and one log line.
//
// Writes. sync() runs under IODTNVRAM's locks: it snapshots the bank into the double-buffered committed image and, when
// idle, arms a delayed thread call; it never waits for I/O. The thread call writes the bank to the alternating slot and
// fsyncs it, so a burst of syncs coalesces and a bank whose variables did not change (only IODTNVRAM's generation) is
// not written. switch_nvram_flush() writes synchronously from thread context (used by SwitchSuspend before SC7 while
// the SD card is still up). System sleep (kIOMessageSystemWillSleep) offloads the durable flush off IOPMrootDomain's PM
// workloop onto powerCall and acknowledges asynchronously via acknowledgeSleepWakeNotification(); shutdown/restart
// (kIOMessageSystemPagingOff) runs on the reboot_kernel thread before vfs_unmountall() and flushes synchronously
// because platformHaltRestartApplier does not support async acknowledgements.
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONVRAM.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/nvram/IONVRAMController.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "../../kits/SwitchMMIO/SwitchKernelContext.h"
#include "SwitchNVRAM.h"
#include "SwitchNVRAMStore.h"

// XNU patch (iokit/Kernel/IONVRAMCHRPHandler.cpp): adds the variables of a saved CHRP bank to IODTNVRAM, except those
// set since boot and those named in skip; counts the ones added and the ones that did not fit.
extern "C" IOReturn switch_nvram_restore(IODTNVRAM *nvram, const uint8_t *image, size_t length, const char *const *skip,
                                         uint32_t *added, uint32_t *refused);
// XNU patch (bsd/kern/lockdown_mode.c): reads Lockdown Mode's ldm again, which lockdown_mode_init read before Data was
// mounted. ldm is kernel-only: the kernel task's read.
extern "C" void lockdown_mode_nvram_restored(void);

namespace {
const char kPath[] = "/private/var/Switch/nvram.bin";
constexpr uint32_t kWriteDelayMs = 10000;
constexpr unsigned long kSleepAckWaitUs = 10UL * 1000UL * 1000UL;
// The apple_nvram_header (CHRP header, adler32, generation): what changes on every IODTNVRAM sync even when no
// variable did. The variables follow it.
constexpr uint32_t kBankHeader = 32;
// Variables iBoot acts on for one boot and then deletes. No iBoot deletes them here, so restored they would apply to
// every later boot (darkboot: the next boot with the display dark).
const char *const kNotRestored[] = {"darkboot", nullptr};

enum class WriteState : uint8_t {
    Idle,
    Armed,
    Flushing,
    FlushingDirty,
    Suspended,
    Stopped,
};

struct PayloadDigest {
    uint32_t crc = 0;
    uint64_t fnv = 0;

    bool operator==(const PayloadDigest &other) const
    {
        return crc == other.crc && fnv == other.fnv;
    }
};

PayloadDigest digestPayload(const uint8_t *image, uint32_t bankSize)
{
    const uint8_t *body = image + kBankHeader;
    const size_t length = bankSize - kBankHeader;
    uint64_t fnv = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < length; ++i)
        fnv = (fnv ^ body[i]) * UINT64_C(1099511628211);
    return {switch_crc32(0, body, length), fnv};
}

uint32_t chosenU32(const IORegistryEntry *chosen, const char *key, uint32_t fallback)
{
    uint32_t value = 0;
    return switch_dt_value(chosen, key, &value) ? value : fallback;
}
}  // namespace

class SwitchNVRAM;
static SwitchNVRAM *gSwitchNVRAM;

class SwitchNVRAM : public IONVRAMController {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchNVRAM) uint32_t bankSize = 0, bankCount = 0, current = 0, stride = 0;
    // banks: live bank(s) IODTNVRAM reads/writes. committed: last complete bank copied at sync().
    // slot: flush buffer (32-byte header + bank snapshot + padding).
    uint8_t *banks = nullptr, *committed = nullptr, *slot = nullptr;
    IOLock *lock = nullptr;       // banks, committed, current, and state machine; never held across I/O
    IOLock *writeLock = nullptr;  // one writer at a time, across file I/O and slot; taken before lock
    thread_call_t writeCall = nullptr;
    thread_call_t powerCall = nullptr;
    IODTNVRAM *nvram = nullptr;
    IONotifier *power = nullptr;
    PayloadDigest savedDigest;  // variables payload of the file's current slot (writeLock)
    uint64_t sequence = 0;      // the current slot's (writeLock)
    unsigned currentSlot = 1;   // so that the first write goes to slot 0 (writeLock)
    bool hasSaved = false;      // savedDigest matches a persisted slot (writeLock)
    WriteState state = WriteState::Idle;
    uint32_t resumeGen = 0;
    bool dirty = false;          // committed bank is newer than the file
    bool mounted = false;        // Data is mounted: writes can start
    bool stopRequested = false;  // stop() or paging-off requested: transition to Stopped once active flush finishes
    bool sleepFlushPending = false;
    bool hasPendingPowerAck = false;
    void *pendingPowerAck = nullptr;
    bool writeFailed = false;  // a failed write is logged once until one succeeds (writeLock)

    bool loadChosenImage();
    void quiesce();
    void releaseResources();
    void armLocked();
    void scheduleSleepFlush(void *argument, vm_size_t size);
    void resumeFromSleep();
    int writeOut(bool durable, bool allowStopped);
    int writeSlot(unsigned index, bool durable);
    static void writeTimer(thread_call_param_t self, thread_call_param_t);
    static void powerWorker(thread_call_param_t self, thread_call_param_t);
    static void restoreThread(void *parameter, wait_result_t);
    static IOReturn powerMessage(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t size);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    void sync() override;
    IOReturn select(uint32_t bank) override;
    IOReturn eraseBank() override;
    IOReturn read(IOByteCount offset, UInt8 *buffer, IOByteCount length) override;
    IOReturn write(IOByteCount offset, UInt8 *buffer, IOByteCount length) override;
    uint32_t dataMounted();
    int flush(bool final);
    static uint32_t restoreFromData();
};

OSDefineMetaClassAndStructors(SwitchNVRAM, IONVRAMController)

    // Same geometry IODTNVRAM read from /chosen; the current bank starts as the proxy image, so the handler's
    // findCurrentBank() sees its own generation.
    bool SwitchNVRAM::loadChosenImage()
{
    const IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen)
        return false;
    bankSize = chosenU32(chosen, "nvram-bank-size", 0);
    bankCount = chosenU32(chosen, "nvram-bank-count", 1);
    current = chosenU32(chosen, "nvram-current-bank", 0);
    bool ok = bankSize > kBankHeader && bankSize <= SWITCH_NVRAM_STORE_MAX_IMAGE && (bankCount != 0u) &&
              bankCount <= 8 && current < bankCount;
    if (ok)
        banks = IONewZeroData(uint8_t, static_cast<vm_size_t>(bankSize) * bankCount);
    ok = ok && (banks != nullptr);
    if (ok)
        switch_dt_read(chosen, "nvram-proxy-data", banks + static_cast<size_t>(current) * bankSize, bankSize);
    chosen->release();
    return ok;
}

void SwitchNVRAM::releaseResources()
{
    if (power) {
        power->remove();
        power = nullptr;
    }
    if (powerCall) {
        thread_call_cancel_wait(powerCall);
        thread_call_free(powerCall);
        powerCall = nullptr;
    }
    if (hasPendingPowerAck) {
        void *const ackRef = pendingPowerAck;
        hasPendingPowerAck = false;
        pendingPowerAck = nullptr;
        acknowledgeSleepWakeNotification(ackRef);
    }
    if (writeCall) {
        thread_call_cancel_wait(writeCall);
        thread_call_free(writeCall);
        writeCall = nullptr;
    }
    OSSafeReleaseNULL(nvram);
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    if (writeLock) {
        IOLockFree(writeLock);
        writeLock = nullptr;
    }
    if (banks) {
        IODeleteData(banks, uint8_t, static_cast<size_t>(bankSize) * bankCount);
        banks = nullptr;
    }
    if (committed) {
        IODeleteData(committed, uint8_t, bankSize);
        committed = nullptr;
    }
    if (slot) {
        IODeleteData(slot, uint8_t, stride);
        slot = nullptr;
    }
}

bool SwitchNVRAM::start(IOService *provider)
{
    if (!IONVRAMController::start(provider))
        return false;
    if (!loadChosenImage()) {
        IOLog("SwitchNVRAM: /chosen has no usable nvram-bank-size/count\n");
        releaseResources();
        IONVRAMController::stop(provider);
        return false;
    }
    stride = switch_nvram_store_stride(bankSize);
    committed = IONewZeroData(uint8_t, bankSize);
    slot = IONewZeroData(uint8_t, stride);
    lock = IOLockAlloc();
    writeLock = IOLockAlloc();
    writeCall = thread_call_allocate_with_options(writeTimer, this, THREAD_CALL_PRIORITY_LOW, THREAD_CALL_OPTIONS_ONCE);
    powerCall =
        thread_call_allocate_with_options(powerWorker, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (!committed || !slot || !lock || !writeLock || !writeCall || !powerCall) {
        IOLog("SwitchNVRAM: out of memory\n");
        releaseResources();
        IONVRAMController::stop(provider);
        return false;
    }
    memcpy(committed, banks + static_cast<size_t>(current) * bankSize, bankSize);
    return true;
}

void SwitchNVRAM::quiesce()
{
    // NOLINTNEXTLINE(misc-const-correctness): atomic CAS expects a non-const pointer matching gSwitchNVRAM
    SwitchNVRAM *expected = this;
    __atomic_compare_exchange_n(&gSwitchNVRAM, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (power) {
        power->remove();
        power = nullptr;
    }
    if (lock) {
        IOLockLock(lock);
        stopRequested = true;
        sleepFlushPending = false;
        while (state == WriteState::Flushing || state == WriteState::FlushingDirty)
            IOLockSleep(lock, &state, THREAD_UNINT);
        state = WriteState::Stopped;
        IOLockWakeup(lock, &state, false);
        IOLockUnlock(lock);
    }
    releaseResources();
}

void SwitchNVRAM::stop(IOService *provider)
{
    quiesce();
    IONVRAMController::stop(provider);
}

void SwitchNVRAM::free()
{
    quiesce();
    IONVRAMController::free();
}

// IODTNVRAM calls select/erase/read/write/sync with its controller lock held.
IOReturn SwitchNVRAM::select(uint32_t bank)
{
    if (!lock || !banks)
        return kIOReturnNotReady;
    if (bank >= bankCount)
        return kIOReturnBadArgument;
    IOLockLock(lock);
    current = bank;
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn SwitchNVRAM::eraseBank()
{
    if (!lock || !banks)
        return kIOReturnNotReady;
    IOLockLock(lock);
    bzero(banks + static_cast<size_t>(current) * bankSize, bankSize);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn SwitchNVRAM::read(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
    if (!lock || !banks)
        return kIOReturnNotReady;
    if (!buffer || offset > bankSize || length > bankSize - offset)
        return kIOReturnBadArgument;
    IOLockLock(lock);
    memcpy(buffer, banks + static_cast<size_t>(current) * bankSize + offset, length);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn SwitchNVRAM::write(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
    if (!lock || !banks)
        return kIOReturnNotReady;
    if (!buffer || offset > bankSize || length > bankSize - offset)
        return kIOReturnBadArgument;
    IOLockLock(lock);
    memcpy(banks + static_cast<size_t>(current) * bankSize + offset, buffer, length);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

// After each full-bank write. Before Data is mounted the bank only stays here (dataMounted() then has IODTNVRAM
// commit again, with the saved variables added).
void SwitchNVRAM::sync()
{
    if (!lock || !banks || !committed)
        return;
    IOLockLock(lock);
    memcpy(committed, banks + static_cast<size_t>(current) * bankSize, bankSize);
    dirty = true;
    switch (state) {
    case WriteState::Stopped:
        break;
    case WriteState::Flushing:
        state = WriteState::FlushingDirty;
        break;
    case WriteState::FlushingDirty:
    case WriteState::Armed:
        break;
    case WriteState::Idle:
        if (mounted && !stopRequested)
            armLocked();
        break;
    case WriteState::Suspended:
        break;
    }
    IOLockUnlock(lock);
}

void SwitchNVRAM::armLocked()
{
    if (!mounted || stopRequested || !writeCall || state != WriteState::Idle)
        return;
    state = WriteState::Armed;
    uint64_t deadline = 0;
    clock_interval_to_deadline(kWriteDelayMs, kMillisecondScale, &deadline);
    thread_call_enter_delayed(writeCall, deadline);
}

void SwitchNVRAM::writeTimer(thread_call_param_t self, thread_call_param_t)
{
    auto *controller = static_cast<SwitchNVRAM *>(self);
    IOLockLock(controller->lock);
    if (controller->state != WriteState::Armed || !controller->mounted || controller->stopRequested) {
        IOLockUnlock(controller->lock);
        return;
    }
    controller->state = WriteState::Flushing;
    IOLockUnlock(controller->lock);

    for (;;) {
        const int err = controller->writeOut(false, false);
        IOLockLock(controller->lock);
        if (!controller->stopRequested && controller->state == WriteState::FlushingDirty && err == 0) {
            controller->state = WriteState::Flushing;
            IOLockUnlock(controller->lock);
            continue;
        }
        if (controller->stopRequested) {
            controller->state = WriteState::Stopped;
        } else if (controller->state == WriteState::Flushing || controller->state == WriteState::FlushingDirty) {
            controller->state = WriteState::Idle;
        }
        IOLockWakeup(controller->lock, &controller->state, false);
        IOLockUnlock(controller->lock);
        return;
    }
}

void SwitchNVRAM::powerWorker(thread_call_param_t self, thread_call_param_t)
{
    auto *controller = static_cast<SwitchNVRAM *>(self);
    for (;;) {
        IOLockLock(controller->lock);
        const bool run = controller->sleepFlushPending;
        const uint32_t startResumeGen = controller->resumeGen;
        controller->sleepFlushPending = false;
        const bool hasAck = controller->hasPendingPowerAck;
        void *const ackRef = controller->pendingPowerAck;
        controller->hasPendingPowerAck = false;
        controller->pendingPowerAck = nullptr;
        IOLockUnlock(controller->lock);
        if (!run && !hasAck)
            return;
        if (run) {
            const int err = controller->flush(false);
            if (err == 0) {
                IOLockLock(controller->lock);
                if (controller->state == WriteState::Idle && controller->resumeGen == startResumeGen &&
                    !controller->stopRequested)
                    controller->state = WriteState::Suspended;
                IOLockUnlock(controller->lock);
            }
        }
        if (hasAck)
            acknowledgeSleepWakeNotification(ackRef);
    }
}

// Writes the last complete committed bank to the alternating slot, then fsyncs. A failure leaves dirty set for the
// next sync or flush.
int SwitchNVRAM::writeOut(bool durable, bool allowStopped)
{
    IOLockLock(writeLock);
    IOLockLock(lock);
    const bool write = dirty && mounted && (allowStopped || (state != WriteState::Stopped && !stopRequested));
    if (write) {
        memcpy(slot + SWITCH_NVRAM_STORE_HEADER, committed, bankSize);
        dirty = false;
        if (state == WriteState::FlushingDirty)
            state = WriteState::Flushing;
    }
    IOLockUnlock(lock);
    int error = 0;
    if (write) {
        const uint8_t *image = slot + SWITCH_NVRAM_STORE_HEADER;
        const PayloadDigest digest = digestPayload(image, bankSize);
        if (!hasSaved || !(digest == savedDigest)) {
            switch_nvram_store_fill(slot, image, bankSize, sequence + 1);
            error = writeSlot(currentSlot ^ 1, durable);
            if (!error) {
                sequence++;
                currentSlot ^= 1;
                savedDigest = digest;
                hasSaved = true;
                writeFailed = false;
            } else {
                IOLockLock(lock);
                dirty = true;
                IOLockUnlock(lock);
                if (!writeFailed)
                    IOLog("SwitchNVRAM: %s not written (%d); kept in RAM for the next sync\n", kPath, error);
                writeFailed = true;
            }
        }
    }
    IOLockUnlock(writeLock);
    return error;
}

int SwitchNVRAM::writeSlot(unsigned index, bool durable)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int error = vnode_open(kPath, O_CREAT | FWRITE | O_NOFOLLOW, 0600, 0, &vp, ctx);
    if (error)
        return error;
    int resid = 0;
    error = vn_rdwr(UIO_WRITE, vp, reinterpret_cast<caddr_t>(slot), static_cast<int>(stride),
                    static_cast<off_t>(index) * stride, UIO_SYSSPACE, IO_NOAUTH | IO_UNIT, vfs_context_ucred(ctx),
                    &resid, vfs_context_proc(ctx));
    if (!error && resid)
        error = EIO;
    if (!error)
        error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    if (!error && durable)
        error = VNOP_IOCTL(vp, F_FULLFSYNC, nullptr, 0, ctx);
    const int closeError = vnode_close(vp, FWRITE, ctx);
    return error ? error : closeError;
}

// Once, with Data mounted and before launchd (restoreThread). Returns how many variables were restored.
uint32_t SwitchNVRAM::dataMounted()
{
    OSDictionary *match = IOService::serviceMatching("IODTNVRAM");
    const IOService *service = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    nvram = OSDynamicCast(IODTNVRAM, service);
    if (!nvram) {
        OSSafeReleaseNULL(service);
        IOLog("SwitchNVRAM: no IODTNVRAM; NVRAM not restored or saved\n");
        return 0;
    }
    const size_t capacity = 2 * static_cast<size_t>(stride);
    uint8_t *file = IONewZeroData(uint8_t, capacity);
    size_t length = 0;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int error = file ? vnode_open(kPath, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx) : ENOMEM;
    if (!error) {
        int resid = 0;
        error = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(file), static_cast<int>(capacity), 0, UIO_SYSSPACE,
                        IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        length = capacity - static_cast<size_t>(resid);
        vnode_close(vp, FREAD, ctx);
    }
    uint32_t added = 0;
    uint32_t refused = 0;
    uint64_t found = 0;
    const int picked = error ? -1 : switch_nvram_store_pick(file, length, bankSize, &found);
    if (error == ENOENT) {
        IOLog("SwitchNVRAM: no %s yet; NVRAM starts empty\n", kPath);
    } else if (error) {
        IOLog("SwitchNVRAM: %s unreadable (%d); NVRAM starts empty\n", kPath, error);
    } else if (picked < 0) {
        IOLog("SwitchNVRAM: %s (%u bytes) has no valid slot; NVRAM starts empty\n", kPath,
              static_cast<unsigned>(length));
    } else {
        const uint8_t *image =
            file + static_cast<size_t>(static_cast<unsigned>(picked)) * stride + SWITCH_NVRAM_STORE_HEADER;
        const IOReturn result = switch_nvram_restore(nvram, image, bankSize, kNotRestored, &added, &refused);
        if (result == kIOReturnSuccess) {
            // The writer's state (no writer runs before mounted is set).
            savedDigest = digestPayload(image, bankSize);
            hasSaved = true;
            sequence = found;
            currentSlot = static_cast<unsigned>(picked);
            IOLog("SwitchNVRAM: %u variables restored from %s (write %llu, slot %d)%s\n", added, kPath, found, picked,
                  refused ? "; some did not fit the common partition" : "");
        } else {
            IOLog("SwitchNVRAM: IODTNVRAM refused the bank in %s (%#x); NVRAM starts empty\n", kPath, result);
        }
    }
    if (file)
        IODeleteData(file, uint8_t, capacity);
    // A bank IODTNVRAM committed before now lacks the restored variables: drop it and have the merged set committed.
    IOLockLock(lock);
    mounted = true;
    const bool recommit = dirty && (added != 0u);
    if (recommit) {
        dirty = false;
    } else if (dirty) {
        armLocked();
    }
    IOLockUnlock(lock);
    power = getPMRootDomain() ? registerPrioritySleepWakeInterest(powerMessage, this) : nullptr;
    if (!power)
        IOLog("SwitchNVRAM: no sleep/shutdown notifications; NVRAM is saved on syncs only\n");
    if (recommit)
        nvram->sync();
    return added;
}

namespace {
struct Restore {
    SwitchNVRAM *controller;
    uint32_t added;
    bool done;
};
}  // namespace

// On a kernel thread, waited for: IODTNVRAM lets only the kernel task read and write kernel-only variables (ldm,
// nonce-seeds), and load_init_program runs in launchd's process.
void SwitchNVRAM::restoreThread(void *parameter, wait_result_t)
{
    Restore *restore = static_cast<Restore *>(parameter);
    SwitchNVRAM *controller = restore->controller;
    const uint32_t added = controller->dataMounted();
    if (added)
        lockdown_mode_nvram_restored();
    IOLockLock(controller->lock);
    restore->added = added;
    restore->done = true;
    IOLockWakeup(controller->lock, restore, true);
    IOLockUnlock(controller->lock);
    thread_terminate(current_thread());
}

uint32_t SwitchNVRAM::restoreFromData()
{
    SwitchNVRAM *controller = __atomic_load_n(&gSwitchNVRAM, __ATOMIC_ACQUIRE);
    if (!controller)
        return 0;
    Restore restore = {controller, 0, false};
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(restoreThread, &restore, &thread) != KERN_SUCCESS) {
        IOLog("SwitchNVRAM: no restore thread; NVRAM not restored or saved\n");
        return 0;
    }
    thread_deallocate(thread);
    IOLockLock(controller->lock);
    while (!restore.done)
        IOLockSleep(controller->lock, &restore, THREAD_UNINT);
    IOLockUnlock(controller->lock);
    return restore.added;
}

// Now, waiting for the write: has IODTNVRAM commit what is set but not synced, then writes the bank. final (shutdown)
// keeps every later sync in RAM, since the file systems are about to be unmounted.
int SwitchNVRAM::flush(bool final)
{
    if (!lock)
        return 0;
    bool flushing = false;
    bool wasSuspended = false;
    uint32_t startResumeGen = 0;
    IOLockLock(lock);
    while (state == WriteState::Flushing || state == WriteState::FlushingDirty)
        IOLockSleep(lock, &state, THREAD_UNINT);
    const bool ready = mounted && state != WriteState::Stopped && !stopRequested;
    if (ready) {
        wasSuspended = (state == WriteState::Suspended);
        startResumeGen = resumeGen;
        state = WriteState::Flushing;
        flushing = true;
        if (final)
            stopRequested = true;
    }
    IOLockUnlock(lock);
    if (!flushing)
        return 0;
    if (writeCall)
        (void)thread_call_cancel_wait(writeCall);
    if (nvram)
        nvram->sync();
    int err = 0;
    for (;;) {
        err = writeOut(true, final);
        IOLockLock(lock);
        if (!final && !stopRequested && state == WriteState::FlushingDirty && err == 0) {
            state = WriteState::Flushing;
            IOLockUnlock(lock);
            continue;
        }
        if (final || stopRequested) {
            state = WriteState::Stopped;
        } else if (wasSuspended && resumeGen == startResumeGen) {
            state = WriteState::Suspended;
        } else {
            state = WriteState::Idle;
            if (dirty && mounted)
                armLocked();
        }
        IOLockWakeup(lock, &state, false);
        IOLockUnlock(lock);
        break;
    }
    return err;
}

void SwitchNVRAM::scheduleSleepFlush(void *argument, vm_size_t size)
{
    if (!lock || !powerCall)
        return;
    IOPowerStateChangeNotification *notify = (argument && size >= sizeof(IOPowerStateChangeNotification))
                                                 ? static_cast<IOPowerStateChangeNotification *>(argument)
                                                 : nullptr;
    void *staleAck = nullptr;
    bool hasStaleAck = false;
    IOLockLock(lock);
    if (mounted && state != WriteState::Stopped && !stopRequested) {
        sleepFlushPending = true;
        if (notify) {
            if (hasPendingPowerAck) {
                staleAck = pendingPowerAck;
                hasStaleAck = true;
            }
            pendingPowerAck = notify->powerRef;
            hasPendingPowerAck = true;
            notify->returnValue = kSleepAckWaitUs;
        }
        thread_call_enter(powerCall);
    }
    IOLockUnlock(lock);
    if (hasStaleAck)
        acknowledgeSleepWakeNotification(staleAck);
}

void SwitchNVRAM::resumeFromSleep()
{
    if (!lock)
        return;
    IOLockLock(lock);
    ++resumeGen;
    if (state == WriteState::Suspended) {
        state = WriteState::Idle;
        if (dirty && mounted && !stopRequested)
            armLocked();
    }
    IOLockUnlock(lock);
}

IOReturn SwitchNVRAM::powerMessage(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t size)
{
    auto *controller = static_cast<SwitchNVRAM *>(target);
    if (type == kIOMessageSystemWillSleep) {
        // Offload VFS/F_FULLFSYNC off IOPMrootDomain's PM workloop onto powerCall and ack asynchronously.
        controller->scheduleSleepFlush(argument, size);
    } else if (type == kIOMessageSystemWillNotSleep || type == kIOMessageSystemWillPowerOn ||
               type == kIOMessageSystemHasPoweredOn) {
        controller->resumeFromSleep();
    } else if (type == kIOMessageSystemPagingOff) {
        // Runs on reboot_kernel's thread before vfs_unmountall(); platformHaltRestartApplier ignores returnValue.
        (void)controller->flush(true);
    } else if (type == kIOMessageSystemWillPowerOff || type == kIOMessageSystemWillRestart) {
        if (switch_can_sleep_context())
            (void)controller->flush(true);
    }
    return kIOReturnSuccess;
}

extern "C" int switch_nvram_publish(void)
{
    static int status = -1;  // boot-only: -1 untouched, 0 published, 1 failed
    if (status >= 0)
        return status;
    status = 1;
    IOService *resources = IOService::getResourceService();
    SwitchNVRAM *nvram = OSTypeAlloc(SwitchNVRAM);
    if (!resources || !nvram || !nvram->init() || !nvram->attach(resources)) {
        IOLog("SwitchNVRAM: publish failed\n");
        OSSafeReleaseNULL(nvram);
        return status;
    }
    if (!nvram->start(resources)) {
        nvram->detach(resources);
        nvram->release();
        return status;
    }
    // IONVRAMController::registerService hands us to IODTNVRAM (which reads the current bank header) and publishes the
    // "IONVRAM" resource. The registry keeps the controller; gSwitchNVRAM is that reference.
    __atomic_store_n(&gSwitchNVRAM, nvram, __ATOMIC_RELEASE);
    nvram->registerService();
    nvram->release();
    status = 0;
    return status;
}

// SwitchBluetooth's strong definition wins when it is linked (../SwitchBluetooth/SwitchBluetooth.h).
extern "C" __attribute__((weak)) void switch_bluetooth_data_mounted(void)
{}

#if DEVELOPMENT || DEBUG
extern "C" __attribute__((weak)) void switch_wlan_data_mounted(void)
{}
#endif

// SwitchBattery's on 24B119 (../SwitchBattery/SwitchBatteryStore.h): powerd's battery data, restored with the NVRAM.
extern "C" __attribute__((weak)) void switch_battery_data_mounted(void)
{}

extern "C" uint32_t switch_nvram_data_mounted(void)
{
    const uint32_t added = SwitchNVRAM::restoreFromData();
    switch_bluetooth_data_mounted();
    switch_battery_data_mounted();
#if DEVELOPMENT || DEBUG
    switch_wlan_data_mounted();
#endif
    return added;
}

extern "C" int switch_nvram_flush(void)
{
    SwitchNVRAM *controller = __atomic_load_n(&gSwitchNVRAM, __ATOMIC_ACQUIRE);
    return controller ? controller->flush(false) : 0;
}
