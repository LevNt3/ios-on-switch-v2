#ifndef SWITCH_TRANSLATE_ARM64E_NATIVE_MALLOC_OBJC_OBJC_TEST_FIXTURE_H
#define SWITCH_TRANSLATE_ARM64E_NATIVE_MALLOC_OBJC_OBJC_TEST_FIXTURE_H

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "translate/arm64e/native/splice_test_harness.h"

namespace switch_objc_test {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/malloc_objc/malloc_objc_24B119.a64xsplice";
constexpr uint32_t kCanonical = 0x20000000u;

struct alignas(16) FakeObjcClass {
    uint64_t isa;
    uint64_t superclass;
    uint64_t cache_buckets;
    uint32_t cache_mask_and_flags;
    uint16_t pad_1c;
    uint16_t fast_flags;
    uint64_t bits;
};

struct FakeProtocol {
    uint64_t isa;
    const char *name;
    void *protocols;
    uint64_t pad[5];
    uint32_t size;
    uint32_t flags;
};

struct FakeProtoList {
    uint64_t count;
    FakeProtocol *list[16];
};

struct FakeProtoArray {
    uint32_t count;
    uint32_t pad;
    FakeProtoList *lists[16];
};

struct FakeClassRo {
    uint64_t pad[5];
    uint64_t baseProtocols;
};

struct FakeClassRw {
    uint64_t flags;
    std::atomic<uint64_t> ro_or_ext;
};

struct FakeClassRwe {
    uint64_t ro;
    uint64_t methods;
    uint64_t properties;
    std::atomic<uint64_t> protocols;
    uint64_t demangled;
    uint32_t version;
    uint32_t pad;
};

struct FakeHeaderInfoRw {
    uint32_t count;
    uint32_t entsize;
    uint64_t headers[64];
};

struct FakeNXMapPair {
    const char *key;
    void *value;
};

struct FakeNXMapTable {
    void *prototype;
    uint32_t count;
    uint32_t nbBucketsMinusOne;
    FakeNXMapPair *buckets;
};

struct FakeDyldConfig {
    uint8_t pad0[0x184];
    uint8_t log_apis;
    uint8_t pad1[0x2b];
    uint64_t dsc_base;
    uint8_t pad2[0x30];
    void *hdr_rw;
    uint64_t pad3;
    void *cls_ht;
};

struct FakeDyldApis {
    uint64_t vtable;
    FakeDyldConfig *config;
    uint8_t pad0[0x238];
    uint64_t app_map_count;
    uint8_t pad1[0x1f8];
    void *app_map_present;
};

static_assert(offsetof(FakeObjcClass, fast_flags) == 0x1e);
static_assert(offsetof(FakeObjcClass, bits) == 0x20);
static_assert(offsetof(FakeProtocol, protocols) == 16);
static_assert(offsetof(FakeProtocol, flags) == 68);
static_assert(offsetof(FakeClassRo, baseProtocols) == 40);
static_assert(offsetof(FakeClassRwe, ro) == 0);
static_assert(offsetof(FakeClassRwe, protocols) == 24);
static_assert(offsetof(FakeNXMapTable, nbBucketsMinusOne) == 0x0c);
static_assert(offsetof(FakeNXMapTable, buckets) == 0x10);
static_assert(offsetof(FakeDyldConfig, log_apis) == 0x184);
static_assert(offsetof(FakeDyldConfig, dsc_base) == 0x1b0);
static_assert(offsetof(FakeDyldConfig, hdr_rw) == 0x1e8);
static_assert(offsetof(FakeDyldConfig, cls_ht) == 0x1f8);
static_assert(offsetof(FakeDyldApis, config) == 0x8);
static_assert(offsetof(FakeDyldApis, app_map_count) == 0x248);
static_assert(offsetof(FakeDyldApis, app_map_present) == 0x448);

inline uint64_t refLookup8(const uint8_t *k, size_t len, uint64_t salt)
{
    auto mix = [](uint64_t &a, uint64_t &b, uint64_t &c) {
        a -= b;
        a -= c;
        a ^= (c >> 43);
        b -= c;
        b -= a;
        b ^= (a << 9);
        c -= a;
        c -= b;
        c ^= (b >> 8);
        a -= b;
        a -= c;
        a ^= (c >> 38);
        b -= c;
        b -= a;
        b ^= (a << 23);
        c -= a;
        c -= b;
        c ^= (b >> 5);
        a -= b;
        a -= c;
        a ^= (c >> 35);
        b -= c;
        b -= a;
        b ^= (a << 49);
        c -= a;
        c -= b;
        c ^= (b >> 11);
        a -= b;
        a -= c;
        a ^= (c >> 12);
        b -= c;
        b -= a;
        b ^= (a << 18);
        c -= a;
        c -= b;
        c ^= (b >> 22);
    };
    uint64_t a = salt, b = salt, c = 0x9e3779b97f4a7c13ull;
    size_t rem = len;
    const uint8_t *p = k;
    while (rem >= 24) {
        uint64_t v0, v1, v2;
        memcpy(&v0, p, 8);
        memcpy(&v1, p + 8, 8);
        memcpy(&v2, p + 16, 8);
        a += v0;
        b += v1;
        c += v2;
        mix(a, b, c);
        p += 24;
        rem -= 24;
    }
    c += len;
    if (rem >= 16) {
        uint64_t v0, v1;
        memcpy(&v0, p, 8);
        memcpy(&v1, p + 8, 8);
        a += v0;
        b += v1;
        for (size_t i = 16; i < rem; i++)
            c += static_cast<uint64_t>(p[i]) << ((i - 15) * 8);
    } else if (rem >= 8) {
        uint64_t v0;
        memcpy(&v0, p, 8);
        a += v0;
        for (size_t i = 8; i < rem; i++)
            b += static_cast<uint64_t>(p[i]) << ((i - 8) * 8);
    } else {
        for (size_t i = 0; i < rem; i++)
            a += static_cast<uint64_t>(p[i]) << (i * 8);
    }
    mix(a, b, c);
    return c;
}

inline uint32_t refNamedClassHash(const char *s)
{
    if (!s)
        return 0;
    const size_t n = strlen(s) + 1;
    uint64_t acc = 0;
    size_t off = 0;
    while (n - off >= 8) {
        uint64_t v = 0;
        memcpy(&v, s + off, 8);
        acc = a64x_eval_pacga(acc, v);
        off += 8;
    }
    if (n - off >= 4) {
        uint32_t v = 0;
        memcpy(&v, s + off, 4);
        acc = a64x_eval_pacga(acc, v);
        off += 4;
    }
    if (n - off >= 2) {
        uint16_t v = 0;
        memcpy(&v, s + off, 2);
        acc = a64x_eval_pacga(acc, v);
        off += 2;
    }
    if (n - off >= 1)
        acc = a64x_eval_pacga(acc, static_cast<uint8_t>(s[off]));
    return static_cast<uint32_t>(acc >> 32);
}

struct MockState {
    std::atomic<int> cctp_slow{0};
    std::atomic<int> nsctp_slow{0};
    std::atomic<int> nsctp_cls_slow{0};
    std::atomic<int> pctp_slow{0};
    std::atomic<int> luc_slow{0};
    std::atomic<int> gpc_slow{0};
    std::atomic<int> gcnct_slow{0};
    std::atomic<int> unlock_slow{0};
    int cctp_slow_ret = 1;
    void *(*luc_slow_hook)(const char *) = nullptr;
    void *gpc_slow_ret = reinterpret_cast<void *>(0x69C0510Full);
    void *gcnct_slow_ret = reinterpret_cast<void *>(0x6C0C7510ull);
};

inline MockState g_st;

inline void *stubNoop1(void *a)
{
    return a;
}

inline void *stubCalloc(size_t, size_t, uint64_t)
{
    return nullptr;
}

inline void *stubMsgSend(void *a, uint64_t)
{
    return a;
}

inline void stubVoid1(void *)
{}

inline void stubVoid2(void *, void *)
{}

inline int stubCctpSlow(void *, void *)
{
    g_st.cctp_slow.fetch_add(1, std::memory_order_relaxed);
    return g_st.cctp_slow_ret;
}

inline int stubNsctpSlow(void *, void *, void *)
{
    g_st.nsctp_slow.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

inline int stubNsctpClsSlow(void *, void *, void *)
{
    g_st.nsctp_cls_slow.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

inline int stubPctpSlow(void *, void *)
{
    g_st.pctp_slow.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

inline void *stubLucSlow(const char *name)
{
    g_st.luc_slow.fetch_add(1, std::memory_order_relaxed);
    if (g_st.luc_slow_hook)
        return g_st.luc_slow_hook(name);
    return reinterpret_cast<void *>(0x10C510Full);
}

inline void *stubGpcSlow(const char *)
{
    g_st.gpc_slow.fetch_add(1, std::memory_order_relaxed);
    return g_st.gpc_slow_ret;
}

inline void *stubGcnctSlow(const char *)
{
    g_st.gcnct_slow.fetch_add(1, std::memory_order_relaxed);
    return g_st.gcnct_slow_ret;
}

inline void stubUnlockSlow(uint32_t *, uint32_t, uint32_t)
{
    g_st.unlock_slow.fetch_add(1, std::memory_order_relaxed);
}

struct ObjcRuntimeFixture : SpliceBundleFixture {
    LoadedUnit u;
    uint32_t *runtime_lock = nullptr;
    uint8_t *disable_proto_fixup = nullptr;
    uint32_t *disable_preopt_cats = nullptr;
    uint32_t *disable_preopt = nullptr;
    uint8_t *preopt_enabled = nullptr;
    void **preopt_header_rw = nullptr;
    void **realized_classes = nullptr;
    void **dyld_apis = nullptr;

    void SetUp() override
    {
        openBundleFile(kBundlePath);
        g_st.cctp_slow = 0;
        g_st.nsctp_slow = 0;
        g_st.nsctp_cls_slow = 0;
        g_st.pctp_slow = 0;
        g_st.luc_slow = 0;
        g_st.gpc_slow = 0;
        g_st.gcnct_slow = 0;
        g_st.unlock_slow = 0;
        g_st.cctp_slow_ret = 1;
        g_st.luc_slow_hook = nullptr;

        ASSERT_TRUE(u.reserve(b, "objc_runtime"));
        uint64_t *sel_init = u.allocNear<uint64_t>();
        uint64_t *sel_new = u.allocNear<uint64_t>();
        uint64_t *tagged_classes = u.allocNear<uint64_t>(8);
        uint64_t *tagged_ext_sentinel = u.allocNear<uint64_t>();
        uint64_t *tagged_ext_classes = u.allocNear<uint64_t>(256);
        runtime_lock = u.allocNear<uint32_t>();
        disable_proto_fixup = u.allocNear<uint8_t>();
        disable_preopt_cats = u.allocNear<uint32_t>();
        disable_preopt = u.allocNear<uint32_t>();
        preopt_enabled = u.allocNear<uint8_t>();
        preopt_header_rw = u.allocNear<void *>();
        realized_classes = u.allocNear<void *>();
        dyld_apis = u.allocNear<void *>();

        ASSERT_TRUE(u.load(b, "objc_runtime",
                           {
                               {"_malloc_type_calloc+0", {reinterpret_cast<const void *>(stubCalloc), true}},
                               {"0x180441574", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"0x1804068a4", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"_objc_alloc_init+4", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"_objc_opt_new+4", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"0x18040f870", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"_objc_autoreleaseReturnValue+4", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"0x180406a18", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"0x180406af0", {reinterpret_cast<const void *>(stubVoid1), true}},
                               {"0x180406b3c", {reinterpret_cast<const void *>(stubVoid1), true}},
                               {"0x180406b80", {reinterpret_cast<const void *>(stubVoid1), true}},
                               {"0x180407480", {reinterpret_cast<const void *>(stubVoid2), true}},
                               {"_objc_retain+0", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"_objc_autorelease+0", {reinterpret_cast<const void *>(stubNoop1), true}},
                               {"_objc_msgSend+0", {reinterpret_cast<const void *>(stubMsgSend), true}},
                               {"0x1e01732b8", {sel_init, false}},
                               {"0x1e0173248", {sel_new, false}},
                               {"0x1edd52fc8", {tagged_classes, false}},
                               {"0x1edd526b8", {tagged_ext_sentinel, false}},
                               {"0x1edd527c8", {tagged_ext_classes, false}},
                               {"_class_conformsToProtocol+4", {reinterpret_cast<const void *>(stubCctpSlow), true}},
                               {"0x18040b5b4", {reinterpret_cast<const void *>(stubNsctpSlow), true}},
                               {"0x180410dac", {reinterpret_cast<const void *>(stubNsctpClsSlow), true}},
                               {"_protocol_conformsToProtocol+4", {reinterpret_cast<const void *>(stubPctpSlow), true}},
                               {"0x18040e05c", {reinterpret_cast<const void *>(stubLucSlow), true}},
                               {"0x18040e370", {reinterpret_cast<const void *>(stubGpcSlow), true}},
                               {"0x18040e4a0", {reinterpret_cast<const void *>(stubGcnctSlow), true}},
                               {"0x1edd53ac0", {runtime_lock, false}},
                               {"0x1eaf705a4", {disable_proto_fixup, false}},
                               {"0x1eaf708fc", {disable_preopt_cats, false}},
                               {"0x1eaf708e0", {disable_preopt, false}},
                               {"0x1edd53ede", {preopt_enabled, false}},
                               {"0x1edd54488", {preopt_header_rw, false}},
                               {"0x1edd54490", {realized_classes, false}},
                               {"0x1ed9e8030", {dyld_apis, false}},
                               {"0x18c81e0fc", {reinterpret_cast<const void *>(stubUnlockSlow), true}},
                           }));
    }
};

}  // namespace switch_objc_test

#endif
