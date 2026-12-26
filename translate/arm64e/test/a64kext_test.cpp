#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
#include "../a64x/a64x.h"
int a64x_cmd_kext(int argc, char **argv);
}

namespace {

constexpr uint32_t kNop = 0xD503201Fu;
constexpr uint32_t kRet = 0xD65F03C0u;
constexpr uint32_t kAdd = 0x8B020020u;
constexpr uint32_t kStpFp = 0xA9BF7BFDu;
constexpr uint32_t kLdpFp = 0xA8C17BFDu;
constexpr uint32_t kPacda = 0xDAC10820u;
constexpr uint32_t kAutda = 0xDAC11820u;
constexpr uint32_t kXpacd = 0xDAC147E0u;
constexpr uint32_t kAutibsp = 0xD50323FFu;
constexpr uint32_t kLdadd = 0xF8220003u;   // ldadd x2, x3, [x0]
constexpr uint32_t kCasal = 0xC8E1FC02u;   // casal x1, x2, [x0]
constexpr uint32_t kMsrDit = 0xD503415Fu;  // msr dit, #1 (kernel mode -> NOP)

std::vector<uint32_t> readWords(const std::string &path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamsize sz = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<uint32_t> out(static_cast<size_t>(sz) / 4);
    in.read(reinterpret_cast<char *>(out.data()), sz);
    return out;
}

TEST(A64Kext, DeadCheckHoistingInlineSharedBlAndZeroRedzone)
{
    char dir[] = "/tmp/a64kext_test_XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    const std::string base_dir(dir);
    const std::string in_blob = base_dir + "/blob.in";
    const std::string jobs_path = base_dir + "/jobs.txt";
    const std::string out_blob = base_dir + "/blob.out";
    const std::string out_stubs = base_dir + "/stubs.out";

    constexpr uint64_t kBlobVa = 0xFFFFFFF008000000ull;
    constexpr uint64_t kStubVa = 0xFFFFFFF008010000ull;

    std::vector<uint32_t> code(1024, kNop);
    // f0 (0..5): LDADD + 3 PAC NOPs -> inlined directly in place (0 branches, 0 stub words)
    code[0] = kLdadd;
    code[1] = kPacda;
    code[2] = kAutda;
    code[3] = kXpacd;
    code[4] = kMsrDit;
    code[5] = kRet;

    // f1 (6..10): dead LR check before RET -> RET hoisted into slot 6
    code[6] = kAutibsp;
    code[7] = 0xCA1E07D0u;
    code[8] = 0xB6F00050u;
    code[9] = 0xD4388E20u;
    code[10] = kRet;

    // f2 & f3 (12..25): two identical CASAL sites with x30 dead, x16 & x17 live -> one shared BL stub
    // with 0-byte kernel red zone (stp x16, x17, [sp, #-16]!).
    const uint32_t live_x16_x17 = 0xAA110209u;  // orr x9, x16, x17
    code[12] = kStpFp;
    code[13] = kCasal;
    code[14] = live_x16_x17;
    code[15] = kLdpFp;
    code[16] = kRet;

    code[18] = kStpFp;
    code[19] = kCasal;
    code[20] = live_x16_x17;
    code[21] = kLdpFp;
    code[22] = kRet;

    // f4 (24..28): CASAL with x30 live -> per-site stub
    code[24] = kCasal;
    code[25] = live_x16_x17;
    code[26] = kAdd;
    code[27] = kRet;

    {
        std::ofstream f(in_blob, std::ios::binary);
        f.write(reinterpret_cast<const char *>(code.data()), static_cast<std::streamsize>(code.size() * 4));
    }
    {
        std::ofstream f(jobs_path);
        f << "K com.apple.test.kext\n";
        f << "R " << std::hex << kBlobVa << " " << (28 * 4) << "\n";
        for (uint32_t fn : {0u, 6u, 12u, 18u, 24u})
            f << "F " << std::hex << (kBlobVa + 4ull * fn) << "\n";
        f << "E\n";
    }

    char va_s[32], st_s[32];
    snprintf(va_s, sizeof(va_s), "0x%llx", static_cast<unsigned long long>(kBlobVa));
    snprintf(st_s, sizeof(st_s), "0x%llx", static_cast<unsigned long long>(kStubVa));
    char *argv[] = {
        const_cast<char *>("kext"),
        const_cast<char *>(in_blob.c_str()),
        va_s,
        const_cast<char *>(jobs_path.c_str()),
        st_s,
        const_cast<char *>(out_blob.c_str()),
        const_cast<char *>(out_stubs.c_str()),
    };
    ASSERT_EQ(a64x_cmd_kext(7, argv), 0);

    const std::vector<uint32_t> out = readWords(out_blob);
    const std::vector<uint32_t> stubs = readWords(out_stubs);
    ASSERT_EQ(out.size(), code.size());
    ASSERT_FALSE(stubs.empty());

    // 1. Every translated kext word and stub word is ARMv8.0 (not A12-baseline).
    for (uint32_t i = 0; i < 28; i++)
        EXPECT_FALSE(a64x_class_is_baseline(a64x_classify(out[i]))) << "word " << i;
    for (size_t i = 0; i < stubs.size(); i++)
        EXPECT_FALSE(a64x_class_is_baseline(a64x_classify(stubs[i]))) << "stub " << i;

    // 2. f0's LDADD was inlined in-place (ldxr at word 0, MSR DIT -> NOP at word 4).
    EXPECT_EQ(out[0] & 0x3FFF7C00u, 0x085F7C00u);
    EXPECT_EQ(out[4], kNop);

    // 3. f1's dead LR check hoisted RET into slot 6.
    EXPECT_EQ(out[6], kRet);

    // 4. f2 and f3 share ONE BL stub in stubs[] with 0-byte kernel red zone (sp - 16, not sp - 144).
    EXPECT_EQ(out[13] & 0xFC000000u, 0x94000000u);
    EXPECT_EQ(out[19] & 0xFC000000u, 0x94000000u);
    const auto blTarget = [](uint32_t w, uint64_t pc) {
        return pc + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4);
    };
    const uint64_t t2 = blTarget(out[13], kBlobVa + 13 * 4);
    const uint64_t t3 = blTarget(out[19], kBlobVa + 19 * 4);
    EXPECT_EQ(t2, t3) << "f2 and f3 must share one BL stub";
    ASSERT_GE(t2, kStubVa);
    const size_t sh_idx = static_cast<size_t>((t2 - kStubVa) / 4);
    ASSERT_LT(sh_idx, stubs.size());
    // Spilling shared stub starts with STP [sp, #-16]! (imm7 = -2 -> -16 bytes, 0-byte red zone).
    ASSERT_EQ(stubs[sh_idx] & 0xFFE003E0u, 0xA9A003E0u);
    const int32_t imm7 = static_cast<int32_t>(((stubs[sh_idx] >> 15) & 0x7Fu) << 25) >> 25;
    EXPECT_EQ(imm7 * 8, -16);

    // 5. f4 uses B to its per-site stub.
    EXPECT_EQ(out[24] & 0xFC000000u, 0x14000000u);

    unlink(in_blob.c_str());
    unlink(jobs_path.c_str());
    unlink(out_blob.c_str());
    unlink(out_stubs.c_str());
    rmdir(dir);
}

TEST(A64Kext, OptInPlaceClonesCallerRedirectBbCompactAndGuards)
{
    char dir[] = "/tmp/a64kext_opt_XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    const std::string base_dir(dir);
    const std::string in_blob = base_dir + "/blob.in";
    const std::string jobs_path = base_dir + "/jobs.txt";
    const std::string out_blob = base_dir + "/blob.out";
    const std::string out_stubs = base_dir + "/stubs.out";

    constexpr uint64_t kBlobVa = 0xFFFFFFF008000000ull;
    constexpr uint64_t kStubVa = 0xFFFFFFF008010000ull;
    constexpr uint32_t kPacibsp = 0xD503237Fu;
    constexpr uint32_t kRetab = 0xD65F0FFFu;
    constexpr uint32_t kLdaddal = 0xF8E20003u;  // ldaddal x2, x3, [x0]

    std::vector<uint32_t> code(1024, kNop);
    code[0] = kPacibsp;
    code[1] = kMsrDit;
    code[2] = kPacda;
    code[3] = kAutda;
    code[4] = kAdd;
    code[5] = kRetab;

    code[6] = kLdaddal;
    code[7] = kAdd;
    code[8] = kRetab;

    code[10] = kStpFp;
    code[11] = 0x94000000u | (static_cast<uint32_t>(6 - 11) & 0x3FFFFFFu);  // bl f1
    code[12] = kLdadd;
    code[13] = kAdd;
    code[14] = kAutibsp;
    code[15] = 0xCA1E07D0u;
    code[16] = 0xB6F00050u;
    code[17] = 0xD4388E20u;
    code[18] = kLdpFp;
    code[19] = kRet;

    code[20] = kPacibsp;
    code[21] = kPacda;
    code[22] = kAdd;
    code[23] = kAutibsp;
    code[24] = kRetab;

    code[26] = kPacibsp;
    code[27] = kPacda;
    code[28] = kAdd;
    code[29] = kAutibsp;
    code[30] = kRetab;

    {
        std::ofstream f(in_blob, std::ios::binary);
        f.write(reinterpret_cast<const char *>(code.data()), static_cast<std::streamsize>(code.size() * 4));
    }
    {
        std::ofstream f(jobs_path);
        f << "K com.apple.test.optkext\n";
        f << "R " << std::hex << kBlobVa << " " << (31 * 4) << "\n";
        for (uint32_t fn : {0u, 6u, 10u, 20u, 26u})
            f << "F " << std::hex << (kBlobVa + 4ull * fn) << "\n";
        f << "P " << std::hex << (kBlobVa + 22ull * 4) << "\n";
        f << "T " << std::hex << (kBlobVa + 28ull * 4) << "\n";
        f << "E\n";
    }

    char va_s[32], st_s[32];
    snprintf(va_s, sizeof(va_s), "0x%llx", static_cast<unsigned long long>(kBlobVa));
    snprintf(st_s, sizeof(st_s), "0x%llx", static_cast<unsigned long long>(kStubVa));
    char *argv[] = {
        const_cast<char *>("kext"),
        const_cast<char *>("--opt"),
        const_cast<char *>(in_blob.c_str()),
        va_s,
        const_cast<char *>(jobs_path.c_str()),
        st_s,
        const_cast<char *>(out_blob.c_str()),
        const_cast<char *>(out_stubs.c_str()),
    };
    ASSERT_EQ(a64x_cmd_kext(8, argv), 0);

    const std::vector<uint32_t> out = readWords(out_blob);
    const std::vector<uint32_t> stubs = readWords(out_stubs);
    ASSERT_EQ(out.size(), code.size());
    ASSERT_FALSE(stubs.empty());

    for (uint32_t i = 0; i < 31; i++)
        EXPECT_EQ(a64x_classify(out[i]), A64X_OK) << "word " << i;
    for (size_t i = 0; i < stubs.size(); i++)
        EXPECT_EQ(a64x_classify(stubs[i]), A64X_OK) << "stub " << i;

    EXPECT_EQ(out[0], kNop);
    EXPECT_EQ(out[1], kAdd);
    EXPECT_EQ(out[2], kRet);

    EXPECT_EQ(out[6] & 0xFC000000u, 0x14000000u);
    EXPECT_EQ(out[7], kNop);
    EXPECT_EQ(out[8], kNop);
    const auto brTarget = [](uint32_t w, uint64_t pc) {
        return pc + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4);
    };
    const uint64_t clone_va = brTarget(out[6], kBlobVa + 6 * 4);
    EXPECT_GE(clone_va, kStubVa);
    EXPECT_LT(clone_va, kStubVa + stubs.size() * 4);

    EXPECT_EQ(out[11] & 0xFC000000u, 0x94000000u);
    EXPECT_EQ(brTarget(out[11], kBlobVa + 11 * 4), clone_va);
    EXPECT_EQ(out[12] & 0x3FFF7C00u, 0x085F7C00u) << "non-leaf LDADD compacted in place over dead check";

    EXPECT_EQ(out[22], kAdd);
    EXPECT_EQ(out[28], kAdd);

    unlink(in_blob.c_str());
    unlink(jobs_path.c_str());
    unlink(out_blob.c_str());
    unlink(out_stubs.c_str());
    rmdir(dir);
}

}  // namespace
