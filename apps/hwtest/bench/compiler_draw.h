// SPDX-License-Identifier: MIT
#pragma once
#include "apps/hwtest/bench/bench_device.h"
#include "apps/hwtest/bench/compiler_input.h"

namespace bench::compiler {
constexpr uint32_t width = 1280, height = 720;

struct Result {
    std::vector<std::vector<uint8_t>> pixels;
    std::vector<uint64_t> times;
    std::string clockBefore, clockAfter;
    uint64_t visible = 0;
    bool changed = false, varied = false;
};

struct Resources {
    gm20b::Buffer metadata, tickets, reports;
};

bool draw(gm20b::RenderEncoder &e, gm20b::Pipeline &pipeline, Resources &r, const Input &input, bool vendor,
          std::string &why);
bool run(const Input &input, const Seed &seed, bool vendor, unsigned ordinal, Result &result, std::string &why);
}  // namespace bench::compiler
