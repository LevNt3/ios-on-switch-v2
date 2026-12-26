// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "method_checks.h"
#include "mme_fermi.h"
#include "mme_fermi_sim.h"

namespace switch_gm20b_test {

using Method = std::pair<uint32_t, uint32_t>;

struct MmeSim {
    std::vector<uint32_t> arguments;
    size_t consumed = 0;
    Scratch scratch;
    std::vector<Method> methods;

    static constexpr uint32_t kLoadConstantBuffer = 0x2390;

    static uint32_t load(void *opaque)
    {
        auto &s = *static_cast<MmeSim *>(opaque);
        EXPECT_LT(s.consumed, s.arguments.size()) << "a word past the call's";
        return s.consumed < s.arguments.size() ? s.arguments[s.consumed++] : 0;
    }

    static void recordMethod(void *opaque, uint16_t method, uint32_t value)
    {
        expectMaxwellB(method);
        const uint32_t norm =
            method >= kLoadConstantBuffer && method < kLoadConstantBuffer + 64 ? kLoadConstantBuffer : method;
        static_cast<MmeSim *>(opaque)->methods.emplace_back(norm, value);
    }

    static void noBarrier(void *)
    {
        ADD_FAILURE() << "macro needs no MME barrier";
    }

    static uint32_t *noDram(void *, uint32_t)
    {
        ADD_FAILURE() << "macro needs no MME memory";
        return nullptr;
    }

    void run(const uint32_t *words, size_t size, uint32_t (*stateFn)(void *, uint16_t),
             void (*emitFn)(void *, uint16_t, uint32_t) = recordMethod)
    {
        consumed = 0;
        std::vector<mme_fermi_inst> decoded(size);
        mme_fermi_decode(decoded.data(), words, uint32_t(size));
        const mme_sim_state_ops ops = {load, stateFn, emitFn, noBarrier, noDram};
        mme_fermi_sim_core(uint32_t(size), decoded.data(), &ops, this);
        EXPECT_EQ(consumed, arguments.size());
    }
};

}  // namespace switch_gm20b_test
