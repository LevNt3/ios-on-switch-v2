// SPDX-License-Identifier: MIT
#include "apps/hwtest/bench/compiler_draw.h"
#include "apps/hwtest/bench/compiler_input.h"
#include "apps/hwtest/bench/compiler_pixels.h"
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <string_view>

namespace bench::compiler {
namespace {
constexpr const char *backend[] = {"paired NAK, unsplit", "NVIDIA R32.7.6"};

std::string pixels(const Input &in, const Result &nak, const Result &nv)
{
    if (nak.pixels.size() != nv.pixels.size())
        return "different attachment counts";
    for (size_t i = 0; i < nak.pixels.size(); ++i) {
        const Attachment plane{i, i == in.colors.size(), width, height, in.samples};
        auto mismatch = difference(plane, nak.pixels[i], nv.pixels[i], backend[0], backend[1]);
        if (!mismatch.empty())
            return mismatch;
    }
    return {};
}

void timing(std::ostringstream &s, Result &r)
{
    std::sort(r.times.begin(), r.times.end());
    const auto a = r.times[49], b = r.times[50];
    s << r.times.front() << "/" << a + (b - a) / 2;
}

void describe(std::ostringstream &s, const gm20b::CapturedProgram &p)
{
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(p.image.data(), static_cast<CC_LONG>(p.image.size()), digest);
    s << p.id << " (image sha256 " << std::hex << std::setfill('0');
    for (uint8_t byte : digest)
        s << std::setw(2) << unsigned(byte);
    s << std::dec << ")";
}

bool compare(const Input &in, std::ostringstream &s)
{
    for (unsigned arm = 0; arm < 2; ++arm) {
        s << backend[arm] << " VS ";
        describe(s, in.program(arm, 0));
        s << " FS ";
        describe(s, in.program(arm, 1));
        s << "\n";
    }
    bool ok = true;
    for (size_t i = 0; i < in.seeds.size(); ++i) {
        Result arms[2];
        s << "seed " << in.seeds[i].number << " ";
        for (unsigned k = 0; k < 2; ++k) {
            const unsigned arm = (i + k) % 2;
            std::string why;
            if (!run(in, in.seeds[i], arm, i, arms[arm], why)) {
                s << backend[arm] << " failed: " << why;
                return false;
            }
        }
        auto difference = pixels(in, arms[0], arms[1]);
        const uint64_t full = uint64_t(width) * height * in.samples;
        const bool covered = arms[0].visible == full && arms[1].visible == full;
        const bool variation = i != 0 || !in.compositor() || (arms[0].varied && arms[1].varied);
        const bool wrote = arms[0].changed && arms[1].changed;
        // An edge seed can legitimately preserve every texel (GlowAlpha takes min with destination alpha).
        const bool exercised = covered && variation && (i != 0 || wrote);
        ok &= exercised && difference.empty();
        s << (difference.empty() ? (exercised ? "exact match" : "equal bytes, inconclusive coverage/write/variation")
                                 : difference)
          << "\n";
        for (unsigned arm = 0; arm < 2; ++arm) {
            s << "  " << backend[arm] << " visible " << arms[arm].visible << " changed color " << arms[arm].changed
              << " GPU ns min/median (100 draws) ";
            timing(s, arms[arm]);
            s << " GPC PLL kHz before/after " << arms[arm].clockBefore << "/" << arms[arm].clockAfter << "\n";
        }
    }
    return ok;
}
}  // namespace
}  // namespace bench::compiler

extern "C" int switch_compiler_compare(const char *key, const uint8_t *data, size_t n, char *message, size_t room)
{
    using namespace bench::compiler;
    Input input;
    std::ostringstream report;
    std::string why;
    bool ok = false;
    if (!key || !data) {
        report << "invalid 24B119 compiler comparison input: null key or data";
    } else if (n > 2 * 1024 * 1024) {
        report << "invalid 24B119 compiler comparison input: payload too large (" << n << " bytes)";
    } else if (!decode(std::string_view(reinterpret_cast<const char *>(data), n), key, input, why)) {
        report << "invalid 24B119 compiler comparison input: " << why;
    } else {
        ok = compare(input, report);
    }
    if (message && room)
        snprintf(message, room, "%s", report.str().c_str());
    return ok;
}
