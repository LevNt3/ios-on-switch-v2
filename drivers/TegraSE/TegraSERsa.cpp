// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hardware RSA-512/1024/1536/2048 modular exponentiation on the T210B01 Security Engines (SE1/SE2).
//
// Register layout and big-integer word order:
//   - SE RSA represents modulus, exponent, DMA input, and SE_RSA_OUTPUT as arrays of 32-bit unsigned words
//     ordered least-significant word first (word 0 = bits [31:0]); in little-endian DMA memory that is a full
//     byte reversal of the big-endian input.
//   - Keytable writes select SE_RSA_KEYTABLE_ADDR first (INPUT_MODE=REG, KEY_SLOT, EXPMOD_SEL, WORD_ADDR)
//     and then commit via SE_RSA_KEYTABLE_DATA.
//   - Output uses SE_CONFIG DST=RSA_REG (4) for direct register readback from SE_RSA_OUTPUT (0x428..0x524)
//     with zero output DMA; input uses the engine's pre-held 256-byte inline bounce buffer (kSmallIn).
#include <IOKit/IOLib.h>
#include <string.h>
#include "TegraSE.h"
#include "TegraSERsa.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"

namespace tegra_se {
namespace {

enum : uint32_t {
    kRegConfig = 0x014,
    kRegRsaConfig = 0x400,
    kRegRsaKeySize = 0x404,
    kRegRsaExpSize = 0x408,
    kRegRsaPerkey = 0x40c,
    kRegRsaKeyAccess = 0x410,
    kRegRsaKeytableAddr = 0x420,
    kRegRsaKeytableData = 0x424,
    kRegRsaOutput = 0x428,
};

constexpr unsigned kRsaSlots = 2;
constexpr unsigned kMaxRsaBytes = 256;
constexpr unsigned kMaxRsaWords = kMaxRsaBytes / 4;
constexpr uint32_t kRsaAccessUpdateUse = 0x6u;  // bit 1 = KEYUPDATE, bit 2 = KEYUSE
constexpr uint32_t kConfigRsaToReg = (4u << 12) | (4u << 2);

struct RsaSlot {
    uint32_t mod[kMaxRsaWords];
    uint32_t exp[kMaxRsaWords];
    unsigned modWords;
    unsigned expWords;
    uint64_t used;
};

struct RsaEngine {
    uint8_t slotsUsable;
    bool ready;
    uint64_t clock;
    RsaSlot slots[kRsaSlots];
};

RsaEngine gRsa[kRsaEngines];

// Deterministic 2048-bit semiprime KAT vector (e = 65537, out = msg^e mod mod).
constexpr uint8_t kRsaKatExp[3] = {0x01, 0x00, 0x01};
constexpr uint8_t kRsaKatMod[256] = {
    0xac, 0x9c, 0xda, 0xb6, 0xe3, 0x52, 0x17, 0xdf, 0xb8, 0x99, 0x01, 0x48, 0xa1, 0x3b, 0xee, 0x8e, 0xbb, 0x85, 0x21,
    0x80, 0x47, 0x01, 0xb5, 0xb8, 0x08, 0xb7, 0x60, 0xe2, 0x95, 0x6a, 0x03, 0x37, 0x1e, 0x69, 0x7e, 0x34, 0x96, 0x8b,
    0xc0, 0xd8, 0x2c, 0xa6, 0x76, 0x94, 0x4b, 0x5c, 0x60, 0x91, 0xc1, 0x7f, 0xbc, 0x6b, 0x24, 0xb0, 0x48, 0x91, 0x07,
    0x5c, 0xee, 0xc7, 0xed, 0xa2, 0x5f, 0xdf, 0xc3, 0xf8, 0xa8, 0x02, 0xb3, 0x28, 0xa3, 0x08, 0x36, 0x4d, 0x2d, 0xf5,
    0x53, 0x37, 0xe0, 0x80, 0x67, 0x7d, 0x5b, 0xe7, 0x5f, 0xee, 0xef, 0x5f, 0x19, 0x07, 0xf0, 0x48, 0xa0, 0x9a, 0x68,
    0xea, 0x1e, 0xe0, 0xe9, 0xec, 0x40, 0x67, 0xd2, 0x23, 0x5b, 0x0f, 0x0a, 0xde, 0xb0, 0xbb, 0x87, 0x8c, 0x50, 0x56,
    0xb9, 0xfa, 0x14, 0xaa, 0xbe, 0x95, 0x3e, 0xc6, 0xa7, 0xab, 0xba, 0x72, 0xb6, 0x9a, 0x1d, 0x73, 0xf1, 0x50, 0x7b,
    0xbc, 0x3d, 0x4f, 0xd0, 0x2c, 0x2e, 0x78, 0x63, 0x72, 0xdd, 0x41, 0xc4, 0x7c, 0x19, 0xb0, 0xdd, 0xf1, 0xbf, 0xed,
    0x8b, 0xf4, 0x75, 0x86, 0x29, 0x95, 0xef, 0x9e, 0xab, 0x9e, 0x1a, 0x43, 0x36, 0x50, 0x30, 0xab, 0xb6, 0xec, 0x12,
    0xa5, 0x9f, 0xa3, 0x55, 0x3d, 0x2d, 0x14, 0x0a, 0x0e, 0xe2, 0x21, 0x47, 0x67, 0x2e, 0x62, 0x23, 0x54, 0xa9, 0x2a,
    0x11, 0x4e, 0xc0, 0x3f, 0x28, 0xd1, 0xa6, 0x4d, 0x58, 0x51, 0x0e, 0xc9, 0xdc, 0xb5, 0xe9, 0xc0, 0x21, 0xb3, 0x2a,
    0x22, 0x18, 0x47, 0x61, 0xf9, 0x80, 0x76, 0x20, 0x03, 0x1e, 0x10, 0x06, 0xe9, 0x3b, 0x4d, 0xfe, 0x66, 0xca, 0x1b,
    0x18, 0xb9, 0x58, 0xfd, 0x0b, 0xc0, 0xf8, 0x49, 0xde, 0x57, 0x8e, 0x76, 0xeb, 0x3a, 0x2f, 0xfd, 0x16, 0x36, 0x19,
    0x87, 0x05, 0x3d, 0xd5, 0x61, 0x92, 0x4d, 0x5f, 0xeb,
};
constexpr uint8_t kRsaKatMsg[256] = {
    0x2c, 0x49, 0x67, 0x92, 0x49, 0x7f, 0x1b, 0x62, 0xc3, 0xe4, 0xc0, 0xa4, 0x2e, 0x25, 0x6a, 0x0d, 0x2e, 0x2e, 0x16,
    0x0a, 0x39, 0xd1, 0xaa, 0xad, 0x1e, 0xf9, 0x8c, 0x95, 0x6a, 0xce, 0x14, 0x41, 0x81, 0x0d, 0x74, 0x6d, 0xb1, 0x97,
    0x76, 0xca, 0x06, 0x96, 0xa2, 0x9e, 0x83, 0x26, 0xc2, 0x8f, 0x2f, 0xe2, 0xac, 0x81, 0xcf, 0x13, 0xe0, 0x12, 0xa8,
    0x43, 0xcf, 0x14, 0xc9, 0x85, 0xfe, 0x1f, 0x58, 0x51, 0xb1, 0xfe, 0x2d, 0xf6, 0x2f, 0x0c, 0x83, 0x52, 0xea, 0x21,
    0x71, 0xda, 0x10, 0x18, 0x04, 0x05, 0x33, 0x7e, 0x59, 0x9e, 0x69, 0x5a, 0xd5, 0x3d, 0xbe, 0x4c, 0xfb, 0xb4, 0x4d,
    0x07, 0xec, 0xe1, 0xba, 0xd6, 0x38, 0x5b, 0x2f, 0x5b, 0x6c, 0x71, 0x43, 0x7d, 0x76, 0xa4, 0xd7, 0xb1, 0x5f, 0x02,
    0x22, 0x01, 0xff, 0xdc, 0xa5, 0x6e, 0x1d, 0x18, 0x1e, 0x7a, 0x30, 0xb7, 0x75, 0xe9, 0x39, 0xdf, 0x39, 0x82, 0xbe,
    0xfc, 0x57, 0x5a, 0x9e, 0x75, 0x21, 0x0c, 0x77, 0x45, 0xbe, 0x00, 0xdc, 0x49, 0x4f, 0x65, 0x47, 0x30, 0xe2, 0x84,
    0x73, 0x70, 0xa2, 0x02, 0xcb, 0x92, 0x56, 0x8d, 0x54, 0xd5, 0x21, 0xe6, 0x97, 0x1b, 0xab, 0x36, 0xa4, 0xe1, 0x9f,
    0x50, 0x95, 0x8e, 0x19, 0xf7, 0x80, 0xc9, 0x4a, 0x3a, 0xff, 0x96, 0x70, 0x08, 0x9f, 0x43, 0x9e, 0x2d, 0xa2, 0x5c,
    0xaa, 0xda, 0xe2, 0x98, 0xd2, 0x69, 0x6d, 0x88, 0xbb, 0x69, 0xbc, 0x98, 0x73, 0x8f, 0x9f, 0x4a, 0xf0, 0x03, 0x1e,
    0xe9, 0x49, 0xe8, 0xc2, 0xed, 0x3c, 0xa7, 0xc6, 0x1e, 0xe9, 0xf4, 0x66, 0x52, 0xa6, 0x36, 0x2b, 0x35, 0x19, 0x26,
    0x84, 0x82, 0xec, 0xd3, 0xbc, 0x98, 0x24, 0x60, 0x08, 0x66, 0x9a, 0xfb, 0xbf, 0x9a, 0x65, 0x22, 0x57, 0x38, 0x09,
    0x48, 0x8e, 0x43, 0x88, 0xd5, 0x88, 0x75, 0xd7, 0xd8,
};
constexpr uint8_t kRsaKatOut[256] = {
    0x97, 0x11, 0xa9, 0x61, 0x88, 0xa4, 0xbc, 0xcd, 0x19, 0x6f, 0xbc, 0xf9, 0xb3, 0x70, 0xe8, 0x58, 0x5c, 0x31, 0xa8,
    0x8c, 0xfe, 0x41, 0x1b, 0xbe, 0xc7, 0x83, 0xb4, 0x42, 0xcf, 0xc8, 0xaa, 0xa1, 0xf2, 0x0c, 0xa5, 0x27, 0x9c, 0x81,
    0x8d, 0x40, 0xf7, 0x5f, 0x88, 0x1e, 0xa3, 0x50, 0xfd, 0xbc, 0xc2, 0x8e, 0x3e, 0xdf, 0x2a, 0x21, 0xe9, 0xd2, 0x6a,
    0xca, 0xb8, 0xe5, 0x3b, 0x35, 0x0d, 0x4a, 0x1c, 0xe5, 0x38, 0xca, 0x84, 0xa7, 0x1e, 0x6e, 0x04, 0x46, 0x60, 0x6c,
    0x27, 0x20, 0x2a, 0xb9, 0x06, 0x47, 0x39, 0xef, 0x30, 0x3c, 0x8a, 0x4e, 0x2c, 0xd8, 0xf1, 0x4e, 0xeb, 0xe0, 0x7f,
    0x16, 0x41, 0x05, 0xc5, 0xb2, 0x22, 0xd6, 0xf4, 0xc7, 0x56, 0xf0, 0x96, 0xc8, 0x37, 0x23, 0x16, 0x95, 0x61, 0x14,
    0x17, 0x76, 0xd8, 0x96, 0x43, 0x38, 0xe6, 0x69, 0x7c, 0x44, 0xd3, 0x37, 0xb0, 0xde, 0xc0, 0x1a, 0xb0, 0x46, 0x7f,
    0x85, 0x9c, 0xab, 0x0d, 0xff, 0x86, 0x6a, 0xbc, 0x5f, 0xc0, 0x58, 0x37, 0xfc, 0xca, 0x78, 0x55, 0x51, 0xfb, 0x8f,
    0x90, 0xfe, 0x67, 0x96, 0x14, 0x3a, 0xb5, 0xf4, 0x32, 0x31, 0x03, 0xc4, 0xe7, 0x0d, 0x89, 0x44, 0x83, 0x75, 0xea,
    0xe4, 0xc7, 0xc5, 0x09, 0xb2, 0x80, 0xbe, 0xe6, 0xc0, 0x3d, 0x41, 0x75, 0x46, 0xfe, 0x40, 0x7a, 0x82, 0xfd, 0x71,
    0x33, 0xff, 0xf0, 0x28, 0xf8, 0x36, 0x9a, 0x47, 0x41, 0x11, 0x33, 0xe3, 0x74, 0xb3, 0x07, 0xae, 0x0d, 0xf4, 0xb3,
    0xaf, 0xd4, 0xd5, 0x78, 0x86, 0x75, 0xce, 0x91, 0x6a, 0x0c, 0x4c, 0x81, 0x06, 0xa9, 0xaf, 0x0f, 0xf4, 0x26, 0x90,
    0xa3, 0x54, 0x39, 0x70, 0x50, 0x46, 0x45, 0x97, 0x82, 0x10, 0xb4, 0x49, 0x50, 0xff, 0x80, 0x62, 0x87, 0x52, 0xde,
    0x2d, 0xf3, 0xd2, 0x16, 0x00, 0xcd, 0x4d, 0x0d, 0xb2,
};

uint32_t rsaAddr(unsigned slot, bool modulus, unsigned word)
{
    return (slot << 7) | (modulus ? (1u << 6) : 0u) | (word & 0x3fu);
}

void writeKeyWords(volatile uint8_t *regs, unsigned slot, bool modulus, const uint32_t *words, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        switch_mmio_write32(regs, kRegRsaKeytableAddr, rsaAddr(slot, modulus, i));
        switch_mmio_write32(regs, kRegRsaKeytableData, words[i]);
    }
}

void zeroKeyWords(volatile uint8_t *regs, unsigned slot, bool modulus, unsigned from, unsigned to)
{
    for (unsigned i = from; i < to; ++i) {
        switch_mmio_write32(regs, kRegRsaKeytableAddr, rsaAddr(slot, modulus, i));
        switch_mmio_write32(regs, kRegRsaKeytableData, 0u);
    }
}

void beToWords(const uint8_t *src, size_t len, uint32_t *words, unsigned wordCount)
{
    memset(words, 0, static_cast<size_t>(wordCount) * sizeof(uint32_t));
    for (size_t i = 0; i < len; ++i) {
        const size_t pos = len - 1u - i;
        words[pos / 4u] |= static_cast<uint32_t>(src[i]) << (8u * (pos % 4u));
    }
}

bool isModulusValid(const uint8_t *mod, size_t modBytes)
{
    if (modBytes != 64 && modBytes != 128 && modBytes != 192 && modBytes != 256)
        return false;
    // Hardware Montgomery multiplication requires an odd modulus > 1.
    if ((mod[modBytes - 1u] & 1u) == 0u)
        return false;
    bool gtOne = (mod[modBytes - 1u] > 1u);
    for (size_t i = 0; i + 1u < modBytes && !gtOne; ++i)
        gtOne = mod[i] != 0u;
    return gtOne;
}

int compareBe(const uint8_t *a, size_t aLen, const uint8_t *b, size_t bLen)
{
    const size_t n = aLen > bLen ? aLen : bLen;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t av = (i + aLen >= n) ? a[i + aLen - n] : 0u;
        const uint8_t bv = (i + bLen >= n) ? b[i + bLen - n] : 0u;
        if (av != bv)
            return av < bv ? -1 : 1;
    }
    return 0;
}

int selectSlot(RsaEngine &st, volatile uint8_t *regs, const uint32_t *modW, unsigned modWords, const uint32_t *expW,
               unsigned expWords, bool wipeExp)
{
    int victim = -1;
    uint64_t oldest = ~0ULL;
    for (unsigned s = 0; s < kRsaSlots; ++s) {
        if (!(st.slotsUsable & (1u << s)))
            continue;
        RsaSlot &slot = st.slots[s];
        if (!wipeExp && slot.modWords == modWords && slot.expWords == expWords &&
            memcmp(slot.mod, modW, static_cast<size_t>(modWords) * 4u) == 0 &&
            memcmp(slot.exp, expW, static_cast<size_t>(expWords) * 4u) == 0) {
            slot.used = ++st.clock;
            return static_cast<int>(s);
        }
        if (slot.used < oldest) {
            oldest = slot.used;
            victim = static_cast<int>(s);
        }
    }
    if (victim < 0)
        return -1;
    const unsigned s = static_cast<unsigned>(victim);
    RsaSlot &slot = st.slots[s];
    const bool sameMod = slot.modWords == modWords && memcmp(slot.mod, modW, static_cast<size_t>(modWords) * 4u) == 0;
    if (!sameMod) {
        writeKeyWords(regs, s, true, modW, modWords);
        if (slot.modWords > modWords)
            zeroKeyWords(regs, s, true, modWords, slot.modWords);
        memcpy(slot.mod, modW, static_cast<size_t>(modWords) * 4u);
        slot.modWords = modWords;
    }
    writeKeyWords(regs, s, false, expW, expWords);
    if (slot.expWords > expWords)
        zeroKeyWords(regs, s, false, expWords, slot.expWords);
    if (wipeExp) {
        bzero(slot.exp, sizeof slot.exp);
        slot.expWords = 0;
        slot.used = 0;
    } else {
        memcpy(slot.exp, expW, static_cast<size_t>(expWords) * 4u);
        slot.expWords = expWords;
        slot.used = ++st.clock;
    }
    return victim;
}

void rsaOff(unsigned engine, const char *name, const char *what)
{
    if (!__atomic_exchange_n(&gRsa[engine].ready, false, __ATOMIC_ACQ_REL))
        return;
    IOLog("TegraSE: %s RSA off for this boot: %s\n", name, what && what[0] ? what : "operation error");
}

int modexpLocked(const RsaExecContext &ctx, const uint32_t *modW, unsigned modWords, const uint32_t *expW,
                 unsigned expWords, const uint8_t *in, size_t inBytes, uint8_t *out, bool wipeExp, bool disableOnError)
{
    const size_t modBytes = static_cast<size_t>(modWords) * 4u;
    RsaEngine &st = gRsa[ctx.engine];
    const int slot = selectSlot(st, ctx.regs, modW, modWords, expW, expWords, wipeExp);
    if (slot < 0)
        return -1;

    memset(ctx.smallInVa, 0, modBytes);
    for (size_t i = 0; i < inBytes; ++i)
        ctx.smallInVa[inBytes - 1u - i] = in[i];
    ctx.inListVa[0] = 0;
    ctx.inListVa[1] = ctx.smallInPa;
    ctx.inListVa[2] = static_cast<uint32_t>(modBytes);
    switch_dcache_clean_lines(ctx.smallInVa, modBytes);
    switch_dcache_clean_lines(ctx.inListVa, 12);

    switch_mmio_write32(ctx.regs, kRegConfig, kConfigRsaToReg);
    switch_mmio_write32(ctx.regs, kRegRsaConfig, static_cast<uint32_t>(slot) << 24);
    switch_mmio_write32(ctx.regs, kRegRsaKeySize, static_cast<uint32_t>((modBytes / 64u) - 1u));
    switch_mmio_write32(ctx.regs, kRegRsaExpSize, expWords);

    const bool ok = rsaRunOp(ctx.engine, ctx.inListPa, 0u);
    const bool stillUp = rsaEngineIsUp(ctx.engine);
    if (stillUp)
        bzero(ctx.smallInVa, modBytes);

    if (wipeExp && stillUp) {
        zeroKeyWords(ctx.regs, static_cast<unsigned>(slot), false, 0, expWords);
        bzero(st.slots[slot].exp, sizeof st.slots[slot].exp);
        st.slots[slot].expWords = 0;
        st.slots[slot].used = 0;
    }

    if (!ok) {
        if (disableOnError && stillUp)
            rsaOff(ctx.engine, ctx.name, ctx.why);
        return -1;
    }

    for (unsigned i = 0; i < modWords; ++i) {
        const uint32_t word = switch_mmio_read32(ctx.regs, kRegRsaOutput + 4u * i);
        const size_t off = static_cast<size_t>(modWords - 1u - i) * 4u;
        out[off + 0u] = static_cast<uint8_t>(word >> 24);
        out[off + 1u] = static_cast<uint8_t>(word >> 16);
        out[off + 2u] = static_cast<uint8_t>(word >> 8);
        out[off + 3u] = static_cast<uint8_t>(word);
    }
    return 0;
}

}  // namespace

void rsaProbeEngine(unsigned engine, volatile uint8_t *regs)
{
    if (engine >= kRsaEngines)
        return;
    RsaEngine &st = gRsa[engine];
    bzero(&st, sizeof st);
    const uint32_t perkey = switch_mmio_read32(regs, kRegRsaPerkey);
    for (unsigned s = 0; s < kRsaSlots; ++s) {
        const uint32_t access = switch_mmio_read32(regs, kRegRsaKeyAccess + 4u * s);
        if ((perkey & (1u << s)) && (access & kRsaAccessUpdateUse) == kRsaAccessUpdateUse)
            st.slotsUsable |= static_cast<uint8_t>(1u << s);
    }
}

void rsaWipeEngine(unsigned engine, volatile uint8_t *regs)
{
    if (engine >= kRsaEngines || !regs)
        return;
    RsaEngine &st = gRsa[engine];
    __atomic_store_n(&st.ready, false, __ATOMIC_RELEASE);
    for (unsigned s = 0; s < kRsaSlots; ++s) {
        if (!(st.slotsUsable & (1u << s)))
            continue;
        zeroKeyWords(regs, s, false, 0, kMaxRsaWords);
        zeroKeyWords(regs, s, true, 0, kMaxRsaWords);
        bzero(&st.slots[s], sizeof st.slots[s]);
    }
}

void rsaInvalidateCache(unsigned engine)
{
    if (engine >= kRsaEngines)
        return;
    bzero(gRsa[engine].slots, sizeof gRsa[engine].slots);
    gRsa[engine].clock = 0;
}

bool rsaEngineReady(unsigned engine)
{
    return engine < kRsaEngines && __atomic_load_n(&gRsa[engine].ready, __ATOMIC_ACQUIRE);
}

bool rsaAnyEngineReady()
{
    for (unsigned i = 0; i < kRsaEngines; ++i) {
        if (rsaEngineReady(i))
            return true;
    }
    return false;
}

bool rsaRunKat(unsigned engine, const char *name)
{
    if (engine >= kRsaEngines)
        return false;
    RsaEngine &st = gRsa[engine];
    __atomic_store_n(&st.ready, false, __ATOMIC_RELEASE);
    if (!st.slotsUsable) {
        IOLog("TegraSE: %s RSA off for this boot: no EL1-writable RSA keyslot\n", name);
        return false;
    }
    uint8_t out[256] = {};
    const int rc = tegra_se_rsa_modexp_flags(kRsaKatMod, sizeof kRsaKatMod, kRsaKatExp, sizeof kRsaKatExp, kRsaKatMsg,
                                             sizeof kRsaKatMsg, out, sizeof out, TEGRA_SE_RSA_WIPE_EXPONENT);
    const bool ok = (rc == 0) && (memcmp(out, kRsaKatOut, sizeof kRsaKatOut) == 0);
    bzero(out, sizeof out);
    if (!ok) {
        if (rsaEngineIsUp(engine))
            IOLog("TegraSE: %s RSA-2048 KAT failed, RSA off on this engine\n", name);
        return false;
    }
    __atomic_store_n(&st.ready, true, __ATOMIC_RELEASE);
    return true;
}

}  // namespace tegra_se

extern "C" int tegra_se_rsa_modexp_flags(const uint8_t *mod, size_t modBytes, const uint8_t *exp, size_t expBytes,
                                         const uint8_t *in, size_t inBytes, uint8_t *out, size_t outBytes,
                                         uint32_t flags)
{
    if ((flags & ~TEGRA_SE_RSA_WIPE_EXPONENT) != 0u || !mod || !exp || !in || !out || outBytes != modBytes ||
        !tegra_se::isModulusValid(mod, modBytes))
        return -1;
    if (!inBytes || inBytes > modBytes || !expBytes || expBytes > modBytes)
        return -1;
    while (expBytes > 0 && *exp == 0) {
        ++exp;
        --expBytes;
    }
    if (!expBytes)
        return -1;
    if (tegra_se::compareBe(in, inBytes, mod, modBytes) >= 0)
        return -1;

    const bool isForced = tegra_se::rsaIsForced();
    if ((!isForced && (!tegra_se::rsaIsReady() || !tegra_se::rsaAnyEngineReady())) || !tegra_se::rsaCanSleep())
        return -1;

    const unsigned modWords = static_cast<unsigned>(modBytes / 4u);
    const unsigned expWords = static_cast<unsigned>((expBytes + 3u) / 4u);
    uint32_t modW[tegra_se::kMaxRsaWords];
    uint32_t expW[tegra_se::kMaxRsaWords];
    tegra_se::beToWords(mod, modBytes, modW, modWords);
    tegra_se::beToWords(exp, expBytes, expW, expWords);

    tegra_se::RsaExecContext ctx = {};
    int rc = -1;
    if (tegra_se::rsaAcquire(isForced, &ctx)) {
        rc = tegra_se::modexpLocked(ctx, modW, modWords, expW, expWords, in, inBytes, out,
                                    (flags & TEGRA_SE_RSA_WIPE_EXPONENT) != 0u, !isForced);
        tegra_se::rsaRelease(ctx.engine);
    }
    bzero(modW, sizeof modW);
    bzero(expW, sizeof expW);
    return rc;
}

extern "C" int tegra_se_rsa_modexp(const uint8_t *mod, size_t modBytes, const uint8_t *exp, size_t expBytes,
                                   const uint8_t *in, size_t inBytes, uint8_t *out, size_t outBytes)
{
    return tegra_se_rsa_modexp_flags(mod, modBytes, exp, expBytes, in, inBytes, out, outBytes, 0u);
}
