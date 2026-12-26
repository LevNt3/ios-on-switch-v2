// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "OriginalIOAESAccelerator.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/crypto/aes.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <corecrypto/cc.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <mach/vm_param.h>
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "../TegraSE/TegraSE.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

extern "C" {
bool native_aks_device_digest(const char *label, uint8_t out[32]);
void native_aks_device_key_start(void);
extern unsigned long gPhysBase;
extern unsigned long gPhysSize;
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers expose these to IOKit C++
boolean_t pmap_valid_page(ppnum_t pn);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers expose these to IOKit C++
unsigned int pmap_cache_attributes(ppnum_t pn);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers expose these to IOKit C++
vm_map_address_t phystokv_range(addr64_t pa, vm_size_t *max_len);
}

namespace {
constexpr uint64_t kRefusedKey = switch_refusal_key("NativeAES", "hardware key");
// Apple's engine holds the device-unique UID key (selector 2000) and keys derived from it, which the caller names but
// never sees (AppleImage4 entangles its nonces with 2212); below 2000 are the GID keys that decrypt Apple's firmware,
// which nothing here can stand in for.
constexpr unsigned kFirstDeviceKey = 2000;
constexpr uint32_t kDeviceKeyCacheCap = 16;
// Chunk CBC calls well below uint32_t block-count limit (UINT32_MAX * 16).
constexpr size_t kMaxCbcChunkBytes = 0x40000000u;

void explicitZero(void *ptr, size_t len)
{
    auto *const p = static_cast<volatile uint8_t *>(ptr);
    for (size_t i = 0; i < len; ++i)
        p[i] = 0;
    __asm__ volatile("" : : "r"(ptr) : "memory");
}

struct CachedDeviceKey {
    uint32_t selector;
    uint32_t bits;
    uint8_t bytes[32];
    aes_encrypt_ctx enc;
    aes_decrypt_ctx dec;
};

struct AsyncRequest {
    AsyncRequest *next;
    bool isDescriptor;
    IOMemoryDescriptor *inputDesc;
    IOMemoryDescriptor *outputDesc;
    unsigned long long inputOffset;
    unsigned long long outputOffset;
    void *inputBuf;
    void *outputBuf;
    unsigned long long bytes;
    IOAESIV *iv;
    IOAESOperation operation;
    IOAESKeyData key;
    IOAESCompletion callback;
    void *refcon;
};

CachedDeviceKey gDeviceKeys[kDeviceKeyCacheCap];
uint32_t gDeviceKeyCount = 0;
uint32_t gActiveInstances = 0;
IOLock *gDeviceKeyLock = nullptr;

IOLock *deviceKeyLock()
{
    return switch_lazy_lock(gDeviceKeyLock);
}

void wipeDeviceKeyCache(bool freeLock)
{
    IOLock *lock = __atomic_load_n(&gDeviceKeyLock, __ATOMIC_ACQUIRE);
    if (lock)
        IOLockLock(lock);
    __atomic_store_n(&gDeviceKeyCount, 0, __ATOMIC_RELEASE);
    explicitZero(gDeviceKeys, sizeof(gDeviceKeys));
    if (lock) {
        if (freeLock &&
            __atomic_compare_exchange_n(&gDeviceKeyLock, &lock, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            IOLockUnlock(lock);
            IOLockFree(lock);
            return;
        }
        IOLockUnlock(lock);
    }
}

CachedDeviceKey *findCachedDeviceKey(uint32_t selector, uint32_t bits)
{
    const uint32_t n = __atomic_load_n(&gDeviceKeyCount, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i) {
        if (gDeviceKeys[i].selector == selector && gDeviceKeys[i].bits == bits)
            return &gDeviceKeys[i];
    }
    return nullptr;
}

bool deriveDeviceDigest(uint32_t selector, uint8_t digest[32])
{
    native_aks_device_key_start();
    char label[48];
    snprintf(label, sizeof label, "Switch IOAESAccelerator key %u", selector);
    return native_aks_device_digest(label, digest);
}

struct PreparedKey {
    const uint8_t *raw = nullptr;
    unsigned keyBytes = 0;
    aes_encrypt_ctx *enc = nullptr;
    aes_decrypt_ctx *dec = nullptr;
    IOAESKeyData derived{};

    union {
        aes_encrypt_ctx encrypt;
        aes_decrypt_ctx decrypt;
    } local{};

    bool hasLocal = false;

    ~PreparedKey()
    {
        explicitZero(&derived, sizeof(derived));
        if (hasLocal)
            explicitZero(&local, sizeof(local));
    }

    bool ensureCpuSchedule(IOAESOperation operation)
    {
        if (operation == IOAESDecrypt) {
            if (dec)
                return true;
            if (aes_decrypt_key(raw, static_cast<int>(keyBytes), &local.decrypt) != 0)
                return false;
            dec = &local.decrypt;
            hasLocal = true;
            return true;
        }
        if (enc)
            return true;
        if (aes_encrypt_key(raw, static_cast<int>(keyBytes), &local.encrypt) != 0)
            return false;
        enc = &local.encrypt;
        hasLocal = true;
        return true;
    }
};

// The console's own key for a UID-class selector: an HMAC of the selector under the device key AppleKeyStore uses
// (drivers/NativeKeyStoreEvents/AKSDeviceKey.cpp), cached with its expanded AES schedules for the boot.
// Derivation runs outside gDeviceKeyLock so native_aks_device_key_start() (MMIO/registry/sleep) never executes under
// the cache lock.
bool prepareDeviceKey(const IOAESKeyData &key, PreparedKey *prep)
{
    if (key.selector < kFirstDeviceKey)
        return false;
    if (CachedDeviceKey *hit = findCachedDeviceKey(key.selector, key.bits)) {
        prep->raw = hit->bytes;
        prep->keyBytes = key.bits / 8;
        prep->enc = &hit->enc;
        prep->dec = &hit->dec;
        return true;
    }
    uint8_t digest[32];
    if (!deriveDeviceDigest(key.selector, digest))
        return false;
    IOLock *lock = deviceKeyLock();
    if (lock) {
        IOLockLock(lock);
        if (CachedDeviceKey *hit = findCachedDeviceKey(key.selector, key.bits)) {
            IOLockUnlock(lock);
            explicitZero(digest, sizeof(digest));
            prep->raw = hit->bytes;
            prep->keyBytes = key.bits / 8;
            prep->enc = &hit->enc;
            prep->dec = &hit->dec;
            return true;
        }
        if (gDeviceKeyCount < kDeviceKeyCacheCap) {
            CachedDeviceKey &slot = gDeviceKeys[gDeviceKeyCount];
            slot.selector = key.selector;
            slot.bits = key.bits;
            memcpy(slot.bytes, digest, sizeof slot.bytes);
            explicitZero(digest, sizeof(digest));
            const int keyLen = static_cast<int>(key.bits / 8);
            if (aes_encrypt_key(slot.bytes, keyLen, &slot.enc) != 0 ||
                aes_decrypt_key(slot.bytes, keyLen, &slot.dec) != 0) {
                explicitZero(&slot, sizeof(slot));
                IOLockUnlock(lock);
                return false;
            }
            __atomic_store_n(&gDeviceKeyCount, gDeviceKeyCount + 1, __ATOMIC_RELEASE);
            IOLockUnlock(lock);
            prep->raw = slot.bytes;
            prep->keyBytes = key.bits / 8;
            prep->enc = &slot.enc;
            prep->dec = &slot.dec;
            return true;
        }
        IOLockUnlock(lock);
    }
    prep->derived.bits = key.bits;
    prep->derived.selector = 0;
    memcpy(prep->derived.bytes, digest, sizeof prep->derived.bytes);
    explicitZero(digest, sizeof(digest));
    prep->raw = prep->derived.bytes;
    prep->keyBytes = key.bits / 8;
    return true;
}

bool cacheableRamPage(uint64_t pa)
{
    constexpr unsigned kWimgDefault = 0x2;
    if (pa < gPhysBase || (pa - gPhysBase) >= gPhysSize)
        return false;
    const ppnum_t pn = static_cast<ppnum_t>(atop_64(pa));
    return pmap_valid_page(pn) != 0 && pmap_cache_attributes(pn) == kWimgDefault;
}

// Length of the maximal cacheable-RAM prefix of [pa, pa + len), checking every page so multi-page segments cannot slip
// an uncached or non-DRAM tail through phystokv_range().
size_t cacheableRamPrefix(uint64_t pa, size_t len)
{
    if (!len || pa > UINT64_MAX - len)
        return 0;
    size_t covered = 0;
    while (covered < len) {
        const uint64_t cur = pa + covered;
        if (!cacheableRamPage(cur))
            break;
        const size_t pageRoom = static_cast<size_t>(PAGE_SIZE - (cur & PAGE_MASK));
        const size_t step = pageRoom < (len - covered) ? pageRoom : (len - covered);
        covered += step;
    }
    return covered;
}

// No padding, and no change to the registered corecrypto modes.
int cbcChunk(const unsigned char *input, unsigned char *output, size_t bytes, unsigned char iv[16], PreparedKey &prep,
             IOAESOperation operation, bool allowSe)
{
    if (!bytes || (bytes & 15))
        return -1;
    const size_t seMin = allowSe ? tegra_se_aes_min_bytes(TEGRA_SE_CBC) : ~static_cast<size_t>(0);
    for (size_t done = 0; done < bytes;) {
        const size_t remain = bytes - done;
        const size_t chunk = remain < kMaxCbcChunkBytes ? remain : kMaxCbcChunkBytes;
        const unsigned char *in = input + done;
        unsigned char *out = output + done;
        if (chunk >= seMin &&
            !tegra_se_aes(TEGRA_SE_CBC, operation != IOAESDecrypt, prep.raw, prep.keyBytes, iv, in, out, chunk)) {
            done += chunk;
            continue;
        }
        if (!prep.ensureCpuSchedule(operation))
            return -1;
        int result = 0;
        const unsigned blocks = static_cast<unsigned>(chunk / 16);
        if (operation == IOAESDecrypt) {
            if (in == out) {
                unsigned char nextIV[16];
                memcpy(nextIV, in + chunk - 16, 16);
                result = aes_decrypt_cbc(in, iv, blocks, out, prep.dec);
                if (!result)
                    memcpy(iv, nextIV, 16);
                explicitZero(nextIV, sizeof(nextIV));
            } else {
                result = aes_decrypt_cbc(in, iv, blocks, out, prep.dec);
                if (!result)
                    memcpy(iv, in + chunk - 16, 16);
            }
        } else {
            result = aes_encrypt_cbc(in, iv, blocks, out, prep.enc);
            if (!result)
                memcpy(iv, out + chunk - 16, 16);
        }
        if (result)
            return result;
        done += chunk;
    }
    return 0;
}

size_t minSize(unsigned long long a, size_t b)
{
    return a < b ? static_cast<size_t>(a) : b;
}

constexpr unsigned kMaxSeSgRuns = 192;

struct SeSgScratch {
    tegra_se_sg_run inRuns[kMaxSeSgRuns];
    tegra_se_sg_run outRuns[kMaxSeSgRuns];
};

bool collectDescriptorSgRuns(IOMemoryDescriptor *desc, unsigned long long offset, size_t bytes, bool output,
                             tegra_se_sg_run *runs, unsigned *countOut)
{
    unsigned count = 0;
    for (size_t done = 0; done < bytes;) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(offset + done, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen)
            return false;
        const size_t want = minSize(segLen, bytes - done);
        const size_t span = cacheableRamPrefix(pa, want);
        if (span < want || pa + span > 0x100000000ULL)
            return false;
        size_t pos = 0;
        while (pos < span) {
            vm_size_t vaLen = span - pos;
            const vm_map_address_t va = phystokv_range(pa + pos, &vaLen);
            if (!va || !vaLen)
                return false;
            const size_t step = vaLen < (span - pos) ? vaLen : (span - pos);
            if (output && (((va | step) & 63u) != 0u))
                return false;
            if (count && runs[count - 1].pa + runs[count - 1].len == pa + pos &&
                reinterpret_cast<uintptr_t>(runs[count - 1].va) + runs[count - 1].len == va &&
                static_cast<size_t>(runs[count - 1].len) + step < 0xfffff0u) {
                runs[count - 1].len += static_cast<uint32_t>(step);
            } else {
                if (count == kMaxSeSgRuns || step >= 0xfffff0u)
                    return false;
                runs[count].va = reinterpret_cast<const void *>(va);
                runs[count].pa = pa + pos;
                runs[count].len = static_cast<uint32_t>(step);
                ++count;
            }
            pos += step;
        }
        done += span;
    }
    *countOut = count;
    return count > 0;
}

bool tryDescriptorSeOffload(IOMemoryDescriptor *input, IOMemoryDescriptor *output, unsigned long long inputOffset,
                            unsigned long long outputOffset, unsigned long long bytes, unsigned char chaining[16],
                            PreparedKey &prep, IOAESOperation operation)
{
    if (input == output || bytes > kMaxCbcChunkBytes)
        return false;
    const size_t seMin = tegra_se_aes_min_bytes(TEGRA_SE_CBC);
    if (bytes < seMin)
        return false;
    auto *sg = IONewZero(SeSgScratch, 1);
    if (!sg)
        return false;
    unsigned inCount = 0;
    unsigned outCount = 0;
    const size_t total = static_cast<size_t>(bytes);
    const bool ok = collectDescriptorSgRuns(input, inputOffset, total, false, sg->inRuns, &inCount) &&
                    collectDescriptorSgRuns(output, outputOffset, total, true, sg->outRuns, &outCount) &&
                    tegra_se_aes_sg(TEGRA_SE_CBC, operation != IOAESDecrypt, prep.raw, prep.keyBytes, chaining,
                                    sg->inRuns, inCount, sg->outRuns, outCount, total) == 0;
    IODelete(sg, SeSgScratch, 1);
    return ok;
}

// Returns 1 on direct zero-copy progress (*doneOut > 0), 0 to fall back to readBytes/writeBytes, or -1 on crypto error.
int tryDirectPhysicalChunk(addr64_t inPa, addr64_t outPa, size_t inSpan, size_t outSpan, unsigned char chaining[16],
                           PreparedKey &prep, IOAESOperation operation, size_t *doneOut)
{
    vm_size_t inVaLen = inSpan;
    const vm_map_address_t inVa = phystokv_range(inPa, &inVaLen);
    vm_size_t outVaLen = inVaLen;
    vm_map_address_t outVa = inVa;
    if (outPa != inPa) {
        outVaLen = outSpan;
        outVa = phystokv_range(outPa, &outVaLen);
    }
    const size_t chunk = (inVaLen < outVaLen ? inVaLen : outVaLen) & ~static_cast<size_t>(15);
    if (!inVa || !outVa || chunk < 16)
        return 0;
    if (inPa != outPa && inPa + chunk > outPa && outPa + chunk > inPa)
        return 0;
    if (cbcChunk(reinterpret_cast<const unsigned char *>(inVa), reinterpret_cast<unsigned char *>(outVa), chunk,
                 chaining, prep, operation, false))
        return -1;
    *doneOut = chunk;
    return 1;
}

struct DescriptorContext {
    IOMemoryDescriptor *input;
    IOMemoryDescriptor *output;
    unsigned long long inputOffset;
    unsigned long long outputOffset;
    PreparedKey *prep;
    IOAESOperation operation;
    unsigned char chaining[16];
    unsigned char block[1024];
    size_t maxBlockUsed;
};

bool stepDescriptorChunk(DescriptorContext &ctx, unsigned long long done, unsigned long long remain, size_t *advanced)
{
    IOByteCount inLen = 0;
    IOByteCount outLen = 0;
    const addr64_t inPa = ctx.input->getPhysicalSegment(ctx.inputOffset + done, &inLen, kIOMemoryMapperNone);
    addr64_t outPa = inPa;
    if (ctx.input == ctx.output && ctx.inputOffset == ctx.outputOffset) {
        outLen = inLen;
    } else {
        outPa = ctx.output->getPhysicalSegment(ctx.outputOffset + done, &outLen, kIOMemoryMapperNone);
    }
    if (!inPa || !inLen || !outPa || !outLen)
        return false;
    const size_t inSpan = cacheableRamPrefix(inPa, minSize(inLen, static_cast<size_t>(remain)));
    const size_t outSpan =
        (outPa == inPa) ? inSpan : cacheableRamPrefix(outPa, minSize(outLen, static_cast<size_t>(remain)));
    const bool bothCacheable = inSpan > 0 && outSpan > 0;
    if (bothCacheable) {
        size_t directChunk = 0;
        const int direct =
            tryDirectPhysicalChunk(inPa, outPa, inSpan, outSpan, ctx.chaining, *ctx.prep, ctx.operation, &directChunk);
        if (direct < 0)
            return false;
        if (direct > 0) {
            *advanced = directChunk;
            return true;
        }
    }
    // Step one block across a cacheable page-boundary straddle to resume zero-copy; batch non-cacheable or
    // overlapping fallback runs up to sizeof(ctx.block).
    const bool singleStraddle = bothCacheable && (inSpan < 16 || outSpan < 16);
    const size_t step = singleStraddle ? 16 : minSize(remain, sizeof(ctx.block));
    if (step > ctx.maxBlockUsed)
        ctx.maxBlockUsed = step;
    if (ctx.input->readBytes(ctx.inputOffset + done, ctx.block, step) != step ||
        cbcChunk(ctx.block, ctx.block, step, ctx.chaining, *ctx.prep, ctx.operation, false) != 0 ||
        ctx.output->writeBytes(ctx.outputOffset + done, ctx.block, step) != step) {
        return false;
    }
    *advanced = step;
    return true;
}

void releaseAsyncRequest(AsyncRequest *req)
{
    if (req->isDescriptor) {
        if (req->outputDesc && req->outputDesc != req->inputDesc)
            req->outputDesc->release();
        if (req->inputDesc)
            req->inputDesc->release();
    }
    explicitZero(&req->key, sizeof(req->key));
    IODelete(req, AsyncRequest, 1);
}
}  // namespace

extern "C" {
volatile uint32_t native_aes_registered = 0;
volatile uint32_t native_aes_completed = 0;
volatile uint32_t native_aes_unsupported_key = 0;
}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class NativeAES : public IOAESAccelerator {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(NativeAES) IOLock *asyncLock_ = nullptr;
    thread_call_t asyncCall_ = nullptr;
    AsyncRequest *asyncHead_ = nullptr;
    AsyncRequest *asyncTail_ = nullptr;
    bool asyncStopped_ = false;
    bool started_ = false;

    IOReturn ensureAsyncQueue();
    IOReturn enqueueAsync(AsyncRequest *req);
    IOReturn submitKernelAsync(void *input, void *output, unsigned long long bytes, IOAESIV *iv,
                               IOAESOperation operation, IOAESKeyData *key, IOAESCompletion callback, void *refcon);
    void stopAsync();
    static IOReturn performDescriptorSync(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                                          unsigned long long bytes, IOAESIV *iv, IOAESOperation operation,
                                          IOAESKeyData *key, unsigned long long inputOffset,
                                          unsigned long long outputOffset);
    static IOReturn performKernelSync(void *input, void *output, unsigned long long bytes, IOAESIV *iv,
                                      IOAESOperation operation, IOAESKeyData *key);
    static void asyncWorker(thread_call_param_t owner, thread_call_param_t);

public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;

    IOWorkLoop *getWorkLoop() const override
    {
        // NOLINTNEXTLINE(bugprone-parent-virtual-call): IOAESAccelerator's drives Apple's engine; IOService's is wanted
        return IOService::getWorkLoop();
    }

    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override
    {
        // NOLINTNEXTLINE(bugprone-parent-virtual-call): IOAESAccelerator's drives Apple's engine; IOService's is wanted
        return IOService::callPlatformFunction(name, wait, a, b, c, d);
    }

    const char *getAlgorithmName() override
    {
        return "AES-CBC";
    }

    bool isKeySupported(unsigned selector) override
    {
        return selector == 0 || selector >= kFirstDeviceKey;
    }

    unsigned getSupportedOptions() override
    {
        return 1;
    }

    IOReturn performAES(void *, void *, task_t, unsigned long long, IOAESIV *, IOAESOperation, IOAESKeyData *,
                        IOAESCompletion, void *) override;
    IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long, IOAESIV *, IOAESOperation,
                        IOAESKeyData *, unsigned long long, unsigned long long, IOAESCompletion, void *) override;
};

OSDefineMetaClassAndStructors(NativeAES, IOAESAccelerator)

    static IOReturn refuseKey(const IOAESKeyData &key, IOAESOperation operation)
{
    __atomic_fetch_add(&native_aes_unsupported_key, 1, __ATOMIC_RELAXED);
    switch_refusal_k(switch_refusal_key_with(kRefusedKey, static_cast<uint64_t>(key.selector) << 32 |
                                                              static_cast<uint32_t>(operation)),
                     "NativeAES", "hardware key",
                     "key selector %u, operation %d: only keys the caller passes or the console's own, encrypt or "
                     "decrypt",
                     static_cast<unsigned>(key.selector), static_cast<int>(operation));
    return kIOReturnUnsupported;
}

static bool operationAndSelectorSupported(const IOAESKeyData &key, IOAESOperation operation)
{
    if (operation != IOAESEncrypt && operation != IOAESDecrypt)
        return false;
    return key.selector == 0 || key.selector >= kFirstDeviceKey;
}

static IOReturn resolveKey(const IOAESKeyData &key, IOAESOperation operation, PreparedKey *prep)
{
    if (!operationAndSelectorSupported(key, operation))
        return refuseKey(key, operation);
    if (key.selector) {
        if (!prepareDeviceKey(key, prep))
            return refuseKey(key, operation);
    } else {
        prep->raw = key.bytes;
        prep->keyBytes = key.bits / 8;
    }
    return kIOReturnSuccess;
}

IOReturn NativeAES::ensureAsyncQueue()
{
    IOLock *lock = __atomic_load_n(&asyncLock_, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh)
            return kIOReturnNoMemory;
        IOLock *expected = nullptr;
        if (__atomic_compare_exchange_n(&asyncLock_, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            IOLockFree(fresh);
            lock = expected;
        }
    }
    IOLockLock(lock);
    if (asyncStopped_) {
        IOLockUnlock(lock);
        return kIOReturnNotReady;
    }
    if (!asyncCall_) {
        asyncCall_ = thread_call_allocate_with_options(&NativeAES::asyncWorker, this, THREAD_CALL_PRIORITY_KERNEL,
                                                       THREAD_CALL_OPTIONS_ONCE);
    }
    const IOReturn status = asyncCall_ ? kIOReturnSuccess : kIOReturnNoMemory;
    IOLockUnlock(lock);
    return status;
}

IOReturn NativeAES::enqueueAsync(AsyncRequest *req)
{
    retain();
    IOLockLock(asyncLock_);
    if (asyncStopped_ || !asyncCall_) {
        IOLockUnlock(asyncLock_);
        releaseAsyncRequest(req);
        release();
        return kIOReturnNotReady;
    }
    if (asyncTail_) {
        asyncTail_->next = req;
    } else {
        asyncHead_ = req;
    }
    asyncTail_ = req;
    thread_call_enter(asyncCall_);
    IOLockUnlock(asyncLock_);
    return kIOReturnSuccess;
}

void NativeAES::stopAsync()
{
    IOLock *lock = __atomic_load_n(&asyncLock_, __ATOMIC_ACQUIRE);
    thread_call_t call = nullptr;
    if (lock) {
        IOLockLock(lock);
        asyncStopped_ = true;
        call = asyncCall_;
        asyncCall_ = nullptr;
        IOLockUnlock(lock);
    }
    if (call) {
        thread_call_cancel_wait(call);
        thread_call_free(call);
    }
    AsyncRequest *pending = nullptr;
    if (lock) {
        IOLockLock(lock);
        pending = asyncHead_;
        asyncHead_ = nullptr;
        asyncTail_ = nullptr;
        IOLockUnlock(lock);
    }
    while (pending) {
        AsyncRequest *req = pending;
        pending = req->next;
        const IOAESCompletion callback = req->callback;
        void *const refcon = req->refcon;
        releaseAsyncRequest(req);
        callback(refcon, kIOReturnAborted);
        release();
    }
}

void NativeAES::asyncWorker(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<NativeAES *>(owner);
    for (;;) {
        IOLockLock(self->asyncLock_);
        AsyncRequest *req = self->asyncHead_;
        if (!req) {
            IOLockUnlock(self->asyncLock_);
            return;
        }
        self->asyncHead_ = req->next;
        if (!self->asyncHead_)
            self->asyncTail_ = nullptr;
        req->next = nullptr;
        const bool aborted = self->asyncStopped_;
        IOLockUnlock(self->asyncLock_);

        IOReturn status = kIOReturnAborted;
        if (!aborted) {
            if (req->isDescriptor) {
                status = performDescriptorSync(req->inputDesc, req->outputDesc, req->bytes, req->iv, req->operation,
                                               &req->key, req->inputOffset, req->outputOffset);
            } else {
                status =
                    performKernelSync(req->inputBuf, req->outputBuf, req->bytes, req->iv, req->operation, &req->key);
            }
        }
        const IOAESCompletion callback = req->callback;
        void *const refcon = req->refcon;
        releaseAsyncRequest(req);
        callback(refcon, status);
        self->release();
    }
}

bool NativeAES::start(IOService *provider)
{
    if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt || !g_crypto_funcs->ccaes_cbc_decrypt) {
        return false;
    }
    // NOLINTNEXTLINE(bugprone-parent-virtual-call): IOAESAccelerator's start drives Apple's engine; IOService's is wanted
    if (!IOService::start(provider)) {
        return false;
    }
    if (!deviceKeyLock() || ensureAsyncQueue() != kIOReturnSuccess) {
        stopAsync();
        if (IOLock *lock = __atomic_exchange_n(&asyncLock_, nullptr, __ATOMIC_ACQ_REL))
            IOLockFree(lock);
        // NOLINTNEXTLINE(bugprone-parent-virtual-call): IOAESAccelerator inherits IOService::stop without binding it
        IOService::stop(provider);
        return false;
    }
    started_ = true;
    __atomic_fetch_add(&gActiveInstances, 1, __ATOMIC_ACQ_REL);
    setProperty("NativeAESSoftwareKeysOnly", true);
    __atomic_store_n(&native_aes_registered, 1, __ATOMIC_RELEASE);
    registerService();
    return true;
}

void NativeAES::stop(IOService *provider)
{
    stopAsync();
    __atomic_store_n(&native_aes_registered, 0, __ATOMIC_RELEASE);
    if (started_) {
        started_ = false;
        if (__atomic_sub_fetch(&gActiveInstances, 1, __ATOMIC_ACQ_REL) == 0)
            wipeDeviceKeyCache(false);
    }
    // NOLINTNEXTLINE(bugprone-parent-virtual-call): IOAESAccelerator inherits IOService::stop without binding it
    IOService::stop(provider);
}

void NativeAES::free()
{
    stopAsync();
    if (IOLock *lock = __atomic_exchange_n(&asyncLock_, nullptr, __ATOMIC_ACQ_REL))
        IOLockFree(lock);
    if (started_) {
        started_ = false;
        __atomic_sub_fetch(&gActiveInstances, 1, __ATOMIC_ACQ_REL);
    }
    if (__atomic_load_n(&gActiveInstances, __ATOMIC_ACQUIRE) == 0)
        wipeDeviceKeyCache(true);
    // NOLINTNEXTLINE(bugprone-parent-virtual-call): IOAESAccelerator inherits IOService::free without binding it
    IOService::free();
}

IOReturn NativeAES::performDescriptorSync(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                                          unsigned long long bytes, IOAESIV *iv, IOAESOperation operation,
                                          IOAESKeyData *key, unsigned long long inputOffset,
                                          unsigned long long outputOffset)
{
    PreparedKey prep;
    IOReturn result = resolveKey(*key, operation, &prep);
    if (result)
        return result;
    result = input->prepare();
    if (result)
        return result;
    const bool sameDescriptor = input == output;
    if (!sameDescriptor) {
        result = output->prepare();
        if (result) {
            input->complete();
            return result;
        }
    }
    DescriptorContext ctx{};
    ctx.input = input;
    ctx.output = output;
    ctx.inputOffset = inputOffset;
    ctx.outputOffset = outputOffset;
    ctx.prep = &prep;
    ctx.operation = operation;
    memcpy(ctx.chaining, iv->bytes, 16);
    if (!tryDescriptorSeOffload(input, output, inputOffset, outputOffset, bytes, ctx.chaining, prep, operation)) {
        // Walk physical segments through the direct physical aperture instead of createMappingInTask(kernel_task):
        // avoids per-call kernel_pmap broadcast TLB shootdowns and guarantees identical physical addresses produce the
        // identical virtual address (never two aliased VAs for in-place CBC decrypt).
        for (unsigned long long done = 0; done < bytes;) {
            size_t advanced = 0;
            if (!stepDescriptorChunk(ctx, done, bytes - done, &advanced)) {
                result = kIOReturnIOError;
                break;
            }
            done += advanced;
        }
    }
    if (ctx.maxBlockUsed)
        explicitZero(ctx.block, ctx.maxBlockUsed);
    if (!result) {
        memcpy(iv->bytes, ctx.chaining, 16);
        __atomic_fetch_add(&native_aes_completed, 1, __ATOMIC_RELAXED);
    }
    explicitZero(ctx.chaining, sizeof(ctx.chaining));
    if (!sameDescriptor)
        output->complete();
    input->complete();
    return result;
}

IOReturn NativeAES::performKernelSync(void *input, void *output, unsigned long long bytes, IOAESIV *iv,
                                      IOAESOperation operation, IOAESKeyData *key)
{
    const uintptr_t inAddr = reinterpret_cast<uintptr_t>(input);
    const uintptr_t outAddr = reinterpret_cast<uintptr_t>(output);
    if (bytes > UINTPTR_MAX - inAddr || bytes > UINTPTR_MAX - outAddr)
        return kIOReturnBadArgument;
    PreparedKey prep;
    IOReturn result = resolveKey(*key, operation, &prep);
    if (result)
        return result;
    const auto *src = static_cast<const unsigned char *>(input);
    auto *dst = static_cast<unsigned char *>(output);
    // Partial overlap in either direction would clobber unread input during forward CBC; normalize to in-place first.
    if (inAddr != outAddr && inAddr < outAddr + bytes && outAddr < inAddr + bytes) {
        memmove(dst, src, static_cast<size_t>(bytes));
        src = dst;
    }
    unsigned char chaining[16];
    memcpy(chaining, iv->bytes, 16);
    if (cbcChunk(src, dst, static_cast<size_t>(bytes), chaining, prep, operation, true)) {
        result = kIOReturnIOError;
    } else {
        memcpy(iv->bytes, chaining, 16);
        __atomic_fetch_add(&native_aes_completed, 1, __ATOMIC_RELAXED);
    }
    explicitZero(chaining, sizeof(chaining));
    return result;
}

IOReturn NativeAES::performAES(IOMemoryDescriptor *input, IOMemoryDescriptor *output, unsigned long long bytes,
                               IOAESIV *iv, IOAESOperation operation, IOAESKeyData *key, unsigned long long inputOffset,
                               unsigned long long outputOffset, IOAESCompletion callback, void *refcon)
{
    if (!input || !output || !key || !iv || !bytes || (bytes & 15) || (bytes >> 4) > UINT32_MAX ||
        (key->bits != 128 && key->bits != 192 && key->bits != 256))
        return kIOReturnBadArgument;
    if (inputOffset > input->getLength() || bytes > input->getLength() - inputOffset ||
        outputOffset > output->getLength() || bytes > output->getLength() - outputOffset)
        return kIOReturnBadArgument;
    if (!callback)
        return performDescriptorSync(input, output, bytes, iv, operation, key, inputOffset, outputOffset);
    if (!operationAndSelectorSupported(*key, operation))
        return refuseKey(*key, operation);
    const IOReturn queueStatus = ensureAsyncQueue();
    if (queueStatus != kIOReturnSuccess)
        return queueStatus;
    AsyncRequest *req = IONewZero(AsyncRequest, 1);
    if (!req)
        return kIOReturnNoMemory;
    input->retain();
    if (output != input)
        output->retain();
    req->isDescriptor = true;
    req->inputDesc = input;
    req->outputDesc = output;
    req->inputOffset = inputOffset;
    req->outputOffset = outputOffset;
    req->bytes = bytes;
    req->iv = iv;
    req->operation = operation;
    req->key = *key;
    req->callback = callback;
    req->refcon = refcon;
    return enqueueAsync(req);
}

IOReturn NativeAES::submitKernelAsync(void *input, void *output, unsigned long long bytes, IOAESIV *iv,
                                      IOAESOperation operation, IOAESKeyData *key, IOAESCompletion callback,
                                      void *refcon)
{
    if (!operationAndSelectorSupported(*key, operation))
        return refuseKey(*key, operation);
    const IOReturn queueStatus = ensureAsyncQueue();
    if (queueStatus != kIOReturnSuccess)
        return queueStatus;
    AsyncRequest *req = IONewZero(AsyncRequest, 1);
    if (!req)
        return kIOReturnNoMemory;
    req->isDescriptor = false;
    req->inputBuf = input;
    req->outputBuf = output;
    req->bytes = bytes;
    req->iv = iv;
    req->operation = operation;
    req->key = *key;
    req->callback = callback;
    req->refcon = refcon;
    return enqueueAsync(req);
}

IOReturn NativeAES::performAES(void *input, void *output, task_t task, unsigned long long bytes, IOAESIV *iv,
                               IOAESOperation operation, IOAESKeyData *key, IOAESCompletion callback, void *refcon)
{
    if (!task || !input || !output || !key || !iv || !bytes || (bytes & 15) || (bytes >> 4) > UINT32_MAX ||
        (key->bits != 128 && key->bits != 192 && key->bits != 256))
        return kIOReturnBadArgument;
    if (task == kernel_task) {
        const uintptr_t inAddr = reinterpret_cast<uintptr_t>(input);
        const uintptr_t outAddr = reinterpret_cast<uintptr_t>(output);
        if (bytes > UINTPTR_MAX - inAddr || bytes > UINTPTR_MAX - outAddr)
            return kIOReturnBadArgument;
        if (!callback)
            return performKernelSync(input, output, bytes, iv, operation, key);
        return submitKernelAsync(input, output, bytes, iv, operation, key, callback, refcon);
    }
    if (input == output) {
        IOMemoryDescriptor *descriptor = IOMemoryDescriptor::withAddressRange(
            reinterpret_cast<mach_vm_address_t>(input), bytes, kIODirectionOutIn, task);
        if (!descriptor)
            return kIOReturnNoMemory;
        const IOReturn result = performAES(descriptor, descriptor, bytes, iv, operation, key, 0, 0, callback, refcon);
        descriptor->release();
        return result;
    }
    IOMemoryDescriptor *source =
        IOMemoryDescriptor::withAddressRange(reinterpret_cast<mach_vm_address_t>(input), bytes, kIODirectionOut, task);
    IOMemoryDescriptor *destination =
        IOMemoryDescriptor::withAddressRange(reinterpret_cast<mach_vm_address_t>(output), bytes, kIODirectionIn, task);
    if (!source || !destination) {
        if (source)
            source->release();
        if (destination)
            destination->release();
        return kIOReturnNoMemory;
    }
    const IOReturn result = performAES(source, destination, bytes, iv, operation, key, 0, 0, callback, refcon);
    source->release();
    destination->release();
    return result;
}
