#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/malloc_objc/malloc_objc_24B119.a64xsplice";
constexpr const char *kLibMsgSend0 = "/usr/lib/objc/libobjcMsgSend.dylib";

struct ObjcBundleFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

TEST_F(ObjcBundleFixture, AllCodeAndInplaceWordsAreStrictArmv80)
{
    EXPECT_EQ(b.nunits, 3u);
    EXPECT_EQ(b.nentries, 36u);
    EXPECT_EQ(b.ninplace, 608u);
    EXPECT_EQ(verifyStrictArmv80(b), "");

    uint32_t msgsend_sites = 0;
    for (uint32_t i = 0; i < b.ninplace; i++) {
        if (strstr(a64x_splice_str(&b, b.inplace[i].dylib_off), "libobjcMsgSend") != nullptr)
            msgsend_sites++;
    }
    EXPECT_EQ(msgsend_sites, 35u * 17u);
}

extern "C" uint64_t fakeImpAdd(void *self, uintptr_t sel, uint64_t arg)
{
    return reinterpret_cast<uintptr_t>(self) ^ sel ^ (arg + 0x100u);
}

extern "C" uint64_t fakeImpAlt(void *self, uintptr_t sel, uint64_t arg)
{
    (void)self;
    (void)sel;
    return arg * 7u + 3u;
}

TEST_F(ObjcBundleFixture, PatchedObjcMsgSendDynamicCachePaths)
{
    const a64x_splice_inplace *p_pro = findInplace(b, kLibMsgSend0, "_objc_msgSend", 0, 0x0c);
    const a64x_splice_inplace *p_loop = findInplace(b, kLibMsgSend0, "_objc_msgSend", 0, 0x30);
    ASSERT_NE(p_pro, nullptr);
    ASSERT_NE(p_loop, nullptr);

    // Reconstruct copy 0 _objc_msgSend [+0x000 .. +0x4b0) with our real bundle patches applied.
    std::vector<uint32_t> code(0x4c0 / 4, 0xD503201Fu);
    code[0x00 / 4] = 0xF100001Fu;  // cmp x0, #0
    code[0x04 / 4] = 0x5400068Du;  // b.le +0xd4 (nil/tagged)
    code[0x08 / 4] = 0xF940000Eu;  // ldr x14, [x0]
    auto w_pro = inplacePatchWords(b, p_pro);
    for (size_t i = 0; i < w_pro.size(); i++)
        code[0x0C / 4 + i] = w_pro[i];
    code[0x20 / 4] = 0xF9400A0Bu;  // ldr x11, [x16, #0x10]
    code[0x24 / 4] = 0x3700030Bu;  // tbnz w11, #0, +0x84
    code[0x28 / 4] = 0x9240BD6Au;  // and x10, x11, #0xffffffffffff
    code[0x2C / 4] = 0xD370FD6Bu;  // lsr x11, x11, #48
    auto w_loop = inplacePatchWords(b, p_loop);
    for (size_t i = 0; i < w_loop.size(); i++)
        code[0x30 / 4 + i] = w_loop[i];
    code[0x80 / 4] = 0x14000108u;  // b +0x4a0 (restartable recovery)

    // +0xd4: nil/tagged mock -> return 0x1111
    code[0xD4 / 4] = 0xD2822220u;  // mov x0, #0x1111
    code[0xD8 / 4] = 0xD65F03C0u;  // ret
    // +0x4a0: uncached miss mock -> return 0xDEAD
    code[0x4A0 / 4] = 0xD29BD5A0u;  // mov x0, #0xDEAD
    code[0x4A4 / 4] = 0xD65F03C0u;  // ret

    JitSnippet jit;
    ASSERT_TRUE(jit.emit(code));
    auto msgSend = jit.fn<uint64_t (*)(void *, uintptr_t, uint64_t)>();

    struct Bucket {
        uint64_t imp;
        uint64_t sel;
    };

    struct FakeClass {
        uint64_t isa;
        uint64_t superclass;
        uint64_t buckets_and_mask;
    };

    struct FakeObj {
        uint64_t isa;
    };

    // 4-bucket table (mask = 3). Slot index is (sel ^ (sel >> 7)) & 3.
    Bucket buckets[4] = {};
    const uint64_t mask = 3u;
    const uintptr_t sel_direct = 0x1002u;  // hash & 3 = 2
    const uintptr_t sel_wrap = 0x1000u;    // hash & 3 = 0 -> collides at 0, wraps to 3!
    const uintptr_t sel_miss = 0x1001u;    // hash & 3 = 1 -> hits sel==0 sentinel at 1

    buckets[2] = {reinterpret_cast<uint64_t>(fakeImpAdd), sel_direct};
    buckets[0] = {reinterpret_cast<uint64_t>(fakeImpAdd), 0x9999u};  // non-matching occupant at 0
    buckets[3] = {reinterpret_cast<uint64_t>(fakeImpAlt), sel_wrap};
    buckets[1] = {0u, 0u};

    FakeClass cls{};
    cls.buckets_and_mask = (mask << 48) | (reinterpret_cast<uint64_t>(buckets) & 0xFFFFFFFFFFFFull);
    FakeObj obj{reinterpret_cast<uint64_t>(&cls) | 1ull};

    EXPECT_EQ(msgSend(nullptr, sel_direct, 5), 0x1111u);
    EXPECT_EQ(msgSend(reinterpret_cast<void *>(0x8000000000000005ull), sel_direct, 5), 0x1111u);
    EXPECT_EQ(msgSend(&obj, sel_direct, 42), fakeImpAdd(&obj, sel_direct, 42));
    EXPECT_EQ(msgSend(&obj, sel_wrap, 11), fakeImpAlt(&obj, sel_wrap, 11));
    EXPECT_EQ(msgSend(&obj, sel_miss, 7), 0xDEADu);
}

struct ObjcRuntimeMocks {
    int calloc_calls = 0;
    int bad_alloc_calls = 0;
    int msg_send_calls = 0;
    int rawz_slow = 0;
    int ai_slow = 0;
    int on_slow = 0;
    int oc_slow = 0;
    int arv_slow = 0;
    int retain_calls = 0;
    int autorelease_calls = 0;
    int move_tls_calls = 0;
    int retf_slow = 0;
    int relf_slow = 0;
    int relf_underflow = 0;
    int relf_dealloc = 0;
    int cctp_slow = 0;
    int pctp_slow = 0;
    int nsctp_slow = 0;
    int nsctp_cls_slow = 0;
    int luc_slow = 0;
    int gpc_slow = 0;
    int gcnct_slow = 0;
    int unlock_slow = 0;
    bool fail_calloc = false;
    void *last_obj = nullptr;
    uint64_t last_sel = 0;
    uint64_t alloc_buf[8] = {};
};

ObjcRuntimeMocks g_objc;

extern "C" {
void *mockCalloc(size_t n, size_t sz, uint64_t type_id)
{
    (void)n;
    (void)sz;
    (void)type_id;
    g_objc.calloc_calls++;
    if (g_objc.fail_calloc)
        return nullptr;
    memset(g_objc.alloc_buf, 0, sizeof(g_objc.alloc_buf));
    return g_objc.alloc_buf;
}

void *mockBadAlloc(void *cls)
{
    g_objc.bad_alloc_calls++;
    g_objc.last_obj = cls;
    return reinterpret_cast<void *>(0xBAD0A110Cull);
}

void *mockObjcMsgSend(void *obj, uint64_t sel)
{
    g_objc.msg_send_calls++;
    g_objc.last_obj = obj;
    g_objc.last_sel = sel;
    return obj;
}

void *mockRawzSlow(void *cls)
{
    g_objc.rawz_slow++;
    return cls;
}

void *mockAiSlow(void *cls)
{
    g_objc.ai_slow++;
    return cls;
}

void *mockOnSlow(void *cls)
{
    g_objc.on_slow++;
    return cls;
}

void *mockOcSlow(void *obj)
{
    g_objc.oc_slow++;
    return obj;
}

void *mockArvSlow(void *obj)
{
    g_objc.arv_slow++;
    return obj;
}

void *mockObjcRetain(void *obj)
{
    g_objc.retain_calls++;
    g_objc.last_obj = obj;
    return obj;
}

void *mockObjcAutorelease(void *obj)
{
    g_objc.autorelease_calls++;
    g_objc.last_obj = obj;
    return obj;
}

void mockMoveTls(void *obj, void *ret_addr)
{
    (void)ret_addr;
    g_objc.move_tls_calls++;
    g_objc.last_obj = obj;
}

void *mockRetfSlow(void *obj)
{
    g_objc.retf_slow++;
    return obj;
}

void mockRelfSlow(void *obj)
{
    g_objc.relf_slow++;
    g_objc.last_obj = obj;
}

void mockRelfUnderflow(void *obj)
{
    g_objc.relf_underflow++;
    g_objc.last_obj = obj;
}

void mockRelfDealloc(void *obj)
{
    g_objc.relf_dealloc++;
    g_objc.last_obj = obj;
}

int mockCctpSlow(void *cls, void *proto)
{
    (void)cls;
    (void)proto;
    g_objc.cctp_slow++;
    return 1;
}

int mockPctpSlow(void *p1, void *p2)
{
    (void)p1;
    (void)p2;
    g_objc.pctp_slow++;
    return 1;
}

int mockNsctpSlow(void *self, void *sel, void *proto)
{
    (void)self;
    (void)sel;
    (void)proto;
    g_objc.nsctp_slow++;
    return 1;
}

int mockNsctpClsSlow(void *cls, void *sel, void *proto)
{
    (void)cls;
    (void)sel;
    (void)proto;
    g_objc.nsctp_cls_slow++;
    return 1;
}

void *mockLucSlow(const char *name)
{
    (void)name;
    g_objc.luc_slow++;
    return nullptr;
}

void *mockGpcSlow(const char *name)
{
    (void)name;
    g_objc.gpc_slow++;
    return nullptr;
}

void *mockGcnctSlow(const char *name)
{
    (void)name;
    g_objc.gcnct_slow++;
    return nullptr;
}

void mockUnlockSlow(uint32_t *lock, uint32_t tid, uint32_t oldVal)
{
    (void)lock;
    (void)tid;
    (void)oldVal;
    g_objc.unlock_slow++;
}
}  // extern "C"

struct alignas(16) FakeObjcClass {
    uint64_t isa;
    uint64_t superclass;
    uint64_t cache_buckets;
    uint32_t cache_mask_and_flags;
    uint16_t pad_1c;
    uint16_t fast_flags;  // +0x1e
    uint64_t bits;        // +0x20
};

TEST_F(ObjcBundleFixture, ObjcRuntimeFastPathsAndRetainReleaseStress)
{
    g_objc = {};
    LoadedUnit u;
    ASSERT_TRUE(u.reserve(b, "objc_runtime"));

    uint64_t *sel_init = u.allocNear<uint64_t>();
    uint64_t *sel_new = u.allocNear<uint64_t>();
    uint64_t *tagged_classes = u.allocNear<uint64_t>(8);
    uint64_t *tagged_ext_sentinel = u.allocNear<uint64_t>();
    uint64_t *tagged_ext_classes = u.allocNear<uint64_t>(256);
    uint32_t *runtime_lock = u.allocNear<uint32_t>();
    uint8_t *disable_proto_fixup = u.allocNear<uint8_t>();
    uint32_t *disable_preopt_cats = u.allocNear<uint32_t>();
    uint32_t *disable_preopt = u.allocNear<uint32_t>();
    uint8_t *preopt_enabled = u.allocNear<uint8_t>();
    void **preopt_header_rw = u.allocNear<void *>();
    void **realized_classes = u.allocNear<void *>();
    void **dyld_apis = u.allocNear<void *>();
    *runtime_lock = 0;
    *disable_proto_fixup = 0;
    *disable_preopt_cats = 0;
    *disable_preopt = 0;
    *preopt_enabled = 0;
    *preopt_header_rw = nullptr;
    *realized_classes = nullptr;
    *dyld_apis = nullptr;
    *sel_init = 0x5E110170ull;
    *sel_new = 0x5E10E000ull;

    FakeObjcClass *tagged_cls = u.allocNear<FakeObjcClass>();
    tagged_cls->fast_flags = 0x8000u;  // bit 15 (default class), bit 2 = 0 (not metaclass)
    FakeObjcClass *ext_cls = u.allocNear<FakeObjcClass>();
    ext_cls->fast_flags = 0x8000u;
    tagged_classes[3] = reinterpret_cast<uint64_t>(tagged_cls);
    tagged_classes[7] = reinterpret_cast<uint64_t>(tagged_ext_sentinel);
    tagged_ext_classes[0x2A] = reinterpret_cast<uint64_t>(ext_cls);

    ASSERT_TRUE(u.load(b, "objc_runtime",
                       {
                           {"_malloc_type_calloc+0", {reinterpret_cast<const void *>(mockCalloc), true}},
                           {"0x180441574", {reinterpret_cast<const void *>(mockBadAlloc), true}},
                           {"0x1804068a4", {reinterpret_cast<const void *>(mockRawzSlow), true}},
                           {"_objc_alloc_init+4", {reinterpret_cast<const void *>(mockAiSlow), true}},
                           {"_objc_opt_new+4", {reinterpret_cast<const void *>(mockOnSlow), true}},
                           {"0x18040f870", {reinterpret_cast<const void *>(mockOcSlow), true}},
                           {"_objc_autoreleaseReturnValue+4", {reinterpret_cast<const void *>(mockArvSlow), true}},
                           {"0x180406a18", {reinterpret_cast<const void *>(mockRetfSlow), true}},
                           {"0x180406af0", {reinterpret_cast<const void *>(mockRelfSlow), true}},
                           {"0x180406b3c", {reinterpret_cast<const void *>(mockRelfUnderflow), true}},
                           {"0x180406b80", {reinterpret_cast<const void *>(mockRelfDealloc), true}},
                           {"0x180407480", {reinterpret_cast<const void *>(mockMoveTls), true}},
                           {"_objc_retain+0", {reinterpret_cast<const void *>(mockObjcRetain), true}},
                           {"_objc_autorelease+0", {reinterpret_cast<const void *>(mockObjcAutorelease), true}},
                           {"_objc_msgSend+0", {reinterpret_cast<const void *>(mockObjcMsgSend), true}},
                           {"0x1e01732b8", {sel_init, false}},
                           {"0x1e0173248", {sel_new, false}},
                           {"0x1edd52fc8", {tagged_classes, false}},
                           {"0x1edd526b8", {tagged_ext_sentinel, false}},
                           {"0x1edd527c8", {tagged_ext_classes, false}},
                           {"_class_conformsToProtocol+4", {reinterpret_cast<const void *>(mockCctpSlow), true}},
                           {"0x18040b5b4", {reinterpret_cast<const void *>(mockNsctpSlow), true}},
                           {"0x180410dac", {reinterpret_cast<const void *>(mockNsctpClsSlow), true}},
                           {"_protocol_conformsToProtocol+4", {reinterpret_cast<const void *>(mockPctpSlow), true}},
                           {"0x18040e05c", {reinterpret_cast<const void *>(mockLucSlow), true}},
                           {"0x18040e370", {reinterpret_cast<const void *>(mockGpcSlow), true}},
                           {"0x18040e4a0", {reinterpret_cast<const void *>(mockGcnctSlow), true}},
                           {"0x1edd53ac0", {runtime_lock, false}},
                           {"0x1eaf705a4", {disable_proto_fixup, false}},
                           {"0x1eaf708fc", {disable_preopt_cats, false}},
                           {"0x1eaf708e0", {disable_preopt, false}},
                           {"0x1edd53ede", {preopt_enabled, false}},
                           {"0x1edd54488", {preopt_header_rw, false}},
                           {"0x1edd54490", {realized_classes, false}},
                           {"0x1ed9e8030", {dyld_apis, false}},
                           {"0x18c81e0fc", {reinterpret_cast<const void *>(mockUnlockSlow), true}},
                       }));

    auto f_rawz = u.entryVa<void *(*)(void *)>(0x1804068a0);
    auto f_ai = u.entry<void *(*)(void *)>("_objc_alloc_init");
    auto f_on = u.entry<void *(*)(void *)>("_objc_opt_new");
    auto f_oc = u.entry<void *(*)(void *)>("_objc_opt_class");
    auto f_retf = u.entryVa<void *(*)(void *)>(0x180406a14);
    auto f_relf = u.entryVa<void (*)(void *)>(0x180406aec);
    ASSERT_NE(f_rawz, nullptr);
    ASSERT_NE(f_ai, nullptr);
    ASSERT_NE(f_on, nullptr);
    ASSERT_NE(f_oc, nullptr);
    ASSERT_NE(f_retf, nullptr);
    ASSERT_NE(f_relf, nullptr);

    FakeObjcClass meta{};
    meta.fast_flags = 0xC000u;  // bit 15 (default new) | bit 14 (default allocWithZone)
    FakeObjcClass cls{};
    cls.isa = reinterpret_cast<uint64_t>(&meta);
    cls.fast_flags = 0x8020u;               // size = 0x20, bit 15 = default class, bit 13 = 0 (nonpointer isa)
    cls.bits = (1ull << 63) | (1ull << 2);  // FAST_IS_SWIFT_OR_DEFAULT_ALLOC + default RR

    // _objc_rootAllocWithZone fast path
    void *obj = f_rawz(&cls);
    EXPECT_EQ(obj, static_cast<void *>(g_objc.alloc_buf));
    EXPECT_EQ(g_objc.calloc_calls, 1);
    const uint64_t expected_isa = reinterpret_cast<uint64_t>(&cls) | 1ull | (1ull << 56);
    EXPECT_EQ(g_objc.alloc_buf[0], expected_isa);

    // OOM -> callBadAllocHandler
    g_objc.fail_calloc = true;
    EXPECT_EQ(f_rawz(&cls), reinterpret_cast<void *>(0xBAD0A110Cull));
    EXPECT_EQ(g_objc.bad_alloc_calls, 1);
    g_objc.fail_calloc = false;

    // _objc_alloc_init & _objc_opt_new
    EXPECT_EQ(f_ai(nullptr), nullptr);
    EXPECT_EQ(f_on(nullptr), nullptr);
    EXPECT_EQ(f_ai(&cls), static_cast<void *>(g_objc.alloc_buf));
    EXPECT_EQ(g_objc.last_sel, *sel_init);
    EXPECT_EQ(f_on(&cls), static_cast<void *>(g_objc.alloc_buf));
    EXPECT_EQ(g_objc.last_sel, *sel_init);

    // Custom +new (bit 15 clear on metaclass) -> objc_msgSend(cls, sel_new)
    meta.fast_flags = 0x4000u;
    EXPECT_EQ(f_on(&cls), &cls);
    EXPECT_EQ(g_objc.last_sel, *sel_new);

    // _objc_opt_class: nil, regular object, tagged pointer, extended tagged pointer, custom class
    EXPECT_EQ(f_oc(nullptr), nullptr);
    EXPECT_EQ(f_oc(obj), &cls);
    EXPECT_EQ(f_oc(reinterpret_cast<void *>(0x8000000000000003ull)), tagged_cls);
    EXPECT_EQ(f_oc(reinterpret_cast<void *>(0x8000000000000007ull | (0x2Aull << 55))), ext_cls);
    cls.fast_flags &= ~0x8000u;
    EXPECT_EQ(f_oc(obj), obj);
    EXPECT_EQ(g_objc.oc_slow, 1);

    // _objc_retain_full / _objc_release_full: single-threaded + dealloc + 4-thread LL/SC contention
    uint64_t shared_obj =
        expected_isa;  // rc = 2 (bits 55..63 = 2 -> actually bit 56 = 1 means extra_rc=2? bit55=has_sidetable, bit56..=extra_rc!)
    // Start with extra_rc = 1 (bit 56 = 1), retain -> 2, release -> 1, release -> 0 (dealloc)
    EXPECT_EQ(f_retf(&shared_obj), &shared_obj);
    EXPECT_EQ(shared_obj, expected_isa + (1ull << 56));
    f_relf(&shared_obj);
    EXPECT_EQ(shared_obj, expected_isa);
    EXPECT_EQ(g_objc.relf_dealloc, 0);
    f_relf(&shared_obj);
    EXPECT_EQ(g_objc.relf_dealloc, 1);

    // Multi-threaded LL/SC retain/release stress: start with extra_rc = 10, 4 threads x 20k retain+release pairs
    shared_obj = reinterpret_cast<uint64_t>(&cls) | 1ull | (10ull << 56);
    g_objc.relf_dealloc = 0;
    g_objc.retf_slow = 0;
    g_objc.relf_slow = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 20000; i++) {
                f_retf(&shared_obj);
                f_relf(&shared_obj);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(shared_obj, reinterpret_cast<uint64_t>(&cls) | 1ull | (10ull << 56));
    EXPECT_EQ(g_objc.relf_dealloc, 0);
    EXPECT_EQ(g_objc.retf_slow, 0);
    EXPECT_EQ(g_objc.relf_slow, 0);

    auto f_cctp = u.entry<int (*)(void *, void *)>("_class_conformsToProtocol");
    auto f_pctp = u.entry<int (*)(void *, void *)>("_protocol_conformsToProtocol");
    ASSERT_NE(f_cctp, nullptr);
    ASSERT_NE(f_pctp, nullptr);

    struct FakeProtocol {
        uint64_t isa;
        const char *name;
        void *protocols;  // +16
        uint64_t pad[5];
        uint32_t size;
        uint32_t flags;  // +68
    };

    static_assert(offsetof(FakeProtocol, protocols) == 16);
    static_assert(offsetof(FakeProtocol, flags) == 68);

    struct FakeProtoList {
        uint64_t count;
        FakeProtocol *list[4];
    };

    struct FakeProtoArray {
        uint32_t count;
        uint32_t pad;
        FakeProtoList *lists[4];
    };

    struct FakeClassRo {
        uint64_t pad[5];
        void *baseProtocols;  // +40
    };

    static_assert(offsetof(FakeClassRo, baseProtocols) == 40);

    struct FakeClassRw {
        uint64_t flags;
        uint64_t ro_or_ext;  // +8
    };

    struct FakeClassRwe {
        uint64_t pad[3];
        uint64_t protocols;  // +24
    };

    static_assert(offsetof(FakeClassRwe, protocols) == 24);

    constexpr uint32_t kCanonical = 0x20000000u;
    FakeProtocol pRoot{0, "NSObject", nullptr, {}, 0, kCanonical};
    FakeProtoList rootList{1, {&pRoot}};
    FakeProtocol pMid{0, "UIFocusEnvironment", &rootList, {}, 0, kCanonical};
    FakeProtoList midList{1, {&pMid}};
    FakeProtocol pLeaf{0, "UIFocusItem", &midList, {}, 0, kCanonical};
    FakeProtocol pOther{0, "NSCopying", nullptr, {}, 0, kCanonical};
    FakeProtocol pNonCanon{0, "DynamicProto", nullptr, {}, 0, 0};

    // _protocol_conformsToProtocol fast paths
    EXPECT_EQ(f_pctp(nullptr, &pRoot), 0);
    EXPECT_EQ(f_pctp(&pRoot, nullptr), 0);
    EXPECT_EQ(f_pctp(&pRoot, &pRoot), 1);
    EXPECT_EQ(f_pctp(&pLeaf, &pMid), 1);
    EXPECT_EQ(f_pctp(&pLeaf, &pRoot), 1);
    EXPECT_EQ(f_pctp(&pLeaf, &pOther), 0);
    EXPECT_EQ(g_objc.pctp_slow, 0);
    EXPECT_EQ(f_pctp(&pLeaf, &pNonCanon), 1);
    EXPECT_EQ(g_objc.pctp_slow, 1);

    // Lock-free immutable ro paths
    FakeClassRo roEmpty{};
    FakeClassRw rwEmpty{0, reinterpret_cast<uint64_t>(&roEmpty)};
    FakeObjcClass clsRo{};
    clsRo.isa = reinterpret_cast<uint64_t>(&meta);
    clsRo.bits = (1ull << 63) | reinterpret_cast<uint64_t>(&rwEmpty);
    EXPECT_EQ(f_cctp(&clsRo, &pRoot), 0);
    EXPECT_EQ(g_objc.cctp_slow, 0);

    FakeProtoList clsList{1, {&pLeaf}};
    FakeClassRo roPopulated{};
    roPopulated.baseProtocols = &clsList;
    FakeClassRw rwPopulated{0, reinterpret_cast<uint64_t>(&roPopulated)};
    clsRo.bits = (1ull << 63) | reinterpret_cast<uint64_t>(&rwPopulated);
    EXPECT_EQ(f_cctp(&clsRo, &pLeaf), 1);
    EXPECT_EQ(f_cctp(&clsRo, &pMid), 1);
    EXPECT_EQ(f_cctp(&clsRo, &pRoot), 1);
    EXPECT_EQ(f_cctp(&clsRo, &pOther), 0);
    EXPECT_EQ(g_objc.cctp_slow, 0);

    // class_rw_ext_t paths (single list, multi-list array_t, empty, contended lock)
    FakeClassRwe rwe{};
    FakeClassRw rwExt{0, reinterpret_cast<uint64_t>(&rwe) | 1ull};
    FakeObjcClass clsRwe{};
    clsRwe.isa = reinterpret_cast<uint64_t>(&meta);
    clsRwe.bits = (1ull << 63) | reinterpret_cast<uint64_t>(&rwExt);

    rwe.protocols = 0;
    EXPECT_EQ(f_cctp(&clsRwe, &pRoot), 0);
    EXPECT_EQ(*runtime_lock, 0u);

    rwe.protocols = reinterpret_cast<uint64_t>(&clsList);
    EXPECT_EQ(f_cctp(&clsRwe, &pRoot), 1);
    EXPECT_EQ(f_cctp(&clsRwe, &pOther), 0);
    EXPECT_EQ(*runtime_lock, 0u);

    FakeProtoList extraList{1, {&pOther}};
    FakeProtoArray arr{2, 0, {&clsList, &extraList}};
    rwe.protocols = reinterpret_cast<uint64_t>(&arr) | 1ull;
    EXPECT_EQ(f_cctp(&clsRwe, &pRoot), 1);
    EXPECT_EQ(f_cctp(&clsRwe, &pOther), 1);
    EXPECT_EQ(f_cctp(&clsRwe, &pMid), 1);
    EXPECT_EQ(*runtime_lock, 0u);
    EXPECT_EQ(g_objc.cctp_slow, 0);

    // Contended runtimeLock -> falls back cleanly
    *runtime_lock = 0x1234u;
    EXPECT_EQ(f_cctp(&clsRwe, &pRoot), 1);
    EXPECT_EQ(g_objc.cctp_slow, 1);
    *runtime_lock = 0;

    // Non-canonical target, disable flag, unrealized class -> fall back cleanly
    EXPECT_EQ(f_cctp(&clsRo, &pNonCanon), 1);
    EXPECT_EQ(g_objc.cctp_slow, 2);
    *disable_proto_fixup = 1;
    EXPECT_EQ(f_cctp(&clsRo, &pRoot), 1);
    EXPECT_EQ(g_objc.cctp_slow, 3);
    *disable_proto_fixup = 0;
    clsRo.bits &= ~(1ull << 63);
    EXPECT_EQ(f_cctp(&clsRo, &pRoot), 1);
    EXPECT_EQ(g_objc.cctp_slow, 4);
}

}  // namespace
