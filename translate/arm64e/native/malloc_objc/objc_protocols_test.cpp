#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

#include "translate/arm64e/native/malloc_objc/objc_test_fixture.h"

namespace {

using namespace switch_objc_test;

struct FakeRll {
    uint32_t entsize;
    uint32_t count;
    int64_t entries[8];

    void setEntry(size_t idx, uint16_t img_idx, const void *plist)
    {
        intptr_t delta = reinterpret_cast<intptr_t>(plist) - reinterpret_cast<intptr_t>(&entries[idx]);
        entries[idx] = (static_cast<int64_t>(delta) << 16) | img_idx;
    }
};

using ObjcProtocolsTest = ObjcRuntimeFixture;

TEST_F(ObjcProtocolsTest, ProtocolConformanceLockFreeAndRll)
{
    auto f_cctp = u.entry<int (*)(void *, void *)>("_class_conformsToProtocol");
    ASSERT_NE(f_cctp, nullptr);

    FakeProtocol pRoot{0, "NSObject", nullptr, {}, 0, kCanonical};
    FakeProtoList rootList{1, {&pRoot}};
    FakeProtocol pMid{0, "UIFocusEnvironment", &rootList, {}, 0, kCanonical};
    FakeProtoList midList{1, {&pMid}};
    FakeProtocol pLeaf{0, "UIFocusItem", &midList, {}, 0, kCanonical};
    FakeProtocol pCatLoaded{0, "LoadedCatProto", nullptr, {}, 0, kCanonical};
    FakeProtocol pCatUnloaded{0, "UnloadedCatProto", nullptr, {}, 0, kCanonical};
    FakeProtocol pDyn{0, "DynamicAddedProto", nullptr, {}, 0, kCanonical};
    FakeProtocol pAbsent{0, "AbsentProto", nullptr, {}, 0, kCanonical};
    FakeProtocol pExtra1{0, "Extra1", nullptr, {}, 0, kCanonical};
    FakeProtocol pExtra2{0, "Extra2", nullptr, {}, 0, kCanonical};

    FakeProtoList listBefore{1, {&pCatLoaded}};
    FakeProtoList listUnloaded{1, {&pCatUnloaded}};
    FakeRll rll{};
    FakeProtoList baseList{4, {&pExtra1, &pExtra2, &pLeaf, &pRoot}};

    rll.entsize = 8;
    rll.count = 3;
    rll.setEntry(0, 2, &listUnloaded);
    rll.setEntry(1, 5, &listBefore);
    rll.setEntry(2, 10, &baseList);

    FakeHeaderInfoRw hdr_rw{};
    hdr_rw.count = 16;
    hdr_rw.entsize = 8;
    hdr_rw.headers[2] = 0;
    hdr_rw.headers[5] = 1;
    hdr_rw.headers[10] = 1;
    *preopt_header_rw = &hdr_rw;

    // Hold runtimeLock continuously to prove lock-free paths never touch it.
    *runtime_lock = 0xDEADu;

    FakeObjcClass meta{};
    FakeObjcClass cls{};
    cls.isa = reinterpret_cast<uint64_t>(&meta);

    FakeClassRo roRll{};
    roRll.baseProtocols = reinterpret_cast<uint64_t>(&rll) | 1ull;
    FakeClassRw rwRoRll{0, reinterpret_cast<uint64_t>(&roRll)};
    cls.bits = (1ull << 63) | reinterpret_cast<uint64_t>(&rwRoRll);

    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(f_cctp(&cls, &pMid), 1);
    EXPECT_EQ(f_cctp(&cls, &pRoot), 1);
    EXPECT_EQ(f_cctp(&cls, &pCatLoaded), 1);
    EXPECT_EQ(f_cctp(&cls, &pCatUnloaded), 0);
    EXPECT_EQ(f_cctp(&cls, &pAbsent), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 0);

    hdr_rw.headers[2] = 1;
    EXPECT_EQ(f_cctp(&cls, &pCatUnloaded), 1);
    hdr_rw.headers[2] = 0;
    EXPECT_EQ(g_st.cctp_slow.load(), 0);

    *disable_preopt_cats = 1;
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 1);
    *disable_preopt_cats = 0;

    FakeClassRwe rwe{};
    FakeClassRw rwExt{0, reinterpret_cast<uint64_t>(&rwe) | 1ull};
    cls.bits = (1ull << 63) | reinterpret_cast<uint64_t>(&rwExt);
    rwe.ro = reinterpret_cast<uint64_t>(&roRll);
    rwe.protocols.store(0);
    EXPECT_EQ(f_cctp(&cls, &pRoot), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 1);

    rwe.protocols.store(reinterpret_cast<uint64_t>(&rll) | 2ull);
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(f_cctp(&cls, &pCatLoaded), 1);
    EXPECT_EQ(f_cctp(&cls, &pCatUnloaded), 0);
    EXPECT_EQ(f_cctp(&cls, &pAbsent), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 1);

    FakeClassRo roSingle{};
    roSingle.baseProtocols = reinterpret_cast<uint64_t>(&baseList);
    rwe.ro = reinterpret_cast<uint64_t>(&roSingle);
    rwe.protocols.store(reinterpret_cast<uint64_t>(&baseList));
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(f_cctp(&cls, &pMid), 1);
    EXPECT_EQ(f_cctp(&cls, &pAbsent), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 1);

    // Dynamic single list (!= ro->baseProtocols) must acquire runtimeLock.
    FakeClassRo roNone{};
    FakeProtoList dynList{1, {&pDyn}};
    rwe.ro = reinterpret_cast<uint64_t>(&roNone);
    rwe.protocols.store(reinterpret_cast<uint64_t>(&dynList));
    EXPECT_EQ(f_cctp(&cls, &pDyn), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 2);
    *runtime_lock = 0;
    EXPECT_EQ(f_cctp(&cls, &pDyn), 1);
    EXPECT_EQ(f_cctp(&cls, &pAbsent), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 2);
    EXPECT_EQ(*runtime_lock, 0u);

    // Dynamic array_t: hits in ro->baseProtocols / rll[last] succeed lock-free.
    FakeProtoArray arr{2, 0, {&dynList, &baseList}};
    rwe.ro = reinterpret_cast<uint64_t>(&roRll);
    rwe.protocols.store(reinterpret_cast<uint64_t>(&arr) | 1ull);
    *runtime_lock = 0xDEADu;
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(f_cctp(&cls, &pMid), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 2);
    EXPECT_EQ(f_cctp(&cls, &pDyn), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 3);
    *runtime_lock = 0;
    EXPECT_EQ(f_cctp(&cls, &pDyn), 1);
    EXPECT_EQ(f_cctp(&cls, &pAbsent), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 3);
    EXPECT_EQ(*runtime_lock, 0u);

    // Swift classes skip speculative rwe->ro reads on both single-list and array_t.
    cls.bits |= 2ull;
    *runtime_lock = 0xDEADu;
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 4);
    *runtime_lock = 0;
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 4);

    rwe.ro = reinterpret_cast<uint64_t>(&roSingle);
    rwe.protocols.store(reinterpret_cast<uint64_t>(&baseList));
    *runtime_lock = 0xDEADu;
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 5);
    *runtime_lock = 0;
    EXPECT_EQ(f_cctp(&cls, &pLeaf), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 5);
}

TEST_F(ObjcProtocolsTest, NSObjectConformsToProtocolWalk)
{
    auto f_inst = u.entryVa<int (*)(void *, void *, void *)>(0x18040b5b0);
    auto f_cls = u.entryVa<int (*)(void *, void *, void *)>(0x180410da8);
    ASSERT_NE(f_inst, nullptr);
    ASSERT_NE(f_cls, nullptr);

    FakeProtocol pRoot{0, "NSObject", nullptr, {}, 0, kCanonical};
    FakeProtocol pBase{0, "UIViewProto", nullptr, {}, 0, kCanonical};
    FakeProtocol pMid{0, "MidProto", nullptr, {}, 0, kCanonical};
    FakeProtocol pAbsent{0, "Absent", nullptr, {}, 0, kCanonical};
    FakeProtocol pNonCanon{0, "NonCanon", nullptr, {}, 0, 0};

    FakeProtoList rootList{1, {&pRoot}};
    FakeProtoList baseList{1, {&pBase}};
    FakeProtoList midList{1, {&pMid}};

    FakeHeaderInfoRw hdr_rw{};
    hdr_rw.count = 8;
    hdr_rw.entsize = 8;
    hdr_rw.headers[1] = 1;
    *preopt_header_rw = &hdr_rw;

    FakeRll midRll{};
    midRll.entsize = 8;
    midRll.count = 1;
    midRll.setEntry(0, 1, &midList);

    FakeObjcClass meta{};
    FakeClassRo roRoot{};
    roRoot.baseProtocols = reinterpret_cast<uint64_t>(&rootList);
    FakeClassRw rwRoot{0, reinterpret_cast<uint64_t>(&roRoot)};
    FakeObjcClass cRoot{
        reinterpret_cast<uint64_t>(&meta), 0, 0, 0, 0, 0x8000u, (1ull << 63) | reinterpret_cast<uint64_t>(&rwRoot)};

    FakeClassRo roBase{};
    roBase.baseProtocols = reinterpret_cast<uint64_t>(&baseList);
    FakeClassRwe rweBase{reinterpret_cast<uint64_t>(&roBase), 0, 0, {reinterpret_cast<uint64_t>(&baseList)}, 0, 0, 0};
    FakeClassRw rwBase{0, reinterpret_cast<uint64_t>(&rweBase) | 1ull};
    FakeObjcClass cBase{reinterpret_cast<uint64_t>(&meta),
                        reinterpret_cast<uint64_t>(&cRoot),
                        0,
                        0,
                        0,
                        0x8000u,
                        (1ull << 63) | reinterpret_cast<uint64_t>(&rwBase)};

    FakeClassRwe rweMid{0, 0, 0, {reinterpret_cast<uint64_t>(&midRll) | 2ull}, 0, 0, 0};
    FakeClassRw rwMid{0, reinterpret_cast<uint64_t>(&rweMid) | 1ull};
    FakeObjcClass cMid{reinterpret_cast<uint64_t>(&meta),
                       reinterpret_cast<uint64_t>(&cBase),
                       0,
                       0,
                       0,
                       0x8000u,
                       (1ull << 63) | reinterpret_cast<uint64_t>(&rwMid)};

    FakeClassRwe rweLeaf{0, 0, 0, {0}, 0, 0, 0};
    FakeClassRw rwLeaf{0, reinterpret_cast<uint64_t>(&rweLeaf) | 1ull};
    FakeObjcClass cLeaf{reinterpret_cast<uint64_t>(&meta),
                        reinterpret_cast<uint64_t>(&cMid),
                        0,
                        0,
                        0,
                        0x8000u,
                        (1ull << 63) | reinterpret_cast<uint64_t>(&rwLeaf)};

    uint64_t obj = reinterpret_cast<uint64_t>(&cLeaf) | 1ull;

    *runtime_lock = 0xDEADu;
    EXPECT_EQ(f_inst(&obj, nullptr, &pMid), 1);
    EXPECT_EQ(f_inst(&obj, nullptr, &pBase), 1);
    EXPECT_EQ(f_inst(&obj, nullptr, &pRoot), 1);
    EXPECT_EQ(f_inst(&obj, nullptr, &pAbsent), 0);
    EXPECT_EQ(f_inst(&obj, nullptr, nullptr), 0);
    EXPECT_EQ(f_cls(&cLeaf, nullptr, &pRoot), 1);
    EXPECT_EQ(f_cls(&cLeaf, nullptr, &pAbsent), 0);
    EXPECT_EQ(f_cls(nullptr, nullptr, &pRoot), 0);
    EXPECT_EQ(g_st.nsctp_slow.load(), 0);
    EXPECT_EQ(g_st.nsctp_cls_slow.load(), 0);
    EXPECT_EQ(g_st.cctp_slow.load(), 0);

    cMid.bits &= ~(1ull << 63);
    g_st.cctp_slow_ret = 0;
    EXPECT_EQ(f_inst(&obj, nullptr, &pRoot), 1);
    EXPECT_EQ(g_st.cctp_slow.load(), 1);
    cMid.bits |= (1ull << 63);

    EXPECT_EQ(f_inst(reinterpret_cast<void *>(0x8000000000000003ull), nullptr, &pRoot), 1);
    EXPECT_EQ(g_st.nsctp_slow.load(), 1);
    cLeaf.fast_flags = 0;
    EXPECT_EQ(f_inst(&obj, nullptr, &pRoot), 1);
    EXPECT_EQ(g_st.nsctp_slow.load(), 2);
    cLeaf.fast_flags = 0x8000u;
    EXPECT_EQ(f_cls(&cLeaf, nullptr, &pNonCanon), 1);
    EXPECT_EQ(g_st.nsctp_cls_slow.load(), 1);
}

TEST_F(ObjcProtocolsTest, ProtocolConformanceConcurrentStateTransitions)
{
    auto f_cctp = u.entry<int (*)(void *, void *)>("_class_conformsToProtocol");
    ASSERT_NE(f_cctp, nullptr);

    FakeProtocol pBase{0, "Base", nullptr, {}, 0, kCanonical};
    FakeProtocol pDyn{0, "Dyn", nullptr, {}, 0, kCanonical};
    FakeProtocol pAbsent{0, "Absent", nullptr, {}, 0, kCanonical};
    FakeProtoList baseList{1, {&pBase}};
    FakeProtoList dynList{1, {&pDyn}};

    constexpr int kClasses = 32;
    FakeObjcClass meta{};
    // Stack arrays stay within iOS's 43-bit FAST_DATA_MASK (ASan heap lives above bit 43).
    FakeClassRo ros[kClasses]{};
    FakeClassRw rws[kClasses]{};
    FakeObjcClass clss[kClasses]{};
    for (int i = 0; i < kClasses; i++) {
        ros[i].baseProtocols = reinterpret_cast<uint64_t>(&baseList);
        rws[i].flags = 0;
        rws[i].ro_or_ext.store(reinterpret_cast<uint64_t>(&ros[i]), std::memory_order_relaxed);
        clss[i].isa = reinterpret_cast<uint64_t>(&meta);
        clss[i].bits = (1ull << 63) | reinterpret_cast<uint64_t>(&rws[i]);
    }

    g_st.cctp_slow_ret = 1;
    std::atomic<bool> done{false};
    std::atomic<int> bad_base{0};
    std::atomic<int> bad_absent{0};

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; t++) {
        readers.emplace_back([&, t]() {
            int idx = t;
            while (!done.load(std::memory_order_acquire)) {
                FakeObjcClass *c = &clss[idx % kClasses];
                if (f_cctp(c, &pBase) != 1)
                    bad_base.fetch_add(1, std::memory_order_relaxed);
                int before = g_st.cctp_slow.load(std::memory_order_relaxed);
                int r_abs = f_cctp(c, &pAbsent);
                int after = g_st.cctp_slow.load(std::memory_order_relaxed);
                if (r_abs != 0 && before == after)
                    bad_absent.fetch_add(1, std::memory_order_relaxed);
                (void)f_cctp(c, &pDyn);
                idx++;
            }
        });
    }

    auto lock_rt = [&]() {
        uint32_t expected = 0;
        auto *lk = reinterpret_cast<std::atomic<uint32_t> *>(runtime_lock);
        while (!lk->compare_exchange_weak(expected, 0xCAFEu, std::memory_order_acquire, std::memory_order_relaxed))
            expected = 0;
    };
    auto unlock_rt = [&]() {
        reinterpret_cast<std::atomic<uint32_t> *>(runtime_lock)->store(0, std::memory_order_release);
    };

    std::vector<FakeClassRwe *> rwes(kClasses, nullptr);
    std::vector<FakeProtoArray *> arrs(kClasses, nullptr);

    for (int i = 0; i < kClasses; i++) {
        auto *rwe = new FakeClassRwe{};
        rwe->ro = reinterpret_cast<uint64_t>(&ros[i]);
        rwe->protocols.store(reinterpret_cast<uint64_t>(&baseList), std::memory_order_relaxed);
        rwes[i] = rwe;
        rws[i].ro_or_ext.store(reinterpret_cast<uint64_t>(rwe) | 1ull, std::memory_order_release);
    }

    for (int round = 0; round < 60; round++) {
        for (int i = 0; i < kClasses; i++) {
            lock_rt();
            auto *new_arr = static_cast<FakeProtoArray *>(malloc(sizeof(FakeProtoArray)));
            if (!arrs[i]) {
                // Mirror Apple's attachLists: publish pointer before writing count/lists under lock.
                rwes[i]->protocols.store(reinterpret_cast<uint64_t>(new_arr) | 1ull, std::memory_order_relaxed);
                new_arr->count = 2;
                new_arr->lists[0] = &dynList;
                new_arr->lists[1] = &baseList;
            } else {
                // Mirror Apple's attachLists grow: free old array before publishing new pointer under lock.
                new_arr->count = 2;
                new_arr->lists[0] = &dynList;
                new_arr->lists[1] = &baseList;
                free(arrs[i]);
                rwes[i]->protocols.store(reinterpret_cast<uint64_t>(new_arr) | 1ull, std::memory_order_relaxed);
            }
            arrs[i] = new_arr;
            unlock_rt();
        }
    }

    done.store(true, std::memory_order_release);
    for (auto &th : readers)
        th.join();

    EXPECT_EQ(bad_base.load(), 0);
    EXPECT_EQ(bad_absent.load(), 0);
    EXPECT_EQ(*runtime_lock, 0u);

    for (auto *a : arrs)
        free(a);
    for (auto *r : rwes)
        delete r;
}

}  // namespace
