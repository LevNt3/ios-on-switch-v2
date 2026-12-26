// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bazel/testing/source_text.h"
// NOLINTNEXTLINE(bugprone-suspicious-include): host test compiles the driver translation unit against stubs
#include "../SwitchNVRAM.cpp"

const IORegistryPlane *gIODTPlane = reinterpret_cast<const IORegistryPlane *>(1);

namespace {
namespace nv_test {
constexpr uint32_t kBankSize = 8192;

class FakeChosen : public IORegistryEntry {
public:
    FakeChosen(uint32_t size, uint32_t count, uint32_t cur, const std::vector<uint8_t> &proxy)
        : bankSizeData_(&size, sizeof(size)), bankCountData_(&count, sizeof(count)), currentData_(&cur, sizeof(cur)),
          proxyData_(proxy.data(), proxy.size())
    {}

    OSObject *getProperty(const char *key) const override
    {
        if (strcmp(key, "nvram-bank-size") == 0)
            return &bankSizeData_;
        if (strcmp(key, "nvram-bank-count") == 0)
            return &bankCountData_;
        if (strcmp(key, "nvram-current-bank") == 0)
            return &currentData_;
        if (strcmp(key, "nvram-proxy-data") == 0)
            return &proxyData_;
        return nullptr;
    }

private:
    mutable OSData bankSizeData_;
    mutable OSData bankCountData_;
    mutable OSData currentData_;
    mutable OSData proxyData_;
};

std::vector<uint8_t> makeChrpBank(uint8_t payloadByte, uint32_t generation = 1)
{
    std::vector<uint8_t> image(kBankSize, 0);
    image[0] = 0x70;
    image[2] = 2;  // 32 bytes / 16
    memcpy(image.data() + 4, "nvram", 5);
    uint32_t sum = image[0];
    for (int i = 2; i < 16; ++i)
        sum += image[i];
    while (sum > 0xff)
        sum = (sum & 0xff) + (sum >> 8);
    image[1] = static_cast<uint8_t>(sum);
    memset(image.data() + 32, payloadByte, kBankSize - 32);
    switch_nvram_put32(image.data() + 20, generation);
    uint32_t low = 1;
    uint32_t high = 0;
    for (uint32_t i = 20; i < kBankSize; ++i) {
        low = (low + image[i]) % 65521u;
        high = (high + low) % 65521u;
    }
    switch_nvram_put32(image.data() + 16, (high << 16) | low);
    return image;
}

IOService gResources;
IOPMrootDomain gRootDomain;
IODTNVRAM gDtNvram;
struct vnode gVnode;
bool gChosenPresent = true;
uint32_t gChosenBankSize = kBankSize;
IOServiceInterestHandler gPowerHandler = nullptr;
void *gPowerTarget = nullptr;

std::mutex gDiskMu;
std::condition_variable gDiskCv;
std::vector<uint8_t> gDiskFile;
bool gDiskExists = false;
bool gHoldFsync = false;
unsigned gFsyncCalls = 0;
unsigned gFullFsyncCalls = 0;
unsigned gFsyncEntered = 0;
std::vector<std::thread::id> gFsyncThreads;

std::mutex gAckMu;
std::condition_variable gAckCv;
std::vector<void *> gAckedRefs;

void reset()
{
    nvram_stub::gFailLockAllocAfter = 0xffffffffu;
    nvram_stub::gLockAllocCalls = 0;
    nvram_stub::gFailThreadCallAfter = 0xffffffffu;
    nvram_stub::gThreadCallAllocCalls = 0;
    nvram_stub::gCancelWaitCalls = 0;
    nvram_stub::gPowerRemoveCalls = 0;
    nvram_stub::gDelayedEnterCalls = 0;
    nvram_stub::gCanSleepContext = true;
    nvram_stub::gThreadCallOptions.clear();
    gChosenPresent = true;
    gChosenBankSize = kBankSize;
    gDtNvram.syncCalls = 0;
    gDtNvram.onSync = nullptr;
    gPowerHandler = nullptr;
    gPowerTarget = nullptr;
    __atomic_store_n(&gSwitchNVRAM, nullptr, __ATOMIC_RELEASE);
    {
        const std::lock_guard<std::mutex> guard(gDiskMu);
        gDiskFile.clear();
        gDiskExists = false;
        gHoldFsync = false;
        gFsyncCalls = 0;
        gFullFsyncCalls = 0;
        gFsyncEntered = 0;
        gFsyncThreads.clear();
    }
    {
        const std::lock_guard<std::mutex> guard(gAckMu);
        gAckedRefs.clear();
    }
}
}  // namespace nv_test
}  // namespace

IORegistryEntry *IORegistryEntry::fromPath(const char *path, const IORegistryPlane *)
{
    if (!nv_test::gChosenPresent || strcmp(path, "/chosen") != 0)
        return nullptr;
    auto *entry = new nv_test::FakeChosen(nv_test::gChosenBankSize, 2, 0, nv_test::makeChrpBank(0x11, 1));
    entry->heapOwned_ = true;
    return entry;
}

IOService *IOService::getResourceService()
{
    return &nv_test::gResources;
}

IOPMrootDomain *IOService::getPMRootDomain()
{
    return &nv_test::gRootDomain;
}

OSDictionary *IOService::serviceMatching(const char *)
{
    auto *dict = new OSDictionary;
    dict->heapOwned_ = true;
    return dict;
}

IOService *IOService::copyMatchingService(OSDictionary *)
{
    nv_test::gDtNvram.retain();
    return &nv_test::gDtNvram;
}

extern "C" {
int vnode_open(const char *, int fmode, int, int, vnode_t *vpp, vfs_context_t)
{
    const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
    const unsigned mode = static_cast<unsigned>(fmode);
    if ((mode & FREAD) && !nv_test::gDiskExists)
        return ENOENT;
    if (mode & O_CREAT)
        nv_test::gDiskExists = true;
    *vpp = &nv_test::gVnode;
    return 0;
}

int vn_rdwr(int rw, vnode_t, caddr_t base, int len, off_t offset, int, int, void *, int *aresid, void *)
{
    const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
    const size_t ulen = static_cast<size_t>(len);
    const size_t uoff = static_cast<size_t>(offset);
    if (rw == UIO_WRITE) {
        if (nv_test::gDiskFile.size() < uoff + ulen)
            nv_test::gDiskFile.resize(uoff + ulen, 0);
        memcpy(nv_test::gDiskFile.data() + uoff, base, ulen);
        if (aresid)
            *aresid = 0;
        return 0;
    }
    const size_t avail = uoff < nv_test::gDiskFile.size() ? nv_test::gDiskFile.size() - uoff : 0;
    const size_t take = avail < ulen ? avail : ulen;
    if (take)
        memcpy(base, nv_test::gDiskFile.data() + uoff, take);
    if (aresid)
        *aresid = static_cast<int>(ulen - take);
    return 0;
}

int VNOP_FSYNC(vnode_t, int, vfs_context_t)
{
    std::unique_lock<std::mutex> lock(nv_test::gDiskMu);
    ++nv_test::gFsyncCalls;
    ++nv_test::gFsyncEntered;
    nv_test::gFsyncThreads.push_back(std::this_thread::get_id());
    nv_test::gDiskCv.notify_all();
    nv_test::gDiskCv.wait(lock, [] {
        return !nv_test::gHoldFsync;
    });
    return 0;
}

int VNOP_IOCTL(vnode_t, unsigned long command, caddr_t, int, vfs_context_t)
{
    if (command == F_FULLFSYNC) {
        const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
        ++nv_test::gFullFsyncCalls;
    }
    return 0;
}

int vnode_close(vnode_t, int, vfs_context_t)
{
    return 0;
}

IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler handler, void *self, void *)
{
    nv_test::gPowerHandler = handler;
    nv_test::gPowerTarget = self;
    auto *notifier = new IONotifier;
    notifier->heapOwned_ = true;
    return notifier;
}

IOReturn acknowledgeSleepWakeNotification(void *refcon)
{
    {
        const std::lock_guard<std::mutex> guard(nv_test::gAckMu);
        nv_test::gAckedRefs.push_back(refcon);
    }
    nv_test::gAckCv.notify_all();
    return kIOReturnSuccess;
}

IOReturn switch_nvram_restore(IODTNVRAM *, const uint8_t *, size_t, const char *const *, uint32_t *added,
                              uint32_t *refused)
{
    *added = 0;
    *refused = 0;
    return kIOReturnSuccess;
}

void lockdown_mode_nvram_restored(void)
{}
}

namespace {

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

void commitBank(SwitchNVRAM &nvram, uint8_t payloadByte, uint32_t generation)
{
    std::vector<uint8_t> bank = nv_test::makeChrpBank(payloadByte, generation);
    ASSERT_EQ(nvram.eraseBank(), kIOReturnSuccess);
    ASSERT_EQ(nvram.write(0, bank.data(), bank.size()), kIOReturnSuccess);
    nvram.sync();
}

uint8_t latestPersistedPayloadByte()
{
    const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
    uint64_t seq = 0;
    const int slot =
        switch_nvram_store_pick(nv_test::gDiskFile.data(), nv_test::gDiskFile.size(), nv_test::kBankSize, &seq);
    if (slot < 0)
        return 0;
    const size_t stride = switch_nvram_store_stride(nv_test::kBankSize);
    return nv_test::gDiskFile[static_cast<size_t>(slot) * stride + SWITCH_NVRAM_STORE_HEADER + 32];
}

TEST(SwitchNVRAMDriverTest, PowerMessageWillSleepOffloadsFsyncOffPmWorkloopAndAcksAsync)
{
    nv_test::reset();
    SwitchNVRAM nvram;
    IOService provider;
    ASSERT_TRUE(nvram.start(&provider));
    for (const uint32_t opts : nvram_stub::gThreadCallOptions)
        EXPECT_NE(opts & THREAD_CALL_OPTIONS_ONCE, 0u);

    EXPECT_EQ(nvram.dataMounted(), 0u);
    ASSERT_NE(nv_test::gPowerHandler, nullptr);
    commitBank(nvram, 0x42, 2);

    const std::thread::id pmThreadId = std::this_thread::get_id();
    void *const kAckToken = reinterpret_cast<void *>(0x1234ULL);
    IOPowerStateChangeNotification note{};
    note.powerRef = kAckToken;
    note.returnValue = 0;

    {
        const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
        nv_test::gHoldFsync = true;
    }

    // Must return immediately on PM workloop without running VNOP_FSYNC inline.
    EXPECT_EQ(
        nv_test::gPowerHandler(nv_test::gPowerTarget, nullptr, kIOMessageSystemWillSleep, nullptr, &note, sizeof(note)),
        kIOReturnSuccess);
    EXPECT_GT(note.returnValue, 0UL);
    {
        const std::lock_guard<std::mutex> guard(nv_test::gAckMu);
        EXPECT_TRUE(nv_test::gAckedRefs.empty());
    }

    // Release disk fsync and wait for async acknowledgement off the PM workloop.
    {
        std::unique_lock<std::mutex> lock(nv_test::gDiskMu);
        nv_test::gDiskCv.wait(lock, [] {
            return nv_test::gFsyncEntered >= 1u;
        });
        nv_test::gHoldFsync = false;
    }
    nv_test::gDiskCv.notify_all();

    {
        std::unique_lock<std::mutex> lock(nv_test::gAckMu);
        nv_test::gAckCv.wait(lock, [] {
            return !nv_test::gAckedRefs.empty();
        });
        ASSERT_EQ(nv_test::gAckedRefs.size(), 1u);
        EXPECT_EQ(nv_test::gAckedRefs[0], kAckToken);
    }

    {
        const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
        ASSERT_EQ(nv_test::gFsyncThreads.size(), 1u);
        EXPECT_NE(nv_test::gFsyncThreads[0], pmThreadId);
        EXPECT_EQ(nv_test::gFullFsyncCalls, 1u);
    }
    EXPECT_EQ(latestPersistedPayloadByte(), 0x42u);

    // Wake notification resumes normal writes.
    EXPECT_EQ(nv_test::gPowerHandler(nv_test::gPowerTarget, nullptr, kIOMessageSystemHasPoweredOn, nullptr, nullptr, 0),
              kIOReturnSuccess);
    nvram.stop(&provider);
    nvram.free();
}

TEST(SwitchNVRAMDriverTest, MidFlushDirtyWriteIsNeverDroppedAndConcurrentFlushesSerialize)
{
    nv_test::reset();
    SwitchNVRAM nvram;
    IOService provider;
    ASSERT_TRUE(nvram.start(&provider));
    EXPECT_EQ(nvram.dataMounted(), 0u);

    commitBank(nvram, 0x21, 2);
    {
        const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
        nv_test::gHoldFsync = true;
    }

    std::thread flusher1([&] {
        EXPECT_EQ(nvram.flush(false), 0);
    });

    // Wait until flusher1 is inside VNOP_FSYNC (WriteState::Flushing).
    {
        std::unique_lock<std::mutex> lock(nv_test::gDiskMu);
        nv_test::gDiskCv.wait(lock, [] {
            return nv_test::gFsyncEntered == 1u;
        });
    }

    // While flusher1 is mid-I/O, commit a newer bank (Flushing -> FlushingDirty) and launch a concurrent flush().
    commitBank(nvram, 0x77, 3);
    std::atomic<bool> flusher2Done{false};
    std::thread flusher2([&] {
        EXPECT_EQ(nvram.flush(false), 0);
        flusher2Done.store(true, std::memory_order_release);
    });

    // Release fsync so flusher1 finishes pass 1, loops for FlushingDirty pass 2, then wakes flusher2.
    {
        const std::lock_guard<std::mutex> guard(nv_test::gDiskMu);
        nv_test::gHoldFsync = false;
    }
    nv_test::gDiskCv.notify_all();

    flusher1.join();
    flusher2.join();
    EXPECT_TRUE(flusher2Done.load(std::memory_order_acquire));
    EXPECT_EQ(latestPersistedPayloadByte(), 0x77u);
    EXPECT_GE(nvram_stub::gCancelWaitCalls, 2u);

    nvram.stop(&provider);
    nvram.free();
}

TEST(SwitchNVRAMDriverTest, EraseBankWithoutSyncNeverBlocksWriteOut)
{
    nv_test::reset();
    SwitchNVRAM nvram;
    IOService provider;
    ASSERT_TRUE(nvram.start(&provider));
    EXPECT_EQ(nvram.dataMounted(), 0u);

    commitBank(nvram, 0x5a, 2);
    // Erase the live bank without a subsequent sync(): committed snapshot must still hold 0x5a and flush must return.
    ASSERT_EQ(nvram.eraseBank(), kIOReturnSuccess);
    EXPECT_EQ(nvram.flush(false), 0);
    EXPECT_EQ(latestPersistedPayloadByte(), 0x5au);

    nvram.stop(&provider);
    nvram.free();
}

TEST(SwitchNVRAMDriverTest, StartFailureCallsSuperStopAndCleansUpResources)
{
    nv_test::reset();
    nv_test::gChosenPresent = false;
    {
        SwitchNVRAM nvram;
        IOService provider;
        EXPECT_FALSE(nvram.start(&provider));
        EXPECT_EQ(nvram.stopCalls, 1u);
        nvram.free();
    }

    nv_test::reset();
    nvram_stub::gFailThreadCallAfter = 1;  // fail powerCall after writeCall succeeds
    {
        SwitchNVRAM nvram;
        IOService provider;
        EXPECT_FALSE(nvram.start(&provider));
        EXPECT_EQ(nvram.stopCalls, 1u);
        nvram.free();
    }
}

TEST(SwitchNVRAMDriverTest, StopQuiescesClearsGlobalAndIsIdempotentWithFree)
{
    nv_test::reset();
    SwitchNVRAM nvram;
    IOService provider;
    ASSERT_TRUE(nvram.start(&provider));
    __atomic_store_n(&gSwitchNVRAM, &nvram, __ATOMIC_RELEASE);
    EXPECT_EQ(nvram.dataMounted(), 0u);

    nvram.stop(&provider);
    EXPECT_EQ(__atomic_load_n(&gSwitchNVRAM, __ATOMIC_ACQUIRE), nullptr);
    EXPECT_EQ(nvram.stopCalls, 1u);
    EXPECT_EQ(nvram_stub::gPowerRemoveCalls, 1u);
    EXPECT_GE(nvram_stub::gCancelWaitCalls, 2u);

    // Operations after stop() must safely no-op / return NotReady, and free() must be idempotent.
    EXPECT_EQ(nvram.eraseBank(), kIOReturnNotReady);
    EXPECT_EQ(nvram.flush(false), 0);
    nvram.free();
    EXPECT_EQ(nvram.freeCalls, 1u);
}

TEST(SwitchNVRAMSource, AuditInvariantsHold)
{
    const std::string src = SourceText("../SwitchNVRAM.cpp");
    const CodeText writeOut = Block(src, "int SwitchNVRAM::writeOut(");
    EXPECT_FALSE(writeOut.has("IOLockSleep("));

    const CodeText start = Block(src, "bool SwitchNVRAM::start(");
    EXPECT_TRUE(start.has("IONVRAMController::stop(provider);"));
    EXPECT_TRUE(start.has("THREAD_CALL_OPTIONS_ONCE"));

    const CodeText stop = Block(src, "void SwitchNVRAM::stop(");
    EXPECT_TRUE(stop.has("IONVRAMController::stop(provider);"));

    const CodeText flush = Block(src, "int SwitchNVRAM::flush(");
    EXPECT_TRUE(flush.has("thread_call_cancel_wait(writeCall)"));
    EXPECT_TRUE(flush.has("flushing = true"));

    const CodeText power = Block(src, "IOReturn SwitchNVRAM::powerMessage(");
    EXPECT_TRUE(power.has("scheduleSleepFlush("));
}

TEST(SwitchNVRAMDriverTest, SyncAndFlushWhileSuspendedNeverRearmWriteCallUntilResume)
{
    nv_test::reset();
    SwitchNVRAM nvram;
    IOService provider;
    ASSERT_TRUE(nvram.start(&provider));
    EXPECT_EQ(nvram.dataMounted(), 0u);
    ASSERT_NE(nv_test::gPowerHandler, nullptr);

    commitBank(nvram, 0x31, 2);
    IOPowerStateChangeNotification note{};
    note.powerRef = reinterpret_cast<void *>(0x5678ULL);
    ASSERT_EQ(
        nv_test::gPowerHandler(nv_test::gPowerTarget, nullptr, kIOMessageSystemWillSleep, nullptr, &note, sizeof(note)),
        kIOReturnSuccess);
    {
        std::unique_lock<std::mutex> lock(nv_test::gAckMu);
        nv_test::gAckCv.wait(lock, [] {
            return !nv_test::gAckedRefs.empty();
        });
    }

    const unsigned delayedBefore = nvram_stub::gDelayedEnterCalls;
    commitBank(nvram, 0x32, 3);
    EXPECT_EQ(nvram_stub::gDelayedEnterCalls, delayedBefore);
    EXPECT_EQ(nvram.flush(false), 0);
    EXPECT_EQ(latestPersistedPayloadByte(), 0x32u);

    commitBank(nvram, 0x33, 4);
    EXPECT_EQ(nvram_stub::gDelayedEnterCalls, delayedBefore);

    EXPECT_EQ(nv_test::gPowerHandler(nv_test::gPowerTarget, nullptr, kIOMessageSystemHasPoweredOn, nullptr, nullptr, 0),
              kIOReturnSuccess);
    EXPECT_EQ(nvram_stub::gDelayedEnterCalls, delayedBefore + 1u);

    nvram.stop(&provider);
    nvram.free();
}

TEST(SwitchNVRAMDriverTest, WillPowerOffFlushesWhenSleepableAndSkipsWhenNot)
{
    nv_test::reset();
    SwitchNVRAM nvram;
    IOService provider;
    ASSERT_TRUE(nvram.start(&provider));
    EXPECT_EQ(nvram.dataMounted(), 0u);
    ASSERT_NE(nv_test::gPowerHandler, nullptr);

    commitBank(nvram, 0x61, 2);
    nvram_stub::gCanSleepContext = false;
    EXPECT_EQ(nv_test::gPowerHandler(nv_test::gPowerTarget, nullptr, kIOMessageSystemWillPowerOff, nullptr, nullptr, 0),
              kIOReturnSuccess);
    EXPECT_EQ(nv_test::gFullFsyncCalls, 0u);

    nvram_stub::gCanSleepContext = true;
    EXPECT_EQ(nv_test::gPowerHandler(nv_test::gPowerTarget, nullptr, kIOMessageSystemWillPowerOff, nullptr, nullptr, 0),
              kIOReturnSuccess);
    EXPECT_EQ(nv_test::gFullFsyncCalls, 1u);
    EXPECT_EQ(latestPersistedPayloadByte(), 0x61u);

    nvram.stop(&provider);
    nvram.free();
}

}  // namespace
