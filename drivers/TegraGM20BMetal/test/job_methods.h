// SPDX-License-Identifier: MIT
// The kernel model's check of every job it holds whole: each method against the class of its subchannel
// (kits/SwitchGM20BEmit/test/method_checks.h), so a test over the model fails where the GPU would kill the channel.
#pragma once
#include "kernel_model.h"
#include "kits/SwitchGM20BEmit/test/method_checks.h"
#include <algorithm>
#include <cstddef>
#include <vector>

namespace kernel_model {

inline void checkJobMethods(const uint32_t *words, const TegraGM20BAbiPush *pushes, uint32_t count)
{
    std::vector<uint32_t> segments(count);
    for (uint32_t i = 0; i < count; i++)
        segments[i] = pushes[i].dwords;
    EXPECT_TRUE(switch_gm20b_test::expectSegmentMethods(words, segments.data(), segments.size()))
        << "a job's words decode as methods";
}

inline const bool jobMethodsChecked = (checkJob = checkJobMethods, true);

template <typename Emit>
inline bool expandBindMacro(uint32_t method, const uint32_t *args, uint32_t count, Emit &&emit, uint32_t rootHi = 0,
                            uint32_t rootLo = 0)
{
    constexpr uint32_t kCbSelA = 0x2380, kCbSelB = 0x2384, kCbSelC = 0x2388, kLoadOff = 0x238c, kLoadCb0 = 0x2390,
                       kBindGroup0 = 0x2410, kMacro0 = 0x3800;
    if (count != 3 || method < kMacro0 || ((method - kMacro0) & 7u) != 0)
        return false;
    const uint32_t slot = (method - kMacro0) / 8;
    const uint32_t lo = args[0], hi = args[1], packed = args[2];
    const uint32_t bytes = (packed & ((1u << SWITCH_GM20B_BIND_BLOCKS_BITS) - 1u)) << 8;
    if (slot == SWITCH_GM20B_MACRO_BIND_SET0) {
        static constexpr uint32_t kGroups[4] = {0, 4, 1, 2};
        emit(kLoadOff, 0x38u);
        emit(kLoadCb0, lo);
        emit(kLoadCb0, hi);
        emit(kLoadCb0, bytes);
        emit(kLoadCb0, 0u);
        uint32_t slots[4];
        bool any = false;
        for (uint32_t k = 0; k < 4; ++k) {
            slots[k] = (packed >> (SWITCH_GM20B_BIND_SET0_SLOT0_SHIFT + k * SWITCH_GM20B_BIND_SLOT_BITS)) & 0x1fu;
            any |= slots[k] != 0;
        }
        if (any) {
            emit(kCbSelA, bytes);
            emit(kCbSelB, hi);
            emit(kCbSelC, lo);
            for (uint32_t k = 0; k < 4; ++k)
                if (slots[k])
                    emit(kBindGroup0 + 0x20u * kGroups[k], 1u | (slots[k] << 4));
        }
        if ((packed >> SWITCH_GM20B_BIND_SET0_RESELECT_BIT) & 1u) {
            emit(kCbSelA, SWITCH_GM20B_ICB_ROOT_BYTES);
            emit(kCbSelB, rootHi);
            emit(kCbSelC, rootLo);
        }
        return true;
    }
    if (slot == SWITCH_GM20B_MACRO_BIND_CBUF) {
        const uint32_t cbSlot = (packed >> SWITCH_GM20B_BIND_CBUF_SLOT_SHIFT) & 0x1fu;
        const uint32_t group = (packed >> SWITCH_GM20B_BIND_CBUF_GROUP_SHIFT) & 0x7u;
        if (bytes) {
            emit(kCbSelA, bytes);
            emit(kCbSelB, hi);
            emit(kCbSelC, lo);
            emit(kBindGroup0 + 0x20u * group, 1u | (cbSlot << 4));
        } else {
            emit(kBindGroup0 + 0x20u * group, cbSlot << 4);
        }
        if ((packed >> SWITCH_GM20B_BIND_CBUF_RESELECT_BIT) & 1u) {
            emit(kCbSelA, SWITCH_GM20B_ICB_ROOT_BYTES);
            emit(kCbSelB, rootHi);
            emit(kCbSelC, rootLo);
        }
        return true;
    }
    return false;
}

struct Method {
    uint32_t subc, method, value;
};

template <typename Fn>
inline void forEachPushMethod(const uint32_t *words, size_t count, Fn &&fn, bool expandMacros = false)
{
    for (size_t i = 0; i < count;) {
        const uint32_t h = words[i++], op = h >> 29, n = (h >> 16) & 0x1fff, subc = (h >> 13) & 7, m = (h & 0xfff) << 2;
        if (op == 4) {
            fn(subc, m, n);
            continue;
        }
        if (op != 1 && op != 3 && op != 5)
            continue;
        if (expandMacros && op == 5 && subc == 0 && i + n <= count &&
            expandBindMacro(m, words + i, n, [&](uint32_t em, uint32_t ev) {
                fn(0u, em, ev);
            })) {
            i += n;
            continue;
        }
        for (uint32_t k = 0; k < n && i < count; ++k, ++i)
            fn(subc, op == 1 ? m + 4 * k : op == 5 && k ? m + 4 : m, words[i]);
    }
}

template <typename Fn>
inline void forEachJobMethod(size_t firstJob, Fn &&fn, bool expandMacros = false, size_t endJob = SIZE_MAX)
{
    const size_t limit = std::min(endJob, model.jobs.size());
    for (size_t j = firstJob; j < limit; ++j)
        forEachPushMethod(model.jobs[j].words.data(), model.jobs[j].words.size(), fn, expandMacros);
}

inline std::vector<Method> decodedMethods(size_t firstJob, bool expandMacros = false, size_t endJob = SIZE_MAX)
{
    std::vector<Method> out;
    forEachJobMethod(
        firstJob,
        [&](uint32_t subc, uint32_t m, uint32_t v) {
            out.push_back({subc, m, v});
        },
        expandMacros, endJob);
    return out;
}

inline std::vector<Method> decoded3DMethods(const std::vector<uint32_t> &words, bool expandMacros = true)
{
    std::vector<Method> out;
    forEachPushMethod(
        words.data(), words.size(),
        [&](uint32_t subc, uint32_t m, uint32_t v) {
            if (subc == 0)
                out.push_back({subc, m, v});
        },
        expandMacros);
    return out;
}

inline std::vector<Method> submitted3DMethods(size_t firstJob = 0, bool expandMacros = true)
{
    std::vector<Method> out;
    forEachJobMethod(
        firstJob,
        [&](uint32_t subc, uint32_t m, uint32_t v) {
            if (subc == 0)
                out.push_back({subc, m, v});
        },
        expandMacros);
    return out;
}

inline std::vector<uint32_t> methodValues(const std::vector<uint32_t> &words, uint32_t targetMethod,
                                          uint32_t targetSubc = 0)
{
    std::vector<uint32_t> values;
    forEachPushMethod(words.data(), words.size(), [&](uint32_t subc, uint32_t m, uint32_t v) {
        if (subc == targetSubc && m == targetMethod)
            values.push_back(v);
    });
    return values;
}

struct TargetCopyEvent {
    enum Kind {
        Target,
        Launch,
        Copy
    } kind;

    uint64_t address;
};

inline std::vector<TargetCopyEvent> targetCopyEvents(size_t firstJob, bool includeLaunches = false)
{
    constexpr uint32_t kSubc3D = 0, kSubcCompute = 1, kSubcCopy = 4;
    constexpr uint32_t kTargetA = 0x0800, kTargetB = 0x0804, kTargetFormat = 0x0810, kSendPcasA = 0x02b4,
                       kOutUpper = 0x0408, kOutLower = 0x040c, kLaunchDma = 0x0300;
    std::vector<TargetCopyEvent> out;
    uint64_t target = 0, to = 0;
    forEachJobMethod(firstJob, [&](uint32_t subc, uint32_t m, uint32_t v) {
        if (subc == kSubc3D && m == kTargetA)
            target = (target & 0xffffffffull) | uint64_t(v) << 32;
        else if (subc == kSubc3D && m == kTargetB)
            target = (target & ~0xffffffffull) | v;
        else if (subc == kSubc3D && m == kTargetFormat && v)
            out.push_back({TargetCopyEvent::Target, target});
        else if (includeLaunches && subc == kSubcCompute && m == kSendPcasA)
            out.push_back({TargetCopyEvent::Launch, 0});
        else if (subc == kSubcCopy && m == kOutUpper)
            to = (to & 0xffffffffull) | uint64_t(v) << 32;
        else if (subc == kSubcCopy && m == kOutLower)
            to = (to & ~0xffffffffull) | v;
        else if (subc == kSubcCopy && m == kLaunchDma)
            out.push_back({TargetCopyEvent::Copy, to});
    });
    return out;
}

inline size_t indexOfEvent(const std::vector<TargetCopyEvent> &e, TargetCopyEvent::Kind kind, uint64_t address)
{
    for (size_t i = 0; i < e.size(); ++i)
        if (e[i].kind == kind && e[i].address == address)
            return i;
    return SIZE_MAX;
}

}  // namespace kernel_model
