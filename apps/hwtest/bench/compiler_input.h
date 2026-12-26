// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "drivers/TegraGM20BMetal/gm20b_cache.h"

namespace bench::compiler {

struct Block {
    uint32_t stage = 0, slot = 0, offset = 0;
    std::vector<uint8_t> bytes;
};

struct Seed {
    uint32_t number = 0;
    std::vector<Block> blocks;
};

struct Input {
    std::string key;
    gm20b::RuntimeRecord nak;
    gm20b::CapturedProgram nvidia[2];
    std::vector<uint32_t> colors;
    uint32_t samples = 0, depth = 0;
    std::vector<uint8_t> kinds;
    std::vector<Seed> seeds;

    const gm20b::CapturedProgram &program(bool vendor, unsigned stage) const
    {
        return vendor ? nvidia[stage] : nak.programs[stage];
    }

    bool compositor() const
    {
        return key == "3ef3a99e4f382ce1";
    }
};

bool decodeEntryCompat(std::string_view entry, const gm20b::CacheKey &cache, gm20b::RuntimeRecord &record,
                       std::string &why);
bool decode(std::string_view bytes, const char *key, Input &in, std::string &why);

}  // namespace bench::compiler
