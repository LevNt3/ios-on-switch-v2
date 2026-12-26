// SPDX-License-Identifier: MIT
// The functions a metallib lists, read by the facade itself (MetallibEntries.h over the AIR slice MetallibSlice.h picks), so
// a library and its functions need no m2v object until something only m2v answers is asked of them.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "MetallibEntries.h"
#include "MetallibSlice.h"

namespace gm20b {

// Metal's MTLFunctionType for a metallib TYPE tag (metal2vulkan-air container/mod.rs FunctionStage: 0 vertex, 1 fragment,
// 2 kernel or tile, 4 visible, 6 intersection, 7 mesh, 8 object); 0 for a tag Metal makes no function of by name here
// (3 a dynamic library's export, 5 a Core Image extern) or one not observed
constexpr uint32_t metalFunctionType(uint8_t tag)
{
    switch (tag) {
    case 0:
        return 1;
    case 1:
        return 2;
    case 2:
        return 3;
    case 4:
        return 5;
    case 6:
        return 6;
    case 7:
        return 7;
    case 8:
        return 8;
    default:
        return 0;
    }
}

struct MetallibFunctions {
    const uint8_t *slice = nullptr;
    size_t sliceBytes = 0;
    bool listed = false;                              // its whole function list read, which may name none
    std::unordered_map<std::string, uint32_t> types;  // each listed function's metalFunctionType (0: m2v answers it)
    std::unordered_map<std::string, uint8_t> tess;    // each patch function's TESS tag (MetallibEntries.h decodeTess)
    std::unordered_map<std::string, std::pair<size_t, size_t>> bitcode;  // slice offset and byte length per function
    std::map<std::string, std::array<uint8_t, 32>> airHashes;
    // In list order, as Metal's functionNames and externFunctionNames answer them (MetallibEntries.h kMetallibExternType)
    std::vector<std::string> names, externs;

    // False: no AIR slice Metal takes, or a function list this does not read
    bool read(const uint8_t *file, size_t length)
    {
        size_t at = 0, size = 0;
        *this = {};
        if (!switch_metal::airSlice(file, length, at, size))
            return false;
        const uint8_t *air = file + at;
        uint64_t bitcodeAt = 0, bitcodeBytes = 0;
        bool bitcodeSectionOk = false;
        if (size >= switch_metal::kMetallibHeaderBytes) {
            memcpy(&bitcodeAt, air + 72, 8);
            memcpy(&bitcodeBytes, air + 80, 8);
            bitcodeSectionOk = bitcodeAt <= size && bitcodeBytes <= size - bitcodeAt;
        }
        bool allHashed = true;
        const bool whole = switch_metal::forEachMetallibEntry(air, size, [&](const switch_metal::MetallibEntry &e) {
            types[e.name] = e.type ? metalFunctionType(*e.type) : 0;
            if (e.tess)
                tess[e.name] = *e.tess;
            if (bitcodeSectionOk && e.placed && e.bitcodeBytes && e.bitcodeOffset <= bitcodeBytes &&
                e.bitcodeBytes <= bitcodeBytes - e.bitcodeOffset)
                bitcode[e.name] = {size_t(bitcodeAt + e.bitcodeOffset), size_t(e.bitcodeBytes)};
            if (!e.name.empty() && e.hash)
                airHashes[e.name] = *e.hash;
            else
                allHashed = false;
            (e.type == switch_metal::kMetallibExternType ? externs : names).push_back(e.name);
            return true;
        });
        if (!whole) {
            *this = {};
            return false;
        }
        if (!allHashed)
            airHashes.clear();
        listed = true;
        slice = air;
        sliceBytes = size;
        return true;
    }

    // The function's MTLFunctionType; 0: not listed, or one m2v makes
    uint32_t type(const std::string &name) const
    {
        const auto found = types.find(name);
        return found == types.end() ? 0 : found->second;
    }

    bool lists(const std::string &name) const
    {
        return types.count(name) != 0;
    }

    // A Core Image extern (TYPE 5): Metal makes its function by name, which Core Image's filter link takes
    bool isExtern(const std::string &name) const
    {
        return std::find(externs.begin(), externs.end(), name) != externs.end();
    }
};

}  // namespace gm20b
