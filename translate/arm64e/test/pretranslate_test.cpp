// Offline translation of whole slices on small signed Mach-Os built here: stub placement in the segment's tail and in
// dead PAC checks, the marker, re-signing, the fallbacks, and the verifier catching what it must.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "../macho/codesign.h"
#include "../macho/pretranslate.h"
#include "../macho/stub_split.h"
}

namespace {

constexpr uint32_t kRet = 0xD65F03C0;
constexpr uint32_t kRetab = 0xD65F0FFF;
constexpr uint32_t kPacibsp = 0xD503237F;
constexpr uint32_t kAutibsp = 0xD50323FF;
constexpr uint32_t kStpFp = 0xA9BF7BFD;    // stp x29, x30, [sp, #-16]!
constexpr uint32_t kLdpFp = 0xA8C17BFD;    // ldp x29, x30, [sp], #16
constexpr uint32_t kLdaddal = 0xF8E20003;  // ldaddal x2, x3, [x0]
constexpr uint32_t kCasal = 0xC8E1FC02;    // casal x1, x2, [x0]
constexpr uint32_t kAdd = 0x8B020020;      // add x0, x1, x2
constexpr uint32_t kLdadd30 = 0xB83E0003;  // ldadd w30, w3, [x0]
constexpr uint32_t kUcvtf30 = 0x1EE303C0;  // ucvtf h0, w30
constexpr uint32_t kSeg = 0x4000;
constexpr uint32_t kTextOff = 0x1000;
constexpr uint64_t kBase = 0x100000000;

struct Spec {
    uint32_t cpusubtype = 0x80000002u;  // arm64e, PAC ABI
    std::vector<uint32_t> code;         // __text at kTextOff
    std::vector<uint32_t> starts;       // function starts, word indices
    uint32_t text_words = 0;            // __text size in words (0: code.size())
    bool sign = true;
    uint32_t reserved = 0;
    int fips = 0;  // 1: __TEXT,__fips_hmacs holds the MAC of __text (macho/fips.h); 2: a stale one
};

constexpr uint32_t kFipsOff = 0x800;

void put32(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
    memcpy(&b[at], &v, 4);
}

void put64(std::vector<uint8_t> &b, size_t at, uint64_t v)
{
    memcpy(&b[at], &v, 8);
}

void putbe32(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        b[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}

uint32_t get32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

void name16(std::vector<uint8_t> &b, size_t at, const char *n)
{
    memcpy(&b[at], n, strlen(n));
}

// __TEXT (0x4000: __text, and __fips_hmacs before it with s.fips), __LINKEDIT (function starts, then an ad hoc
// SHA-256 signature).
void write_linkedit_cmd(std::vector<uint8_t> &b, size_t &at)
{
    put32(b, at, 0x19);
    put32(b, at + 4, 72);
    name16(b, at + 8, "__LINKEDIT");
    put64(b, at + 24, kBase + kSeg);
    put64(b, at + 32, kSeg);
    put64(b, at + 40, kSeg);
    put64(b, at + 48, b.size() - kSeg);
    put32(b, at + 56, 1);
    put32(b, at + 60, 1);
    at += 72;
}

void write_adhoc_sig(std::vector<uint8_t> &b, size_t at, uint32_t sig_off, uint32_t sig_len, uint32_t cd_len,
                     uint32_t hash_off, uint32_t ident_off, uint32_t pages, char ident_ch)
{
    put32(b, at, 0x1D);
    put32(b, at + 4, 16);
    put32(b, at + 8, sig_off);
    put32(b, at + 12, sig_len);
    putbe32(b, sig_off, 0xFADE0CC0);
    putbe32(b, sig_off + 4, sig_len);
    putbe32(b, sig_off + 8, 1);
    putbe32(b, sig_off + 16, 20);
    const size_t cd = sig_off + 20;
    putbe32(b, cd, 0xFADE0C02);
    putbe32(b, cd + 4, cd_len);
    putbe32(b, cd + 8, 0x20400);
    putbe32(b, cd + 12, 2);
    putbe32(b, cd + 16, hash_off);
    putbe32(b, cd + 20, ident_off);
    putbe32(b, cd + 28, pages);
    putbe32(b, cd + 32, sig_off);
    b[cd + 36] = 32;
    b[cd + 37] = 2;
    b[cd + 39] = 12;
    b[cd + ident_off] = static_cast<uint8_t>(ident_ch);
    uint8_t h[A64X_CDHASH_SIZE];
    EXPECT_EQ(a64x_cs_rehash(b.data(), b.size(), sig_off, sig_len, h, nullptr, 0), 0);
}

std::vector<uint8_t> build(const Spec &s)
{
    const uint32_t text_cmd = s.fips ? 232 : 152;
    const uint32_t ncmds = s.sign ? 4 : 3, sizeofcmds = text_cmd + 72 + 16 + (s.sign ? 16 : 0);
    const uint32_t fs_off = kSeg, sig_off = kSeg + 0x100, ident_off = 88, hash_off = ident_off + 2;
    const uint32_t pages = (sig_off + 4095) / 4096, cd_len = hash_off + 32 * pages, sig_len = 20 + cd_len;
    std::vector<uint8_t> b(sig_off + (s.sign ? sig_len : 0), 0);
    put32(b, 0, 0xFEEDFACF);
    put32(b, 4, 0x0100000C);
    put32(b, 8, s.cpusubtype);
    put32(b, 12, 6);  // MH_DYLIB
    put32(b, 16, ncmds);
    put32(b, 20, sizeofcmds);
    put32(b, 28, s.reserved);
    size_t at = 32;
    put32(b, at, 0x19);
    put32(b, at + 4, text_cmd);
    name16(b, at + 8, "__TEXT");
    put64(b, at + 24, kBase);
    put64(b, at + 32, kSeg);
    put64(b, at + 48, kSeg);
    put32(b, at + 56, 5);
    put32(b, at + 60, 5);
    put32(b, at + 64, s.fips ? 2 : 1);
    if (s.fips) {
        name16(b, at + 72, "__fips_hmacs");
        name16(b, at + 88, "__TEXT");
        put64(b, at + 104, kBase + kFipsOff);
        put64(b, at + 112, A64X_FIPS_MAC_SIZE);
        put32(b, at + 120, kFipsOff);
        at += 80;
    }
    name16(b, at + 72, "__text");
    name16(b, at + 88, "__TEXT");
    const uint32_t words = s.text_words ? s.text_words : static_cast<uint32_t>(s.code.size());
    put64(b, at + 104, kBase + kTextOff);
    put64(b, at + 112, 4ull * words);
    put32(b, at + 120, kTextOff);
    put32(b, at + 124, 2);
    put32(b, at + 136, 0x80000400);
    at += 152;
    write_linkedit_cmd(b, at);
    std::vector<uint8_t> fs;
    uint64_t last = kBase;
    for (uint32_t k : s.starts) {
        uint64_t addr = kBase + kTextOff + 4ull * k, d = addr - last;
        last = addr;
        do {
            uint8_t byte = d & 0x7F;
            d >>= 7;
            fs.push_back(static_cast<uint8_t>(byte | (d ? 0x80 : 0)));
        } while (d);
    }
    memcpy(&b[fs_off], fs.data(), fs.size());
    put32(b, at, 0x26);
    put32(b, at + 4, 16);
    put32(b, at + 8, fs_off);
    put32(b, at + 12, static_cast<uint32_t>(fs.size() + 1));
    at += 16;
    for (size_t i = 0; i < s.code.size(); i++)
        put32(b, kTextOff + 4 * i, s.code[i]);
    if (s.fips)
        a64x_fips_mac(&b[kTextOff], 4ull * words, &b[kFipsOff]);
    if (s.fips == 2)
        b[kFipsOff] ^= 1;
    if (!s.sign)
        return b;
    write_adhoc_sig(b, at, sig_off, sig_len, cd_len, hash_off, ident_off, pages, 't');
    return b;
}

struct Result {
    std::vector<uint8_t> in, out;
    a64x_macho m{};
    a64x_pt_result r{};
    a64x_pt_check v{};
    long verified = -2;
    char err[256] = {};
};

void run(const Spec &s, Result &x)
{
    x.in = build(s);
    x.out.assign(x.in.size(), 0);
    ASSERT_EQ(a64x_macho_parse(x.in.data(), x.in.size(), &x.m, x.err, sizeof(x.err)), 0) << x.err;
    ASSERT_EQ(a64x_pretranslate(&x.m, x.out.data(), &x.r, x.err, sizeof(x.err)), 0) << x.err;
    if (x.r.status == A64X_PT_TRANSLATED)
        x.verified = a64x_pt_verify(&x.m, x.out.data(), &x.v, x.err, sizeof(x.err));
}

void run_opt(const Spec &s, Result &x, uint64_t clone_budget_bytes = 0)
{
    x.in = build(s);
    x.out.assign(x.in.size(), 0);
    ASSERT_EQ(a64x_macho_parse(x.in.data(), x.in.size(), &x.m, x.err, sizeof(x.err)), 0) << x.err;
    a64x_pt_opts opts{};
    opts.optimize = true;
    opts.require_adhoc_cs = true;
    opts.clone_budget_bytes = clone_budget_bytes;
    ASSERT_EQ(a64x_pretranslate_opts(&x.m, x.out.data(), &opts, &x.r, x.err, sizeof(x.err)), 0) << x.err;
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    x.verified = a64x_pt_verify(&x.m, x.out.data(), &x.v, x.err, sizeof(x.err));
}

uint32_t text(const Result &x, size_t k)
{
    return get32(x.out.data() + kTextOff + 4 * k);
}

uint64_t target(uint32_t w, uint64_t pc)
{
    return pc + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4);
}

// f0: x30 dead at its LDADDAL (reloaded by the ldp); f1: x30 live at its CASAL (its RET reads it); f2: a dead LR check.
Spec typical()
{
    Spec s;
    s.code = {kPacibsp,   kStpFp,     kLdaddal,   kLdpFp,     kRetab,  // f0: 0..4
              kCasal,     kRet,                                        // f1: 5..6
              kAutibsp,   0xCA1E07D0, 0xB6F00050, 0xD4388E20, kRet,    // f2: 7..11
              0x1FFFFFFF, 0,          0x3FFFFFFF, 0};                  // a mask table: 12..15
    s.starts = {0, 5, 7};
    return s;
}

TEST(Pretranslate, PlacesStubsInTheTailAndMarksAndSigns)
{
    Result x;
    run(typical(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 2) << x.err;
    EXPECT_EQ(get32(x.out.data() + 28), A64X_PRETRANSLATED);
    EXPECT_EQ(text(x, 0), kPacibsp);
    EXPECT_EQ(text(x, 4), kRet);
    uint64_t tail_lo, tail_hi;
    a64x_pt_tail(&x.m, &tail_lo, &tail_hi);
    const uint64_t site0 = kTextOff + 8, site1 = kTextOff + 20;
    EXPECT_EQ(text(x, 2) & 0xFC000000u, 0x94000000u) << "x30 dead: BL to a shared stub";
    EXPECT_EQ(text(x, 5) & 0xFC000000u, 0x14000000u) << "x30 live: B to its own stub";
    for (uint64_t site : {site0, site1}) {
        uint64_t t = target(get32(x.out.data() + site), site);
        EXPECT_GE(t, tail_lo);
        EXPECT_LT(t, tail_hi);
    }
    EXPECT_EQ(text(x, 7), kRet) << "dead LR check before RET hoists RET into slot 0";
    EXPECT_EQ(text(x, 12), 0x1FFFFFFFu) << "a table between zero words is data";
    EXPECT_EQ(x.r.shared_sites, 1u);
    EXPECT_EQ(x.r.dead_checks, 1u);
    uint8_t h[A64X_CDHASH_SIZE];
    uint64_t so, ss;
    ASSERT_EQ(a64x_cs_find(x.out.data(), x.out.size(), &so, &ss), 0);
    EXPECT_EQ(a64x_cs_check(x.out.data(), x.out.size(), so, ss, h, x.err, sizeof(x.err)), 0) << x.err;
    EXPECT_EQ(memcmp(h, x.r.cdhash_out, sizeof(h)), 0);
    EXPECT_NE(memcmp(x.r.cdhash_in, x.r.cdhash_out, sizeof(h)), 0);
}

// An address of the end of __text (here an ADR; in libsystem_malloc_debug a rebased section$end pointer) is the first
// word of the stub tail: it is not code, so it is no entry and the stubs there stand.
TEST(Pretranslate, AnAddressOfTheTextEndIsNoEntry)
{
    Spec s = typical();
    const uint32_t adr = static_cast<uint32_t>(s.code.size());
    s.code.push_back(0x10000041);  // adr x1, . + 8: the word after __text
    s.code.push_back(kRet);
    s.starts.push_back(adr);
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 2) << x.err;
    uint64_t tail_lo, tail_hi;
    a64x_pt_tail(&x.m, &tail_lo, &tail_hi);
    ASSERT_EQ(tail_lo, kTextOff + 4ull * (adr + 2));
    EXPECT_NE(get32(x.out.data() + tail_lo), 0u) << "a stub word starts the tail";
}

TEST(Pretranslate, TheVerifierCatchesAStubThatDoesNotReturn)
{
    Result x;
    run(typical(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED);
    const uint64_t site1 = kTextOff + 20, stub = target(get32(x.out.data() + site1), site1);
    uint64_t end = stub;
    while ((get32(x.out.data() + end) & 0xFC000000u) != 0x14000000u)
        end += 4;
    put32(x.out, end, 0x14000000u | 1);  // b . + 4: runs into the next stub words instead of returning
    a64x_pt_check v;
    EXPECT_LT(a64x_pt_verify(&x.m, x.out.data(), &v, x.err, sizeof(x.err)), 0);
}

// f0's site has x30 dead after it (the ldp reloads it), but these sites read w30: a BL would overwrite it first.
TEST(Pretranslate, ASiteThatReadsX30GetsItsOwnStub)
{
    for (uint32_t site : {kLdadd30, kUcvtf30}) {
        Spec s = typical();
        s.code[2] = site;
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 2) << x.err;
        EXPECT_EQ(text(x, 2) & 0xFC000000u, 0x14000000u) << std::hex << site;
    }
}

TEST(Pretranslate, TheVerifierCatchesABlOverAnX30Operand)
{
    Result x;
    run(typical(), x);
    ASSERT_EQ(text(x, 2) & 0xFC000000u, 0x94000000u);
    Spec s = typical();
    s.code[2] = kLdadd30;
    std::vector<uint8_t> in = build(s);
    a64x_macho m;
    ASSERT_EQ(a64x_macho_parse(in.data(), in.size(), &m, x.err, sizeof(x.err)), 0) << x.err;
    a64x_pt_check v;
    EXPECT_LT(a64x_pt_verify(&m, x.out.data(), &v, x.err, sizeof(x.err)), 0) << "the BL overwrites the w30 it adds";
}

// typical()'s LDADDAL (a shared stub) and CASAL (its own) are acquire+release: each stub holds one DMB ISH, and
// removing either one is refused even though the slice is signed again.
TEST(Pretranslate, TheVerifierRefusesAnAcquireReleaseStubWithoutItsBarrier)
{
    Result x;
    run(typical(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    ASSERT_EQ(x.verified, 2) << x.err;
    std::vector<uint64_t> barriers;
    for (uint64_t at = kTextOff; at < kSeg; at += 4) {
        if (get32(x.out.data() + at) == 0xD5033BBFu)
            barriers.push_back(at);
    }
    ASSERT_EQ(barriers.size(), 2u);
    uint64_t so, ss;
    ASSERT_EQ(a64x_cs_find(x.out.data(), x.out.size(), &so, &ss), 0);
    for (uint64_t at : barriers) {
        put32(x.out, at, 0xD503201Fu);
        uint8_t h[A64X_CDHASH_SIZE];
        ASSERT_EQ(a64x_cs_rehash(x.out.data(), x.out.size(), so, ss, h, x.err, sizeof(x.err)), 0) << x.err;
        a64x_pt_check v;
        EXPECT_LT(a64x_pt_verify(&x.m, x.out.data(), &v, x.err, sizeof(x.err)), 0) << std::hex << at;
        EXPECT_NE(strstr(x.err, "DMB ISH"), nullptr) << x.err;
        put32(x.out, at, 0xD5033BBFu);
    }
}

TEST(Pretranslate, TheSignatureNoLongerChecksAfterAByteChanges)
{
    Result x;
    run(typical(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED);
    x.out[kTextOff + 3] ^= 1;
    uint8_t h[A64X_CDHASH_SIZE];
    uint64_t so, ss;
    ASSERT_EQ(a64x_cs_find(x.out.data(), x.out.size(), &so, &ss), 0);
    EXPECT_NE(a64x_cs_check(x.out.data(), x.out.size(), so, ss, h, x.err, sizeof(x.err)), 0);
}

TEST(Pretranslate, NoRoomLeavesTheSliceForTheLoader)
{
    Spec s;
    s.code.assign((kSeg - kTextOff) / 4, kAdd);
    s.code[0] = kCasal;
    s.code[1] = kRet;
    s.code.back() = kRet;
    s.starts = {0, 2};
    Result x;
    run(s, x);
    EXPECT_EQ(x.r.status, A64X_PT_FALLBACK);
    EXPECT_NE(strstr(x.r.why, "no room"), nullptr) << x.r.why;
    EXPECT_EQ(x.out, x.in);
}

// No tail, only 3-word holes: a CASAL with x30 live needs its own stub, longer than any hole, so it is split.
Spec split_casal()
{
    Spec s;
    s.code.assign((kSeg - kTextOff) / 4, kAdd);
    s.code[0] = kCasal;
    s.code[1] = kRet;
    s.starts = {0, 2};
    const uint32_t lr_check[] = {kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, kRet};
    for (uint32_t f = 2; f + 5 <= s.code.size(); f += 5)
        memcpy(&s.code[f], lr_check, sizeof(lr_check));
    s.code.back() = kRet;
    return s;
}

TEST(Pretranslate, AStubLongerThanEveryHoleIsSplitOverSeveral)
{
    Result x;
    run(split_casal(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 1) << x.err;
    EXPECT_EQ(x.r.tail_words, 0u);
    const uint64_t site = kTextOff;
    ASSERT_EQ(text(x, 0) & 0xFC000000u, 0x14000000u) << "x30 live: B to its own stub";
    uint64_t pc = target(text(x, 0), site), holes = 1;
    for (int words = 0; words < 64; words++, pc += 4) {
        const uint32_t w = get32(x.out.data() + pc);
        if ((w & 0xFC000000u) != 0x14000000u)
            continue;
        if (target(w, pc) == site + 4)
            break;
        pc = target(w, pc) - 4;
        holes++;
    }
    EXPECT_GT(holes, 1u) << "the stub spans several holes";
}

TEST(Pretranslate, TheVerifierRefusesASplitAcquireReleaseStubWithoutItsBarrier)
{
    Result x;
    run(split_casal(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    ASSERT_EQ(x.verified, 1) << x.err;
    uint64_t barrier = 0;
    int barriers = 0;
    for (uint64_t at = kTextOff; at < kSeg; at += 4) {
        if (get32(x.out.data() + at) == 0xD5033BBFu) {
            barrier = at;
            barriers++;
        }
    }
    ASSERT_EQ(barriers, 1);
    put32(x.out, barrier, 0xD503201Fu);
    uint8_t h[A64X_CDHASH_SIZE];
    uint64_t so, ss;
    ASSERT_EQ(a64x_cs_find(x.out.data(), x.out.size(), &so, &ss), 0);
    ASSERT_EQ(a64x_cs_rehash(x.out.data(), x.out.size(), so, ss, h, x.err, sizeof(x.err)), 0) << x.err;
    a64x_pt_check v;
    EXPECT_LT(a64x_pt_verify(&x.m, x.out.data(), &v, x.err, sizeof(x.err)), 0);
    EXPECT_NE(strstr(x.err, "DMB ISH"), nullptr) << x.err;
}

// A tail-call LR check shared with an unsigned early return (libsystem_trace's _logDestructor in iOS 27): the CBZ enters
// the check at its EOR, so those words stay live and no stub piece may go there; the other checks still take theirs.
// Holes are taken from the end of the segment first, so the entered check is there.
constexpr uint32_t kWords = (kSeg - kTextOff) / 4, kEntered = kWords - 7;

Spec shared_check()
{
    Spec s;
    s.code.assign(kWords, kAdd);
    s.code[0] = kCasal;
    s.code[1] = kRet;
    const uint32_t lr_check[] = {kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, kRet};
    for (uint32_t f = 2; f + 5 <= kEntered; f += 5)
        memcpy(&s.code[f], lr_check, sizeof(lr_check));
    const uint32_t entered[] = {0xB4000040, kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, kRet, kRet};  // cbz x0, . + 8
    memcpy(&s.code[kEntered], entered, sizeof(entered));
    s.starts = {0, 2, kEntered};
    return s;
}

TEST(Pretranslate, NoStubWordGoesWhereABranchEntersACheck)
{
    Result x;
    run(shared_check(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 1) << x.err;
    EXPECT_EQ(text(x, kEntered), 0xB4000040u);
    EXPECT_EQ(text(x, kEntered + 1), 0x14000004u) << "the check still passes by construction";
    EXPECT_EQ(text(x, kEntered + 2), 0xCA1E07D0u);
    EXPECT_EQ(text(x, kEntered + 3), 0xB6F00050u);
    EXPECT_EQ(text(x, kEntered + 4), 0xD4388E20u);
    int used = 0;
    for (uint32_t f = 2; f + 5 <= kEntered; f += 5)
        used += text(x, f + 1) != 0xCA1E07D0u;
    EXPECT_GT(used, 0) << "the other checks' words hold the stub";
}

TEST(Pretranslate, TheVerifierCatchesAStubWordABranchEnters)
{
    Result x;
    run(shared_check(), x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    put32(x.out, kTextOff + 4 * (kEntered + 2), kAdd);
    a64x_pt_check v;
    EXPECT_LT(a64x_pt_verify(&x.m, x.out.data(), &v, x.err, sizeof(x.err)), 0);
    EXPECT_EQ(v.entered_stub_words, 1u);
    EXPECT_NE(strstr(x.err, "where something branches"), nullptr) << x.err;
}

// Every branch of a split stub reaches the new place of the word it reached before; one out of the stub keeps its target.
TEST(StubSplit, BranchesFollowTheWordsTheyTarget)
{
    const uint64_t laid = 0x10000, site = 0x8000;
    uint32_t st[A64X_STUB_MAX];
    const int n = a64x_stub_v(kCasal, site, laid, (1u << 16) | (1u << 17), 0, false, st, A64X_STUB_MAX);
    ASSERT_GT(n, 5);
    std::vector<uint64_t> addr(n), links;
    for (int j = 0; j < n; j++) {
        addr[j] = 0x40000 + 0x100 * static_cast<uint64_t>(j / 2) + 4 * static_cast<uint64_t>(j % 2);
        if (j % 2 == 1 && j + 1 < n)
            links.push_back(addr[j] + 4);
    }
    std::vector<a64x_placed> out(n + links.size());
    const int np = a64x_stub_split(st, n, laid, addr.data(), links.data(), static_cast<int>(links.size()), out.data());
    ASSERT_EQ(np, n + static_cast<int>(links.size()));
    int checked = 0;
    for (const a64x_placed &w : out) {
        bool is;
        const int64_t off = a64x_branch_offset(w.word, &is);
        const auto j = std::find(addr.begin(), addr.end(), w.at);
        if (j == addr.end()) {
            EXPECT_TRUE(is && w.at + off == *(std::find(addr.begin(), addr.end(), w.at - 4) + 1)) << "a link";
            continue;
        }
        bool was;
        const int64_t old = a64x_branch_offset(st[j - addr.begin()], &was);
        ASSERT_EQ(is, was);
        if (!is)
            continue;
        const uint64_t before = laid + 4 * static_cast<uint64_t>(j - addr.begin()) + old;
        const uint64_t after = before >= laid && before < laid + 4ull * n ? addr[(before - laid) / 4] : before;
        EXPECT_EQ(w.at + off, after);
        checked++;
    }
    EXPECT_GE(checked, 3) << "the loop, the failure branch and the return";
}

TEST(Pretranslate, UnsignedSlicesAreLeftAlone)
{
    Spec s = typical();
    s.sign = false;
    Result x;
    run(s, x);
    EXPECT_EQ(x.r.status, A64X_PT_FALLBACK);
    EXPECT_EQ(x.out, x.in);
}

TEST(Pretranslate, PlainArm64KeepsPacWordsAndLosesLse)
{
    Spec s = typical();
    s.cpusubtype = 0;
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 2) << x.err;
    EXPECT_EQ(text(x, 4), kRetab);
    EXPECT_EQ(text(x, 7), kAutibsp);
    EXPECT_EQ(x.r.dead_checks, 0u);
}

TEST(Pretranslate, MarkedSlicesStayAsTheyAre)
{
    Spec s = typical();
    s.reserved = A64X_PRETRANSLATED;
    Result x;
    run(s, x);
    EXPECT_EQ(x.r.status, A64X_PT_UNCHANGED);
    EXPECT_EQ(x.out, x.in);
}

TEST(Pretranslate, AFipsMacThatHeldIsThatOfTheTranslatedText)
{
    Spec s = typical();
    s.fips = 1;
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.r.fips_mac, 1);
    uint8_t mac[A64X_FIPS_MAC_SIZE];
    a64x_fips_mac(x.out.data() + kTextOff, 4 * s.code.size(), mac);
    EXPECT_EQ(memcmp(mac, x.out.data() + kFipsOff, sizeof(mac)), 0);
    EXPECT_GE(x.verified, 0) << x.err;
}

TEST(Pretranslate, AStaleFipsMacStays)
{
    Spec s = typical();
    s.fips = 2;
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.r.fips_mac, 0);
    EXPECT_EQ(memcmp(x.out.data() + kFipsOff, x.in.data() + kFipsOff, A64X_FIPS_MAC_SIZE), 0);
    EXPECT_GE(x.verified, 0) << x.err;
}

TEST(Pretranslate, TheVerifierCatchesAFipsMacLeftAsItWas)
{
    Spec s = typical();
    s.fips = 1;
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    memcpy(x.out.data() + kFipsOff, x.in.data() + kFipsOff, A64X_FIPS_MAC_SIZE);
    a64x_pt_check v;
    EXPECT_LT(a64x_pt_verify(&x.m, x.out.data(), &v, x.err, sizeof(x.err)), 0);
    EXPECT_NE(std::string(x.err).find("FIPS"), std::string::npos) << x.err;
}

TEST(Pretranslate, CheckedEditsApplyVerifySignAndPreserveOriginalCdhash)
{
    Spec s = typical();
    const uint32_t base = static_cast<uint32_t>(s.code.size());
    s.starts.push_back(base);
    // Case 225 sequence matching 24B119 /usr/libexec/locationd at 0x7f0a3c and check-only tail at +0x20.
    const std::vector<uint32_t> case225 = {
        0xD2800013u, 0xD2917E55u, 0xF2A28C35u, 0xF2C00275u, 0x14000134u,
        0xD2800013u, 0xD2800255u, 0xD503201Fu, 0xF2C00035u, 0x1400012Fu,
    };
    s.code.insert(s.code.end(), case225.begin(), case225.end());

    const uint8_t stock0[20] = {0x13, 0x00, 0x80, 0xd2, 0x55, 0x7e, 0x91, 0xd2, 0x35, 0x8c,
                                0xa2, 0xf2, 0x75, 0x02, 0xc0, 0xf2, 0x34, 0x01, 0x00, 0x14};
    const uint8_t patched0[12] = {0x15, 0x20, 0x80, 0xd2, 0x15, 0x04, 0xa2, 0xf2, 0x06, 0x00, 0x00, 0x14};
    const uint8_t stock1[8] = {0x35, 0x00, 0xc0, 0xf2, 0x2f, 0x01, 0x00, 0x14};
    const uint64_t off0 = kTextOff + 4ull * base;
    const a64x_pt_edit edits[2] = {
        {off0, stock0, sizeof(stock0), 0, patched0, sizeof(patched0)},
        {off0 + 0x20, stock1, sizeof(stock1), 0, nullptr, 0},
    };

    Result plain;
    run(s, plain);
    ASSERT_EQ(plain.r.status, A64X_PT_TRANSLATED) << plain.r.why;

    Result edited;
    edited.in = plain.in;
    edited.out.assign(edited.in.size(), 0);
    ASSERT_EQ(a64x_macho_parse(edited.in.data(), edited.in.size(), &edited.m, edited.err, sizeof(edited.err)), 0);
    ASSERT_EQ(
        a64x_pretranslate_edits(&edited.m, edited.out.data(), edits, 2, &edited.r, edited.err, sizeof(edited.err)), 0)
        << edited.err;
    ASSERT_EQ(edited.r.status, A64X_PT_TRANSLATED) << edited.r.why;
    EXPECT_EQ(memcmp(edited.r.cdhash_in, plain.r.cdhash_in, A64X_CDHASH_SIZE), 0);
    EXPECT_NE(memcmp(edited.r.cdhash_out, plain.r.cdhash_out, A64X_CDHASH_SIZE), 0);

    a64x_pt_check v;
    EXPECT_EQ(a64x_pt_verify_edits(&edited.m, edited.out.data(), edits, 2, &v, edited.err, sizeof(edited.err)), 2)
        << edited.err;
    EXPECT_LT(a64x_pt_verify(&edited.m, edited.out.data(), &v, edited.err, sizeof(edited.err)), 0);
    EXPECT_EQ(memcmp(edited.out.data() + off0, patched0, sizeof(patched0)), 0);
    EXPECT_EQ(memcmp(edited.out.data() + off0 + 0x20, stock1, sizeof(stock1)), 0);
}

TEST(Pretranslate, CheckedEditsFailLoudOnStockMismatchOrBaselineInstruction)
{
    Spec s = typical();
    const uint32_t base = static_cast<uint32_t>(s.code.size());
    s.starts.push_back(base);
    s.code.push_back(0xD2800013u);
    s.code.push_back(kRet);
    const std::vector<uint8_t> in = build(s);
    std::vector<uint8_t> out(in.size(), 0);
    a64x_macho m{};
    a64x_pt_result r{};
    char err[256] = {};
    ASSERT_EQ(a64x_macho_parse(in.data(), in.size(), &m, err, sizeof(err)), 0);

    const uint8_t wrong_stock[4] = {0x00, 0x00, 0x80, 0xd2};
    const uint8_t nop[4] = {0x1f, 0x20, 0x03, 0xd5};
    const a64x_pt_edit bad_stock = {kTextOff + 4ull * base, wrong_stock, sizeof(wrong_stock), 0, nop, sizeof(nop)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &bad_stock, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("stock bytes differ"), std::string::npos) << err;

    const uint8_t right_stock[4] = {0x13, 0x00, 0x80, 0xd2};
    uint8_t casal[4];
    memcpy(casal, &kCasal, 4);
    const a64x_pt_edit bad_insn = {kTextOff + 4ull * base, right_stock, sizeof(right_stock), 0, casal, sizeof(casal)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &bad_insn, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("patched word"), std::string::npos) << err;

    const uint64_t site = kTextOff + 4ull * base;
    const uint32_t sb_word = 0xD50330FFu;
    uint8_t sb[4];
    memcpy(sb, &sb_word, 4);
    const a64x_pt_edit bad_sb = {site, right_stock, sizeof(right_stock), 0, sb, sizeof(sb)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &bad_sb, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("patched word"), std::string::npos) << err;

    const uint8_t udf[4] = {0x00, 0x00, 0x00, 0x00};
    const a64x_pt_edit bad_udf = {site, right_stock, sizeof(right_stock), 0, udf, sizeof(udf)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &bad_udf, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("unallocated"), std::string::npos) << err;

    const uint8_t unalloc[4] = {0x00, 0x00, 0x00, 0x02};
    const a64x_pt_edit bad_unalloc = {site, right_stock, sizeof(right_stock), 0, unalloc, sizeof(unalloc)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &bad_unalloc, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("unallocated"), std::string::npos) << err;

    const a64x_pt_edit hdr_edit = {0, in.data(), 4, 0, nop, sizeof(nop)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &hdr_edit, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("outside executable code"), std::string::npos) << err;

    uint64_t tlo = 0, thi = 0;
    a64x_pt_tail(&m, &tlo, &thi);
    ASSERT_LT(tlo, thi);
    const a64x_pt_edit tail_edit = {tlo, in.data() + tlo, 4, 0, nop, sizeof(nop)};
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), &tail_edit, 1, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("outside executable code"), std::string::npos) << err;

    const uint8_t pair_stock[8] = {0x13, 0x00, 0x80, 0xd2, 0xc0, 0x03, 0x5f, 0xd6};
    const a64x_pt_edit overlap[2] = {
        {kTextOff + 4ull * base, pair_stock, sizeof(pair_stock), 0, nop, sizeof(nop)},
        {kTextOff + 4ull * (base + 1), pair_stock + 4, 4, 0, nop, sizeof(nop)},
    };
    EXPECT_LT(a64x_pretranslate_edits(&m, out.data(), overlap, 2, &r, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("overlaps"), std::string::npos) << err;

    Result plain;
    run(s, plain);
    ASSERT_EQ(plain.r.status, A64X_PT_TRANSLATED);
    a64x_pt_check v{};
    EXPECT_LT(a64x_pt_verify_edits(&plain.m, plain.out.data(), &hdr_edit, 1, &v, err, sizeof(err)), 0);
    EXPECT_NE(std::string(err).find("outside executable code"), std::string::npos) << err;
}

constexpr uint32_t kPacda = 0xDAC10820;   // pacda x0, x1 (A64X_PAC_DP -> NOP)
constexpr uint32_t kAutda = 0xDAC11820;   // autda x0, x1 (A64X_PAC_DP -> NOP)
constexpr uint32_t kXpacd = 0xDAC147E0;   // xpacd x0     (A64X_PAC_XPAC -> NOP)
constexpr uint32_t kLdadd = 0xF8220003;   // ldadd x2, x3, [x0] (4 words inline)
constexpr uint32_t kSwpXzr = 0xF822801F;  // swp x2, xzr, [x0]  (3 words inline, needs 1 dead reg)
constexpr uint32_t kNop = 0xD503201F;

TEST(Pretranslate, InlinesLseIntoTrailingAndLeadingAndSplitPacNops)
{
    // f0: trailing PAC/AUT NOPs after LDADD (4 words total -> win_lo == site)
    // f1: leading PAC/AUT NOPs before LDADDAL starting at entered PACIBSP (5 words total -> win_lo == fstart)
    // f2: split PAC/AUT NOPs (2 before + LDADDAL + 2 after = 5 words total)
    Spec s;
    s.code = {
        kLdadd,   kPacda, kAutda,   kXpacd, kRet,            // f0: 0..4
        kPacibsp, kPacda, kAutda,   kXpacd, kLdaddal, kRet,  // f1: 5..10
        kPacda,   kAutda, kLdaddal, kPacda, kXpacd,   kRet,  // f2: 11..16
    };
    s.starts = {0, 5, 11};
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 3) << x.err;
    EXPECT_EQ(x.r.inline_sites, 3u);
    EXPECT_EQ(x.r.shared_sites, 0u);
    EXPECT_EQ(x.r.stub_words, 0u);
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 0)));
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 5)));
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 11)));
    EXPECT_EQ(text(x, 4), kRet);
    EXPECT_EQ(text(x, 10), kRet);
    EXPECT_EQ(text(x, 16), kRet);

    a64x_pt_check v{};
    EXPECT_EQ(a64x_pt_verify(&x.m, x.out.data(), &v, x.err, sizeof(x.err)), 3) << x.err;
    EXPECT_EQ(v.inline_sites, 3u);
    EXPECT_EQ(v.stub_words, 0u);
}

TEST(Pretranslate, InlinesLseIntoAdjacentUnenteredDeadCheckAndBackToBack)
{
    // f0: LDADDAL + 4-word unentered LR dead check -> exact 5-word inline LL/SC (0 branches, 0 dead checks left)
    // f1: LDADD + 6-word unentered pointer dead check + mov x9,#0 (gives 2 dead regs: x17, x9) -> 7-word inline window
    // f2: two back-to-back inline LSE windows (second starts with leading PAC NOP right after first)
    const uint32_t autia16 = 0xDAC11230;  // autia x16, x17
    const uint32_t mov17 = 0xAA1003F1;    // mov x17, x16
    const uint32_t xpaci17 = 0xDAC143F1;  // xpaci x17
    const uint32_t cmp1617 = 0xEB11021F;  // cmp x16, x17
    const uint32_t beq8 = 0x54000040;     // b.eq . + 8
    const uint32_t brk70 = 0xD4388E00;    // brk #0xc470
    const uint32_t movz9 = 0xD2800009;    // mov x9, #0 (makes x9 dead before ret)
    Spec s;
    s.code = {
        kLdaddal, kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, kRet,                          // f0: 0..5
        kLdadd,   autia16,  mov17,      xpaci17,    cmp1617,    beq8,   brk70,  movz9,  kRet,  // f1: 6..14
        kLdadd,   kPacda,   kAutda,     kXpacd,     kPacda,     kAutda, kLdadd, kPacda, kRet,  // f2: 15..23
    };
    s.starts = {0, 6, 15};
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 4) << x.err;
    EXPECT_EQ(x.r.inline_sites, 4u);
    EXPECT_EQ(x.r.dead_checks, 0u);
    EXPECT_EQ(x.r.stub_words, 0u);
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 0)));
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 6)));
    EXPECT_EQ(text(x, 10), kNop);
    EXPECT_EQ(text(x, 11), kNop);
    EXPECT_EQ(text(x, 12), kNop);
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 15)));
    EXPECT_TRUE(a64x_inline_is_ldxr(text(x, 19)));
}

TEST(Pretranslate, BranchTargetsAndEnteredSitesBlockInlineOverlap)
{
    // f0: branch jumps to the 2nd trailing PAC NOP -> only 2 words before branch target, cannot inline 4-word LDADD
    // f1: branch jumps straight to LDADD after 3 leading PAC NOPs -> cannot shift win_lo left across entered site
    // f2: branch enters the EOR inside a dead check after LDADDAL -> dead check must stay intact, cannot inline
    Spec s;
    s.code = {
        0xB4000080, kLdadd,   kPacda,   kAutda,     kXpacd,     kRet,  // f0: cbz x0, .+16 -> word 4 (kXpacd)
        0xB4000080, kPacda,   kAutda,   kXpacd,     kLdadd,     kRet,  // f1: cbz x0, .+16 -> word 10 (kLdadd)
        0xB4000080, kLdaddal, kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, kRet,  // f2: cbz x0, .+16 -> EOR (15)
    };
    s.starts = {0, 6, 12};
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 3) << x.err;
    EXPECT_EQ(x.r.inline_sites, 0u);
    EXPECT_EQ(text(x, 4), kNop) << "branch target PAC NOP was rewritten to NOP, not overwritten";
    EXPECT_EQ(text(x, 14), 0x14000004u) << "entered dead check keeps its b ok skip";
    EXPECT_EQ(text(x, 15), 0xCA1E07D0u) << "entered EOR stays intact";
}

TEST(Pretranslate, CompetingLseSitesAndPlainArm64AndZeroTailRetry)
{
    // Competing LSE sites sharing only 4 PAC NOPs between them: first inlines (0..3), second goes out-of-line
    {
        Spec s;
        s.code = {kLdadd, kPacda, kAutda, kXpacd, kPacda, kLdadd, kRet};
        s.starts = {0};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 2) << x.err;
        EXPECT_EQ(x.r.inline_sites, 1u);
        EXPECT_EQ(text(x, 4), kNop);
        EXPECT_NE(text(x, 5), kLdadd);
    }
    // Plain arm64 (A64X_MAP_NO_PAC) must never inline over PAC words
    {
        Spec s;
        s.cpusubtype = 0;
        s.code = {kLdadd, kPacda, kAutda, kXpacd, kRet};
        s.starts = {0};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 1) << x.err;
        EXPECT_EQ(x.r.inline_sites, 0u);
        EXPECT_EQ(text(x, 1), kPacda);
    }
    // Zero-tail binary with two 5-word ptr checks and 3 identical LDADD sites (x30 dead, x16 live -> 2-scratch shared
    // 7-word variant-0 stub splits across two 5-word holes): consuming f0's ptr check leaves one 5-word hole, which
    // cannot fit f1's 7-word stub, so retry preserves both holes for one shared BL stub serving all 3 sites.
    {
        Spec s;
        s.code.assign((kSeg - kTextOff) / 4, kAdd);
        const uint32_t ptr_chk[] = {0xDAC11230, 0xAA1003F1, 0xDAC143F1, 0xEB11021F, 0x54000040, 0xD4388E00};
        s.code[0] = kStpFp;
        s.code[1] = kLdadd;
        memcpy(&s.code[2], ptr_chk, sizeof(ptr_chk));
        s.code[8] = kLdpFp;
        s.code[9] = kRet;
        s.code[10] = kStpFp;
        s.code[11] = kLdadd;
        s.code[12] = 0xAA1003E9;  // mov x9, x16 (keeps x16 live so all 3 sites match variant 0)
        s.code[13] = kLdpFp;
        s.code[14] = kRet;
        s.code[15] = kStpFp;
        s.code[16] = kLdadd;
        s.code[17] = 0xAA1003E9;
        s.code[18] = kLdpFp;
        s.code[19] = kRet;
        memcpy(&s.code[20], ptr_chk, sizeof(ptr_chk));
        s.code[26] = kAdd;
        s.code[27] = kRet;
        s.code.back() = kRet;
        s.starts = {0, 10, 15, 20, 28};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 3) << x.err;
        EXPECT_EQ(x.r.tail_words, 0u);
        EXPECT_EQ(x.r.inline_sites, 0u);
        EXPECT_EQ(x.r.shared_sites, 3u);
    }
}

TEST(Pretranslate, UnwindInfoLandingPadBlocksInlineOverwrite)
{
    // Build a signed arm64e slice with __TEXT,__unwind_info + __TEXT,__gcc_except_tab whose LSDA landing pad targets
    // the 2nd trailing PAC NOP after LDADD, proving pt_entries marks landing pads and inline LL/SC stays off them.
    constexpr uint32_t kUiOff = 0x600, kLsdaOff = 0x700;
    const uint32_t code[] = {kLdadd, kPacda, kAutda, kXpacd, kRet};
    const uint32_t text_cmd = 72 + 80 * 3;  // __text, __unwind_info, __gcc_except_tab
    const uint32_t ncmds = 4, sizeofcmds = text_cmd + 72 + 16 + 16;
    const uint32_t fs_off = kSeg, sig_off = kSeg + 0x100, ident_off = 88, hash_off = ident_off + 2;
    const uint32_t pages = (sig_off + 4095) / 4096, cd_len = hash_off + 32 * pages, sig_len = 20 + cd_len;
    std::vector<uint8_t> b(sig_off + sig_len, 0);
    put32(b, 0, 0xFEEDFACF);
    put32(b, 4, 0x0100000C);
    put32(b, 8, 0x80000002u);
    put32(b, 12, 6);
    put32(b, 16, ncmds);
    put32(b, 20, sizeofcmds);
    size_t at = 32;
    put32(b, at, 0x19);
    put32(b, at + 4, text_cmd);
    name16(b, at + 8, "__TEXT");
    put64(b, at + 24, kBase);
    put64(b, at + 32, kSeg);
    put64(b, at + 48, kSeg);
    put32(b, at + 56, 5);
    put32(b, at + 60, 5);
    put32(b, at + 64, 3);
    size_t sc = at + 72;
    name16(b, sc, "__unwind_info");
    name16(b, sc + 16, "__TEXT");
    put64(b, sc + 32, kBase + kUiOff);
    put64(b, sc + 40, 64);
    put32(b, sc + 48, kUiOff);
    sc += 80;
    name16(b, sc, "__gcc_except_tab");
    name16(b, sc + 16, "__TEXT");
    put64(b, sc + 32, kBase + kLsdaOff);
    put64(b, sc + 40, 16);
    put32(b, sc + 48, kLsdaOff);
    sc += 80;
    name16(b, sc, "__text");
    name16(b, sc + 16, "__TEXT");
    put64(b, sc + 32, kBase + kTextOff);
    put64(b, sc + 40, sizeof(code));
    put32(b, sc + 48, kTextOff);
    put32(b, sc + 52, 2);
    put32(b, sc + 64, 0x80000400);
    at += text_cmd;
    write_linkedit_cmd(b, at);
    // LC_FUNCTION_STARTS: single function at kTextOff (0x1000 -> ULEB128 0x80 0x20)
    b[fs_off] = 0x80;
    b[fs_off + 1] = 0x20;
    put32(b, at, 0x26);
    put32(b, at + 4, 16);
    put32(b, at + 8, fs_off);
    put32(b, at + 12, 3);
    at += 16;
    // __unwind_info v1: index at +28 (2 entries = 24 bytes), LSDA table at +52 (1 entry = 8 bytes)
    put32(b, kUiOff + 0, 1);
    put32(b, kUiOff + 20, 28);
    put32(b, kUiOff + 24, 2);
    put32(b, kUiOff + 28 + 0, kTextOff);
    put32(b, kUiOff + 28 + 8, 52);  // l0
    put32(b, kUiOff + 28 + 12 + 0, kTextOff + sizeof(code));
    put32(b, kUiOff + 28 + 12 + 8, 60);   // l1
    put32(b, kUiOff + 52 + 0, kTextOff);  // fstart
    put32(b, kUiOff + 52 + 4, kLsdaOff);  // lsda
    // LSDA: lpenc=0xFF, ttenc=0xFF, csenc=0x01 (ULEB128), cslen=4: start=0, len=4, lp=8 (word 2 = kAutda), action=0
    const uint8_t lsda[] = {0xFF, 0xFF, 0x01, 0x04, 0x00, 0x04, 0x08, 0x00};
    memcpy(&b[kLsdaOff], lsda, sizeof(lsda));
    memcpy(&b[kTextOff], code, sizeof(code));
    write_adhoc_sig(b, at, sig_off, sig_len, cd_len, hash_off, ident_off, pages, 'u');

    a64x_macho m{};
    char err[256] = {};
    ASSERT_EQ(a64x_macho_parse(b.data(), b.size(), &m, err, sizeof(err)), 0) << err;
    a64x_image_xlate islands{};
    ASSERT_EQ(a64x_pt_code_map(&m, 0, &islands), 0);
    uint8_t *entries = a64x_pt_entries(&m, islands.data);
    ASSERT_NE(entries, nullptr);
    EXPECT_TRUE(a64x_pt_entered(&m, entries, kTextOff + 8)) << "LSDA landing pad must be marked entered";
    EXPECT_FALSE(a64x_pt_entered(&m, entries, kTextOff + 4));
    free(entries);
    free(islands.data);

    std::vector<uint8_t> out(b.size(), 0);
    a64x_pt_result r{};
    ASSERT_EQ(a64x_pretranslate(&m, out.data(), &r, err, sizeof(err)), 0) << err;
    ASSERT_EQ(r.status, A64X_PT_TRANSLATED) << r.why;
    EXPECT_EQ(r.inline_sites, 0u) << "landing pad at word 2 blocks 4-word inline window";
    EXPECT_EQ(get32(out.data() + kTextOff + 8), kNop);
    a64x_pt_check v{};
    EXPECT_EQ(a64x_pt_verify(&m, out.data(), &v, err, sizeof(err)), 1) << err;
}

TEST(Pretranslate, TheVerifierCatchesCorruptedInlineWindows)
{
    Spec s;
    s.code = {kLdaddal, kPacda, kAutda, kXpacd, kPacda, kRet};
    s.starts = {0};
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    ASSERT_EQ(x.r.inline_sites, 1u);
    ASSERT_EQ(x.verified, 1) << x.err;

    uint64_t so, ss;
    ASSERT_EQ(a64x_cs_find(x.out.data(), x.out.size(), &so, &ss), 0);
    uint8_t h[A64X_CDHASH_SIZE];

    // 1. Removing DMB ISH from an inline acquire+release LSE must fail verification.
    ASSERT_EQ(text(x, 4), 0xD5033BBFu);
    std::vector<uint8_t> no_dmb = x.out;
    put32(no_dmb, kTextOff + 16, kNop);
    ASSERT_EQ(a64x_cs_rehash(no_dmb.data(), no_dmb.size(), so, ss, h, x.err, sizeof(x.err)), 0);
    a64x_pt_check v{};
    EXPECT_LT(a64x_pt_verify(&x.m, no_dmb.data(), &v, x.err, sizeof(x.err)), 0);
    EXPECT_NE(strstr(x.err, "DMB ISH"), nullptr) << x.err;

    // 2. Branch escaping the inline window (cbnz targeting before win_lo) must fail verification.
    std::vector<uint8_t> esc = x.out;
    put32(esc, kTextOff + 12, 0x35FFFF90u);  // cbnz w16, . - 16 (before win_lo)
    ASSERT_EQ(a64x_cs_rehash(esc.data(), esc.size(), so, ss, h, x.err, sizeof(x.err)), 0);
    EXPECT_LT(a64x_pt_verify(&x.m, esc.data(), &v, x.err, sizeof(x.err)), 0);

    // 3. Overwriting an entered interior PAC NOP must fail verification.
    Spec entered_spec = s;
    entered_spec.starts = {0, 2};  // word 2 is an entry target inside the 5-word inline window
    std::vector<uint8_t> entered_in = build(entered_spec);
    a64x_macho em{};
    ASSERT_EQ(a64x_macho_parse(entered_in.data(), entered_in.size(), &em, x.err, sizeof(x.err)), 0);
    EXPECT_LT(a64x_pt_verify(&em, x.out.data(), &v, x.err, sizeof(x.err)), 0);
}

TEST(Pretranslate, AStubCanSplitAcrossMixedFiveAndThreeWordHoles)
{
    Spec s;
    s.code.assign((kSeg - kTextOff) / 4, kAdd);
    s.code[0] = kLdaddal;
    s.code[1] = kRet;
    // One 6-word dead check (5-word hole) + one 4-word dead check (3-word hole): neither stack alone fits a 6-word
    // LDADDAL stub, so mixed splitting across h5 and h3 is required.
    const uint32_t check6[] = {0xDAC11230, 0xAA1003F1, 0xDAC143F1, 0xEB11021F, 0x54000040, 0xD4388E00};
    const uint32_t check4[] = {kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20};
    memcpy(&s.code[4], check4, sizeof(check4));
    s.code[8] = kRet;
    memcpy(&s.code[10], check6, sizeof(check6));
    s.code[16] = kRet;
    s.code.back() = kRet;
    s.starts = {0, 4, 10};
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 1) << x.err;
    EXPECT_EQ(x.r.tail_words, 0u);
    EXPECT_EQ(text(x, 0) & 0xFC000000u, 0x14000000u);
}

TEST(Pretranslate, DeadCheckTerminatorHoistingWidensHolesAndStaysSafe)
{
    const uint32_t check4[] = {kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20};
    const uint32_t check6[] = {0xDAC11230, 0xAA1003F1, 0xDAC143F1, 0xEB11021F, 0x54000040, 0xD4388E00};
    Spec s;
    s.code = {
        // f0 (0..5): dead check before non-terminator kAdd -> must stay B +16 (0x14000004)
        check4[0],
        check4[1],
        check4[2],
        check4[3],
        kAdd,
        kRet,
        // f1 (6..11): dead check before entered kRet -> must stay B +16
        check4[0],
        check4[1],
        check4[2],
        check4[3],
        kRet,
        // f2 (11..15): dead check before unentered B f0 (-15 words from word 15 -> -11 words from word 11)
        check4[0],
        check4[1],
        check4[2],
        check4[3],
        0x17FFFFF1u,
        // f3 (16..22): 6-word dead check before unentered BR x16 -> hoists BR x16 and widens to 6-word hole
        check6[0],
        check6[1],
        check6[2],
        check6[3],
        check6[4],
        check6[5],
        0xD61F0200u,
        // f4 (23..25): LDADDAL with x30 live -> 6-word per-site stub fits into f3's hoisted 6-word hole!
        kLdaddal,
        kRet,
    };
    s.starts = {0, 6, 10, 11, 16, 23};
    Result x;
    run(s, x);
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.verified, 1) << x.err;
    EXPECT_EQ(text(x, 0), 0x14000004u) << "non-terminator after check must not hoist";
    EXPECT_EQ(text(x, 6), 0x14000004u) << "entered RET after check must not hoist";
    // B f0 at word 15 had target 0; hoisted to word 11 targets 0 (-11 words = 0x17FFFFF5).
    EXPECT_EQ(text(x, 11), 0x17FFFFF5u) << "B terminator hoisted with adjusted displacement";
    EXPECT_EQ(text(x, 16), 0xD61F0200u) << "BR x16 hoisted into slot 0 of 6-word check";
    // Verifier must catch a corrupted hoisted terminator.
    std::vector<uint8_t> bad = x.out;
    put32(bad, kTextOff + 16 * 4, 0xD61F0220u);  // br x17 instead of br x16
    uint64_t so, ss;
    uint8_t h[A64X_CDHASH_SIZE];
    ASSERT_EQ(a64x_cs_find(bad.data(), bad.size(), &so, &ss), 0);
    ASSERT_EQ(a64x_cs_rehash(bad.data(), bad.size(), so, ss, h, x.err, sizeof(x.err)), 0);
    a64x_pt_check v{};
    EXPECT_LT(a64x_pt_verify(&x.m, bad.data(), &v, x.err, sizeof(x.err)), 0);
}

TEST(Pretranslate, SplitFailPathInlineCasAndTinyNonLseInlineAndSingleScratchShared)
{
    const uint32_t check4[] = {kAutibsp, 0xCA1E07D0, 0xB6F00050, 0xD4388E20};
    // 1. Split-fail-path inline CAS: CAS x1, x2, [x0] (0xC8A17C02, needs 5w fast + 3w cold fail)
    // adjacent to a 4w dead check (5w window: too small for 7w full inline CAS) plus a 2nd dead check for cold fail.
    {
        constexpr uint32_t kCas64 = 0xC8A17C02u;
        Spec s;
        s.code = {
            kCas64,    check4[0], check4[1], check4[2], check4[3], kAdd, kRet,
            check4[0], check4[1], check4[2], check4[3], kAdd,      kRet,
        };
        s.starts = {0, 7};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 1) << x.err;
        EXPECT_EQ(x.r.inline_sites, 1u);
        // Decode the cbnz fail branch at word 2 of the fast path to locate the cold fail stub and corrupt its return.
        bool isb = false;
        const int64_t foff = a64x_branch_offset(text(x, 2), &isb);
        ASSERT_TRUE(isb);
        const uint64_t fail_off = static_cast<uint64_t>(static_cast<int64_t>(kTextOff + 8) + foff);
        std::vector<uint8_t> bad = x.out;
        put32(bad, fail_off + 8, 0x14000001u);  // wrong target instead of win_hi
        uint64_t so, ss;
        uint8_t h[A64X_CDHASH_SIZE];
        ASSERT_EQ(a64x_cs_find(bad.data(), bad.size(), &so, &ss), 0);
        ASSERT_EQ(a64x_cs_rehash(bad.data(), bad.size(), so, ss, h, x.err, sizeof(x.err)), 0);
        a64x_pt_check v{};
        EXPECT_LT(a64x_pt_verify(&x.m, bad.data(), &v, x.err, sizeof(x.err)), 0);
    }
    // 2. Tiny non-LSE inline: SB (2w) next to 1 PAC NOP + far LDRA (2w) next to 1 PAC NOP.
    {
        constexpr uint32_t kSb = 0xD50330FFu;
        constexpr uint32_t kFarLdra = 0xF87C1C20u;  // ldraa x0, [x1, #-504]!
        Spec s;
        s.code = {kSb, kPacda, kFarLdra, kPacda, kRet};
        s.starts = {0};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 2) << x.err;
        EXPECT_EQ(x.r.inline_sites, 2u);
        EXPECT_EQ(text(x, 0), 0xD503379Fu);  // dsb sy
        EXPECT_EQ(text(x, 1), 0xD5033FDFu);  // isb
        uint64_t tail_lo = 0, tail_hi = 0;
        a64x_pt_tail(&x.m, &tail_lo, &tail_hi);
        EXPECT_EQ(get32(x.out.data() + tail_lo), 0u) << "both tiny sites inlined without touching tail";
    }
    // 3. Single-scratch shared BL variant: SWP with x16 live & x17 dead uses 4-word spill-free shared stub.
    {
        Spec s;
        s.code = {
            kStpFp, kSwpXzr, 0xAA1003E9u /* mov x9, x16 */, kLdpFp, kRet,
            kStpFp, kSwpXzr, 0xAA1003E9u /* mov x9, x16 */, kLdpFp, kRet,
        };
        s.starts = {0, 5};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 2) << x.err;
        EXPECT_EQ(x.r.shared_sites, 2u);
        uint64_t t = target(text(x, 1), kTextOff + 4);
        EXPECT_FALSE(a64x_stub_spills(reinterpret_cast<const uint32_t *>(x.out.data() + t), 1));
    }
    // 4. Spill-free local LSE overrides spilling shared BL stub when an extra dead GPR (x9) exists.
    {
        constexpr uint32_t kLdaddalAlias = 0xF8E80008u;  // ldaddal x8, x8, [x0] (needs 3 scratch regs)
        Spec s;
        s.code = {kStpFp, kLdaddalAlias, 0xD2800009u /* mov x9, #0 */, kLdpFp, kRet};
        s.starts = {0};
        Result x;
        run(s, x);
        ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
        EXPECT_EQ(x.verified, 1) << x.err;
        // Took local spill-free B stub instead of spilling shared BL stub.
        EXPECT_EQ(text(x, 1) & 0xFC000000u, 0x14000000u);
        uint64_t t = target(text(x, 1), kTextOff + 4);
        EXPECT_FALSE(a64x_stub_spills(reinterpret_cast<const uint32_t *>(x.out.data() + t), 1));
    }
}

TEST(Pretranslate, OptInPlaceTailCloneCallerRedirectAndVerifierRejection)
{
    Spec s;
    s.code = {
        kPacibsp,
        kPacda,
        kAutda,
        kAdd,
        kAutibsp,
        kRetab,
        kLdaddal,
        kAdd,
        kRet,
        kStpFp,
        0x94000000u | (static_cast<uint32_t>(6 - 10) & 0x3FFFFFFu),  // bl f1
        kLdpFp,
        kRet,
    };
    s.starts = {0, 6, 9};

    Result x;
    run_opt(s, x);
    EXPECT_EQ(x.r.opt_fns, 2u);
    EXPECT_EQ(x.r.opt_inplace_fns, 1u);
    EXPECT_EQ(x.r.opt_clone_fns, 1u);
    EXPECT_GT(x.r.opt_clone_words, 0u);
    EXPECT_EQ(x.r.opt_inlined_sites, 1u);
    EXPECT_EQ(x.r.opt_callers_redirected, 1u);
    ASSERT_EQ(x.verified, 1) << x.err;
    EXPECT_EQ(x.v.opt_fns, 2u);
    EXPECT_EQ(x.v.left_baseline, 0u);
    EXPECT_EQ(x.v.entered_stub_words, 0u);

    EXPECT_EQ(text(x, 0), kAdd);
    EXPECT_EQ(text(x, 1), kRet);
    EXPECT_EQ(text(x, 2), kNop);

    uint64_t tail_lo = 0, tail_hi = 0;
    a64x_pt_tail(&x.m, &tail_lo, &tail_hi);
    const uint32_t f1_br = text(x, 6);
    ASSERT_EQ(f1_br & 0xFC000000u, 0x14000000u);
    const uint64_t clone_off = target(f1_br, kTextOff + 6 * 4);
    EXPECT_GE(clone_off, tail_lo);
    EXPECT_LT(clone_off, tail_hi);
    EXPECT_EQ(text(x, 7), kNop);
    EXPECT_EQ(text(x, 8), kNop);
    const uint32_t caller_bl = text(x, 10);
    ASSERT_EQ(caller_bl & 0xFC000000u, 0x94000000u);
    EXPECT_EQ(target(caller_bl, kTextOff + 10 * 4), clone_off);

    uint64_t so = 0, ss = 0;
    ASSERT_EQ(a64x_cs_find(x.out.data(), x.out.size(), &so, &ss), 0);
    auto rehash_and_fail = [&](std::vector<uint8_t> bad) {
        uint8_t h[A64X_CDHASH_SIZE];
        ASSERT_EQ(a64x_cs_rehash(bad.data(), bad.size(), so, ss, h, x.err, sizeof(x.err)), 0);
        a64x_pt_check bv{};
        EXPECT_LT(a64x_pt_verify(&x.m, bad.data(), &bv, x.err, sizeof(x.err)), 0);
    };

    const uint64_t bad_offs[] = {clone_off, kTextOff + 0, kTextOff + 7 * 4, kTextOff + 10 * 4};
    const int64_t bad_diff = static_cast<int64_t>((clone_off + 4) - (kTextOff + 10 * 4));
    const uint32_t bad_words[] = {kNop, kNop, kAdd, 0x94000000u | (static_cast<uint32_t>(bad_diff >> 2) & 0x3FFFFFFu)};
    for (size_t i = 0; i < 4; i++) {
        std::vector<uint8_t> bad = x.out;
        put32(bad, bad_offs[i], bad_words[i]);
        rehash_and_fail(std::move(bad));
    }
}

TEST(Pretranslate, OptCloneBudgetCapAndExternalEntryGuardAndZeroTailRetry)
{
    {
        Spec s;
        s.code = {
            kLdaddal, kAdd, kRet, kLdaddal, kAdd, kRet, kLdaddal, kAdd, kRet,
        };
        s.starts = {0, 3, 6};
        Result x;
        run_opt(s, x, 36);
        EXPECT_EQ(x.r.opt_clone_fns, 1u);
        EXPECT_LE(x.r.opt_clone_words * 4u, 36u);
        ASSERT_EQ(x.verified, 3) << x.err;
        EXPECT_EQ(x.v.opt_fns, 1u);
        EXPECT_EQ(x.v.left_baseline, 0u);
    }

    {
        Spec s;
        s.code = {
            kPacibsp,    kPacda, kAutda, kAdd, kAutibsp, kRetab,
            0x17FFFFFDu,  // b f0+3
            kRet,
        };
        s.starts = {0, 6};
        Result x;
        run_opt(s, x);
        EXPECT_EQ(x.r.opt_fns, 0u) << "externally entered interior word must block a64opt";
        EXPECT_EQ(text(x, 3), kAdd);
        ASSERT_GE(x.verified, 0) << x.err;
    }

    {
        Result x;
        run_opt(split_casal(), x);
        ASSERT_EQ(x.verified, 1) << x.err;
        EXPECT_EQ(x.v.left_baseline, 0u);
    }
}

TEST(Pretranslate, CheckedEditsWithOptOptimizeNonEditedFunctionsAndVerify)
{
    Spec s;
    s.code = {
        kPacibsp,
        kPacda,
        kAutda,
        kAdd,
        kAutibsp,
        kRetab,
        kLdaddal,
        kAdd,
        kRet,
        kStpFp,
        0x94000000u | (static_cast<uint32_t>(6 - 10) & 0x3FFFFFFu),  // bl f1
        kLdpFp,
        kRet,
    };
    const uint32_t edit_base = static_cast<uint32_t>(s.code.size());
    // Edited function with PAC words + a patched range and a check-only suffix: a64opt must skip it.
    const std::vector<uint32_t> edited_fn = {
        kPacibsp,    0xD2800013u, 0xD2917E55u, 0xF2A28C35u, 0xF2C00275u, 0x14000005u,
        0xD2800013u, 0xD2800255u, 0xD503201Fu, 0xF2C00035u, kRet,
    };
    s.code.insert(s.code.end(), edited_fn.begin(), edited_fn.end());
    s.starts = {0, 6, 9, edit_base};

    const uint8_t stock0[20] = {0x13, 0x00, 0x80, 0xd2, 0x55, 0x7e, 0x91, 0xd2, 0x35, 0x8c,
                                0xa2, 0xf2, 0x75, 0x02, 0xc0, 0xf2, 0x05, 0x00, 0x00, 0x14};
    const uint8_t patched0[12] = {0x15, 0x20, 0x80, 0xd2, 0x15, 0x04, 0xa2, 0xf2, 0x05, 0x00, 0x00, 0x14};
    const uint8_t stock1[8] = {0x35, 0x00, 0xc0, 0xf2, 0xc0, 0x03, 0x5f, 0xd6};
    const uint64_t off0 = kTextOff + 4ull * (edit_base + 1);
    const a64x_pt_edit edits[2] = {
        {off0, stock0, sizeof(stock0), 0, patched0, sizeof(patched0)},
        {off0 + 0x20, stock1, sizeof(stock1), 0, nullptr, 0},
    };

    Result x;
    x.in = build(s);
    x.out.assign(x.in.size(), 0);
    ASSERT_EQ(a64x_macho_parse(x.in.data(), x.in.size(), &x.m, x.err, sizeof(x.err)), 0) << x.err;
    const a64x_pt_opts opts = {.optimize = true, .require_adhoc_cs = true, .clone_budget_bytes = 0};
    ASSERT_EQ(a64x_pretranslate_edits_opts(&x.m, x.out.data(), edits, 2, &opts, &x.r, x.err, sizeof(x.err)), 0)
        << x.err;
    ASSERT_EQ(x.r.status, A64X_PT_TRANSLATED) << x.r.why;
    EXPECT_EQ(x.r.opt_fns, 2u);
    EXPECT_EQ(x.r.opt_inplace_fns, 1u);
    EXPECT_EQ(x.r.opt_clone_fns, 1u);
    EXPECT_EQ(x.r.opt_callers_redirected, 1u);
    EXPECT_EQ(text(x, edit_base), kPacibsp) << "a64opt must skip functions overlapping edits";
    EXPECT_EQ(memcmp(x.out.data() + off0, patched0, sizeof(patched0)), 0);
    EXPECT_EQ(memcmp(x.out.data() + off0 + 0x20, stock1, sizeof(stock1)), 0);

    a64x_pt_check v{};
    EXPECT_EQ(a64x_pt_verify_edits(&x.m, x.out.data(), edits, 2, &v, x.err, sizeof(x.err)), 1) << x.err;
    EXPECT_EQ(v.opt_fns, 2u);
    EXPECT_EQ(v.left_baseline, 0u);
    EXPECT_EQ(v.entered_stub_words, 0u);
}

}  // namespace
