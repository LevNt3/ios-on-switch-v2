// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstring>
#include <vector>

// NOLINTNEXTLINE(bugprone-suspicious-include): host test compiles the driver translation unit against stubs
#include "../NativeAES.cpp"

namespace {
namespace aes_test {
int kKernelTaskTag;
int kUserTaskTag;
const int kDummyMode = 1;
const crypto_functions kCryptoFuncs = {&kDummyMode, &kDummyMode};

struct DramRegion {
    uint8_t *va;
    addr64_t pa;
    size_t len;
    unsigned cacheAttr;
};

std::vector<DramRegion> gRegions;
unsigned gDigestCalls = 0;
unsigned gEncryptKeyCalls = 0;
unsigned gDecryptKeyCalls = 0;
unsigned gTegraSeAesCalls = 0;
unsigned gTegraSeSgCalls = 0;
size_t gTegraSeMinBytes = ~static_cast<size_t>(0);
bool gTegraSeSgAccept = false;
bool gPhystokvMultiPage = false;
bool gPhystokvBadPageTouched = false;
void (*gAksStartHook)() = nullptr;

void resetCounters()
{
    IOMemoryDescriptor::withAddressRangeCalls = 0;
    IOMemoryDescriptor::createMappingCalls = 0;
    IOMemoryDescriptor::lastDirection = kIODirectionNone;
    gDigestCalls = 0;
    gEncryptKeyCalls = 0;
    gDecryptKeyCalls = 0;
    gTegraSeAesCalls = 0;
    gTegraSeSgCalls = 0;
    gTegraSeMinBytes = ~static_cast<size_t>(0);
    gTegraSeSgAccept = false;
    gPhystokvMultiPage = false;
    gPhystokvBadPageTouched = false;
    gAksStartHook = nullptr;
    native_aes_stub::setThreadCallPaused(false);
}

uint8_t rotl(uint8_t v, unsigned s)
{
    const unsigned u = v;
    return static_cast<uint8_t>((u << s) | (u >> (8u - s)));
}

uint8_t rotr(uint8_t v, unsigned s)
{
    const unsigned u = v;
    return static_cast<uint8_t>((u >> s) | (u << (8u - s)));
}

void encryptBlock(const uint8_t in[16], uint8_t out[16], const aes_encrypt_ctx *cx)
{
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned k = cx->key[i % static_cast<unsigned>(cx->keyBytes)];
        out[i] = rotl(static_cast<uint8_t>(static_cast<unsigned>(in[i]) ^ k ^ (0x31u + i)), (i & 3u) + 1u);
    }
}

void decryptBlock(const uint8_t in[16], uint8_t out[16], const aes_decrypt_ctx *cx)
{
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned k = cx->key[i % static_cast<unsigned>(cx->keyBytes)];
        out[i] = static_cast<uint8_t>(static_cast<unsigned>(rotr(in[i], (i & 3u) + 1u)) ^ k ^ (0x31u + i));
    }
}
}  // namespace aes_test
}  // namespace

const crypto_functions *g_crypto_funcs = &aes_test::kCryptoFuncs;

extern "C" {
task_t kernel_task = &aes_test::kKernelTaskTag;
unsigned long gPhysBase = 0x80000000UL;
unsigned long gPhysSize = 0x10000000UL;

boolean_t pmap_valid_page(ppnum_t pn)
{
    const uint64_t pa = static_cast<uint64_t>(pn) << PAGE_SHIFT;
    for (const aes_test::DramRegion &r : aes_test::gRegions) {
        if (pa >= r.pa && pa < r.pa + r.len)
            return 1;
    }
    return 0;
}

unsigned int pmap_cache_attributes(ppnum_t pn)
{
    const uint64_t pa = static_cast<uint64_t>(pn) << PAGE_SHIFT;
    for (const aes_test::DramRegion &r : aes_test::gRegions) {
        if (pa >= r.pa && pa < r.pa + r.len)
            return r.cacheAttr;
    }
    return 0;
}

vm_map_address_t phystokv_range(addr64_t pa, vm_size_t *max_len)
{
    for (const aes_test::DramRegion &r : aes_test::gRegions) {
        if (pa >= r.pa && pa < r.pa + r.len) {
            if (aes_test::gPhystokvMultiPage) {
                const size_t req = *max_len;
                for (size_t off = 0; off < req; off += PAGE_SIZE) {
                    const ppnum_t pn = static_cast<ppnum_t>(atop_64(pa + off));
                    if (!pmap_valid_page(pn) || pmap_cache_attributes(pn) != 0x2u)
                        aes_test::gPhystokvBadPageTouched = true;
                }
                return reinterpret_cast<vm_map_address_t>(r.va + (pa - r.pa));
            }
            const size_t pageRoom = PAGE_SIZE - (pa & PAGE_MASK);
            const size_t regionRoom = static_cast<size_t>(r.pa + r.len - pa);
            const size_t cap = pageRoom < regionRoom ? pageRoom : regionRoom;
            if (*max_len > cap)
                *max_len = cap;
            return reinterpret_cast<vm_map_address_t>(r.va + (pa - r.pa));
        }
    }
    return 0;
}

int tegra_se_aes(tegra_se_mode, bool, const uint8_t *, unsigned, uint8_t *, const void *, void *, size_t)
{
    ++aes_test::gTegraSeAesCalls;
    return -1;
}

size_t tegra_se_aes_min_bytes(tegra_se_mode)
{
    return aes_test::gTegraSeMinBytes;
}

int tegra_se_aes_sg(tegra_se_mode mode, bool encrypt, const uint8_t *key, unsigned keyBytes, uint8_t *iv,
                    const tegra_se_sg_run *inRuns, unsigned inCount, const tegra_se_sg_run *outRuns, unsigned outCount,
                    size_t totalBytes)
{
    ++aes_test::gTegraSeSgCalls;
    if (!aes_test::gTegraSeSgAccept || mode != TEGRA_SE_CBC)
        return -1;
    std::vector<uint8_t> flatIn(totalBytes);
    std::vector<uint8_t> flatOut(totalBytes);
    size_t pos = 0;
    for (unsigned i = 0; i < inCount; ++i) {
        memcpy(flatIn.data() + pos, inRuns[i].va, inRuns[i].len);
        pos += inRuns[i].len;
    }
    if (pos != totalBytes)
        return -1;
    if (encrypt) {
        aes_encrypt_ctx cx{};
        aes_encrypt_key(key, static_cast<int>(keyBytes), &cx);
        aes_encrypt_cbc(flatIn.data(), iv, static_cast<unsigned>(totalBytes / 16), flatOut.data(), &cx);
        memcpy(iv, flatOut.data() + totalBytes - 16, 16);
    } else {
        aes_decrypt_ctx cx{};
        aes_decrypt_key(key, static_cast<int>(keyBytes), &cx);
        aes_decrypt_cbc(flatIn.data(), iv, static_cast<unsigned>(totalBytes / 16), flatOut.data(), &cx);
        memcpy(iv, flatIn.data() + totalBytes - 16, 16);
    }
    pos = 0;
    for (unsigned i = 0; i < outCount; ++i) {
        memcpy(const_cast<void *>(outRuns[i].va), flatOut.data() + pos, outRuns[i].len);
        pos += outRuns[i].len;
    }
    return pos == totalBytes ? 0 : -1;
}

void native_aks_device_key_start(void)
{
    if (aes_test::gAksStartHook)
        aes_test::gAksStartHook();
}

bool native_aks_device_digest(const char *label, uint8_t out[32])
{
    ++aes_test::gDigestCalls;
    uint32_t h = 2166136261u;
    for (const char *p = label; *p; ++p)
        h = (h ^ static_cast<uint8_t>(*p)) * 16777619u;
    for (unsigned i = 0; i < 32; ++i) {
        h = h * 1664525u + 1013904223u;
        out[i] = static_cast<uint8_t>(h >> 24);
    }
    return true;
}

void switch_refusal_k(uint64_t, const char *, const char *, const char *, ...)
{}

int aes_encrypt_key(const unsigned char *key, int key_len, aes_encrypt_ctx *cx)
{
    ++aes_test::gEncryptKeyCalls;
    cx->keyBytes = key_len;
    memcpy(cx->key, key, static_cast<size_t>(key_len));
    return 0;
}

int aes_decrypt_key(const unsigned char *key, int key_len, aes_decrypt_ctx *cx)
{
    ++aes_test::gDecryptKeyCalls;
    cx->keyBytes = key_len;
    memcpy(cx->key, key, static_cast<size_t>(key_len));
    return 0;
}

int aes_encrypt_cbc(const unsigned char *ibuf, const unsigned char *in_iv, unsigned int num_blk, unsigned char *obuf,
                    const aes_encrypt_ctx *cx)
{
    uint8_t chain[16];
    memcpy(chain, in_iv, 16);
    for (size_t b = 0; b < num_blk; ++b) {
        uint8_t x[16];
        for (size_t i = 0; i < 16; ++i)
            x[i] = ibuf[b * 16 + i] ^ chain[i];
        aes_test::encryptBlock(x, obuf + b * 16, cx);
        memcpy(chain, obuf + b * 16, 16);
    }
    return 0;
}

int aes_decrypt_cbc(const unsigned char *ibuf, const unsigned char *in_iv, unsigned int num_blk, unsigned char *obuf,
                    const aes_decrypt_ctx *cx)
{
    uint8_t chain[16];
    memcpy(chain, in_iv, 16);
    for (size_t b = 0; b < num_blk; ++b) {
        uint8_t cipher[16];
        memcpy(cipher, ibuf + b * 16, 16);
        uint8_t dec[16];
        aes_test::decryptBlock(cipher, dec, cx);
        for (size_t i = 0; i < 16; ++i)
            obuf[b * 16 + i] = dec[i] ^ chain[i];
        memcpy(chain, cipher, 16);
    }
    return 0;
}
}

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(mach_vm_address_t address, uint64_t length,
                                                         IODirection direction, task_t)
{
    ++withAddressRangeCalls;
    lastDirection = direction;
    auto *va = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(address));
    addr64_t pa = 0x90000000ULL;
    for (const aes_test::DramRegion &r : aes_test::gRegions) {
        if (va >= r.va && va + length <= r.va + r.len) {
            pa = r.pa + static_cast<uint64_t>(va - r.va);
            break;
        }
    }
    auto *desc = new IOMemoryDescriptor({{va, pa, static_cast<size_t>(length)}});
    desc->heapOwned = true;
    native_aes_stub::gDescriptorsAlive.fetch_add(1, std::memory_order_acq_rel);
    return desc;
}

namespace {
IOAESKeyData makeSoftKey(uint32_t bits)
{
    IOAESKeyData key{};
    key.bits = bits;
    key.selector = 0;
    for (unsigned i = 0; i < 32; ++i)
        key.bytes[i] = static_cast<uint8_t>(0xa0 + i);
    return key;
}

TEST(NativeAESTest, KernelTaskOperatesDirectlyWithZeroDescriptorsOrMappings)
{
    aes_test::resetCounters();
    NativeAES aes;
    std::vector<uint8_t> plain(128);
    for (size_t i = 0; i < plain.size(); ++i)
        plain[i] = static_cast<uint8_t>(i * 7 + 3);
    std::vector<uint8_t> buf = plain;
    IOAESKeyData key = makeSoftKey(128);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(i + 1);

    IOAESIV encIv = iv0;
    ASSERT_EQ(
        aes.performAES(buf.data(), buf.data(), kernel_task, buf.size(), &encIv, IOAESEncrypt, &key, nullptr, nullptr),
        kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::withAddressRangeCalls, 0u);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);
    EXPECT_EQ(memcmp(encIv.bytes, buf.data() + buf.size() - 16, 16), 0);

    uint8_t lastCipher[16];
    memcpy(lastCipher, buf.data() + buf.size() - 16, 16);
    IOAESIV decIv = iv0;
    ASSERT_EQ(
        aes.performAES(buf.data(), buf.data(), kernel_task, buf.size(), &decIv, IOAESDecrypt, &key, nullptr, nullptr),
        kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::withAddressRangeCalls, 0u);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);
    EXPECT_EQ(buf, plain);
    EXPECT_EQ(memcmp(decIv.bytes, lastCipher, 16), 0);
}

TEST(NativeAESTest, DescriptorUsesPhysicalApertureWithZeroKernelMappingsAndPreservesInPlaceIv)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    alignas(4096) uint8_t pageA[PAGE_SIZE];
    alignas(4096) uint8_t pageB[PAGE_SIZE];
    aes_test::gRegions.push_back({pageA, 0x80100000ULL, PAGE_SIZE, 0x2});
    aes_test::gRegions.push_back({pageB, 0x80200000ULL, PAGE_SIZE, 0x2});

    std::vector<uint8_t> plain(2 * PAGE_SIZE);
    for (size_t i = 0; i < plain.size(); ++i)
        plain[i] = static_cast<uint8_t>((i * 13 + 5) & 0xff);
    memcpy(pageA, plain.data(), PAGE_SIZE);
    memcpy(pageB, plain.data() + PAGE_SIZE, PAGE_SIZE);

    IOMemoryDescriptor desc1({{pageA, 0x80100000ULL, PAGE_SIZE}, {pageB, 0x80200000ULL, PAGE_SIZE}});
    IOMemoryDescriptor desc2({{pageA, 0x80100000ULL, PAGE_SIZE}, {pageB, 0x80200000ULL, PAGE_SIZE}});

    NativeAES aes;
    IOAESKeyData key = makeSoftKey(256);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(0x40 + i);

    IOAESIV encIv = iv0;
    ASSERT_EQ(aes.performAES(&desc1, &desc1, 2 * PAGE_SIZE, &encIv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);
    EXPECT_EQ(aes_test::gEncryptKeyCalls, 1u) << "key must expand once across all segments";
    EXPECT_EQ(desc1.prepareCalls, 1u);
    EXPECT_EQ(desc1.completeCalls, 1u);

    uint8_t lastCipher[16];
    memcpy(lastCipher, pageB + PAGE_SIZE - 16, 16);

    // Decrypt using two distinct descriptor objects aliasing the exact same physical pages.
    IOAESIV decIv = iv0;
    ASSERT_EQ(aes.performAES(&desc1, &desc2, 2 * PAGE_SIZE, &decIv, IOAESDecrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);
    EXPECT_EQ(aes_test::gDecryptKeyCalls, 1u);
    EXPECT_EQ(memcmp(decIv.bytes, lastCipher, 16), 0);
    EXPECT_EQ(memcmp(pageA, plain.data(), PAGE_SIZE), 0);
    EXPECT_EQ(memcmp(pageB, plain.data() + PAGE_SIZE, PAGE_SIZE), 0);
}

TEST(NativeAESTest, CrossPageStraddlingBlockAndUncachedPageFallback)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    alignas(4096) uint8_t pageA[PAGE_SIZE];
    alignas(4096) uint8_t pageB[PAGE_SIZE];
    // pageA is cacheable DRAM, pageB is uncached (WIMG = 0x4): must fall back to readBytes/writeBytes safely.
    aes_test::gRegions.push_back({pageA, 0x80300000ULL, PAGE_SIZE, 0x2});
    aes_test::gRegions.push_back({pageB, 0x80400000ULL, PAGE_SIZE, 0x4});

    memset(pageA, 0, PAGE_SIZE);
    memset(pageB, 0, PAGE_SIZE);
    const uint64_t offset = PAGE_SIZE - 8;
    const size_t len = 64;
    std::vector<uint8_t> plain(len);
    for (size_t i = 0; i < len; ++i)
        plain[i] = static_cast<uint8_t>(0x20 + i);
    IOMemoryDescriptor desc({{pageA, 0x80300000ULL, PAGE_SIZE}, {pageB, 0x80400000ULL, PAGE_SIZE}});
    ASSERT_EQ(desc.writeBytes(offset, plain.data(), len), len);

    NativeAES aes;
    IOAESKeyData key = makeSoftKey(128);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(0x80 + i);

    IOAESIV encIv = iv0;
    ASSERT_EQ(aes.performAES(&desc, &desc, len, &encIv, IOAESEncrypt, &key, offset, offset, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);

    uint8_t lastCipher[16];
    ASSERT_EQ(desc.readBytes(offset + len - 16, lastCipher, 16), 16u);
    IOAESIV decIv = iv0;
    ASSERT_EQ(aes.performAES(&desc, &desc, len, &decIv, IOAESDecrypt, &key, offset, offset, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);
    EXPECT_EQ(memcmp(decIv.bytes, lastCipher, 16), 0);

    std::vector<uint8_t> out(len);
    ASSERT_EQ(desc.readBytes(offset, out.data(), len), len);
    EXPECT_EQ(out, plain);
}

TEST(NativeAESTest, UserTaskInPlaceCreatesSingleDescriptor)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    alignas(4096) uint8_t buf[PAGE_SIZE];
    aes_test::gRegions.push_back({buf, 0x80500000ULL, PAGE_SIZE, 0x2});
    for (size_t i = 0; i < 64; ++i)
        buf[i] = static_cast<uint8_t>(i ^ 0x5c);
    std::vector<uint8_t> plain(buf, buf + 64);

    NativeAES aes;
    IOAESKeyData key = makeSoftKey(128);
    const IOAESIV iv0{};
    IOAESIV encIv = iv0;
    ASSERT_EQ(aes.performAES(buf, buf, &aes_test::kUserTaskTag, 64, &encIv, IOAESEncrypt, &key, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::withAddressRangeCalls, 1u);
    EXPECT_EQ(IOMemoryDescriptor::lastDirection, kIODirectionOutIn);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);

    IOAESIV decIv = iv0;
    ASSERT_EQ(aes.performAES(buf, buf, &aes_test::kUserTaskTag, 64, &decIv, IOAESDecrypt, &key, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(IOMemoryDescriptor::withAddressRangeCalls, 2u);
    EXPECT_EQ(IOMemoryDescriptor::createMappingCalls, 0u);
    EXPECT_EQ(memcmp(buf, plain.data(), 64), 0);
}

TEST(NativeAESTest, DeviceKeysAreCachedAndSchedulesReusedAcrossCalls)
{
    aes_test::resetCounters();
    NativeAES aes;
    uint8_t buf[32] = {};
    for (unsigned i = 0; i < 32; ++i)
        buf[i] = static_cast<uint8_t>(i + 1);
    std::vector<uint8_t> plain(buf, buf + 32);

    IOAESKeyData key2000{};
    key2000.bits = 256;
    key2000.selector = 2000;
    IOAESKeyData key2212{};
    key2212.bits = 128;
    key2212.selector = 2212;
    IOAESKeyData invalidKey{};
    invalidKey.bits = 128;
    invalidKey.selector = 500;

    IOAESIV iv{};
    EXPECT_EQ(aes.performAES(buf, buf, kernel_task, 32, &iv, IOAESEncrypt, &invalidKey, nullptr, nullptr),
              kIOReturnUnsupported);
    EXPECT_EQ(
        aes.performAES(buf, buf, kernel_task, 32, &iv, static_cast<IOAESOperation>(99), &key2000, nullptr, nullptr),
        kIOReturnUnsupported);
    EXPECT_EQ(aes_test::gDigestCalls, 0u);

    for (unsigned round = 0; round < 5; ++round) {
        IOAESIV encIv{};
        IOAESIV decIv{};
        ASSERT_EQ(aes.performAES(buf, buf, kernel_task, 32, &encIv, IOAESEncrypt, &key2000, nullptr, nullptr),
                  kIOReturnSuccess);
        ASSERT_EQ(aes.performAES(buf, buf, kernel_task, 32, &decIv, IOAESDecrypt, &key2000, nullptr, nullptr),
                  kIOReturnSuccess);
        EXPECT_EQ(memcmp(buf, plain.data(), 32), 0);
    }
    EXPECT_EQ(aes_test::gDigestCalls, 1u);
    EXPECT_EQ(aes_test::gEncryptKeyCalls, 1u);
    EXPECT_EQ(aes_test::gDecryptKeyCalls, 1u);

    for (unsigned round = 0; round < 3; ++round) {
        IOAESIV encIv{};
        ASSERT_EQ(aes.performAES(buf, buf, kernel_task, 32, &encIv, IOAESEncrypt, &key2212, nullptr, nullptr),
                  kIOReturnSuccess);
    }
    EXPECT_EQ(aes_test::gDigestCalls, 2u);
    EXPECT_EQ(aes_test::gEncryptKeyCalls, 2u);
    EXPECT_EQ(aes_test::gDecryptKeyCalls, 2u);
    aes.free();
}

TEST(NativeAESTest, AsyncCallbackRunsOffCallerThreadAndRetainsDescriptors)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    alignas(4096) uint8_t buf[PAGE_SIZE];
    aes_test::gRegions.push_back({buf, 0x80500000ULL, PAGE_SIZE, 0x2});
    for (size_t i = 0; i < 64; ++i)
        buf[i] = static_cast<uint8_t>(0x33 + i * 3);
    const std::vector<uint8_t> plain(buf, buf + 64);

    NativeAES aes;
    IOService provider;
    ASSERT_TRUE(aes.start(&provider));

    IOAESKeyData key = makeSoftKey(128);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(0x10 + i);

    std::vector<uint8_t> expectedCipher = plain;
    IOAESIV expectedIv = iv0;
    ASSERT_EQ(aes.performAES(expectedCipher.data(), expectedCipher.data(), kernel_task, expectedCipher.size(),
                             &expectedIv, IOAESEncrypt, &key, nullptr, nullptr),
              kIOReturnSuccess);

    struct CallbackState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        IOReturn status = kIOReturnIOError;
        std::thread::id threadId{};
    };

    const auto cb = [](void *refcon, IOReturn status) {
        auto *st = static_cast<CallbackState *>(refcon);
        {
            const std::lock_guard<std::mutex> guard(st->mu);
            st->status = status;
            st->threadId = std::this_thread::get_id();
            st->done = true;
        }
        st->cv.notify_all();
    };

    const std::thread::id callerId = std::this_thread::get_id();
    CallbackState userState;
    IOAESIV userIv = iv0;
    native_aes_stub::setThreadCallPaused(true);
    {
        IOAESKeyData stackKey = key;
        ASSERT_EQ(
            aes.performAES(buf, buf, &aes_test::kUserTaskTag, 64, &userIv, IOAESEncrypt, &stackKey, cb, &userState),
            kIOReturnSuccess);
        memset(&stackKey, 0xee, sizeof(stackKey));
    }
    EXPECT_FALSE(userState.done);
    EXPECT_EQ(native_aes_stub::gDescriptorsAlive.load(std::memory_order_acquire), 1u);
    native_aes_stub::setThreadCallPaused(false);
    {
        std::unique_lock<std::mutex> lock(userState.mu);
        userState.cv.wait(lock, [&] {
            return userState.done;
        });
    }
    EXPECT_EQ(userState.status, kIOReturnSuccess);
    EXPECT_NE(userState.threadId, callerId);
    EXPECT_EQ(native_aes_stub::gDescriptorsAlive.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(memcmp(buf, expectedCipher.data(), 64), 0);
    EXPECT_EQ(memcmp(userIv.bytes, expectedIv.bytes, 16), 0);

    CallbackState kernelState;
    IOAESIV decIv = iv0;
    native_aes_stub::setThreadCallPaused(true);
    ASSERT_EQ(aes.performAES(buf, buf, kernel_task, 64, &decIv, IOAESDecrypt, &key, cb, &kernelState),
              kIOReturnSuccess);
    EXPECT_FALSE(kernelState.done);
    native_aes_stub::setThreadCallPaused(false);
    {
        std::unique_lock<std::mutex> lock(kernelState.mu);
        kernelState.cv.wait(lock, [&] {
            return kernelState.done;
        });
    }
    EXPECT_EQ(kernelState.status, kIOReturnSuccess);
    EXPECT_NE(kernelState.threadId, callerId);
    EXPECT_EQ(memcmp(buf, plain.data(), 64), 0);

    aes.stop(&provider);
    aes.free();
}

TEST(NativeAESTest, PrepareDeviceKeyDoesNotHoldCacheLockDuringAksStart)
{
    aes_test::resetCounters();
    NativeAES aes;
    IOService provider;
    ASSERT_TRUE(aes.start(&provider));

    static bool lockWasFree = false;
    lockWasFree = false;
    aes_test::gAksStartHook = [] {
        IOLock *lock = __atomic_load_n(&gDeviceKeyLock, __ATOMIC_ACQUIRE);
        if (lock && lock->mutex.try_lock()) {
            lockWasFree = true;
            lock->mutex.unlock();
        }
    };

    uint8_t buf[32] = {};
    IOAESKeyData key2500{};
    key2500.bits = 256;
    key2500.selector = 2500;
    IOAESIV iv{};
    ASSERT_EQ(aes.performAES(buf, buf, kernel_task, sizeof(buf), &iv, IOAESEncrypt, &key2500, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_TRUE(lockWasFree);

    aes_test::gAksStartHook = nullptr;
    aes.stop(&provider);
    aes.free();
}

TEST(NativeAESTest, KernelTaskPartialOverlapForwardAndBackwardRoundTrip)
{
    aes_test::resetCounters();
    NativeAES aes;
    IOAESKeyData key = makeSoftKey(256);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(0x55 + i);

    constexpr size_t kLen = 512;
    std::vector<uint8_t> plain(kLen);
    for (size_t i = 0; i < kLen; ++i)
        plain[i] = static_cast<uint8_t>((i * 19 + 7) & 0xff);

    std::vector<uint8_t> refCipher(kLen);
    IOAESIV refEncIv = iv0;
    ASSERT_EQ(aes.performAES(plain.data(), refCipher.data(), kernel_task, kLen, &refEncIv, IOAESEncrypt, &key, nullptr,
                             nullptr),
              kIOReturnSuccess);

    for (const int shift : {16, 7, -16, -5}) {
        constexpr size_t kPad = 32;
        std::vector<uint8_t> arena(kLen + 2 * kPad, 0xaa);
        const size_t inOff = kPad;
        const size_t outOff = static_cast<size_t>(static_cast<ptrdiff_t>(kPad) + shift);
        memcpy(arena.data() + inOff, plain.data(), kLen);

        IOAESIV encIv = iv0;
        ASSERT_EQ(aes.performAES(arena.data() + inOff, arena.data() + outOff, kernel_task, kLen, &encIv, IOAESEncrypt,
                                 &key, nullptr, nullptr),
                  kIOReturnSuccess);
        EXPECT_EQ(memcmp(arena.data() + outOff, refCipher.data(), kLen), 0) << "encrypt shift " << shift;
        EXPECT_EQ(memcmp(encIv.bytes, refEncIv.bytes, 16), 0) << "encrypt iv shift " << shift;
        for (size_t i = 0; i < arena.size(); ++i) {
            if (i < outOff || i >= outOff + kLen) {
                const uint8_t expected = (i >= inOff && i < inOff + kLen) ? plain[i - inOff] : 0xaa;
                ASSERT_EQ(arena[i], expected) << "outside dst clobbered at " << i << " shift " << shift;
            }
        }

        // Decrypt back with the reverse shift into inOff.
        IOAESIV decIv = iv0;
        ASSERT_EQ(aes.performAES(arena.data() + outOff, arena.data() + inOff, kernel_task, kLen, &decIv, IOAESDecrypt,
                                 &key, nullptr, nullptr),
                  kIOReturnSuccess);
        EXPECT_EQ(memcmp(arena.data() + inOff, plain.data(), kLen), 0) << "decrypt shift " << shift;
        EXPECT_EQ(memcmp(decIv.bytes, refEncIv.bytes, 16), 0) << "decrypt iv shift " << shift;
    }
}

TEST(NativeAESTest, RejectsBlockCountOverflowOver32Bits)
{
    aes_test::resetCounters();
    NativeAES aes;
    uint8_t buf[32] = {};
    IOAESKeyData key = makeSoftKey(128);
    IOAESIV iv{};
    const unsigned long long overflowBytes = (static_cast<unsigned long long>(UINT32_MAX) + 1ULL) * 16ULL;

    EXPECT_EQ(aes.performAES(buf, buf, kernel_task, overflowBytes, &iv, IOAESEncrypt, &key, nullptr, nullptr),
              kIOReturnBadArgument);

    IOMemoryDescriptor desc({{buf, 0x80100000ULL, sizeof(buf)}});
    EXPECT_EQ(aes.performAES(&desc, &desc, overflowBytes, &iv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnBadArgument);
}

TEST(NativeAESTest, MultiPageContiguousSegmentWithUncachedTailFallsBackSafely)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    aes_test::gPhystokvMultiPage = true;
    alignas(4096) uint8_t twoPages[2 * PAGE_SIZE];
    aes_test::gRegions.push_back({twoPages, 0x80600000ULL, PAGE_SIZE, 0x2});
    aes_test::gRegions.push_back({twoPages + PAGE_SIZE, 0x80601000ULL, PAGE_SIZE, 0x4});

    std::vector<uint8_t> plain(2 * PAGE_SIZE);
    for (size_t i = 0; i < plain.size(); ++i)
        plain[i] = static_cast<uint8_t>((i * 29 + 11) & 0xff);
    memcpy(twoPages, plain.data(), plain.size());

    IOMemoryDescriptor desc({{twoPages, 0x80600000ULL, 2 * PAGE_SIZE}});
    NativeAES aes;
    IOAESKeyData key = makeSoftKey(128);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(0x90 + i);

    IOAESIV encIv = iv0;
    ASSERT_EQ(aes.performAES(&desc, &desc, 2 * PAGE_SIZE, &encIv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_FALSE(aes_test::gPhystokvBadPageTouched);

    IOAESIV decIv = iv0;
    ASSERT_EQ(aes.performAES(&desc, &desc, 2 * PAGE_SIZE, &decIv, IOAESDecrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_FALSE(aes_test::gPhystokvBadPageTouched);
    EXPECT_EQ(memcmp(twoPages, plain.data(), plain.size()), 0);
}

TEST(NativeAESTest, StopAbortsQueuedAsyncWipesDeviceKeysAndFreesLock)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    alignas(4096) uint8_t buf[PAGE_SIZE];
    aes_test::gRegions.push_back({buf, 0x80700000ULL, PAGE_SIZE, 0x2});

    NativeAES aes;
    IOService provider;
    ASSERT_TRUE(aes.start(&provider));
    EXPECT_EQ(native_aes_registered, 1u);

    IOAESKeyData key2600{};
    key2600.bits = 256;
    key2600.selector = 2600;
    IOAESIV iv{};
    ASSERT_EQ(aes.performAES(buf, buf, kernel_task, 32, &iv, IOAESEncrypt, &key2600, nullptr, nullptr),
              kIOReturnSuccess);
    ASSERT_GT(__atomic_load_n(&gDeviceKeyCount, __ATOMIC_ACQUIRE), 0u);

    std::atomic<IOReturn> abortedStatus{kIOReturnSuccess};
    const auto cb = [](void *refcon, IOReturn status) {
        static_cast<std::atomic<IOReturn> *>(refcon)->store(status, std::memory_order_release);
    };

    native_aes_stub::setThreadCallPaused(true);
    ASSERT_EQ(aes.performAES(buf, buf, &aes_test::kUserTaskTag, 64, &iv, IOAESEncrypt, &key2600, cb, &abortedStatus),
              kIOReturnSuccess);
    EXPECT_EQ(native_aes_stub::gDescriptorsAlive.load(std::memory_order_acquire), 1u);

    aes.stop(&provider);
    native_aes_stub::setThreadCallPaused(false);

    EXPECT_EQ(abortedStatus.load(std::memory_order_acquire), kIOReturnAborted);
    EXPECT_EQ(native_aes_stub::gDescriptorsAlive.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(aes.retainCount.load(std::memory_order_acquire), 1);
    EXPECT_EQ(native_aes_registered, 0u);
    EXPECT_EQ(provider.stopCalls, 0u);
    EXPECT_EQ(aes.stopCalls, 1u);
    EXPECT_EQ(__atomic_load_n(&gDeviceKeyCount, __ATOMIC_ACQUIRE), 0u);
    const auto *rawKeys = reinterpret_cast<const uint8_t *>(gDeviceKeys);
    const size_t keyCacheBytes = sizeof(CachedDeviceKey) * kDeviceKeyCacheCap;
    for (size_t i = 0; i < keyCacheBytes; ++i)
        ASSERT_EQ(rawKeys[i], 0u) << "cached key byte not wiped at " << i;

    aes.free();
    EXPECT_EQ(aes.freeCalls, 1u);
    EXPECT_EQ(__atomic_load_n(&gDeviceKeyLock, __ATOMIC_ACQUIRE), nullptr);

    // Re-starting after teardown must recreate gDeviceKeyLock cleanly.
    NativeAES aes2;
    ASSERT_TRUE(aes2.start(&provider));
    ASSERT_EQ(aes2.performAES(buf, buf, kernel_task, 32, &iv, IOAESEncrypt, &key2600, nullptr, nullptr),
              kIOReturnSuccess);
    aes2.stop(&provider);
    aes2.free();
    EXPECT_EQ(__atomic_load_n(&gDeviceKeyLock, __ATOMIC_ACQUIRE), nullptr);
}

TEST(NativeAESTest, MultiPageDescriptorUsesZeroCopySeScatterGatherAboveCutoverAndSkipsSeBelow)
{
    aes_test::resetCounters();
    aes_test::gRegions.clear();
    alignas(4096) uint8_t inA[PAGE_SIZE];
    alignas(4096) uint8_t inB[PAGE_SIZE];
    alignas(4096) uint8_t outA[PAGE_SIZE];
    alignas(4096) uint8_t outB[PAGE_SIZE];
    aes_test::gRegions.push_back({inA, 0x80800000ULL, PAGE_SIZE, 0x2});
    aes_test::gRegions.push_back({inB, 0x80900000ULL, PAGE_SIZE, 0x2});
    aes_test::gRegions.push_back({outA, 0x80a00000ULL, PAGE_SIZE, 0x2});
    aes_test::gRegions.push_back({outB, 0x80b00000ULL, PAGE_SIZE, 0x2});

    std::vector<uint8_t> plain(2 * PAGE_SIZE);
    for (size_t i = 0; i < plain.size(); ++i)
        plain[i] = static_cast<uint8_t>((i * 41 + 9) & 0xff);
    memcpy(inA, plain.data(), PAGE_SIZE);
    memcpy(inB, plain.data() + PAGE_SIZE, PAGE_SIZE);
    memset(outA, 0, PAGE_SIZE);
    memset(outB, 0, PAGE_SIZE);

    IOMemoryDescriptor inDesc({{inA, 0x80800000ULL, PAGE_SIZE}, {inB, 0x80900000ULL, PAGE_SIZE}});
    IOMemoryDescriptor outDesc({{outA, 0x80a00000ULL, PAGE_SIZE}, {outB, 0x80b00000ULL, PAGE_SIZE}});
    NativeAES aes;
    IOAESKeyData key = makeSoftKey(256);
    IOAESIV iv0{};
    for (unsigned i = 0; i < 16; ++i)
        iv0.bytes[i] = static_cast<uint8_t>(0x21 + i);

    // Below cutover: zero calls to tegra_se_aes or tegra_se_aes_sg across both segments.
    aes_test::gTegraSeMinBytes = 4 * PAGE_SIZE;
    aes_test::gTegraSeSgAccept = true;
    IOAESIV cpuIv = iv0;
    ASSERT_EQ(aes.performAES(&inDesc, &outDesc, 2 * PAGE_SIZE, &cpuIv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(aes_test::gTegraSeAesCalls, 0u);
    EXPECT_EQ(aes_test::gTegraSeSgCalls, 0u);

    std::vector<uint8_t> expectedCipher(2 * PAGE_SIZE);
    memcpy(expectedCipher.data(), outA, PAGE_SIZE);
    memcpy(expectedCipher.data() + PAGE_SIZE, outB, PAGE_SIZE);

    // At/above cutover: single zero-copy tegra_se_aes_sg offload across both non-contiguous pages.
    memset(outA, 0, PAGE_SIZE);
    memset(outB, 0, PAGE_SIZE);
    aes_test::gTegraSeMinBytes = 2 * PAGE_SIZE;
    IOAESIV seIv = iv0;
    ASSERT_EQ(aes.performAES(&inDesc, &outDesc, 2 * PAGE_SIZE, &seIv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(aes_test::gTegraSeSgCalls, 1u);
    EXPECT_EQ(aes_test::gTegraSeAesCalls, 0u);
    EXPECT_EQ(memcmp(seIv.bytes, cpuIv.bytes, 16), 0);
    EXPECT_EQ(memcmp(outA, expectedCipher.data(), PAGE_SIZE), 0);
    EXPECT_EQ(memcmp(outB, expectedCipher.data() + PAGE_SIZE, PAGE_SIZE), 0);

    // Decrypt back through tegra_se_aes_sg (outDesc -> inDesc) and verify bit-identical plaintext & IV.
    memset(inA, 0, PAGE_SIZE);
    memset(inB, 0, PAGE_SIZE);
    IOAESIV decIv = iv0;
    ASSERT_EQ(aes.performAES(&outDesc, &inDesc, 2 * PAGE_SIZE, &decIv, IOAESDecrypt, &key, 0, 0, nullptr, nullptr),
              kIOReturnSuccess);
    EXPECT_EQ(aes_test::gTegraSeSgCalls, 2u);
    EXPECT_EQ(memcmp(decIv.bytes, cpuIv.bytes, 16), 0);
    EXPECT_EQ(memcmp(inA, plain.data(), PAGE_SIZE), 0);
    EXPECT_EQ(memcmp(inB, plain.data() + PAGE_SIZE, PAGE_SIZE), 0);
}
}  // namespace
