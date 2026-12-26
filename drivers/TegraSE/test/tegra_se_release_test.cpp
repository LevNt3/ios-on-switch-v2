// SPDX-License-Identifier: BSD-2-Clause-Patent
// Release-build verification (neither DEVELOPMENT nor DEBUG defined): SHA-384/SHA-512 default cutovers and
// switch_digest_compress_hook activate at bring-up without any debug timing run, routing sub-bulk work only to SE1
// (MCCIF) while keeping SHA-1/SHA-256/AES at kBulk and SE2 (AHB) conservatively gated.
#if DEVELOPMENT || DEBUG
#error "tegra_se_release_test must compile without DEVELOPMENT or DEBUG"
#endif

#include "tegra_se_model.h"
#include "bazel/testing/fresh_process.h"

namespace {

void refSha512Compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
    alignas(8) uint64_t words[8];
    memcpy(words, state, sizeof words);
    se_ref::sha512Compress(words, nblocks, static_cast<const uint8_t *>(data));
    memcpy(state, words, sizeof words);
}

const ccdigest_info kRefSha384 = {48, 64, 128, 0, nullptr, se_ref::kSha384Init, refSha512Compress};
const ccdigest_info kRefSha512 = {64, 64, 128, 0, nullptr, se_ref::kSha512Init, refSha512Compress};

void releaseBringUpActivatesSha384AndSha512OffloadOnSe1()
{
    se_model::engines[0].simulateSha512 = true;
    se_model::engines[1].simulateSha512 = true;
    switch_digest_originals[2] = &kRefSha384;
    switch_digest_originals[3] = &kRefSha512;

    EXPECT_EQ(gCutover[SHA1], kBulk);
    EXPECT_EQ(gCutover[SHA224], kBulk);
    EXPECT_EQ(gCutover[SHA256], kBulk);
    EXPECT_EQ(gCutover[SHA384], kSha512Cutover);
    EXPECT_EQ(gCutover[SHA512], kSha512Cutover);
    EXPECT_EQ(gCutover[ECB], kBulk);
    EXPECT_EQ(gCutover[CBC], kBulk);
    EXPECT_EQ(gCutover[CTR], kBulk);
    EXPECT_EQ(gCutover[OFB], kBulk);
    EXPECT_EQ(gCutover[CMAC], kBulk);

    ASSERT_TRUE(se_model::finishes([] {
        seThread(nullptr, THREAD_AWAKENED);
    })) << se_model::log();
    ASSERT_TRUE(gReady);
    EXPECT_TRUE(gAlg[SHA384].on);
    EXPECT_TRUE(gAlg[SHA512].on);
    EXPECT_TRUE(tegra_se::rsaEngineReady(0));
    EXPECT_TRUE(tegra_se::rsaEngineReady(1));

    ASSERT_NE(switch_digest_compress_hook, nullptr) << se_model::log();
    EXPECT_EQ(gHookAlgs, (1u << SHA384) | (1u << SHA512));

    std::vector<uint8_t> buf(32768);
    for (size_t i = 0; i < buf.size(); ++i)
        buf[i] = static_cast<uint8_t>(i * 73u + 19u);

    alignas(8) uint64_t smallState[8];
    memcpy(smallState, se_ref::kSha512Init, sizeof smallState);
    EXPECT_NE(switch_digest_compress_hook(&kRefSha512, reinterpret_cast<ccdigest_state_t>(smallState), 4096 / 128,
                                          buf.data()),
              0);

    const unsigned se1Before = se_model::engines[0].sha512Ops;
    const unsigned se2Before = se_model::engines[1].sha512Ops;

    alignas(8) uint64_t hw384[8];
    alignas(8) uint64_t sw384[8];
    memcpy(hw384, se_ref::kSha384Init, sizeof hw384);
    memcpy(sw384, se_ref::kSha384Init, sizeof sw384);
    se_ref::sha512Compress(sw384, 16384 / 128, buf.data());
    EXPECT_EQ(
        switch_digest_compress_hook(&kRefSha384, reinterpret_cast<ccdigest_state_t>(hw384), 16384 / 128, buf.data()),
        0);
    EXPECT_EQ(memcmp(hw384, sw384, sizeof sw384), 0);

    alignas(8) uint64_t hw512[8];
    alignas(8) uint64_t sw512[8];
    memcpy(hw512, se_ref::kSha512Init, sizeof hw512);
    memcpy(sw512, se_ref::kSha512Init, sizeof sw512);
    se_ref::sha512Compress(sw512, 32768 / 128, buf.data());
    EXPECT_EQ(
        switch_digest_compress_hook(&kRefSha512, reinterpret_cast<ccdigest_state_t>(hw512), 32768 / 128, buf.data()),
        0);
    EXPECT_EQ(memcmp(hw512, sw512, sizeof sw512), 0);

    EXPECT_EQ(se_model::engines[0].sha512Ops, se1Before + 2u) << "sub-bulk SHA-384/512 must run on SE1 (MCCIF)";
    EXPECT_EQ(se_model::engines[1].sha512Ops, se2Before) << "SE2 (AHB) stays gated below kSha512AhbCutover";

    // At kSha512AhbCutover (64 KiB): SE1 is still preferred when idle, and SE2 absorbs spillover when SE1 is busy.
    std::vector<uint8_t> bigBuf(kSha512AhbCutover);
    for (size_t i = 0; i < bigBuf.size(); ++i)
        bigBuf[i] = static_cast<uint8_t>(i * 41u + 7u);
    alignas(8) uint64_t swBig[8];
    memcpy(swBig, se_ref::kSha512Init, sizeof swBig);
    se_ref::sha512Compress(swBig, bigBuf.size() / 128, bigBuf.data());

    alignas(8) uint64_t hwBig1[8];
    memcpy(hwBig1, se_ref::kSha512Init, sizeof hwBig1);
    EXPECT_EQ(switch_digest_compress_hook(&kRefSha512, reinterpret_cast<ccdigest_state_t>(hwBig1), bigBuf.size() / 128,
                                          bigBuf.data()),
              0);
    EXPECT_EQ(memcmp(hwBig1, swBig, sizeof swBig), 0);
    EXPECT_EQ(se_model::engines[0].sha512Ops, se1Before + 3u) << "idle SE1 takes 64 KiB SHA-512 first";
    EXPECT_EQ(se_model::engines[1].sha512Ops, se2Before);

    gEngines[0].busy = true;
    alignas(8) uint64_t hwBig2[8];
    memcpy(hwBig2, se_ref::kSha512Init, sizeof hwBig2);
    EXPECT_EQ(switch_digest_compress_hook(&kRefSha512, reinterpret_cast<ccdigest_state_t>(hwBig2), bigBuf.size() / 128,
                                          bigBuf.data()),
              0);
    gEngines[0].busy = false;
    EXPECT_EQ(memcmp(hwBig2, swBig, sizeof swBig), 0);
    EXPECT_EQ(se_model::engines[1].sha512Ops, se2Before + 1u) << "busy SE1 spills >=64 KiB SHA-512 onto SE2 (AHB)";
}

void releaseAhbOnlyBootKeepsSubBulkSha512Off()
{
    se_model::engines[0].security = kEngineDisabled;
    se_model::engines[1].simulateSha512 = true;
    switch_digest_originals[2] = &kRefSha384;
    switch_digest_originals[3] = &kRefSha512;

    ASSERT_TRUE(se_model::finishes([] {
        seThread(nullptr, THREAD_AWAKENED);
    })) << se_model::log();
    ASSERT_TRUE(gReady);
    EXPECT_FALSE(gEngines[0].up);
    EXPECT_TRUE(gEngines[1].up);
    EXPECT_EQ(gCutover[SHA384], kBulk);
    EXPECT_EQ(gCutover[SHA512], kBulk);
    EXPECT_EQ(switch_digest_compress_hook, nullptr);
    EXPECT_EQ(gHookAlgs, 0u);
    EXPECT_TRUE(tegra_se::rsaEngineReady(1));
}

}  // namespace

TEST(TegraSERelease, BringUpActivatesSha384AndSha512OffloadOnSe1WithoutTimingRun)
{
    switch_ios::test::ExpectPassesInFreshProcess(releaseBringUpActivatesSha384AndSha512OffloadOnSe1);
}

TEST(TegraSERelease, AhbOnlyBootKeepsSubBulkSha384AndSha512HookDisabled)
{
    switch_ios::test::ExpectPassesInFreshProcess(releaseAhbOnlyBootKeepsSubBulkSha512Off);
}
