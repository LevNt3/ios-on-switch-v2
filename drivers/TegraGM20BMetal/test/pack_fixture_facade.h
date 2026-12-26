// SPDX-License-Identifier: MIT
// The pre-built segment fixture as the facade reaches it: two of its launch-set states' fast keys made the ones the
// facade computes of descriptor(QuartzCore's library, <format>) (facade_harness.h), written beside the test's other
// files. The plain state answers BGRA8Unorm; the state with variants answers RGBA16Float, whatever its own fields.
#pragma once
#include "facade_harness.h"
#include "pack_fixture_image.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace pack_fixture {

constexpr const char *kPlainKey = "samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0  | v v  | f f";
constexpr const char *kVariantsKey = "samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0  | v var_v  | f var_f";
constexpr MTLPixelFormat kPlainFormat = MTLPixelFormatBGRA8Unorm, kVariantsFormat = MTLPixelFormatRGBA16Float;

// `bytes` patched in place; the path of the copy written, "" where the fixture holds no such states
inline std::string writeFacadePack(std::vector<uint8_t> &bytes)
{
    gm20b::PackHeader h = {};
    std::memcpy(&h, bytes.data(), sizeof h);
    if (harness::packKey(kPlainFormat) != kPlainKey)
        return "";
    const uint64_t tier0 = h.tier0[gm20b::PackFastKeys] / sizeof(gm20b::PackFastKey);
    auto *keys = reinterpret_cast<gm20b::PackFastKey *>(bytes.data() + h.section[gm20b::PackFastKeys].offset);
    for (const auto &[key, format] : {std::pair{kPlainKey, kPlainFormat}, std::pair{kVariantsKey, kVariantsFormat}}) {
        const uint64_t filed = gm20b::Pack::fnv(key, std::strlen(key));
        const auto mine = std::find_if(keys, keys + tier0, [&](const gm20b::PackFastKey &k) {
            return k.fast == filed;
        });
        if (mine == keys + tier0)
            return "";
        mine->fast = harness::fastKeyOfText(harness::packKey(format));
    }
    std::sort(keys, keys + tier0, [](const gm20b::PackFastKey &a, const gm20b::PackFastKey &b) {
        return a.fast < b.fast;
    });
    const std::string path = harness::dir() + "/pack_v34_facade.bin";
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    return path;
}

}  // namespace pack_fixture
