#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kUnitPath = "translate/arm64e/native/swift/swift.a64xsplice";

struct alignas(16) FakeClassMeta {
    uint64_t kind;
    uint64_t superclass;
    uint8_t pad[0x10];
    uint8_t flags20;
    uint8_t pad2[7];
    uint8_t flags28;
    uint8_t pad3[7];
};

static_assert(offsetof(FakeClassMeta, flags20) == 0x20);
static_assert(offsetof(FakeClassMeta, flags28) == 0x28);

struct alignas(16) FakeHeapObject {
    void *metadata;
    uint64_t refCounts;
};

struct alignas(16) FakeSideTable {
    void *object;
    uint64_t pad;
    uint64_t bits;
    uint32_t weakBits;
    uint32_t pad2;
};

static_assert(offsetof(FakeSideTable, bits) == 0x10);

constexpr uint64_t kStrongOne = 1ull << 33;
constexpr uint64_t kIsDeiniting = 1ull << 32;
constexpr uint64_t kInitRefCounts = 3ull;
constexpr uint64_t kImmortalRefCounts = 0x80000004FFFFFFFFull;

struct MockState {
    std::atomic<int> inc_slow{0};
    std::atomic<int> dec_slow{0};
    std::atomic<int> objc_retain{0};
    std::atomic<int> objc_release{0};
    std::atomic<int> objc_uniq{0};
    std::atomic<int> try_retain_slow{0};
    std::atomic<int> unowned_retain_slow{0};
    std::atomic<int> unowned_release_slow{0};
    std::atomic<int> unowned_retain_strong_slow{0};
    std::atomic<int> alloc_hooked{0};
    std::atomic<int> swizzle_retain{0};
    std::atomic<int> swizzle_release{0};
    std::atomic<int> swizzle_retain_n{0};
    std::atomic<int> swizzle_release_n{0};
    std::atomic<int> swizzle_try_retain{0};
    std::atomic<int> alloc_oom{0};
    void *last_x0 = nullptr;
    uint64_t last_x1 = 0;
    uint32_t last_w2 = 0;
    uint64_t last_type_id = 0;
    bool fail_malloc = false;
    bool objc_uniq_ret = true;
};

MockState g_mock;

void resetMock()
{
    g_mock.inc_slow = 0;
    g_mock.dec_slow = 0;
    g_mock.objc_retain = 0;
    g_mock.objc_release = 0;
    g_mock.objc_uniq = 0;
    g_mock.try_retain_slow = 0;
    g_mock.unowned_retain_slow = 0;
    g_mock.unowned_release_slow = 0;
    g_mock.unowned_retain_strong_slow = 0;
    g_mock.alloc_hooked = 0;
    g_mock.swizzle_retain = 0;
    g_mock.swizzle_release = 0;
    g_mock.swizzle_retain_n = 0;
    g_mock.swizzle_release_n = 0;
    g_mock.swizzle_try_retain = 0;
    g_mock.alloc_oom = 0;
    g_mock.last_x0 = nullptr;
    g_mock.last_x1 = 0;
    g_mock.last_w2 = 0;
    g_mock.last_type_id = 0;
    g_mock.fail_malloc = false;
    g_mock.objc_uniq_ret = true;
}

extern "C" void *mockIncSlow(void *rc_ptr, uint64_t old_bits, uint32_t n)
{
    g_mock.inc_slow++;
    g_mock.last_x0 = rc_ptr;
    g_mock.last_x1 = old_bits;
    g_mock.last_w2 = n;
    return static_cast<uint8_t *>(rc_ptr) - 8;
}

extern "C" void mockDecSlow(void *rc_ptr, uint64_t old_bits, uint32_t n)
{
    g_mock.dec_slow++;
    g_mock.last_x0 = rc_ptr;
    g_mock.last_x1 = old_bits;
    g_mock.last_w2 = n;
}

extern "C" void *mockObjcRetain(void *obj)
{
    g_mock.objc_retain++;
    g_mock.last_x0 = obj;
    return obj;
}

extern "C" void mockObjcRelease(void *obj)
{
    g_mock.objc_release++;
    g_mock.last_x0 = obj;
}

extern "C" bool mockObjcUniq(void *obj)
{
    g_mock.objc_uniq++;
    g_mock.last_x0 = obj;
    return g_mock.objc_uniq_ret;
}

extern "C" void *mockTryRetainSlow(void *obj)
{
    g_mock.try_retain_slow++;
    g_mock.last_x0 = obj;
    return obj;
}

extern "C" void *mockUnownedRetainSlow(void *obj)
{
    g_mock.unowned_retain_slow++;
    g_mock.last_x0 = obj;
    return obj;
}

extern "C" void mockUnownedReleaseSlow(void *obj)
{
    g_mock.unowned_release_slow++;
    g_mock.last_x0 = obj;
}

extern "C" void *mockUnownedRetainStrongSlow(void *obj)
{
    g_mock.unowned_retain_strong_slow++;
    g_mock.last_x0 = obj;
    return obj;
}

extern "C" void *mockAllocHooked(void *meta, size_t sz, size_t align)
{
    g_mock.alloc_hooked++;
    g_mock.last_x0 = meta;
    g_mock.last_x1 = sz;
    g_mock.last_w2 = static_cast<uint32_t>(align);
    return reinterpret_cast<void *>(0xDEADBEE0ull);
}

extern "C" void *mockMallocType(size_t sz, uint64_t type_id)
{
    g_mock.last_type_id = type_id;
    if (g_mock.fail_malloc)
        return nullptr;
    return malloc(sz);
}

extern "C" int mockPosixMemalignType(void **out, size_t align, size_t sz, uint64_t type_id)
{
    g_mock.last_type_id = type_id;
    if (g_mock.fail_malloc)
        return 12;
    return posix_memalign(out, align, sz);
}

extern "C" void *mockAllocOom(size_t sz, size_t align)
{
    g_mock.alloc_oom++;
    g_mock.last_x1 = sz;
    g_mock.last_w2 = static_cast<uint32_t>(align);
    return nullptr;
}

extern "C" void *mockSwizzleRetain(void *obj)
{
    g_mock.swizzle_retain++;
    return obj;
}

extern "C" void mockSwizzleRelease(void *obj)
{
    g_mock.swizzle_release++;
    g_mock.last_x0 = obj;
}

extern "C" void *mockSwizzleRetainN(void *obj, uint32_t n)
{
    g_mock.swizzle_retain_n++;
    g_mock.last_w2 = n;
    return obj;
}

extern "C" void mockSwizzleReleaseN(void *obj, uint32_t n)
{
    (void)obj;
    g_mock.swizzle_release_n++;
    g_mock.last_w2 = n;
}

extern "C" void *mockSwizzleTryRetain(void *obj)
{
    g_mock.swizzle_try_retain++;
    return obj;
}

struct MockGlobals {
    uint8_t swizzle_flag;
    uint8_t pad[7];
    void *retain_adapter;
    void *retain_n_hook;
    void *release_n_hook;
    void *try_retain_hook;
    void *alloc_hook;
    uint64_t alloc_default_sentinel;
};

struct SwiftFixture : SpliceBundleFixture {
    LoadedUnit u;
    MockGlobals *g = nullptr;

    void SetUp() override
    {
        resetMock();
        openBundleFile(kUnitPath);
        ASSERT_TRUE(u.allocDataArena(4096));
        g = reinterpret_cast<MockGlobals *>(u.data_mem);
        g->swizzle_flag = 0;
        g->retain_adapter = reinterpret_cast<void *>(mockSwizzleRetain);
        g->retain_n_hook = reinterpret_cast<void *>(mockSwizzleRetainN);
        g->release_n_hook = reinterpret_cast<void *>(mockSwizzleReleaseN);
        g->try_retain_hook = reinterpret_cast<void *>(mockSwizzleTryRetain);
        g->alloc_hook = &g->alloc_default_sentinel;

        ASSERT_TRUE(
            u.load(b, "swift",
                   {
                       {"0x1eb01e5e9", &g->swizzle_flag},
                       {"0x1ef0bb7f8", &g->retain_adapter},
                       {"0x1ef0bb770", &g->retain_n_hook},
                       {"0x1ef0bb780", &g->release_n_hook},
                       {"0x1ef0bb768", &g->try_retain_hook},
                       {"0x1ef0bb790", &g->alloc_hook},
                       {"0x181e34ce0", &g->alloc_default_sentinel},
                       {"0x181c8f7c8", reinterpret_cast<const void *>(mockIncSlow)},
                       {"0x181c78848", reinterpret_cast<const void *>(mockDecSlow)},
                       {"0x181e21300", reinterpret_cast<const void *>(mockSwizzleRelease)},
                       {"0x181e00e3c", reinterpret_cast<const void *>(mockAllocOom)},
                       {"_objc_retain+0", reinterpret_cast<const void *>(mockObjcRetain)},
                       {"_objc_release+0", reinterpret_cast<const void *>(mockObjcRelease)},
                       {"_objc_isUniquelyReferenced+0", reinterpret_cast<const void *>(mockObjcUniq)},
                       {"_malloc_type_malloc+0", reinterpret_cast<const void *>(mockMallocType)},
                       {"_malloc_type_posix_memalign+0", reinterpret_cast<const void *>(mockPosixMemalignType)},
                       {"_swift_allocObject+4", reinterpret_cast<const void *>(mockAllocHooked)},
                       {"_swift_tryRetain+24", reinterpret_cast<const void *>(mockTryRetainSlow)},
                       {"_swift_unownedRetain+8", reinterpret_cast<const void *>(mockUnownedRetainSlow)},
                       {"_swift_unownedRelease+4", reinterpret_cast<const void *>(mockUnownedReleaseSlow)},
                       {"_swift_unownedRetainStrong+4", reinterpret_cast<const void *>(mockUnownedRetainStrongSlow)},
                   }));
    }
};

TEST_F(SwiftFixture, PureArmv80AndExpectedCounts)
{
    ASSERT_EQ(b.nunits, 1u);
    EXPECT_EQ(b.nentries, 126u);
    ASSERT_EQ(verifyStrictArmv80(b, false), "");
}

TEST_F(SwiftFixture, RetainReleaseAndPreserveMostContract)
{
    auto fn_ret = u.entry<void *(*)(void *)>("_swift_retain");
    auto fn_rel = u.entry<void (*)(void *)>("_swift_release");
    auto fn_ret_n = u.entry<void *(*)(void *, uint32_t)>("_swift_retain_n");
    auto fn_rel_n = u.entry<void (*)(void *, uint32_t)>("_swift_release_n");
    ASSERT_NE(fn_ret, nullptr);
    ASSERT_NE(fn_rel, nullptr);
    ASSERT_NE(fn_ret_n, nullptr);
    ASSERT_NE(fn_rel_n, nullptr);

    EXPECT_EQ(fn_ret(nullptr), nullptr);
    void *tagged = reinterpret_cast<void *>(0x8000000000001234ull);
    EXPECT_EQ(fn_ret(tagged), tagged);
    fn_rel(nullptr);
    fn_rel(tagged);
    EXPECT_EQ(g_mock.inc_slow, 0);
    EXPECT_EQ(g_mock.dec_slow, 0);

    FakeHeapObject obj{nullptr, kInitRefCounts};
    EXPECT_EQ(fn_ret(&obj), &obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + kStrongOne);
    EXPECT_EQ(fn_ret_n(&obj, 5), &obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + 6 * kStrongOne);
    fn_rel_n(&obj, 4);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + 2 * kStrongOne);
    fn_rel(&obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + kStrongOne);
    fn_rel(&obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts);
    EXPECT_EQ(g_mock.dec_slow, 0);

    fn_rel(&obj);
    EXPECT_EQ(g_mock.dec_slow, 1);
    EXPECT_EQ(g_mock.last_x0, &obj.refCounts);
    EXPECT_EQ(g_mock.last_x1, kInitRefCounts);
    EXPECT_EQ(g_mock.last_w2, 1u);

    obj.refCounts = kInitRefCounts + 2 * kStrongOne;
    fn_rel_n(&obj, 5);
    EXPECT_EQ(g_mock.dec_slow, 2);
    EXPECT_EQ(g_mock.last_x0, &obj.refCounts);
    EXPECT_EQ(g_mock.last_w2, 5u);

    obj.refCounts = (0x3FFFFFFFull << 33) | kInitRefCounts;
    fn_ret(&obj);
    EXPECT_EQ(g_mock.inc_slow, 1);
    EXPECT_EQ(g_mock.last_x0, &obj.refCounts);
    EXPECT_EQ(g_mock.last_w2, 1u);

    obj.refCounts = kImmortalRefCounts;
    EXPECT_EQ(fn_ret(&obj), &obj);
    EXPECT_EQ(fn_ret_n(&obj, 9), &obj);
    fn_rel(&obj);
    fn_rel_n(&obj, 9);
    EXPECT_EQ(obj.refCounts, kImmortalRefCounts);
    EXPECT_EQ(g_mock.inc_slow, 1);
    EXPECT_EQ(g_mock.dec_slow, 2);

    FakeSideTable side{};
    uint64_t side_bits = (reinterpret_cast<uint64_t>(&side) >> 3) | (3ull << 62);
    obj.refCounts = side_bits;
    fn_ret(&obj);
    EXPECT_EQ(g_mock.inc_slow, 2);
    fn_rel(&obj);
    EXPECT_EQ(g_mock.dec_slow, 3);

    g->swizzle_flag = 1;
    obj.refCounts = kInitRefCounts;
    fn_ret(&obj);
    fn_rel(&obj);
    fn_ret_n(&obj, 3);
    fn_rel_n(&obj, 4);
    EXPECT_EQ(g_mock.swizzle_retain, 1);
    EXPECT_EQ(g_mock.swizzle_release, 1);
    EXPECT_EQ(g_mock.swizzle_retain_n, 1);
    EXPECT_EQ(g_mock.swizzle_release_n, 1);
    g->swizzle_flag = 0;

    // Verify preserve_most register preservation (x4..x7, x9..x15 untouched by _swift_retain & _swift_release)
    obj.refCounts = kInitRefCounts + kStrongOne;
    uint64_t out_regs[11] = {};
    void *obj_ptr = &obj;
    asm volatile("mov x4, #0x444\n"
                 "mov x5, #0x555\n"
                 "mov x6, #0x666\n"
                 "mov x7, #0x777\n"
                 "mov x9, #0x999\n"
                 "mov x10, #0xaaa\n"
                 "mov x11, #0xbbb\n"
                 "mov x12, #0xccc\n"
                 "mov x13, #0xddd\n"
                 "mov x14, #0xeee\n"
                 "mov x15, #0xfff\n"
                 "mov x0, %[obj]\n"
                 "blr %[ret_fn]\n"
                 "mov x0, %[obj]\n"
                 "blr %[rel_fn]\n"
                 "stp x4, x5, [%[out], #0]\n"
                 "stp x6, x7, [%[out], #16]\n"
                 "stp x9, x10, [%[out], #32]\n"
                 "stp x11, x12, [%[out], #48]\n"
                 "stp x13, x14, [%[out], #64]\n"
                 "str x15, [%[out], #80]\n"
                 :
                 : [obj] "r"(obj_ptr), [ret_fn] "r"(fn_ret), [rel_fn] "r"(fn_rel), [out] "r"(out_regs)
                 : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                   "x16", "x17", "x30", "cc", "memory");
    const uint64_t expected[11] = {0x444, 0x555, 0x666, 0x777, 0x999, 0xaaa, 0xbbb, 0xccc, 0xddd, 0xeee, 0xfff};
    for (int i = 0; i < 11; i++)
        EXPECT_EQ(out_regs[i], expected[i]) << "reg index " << i;
    EXPECT_EQ(obj.refCounts, kInitRefCounts + kStrongOne);
}

TEST_F(SwiftFixture, BridgeUnknownAndUniqueness)
{
    auto fn_bor = u.entry<void *(*)(void *)>("_swift_bridgeObjectRetain");
    auto fn_borel = u.entry<void (*)(void *)>("_swift_bridgeObjectRelease");
    auto fn_born = u.entry<void *(*)(void *, uint32_t)>("_swift_bridgeObjectRetain_n");
    auto fn_boreln = u.entry<void (*)(void *, uint32_t)>("_swift_bridgeObjectRelease_n");
    auto fn_uor = u.entry<void *(*)(void *)>("_swift_unknownObjectRetain");
    auto fn_uorel = u.entry<void (*)(void *)>("_swift_unknownObjectRelease");
    auto fn_uorn = u.entry<void *(*)(void *, uint32_t)>("_swift_unknownObjectRetain_n");
    auto fn_uoreln = u.entry<void (*)(void *, uint32_t)>("_swift_unknownObjectRelease_n");
    auto fn_uniq_nn = u.entry<bool (*)(void *)>("_swift_isUniquelyReferenced_nonNull_native");
    auto fn_uniq_nat = u.entry<bool (*)(void *)>("_swift_isUniquelyReferenced_native");
    auto fn_uniq_bo = u.entry<bool (*)(void *)>("_swift_isUniquelyReferenced_nonNull_bridgeObject");
    auto fn_uniq_nonobjc_bo = u.entry<bool (*)(void *)>("_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject");
    auto fn_uniq_nonobjc = u.entry<bool (*)(void *)>("_swift_isUniquelyReferencedNonObjC");
    auto fn_uniq_any = u.entry<bool (*)(void *)>("_swift_isUniquelyReferenced");

    FakeClassMeta swift_meta{};
    swift_meta.flags20 = 2;
    swift_meta.flags28 = 2;
    FakeClassMeta objc_meta{};
    objc_meta.flags20 = 0;
    objc_meta.flags28 = 0;

    FakeHeapObject swift_obj{&swift_meta, kInitRefCounts};
    FakeHeapObject objc_obj{&objc_meta, kInitRefCounts};

    void *tagged = reinterpret_cast<void *>(0x8000000000000040ull);
    EXPECT_EQ(fn_bor(tagged), tagged);
    fn_borel(tagged);
    EXPECT_FALSE(fn_uniq_bo(tagged));
    EXPECT_FALSE(fn_uniq_nonobjc_bo(tagged));

    void *native_bridge = reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(&swift_obj) | 3ull);
    EXPECT_EQ(fn_bor(native_bridge), native_bridge);
    EXPECT_EQ(swift_obj.refCounts, kInitRefCounts + kStrongOne);
    EXPECT_FALSE(fn_uniq_bo(native_bridge));
    EXPECT_EQ(fn_born(native_bridge, 3), native_bridge);
    EXPECT_EQ(swift_obj.refCounts, kInitRefCounts + 4 * kStrongOne);
    fn_boreln(native_bridge, 4);
    EXPECT_EQ(swift_obj.refCounts, kInitRefCounts);
    EXPECT_TRUE(fn_uniq_bo(native_bridge));
    EXPECT_TRUE(fn_uniq_nonobjc_bo(native_bridge));

    void *objc_bridge = reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(&objc_obj) | (1ull << 62) | 1ull);
    EXPECT_EQ(fn_bor(objc_bridge), objc_bridge);
    EXPECT_EQ(g_mock.objc_retain, 1);
    EXPECT_EQ(g_mock.last_x0, &objc_obj);
    fn_borel(objc_bridge);
    EXPECT_EQ(g_mock.objc_release, 1);
    EXPECT_EQ(fn_born(objc_bridge, 3), objc_bridge);
    EXPECT_EQ(g_mock.objc_retain, 4);
    fn_boreln(objc_bridge, 2);
    EXPECT_EQ(g_mock.objc_release, 3);
    EXPECT_FALSE(fn_uniq_nonobjc_bo(objc_bridge));
    g_mock.objc_uniq_ret = true;
    EXPECT_TRUE(fn_uniq_bo(objc_bridge));
    EXPECT_EQ(g_mock.objc_uniq, 1);

    EXPECT_EQ(fn_uor(&swift_obj), &swift_obj);
    EXPECT_EQ(swift_obj.refCounts, kInitRefCounts + kStrongOne);
    fn_uorel(&swift_obj);
    EXPECT_EQ(swift_obj.refCounts, kInitRefCounts);
    EXPECT_EQ(fn_uorn(&swift_obj, 2), &swift_obj);
    fn_uoreln(&swift_obj, 2);
    EXPECT_EQ(swift_obj.refCounts, kInitRefCounts);

    EXPECT_EQ(fn_uor(&objc_obj), &objc_obj);
    EXPECT_EQ(g_mock.objc_retain, 5);
    fn_uorel(&objc_obj);
    EXPECT_EQ(g_mock.objc_release, 4);
    EXPECT_EQ(fn_uorn(&objc_obj, 3), &objc_obj);
    EXPECT_EQ(g_mock.objc_retain, 8);
    fn_uoreln(&objc_obj, 3);
    EXPECT_EQ(g_mock.objc_release, 7);

    EXPECT_FALSE(fn_uniq_nat(nullptr));
    EXPECT_FALSE(fn_uniq_nonobjc(nullptr));
    EXPECT_FALSE(fn_uniq_any(nullptr));
    swift_obj.refCounts = kInitRefCounts;
    EXPECT_TRUE(fn_uniq_nn(&swift_obj));
    EXPECT_TRUE(fn_uniq_any(&swift_obj));
    swift_obj.refCounts = kInitRefCounts | kIsDeiniting;
    EXPECT_FALSE(fn_uniq_nn(&swift_obj));
    swift_obj.refCounts = kImmortalRefCounts;
    EXPECT_FALSE(fn_uniq_nn(&swift_obj));

    FakeSideTable side{&swift_obj, 0, kInitRefCounts, 1, 0};
    swift_obj.refCounts = (reinterpret_cast<uint64_t>(&side) >> 3) | (3ull << 62);
    EXPECT_TRUE(fn_uniq_nn(&swift_obj));
    side.bits = kInitRefCounts + kStrongOne;
    EXPECT_FALSE(fn_uniq_nn(&swift_obj));
    side.bits = kInitRefCounts | kIsDeiniting;
    EXPECT_FALSE(fn_uniq_nn(&swift_obj));
}

TEST_F(SwiftFixture, TryRetainUnownedAndAlloc)
{
    auto fn_try = u.entry<void *(*)(void *)>("_swift_tryRetain");
    auto fn_ur = u.entry<void *(*)(void *)>("_swift_unownedRetain");
    auto fn_urel = u.entry<void (*)(void *)>("_swift_unownedRelease");
    auto fn_urs = u.entry<void *(*)(void *)>("_swift_unownedRetainStrong");
    auto fn_alloc = u.entry<FakeHeapObject *(*)(void *, size_t, size_t)>("_swift_allocObject");
    auto fn_slow_alloc = u.entry<void *(*)(size_t, size_t)>("_swift_slowAlloc");

    FakeHeapObject obj{nullptr, kInitRefCounts};
    EXPECT_EQ(fn_try(nullptr), nullptr);
    EXPECT_EQ(fn_try(&obj), &obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + kStrongOne);
    obj.refCounts = kInitRefCounts | kIsDeiniting;
    EXPECT_EQ(fn_try(&obj), nullptr);
    obj.refCounts = kImmortalRefCounts;
    EXPECT_EQ(fn_try(&obj), &obj);

    obj.refCounts = kInitRefCounts;  // unowned=1
    EXPECT_EQ(fn_ur(&obj), &obj);
    EXPECT_EQ(obj.refCounts, 5ull);  // unowned=2, pure=1
    fn_urel(&obj);
    EXPECT_EQ(obj.refCounts, 3ull);  // unowned=1, pure=1
    EXPECT_EQ(g_mock.unowned_release_slow, 0);
    fn_urel(&obj);  // unowned==1 drops to 0 -> slow path
    EXPECT_EQ(g_mock.unowned_release_slow, 1);

    obj.refCounts = 0xFFFFFFFDull;  // unowned=0x7ffffffe -> overflow to slow path
    fn_ur(&obj);
    EXPECT_EQ(g_mock.unowned_retain_slow, 1);

    obj.refCounts = kInitRefCounts;
    EXPECT_EQ(fn_urs(&obj), &obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + kStrongOne);
    obj.refCounts = kInitRefCounts | kIsDeiniting;
    fn_urs(&obj);
    EXPECT_EQ(g_mock.unowned_retain_strong_slow, 1);

    FakeClassMeta meta{};
    meta.kind = 0x1000;
    meta.flags20 = 2;
    FakeHeapObject *p1 = fn_alloc(&meta, 32, 7);
    ASSERT_NE(p1, nullptr);
    EXPECT_EQ(p1->metadata, &meta);
    EXPECT_EQ(p1->refCounts, kInitRefCounts);
    uint64_t want_tid = 0x80000000000ull | ((reinterpret_cast<uint64_t>(&meta) & 0xFFFFFFFFull) ^
                                            (reinterpret_cast<uint64_t>(&meta) >> 32));
    EXPECT_EQ(g_mock.last_type_id, want_tid);
    free(p1);

    FakeHeapObject *p2 = fn_alloc(&meta, 64, 63);
    ASSERT_NE(p2, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p2) & 63u, 0u);
    EXPECT_EQ(p2->metadata, &meta);
    EXPECT_EQ(p2->refCounts, kInitRefCounts);
    free(p2);

    g->alloc_hook = reinterpret_cast<void *>(0x12345678ull);
    EXPECT_EQ(fn_alloc(&meta, 32, 7), reinterpret_cast<FakeHeapObject *>(0xDEADBEE0ull));
    EXPECT_EQ(g_mock.alloc_hooked, 1);
    g->alloc_hook = &g->alloc_default_sentinel;

    void *s1 = fn_slow_alloc(24, 7);
    ASSERT_NE(s1, nullptr);
    EXPECT_EQ(g_mock.last_type_id, 0x1d4d5dd9ull);
    free(s1);
    void *s2 = fn_slow_alloc(128, 127);
    ASSERT_NE(s2, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(s2) & 127u, 0u);
    EXPECT_EQ(g_mock.last_type_id, 0xdda1f575ull);
    free(s2);
}

TEST_F(SwiftFixture, RegisterVariantsAndMultithreadedStress)
{
    auto fn_ret_x1 = u.entry<void *(*)()>("_swift_retain_x1");
    auto fn_rel_x1 = u.entry<void (*)()>("_swift_release_x1");
    auto fn_bor_x19 = u.entry<void *(*)()>("_swift_bridgeObjectRetain_x19");
    auto fn_borel_x19 = u.entry<void (*)()>("_swift_bridgeObjectRelease_x19");
    ASSERT_NE(fn_ret_x1, nullptr);
    ASSERT_NE(fn_rel_x1, nullptr);
    ASSERT_NE(fn_bor_x19, nullptr);
    ASSERT_NE(fn_borel_x19, nullptr);

    FakeHeapObject obj{nullptr, kInitRefCounts};
    void *res = nullptr;
    asm volatile("mov x1, %[obj]\n"
                 "blr %[fn]\n"
                 "mov %[res], x0\n"
                 : [res] "=r"(res)
                 : [obj] "r"(&obj), [fn] "r"(fn_ret_x1)
                 : "x0", "x1", "x2", "x3", "x8", "x16", "x17", "x30", "cc", "memory");
    EXPECT_EQ(res, &obj);
    EXPECT_EQ(obj.refCounts, kInitRefCounts + kStrongOne);

    asm volatile("mov x1, %[obj]\n"
                 "blr %[fn]\n"
                 :
                 : [obj] "r"(&obj), [fn] "r"(fn_rel_x1)
                 : "x0", "x1", "x2", "x3", "x8", "x16", "x17", "x30", "cc", "memory");
    EXPECT_EQ(obj.refCounts, kInitRefCounts);

    auto fn_ret = u.entry<void *(*)(void *)>("_swift_retain");
    auto fn_rel = u.entry<void (*)(void *)>("_swift_release");
    auto fn_ur = u.entry<void *(*)(void *)>("_swift_unownedRetain");
    auto fn_urel = u.entry<void (*)(void *)>("_swift_unownedRelease");
    obj.refCounts = kInitRefCounts + 100 * kStrongOne;

    constexpr int kThreads = 8;
    constexpr int kIters = 50000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < kIters; i++) {
                fn_ret(&obj);
                fn_ur(&obj);
                fn_rel(&obj);
                fn_urel(&obj);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(obj.refCounts, kInitRefCounts + 100 * kStrongOne);
    EXPECT_EQ(g_mock.inc_slow, 0);
    EXPECT_EQ(g_mock.dec_slow, 0);
    EXPECT_EQ(g_mock.unowned_retain_slow, 0);
    EXPECT_EQ(g_mock.unowned_release_slow, 0);
}

}  // namespace
